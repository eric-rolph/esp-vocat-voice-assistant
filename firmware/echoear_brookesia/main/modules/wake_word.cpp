#include "wake_word.hpp"

#ifdef ESP_PLATFORM

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_memory_utils.h"
#include "esp_mn_iface.h"
#include "esp_mn_models.h"
#include "esp_mn_speech_commands.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "model_path.h"

namespace esp_brookesia::agent {

namespace {
constexpr const char *TAG = "WakeWord";
constexpr int MN_WINDOW_MS = 6000;
constexpr float MN_DET_THRESHOLD = 0.25F;

struct InitCtx {
    WakeWord *self = nullptr;
    SemaphoreHandle_t done = nullptr;
    bool ok = false;
};
} // namespace

WakeWord::~WakeWord()
{
    deinit();
}

bool WakeWord::init()
{
    if (ready_) {
        return true;
    }

    // esp_srmodel_init() mmaps the 'model' flash partition, which freezes the cache and asserts
    // if the calling task's stack lives in PSRAM (like SvcMgrWorker). Run init on a short-lived
    // internal-RAM task when called from PSRAM stack so it always succeeds with zero permanent RAM cost.
    int stack_probe = 0;
    if (!esp_ptr_internal(&stack_probe)) {
        InitCtx ctx{this, xSemaphoreCreateBinary(), false};
        if (!ctx.done) {
            ESP_LOGE(TAG, "Failed to allocate init semaphore");
            return false;
        }
        auto tramp = +[](void *arg) {
            auto *c = static_cast<InitCtx *>(arg);
            c->ok = c->self->init();
            xSemaphoreGive(c->done);
            vTaskDelete(nullptr);
        };
        if (xTaskCreate(tramp, "WakeInit", 6144, &ctx, 5, nullptr) != pdPASS) {
            vSemaphoreDelete(ctx.done);
            ESP_LOGE(TAG, "Failed to spawn internal-RAM WakeInit task");
            return false;
        }
        xSemaphoreTake(ctx.done, portMAX_DELAY);
        vSemaphoreDelete(ctx.done);
        return ctx.ok;
    }

    const size_t int_before = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    const size_t ps_before = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);

    auto *models = esp_srmodel_init("model");
    if (!models) {
        ESP_LOGE(TAG, "Failed to initialize srmodels partition 'model'");
        return false;
    }
    char *mn_name = esp_srmodel_filter(models, ESP_MN_PREFIX, ESP_MN_ENGLISH);
    if (!mn_name) {
        ESP_LOGE(TAG, "No English MultiNet model found in 'model' partition");
        esp_srmodel_deinit(models);
        return false;
    }

    const esp_mn_iface_t *multinet = esp_mn_handle_from_name(mn_name);
    if (!multinet) {
        ESP_LOGE(TAG, "Failed to resolve MultiNet interface for %s", mn_name);
        esp_srmodel_deinit(models);
        return false;
    }

    model_iface_data_t *model_data = multinet->create(mn_name, MN_WINDOW_MS);
    if (!model_data) {
        ESP_LOGE(TAG, "Failed to create MultiNet instance for %s", mn_name);
        esp_srmodel_deinit(models);
        return false;
    }

    if (multinet->switch_loader_mode) {
        // Keep weights in PSRAM so wake detection runs fast without flash stalls.
        model_iface_data_t *switched = multinet->switch_loader_mode(model_data, ESP_MN_LOAD_FROM_PSRAM);
        if (switched) {
            model_data = switched;
        } else {
            ESP_LOGW(TAG, "switch_loader_mode(PSRAM) returned null; keeping default loader mode");
        }
    }

    esp_mn_commands_alloc(multinet, model_data);
    esp_mn_commands_clear();
    const esp_err_t e1 = esp_mn_commands_add(1, "HEY MANGO");
    const esp_err_t e2 = esp_mn_commands_add(2, "HI MANGO");
    const esp_err_t e3 = esp_mn_commands_add(3, "OKAY MANGO");
    const esp_err_t e4 = esp_mn_commands_add(4, "WAKE UP MANGO");
    const esp_err_t e5 = esp_mn_commands_add(5, "HELLO MANGO");
    if (e1 != ESP_OK || e2 != ESP_OK || e3 != ESP_OK || e4 != ESP_OK || e5 != ESP_OK) {
        ESP_LOGW(TAG, "esp_mn_commands_add returned e1=%s e2=%s e3=%s e4=%s e5=%s",
                 esp_err_to_name(e1), esp_err_to_name(e2), esp_err_to_name(e3),
                 esp_err_to_name(e4), esp_err_to_name(e5));
    }
    esp_mn_error_t *err = esp_mn_commands_update();
    if (err && err->num > 0) {
        for (int i = 0; i < err->num; ++i) {
            ESP_LOGE(TAG, "MultiNet rejected phrase: %s",
                     err->phrases && err->phrases[i] && err->phrases[i]->string
                         ? err->phrases[i]->string
                         : "(null)");
        }
        esp_mn_commands_free();
        multinet->destroy(model_data);
        esp_srmodel_deinit(models);
        return false;
    }

    multinet->set_det_threshold(model_data, MN_DET_THRESHOLD);
    if (multinet->print_active_speech_commands) {
        multinet->print_active_speech_commands(model_data);
    }

    const int chunk_samples = multinet->get_samp_chunksize(model_data);
    chunk_buf_.set_chunk_samples(chunk_samples > 0 ? static_cast<size_t>(chunk_samples) : 512U);
    chunk_.resize(chunk_buf_.chunk_samples());

    models_ = models;
    mn_iface_ = const_cast<esp_mn_iface_t *>(multinet);
    mn_data_ = model_data;
    ready_ = true;

    ESP_LOGI(TAG, "Ready: model=%s chunk=%u thresh=%.2f "
                  "phrases=['HEY MANGO','HI MANGO','OKAY MANGO','WAKE UP MANGO','HELLO MANGO'] "
                  "internal=%u->%u PSRAM=%u->%u",
             mn_name,
             static_cast<unsigned>(chunk_buf_.chunk_samples()),
             MN_DET_THRESHOLD,
             static_cast<unsigned>(int_before),
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
             static_cast<unsigned>(ps_before),
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)));
    return true;
}

void WakeWord::deinit()
{
    if (!ready_ && !mn_data_ && !models_) {
        return;
    }
    if (mn_iface_ && mn_data_) {
        esp_mn_commands_free();
        static_cast<const esp_mn_iface_t *>(mn_iface_)->destroy(static_cast<model_iface_data_t *>(mn_data_));
    }
    if (models_) {
        esp_srmodel_deinit(static_cast<srmodel_list_t *>(models_));
    }
    ready_ = false;
    models_ = nullptr;
    mn_iface_ = nullptr;
    mn_data_ = nullptr;
    chunk_buf_.reset();
}

void WakeWord::reset()
{
    chunk_buf_.reset();
    if (ready_ && mn_iface_ && mn_data_) {
        static_cast<const esp_mn_iface_t *>(mn_iface_)->clean(static_cast<model_iface_data_t *>(mn_data_));
    }
}

bool WakeWord::feed(
    const uint8_t *pcm16k,
    size_t size,
    float gain,
    std::string &matched_phrase,
    float &matched_prob
)
{
    matched_phrase.clear();
    matched_prob = 0.0F;
    if (!ready_ || !mn_iface_ || !mn_data_ || !pcm16k || size < 2) {
        return false;
    }

    const auto *multinet = static_cast<const esp_mn_iface_t *>(mn_iface_);
    auto *model_data = static_cast<model_iface_data_t *>(mn_data_);

    chunk_buf_.push_pcm16_le(pcm16k, size, gain);
    while (chunk_buf_.pop_chunk(chunk_.data())) {
        const esp_mn_state_t state = multinet->detect(model_data, chunk_.data());
        if (state == ESP_MN_STATE_DETECTED) {
            esp_mn_results_t *res = multinet->get_results(model_data);
            if (res && res->num > 0) {
                matched_phrase = res->string;
                matched_prob = res->prob[0];
            } else {
                matched_phrase = "HEY MANGO";
                matched_prob = 0.0F;
            }
            multinet->clean(model_data);
            chunk_buf_.reset();
            return true;
        }
        if (state == ESP_MN_STATE_TIMEOUT) {
            multinet->clean(model_data);
        }
    }
    return false;
}

} // namespace esp_brookesia::agent

#endif // ESP_PLATFORM
