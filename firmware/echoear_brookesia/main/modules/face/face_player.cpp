#include "face_player.hpp"

#include <algorithm>
#include <cmath>
#include "sdkconfig.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_lv_adapter.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

namespace {

constexpr const char *TAG = "Face";
constexpr int BAND_ROWS = 8;  // one transfer to the screen. The buffers take 720 bytes a row of internal memory
constexpr int BANDS = FACE_H / BAND_ROWS;
constexpr int HELP_STOP_BAND = BANDS - 4;  // leave 4 tail bands to Core 0 so Core 1 IDLE stays >= 1%
constexpr int BUFFERS = 3;  // one for each core and one on its way to the screen
constexpr size_t BUFFER_BYTES = FACE_W * BAND_ROWS * sizeof(uint16_t);
constexpr uint32_t FRAME_MS = 33;
constexpr uint32_t SPEED_FRAMES = 300;  // how often the log says how fast it draws
constexpr uint32_t DRAW_STACK_BYTES = 4608;
constexpr uint32_t HELP_STACK_BYTES = 3584;
// Internal memory is scarce: AEC3 + connecting to OpenAI need large contiguous internal blocks.
// Hot rendering arrays (row, cov, mask, edges, xs, dir) already live in internal RAM inside work_t.
constexpr uint32_t STACK_CAPS = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
static_assert(FACE_H % BAND_ROWS == 0);
static_assert(FACE_THREADS == 2);

struct Rows {
    uint16_t *pixels;
    int band;
};

uint64_t now_ms()
{
    return static_cast<uint64_t>(esp_timer_get_time() / 1000);
}

} // namespace

bool FacePlayer::start(const Config &config)
{
#if CONFIG_EXAMPLE_LIVE_FACE
    if (is_available_.load()) {
        return true;
    }
    if (config.h_res != FACE_W || config.v_res != FACE_H || !config.is_spi || !config.lvgl_display) {
        ESP_LOGI(TAG, "The live face needs a 360 x 360 SPI screen, so this board keeps the animated emotes");
        return false;
    }
    config_ = config;

    free_rows_ = xQueueCreate(BUFFERS, sizeof(uint16_t *));
    ready_rows_ = xQueueCreate(BUFFERS, sizeof(Rows));
    help_done_ = xSemaphoreCreateBinary();
    if (!free_rows_ || !ready_rows_ || !help_done_) {
        ESP_LOGE(TAG, "Not enough memory for the face");
        return false;
    }
    for (int i = 0; i < BUFFERS; i++) {
        auto *pixels = static_cast<uint16_t *>(heap_caps_malloc(BUFFER_BYTES, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
        if (!pixels) {
            ESP_LOGE(TAG, "Not enough memory for the face's rows");
            return false;
        }
        xQueueSend(static_cast<QueueHandle_t>(free_rows_), &pixels, 0);
    }

    face_init(esp_random());
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        coat_ = CONFIG_EXAMPLE_LIVE_FACE_COAT;
        coat_dirty_ = false;
    }
    coat_value_.store(CONFIG_EXAMPLE_LIVE_FACE_COAT);
    face_coat(CONFIG_EXAMPLE_LIVE_FACE_COAT);
    TaskHandle_t helper = nullptr;
    // Pin FaceDraw to Core 0 and FaceHelp to Core 1 (both prio 3, below all audio/network/display tasks at 5..23)
    // so both cores cooperate on every frame without stalling AEC, Wi-Fi, or SPI DMA.
    if (xTaskCreatePinnedToCoreWithCaps(
                send_task, "FaceSend", 3072, this, 7, nullptr, portNUM_PROCESSORS - 1, STACK_CAPS
            ) != pdPASS ||
            xTaskCreatePinnedToCoreWithCaps(
                help_task, "FaceHelp", HELP_STACK_BYTES, this, 3, &helper, portNUM_PROCESSORS - 1, STACK_CAPS
            ) != pdPASS) {
        ESP_LOGE(TAG, "Failed to start the face's tasks");
        return false;
    }
    help_task_ = helper;
    if (xTaskCreatePinnedToCoreWithCaps(
                draw_task, "FaceDraw", DRAW_STACK_BYTES, this, 3, nullptr, 0, STACK_CAPS
            ) != pdPASS) {
        ESP_LOGE(TAG, "Failed to start the face's drawing task");
        return false;
    }
    is_available_.store(true);
    ESP_LOGI(TAG, "Ready");
    return true;
#else
    (void)config;
    return false;
#endif
}

void FacePlayer::show()
{
    if (is_available_.load() && !is_shown_.exchange(true)) {
        const std::lock_guard<std::mutex> lock(mutex_);
        mind_.touch(now_ms());
        ESP_LOGI(TAG, "Shown");
    }
}

void FacePlayer::hide()
{
    if (is_shown_.exchange(false)) {
        clear_laser();
        ESP_LOGI(TAG, "Hidden");
    }
}

bool FacePlayer::is_visible() const
{
    return is_shown_.load() && esp_lv_adapter_get_dummy_draw_enabled(static_cast<lv_display_t *>(config_.lvgl_display));
}

bool FacePlayer::feel(std::string_view name)
{
    const std::lock_guard<std::mutex> lock(mutex_);
    return mind_.feel(name, now_ms());
}

bool FacePlayer::set_coat(int coat)
{
    if (coat < 0 || coat >= FACE_COATS) {
        return false;
    }
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        coat_ = coat;
        coat_dirty_ = true;
        mind_.touch(now_ms());
    }
    coat_value_.store(coat);
    return true;
}

bool FacePlayer::set_costume(int costume)
{
    const int clamped = costume ? 1 : 0;
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        costume_ = clamped;
        costume_dirty_ = true;
        mind_.touch(now_ms());
    }
    costume_value_.store(clamped);
    return true;
}

bool FacePlayer::set_costume_color(int color)
{
    if (color < 0 || color >= FACE_COSTUME_COLORS) {
        return false;
    }
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        costume_color_ = color;
        costume_color_dirty_ = true;
        mind_.touch(now_ms());
    }
    costume_color_value_.store(color);
    return true;
}

void FacePlayer::person_talks(bool talks)
{
    const std::lock_guard<std::mutex> lock(mutex_);
    mind_.person_talks(talks, now_ms());
}

void FacePlayer::hear(const uint8_t *pcm, size_t size)
{
    if (!is_shown_.load() || !pcm || size < 8) {
        return;
    }
    float energy = 0;
    size_t count = 0;
    for (size_t i = 0; i + 1 < size; i += 8, count++) {
        const auto v = static_cast<float>(static_cast<int16_t>(pcm[i] | (pcm[i + 1] << 8)));
        energy += v * v;
    }
    const float decibels = 10.0F * std::log10(energy / static_cast<float>(count) + 1.0F);
    const std::lock_guard<std::mutex> lock(mutex_);
    mind_.hear(std::clamp((decibels - 42.0F) / 30.0F, 0.0F, 1.0F));
}

void FacePlayer::voice(const uint8_t *pcm, size_t size)
{
    if (!is_available_.load()) {
        return;
    }
    const std::lock_guard<std::mutex> lock(mutex_);
    mind_.voice(pcm, size, now_ms());
}

void FacePlayer::quiet()
{
    const std::lock_guard<std::mutex> lock(mutex_);
    mind_.quiet();
}

void FacePlayer::barge_in_listening()
{
    const std::lock_guard<std::mutex> lock(mutex_);
    mind_.barge_in_listening(now_ms());
}

void FacePlayer::clear_barge_in_listening()
{
    const std::lock_guard<std::mutex> lock(mutex_);
    mind_.clear_barge_in_listening();
}

void FacePlayer::reset()
{
    const std::lock_guard<std::mutex> lock(mutex_);
    mind_.reset();
}

void FacePlayer::speaks(bool speaks)
{
    const std::lock_guard<std::mutex> lock(mutex_);
    mind_.speaks(speaks, now_ms());
}

void FacePlayer::rest(bool rests)
{
    const std::lock_guard<std::mutex> lock(mutex_);
    mind_.rest(rests, now_ms());
}

void FacePlayer::moved(Movement movement)
{
    const std::lock_guard<std::mutex> lock(mutex_);
    mind_.moved(movement, now_ms());
}

void FacePlayer::lean(float amount)
{
    const std::lock_guard<std::mutex> lock(mutex_);
    lean_ = amount;
}

void FacePlayer::touch_down(int x, int y)
{
    const std::lock_guard<std::mutex> lock(mutex_);
    is_touched_ = true;
    touch_x_ = x;
    touch_y_ = y;
    touch_start_x_ = x;
    touch_start_y_ = y;
    mind_.touch(now_ms());
}

void FacePlayer::touch_move(int x, int y)
{
    const std::lock_guard<std::mutex> lock(mutex_);
    pet_ += std::hypot(static_cast<float>(x - touch_x_), static_cast<float>(y - touch_y_)) / 260.0F;
    touch_x_ = x;
    touch_y_ = y;
    const int dx0 = x - touch_start_x_;
    const int dy0 = y - touch_start_y_;
    // Only ignite manual red laser dot after deliberate drag (>= 28 px), avoiding flashes on taps/swipes.
    if (!simon_active_.load() && (dx0 * dx0 + dy0 * dy0 >= 28 * 28)) {
        laser_dirty_ = true;
        laser_on_ = true;
        laser_auto_ = false;
        laser_x_ = static_cast<float>(x);
        laser_y_ = static_cast<float>(y);
    }
    mind_.touch(now_ms());
}

void FacePlayer::clear_laser()
{
    const std::lock_guard<std::mutex> lock(mutex_);
    if (laser_on_ && !laser_auto_) {
        laser_dirty_ = true;
        laser_on_ = false;
    }
}

void FacePlayer::touch_up(bool is_tap)
{
    const std::lock_guard<std::mutex> lock(mutex_);
    is_touched_ = false;
    if (laser_on_ && !laser_auto_) {
        laser_dirty_ = true;
        laser_on_ = false;
    }
    if (is_tap) {
        poked_ = true;
        mind_.poke(now_ms());
    }
}

void FacePlayer::boop()
{
    const std::lock_guard<std::mutex> lock(mutex_);
    boop_dirty_ = true;
    mind_.touch(now_ms());
}

void FacePlayer::set_laser(int x, int y, bool active)
{
    const std::lock_guard<std::mutex> lock(mutex_);
    laser_dirty_ = true;
    laser_auto_ = false;
    laser_on_ = active;
    laser_x_ = static_cast<float>(x);
    laser_y_ = static_cast<float>(y);
}

void FacePlayer::trigger_laser_auto(float duration_sec)
{
    const std::lock_guard<std::mutex> lock(mutex_);
    laser_dirty_ = true;
    laser_auto_ = true;
    laser_on_ = true;
    laser_dur_ = std::max(duration_sec, 1.5F);
    mind_.touch(now_ms());
}

void FacePlayer::toss_treat(int kind)
{
    const std::lock_guard<std::mutex> lock(mutex_);
    treat_dirty_ = true;
    treat_kind_ = std::clamp(kind, 0, 2);
    mind_.touch(now_ms());
}

bool FacePlayer::set_accessory(int mode)
{
    if (mode < 0 || mode > 3) return false;
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        accessory_ = mode;
        accessory_dirty_ = true;
        mind_.touch(now_ms());
    }
    accessory_value_.store(mode);
    return true;
}

void FacePlayer::trigger_weather_fx(int kind, float duration_sec)
{
    const std::lock_guard<std::mutex> lock(mutex_);
    fx_dirty_ = true;
    fx_kind_ = std::clamp(kind, 0, 4);
    fx_dur_ = std::max(duration_sec, 0.5F);
}

void FacePlayer::set_simon(bool active, int lit_quad, int flash_mode)
{
    simon_active_.store(active);
    simon_lit_.store(lit_quad);
    simon_flash_.store(flash_mode);
}

void FacePlayer::set_timer(float progress, bool urgent)
{
    timer_progress_.store(std::clamp(progress, 0.0F, 1.0F));
    if (progress <= 0.001F) {
        timer_remaining_sec_.store(0U);
    }
    timer_urgent_.store(urgent);
}

void FacePlayer::set_timer_detail(float progress, uint32_t remaining_sec, bool urgent)
{
    const float clamped = std::clamp(progress, 0.0F, 1.0F);
    timer_progress_.store(clamped);
    timer_remaining_sec_.store(clamped > 0.001F ? remaining_sec : 0U);
    timer_urgent_.store(urgent);
}

void FacePlayer::set_connecting(bool connecting)
{
    connecting_.store(connecting);
}

void FacePlayer::flash_toast(uint32_t rgb, float progress, float duration_sec, bool rainbow)
{
    const std::lock_guard<std::mutex> lock(mutex_);
    toast_rgb_ = rgb;
    toast_progress_ = std::clamp(progress, 0.0F, 1.0F);
    toast_duration_ = std::max(duration_sec, 0.1F);
    toast_rainbow_ = rainbow;
    toast_dirty_ = true;
}

bool FacePlayer::set_ambient_mode(int mode)
{
    if (mode < 0 || mode > 2) {
        return false;
    }
    ambient_mode_.store(mode);
    return true;
}

bool FacePlayer::set_clock_mode(int mode)
{
    if (mode < 0 || mode > 2) {
        return false;
    }
    clock_mode_.store(mode);
    return true;
}

void FacePlayer::show_locket(std::string_view text, int icon, uint32_t accent_rgb, float duration_sec)
{
    const std::lock_guard<std::mutex> lock(mutex_);
    // Allow up to 12 bytes so multi-byte UTF-8 degree signs (° = 2 bytes) pass intact to face_badge_icon().
    const size_t n = std::min<size_t>(text.size(), 12);
    for (size_t i = 0; i < n; ++i) {
        badge_text_[i] = text[i];
    }
    badge_text_[n] = '\0';
    badge_icon_ = std::clamp(icon, 0, 10);
    badge_rgb_ = accent_rgb;
    badge_duration_ = std::max(duration_sec, 0.2F);
    badge_dirty_ = true;
}

void FacePlayer::show_badge(std::string_view text, uint32_t accent_rgb, float duration_sec)
{
    show_locket(text, 0, accent_rgb, duration_sec);
}

void FacePlayer::set_clock(int hour24, int minute, bool show)
{
    clock_hour_.store(std::clamp(hour24, 0, 23));
    clock_minute_.store(std::clamp(minute, 0, 59));
    clock_show_.store(show);
}

void FacePlayer::peek_clock(float duration_sec)
{
    const std::lock_guard<std::mutex> lock(mutex_);
    clock_peek_duration_ = std::max(duration_sec, 0.5F);
    clock_peek_dirty_ = true;
}

void FacePlayer::roll_dice_3d(int sides, int result, int secondary, int count, int flags, uint32_t seed)
{
    int vals[2] = { result, secondary };
    uint8_t kp[2] = { 1U, 1U };
    const int n_shown = ((flags & 1) || (flags & 4)) ? 2 : 1;
    roll_dice_many(sides, vals, kp, n_shown, count, flags, seed);
}

void FacePlayer::roll_dice_many(int sides, const int *values, const uint8_t *kept, int n_shown,
                                int total_count, int flags, uint32_t seed)
{
    const int clamped_n = std::clamp(n_shown, 1, FACE_MAX_DICE);
    const std::lock_guard<std::mutex> lock(mutex_);
    pending_dice_ = PendingDice{};
    pending_dice_.sides = sides;
    pending_dice_.n_shown = clamped_n;
    pending_dice_.total_count = total_count > 0 ? total_count : clamped_n;
    pending_dice_.flags = flags;
    pending_dice_.seed = seed;
    for (int i = 0; i < clamped_n; ++i) {
        pending_dice_.values[i] = static_cast<int16_t>(values ? values[i] : 1);
        pending_dice_.kept[i] = kept ? (kept[i] ? 1U : 0U) : 1U;
    }
    dice_dirty_ = true;
}

void FacePlayer::draw_bands(int thread, int stop_idx)
{
    while (true) {
        int idx = next_band_.load(std::memory_order_relaxed);
        if (idx >= stop_idx) {
            break;
        }
        if (!next_band_.compare_exchange_weak(idx, idx + 1, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            continue;
        }
        const int band = dirty_bands_[idx];
        Rows rows{nullptr, band};
        xQueueReceive(static_cast<QueueHandle_t>(free_rows_), &rows.pixels, portMAX_DELAY);
        face_rows_on(thread, band * BAND_ROWS, (band + 1) * BAND_ROWS, rows.pixels);
        xQueueSend(static_cast<QueueHandle_t>(ready_rows_), &rows, portMAX_DELAY);
    }
}

void FacePlayer::help_task(void *arg)
{
    auto *self = static_cast<FacePlayer *>(arg);
    while (true) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        int expected = 1;
        if (self->help_state_.compare_exchange_strong(expected, 2, std::memory_order_acq_rel)) {
            self->draw_bands(1, self->help_stop_);
            self->help_state_.store(0, std::memory_order_release);
            xSemaphoreGive(static_cast<SemaphoreHandle_t>(self->help_done_));
        }
    }
}

void FacePlayer::send_task(void *arg)
{
    auto *self = static_cast<FacePlayer *>(arg);
    auto *display = static_cast<lv_display_t *>(self->config_.lvgl_display);
    Rows rows{};
    while (true) {
        xQueueReceive(static_cast<QueueHandle_t>(self->ready_rows_), &rows, portMAX_DELAY);
        if (self->is_visible()) {
            const int y = rows.band * BAND_ROWS;
            esp_lv_adapter_dummy_draw_blit(display, 0, y, FACE_W, y + BAND_ROWS, rows.pixels, true);
        }
        xQueueSend(static_cast<QueueHandle_t>(self->free_rows_), &rows.pixels, portMAX_DELAY);
    }
}

void FacePlayer::draw_task(void *arg)
{
    auto *self = static_cast<FacePlayer *>(arg);
    int64_t last_us = esp_timer_get_time();
    int64_t since_us = 0;
    uint32_t frames = 0;
    uint32_t drawing_ms = 0;
    uint32_t max_frame_ms = 0;
    bool was_turbo = false;
    int turbo_dice = 0;
    int64_t turbo_start_us = 0;
    uint32_t turbo_frames = 0;
    uint32_t turbo_draw_ms = 0;
    uint32_t turbo_prep_ms = 0;
    uint32_t turbo_bands_ms = 0;
    uint32_t turbo_bands_sum = 0;
    while (true) {
        const int64_t start_us = esp_timer_get_time();
        if (!self->is_visible()) {
            last_us = start_us;
            frames = 0;
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }

        const uint64_t now = now_ms();
        FaceMind::Look look;
        float pet = 0;
        bool poked = false;
        bool is_talking = false;
        int coat_to_apply = -1;
        int costume_to_apply = -1;
        int costume_color_to_apply = -1;
        bool toast_to_apply = false;
        uint32_t toast_rgb = 0;
        float toast_prog = 1.0F;
        float toast_dur = 0.95F;
        bool toast_rb = false;
        bool badge_to_apply = false;
        char badge_buf[16]{};
        int badge_icon = 0;
        uint32_t badge_rgb = 0;
        float badge_dur = 3.2F;
        bool peek_to_apply = false;
        float peek_dur = 6.0F;
        bool dice_to_apply = false;
        PendingDice dice_req{};
        bool boop_to_apply = false;
        bool laser_to_apply = false, laser_on = false, laser_auto = false;
        float laser_x = 180.0F, laser_y = 160.0F, laser_dur = 5.5F;
        bool treat_to_apply = false;
        int treat_kind = 0;
        int acc_to_apply = -1;
        bool fx_to_apply = false;
        int fx_kind = 0;
        float fx_dur = 6.5F;
        {
            const std::lock_guard<std::mutex> lock(self->mutex_);
            look = self->mind_.look(now);
            is_talking = self->mind_.is_talking(now);
            std::swap(pet, self->pet_);
            std::swap(poked, self->poked_);
            if (self->coat_dirty_) {
                coat_to_apply = self->coat_;
                self->coat_dirty_ = false;
            }
            if (self->costume_dirty_) {
                costume_to_apply = self->costume_;
                self->costume_dirty_ = false;
            }
            if (self->costume_color_dirty_) {
                costume_color_to_apply = self->costume_color_;
                self->costume_color_dirty_ = false;
            }
            if (self->toast_dirty_) {
                toast_to_apply = true;
                toast_rgb = self->toast_rgb_;
                toast_prog = self->toast_progress_;
                toast_dur = self->toast_duration_;
                toast_rb = self->toast_rainbow_;
                self->toast_dirty_ = false;
            }
            if (self->badge_dirty_) {
                badge_to_apply = true;
                for (size_t i = 0; i < sizeof(badge_buf); ++i) {
                    badge_buf[i] = self->badge_text_[i];
                }
                badge_icon = self->badge_icon_;
                badge_rgb = self->badge_rgb_;
                badge_dur = self->badge_duration_;
                self->badge_dirty_ = false;
            }
            if (self->clock_peek_dirty_) {
                peek_to_apply = true;
                peek_dur = self->clock_peek_duration_;
                self->clock_peek_dirty_ = false;
            }
            if (self->dice_dirty_) {
                dice_to_apply = true;
                dice_req = self->pending_dice_;
                self->dice_dirty_ = false;
            }
            if (self->boop_dirty_) {
                boop_to_apply = true;
                self->boop_dirty_ = false;
            }
            if (self->laser_dirty_) {
                laser_to_apply = true;
                laser_on = self->laser_on_;
                laser_auto = self->laser_auto_;
                laser_x = self->laser_x_;
                laser_y = self->laser_y_;
                laser_dur = self->laser_dur_;
                self->laser_dirty_ = false;
            }
            if (self->treat_dirty_) {
                treat_to_apply = true;
                treat_kind = self->treat_kind_;
                self->treat_dirty_ = false;
            }
            if (self->accessory_dirty_) {
                acc_to_apply = self->accessory_;
                self->accessory_dirty_ = false;
            }
            if (self->fx_dirty_) {
                fx_to_apply = true;
                fx_kind = self->fx_kind_;
                fx_dur = self->fx_dur_;
                self->fx_dirty_ = false;
            }
            if (self->is_touched_ || std::fabs(self->lean_) < 0.15F) {
                face_look(self->touch_x_ / 180.0F - 1.0F, self->touch_y_ / 180.0F - 1.0F, self->is_touched_);
            } else {
                face_look(self->lean_ * 1.4F, std::fabs(self->lean_) * 0.4F, true);
            }
        }
        if (coat_to_apply >= 0) {
            face_coat(coat_to_apply);
        }
        if (costume_to_apply >= 0) {
            face_costume(costume_to_apply);
        }
        if (costume_color_to_apply >= 0) {
            face_costume_color(costume_color_to_apply);
        }
        if (toast_to_apply) {
            face_toast(toast_rgb, toast_prog, toast_dur, toast_rb ? 1 : 0);
        }
        if (badge_to_apply) {
            face_badge_icon(badge_buf, badge_icon, badge_rgb, badge_dur);
        }
        if (peek_to_apply) {
            face_clock_peek(peek_dur);
        }
        if (dice_to_apply) {
            int vals[FACE_MAX_DICE]{};
            for (int i = 0; i < dice_req.n_shown && i < FACE_MAX_DICE; ++i) {
                vals[i] = dice_req.values[i];
            }
            face_roll_dice_many(dice_req.sides, vals, dice_req.kept,
                                dice_req.n_shown, dice_req.total_count, dice_req.flags, dice_req.seed);
            turbo_dice = dice_req.n_shown;
            turbo_frames = 0;
            turbo_draw_ms = 0;
            turbo_prep_ms = 0;
            turbo_bands_ms = 0;
            turbo_bands_sum = 0;
            turbo_start_us = start_us;
        }
        if (boop_to_apply) {
            face_boop();
        }
        if (laser_to_apply) {
            if (laser_auto && laser_on) face_laser_auto(laser_dur);
            else face_laser(laser_x, laser_y, laser_on ? 1 : 0);
        }
        if (treat_to_apply) {
            face_treat(treat_kind);
        }
        if (acc_to_apply >= 0) {
            face_accessory(acc_to_apply);
        }
        if (fx_to_apply) {
            face_weather_fx(fx_kind, fx_dur);
        }
        face_simon(self->simon_active_.load() ? 1 : 0, self->simon_lit_.load(), self->simon_flash_.load());
        face_ambient(self->ambient_mode_.load());
        face_clock_mode(self->clock_mode_.load());
        if (self->clock_hour_.load() >= 0) {
            face_clock(self->clock_hour_.load(), self->clock_minute_.load(), self->clock_show_.load() ? 1 : 0);
        }
        face_expression(look.expression);
        face_talk(look.talk, look.shape);
        face_hear(look.hear);
        if (pet > 0) {
            face_pet(pet);
        }
        if (poked) {
            face_poke();
        }
        face_timer_detail(self->timer_progress_.load(), self->timer_remaining_sec_.load(),
                          self->timer_urgent_.load() ? 1 : 0);
        face_status(self->connecting_.load() ? 1 : 0);
        const float raw_dt = static_cast<float>(start_us - last_us) / 1.0e6F;
        // Cap single-frame awake dt spikes to avoid visual jumps after brief Wi-Fi/audio preemption.
        const float step_dt = (look.expression == FACE_ASLEEP) ? std::min(raw_dt, 0.10F) : std::min(raw_dt, 0.065F);
        face_step(step_dt);
        last_us = start_us;
        face_prepare();
        const int64_t after_prep_us = esp_timer_get_time();

        const bool turbo = (face_dice_turbo() != 0);
        const uint64_t dirty_mask = turbo ? face_turbo_dirty_bands() : ~0ULL;
        int band_count = 0;
        if (turbo && dirty_mask != ~0ULL) {
            for (int b = 0; b < BANDS; ++b) {
                if ((dirty_mask >> b) & 1ULL) {
                    self->dirty_bands_[band_count++] = b;
                }
            }
            self->help_stop_ = 0;  // Core 0 draws dirty bands directly; Core 1 stays free for FaceSend + afe_feed.
        } else {
            for (int b = 0; b < BANDS; ++b) {
                self->dirty_bands_[b] = b;
            }
            band_count = BANDS;
            self->help_stop_ = HELP_STOP_BAND;
        }
        if (band_count > 0) {
            self->next_band_.store(0, std::memory_order_release);
            if (self->help_stop_ > 0) {
                self->help_state_.store(1, std::memory_order_release);
                xTaskNotifyGive(static_cast<TaskHandle_t>(self->help_task_));
            }
            self->draw_bands(0, band_count);
            if (self->help_stop_ > 0) {
                int expected = 1;
                if (!self->help_state_.compare_exchange_strong(expected, 0, std::memory_order_acq_rel)) {
                    // Helper entered this frame (state 1 -> 2), so wait until it finishes touching shapes[]/pts[].
                    xSemaphoreTake(static_cast<SemaphoreHandle_t>(self->help_done_), portMAX_DELAY);
                }
            }
        }
        const int64_t after_wait_us = esp_timer_get_time();

        self->follow_mouth(is_talking ? face_mouth() : -1.0F, now);
        const auto spent_ms = static_cast<uint32_t>((after_wait_us - start_us) / 1000);
        const auto prep_ms = static_cast<uint32_t>((after_prep_us - start_us) / 1000);
        const auto bands_ms = static_cast<uint32_t>((after_wait_us - after_prep_us) / 1000);
        if (frames++ == 0) {
            since_us = start_us;
            drawing_ms = 0;
            max_frame_ms = 0;
        }
        drawing_ms += spent_ms;
        if (spent_ms > max_frame_ms) max_frame_ms = spent_ms;
        if (frames == SPEED_FRAMES) {
            ESP_LOGI(TAG, "%.0f frames a second, %d ms to draw one (max %d ms)",
                     static_cast<float>(frames) * 1.0e6F / static_cast<float>(after_wait_us - since_us),
                     static_cast<int>(drawing_ms / frames),
                     static_cast<int>(max_frame_ms));
            frames = 0;
        }
        // Pace 3D dice turbo tumble at 16 ms (~60 Hz cap), asleep at ~12 fps, awake at 30 fps.
        if (turbo) {
            if (turbo_frames++ == 0) {
                turbo_start_us = start_us;
                turbo_draw_ms = 0;
                turbo_prep_ms = 0;
                turbo_bands_ms = 0;
                turbo_bands_sum = 0;
            }
            turbo_draw_ms += spent_ms;
            turbo_prep_ms += prep_ms;
            turbo_bands_ms += bands_ms;
            turbo_bands_sum += static_cast<uint32_t>(band_count);
        } else if (was_turbo && turbo_frames > 0) {
            const float secs = std::max(0.001F, static_cast<float>(after_wait_us - turbo_start_us) / 1.0e6F);
            ESP_LOGI(TAG, "3D dice turbo (%d dice): %.0f frames a second, %d ms/frame (prep=%d draw=%d bands=%d)",
                     turbo_dice, static_cast<float>(turbo_frames) / secs,
                     static_cast<int>(turbo_draw_ms / turbo_frames),
                     static_cast<int>(turbo_prep_ms / turbo_frames),
                     static_cast<int>(turbo_bands_ms / turbo_frames),
                     static_cast<int>(turbo_bands_sum / turbo_frames));
            turbo_frames = 0;
        }
        was_turbo = turbo;
        // Cap turbo 3D dice at ~41 Hz with a 4 ms floor yield so Core 0 networking/audio never starves.
        const uint32_t target_frame_ms = turbo ? 24U : ((look.expression == FACE_ASLEEP) ? 83U : FRAME_MS);
        const uint32_t min_yield_ms = turbo ? 4U : 1U;
        const uint32_t sleep_ms = (spent_ms + min_yield_ms < target_frame_ms) ? (target_frame_ms - spent_ms) : min_yield_ms;
        vTaskDelay(pdMS_TO_TICKS(sleep_ms));
    }
}

// Writes to the log how the mouth moved, because a log can't show the screen.
void FacePlayer::follow_mouth(float open, uint64_t now)
{
    if (open < 0) {
        if (frames_ > 0) {
            const float seconds = std::max(0.001F, static_cast<float>(now - talk_start_ms_) / 1000.0F);
            ESP_LOGI(TAG, "Spoke for %.1f s: the mouth opened %d times, up to %d pixels, at %.0f frames a second",
                     seconds, openings_, static_cast<int>(widest_), static_cast<float>(frames_) / seconds);
            frames_ = 0;
        }
        return;
    }
    if (frames_++ == 0) {
        talk_start_ms_ = now;
        openings_ = 0;
        widest_ = 0;
        mouth_is_open_ = false;
    }
    widest_ = std::max(widest_, open);
    if (!mouth_is_open_ && open > 11.0F) {
        mouth_is_open_ = true;
        openings_++;
    } else if (mouth_is_open_ && open < 7.0F) {
        mouth_is_open_ = false;
    }
}
