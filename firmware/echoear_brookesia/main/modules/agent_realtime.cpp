#include "sdkconfig.h"
#include "agent_realtime.hpp"
#include "face/face_player.hpp"
#include "brookesia/agent_helper/manager.hpp"
#include "esp_log.h"
#include "brookesia/lib_utils/task_scheduler.hpp"
#include "cJSON.h"
#include "esp_timer.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "mbedtls/base64.h"
#include <cstring>

#define TAG "RealTimeAgent"

// Buffer sizes for Base64 encode/decode (allocated in PSRAM)
// Audio frame: 24kHz * 16bit * 1ch * 60ms = 2880 bytes raw
// Base64 expands 3:4, so 2880 -> 3840 chars + null
// JSON overhead: ~80 chars for {"type":"input_audio_buffer.append","audio":"..."}
#define AUDIO_FRAME_MAX_SIZE      4096
#define BASE64_BUF_SIZE           (AUDIO_FRAME_MAX_SIZE * 4 / 3 + 4)
#define JSON_ACCUMULATOR_MAX_SIZE (128 * 1024)          // Guard against unbounded WS text accumulation
#define DECODE_BUF_SIZE           esp_brookesia::agent::compute_base64_decode_buf_size(JSON_ACCUMULATOR_MAX_SIZE)
#define JSON_SEND_BUF_SIZE        (BASE64_BUF_SIZE + 128)  // Base64 + JSON wrapper
#define WS_AUDIO_SEND_TIMEOUT_MS  50
#define WS_CTRL_SEND_TIMEOUT_MS   2000
#define PLAYBACK_END_PADDING_MS   500ULL
#define AUDIO_IDLE_WATCHDOG_MS    2000ULL

namespace esp_brookesia::agent {

namespace {
template <typename T>
auto ws_event_is_fin(const T *d, int) -> decltype(d->fin, bool()) {
    return d->fin;
}
template <typename T>
bool ws_event_is_fin(const T *, long) {
    return true;
}

constexpr bool is_barge_in_enabled() {
#ifdef CONFIG_EXAMPLE_AGENTS_REALTIME_ENABLE_BARGE_IN
    return CONFIG_EXAMPLE_AGENTS_REALTIME_ENABLE_BARGE_IN != 0;
#else
    return true;
#endif
}

constexpr bool is_hardware_aec_active() {
#if defined(CONFIG_IDF_TARGET_ESP32) || defined(CONFIG_IDF_TARGET_ESP32S3) || defined(CONFIG_IDF_TARGET_ESP32P4)
#ifdef CONFIG_BROOKESIA_HAL_ADAPTOR_AUDIO_CODEC_RECORDER_MIC_LAYOUT
    return mic_layout_has_reference_channel(CONFIG_BROOKESIA_HAL_ADAPTOR_AUDIO_CODEC_RECORDER_MIC_LAYOUT);
#else
    return false;
#endif
#else
    return false;
#endif
}

constexpr const char *FACE_INSTRUCTIONS =
    " You have a kitten's face on a small round screen. Start every answer by calling show_feeling once with the "
    "feeling that fits what you are about to say, and give your spoken answer in the same response. "
    "Never mention the function or read the feeling out.";

#if CONFIG_EXAMPLE_KITTEN_VOICE
constexpr const char *KITTEN_INSTRUCTIONS =
    " Talk like a playful little kitten: a bright, light and lively voice, warm and curious, with a small giggle or a "
    "soft mew now and then. Be gentle when the subject is sad or serious. Always stay easy to understand, and put a "
    "helpful answer before the play.";
#endif

constexpr const char *FACE_TOOLS = R"([{
    "type": "function",
    "name": "show_feeling",
    "description": "Shows a feeling on your face while you speak.",
    "parameters": {
        "type": "object",
        "properties": {
            "feeling": {
                "type": "string",
                "enum": ["neutral", "happy", "giggling", "loving", "shy", "excited", "proud", "smug", "winking", "silly",
                         "yummy", "surprised", "curious", "thinking", "confused", "dizzy", "sleepy", "sad", "crying",
                         "worried", "grumpy"]
            }
        },
        "required": ["feeling"]
    }
}])";

const char *cjson_str_or_empty(const cJSON *obj, const char *key) {
    if (!obj || !key) {
        return "";
    }
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (item && cJSON_IsString(item) && item->valuestring) {
        return item->valuestring;
    }
    return "";
}
} // namespace

RealTimeAgent::RealTimeAgent()
    : Base(
        AgentAttributes{
            .name = "RealTimeAgent",
            .operation_timeout = {
                .activate = 60000,
                .start = 10000,
                .sleep = 5000,
                .wake_up = 5000,
            },
            .support_general_functions = {},
            .support_general_events = {
                helper::Manager::AgentGeneralEvent::SpeakingStatusChanged,
                helper::Manager::AgentGeneralEvent::ListeningStatusChanged,
                helper::Manager::AgentGeneralEvent::EmoteGot
            }
        },
        AudioConfig{
            .encoder = {
                .type = service::helper::Audio::CodecFormat::PCM,
                .general = {
                    .channels = 1,
                    .sample_bits = 16,
                    .sample_rate = 24000,
                    .frame_duration = 60,
                }
            },
            .decoder = {
                .type = service::helper::Audio::CodecFormat::PCM,
                .general = {
                    .channels = 1,
                    .sample_bits = 16,
                    .sample_rate = 24000,
                    .frame_duration = 60,
                }
            }
        }
    )
    , playback_watchdog_(PlaybackWatchdog::Config{
        .sample_rate_hz = 24000,
        .bytes_per_sample = 2,
        .end_padding_ms = PLAYBACK_END_PADDING_MS,
        .idle_watchdog_ms = AUDIO_IDLE_WATCHDOG_MS,
    })
    , ws_rx_accumulator_(JSON_ACCUMULATOR_MAX_SIZE)
{
    ws_send_mutex_ = xSemaphoreCreateMutex();
    playback_mutex_ = xSemaphoreCreateMutex();
}

RealTimeAgent::~RealTimeAgent()
{
    is_ws_connected_.store(false);
    session_configured_.store(false);
    is_active_.store(false);
    is_speaking_.store(false);

    if (playback_timer_) {
        esp_timer_stop(playback_timer_);
        esp_timer_delete(playback_timer_);
        playback_timer_ = nullptr;
    }
    if (ws_client_) {
        esp_websocket_client_stop(ws_client_);
        esp_websocket_client_destroy(ws_client_);
        ws_client_ = nullptr;
    }
    free_psram_buffers();
    if (ws_send_mutex_) {
        vSemaphoreDelete(ws_send_mutex_);
        ws_send_mutex_ = nullptr;
    }
    if (playback_mutex_) {
        vSemaphoreDelete(playback_mutex_);
        playback_mutex_ = nullptr;
    }
}

void RealTimeAgent::free_psram_buffers()
{
    if (base64_buf_) {
        heap_caps_free(base64_buf_);
        base64_buf_ = nullptr;
        base64_buf_size_ = 0;
    }
    if (decode_buf_) {
        heap_caps_free(decode_buf_);
        decode_buf_ = nullptr;
        decode_buf_size_ = 0;
    }
    if (json_send_buf_) {
        heap_caps_free(json_send_buf_);
        json_send_buf_ = nullptr;
        json_send_buf_size_ = 0;
    }
}

void RealTimeAgent::playback_timer_callback(void *arg)
{
    RealTimeAgent *agent = static_cast<RealTimeAgent *>(arg);
    if (agent) {
        agent->on_playback_timer();
    }
}

void RealTimeAgent::on_playback_timer()
{
    if (!is_active_.load()) {
        return;
    }
    if (playback_mutex_ && xSemaphoreTake(playback_mutex_, portMAX_DELAY) != pdTRUE) {
        return;
    }
    if (!is_active_.load()) {
        if (playback_mutex_) {
            xSemaphoreGive(playback_mutex_);
        }
        return;
    }

    const uint64_t now_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
    const auto outcome = playback_watchdog_.evaluate_timer(now_ms);
    if (outcome.action == PlaybackWatchdog::TimerOutcome::Action::ResetSpeaking) {
        if (outcome.watchdog_expired) {
            ESP_LOGW(TAG, "Audio idle watchdog timeout (response.done missing), resetting speaking state");
        } else {
            ESP_LOGI(TAG, "Playback timeout, resetting speaking state");
        }
        reset_speaking_state();
    } else if (outcome.action == PlaybackWatchdog::TimerOutcome::Action::Rearm && playback_timer_) {
        esp_timer_stop(playback_timer_);
        esp_timer_start_once(playback_timer_, ms_to_us_saturating(outcome.delay_ms));
    }

    if (playback_mutex_) {
        xSemaphoreGive(playback_mutex_);
    }
}

void RealTimeAgent::handle_fatal_error(const char *reason)
{
    const bool already_fatal = fatal_error_.exchange(true);
    is_ws_connected_.store(false);
    session_configured_.store(false);

    if (playback_mutex_ && xSemaphoreTake(playback_mutex_, pdMS_TO_TICKS(100)) == pdTRUE) {
        if (playback_timer_) {
            esp_timer_stop(playback_timer_);
        }
        playback_watchdog_.reset();
        if (is_speaking_.exchange(false) || is_speaking()) {
            set_speaking(false);
        }
        set_listening(false);
        xSemaphoreGive(playback_mutex_);
    } else {
        if (playback_timer_) {
            esp_timer_stop(playback_timer_);
        }
        is_speaking_.store(false);
    }

    if (already_fatal) {
        return;
    }

    ESP_LOGE(TAG, "Fatal non-retryable OpenAI error (%s); stopping agent to avoid reconnect storm",
             reason ? reason : "unknown");

    if (ws_client_) {
        // Defer auto-reconnect while stopping the WebSocket client off the WS event task.
        esp_websocket_client_set_reconnect_timeout(ws_client_, 60 * 60 * 1000);
    }

    auto scheduler = get_task_scheduler();
    if (scheduler) {
        scheduler->post([this]() {
            if (!fatal_error_.load() || !is_active_.load()) {
                return;
            }
            if (helper::Manager::is_running()) {
                helper::Manager::call_function_async(
                    helper::Manager::FunctionId::TriggerGeneralAction,
                    BROOKESIA_DESCRIBE_TO_STR(GeneralAction::Stop)
                );
            } else {
                on_shutdown();
            }
        });
    }
}

bool RealTimeAgent::on_activate()
{
    ESP_LOGI(TAG, "Activating RealTimeAgent (direct OpenAI connection)...");

    if (!ws_send_mutex_) {
        ws_send_mutex_ = xSemaphoreCreateMutex();
    }
    if (!playback_mutex_) {
        playback_mutex_ = xSemaphoreCreateMutex();
    }
    if (!ws_send_mutex_ || !playback_mutex_) {
        ESP_LOGE(TAG, "Failed to create FreeRTOS mutexes");
        return false;
    }

    is_ws_connected_.store(false);
    session_configured_.store(false);
    is_speaking_.store(false);
    is_active_.store(false);
    fatal_error_.store(false);
    last_audio_recv_time_.store(0);

    if (playback_mutex_ && xSemaphoreTake(playback_mutex_, portMAX_DELAY) == pdTRUE) {
        if (playback_timer_) {
            esp_timer_stop(playback_timer_);
        }
        playback_watchdog_.reset();
        xSemaphoreGive(playback_mutex_);
    }

    if (ws_client_) {
        esp_websocket_client_handle_t old_client = nullptr;
        xSemaphoreTake(ws_send_mutex_, portMAX_DELAY);
        old_client = ws_client_;
        ws_client_ = nullptr;
        xSemaphoreGive(ws_send_mutex_);
        if (old_client) {
            esp_websocket_client_stop(old_client);
            esp_websocket_client_destroy(old_client);
        }
    }

    xSemaphoreTake(ws_send_mutex_, portMAX_DELAY);
    free_psram_buffers();
    ws_rx_accumulator_.reset();
    xSemaphoreGive(ws_send_mutex_);

    // Validate API key before allocating buffers or opening a connection
    std::string api_key;
#ifdef CONFIG_EXAMPLE_AGENTS_REALTIME_API_KEY
    api_key = CONFIG_EXAMPLE_AGENTS_REALTIME_API_KEY;
#endif
    if (api_key.empty() || api_key == "sk-proj-xxx") {
        ESP_LOGE(TAG, "OpenAI API key is not configured! Set CONFIG_EXAMPLE_AGENTS_REALTIME_API_KEY via idf.py menuconfig.");
        return false;
    }

    // Allocate reusable buffers in PSRAM to avoid heap fragmentation
    base64_buf_size_ = BASE64_BUF_SIZE;
    base64_buf_ = (char *)heap_caps_malloc(base64_buf_size_, MALLOC_CAP_SPIRAM);
    if (!base64_buf_) {
        ESP_LOGE(TAG, "Failed to allocate base64 encode buffer in PSRAM");
        free_psram_buffers();
        return false;
    }

    decode_buf_size_ = DECODE_BUF_SIZE;
    decode_buf_ = (uint8_t *)heap_caps_malloc(decode_buf_size_, MALLOC_CAP_SPIRAM);
    if (!decode_buf_) {
        ESP_LOGE(TAG, "Failed to allocate base64 decode buffer in PSRAM");
        free_psram_buffers();
        return false;
    }

    json_send_buf_size_ = JSON_SEND_BUF_SIZE;
    json_send_buf_ = (char *)heap_caps_malloc(json_send_buf_size_, MALLOC_CAP_SPIRAM);
    if (!json_send_buf_) {
        ESP_LOGE(TAG, "Failed to allocate JSON send buffer in PSRAM");
        free_psram_buffers();
        return false;
    }

    // Build the WebSocket URI with model parameter (stored as member for lifetime)
    ws_uri_ = "wss://api.openai.com/v1/realtime?model=";
#ifdef CONFIG_EXAMPLE_AGENTS_REALTIME_MODEL
    ws_uri_ += CONFIG_EXAMPLE_AGENTS_REALTIME_MODEL;
#else
    ws_uri_ += "gpt-realtime-1.5";
#endif

    // Build authorization headers (stored as member for lifetime)
    auth_header_ = "Authorization: Bearer " + api_key + "\r\n";

    ESP_LOGI(TAG, "Connecting to: %s (hardware_aec=%s, barge_in=%s)",
             ws_uri_.c_str(),
             is_hardware_aec_active() ? "true" : "false",
             is_barge_in_enabled() ? "true" : "false");
    ESP_LOGI(TAG, "Free heap: %lu, PSRAM: %lu",
        (unsigned long)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
        (unsigned long)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));

    // Setup WebSocket client configuration for direct TLS connection
    esp_websocket_client_config_t ws_cfg = {};
    ws_cfg.uri = ws_uri_.c_str();
    ws_cfg.headers = auth_header_.c_str();
    ws_cfg.crt_bundle_attach = esp_crt_bundle_attach;
    ws_cfg.buffer_size = 8192;          // Larger buffer for TLS + JSON payloads
    ws_cfg.task_stack = 16384;          // TLS handshake needs ~12-16KB stack
    ws_cfg.network_timeout_ms = 30000;  // 30s timeout for TLS handshake
    ws_cfg.reconnect_timeout_ms = 5000; // Retry after 5s on disconnect

    ws_client_ = esp_websocket_client_init(&ws_cfg);
    if (!ws_client_) {
        ESP_LOGE(TAG, "Failed to initialize WebSocket client");
        free_psram_buffers();
        return false;
    }

    esp_websocket_register_events(ws_client_, WEBSOCKET_EVENT_ANY, websocket_event_handler, this);

    if (!playback_timer_) {
        esp_timer_create_args_t timer_args = {
            .callback = &RealTimeAgent::playback_timer_callback,
            .arg = this,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "playback_timer",
            .skip_unhandled_events = true
        };
        if (esp_timer_create(&timer_args, &playback_timer_) != ESP_OK) {
            ESP_LOGE(TAG, "Failed to create playback timer");
            playback_timer_ = nullptr;
        }
    }

    is_active_.store(true);
    trigger_general_event(GeneralEvent::Activated);
    return true;
}

bool RealTimeAgent::on_startup()
{
    ESP_LOGI(TAG, "Starting RealTimeAgent...");

    is_active_.store(true);
    if (ws_client_ && !fatal_error_.load()) {
        esp_websocket_client_start(ws_client_);
    }

    set_listening(true);
    trigger_general_event(GeneralEvent::Started);
    return true;
}

void RealTimeAgent::on_shutdown()
{
    ESP_LOGI(TAG, "Shutting down RealTimeAgent...");

    is_ws_connected_.store(false);
    session_configured_.store(false);
    is_active_.store(false);
    is_speaking_.store(false);

    if (playback_mutex_ && xSemaphoreTake(playback_mutex_, portMAX_DELAY) == pdTRUE) {
        if (playback_timer_) {
            esp_timer_stop(playback_timer_);
        }
        playback_watchdog_.reset();
        xSemaphoreGive(playback_mutex_);
    } else if (playback_timer_) {
        esp_timer_stop(playback_timer_);
    }

    esp_websocket_client_handle_t client_to_stop = nullptr;
    if (ws_send_mutex_) {
        xSemaphoreTake(ws_send_mutex_, portMAX_DELAY);
        client_to_stop = ws_client_;
        ws_client_ = nullptr;
        xSemaphoreGive(ws_send_mutex_);
    } else {
        client_to_stop = ws_client_;
        ws_client_ = nullptr;
    }

    if (client_to_stop) {
        esp_websocket_client_stop(client_to_stop);
        esp_websocket_client_destroy(client_to_stop);
    }

    if (ws_send_mutex_) {
        xSemaphoreTake(ws_send_mutex_, portMAX_DELAY);
        free_psram_buffers();
        ws_rx_accumulator_.reset();
        xSemaphoreGive(ws_send_mutex_);
    } else {
        free_psram_buffers();
        ws_rx_accumulator_.reset();
    }

    trigger_general_event(GeneralEvent::Stopped);
}

bool RealTimeAgent::on_sleep()
{
    ESP_LOGI(TAG, "Sleeping RealTimeAgent...");
    if (playback_mutex_ && xSemaphoreTake(playback_mutex_, portMAX_DELAY) == pdTRUE) {
        if (playback_timer_) {
            esp_timer_stop(playback_timer_);
        }
        playback_watchdog_.reset();
        is_speaking_.store(false);
        xSemaphoreGive(playback_mutex_);
    } else {
        if (playback_timer_) {
            esp_timer_stop(playback_timer_);
        }
        is_speaking_.store(false);
    }
    trigger_general_event(GeneralEvent::Slept);
    return true;
}

bool RealTimeAgent::on_wakeup()
{
    ESP_LOGI(TAG, "Waking up RealTimeAgent...");
    trigger_general_event(GeneralEvent::Awake);
    return true;
}

bool RealTimeAgent::send_session_update()
{
    if (!is_ws_connected_.load() || fatal_error_.load() || !ws_client_) {
        return false;
    }

    const char *voice = "alloy";
    std::string instructions = "You are a helpful assistant on a small IoT device. Keep responses concise.";
#ifdef CONFIG_EXAMPLE_AGENTS_REALTIME_VOICE
    voice = CONFIG_EXAMPLE_AGENTS_REALTIME_VOICE;
#endif
#ifdef CONFIG_EXAMPLE_AGENTS_REALTIME_SYSTEM_PROMPT
    instructions = CONFIG_EXAMPLE_AGENTS_REALTIME_SYSTEM_PROMPT;
#endif

    cJSON *root = cJSON_CreateObject();
    cJSON *session = cJSON_CreateObject();
    cJSON *audio = cJSON_CreateObject();
    cJSON *input = cJSON_CreateObject();
    cJSON *input_format = cJSON_CreateObject();
    cJSON *turn_detection = cJSON_CreateObject();
    cJSON *output = cJSON_CreateObject();
    cJSON *output_format = cJSON_CreateObject();
    if (!root || !session || !audio || !input || !input_format || !turn_detection || !output || !output_format) {
        cJSON_Delete(root);
        cJSON_Delete(session);
        cJSON_Delete(audio);
        cJSON_Delete(input);
        cJSON_Delete(input_format);
        cJSON_Delete(turn_detection);
        cJSON_Delete(output);
        cJSON_Delete(output_format);
        ESP_LOGE(TAG, "Failed to allocate session.update JSON");
        return false;
    }

    cJSON_AddStringToObject(root, "type", "session.update");

    cJSON_AddStringToObject(session, "type", "realtime");  // Required for GA API
#if CONFIG_EXAMPLE_KITTEN_VOICE
    instructions += KITTEN_INSTRUCTIONS;
#endif
    if (FacePlayer::get_instance().is_available()) {
        instructions += FACE_INSTRUCTIONS;
        cJSON_AddItemToObject(session, "tools", cJSON_Parse(FACE_TOOLS));
    }
    cJSON_AddStringToObject(session, "instructions", instructions.c_str());

    // audio.input
    cJSON_AddStringToObject(input_format, "type", "audio/pcm");
    cJSON_AddNumberToObject(input_format, "rate", 24000);
    cJSON_AddItemToObject(input, "format", input_format);

    cJSON_AddStringToObject(turn_detection, "type", "server_vad");
    cJSON_AddNumberToObject(turn_detection, "threshold", 0.5);
    cJSON_AddNumberToObject(turn_detection, "prefix_padding_ms", 300);
    cJSON_AddNumberToObject(turn_detection, "silence_duration_ms", 500);
    cJSON_AddItemToObject(input, "turn_detection", turn_detection);
    cJSON_AddItemToObject(audio, "input", input);

    // audio.output
    cJSON_AddStringToObject(output_format, "type", "audio/pcm");
    cJSON_AddNumberToObject(output_format, "rate", 24000);
    cJSON_AddItemToObject(output, "format", output_format);
    cJSON_AddStringToObject(output, "voice", voice);
    if (VOICE_PITCH_PERCENT > 100) {
        // Raising the pitch makes the speech faster, so ask for slower speech. The result is a little lively.
        static constexpr int LIVELY_PERCENT = 106;
        cJSON_AddNumberToObject(output, "speed", (LIVELY_PERCENT * 100 / VOICE_PITCH_PERCENT) / 100.0);
    }
    cJSON_AddItemToObject(audio, "output", output);

    cJSON_AddItemToObject(session, "audio", audio);
    cJSON_AddItemToObject(root, "session", session);

    char *json_str = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!json_str) {
        ESP_LOGE(TAG, "Failed to serialize session.update JSON");
        return false;
    }

    ESP_LOGI(TAG, "Sending session.update (%d bytes)", (int)strlen(json_str));
    const bool sent = send_control(json_str);
    if (sent) {
        session_configured_.store(true);
    }
    cJSON_free(json_str);
    return sent;
}

bool RealTimeAgent::send_control(const char *json)
{
    if (ws_send_mutex_ && xSemaphoreTake(ws_send_mutex_, pdMS_TO_TICKS(WS_CTRL_SEND_TIMEOUT_MS)) != pdTRUE) {
        ESP_LOGE(TAG, "Timed out waiting to send a control message");
        return false;
    }
    int sent = -1;
    if (is_ws_connected_.load() && !fatal_error_.load() && ws_client_) {
        sent = esp_websocket_client_send_text(
            ws_client_, json, (int)strlen(json), pdMS_TO_TICKS(WS_CTRL_SEND_TIMEOUT_MS)
        );
        if (sent < 0) {
            ESP_LOGE(TAG, "Failed to send a control message: %d", sent);
        }
    }
    if (ws_send_mutex_) {
        xSemaphoreGive(ws_send_mutex_);
    }
    return sent >= 0;
}

// The assistant chose a feeling for its face.
void RealTimeAgent::show_feeling(const cJSON *item)
{
    if (strcmp(cjson_str_or_empty(item, "type"), "function_call") != 0 ||
            strcmp(cjson_str_or_empty(item, "name"), "show_feeling") != 0) {
        return;
    }
    cJSON *arguments = cJSON_Parse(cjson_str_or_empty(item, "arguments"));
    const char *feeling = cjson_str_or_empty(arguments, "feeling");
    const bool known = FacePlayer::get_instance().feel(feeling);
    ESP_LOGI(TAG, "Feeling: %s%s", feeling, known ? "" : " (unknown)");
    cJSON_Delete(arguments);
}

// Every call needs a result. If the assistant only chose a feeling and said nothing, it is asked to go on.
void RealTimeAgent::finish_feeling_calls(const cJSON *response)
{
    if (strcmp(cjson_str_or_empty(response, "status"), "completed") != 0) {
        return;
    }
    bool has_call = false;
    bool has_message = false;
    const cJSON *item = nullptr;
    cJSON_ArrayForEach(item, cJSON_GetObjectItemCaseSensitive(response, "output")) {
        const char *item_type = cjson_str_or_empty(item, "type");
        has_message = has_message || strcmp(item_type, "message") == 0;
        if (strcmp(item_type, "function_call") != 0) {
            continue;
        }
        has_call = true;
        cJSON *root = cJSON_CreateObject();
        cJSON *result = cJSON_AddObjectToObject(root, "item");
        cJSON_AddStringToObject(root, "type", "conversation.item.create");
        cJSON_AddStringToObject(result, "type", "function_call_output");
        cJSON_AddStringToObject(result, "call_id", cjson_str_or_empty(item, "call_id"));
        cJSON_AddStringToObject(result, "output", "Shown. Go on with your spoken answer if you have not given it yet.");
        char *json = cJSON_PrintUnformatted(root);
        cJSON_Delete(root);
        if (json) {
            send_control(json);
            cJSON_free(json);
        }
    }
    silent_answers_ = (has_call && !has_message) ? silent_answers_ + 1 : 0;
    if (silent_answers_ > 0 && silent_answers_ < 3) {
        send_control("{\"type\":\"response.create\"}");
    }
}

bool RealTimeAgent::encode_and_send_audio(const uint8_t *data, size_t len)
{
    if (!is_ws_connected_.load() || !session_configured_.load() || fatal_error_.load() || !data || len == 0) {
        // Silently drop — don't log here to avoid flooding the console
        return false;
    }

    if (ws_send_mutex_ && xSemaphoreTake(ws_send_mutex_, pdMS_TO_TICKS(WS_AUDIO_SEND_TIMEOUT_MS)) != pdTRUE) {
        return false;
    }

    bool ok = false;
    if (is_ws_connected_.load() && session_configured_.load() && !fatal_error_.load() &&
        ws_client_ && base64_buf_ && json_send_buf_) {
        // Base64 encode the raw PCM data
        size_t b64_len = 0;
        int ret = mbedtls_base64_encode(
            (unsigned char *)base64_buf_, base64_buf_size_, &b64_len,
            data, len
        );
        if (ret != 0) {
            ESP_LOGE(TAG, "Base64 encode failed: %d", ret);
        } else {
            // Build JSON: {"type":"input_audio_buffer.append","audio":"<base64>"}
            int json_len = snprintf(json_send_buf_, json_send_buf_size_,
                "{\"type\":\"input_audio_buffer.append\",\"audio\":\"%.*s\"}",
                (int)b64_len, base64_buf_);

            if (json_len <= 0 || (size_t)json_len >= json_send_buf_size_) {
                ESP_LOGE(TAG, "JSON buffer overflow: %d >= %d", json_len, (int)json_send_buf_size_);
            } else {
                int sent = esp_websocket_client_send_text(
                    ws_client_, json_send_buf_, json_len, pdMS_TO_TICKS(WS_AUDIO_SEND_TIMEOUT_MS)
                );
                ok = (sent >= 0);
            }
        }
    }

    if (ws_send_mutex_) {
        xSemaphoreGive(ws_send_mutex_);
    }
    return ok;
}

bool RealTimeAgent::on_encoder_data_ready(const uint8_t *data, size_t data_size)
{
    FacePlayer::get_instance().hear(data, data_size);
    if (should_drop_mic_while_speaking(
            is_speaking_.load() || is_speaking(),
            is_barge_in_enabled(),
            is_hardware_aec_active())) {
        // Discard microphone audio during playback when hardware AEC barge-in is inactive
        return true;
    }

    // Base64 encode and send as JSON to OpenAI directly
    encode_and_send_audio(data, data_size);
    return true;
}

void RealTimeAgent::websocket_event_handler(void *handler_args, esp_event_base_t base, int32_t event_id, void *event_data)
{
    (void)base;
    RealTimeAgent *agent = static_cast<RealTimeAgent *>(handler_args);
    if (agent) {
        agent->on_websocket_event(event_id, event_data);
    }
}

bool RealTimeAgent::on_websocket_event(int32_t event_id, void *event_data)
{
    esp_websocket_event_data_t *data = (esp_websocket_event_data_t *)event_data;
    switch (event_id) {
    case WEBSOCKET_EVENT_CONNECTED:
        if (!is_active_.load() || fatal_error_.load()) {
            ESP_LOGW(TAG, "Ignoring WEBSOCKET_EVENT_CONNECTED during shutdown/fatal state");
            break;
        }
        ESP_LOGI(TAG, "WEBSOCKET_EVENT_CONNECTED to OpenAI Realtime API");
        ws_rx_accumulator_.reset();
        is_ws_connected_.store(true);
        // Send session configuration immediately after connection
        send_session_update();
        break;
    case WEBSOCKET_EVENT_DISCONNECTED:
    case WEBSOCKET_EVENT_CLOSED:
        ESP_LOGI(TAG, "%s",
                 event_id == WEBSOCKET_EVENT_CLOSED ? "WEBSOCKET_EVENT_CLOSED"
                                                    : "WEBSOCKET_EVENT_DISCONNECTED");
        is_ws_connected_.store(false);
        session_configured_.store(false);
        ws_rx_accumulator_.reset();
        FacePlayer::get_instance().reset();
        voice_pitch_.reset();
        if (playback_mutex_ && xSemaphoreTake(playback_mutex_, portMAX_DELAY) == pdTRUE) {
            if (playback_timer_) {
                esp_timer_stop(playback_timer_);
            }
            playback_watchdog_.reset();
            if (is_speaking_.exchange(false) || is_speaking()) {
                reset_speaking_state();
            }
            xSemaphoreGive(playback_mutex_);
        } else {
            if (playback_timer_) {
                esp_timer_stop(playback_timer_);
            }
            if (is_speaking_.exchange(false) || is_speaking()) {
                reset_speaking_state();
            }
        }
        break;
    case WEBSOCKET_EVENT_DATA: {
        if (!data || !is_active_.load() || fatal_error_.load()) {
            break;
        }
        auto feed_result = ws_rx_accumulator_.feed(
            data->op_code,
            data->data_ptr,
            data->data_len,
            data->payload_offset,
            data->payload_len,
            ws_event_is_fin(data, 0)
        );
        if (feed_result == WsFrameFeedResult::Overflow) {
            ESP_LOGW(TAG, "Dropping oversized WS text message (>%d bytes)", JSON_ACCUMULATOR_MAX_SIZE);
        } else if (feed_result == WsFrameFeedResult::Complete) {
            const std::string &payload = ws_rx_accumulator_.payload();
            parse_server_message(payload.data(), payload.size());
            ws_rx_accumulator_.clear_payload();
        }
        break;
    }
    case WEBSOCKET_EVENT_ERROR: {
        ESP_LOGE(TAG, "WEBSOCKET_EVENT_ERROR");
        if (data) {
            ESP_LOGE(TAG, "  error_type: %d", data->error_handle.error_type);
            ESP_LOGE(TAG, "  esp_tls_last_esp_err: 0x%x", data->error_handle.esp_tls_last_esp_err);
            ESP_LOGE(TAG, "  esp_tls_stack_err: 0x%x", data->error_handle.esp_tls_stack_err);
            ESP_LOGE(TAG, "  esp_tls_cert_verify_flags: 0x%x", data->error_handle.esp_tls_cert_verify_flags);
            ESP_LOGE(TAG, "  esp_transport_sock_errno: %d", data->error_handle.esp_transport_sock_errno);
            ESP_LOGE(TAG, "  handshake_status_code: %d", data->error_handle.esp_ws_handshake_status_code);
            if (is_fatal_ws_handshake_status(data->error_handle.esp_ws_handshake_status_code)) {
                handle_fatal_error("HTTP handshake rejected");
            }
        }
        break;
    }
    }
    return true;
}

bool RealTimeAgent::parse_server_message(const char *data, size_t len)
{
    if (!data || len == 0 || !is_active_.load()) {
        return false;
    }

    cJSON *root = cJSON_ParseWithLength(data, len);
    if (!root) {
        ESP_LOGW(TAG, "Failed to parse JSON (%d bytes)", (int)len);
        return false;
    }

    cJSON *type = cJSON_GetObjectItemCaseSensitive(root, "type");
    if (!type || !cJSON_IsString(type) || !type->valuestring) {
        cJSON_Delete(root);
        return false;
    }

    std::string_view type_sv(type->valuestring);

    if (type_sv == "session.created" || type_sv == "session.updated") {
        ESP_LOGI(TAG, "Session event: %s", type->valuestring);
    }
    else if (type_sv == "response.audio.delta" || type_sv == "response.output_audio.delta") {
        // Decode Base64 audio delta and feed to the audio decoder
        cJSON *delta = cJSON_GetObjectItemCaseSensitive(root, "delta");
        if (delta && cJSON_IsString(delta) && delta->valuestring && decode_buf_) {
            size_t b64_input_len = strlen(delta->valuestring);
            size_t decoded_len = 0;

            int ret = mbedtls_base64_decode(
                decode_buf_, decode_buf_size_, &decoded_len,
                (const unsigned char *)delta->valuestring, b64_input_len
            );
            if (ret == 0) {
                decoded_len = voice_pitch_.raise(decode_buf_, decoded_len);
            }
            if (ret == 0 && decoded_len > 0) {
                const uint64_t now_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
                const char *response_id = cjson_str_or_empty(root, "response_id");

                if (playback_mutex_ && xSemaphoreTake(playback_mutex_, portMAX_DELAY) == pdTRUE) {
                    const auto outcome = playback_watchdog_.on_audio_delta(
                        decoded_len, now_ms, response_id
                    );
                    if (outcome.started_speaking) {
                        ESP_LOGI(TAG, "First audio delta received (gen=%llu), setting speaking=true",
                                 (unsigned long long)outcome.generation);
                        is_speaking_.store(true);
                        set_listening(false);
                        set_speaking(true);
                    } else if (outcome.new_generation) {
                        ESP_LOGI(TAG, "New response audio generation=%llu",
                                 (unsigned long long)outcome.generation);
                        is_speaking_.store(true);
                    }
                    if (outcome.new_generation && playback_timer_) {
                        esp_timer_stop(playback_timer_);
                        esp_timer_start_once(playback_timer_, ms_to_us_saturating(outcome.watchdog_delay_ms));
                    }
                    last_audio_recv_time_.store(now_ms);
                    xSemaphoreGive(playback_mutex_);
                }
                FacePlayer::get_instance().voice(decode_buf_, decoded_len);
                feed_audio_decoder_data(decode_buf_, decoded_len);
            } else if (ret != 0) {
                ESP_LOGE(TAG, "Base64 decode failed: ret=%d, input_len=%d, decode_buf_size=%u",
                         ret, (int)b64_input_len, (unsigned)decode_buf_size_);
            }
        }
    }
    else if (type_sv == "response.audio.done" || type_sv == "response.output_audio.done") {
        ESP_LOGI(TAG, "Response audio stream finished");
        // Don't immediately stop speaking — let the last audio chunk play out
    }
    else if (type_sv == "response.output_item.done") {
        show_feeling(cJSON_GetObjectItemCaseSensitive(root, "item"));
    }
    else if (type_sv == "response.done") {
        finish_feeling_calls(cJSON_GetObjectItemCaseSensitive(root, "response"));
        const uint64_t now_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
        cJSON *resp = cJSON_GetObjectItemCaseSensitive(root, "response");
        const char *response_id = cjson_str_or_empty(resp, "id");

        if (playback_mutex_ && xSemaphoreTake(playback_mutex_, portMAX_DELAY) == pdTRUE) {
            const auto outcome = playback_watchdog_.on_response_done(now_ms, response_id);
            if (outcome.should_schedule_timer) {
                ESP_LOGI(TAG, "Response complete (gen=%llu), scheduling playback timer in %llums",
                         (unsigned long long)outcome.generation,
                         (unsigned long long)outcome.timer_delay_ms);
                if (playback_timer_) {
                    esp_timer_stop(playback_timer_);
                    esp_timer_start_once(playback_timer_, ms_to_us_saturating(outcome.timer_delay_ms));
                }
            }
            xSemaphoreGive(playback_mutex_);
        }
    }
    else if (type_sv == "input_audio_buffer.speech_started") {
        ESP_LOGI(TAG, "User speech detected by server VAD");
        FacePlayer::get_instance().quiet();
        voice_pitch_.reset();
        FacePlayer::get_instance().person_talks(true);
        if (playback_mutex_ && xSemaphoreTake(playback_mutex_, portMAX_DELAY) == pdTRUE) {
            if (playback_timer_) {
                esp_timer_stop(playback_timer_);
            }
            playback_watchdog_.reset();
            if (is_speaking_.exchange(false) || is_speaking()) {
                set_speaking(false);
            }
            set_listening(true);
            xSemaphoreGive(playback_mutex_);
        } else {
            if (playback_timer_) {
                esp_timer_stop(playback_timer_);
            }
            if (is_speaking_.exchange(false) || is_speaking()) {
                set_speaking(false);
            }
            set_listening(true);
        }
    }
    else if (type_sv == "input_audio_buffer.speech_stopped") {
        ESP_LOGI(TAG, "User speech ended (server VAD)");
        FacePlayer::get_instance().person_talks(false);
    }
    else if (type_sv == "error") {
        cJSON *error = cJSON_GetObjectItemCaseSensitive(root, "error");
        if (error) {
            const char *err_type = cjson_str_or_empty(error, "type");
            const char *err_code = cjson_str_or_empty(error, "code");
            const char *err_msg = cjson_str_or_empty(error, "message");
            ESP_LOGE(TAG, "OpenAI error [type=%s, code=%s]: %s", err_type, err_code, err_msg);
            if (is_fatal_openai_error(err_type, err_code, err_msg)) {
                handle_fatal_error(err_code[0] ? err_code : err_type);
            }
        }
    }
    else {
        // Log other event types at debug level
        ESP_LOGD(TAG, "Event: %s", type->valuestring);
    }

    cJSON_Delete(root);
    return true;
}

BROOKESIA_PLUGIN_REGISTER_SINGLETON(
    Base, RealTimeAgent, RealTimeAgent::get_instance().get_attributes().get_name(), RealTimeAgent::get_instance()
);
BROOKESIA_PLUGIN_REGISTER_SINGLETON(
    service::ServiceBase, RealTimeAgent, RealTimeAgent::get_instance().get_attributes().get_name(), RealTimeAgent::get_instance()
);

} // namespace esp_brookesia::agent
