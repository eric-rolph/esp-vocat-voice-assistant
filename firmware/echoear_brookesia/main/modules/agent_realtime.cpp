#include "sdkconfig.h"
#include "agent_realtime.hpp"
#include "face/face_player.hpp"
#include "brookesia/agent_helper/manager.hpp"
#include "brookesia/hal_interface.hpp"
#include "brookesia/service_helper.hpp"
#include "esp_log.h"
#include "brookesia/lib_utils/task_scheduler.hpp"
#include "cJSON.h"
#include "esp_timer.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_memory_utils.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "esp_vfs_fat.h"
#include "wear_levelling.h"
#include "nvs.h"
#include "sound_message.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <vector>
#include "freertos/idf_additions.h"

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
#define WS_AUDIO_LOCK_TIMEOUT_MS  1000   // Wait for another message. The sound that comes in meanwhile is kept
#define WS_AUDIO_SEND_TIMEOUT_MS  5000   // The client drops the connection when a send takes longer
#define WS_CTRL_SEND_TIMEOUT_MS   2000
#define PLAYBACK_END_PADDING_MS   500ULL
#define AUDIO_IDLE_WATCHDOG_MS    2000ULL

namespace esp_brookesia::agent {

namespace {
template <typename Fn>
void run_on_internal_stack(const char *task_name, uint32_t stack_bytes, Fn &&fn)
{
    int stack_probe = 0;
    if (esp_ptr_internal(&stack_probe)) {
        fn();
        return;
    }
    struct Ctx {
        Fn *fn;
        SemaphoreHandle_t done;
    };
    Ctx ctx{&fn, xSemaphoreCreateBinary()};
    if (!ctx.done) {
        ESP_LOGE(TAG, "Failed to allocate internal-stack semaphore for %s", task_name);
        return;
    }
    auto tramp = +[](void *arg) {
        auto *c = static_cast<Ctx *>(arg);
        (*c->fn)();
        xSemaphoreGive(c->done);
        vTaskDelete(nullptr);
    };
    if (xTaskCreate(tramp, task_name, stack_bytes, &ctx, 5, nullptr) != pdPASS) {
        vSemaphoreDelete(ctx.done);
        ESP_LOGE(TAG, "Failed to spawn internal-stack task %s (%u B)",
                 task_name, static_cast<unsigned>(stack_bytes));
        return;
    }
    xSemaphoreTake(ctx.done, portMAX_DELAY);
    vSemaphoreDelete(ctx.done);
}

bool http_get_json_psram(const std::string &url, std::string &body_out, size_t max_bytes = 2048)
{
    struct Ctx {
        const std::string *url;
        std::string *out;
        size_t max_bytes;
        bool ok;
        SemaphoreHandle_t done;
    };
    body_out.clear();
    Ctx ctx{&url, &body_out, max_bytes, false, xSemaphoreCreateBinary()};
    if (!ctx.done) return false;
    auto worker = +[](void *arg) {
        auto *c = static_cast<Ctx *>(arg);
        esp_http_client_config_t cfg{};
        cfg.url = c->url->c_str();
        cfg.timeout_ms = 2800;
        cfg.buffer_size = 512;
        cfg.buffer_size_tx = 256;
        cfg.max_redirection_count = 2;
        esp_http_client_handle_t client = esp_http_client_init(&cfg);
        if (client) {
            if (esp_http_client_open(client, 0) == ESP_OK) {
                (void)esp_http_client_fetch_headers(client);
                const int status = esp_http_client_get_status_code(client);
                if (status >= 200 && status < 300) {
                    char buf[256];
                    while (c->out->size() < c->max_bytes) {
                        const int want = static_cast<int>(std::min<size_t>(sizeof(buf), c->max_bytes - c->out->size()));
                        const int n = esp_http_client_read(client, buf, want);
                        if (n <= 0) break;
                        c->out->append(buf, static_cast<size_t>(n));
                    }
                    c->ok = !c->out->empty();
                }
            }
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
        }
        xSemaphoreGive(c->done);
        vTaskDelete(nullptr);
    };
    if (xTaskCreateWithCaps(worker, "WeatherHTTP", 6144, &ctx, 4, nullptr,
                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        vSemaphoreDelete(ctx.done);
        return false;
    }
    xSemaphoreTake(ctx.done, portMAX_DELAY);
    vSemaphoreDelete(ctx.done);
    return ctx.ok;
}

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

constexpr uint64_t idle_sleep_timeout_ms() {
#ifdef CONFIG_EXAMPLE_AGENTS_REALTIME_IDLE_SLEEP_SECONDS
    return static_cast<uint64_t>(CONFIG_EXAMPLE_AGENTS_REALTIME_IDLE_SLEEP_SECONDS) * 1000ULL;
#else
    return 90ULL * 1000ULL;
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
    " Your name is Mango and you have a kitten's face on a small round screen. "
    "CRITICAL TOOL RULE: Whenever the person asks to change a setting, volume, brightness, fur color, costume, color, "
    "pitch, ambient glow, interruption sensitivity, timezone, sleep timeout, timer, stopwatch, memory, custom tool, dice/coin roll, "
    "studio/demo mode, status, time, or sleep, you MUST call that action tool FIRST before speaking—never say 'let me do that' or claim you did it without invoking the tool. "
    "For normal replies (and after tool results), call show_feeling once with the matching feeling and speak in the same response; never mention function names. "
    "Available capabilities: volume, brightness, fur (apricot/midnight/blossom/snow/mint/rainbow), hero costume (on/off/toggle/next + 14 spectrum colors), "
    "accessories (set_accessory: none/sunglasses/glasses/party), treats (give_treat: fish/cookie/berry), fun buddy stunts (fun_buddy: purr/laser/disco/focus/snow/rain/sunbeams/sneeze/trick), "
    "Bezel Simon Says memory game (simon_game: start/stop/status), pitch (100-140%), timers, stopwatch, sleep, sleep timeout, time/date/timezone, "
    "saved home city (set_location), live weather/temp/AQI/humidity/forecast (get_weather with matching face particles), "
    "on-demand collar locket charm (hidden by default even asleep; show_locket flashes any short info like time/date/temp/AQI/battery up to 8 chars, ° OK), "
    "status, interruption mode (normal/sensitive/strict/off), ambient glow (normal/breathing/nightlight), studio/demo mode, "
    "dice/coin rolls, 64 searchable memories, and 12 custom tools (custom_tool). "
    "React playfully to [bracketed] touch/motion/timer notes without reading brackets aloud.";

#if CONFIG_EXAMPLE_KITTEN_VOICE
constexpr const char *KITTEN_INSTRUCTIONS =
    " Talk like a playful little kitten named Mango: a bright, light and lively voice, warm and curious, with a small giggle or a "
    "soft mew now and then. Be gentle when the subject is sad or serious. Always stay easy to understand, and put a "
    "helpful answer before the play.";
#endif

constexpr const char *ASSISTANT_TOOLS = R"([
  {
    "type": "function",
    "name": "show_feeling",
    "description": "Show a face feeling.",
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
  },
  {
    "type": "function",
    "name": "set_volume",
    "description": "Set volume (0-100) or delta.",
    "parameters": {
      "type": "object",
      "properties": {
        "level": { "type": "integer", "minimum": 0, "maximum": 100 },
        "delta": { "type": "integer", "minimum": -100, "maximum": 100 }
      }
    }
  },
  {
    "type": "function",
    "name": "set_brightness",
    "description": "Set brightness (0-100) or delta.",
    "parameters": {
      "type": "object",
      "properties": {
        "level": { "type": "integer", "minimum": 0, "maximum": 100 },
        "delta": { "type": "integer", "minimum": -100, "maximum": 100 }
      }
    }
  },
  {
    "type": "function",
    "name": "set_coat",
    "description": "Change fur color.",
    "parameters": {
      "type": "object",
      "properties": {
        "coat": { "type": "string", "enum": ["apricot", "midnight", "blossom", "snow", "mint", "rainbow"] }
      },
      "required": ["coat"]
    }
  },
  {
    "type": "function",
    "name": "set_costume",
    "description": "Set hero costume action/color.",
    "parameters": {
      "type": "object",
      "properties": {
        "action": { "type": "string", "enum": ["on", "off", "toggle", "next"] },
        "color": { "type": "string", "enum": ["auto", "red", "orange", "yellow", "lime", "green", "teal", "cyan", "blue", "purple", "pink", "white", "black", "rainbow"] }
      }
    }
  },
  {
    "type": "function",
    "name": "set_timer",
    "description": "Start countdown timer (sec).",
    "parameters": {
      "type": "object",
      "properties": {
        "seconds": { "type": "integer", "minimum": 1, "maximum": 86400 },
        "label": { "type": "string" }
      },
      "required": ["seconds"]
    }
  },
  {
    "type": "function",
    "name": "cancel_timer",
    "description": "Cancel timer(s).",
    "parameters": {
      "type": "object",
      "properties": {
        "label": { "type": "string" }
      }
    }
  },
  {
    "type": "function",
    "name": "go_to_sleep",
    "description": "Sleep after brief goodnight.",
    "parameters": {
      "type": "object",
      "properties": {}
    }
  },
  {
    "type": "function",
    "name": "get_device_status",
    "description": "Get device status report.",
    "parameters": {
      "type": "object",
      "properties": {}
    }
  },
  {
    "type": "function",
    "name": "get_current_time",
    "description": "Get local date/time and optionally show time or date on the collar locket.",
    "parameters": {
      "type": "object",
      "properties": {
        "show": { "type": "string", "enum": ["time", "date", "none"] }
      }
    }
  },
  {
    "type": "function",
    "name": "set_location",
    "description": "Geocode and save home city in NVS for weather, forecast, and AQI.",
    "parameters": {
      "type": "object",
      "properties": {
        "city": { "type": "string" }
      },
      "required": ["city"]
    }
  },
  {
    "type": "function",
    "name": "get_weather",
    "description": "Fetch live temp, humidity, weather, forecast (hi/lo), or US AQI (Open-Meteo, no key) with locket + matching face particles.",
    "parameters": {
      "type": "object",
      "properties": {
        "kind": { "type": "string", "enum": ["temp", "aqi", "humidity", "forecast", "both"] },
        "city": { "type": "string" }
      }
    }
  },
  {
    "type": "function",
    "name": "set_accessory",
    "description": "Wear/remove face prop accessory (sunglasses/shades, reading glasses/focus, party hat, or none).",
    "parameters": {
      "type": "object",
      "properties": {
        "mode": { "type": "string", "enum": ["none", "sunglasses", "glasses", "party"] }
      },
      "required": ["mode"]
    }
  },
  {
    "type": "function",
    "name": "give_treat",
    "description": "Toss a treat onto Mango's screen to catch, chomp, and purr!",
    "parameters": {
      "type": "object",
      "properties": {
        "kind": { "type": "string", "enum": ["fish", "cookie", "berry"] }
      }
    }
  },
  {
    "type": "function",
    "name": "fun_buddy",
    "description": "Trigger playful cat buddy actions: purr, laser chase, disco, focus (glasses+timer), snow, rain, sunbeams, sneeze, or trick.",
    "parameters": {
      "type": "object",
      "properties": {
        "action": { "type": "string", "enum": ["purr", "laser", "disco", "focus", "snow", "rain", "sunbeams", "sneeze", "trick"] },
        "minutes": { "type": "number" }
      },
      "required": ["action"]
    }
  },
  {
    "type": "function",
    "name": "simon_game",
    "description": "Play or check Bezel Simon Says color-memory touch game (saves high score).",
    "parameters": {
      "type": "object",
      "properties": {
        "action": { "type": "string", "enum": ["start", "stop", "status"] }
      },
      "required": ["action"]
    }
  },
  {
    "type": "function",
    "name": "show_locket",
    "description": "Briefly show short info on Mango's collar locket (max 8 chars, ° OK; e.g. DEC 26, 72°F, AQI 28, BAT 84%).",
    "parameters": {
      "type": "object",
      "properties": {
        "text": { "type": "string" },
        "icon": { "type": "string", "enum": ["auto", "sun", "moon", "cloud", "drop", "leaf", "wind", "cal", "temp", "bolt", "none"] },
        "color": { "type": "string" },
        "seconds": { "type": "number" }
      },
      "required": ["text"]
    }
  },
  {
    "type": "function",
    "name": "set_timezone",
    "description": "Set/save timezone (e.g. Mountain, UTC, POSIX).",
    "parameters": {
      "type": "object",
      "properties": {
        "timezone": { "type": "string" }
      },
      "required": ["timezone"]
    }
  },
  {
    "type": "function",
    "name": "set_sleep_timeout",
    "description": "Set idle sleep seconds (0=off).",
    "parameters": {
      "type": "object",
      "properties": {
        "seconds": { "type": "integer", "minimum": 0, "maximum": 3600 }
      },
      "required": ["seconds"]
    }
  },
  {
    "type": "function",
    "name": "set_voice_pitch",
    "description": "Set voice pitch (100-140%).",
    "parameters": {
      "type": "object",
      "properties": {
        "percent": { "type": "integer", "minimum": 100, "maximum": 140 }
      },
      "required": ["percent"]
    }
  },
  {
    "type": "function",
    "name": "remember_fact",
    "description": "Save persistent user fact.",
    "parameters": {
      "type": "object",
      "properties": {
        "fact": { "type": "string" }
      },
      "required": ["fact"]
    }
  },
  {
    "type": "function",
    "name": "forget_fact",
    "description": "Forget matching or all facts.",
    "parameters": {
      "type": "object",
      "properties": {
        "query": { "type": "string" }
      }
    }
  },
  {
    "type": "function",
    "name": "list_memories",
    "description": "List or search saved facts.",
    "parameters": {
      "type": "object",
      "properties": {
        "query": { "type": "string" }
      }
    }
  },
  {
    "type": "function",
    "name": "set_barge_in_mode",
    "description": "Set interruption sensitivity.",
    "parameters": {
      "type": "object",
      "properties": {
        "mode": { "type": "string", "enum": ["normal", "sensitive", "strict", "off"] }
      },
      "required": ["mode"]
    }
  },
  {
    "type": "function",
    "name": "set_ambient_mode",
    "description": "Set rim ambient glow mode.",
    "parameters": {
      "type": "object",
      "properties": {
        "mode": { "type": "string", "enum": ["normal", "breathing", "nightlight"] }
      },
      "required": ["mode"]
    }
  },
  {
    "type": "function",
    "name": "set_clock_mode",
    "description": "Set collar clock mode (on_demand=hidden unless asked, bedside=show while asleep, always).",
    "parameters": {
      "type": "object",
      "properties": {
        "mode": { "type": "string", "enum": ["on_demand", "bedside", "always"] }
      },
      "required": ["mode"]
    }
  },
  {
    "type": "function",
    "name": "roll_dice",
    "description": "Roll D&D dice/coin/range (coin,d4..d100,d%,4d6dl1,8d6,d20+5 adv/dis,1-100).",
    "parameters": {
      "type": "object",
      "properties": {
        "spec": { "type": "string" }
      }
    }
  },
  {
    "type": "function",
    "name": "set_demo_mode",
    "description": "Toggle studio/camera demo mode.",
    "parameters": {
      "type": "object",
      "properties": {
        "enabled": { "type": "boolean" }
      },
      "required": ["enabled"]
    }
  },
  {
    "type": "function",
    "name": "stopwatch",
    "description": "Control stopwatch.",
    "parameters": {
      "type": "object",
      "properties": {
        "action": { "type": "string", "enum": ["start", "lap", "stop", "status", "reset"] }
      },
      "required": ["action"]
    }
  },
  {
    "type": "function",
    "name": "custom_tool",
    "description": "Saved macros (k=v; volume/brightness/coat/costume/color/accessory/treat/buddy/pitch/timer=sec[:lbl]/stopwatch/sleep/counter/feeling/remember/chime/ambient/clock/locket=txt[:icon[:col[:sec]]]/barge_in/studio/roll/say).",
    "parameters": {
      "type": "object",
      "properties": {
        "action": { "type": "string", "enum": ["create", "run", "list", "delete"] },
        "name": { "type": "string" },
        "description": { "type": "string" },
        "steps": { "type": "string" }
      },
      "required": ["action"]
    }
  }
])";

// Lazy mount/unmount helpers for the 500 KB FATFS `storage` partition so 0 B of internal SRAM is held during live audio/TLS.
constexpr const char *STORAGE_MOUNT = "/storage";
constexpr const char *MEM_FILE_PATH = "/storage/mem.txt";
constexpr const char *MEM_TMP_PATH = "/storage/mem.tmp";
constexpr const char *TOOLS_FILE_PATH = "/storage/tools.txt";
constexpr const char *TOOLS_TMP_PATH = "/storage/tools.tmp";

bool mount_storage_rw(wl_handle_t &wl)
{
    wl = WL_INVALID_HANDLE;
    const esp_vfs_fat_mount_config_t cfg = {
        .format_if_mount_failed = true,
        .max_files = 2,
        .allocation_unit_size = 4096,
        .disk_status_check_enable = false,
        .use_one_fat = false,
    };
    const esp_err_t merr = esp_vfs_fat_spiflash_mount_rw_wl(STORAGE_MOUNT, "storage", &cfg, &wl);
    if (merr != ESP_OK) {
        ESP_LOGW(TAG, "FATFS mount failed (%s)", esp_err_to_name(merr));
        return false;
    }
    return true;
}

void unmount_storage_rw(wl_handle_t wl)
{
    if (wl != WL_INVALID_HANDLE) {
        esp_vfs_fat_spiflash_unmount_rw_wl(STORAGE_MOUNT, wl);
    }
}

void query_mounted_storage_kb(uint32_t &total_kb, uint32_t &used_kb)
{
    uint64_t total_b = 0;
    uint64_t free_b = 0;
    if (esp_vfs_fat_info(STORAGE_MOUNT, &total_b, &free_b) == ESP_OK) {
        total_kb = static_cast<uint32_t>(total_b / 1024ULL);
        used_kb = static_cast<uint32_t>((total_b >= free_b ? total_b - free_b : 0ULL) / 1024ULL);
    }
}

bool read_mounted_file(const char *path, std::string &out)
{
    out.clear();
    FILE *f = fopen(path, "rb");
    if (!f) {
        return false;
    }
    char buf[256];
    size_t n = 0;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
        if (out.size() + n > 16384) {
            break;
        }
        out.append(buf, n);
    }
    fclose(f);
    return true;
}

bool write_mounted_file(const char *path, const char *tmp_path, const std::string &data)
{
    bool ok = false;
    FILE *f = fopen(tmp_path, "wb");
    if (f) {
        const size_t written = data.empty() ? 0 : fwrite(data.data(), 1, data.size(), f);
        fflush(f);
        fclose(f);
        if (written == data.size()) {
            remove(path);
            ok = (rename(tmp_path, path) == 0);
            if (!ok) {
                ESP_LOGW(TAG, "FATFS rename %s -> %s failed", tmp_path, path);
            }
        } else {
            ESP_LOGW(TAG, "FATFS short write %u/%u for %s",
                     static_cast<unsigned>(written), static_cast<unsigned>(data.size()), tmp_path);
            remove(tmp_path);
        }
    } else {
        ESP_LOGW(TAG, "FATFS fopen(%s, wb) failed", tmp_path);
    }
    return ok;
}

const char *reset_reason_name(esp_reset_reason_t reason)
{
    switch (reason) {
    case ESP_RST_POWERON: return "poweron";
    case ESP_RST_SW: return "sw";
    case ESP_RST_PANIC: return "panic";
    case ESP_RST_INT_WDT: return "int_wdt";
    case ESP_RST_TASK_WDT: return "task_wdt";
    case ESP_RST_WDT: return "wdt";
    case ESP_RST_BROWNOUT: return "brownout";
    case ESP_RST_USB: return "usb";
    case ESP_RST_DEEPSLEEP: return "deepsleep";
    default: return "other";
    }
}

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
                    // The microphone's own rate. The audio library's converter to 24000 writes past the end of its
                    // buffer when the pieces of sound vary in length, so VoiceInput does that.
                    .sample_rate = 16000,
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
    afe_vad_connection_.disconnect();

    if (playback_timer_) {
        esp_timer_stop(playback_timer_);
        esp_timer_delete(playback_timer_);
        playback_timer_ = nullptr;
    }
    if (countdown_timer_) {
        esp_timer_stop(countdown_timer_);
        esp_timer_delete(countdown_timer_);
        countdown_timer_ = nullptr;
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

void RealTimeAgent::countdown_timer_callback(void *arg)
{
    RealTimeAgent *agent = static_cast<RealTimeAgent *>(arg);
    if (agent) {
        agent->on_countdown_timer();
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
        // Clear residual tail hold immediately on clean turn end for snappy back-to-back commands.
        barge_in_gate_.on_playback_stopped();
        barge_in_duck_.store(false);
        FacePlayer::get_instance().clear_barge_in_listening();
        if (sleep_after_reply_.exchange(false)) {
            request_idle_sleep();
        } else {
            note_activity();
        }
    } else if (outcome.action == PlaybackWatchdog::TimerOutcome::Action::Rearm && playback_timer_) {
        esp_timer_stop(playback_timer_);
        esp_timer_start_once(playback_timer_, ms_to_us_saturating(outcome.delay_ms));
    }

    if (playback_mutex_) {
        xSemaphoreGive(playback_mutex_);
    }
}

void RealTimeAgent::on_countdown_timer()
{
    const uint64_t now_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
    std::vector<device_tools::CountdownTimerQueue::ExpiredTimer> expired;
    bool still_active = false;
    {
        const std::lock_guard<std::mutex> lock(timers_mutex_);
        expired = timers_.poll_expired(now_ms);
        still_active = timers_.has_active();
    }
    if (!still_active && countdown_timer_) {
        esp_timer_stop(countdown_timer_);
    }
    sync_timer_face(now_ms);
    if (expired.empty()) {
        return;
    }
    auto scheduler = get_task_scheduler();
    if (!scheduler) {
        return;
    }
    scheduler->post([this, expired = std::move(expired)]() mutable {
        if (!is_active_.load() || fatal_error_.load()) {
            return;
        }
        if (is_sleeping_.load()) {
            {
                const std::lock_guard<std::mutex> lock(timers_mutex_);
                for (auto &t : expired) {
                    pending_expired_timers_.push_back(std::move(t));
                }
            }
            request_wakeup();
            return;
        }
        for (const auto &t : expired) {
            announce_expired_timer(t);
        }
    });
}

void RealTimeAgent::announce_expired_timer(const device_tools::CountdownTimerQueue::ExpiredTimer &expired)
{
    const std::string dur = device_tools::format_duration_sec(expired.duration_sec);
    ESP_LOGI(TAG, "Timer finished: %s (%u s)", expired.label.c_str(), static_cast<unsigned>(expired.duration_sec));
    play_chime(sound_chime::timer_chime(voice_pitch_percent_.load()));
    FacePlayer::get_instance().show_badge("DONE!", 0xFFD166, 2.6F);
    FacePlayer::get_instance().feel("excited");
    note_activity();
    if (!session_configured_.load()) {
        return;
    }
    cJSON *root = cJSON_CreateObject();
    cJSON *item = cJSON_AddObjectToObject(root, "item");
    cJSON *content = cJSON_AddArrayToObject(item, "content");
    cJSON *text_obj = cJSON_CreateObject();
    if (root && item && content && text_obj) {
        const std::string note = "[Timer finished: \"" + expired.label + "\" (" + dur +
                                 "). Enthusiastically tell the person their timer is done!]";
        cJSON_AddStringToObject(root, "type", "conversation.item.create");
        cJSON_AddStringToObject(item, "type", "message");
        cJSON_AddStringToObject(item, "role", "system");
        cJSON_AddStringToObject(text_obj, "type", "input_text");
        cJSON_AddStringToObject(text_obj, "text", note.c_str());
        cJSON_AddItemToArray(content, text_obj);
        char *json = cJSON_PrintUnformatted(root);
        cJSON_Delete(root);
        if (json) {
            send_control(json);
            cJSON_free(json);
        }
        send_control("{\"type\":\"response.create\"}");
    } else {
        cJSON_Delete(text_obj);
        cJSON_Delete(root);
    }
}

void RealTimeAgent::handle_fatal_error(const char *reason)
{
    const bool already_fatal = fatal_error_.exchange(true);
    is_ws_connected_.store(false);
    session_configured_.store(false);
    is_user_speaking_.store(false);
    {
        const std::lock_guard<std::mutex> lock(idle_sleep_mutex_);
        idle_sleep_timer_.disarm();
    }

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
    if (!start_playing()) {
        return false;
    }

    is_ws_connected_.store(false);
    session_configured_.store(false);
    is_speaking_.store(false);
    is_active_.store(false);
    is_sleeping_.store(false);
    is_user_speaking_.store(false);
    fatal_error_.store(false);
    mic_gain_retries_ = 0;
    idle_sleep_seconds_ = static_cast<uint32_t>(idle_sleep_timeout_ms() / 1000ULL);
    load_preferences();
    {
        const std::lock_guard<std::mutex> lock(idle_sleep_mutex_);
        idle_sleep_timer_.set_timeout_ms(static_cast<uint64_t>(idle_sleep_seconds_) * 1000ULL);
        idle_sleep_timer_.disarm();
    }
    last_audio_recv_time_.store(0);
    afe_vad_seen_.store(false);
    afe_vad_active_.store(false);
    playback_cancelled_.store(false);
    speaker_rms_.store(0.0F);
    last_speaker_ms_.store(0);

    afe_vad_connection_.disconnect();
    wake_audio_connection_.disconnect();
    using AudioHelper = esp_brookesia::service::helper::Audio;
    afe_vad_connection_ = AudioHelper::subscribe_event(
        AudioHelper::EventId::AFE_EventHappened,
        [this](const std::string &, const std::string &event) {
            AudioHelper::AFE_Event afe_event;
            if (!BROOKESIA_DESCRIBE_STR_TO_ENUM(event, afe_event)) {
                return;
            }
            if (afe_event == AudioHelper::AFE_Event::VAD_Start) {
                afe_vad_seen_.store(true);
                afe_vad_active_.store(true);
            } else if (afe_event == AudioHelper::AFE_Event::VAD_End) {
                afe_vad_seen_.store(true);
                afe_vad_active_.store(false);
            }
        }
    );
    wake_word_.init();
    wake_audio_connection_ = AudioHelper::subscribe_event(
        AudioHelper::EventId::EncoderDataReady,
        [this](const std::string &, const service::RawBuffer &item) {
            if (!is_sleeping_.load() || !wake_word_.is_ready() || !wake_ring_ ||
                !item.data_ptr || item.data_size < 2) {
                return;
            }
            {
                const std::lock_guard<std::mutex> lock(wake_ring_mutex_);
                if (wake_ring_->space() < item.data_size) {
                    wake_ring_->clear();
                }
                wake_ring_->push(item.to_const_ptr<uint8_t>(), item.data_size);
            }
            if (send_task_) {
                xTaskNotifyGive(static_cast<TaskHandle_t>(send_task_));
            }
        }
    );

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
    ws_cfg.task_stack = 6656;           // Internal memory; gives +1.5 KB headroom above ~4.5 KB peak TLS/tool usage
    ws_cfg.network_timeout_ms = 30000;  // 30s timeout for TLS handshake
    ws_cfg.reconnect_timeout_ms = 2000; // Retry after 2s on disconnect
    ws_cfg.enable_close_reconnect = true; // OpenAI closes every session after 60 minutes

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
    if (!countdown_timer_) {
        esp_timer_create_args_t ct_args = {
            .callback = &RealTimeAgent::countdown_timer_callback,
            .arg = this,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "countdown_timer",
            .skip_unhandled_events = true
        };
        if (esp_timer_create(&ct_args, &countdown_timer_) != ESP_OK) {
            ESP_LOGE(TAG, "Failed to create countdown timer");
            countdown_timer_ = nullptr;
        }
    }
    sleep_after_reply_.store(false);
    did_dim_for_sleep_.store(false);
    saved_brightness_.store(-1);
    pending_tool_outputs_.clear();

    is_active_.store(true);
    trigger_general_event(GeneralEvent::Activated);
    return true;
}

bool RealTimeAgent::on_startup()
{
    ESP_LOGI(TAG, "Starting RealTimeAgent...");

    is_active_.store(true);
    is_sleeping_.store(false);
    is_user_speaking_.store(false);
    is_microphone_on_.store(false);
    const uint64_t now_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
    {
        const std::lock_guard<std::mutex> lock(idle_sleep_mutex_);
        idle_sleep_timer_.set_timeout_ms(static_cast<uint64_t>(idle_sleep_seconds_) * 1000ULL);
        idle_sleep_timer_.arm(now_ms);
    }
    startup_ms_.store(now_ms);
    if (send_task_) {
        xTaskNotifyGive(static_cast<TaskHandle_t>(send_task_));  // it connects once the microphone is on
    }

    set_listening(true);
    FacePlayer::get_instance().set_connecting(true);
    // Recover from being stuck dim if the board was power-cycled while asleep.
    using DeviceHelper = service::helper::Device;
    if (DeviceHelper::is_available()) {
        DeviceHelper::call_function_async(
            DeviceHelper::FunctionId::GetDisplayBacklightBrightness,
            [this](service::FunctionResult &&result) {
                if (!result.success || is_sleeping_.load()) {
                    return;
                }
                const int cur = static_cast<int>(result.get_data<double>());
                if (cur <= 20) {
                    saved_brightness_.store(80);
                    DeviceHelper::call_function_async(
                        DeviceHelper::FunctionId::SetDisplayBacklightBrightness, 80
                    );
                    ESP_LOGI(TAG, "Restored dim boot brightness: %d -> 80", cur);
                } else {
                    saved_brightness_.store(cur);
                }
            }
        );
    }
    trigger_general_event(GeneralEvent::Started);
    return true;
}

void RealTimeAgent::on_shutdown()
{
    ESP_LOGI(TAG, "Shutting down RealTimeAgent...");
    drop_speech();
    afe_vad_connection_.disconnect();
    wake_audio_connection_.disconnect();
    if (wake_ring_) {
        const std::lock_guard<std::mutex> lock(wake_ring_mutex_);
        wake_ring_->clear();
    }
    wake_word_.reset();
    playback_cancelled_.store(true);

    is_ws_connected_.store(false);
    session_configured_.store(false);
    is_active_.store(false);
    is_speaking_.store(false);
    is_user_speaking_.store(false);
    sleep_after_reply_.store(false);
    pending_tool_outputs_.clear();
    restore_brightness_on_wake();
    {
        const std::lock_guard<std::mutex> lock(idle_sleep_mutex_);
        idle_sleep_timer_.disarm();
    }
    if (countdown_timer_) {
        esp_timer_stop(countdown_timer_);
    }
    stop_simon_game();
    if (simon_timer_) {
        esp_timer_stop(simon_timer_);
        esp_timer_delete(simon_timer_);
        simon_timer_ = nullptr;
    }
    {
        const std::lock_guard<std::mutex> lock(timers_mutex_);
        timers_.cancel("");
        pending_expired_timers_.clear();
    }
    FacePlayer::get_instance().set_timer(0.0F, false);
    FacePlayer::get_instance().set_connecting(false);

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
    flush_dirty_storage(false);
    {
        const std::lock_guard<std::mutex> lock(response_tracker_mutex_);
        response_tracker_.reset();
    }
    pending_barge_in_cancel_.store(false);

    trigger_general_event(GeneralEvent::Stopped);
}

bool RealTimeAgent::on_sleep()
{
    ESP_LOGI(TAG, "Sleeping RealTimeAgent...");
    is_sleeping_.store(true);
    is_user_speaking_.store(false);
    sleep_after_reply_.store(false);
    {
        const std::lock_guard<std::mutex> lock(idle_sleep_mutex_);
        idle_sleep_timer_.disarm();
    }
    if (heard_) {
        const std::lock_guard<std::mutex> lock(heard_mutex_);
        heard_->clear();
    }
    if (wake_ring_) {
        const std::lock_guard<std::mutex> lock(wake_ring_mutex_);
        wake_ring_->clear();
    }
    wake_word_.reset();
    barge_in_gate_.on_playback_stopped();
    barge_in_duck_.store(false);
    pending_barge_in_cancel_.store(false);
    {
        const std::lock_guard<std::mutex> lock(cancel_truncate_mutex_);
        pending_truncate_item_.clear();
        pending_truncate_ms_ = 0;
        has_pending_truncate_ = false;
    }
    {
        const std::lock_guard<std::mutex> lock(response_tracker_mutex_);
        response_tracker_.reset();
    }
    rock_start_ms_ = 0;
    last_rock_ms_ = 0;
    drop_speech();
    flush_dirty_storage(false);
    play_chime(sound_chime::sleep_chime(voice_pitch_percent_.load()));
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
    dim_for_sleep();
    trigger_general_event(GeneralEvent::Slept);
    return true;
}

bool RealTimeAgent::on_wakeup()
{
    ESP_LOGI(TAG, "Waking up RealTimeAgent...");
    is_sleeping_.store(false);
    is_user_speaking_.store(false);
    sleep_after_reply_.store(false);
    if (wake_ring_) {
        const std::lock_guard<std::mutex> lock(wake_ring_mutex_);
        wake_ring_->clear();
    }
    wake_word_.reset();
    barge_in_gate_.on_playback_stopped();
    barge_in_duck_.store(false);
    rock_start_ms_ = 0;
    last_rock_ms_ = 0;
    {
        const std::lock_guard<std::mutex> lock(idle_sleep_mutex_);
        idle_sleep_timer_.arm(static_cast<uint64_t>(esp_timer_get_time() / 1000));
    }
    restore_brightness_on_wake();
    set_listening(true);
    if (!is_speaking_.load()) {
        play_chime(sound_chime::wake_chime(voice_pitch_percent_.load()));
    }
    trigger_general_event(GeneralEvent::Awake);

    std::vector<device_tools::CountdownTimerQueue::ExpiredTimer> due;
    {
        const std::lock_guard<std::mutex> lock(timers_mutex_);
        due.swap(pending_expired_timers_);
    }
    if (!due.empty()) {
        auto scheduler = get_task_scheduler();
        if (scheduler) {
            scheduler->post([this, due = std::move(due)]() {
                for (const auto &t : due) {
                    announce_expired_timer(t);
                }
            });
        }
    }
    return true;
}

void RealTimeAgent::note_activity()
{
    const std::lock_guard<std::mutex> lock(idle_sleep_mutex_);
    idle_sleep_timer_.note_activity(static_cast<uint64_t>(esp_timer_get_time() / 1000));
}

void RealTimeAgent::on_screen_touch()
{
    if (is_sleeping_.load()) {
        ESP_LOGI(TAG, "Screen tapped while asleep; waking up");
        woke_by_touch_.store(true);
        request_wakeup();
    } else {
        note_activity();
    }
}

void RealTimeAgent::notice_touch(bool is_poke, bool is_long_press, bool is_nose_boop)
{
    if (woke_by_touch_.exchange(false)) {
        return;
    }
    if (is_sleeping_.load() || !session_configured_.load()) {
        return;
    }
    const uint64_t now_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
    if (is_speaking_.load() || is_speaking()) {
        // Intentional interrupt only: deliberate hold (>=400 ms) or double-tap (within 550 ms).
        const bool is_double_tap = is_poke && (last_talk_tap_ms_ != 0 && now_ms < last_talk_tap_ms_ + 550ULL);
        if (is_long_press || is_double_tap) {
            last_talk_tap_ms_ = 0;
            ESP_LOGI(TAG, "%s while talking; interrupting playback",
                     is_long_press ? "Long-press" : "Double-tap");
            bool send_cancel = false;
            {
                const std::lock_guard<std::mutex> lock(response_tracker_mutex_);
                send_cancel = response_tracker_.consume_cancel_on_barge_in();
            }
            barge_in_gate_.on_playback_stopped();
            commit_local_barge_in_stop(true, send_cancel);
        } else if (is_poke) {
            last_talk_tap_ms_ = now_ms;
        }
        return;
    }
    last_talk_tap_ms_ = 0;
    const uint64_t min_gap = (last_touch_was_poke_ == is_poke) ? 20000ULL : 8000ULL;
    if (!is_nose_boop && last_touch_notice_ms_ != 0 && now_ms < last_touch_notice_ms_ + min_gap) {
        return;
    }
    if (is_nose_boop && last_touch_notice_ms_ != 0 && now_ms < last_touch_notice_ms_ + 4000ULL) {
        play_chime(sound_chime::sneeze_chime(voice_pitch_percent_.load()));
        return;
    }
    last_touch_notice_ms_ = now_ms;
    last_touch_was_poke_ = is_poke;
    if (is_nose_boop) {
        play_chime(sound_chime::sneeze_chime(voice_pitch_percent_.load()));
    } else if (!is_poke) {
        play_chime(sound_chime::purr_chime(680, voice_pitch_percent_.load()));
    }
    const char *text = is_nose_boop
        ? "[The person playfully booped your tiny pink nose and made you do a cute sneeze!]"
        : (is_poke ? "[The person poked your face!]" : "[The person gently petted your cheeks and you purred!]");
    char json[288];
    snprintf(json, sizeof(json),
             "{\"type\":\"conversation.item.create\",\"item\":{\"type\":\"message\",\"role\":\"system\","
             "\"content\":[{\"type\":\"input_text\",\"text\":\"%s\"}]}}", text);
    send_control(json);
}

bool RealTimeAgent::handle_simon_tap(int x, int y)
{
    bool active = false;
    {
        const std::lock_guard<std::mutex> lock(simon_mutex_);
        active = simon_.is_active();
    }
    if (!active) return false;
    const int quad = device_tools::simon_quadrant_from_xy(x, y);
    if (quad < 0) return true;  // swallow center tap while playing
    const uint64_t now_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
    int tone = -1;
    bool round_won = false, game_over = false, new_best = false;
    int score = 0, best = 0, lit = -1, flash = 0;
    {
        const std::lock_guard<std::mutex> lock(simon_mutex_);
        simon_.tap(quad, now_ms, tone, round_won, game_over, new_best);
        score = simon_.score();
        best = simon_.high_score();
        lit = simon_.lit_quad();
        flash = simon_.flash_mode();
    }
    FacePlayer::get_instance().set_simon(true, lit, flash);
    const int p = voice_pitch_percent_.load();
    if (game_over) {
        play_chime(sound_chime::simon_fail_chime(p));
        FacePlayer::get_instance().show_locket("SCORE " + std::to_string(score), 9, 0xFF5A5Fu, 4.0F);
        FacePlayer::get_instance().feel("surprised");
        ESP_LOGI(TAG, "Simon Says game over: score=%d best=%d", score, best);
    } else if (round_won) {
        play_chime(sound_chime::simon_win_chime(p));
        FacePlayer::get_instance().show_locket(
            (new_best ? "BEST " : "LVL ") + std::to_string(score), 1, new_best ? 0xFFE066u : 0x34D399u, 2.5F);
        if (new_best) save_simon_high_nvs(best);
    } else if (tone >= 0) {
        play_chime(sound_chime::simon_tone_chime(tone, p));
    }
    note_activity();
    return true;
}

void RealTimeAgent::on_simon_timer()
{
    const uint64_t now_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
    int tone = -1;
    bool round_won = false, finished = false, active = false;
    int lit = -1, flash = 0;
    {
        const std::lock_guard<std::mutex> lock(simon_mutex_);
        simon_.tick(now_ms, tone, round_won, finished);
        active = simon_.is_active() || simon_.flash_mode() == 2;
        lit = simon_.lit_quad();
        flash = simon_.flash_mode();
    }
    if (finished || !active) {
        FacePlayer::get_instance().set_simon(false, -1, 0);
        if (simon_timer_) esp_timer_stop(simon_timer_);
        return;
    }
    FacePlayer::get_instance().set_simon(true, lit, flash);
    if (tone >= 0) {
        play_chime(sound_chime::simon_tone_chime(tone, voice_pitch_percent_.load()));
    }
}

void RealTimeAgent::start_simon_game()
{
    const uint64_t now_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
    int best = 0;
    {
        const std::lock_guard<std::mutex> lock(simon_mutex_);
        simon_.start(esp_random(), now_ms);
        best = simon_.high_score();
    }
    FacePlayer::get_instance().set_simon(true, -1, 0);
    FacePlayer::get_instance().show_locket("BEST " + std::to_string(best), 1, 0xFFD166u, 3.0F);
    if (!simon_timer_) {
        esp_timer_create_args_t args{};
        args.callback = [](void *arg) { static_cast<RealTimeAgent *>(arg)->on_simon_timer(); };
        args.arg = this;
        args.name = "simon_tick";
        if (esp_timer_create(&args, &simon_timer_) != ESP_OK) {
            simon_timer_ = nullptr;
        }
    }
    if (simon_timer_) {
        esp_timer_stop(simon_timer_);
        esp_timer_start_periodic(simon_timer_, 60 * 1000);
    }
    note_activity();
}

void RealTimeAgent::stop_simon_game()
{
    {
        const std::lock_guard<std::mutex> lock(simon_mutex_);
        simon_.stop();
    }
    FacePlayer::get_instance().set_simon(false, -1, 0);
    if (simon_timer_) {
        esp_timer_stop(simon_timer_);
    }
}

void RealTimeAgent::request_idle_sleep()
{
    uint32_t timeout_s = 0;
    {
        const std::lock_guard<std::mutex> lock(idle_sleep_mutex_);
        timeout_s = idle_sleep_seconds_;
    }
    ESP_LOGI(TAG, "Idle for %u s with no speech; putting assistant to sleep",
             static_cast<unsigned>(timeout_s));
    auto scheduler = get_task_scheduler();
    if (scheduler) {
        scheduler->post([this]() {
            if (!is_active_.load() || fatal_error_.load() || is_sleeping_.load()) {
                return;
            }
            if (helper::Manager::is_running()) {
                helper::Manager::call_function_async(
                    helper::Manager::FunctionId::TriggerGeneralAction,
                    BROOKESIA_DESCRIBE_TO_STR(GeneralAction::Sleep)
                );
            }
        });
    }
}

void RealTimeAgent::request_wakeup()
{
    auto scheduler = get_task_scheduler();
    if (scheduler) {
        scheduler->post([this]() {
            if (!is_active_.load() || fatal_error_.load() || !is_sleeping_.load()) {
                return;
            }
            if (helper::Manager::is_running()) {
                helper::Manager::call_function_async(
                    helper::Manager::FunctionId::TriggerGeneralAction,
                    BROOKESIA_DESCRIBE_TO_STR(GeneralAction::WakeUp)
                );
            }
        });
    }
}

void RealTimeAgent::dim_for_sleep()
{
    using DeviceHelper = service::helper::Device;
    if (!DeviceHelper::is_available()) {
        return;
    }
    DeviceHelper::call_function_async(
        DeviceHelper::FunctionId::GetDisplayBacklightBrightness,
        [this](service::FunctionResult &&result) {
            if (!result.success || !is_sleeping_.load()) {
                return;
            }
            const int cur = static_cast<int>(result.get_data<double>());
            saved_brightness_.store(cur);
            if (cur > 15) {
                did_dim_for_sleep_.store(true);
                DeviceHelper::call_function_async(
                    DeviceHelper::FunctionId::SetDisplayBacklightBrightness, 15
                );
                ESP_LOGI(TAG, "Dimmed screen for sleep: %d -> 15", cur);
            }
        }
    );
}

void RealTimeAgent::restore_brightness_on_wake()
{
    using DeviceHelper = service::helper::Device;
    if (!did_dim_for_sleep_.exchange(false)) {
        return;
    }
    const int saved = saved_brightness_.load();
    if (saved <= 0 || !DeviceHelper::is_available()) {
        return;
    }
    DeviceHelper::call_function_async(
        DeviceHelper::FunctionId::SetDisplayBacklightBrightness, saved
    );
    ESP_LOGI(TAG, "Restored screen brightness on wake: %d", saved);
}

void RealTimeAgent::load_preferences()
{
    run_on_internal_stack("NvsIO", 5120, [this]() {
        nvs_handle_t handle = 0;
        const esp_err_t err = nvs_open("mango", NVS_READONLY, &handle);
        if (err != ESP_OK) {
            return;
        }
        int32_t coat = -1;
        if (nvs_get_i32(handle, "coat", &coat) == ESP_OK && coat >= 0 && coat < FACE_COATS) {
            FacePlayer::get_instance().set_coat(static_cast<int>(coat));
            ESP_LOGI(TAG, "Loaded saved coat from NVS: %s (%ld)",
                     device_tools::coat_name(static_cast<int>(coat)), static_cast<long>(coat));
        }
        int32_t costume = -1;
        if (nvs_get_i32(handle, "costume", &costume) == ESP_OK && (costume == 0 || costume == 1)) {
            FacePlayer::get_instance().set_costume(static_cast<int>(costume));
            ESP_LOGI(TAG, "Loaded saved costume from NVS: %s (%ld)",
                     device_tools::costume_name(FacePlayer::get_instance().coat(), static_cast<int>(costume)),
                     static_cast<long>(costume));
        }
        int32_t cost_col = -1;
        if (nvs_get_i32(handle, "cost_col", &cost_col) == ESP_OK && cost_col >= 0 && cost_col < FACE_COSTUME_COLORS) {
            FacePlayer::get_instance().set_costume_color(static_cast<int>(cost_col));
            ESP_LOGI(TAG, "Loaded saved costume color from NVS: %s (%ld)",
                     device_tools::costume_color_name(static_cast<int>(cost_col)), static_cast<long>(cost_col));
        }
        uint32_t sleep_s = 0;
        if (nvs_get_u32(handle, "sleep_s", &sleep_s) == ESP_OK) {
            idle_sleep_seconds_ = static_cast<uint32_t>(
                device_tools::clamp_idle_sleep_seconds(static_cast<int>(sleep_s))
            );
            ESP_LOGI(TAG, "Loaded saved idle sleep timeout from NVS: %u s",
                     static_cast<unsigned>(idle_sleep_seconds_));
        }
        char tz_buf[64] = {};
        size_t tz_len = sizeof(tz_buf);
        char lbl_buf[64] = {};
        size_t lbl_len = sizeof(lbl_buf);
        if (nvs_get_str(handle, "tz", tz_buf, &tz_len) == ESP_OK && tz_buf[0] != '\0') {
            setenv("TZ", tz_buf, 1);
            tzset();
            std::string label = tz_buf;
            if (nvs_get_str(handle, "tz_lbl", lbl_buf, &lbl_len) == ESP_OK && lbl_buf[0] != '\0') {
                label = lbl_buf;
            }
            {
                const std::lock_guard<std::mutex> lock(tz_mutex_);
                tz_posix_ = tz_buf;
                tz_label_ = label;
            }
            ESP_LOGI(TAG, "Loaded saved timezone from NVS: %s (%s)", label.c_str(), tz_buf);
        }
        int32_t pitch = 0;
        if (nvs_get_i32(handle, "pitch", &pitch) == ESP_OK && pitch >= 100 && pitch <= 140) {
            const int clamped = device_tools::clamp_voice_pitch(static_cast<int>(pitch));
            voice_pitch_percent_.store(clamped);
            {
                const std::lock_guard<std::mutex> lock(speech_mutex_);
                voice_pitch_.set_percent(clamped);
            }
            ESP_LOGI(TAG, "Loaded saved voice pitch from NVS: %d%%", clamped);
        }
        int32_t bi_mode = 0;
        if (nvs_get_i32(handle, "bi_mode", &bi_mode) == ESP_OK && bi_mode >= 0 && bi_mode <= 3) {
            barge_in_mode_.store(static_cast<int>(bi_mode));
            applied_barge_in_mode_.store(static_cast<int>(bi_mode));
            barge_in_gate_.set_config(BargeInGate::Config::for_mode(static_cast<BargeInGate::Config::Mode>(bi_mode)));
            ESP_LOGI(TAG, "Loaded saved barge-in mode from NVS: %s (%ld)",
                     device_tools::barge_in_mode_name(static_cast<int>(bi_mode)), static_cast<long>(bi_mode));
        }
        int32_t ambient = 0;
        if (nvs_get_i32(handle, "ambient", &ambient) == ESP_OK && ambient >= 0 && ambient <= 2) {
            FacePlayer::get_instance().set_ambient_mode(static_cast<int>(ambient));
            ESP_LOGI(TAG, "Loaded saved ambient mode from NVS: %s (%ld)",
                     device_tools::ambient_mode_name(static_cast<int>(ambient)), static_cast<long>(ambient));
        }
        int32_t clk_mode = 0;
        if (nvs_get_i32(handle, "clk_mode", &clk_mode) == ESP_OK && clk_mode >= 0 && clk_mode <= 2) {
            FacePlayer::get_instance().set_clock_mode(static_cast<int>(clk_mode));
            ESP_LOGI(TAG, "Loaded saved clock mode from NVS: %s (%ld)",
                     device_tools::clock_mode_name(static_cast<int>(clk_mode)), static_cast<long>(clk_mode));
        }
        int32_t acc_mode = 0;
        if (nvs_get_i32(handle, "acc_mode", &acc_mode) == ESP_OK && acc_mode >= 0 && acc_mode <= 3) {
            FacePlayer::get_instance().set_accessory(static_cast<int>(acc_mode));
            ESP_LOGI(TAG, "Loaded saved accessory from NVS: %s (%ld)",
                     device_tools::accessory_name(static_cast<int>(acc_mode)), static_cast<long>(acc_mode));
        }
        int32_t simon_hi = 0;
        if (nvs_get_i32(handle, "simon_hi", &simon_hi) == ESP_OK && simon_hi > 0) {
            const std::lock_guard<std::mutex> lock(simon_mutex_);
            simon_.set_high_score(static_cast<int>(simon_hi));
            ESP_LOGI(TAG, "Loaded Simon Says high score from NVS: %ld", static_cast<long>(simon_hi));
        }
        char loc_buf[48]{};
        size_t loc_len = sizeof(loc_buf);
        int32_t lat_i = 0, lon_i = 0;
        if (nvs_get_str(handle, "loc_name", loc_buf, &loc_len) == ESP_OK &&
            nvs_get_i32(handle, "loc_lat", &lat_i) == ESP_OK &&
            nvs_get_i32(handle, "loc_lon", &lon_i) == ESP_OK && loc_buf[0] != '\0') {
            const std::lock_guard<std::mutex> lock(loc_mutex_);
            home_city_ = loc_buf;
            home_lat_ = static_cast<double>(lat_i) / 10000.0;
            home_lon_ = static_cast<double>(lon_i) / 10000.0;
            has_home_loc_ = true;
            ESP_LOGI(TAG, "Loaded saved home location: %s (%.4f, %.4f)",
                     home_city_.c_str(), home_lat_, home_lon_);
        }
        {
            const std::lock_guard<std::mutex> io_lock(storage_io_mutex_);
            wl_handle_t wl = WL_INVALID_HANDLE;
            const bool mounted = mount_storage_rw(wl);
            if (mounted) {
                uint32_t total_kb = 0;
                uint32_t used_kb = 0;
                query_mounted_storage_kb(total_kb, used_kb);
                storage_total_kb_.store(total_kb);
                storage_used_kb_.store(used_kb);
                ESP_LOGI(TAG, "FATFS /storage mounted once: %u/%u KB used",
                         static_cast<unsigned>(used_kb), static_cast<unsigned>(total_kb));
            }

            uint8_t mem_d = 0;
            uint8_t tool_d = 0;
            nvs_get_u8(handle, "mem_d", &mem_d);
            nvs_get_u8(handle, "tool_d", &tool_d);
            bool clear_mem_d = false;
            bool clear_tool_d = false;

            std::string fat_mem;
            if (!mem_d && mounted && read_mounted_file(MEM_FILE_PATH, fat_mem) && !fat_mem.empty()) {
                size_t loaded_count = 0;
                {
                    const std::lock_guard<std::mutex> lock(memories_mutex_);
                    memories_.deserialize(fat_mem);
                    loaded_count = memories_.count();
                }
                ESP_LOGI(TAG, "Loaded saved memories from /storage FAT (%u/%u)",
                         static_cast<unsigned>(loaded_count), static_cast<unsigned>(memories_.capacity()));
            } else {
                size_t mem_len = 0;
                if (nvs_get_str(handle, "mem", nullptr, &mem_len) == ESP_OK && mem_len > 1 && mem_len <= 1024) {
                    std::string mem_buf(mem_len, '\0');
                    if (nvs_get_str(handle, "mem", mem_buf.data(), &mem_len) == ESP_OK) {
                        if (!mem_buf.empty() && mem_buf.back() == '\0') {
                            mem_buf.pop_back();
                        }
                        size_t loaded_count = 0;
                        {
                            const std::lock_guard<std::mutex> lock(memories_mutex_);
                            memories_.deserialize(mem_buf);
                            loaded_count = memories_.count();
                        }
                        if (mounted && write_mounted_file(MEM_FILE_PATH, MEM_TMP_PATH, mem_buf)) {
                            ESP_LOGI(TAG, "Migrated %u memories from NVS%s to /storage FAT",
                                     static_cast<unsigned>(loaded_count), mem_d ? " shadow" : "");
                            clear_mem_d = (mem_d != 0);
                        }
                    }
                }
            }

            std::string fat_tools;
            if (!tool_d && mounted && read_mounted_file(TOOLS_FILE_PATH, fat_tools) && !fat_tools.empty()) {
                size_t loaded_tools = 0;
                {
                    const std::lock_guard<std::mutex> lock(custom_tools_mutex_);
                    custom_tools_.deserialize(fat_tools);
                    loaded_tools = custom_tools_.count();
                }
                ESP_LOGI(TAG, "Loaded saved custom tools from /storage FAT (%u/%u)",
                         static_cast<unsigned>(loaded_tools), static_cast<unsigned>(device_tools::CustomToolStore::MAX_TOOLS));
            } else {
                size_t tools_len = 0;
                if (nvs_get_str(handle, "utools", nullptr, &tools_len) == ESP_OK && tools_len > 1 && tools_len <= 2048) {
                    std::string tbuf(tools_len, '\0');
                    if (nvs_get_str(handle, "utools", tbuf.data(), &tools_len) == ESP_OK) {
                        if (!tbuf.empty() && tbuf.back() == '\0') {
                            tbuf.pop_back();
                        }
                        size_t loaded_tools = 0;
                        {
                            const std::lock_guard<std::mutex> lock(custom_tools_mutex_);
                            custom_tools_.deserialize(tbuf);
                            loaded_tools = custom_tools_.count();
                        }
                        if (mounted && write_mounted_file(TOOLS_FILE_PATH, TOOLS_TMP_PATH, tbuf)) {
                            ESP_LOGI(TAG, "Migrated %u custom tools from NVS%s to /storage FAT",
                                     static_cast<unsigned>(loaded_tools), tool_d ? " shadow" : "");
                            clear_tool_d = (tool_d != 0);
                        }
                    }
                }
            }

            if (mounted) {
                uint32_t total_kb = 0;
                uint32_t used_kb = 0;
                query_mounted_storage_kb(total_kb, used_kb);
                storage_total_kb_.store(total_kb);
                storage_used_kb_.store(used_kb);
                unmount_storage_rw(wl);
            }
            if (clear_mem_d || clear_tool_d) {
                nvs_handle_t rw = 0;
                if (nvs_open("mango", NVS_READWRITE, &rw) == ESP_OK) {
                    if (clear_mem_d) nvs_set_u8(rw, "mem_d", 0);
                    if (clear_tool_d) nvs_set_u8(rw, "tool_d", 0);
                    nvs_commit(rw);
                    nvs_close(rw);
                }
            }
        }
        nvs_close(handle);
    });
}

void RealTimeAgent::save_coat_nvs(int coat)
{
    run_on_internal_stack("NvsIO", 4096, [coat]() {
        nvs_handle_t handle = 0;
        if (nvs_open("mango", NVS_READWRITE, &handle) == ESP_OK) {
            nvs_set_i32(handle, "coat", static_cast<int32_t>(coat));
            nvs_commit(handle);
            nvs_close(handle);
        }
    });
}

void RealTimeAgent::save_costume_nvs(int costume)
{
    run_on_internal_stack("NvsIO", 4096, [costume]() {
        nvs_handle_t handle = 0;
        if (nvs_open("mango", NVS_READWRITE, &handle) == ESP_OK) {
            nvs_set_i32(handle, "costume", static_cast<int32_t>(costume ? 1 : 0));
            nvs_commit(handle);
            nvs_close(handle);
        }
    });
}

void RealTimeAgent::save_costume_color_nvs(int color)
{
    const int clamped = (color >= 0 && color < FACE_COSTUME_COLORS) ? color : 0;
    run_on_internal_stack("NvsIO", 4096, [clamped]() {
        nvs_handle_t handle = 0;
        if (nvs_open("mango", NVS_READWRITE, &handle) == ESP_OK) {
            nvs_set_i32(handle, "cost_col", static_cast<int32_t>(clamped));
            nvs_commit(handle);
            nvs_close(handle);
        }
    });
}

void RealTimeAgent::step_costume_color(int delta)
{
    if (is_sleeping_.load()) {
        woke_by_touch_.store(true);
        request_wakeup();
    } else {
        note_activity();
    }
    const int next = device_tools::step_costume_color(
        FacePlayer::get_instance().costume_color(), delta, FACE_COSTUME_COLORS
    );
    if (FacePlayer::get_instance().costume() == 0) {
        FacePlayer::get_instance().set_costume(1);
        save_costume_nvs(1);
    }
    FacePlayer::get_instance().set_costume_color(next);
    const int coat = FacePlayer::get_instance().coat();
    FacePlayer::get_instance().flash_toast(
        device_tools::costume_color_rgb(next, coat), 1.0F, 0.95F, next == 13 || (next == 0 && coat == 5)
    );
    save_costume_color_nvs(next);
    if (!is_speaking_.load()) {
        play_chime(sound_chime::color_chime(next, voice_pitch_percent_.load()));
    }
    ESP_LOGI(TAG, "Costume color changed via side swipe: %s (%d)",
             device_tools::costume_color_name(next), next);
}

void RealTimeAgent::cycle_costume()
{
    if (is_sleeping_.load()) {
        woke_by_touch_.store(true);
        request_wakeup();
    } else {
        note_activity();
    }
    int coat = FacePlayer::get_instance().coat();
    int costume = FacePlayer::get_instance().costume();
    device_tools::advance_costume_cycle(coat, costume, FACE_COATS);
    FacePlayer::get_instance().set_coat(coat);
    FacePlayer::get_instance().set_costume(costume);
    const int col = FacePlayer::get_instance().costume_color();
    FacePlayer::get_instance().flash_toast(
        device_tools::costume_color_rgb(costume ? col : 0, coat), 1.0F, 0.95F,
        (costume && col == 13) || (coat == 5 && (!costume || col == 0))
    );
    save_coat_nvs(coat);
    save_costume_nvs(costume);
    if (!is_speaking_.load()) {
        play_chime(costume ? sound_chime::hero_chime(voice_pitch_percent_.load())
                           : sound_chime::confirm_chime(voice_pitch_percent_.load()));
    }
    ESP_LOGI(TAG, "Costume changed via swipe: coat=%s (%d) costume=%s (%d)",
             device_tools::coat_name(coat), coat,
             device_tools::costume_name(coat, costume), costume);
}

void RealTimeAgent::save_timezone_nvs(const std::string &posix_tz, const std::string &label)
{
    nvs_handle_t handle = 0;
    if (nvs_open("mango", NVS_READWRITE, &handle) == ESP_OK) {
        nvs_set_str(handle, "tz", posix_tz.c_str());
        nvs_set_str(handle, "tz_lbl", label.c_str());
        nvs_commit(handle);
        nvs_close(handle);
    }
}

void RealTimeAgent::save_idle_sleep_nvs(uint32_t seconds)
{
    nvs_handle_t handle = 0;
    if (nvs_open("mango", NVS_READWRITE, &handle) == ESP_OK) {
        nvs_set_u32(handle, "sleep_s", seconds);
        nvs_commit(handle);
        nvs_close(handle);
    }
}

void RealTimeAgent::save_pitch_nvs(int percent)
{
    nvs_handle_t handle = 0;
    if (nvs_open("mango", NVS_READWRITE, &handle) == ESP_OK) {
        nvs_set_i32(handle, "pitch", static_cast<int32_t>(percent));
        nvs_commit(handle);
        nvs_close(handle);
    }
}

void RealTimeAgent::save_barge_in_mode_nvs(int mode)
{
    nvs_handle_t handle = 0;
    if (nvs_open("mango", NVS_READWRITE, &handle) == ESP_OK) {
        nvs_set_i32(handle, "bi_mode", static_cast<int32_t>(std::clamp(mode, 0, 3)));
        nvs_commit(handle);
        nvs_close(handle);
    }
}

void RealTimeAgent::save_ambient_mode_nvs(int mode)
{
    nvs_handle_t handle = 0;
    if (nvs_open("mango", NVS_READWRITE, &handle) == ESP_OK) {
        nvs_set_i32(handle, "ambient", static_cast<int32_t>(std::clamp(mode, 0, 2)));
        nvs_commit(handle);
        nvs_close(handle);
    }
}

void RealTimeAgent::save_clock_mode_nvs(int mode)
{
    run_on_internal_stack("NvsIO", 4096, [mode]() {
        nvs_handle_t handle = 0;
        if (nvs_open("mango", NVS_READWRITE, &handle) == ESP_OK) {
            nvs_set_i32(handle, "clk_mode", static_cast<int32_t>(std::clamp(mode, 0, 2)));
            nvs_commit(handle);
            nvs_close(handle);
        }
    });
}

void RealTimeAgent::save_location_nvs(const std::string &city, double lat, double lon)
{
    run_on_internal_stack("NvsIO", 4096, [city, lat, lon]() {
        nvs_handle_t handle = 0;
        if (nvs_open("mango", NVS_READWRITE, &handle) == ESP_OK) {
            nvs_set_str(handle, "loc_name", city.c_str());
            nvs_set_i32(handle, "loc_lat", static_cast<int32_t>(std::lround(lat * 10000.0)));
            nvs_set_i32(handle, "loc_lon", static_cast<int32_t>(std::lround(lon * 10000.0)));
            nvs_commit(handle);
            nvs_close(handle);
        }
    });
}

void RealTimeAgent::save_accessory_nvs(int mode)
{
    run_on_internal_stack("NvsIO", 4096, [mode]() {
        nvs_handle_t handle = 0;
        if (nvs_open("mango", NVS_READWRITE, &handle) == ESP_OK) {
            nvs_set_i32(handle, "acc_mode", static_cast<int32_t>(std::clamp(mode, 0, 3)));
            nvs_commit(handle);
            nvs_close(handle);
        }
    });
}

void RealTimeAgent::save_simon_high_nvs(int best)
{
    run_on_internal_stack("NvsIO", 4096, [best]() {
        nvs_handle_t handle = 0;
        if (nvs_open("mango", NVS_READWRITE, &handle) == ESP_OK) {
            nvs_set_i32(handle, "simon_hi", static_cast<int32_t>(std::max(0, best)));
            nvs_commit(handle);
            nvs_close(handle);
        }
    });
}

void RealTimeAgent::flush_dirty_storage(bool allow_nvs_fallback)
{
    if (!memories_dirty_.load() && !tools_dirty_.load()) {
        return;
    }
    run_on_internal_stack("FatFlush", 5120, [this, allow_nvs_fallback]() {
        const std::lock_guard<std::mutex> io_lock(storage_io_mutex_);
        const bool do_mem = memories_dirty_.exchange(false);
        const bool do_tools = tools_dirty_.exchange(false);
        if (!do_mem && !do_tools) {
            return;
        }
        std::string mem_ser;
        if (do_mem) {
            const std::lock_guard<std::mutex> lock(memories_mutex_);
            mem_ser = memories_.serialize();
        }
        std::string tools_ser;
        if (do_tools) {
            const std::lock_guard<std::mutex> lock(custom_tools_mutex_);
            tools_ser = custom_tools_.serialize();
        }

        const size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
        bool mem_ok = !do_mem;
        bool tools_ok = !do_tools;
        if (largest >= 16384) {
            wl_handle_t wl = WL_INVALID_HANDLE;
            if (mount_storage_rw(wl)) {
                if (do_mem) {
                    mem_ok = write_mounted_file(MEM_FILE_PATH, MEM_TMP_PATH, mem_ser);
                }
                if (do_tools) {
                    tools_ok = write_mounted_file(TOOLS_FILE_PATH, TOOLS_TMP_PATH, tools_ser);
                }
                uint32_t total_kb = 0;
                uint32_t used_kb = 0;
                query_mounted_storage_kb(total_kb, used_kb);
                storage_total_kb_.store(total_kb);
                storage_used_kb_.store(used_kb);
                unmount_storage_rw(wl);
            }
        }
        if (!mem_ok) {
            memories_dirty_.store(true);
        }
        if (!tools_ok) {
            tools_dirty_.store(true);
        }
        const bool cleared_mem_fat = do_mem && mem_ok;
        const bool cleared_tools_fat = do_tools && tools_ok;
        const bool write_nvs_mem = !mem_ok && allow_nvs_fallback && mem_ser.size() <= 1020;
        const bool write_nvs_tools = !tools_ok && allow_nvs_fallback && tools_ser.size() <= 1980;
        if (cleared_mem_fat || cleared_tools_fat || write_nvs_mem || write_nvs_tools) {
            nvs_handle_t handle = 0;
            if (nvs_open("mango", NVS_READWRITE, &handle) == ESP_OK) {
                if (cleared_mem_fat) {
                    nvs_set_u8(handle, "mem_d", 0);
                } else if (write_nvs_mem) {
                    nvs_set_str(handle, "mem", mem_ser.c_str());
                    nvs_set_u8(handle, "mem_d", 1);
                }
                if (cleared_tools_fat) {
                    nvs_set_u8(handle, "tool_d", 0);
                } else if (write_nvs_tools) {
                    nvs_set_str(handle, "utools", tools_ser.c_str());
                    nvs_set_u8(handle, "tool_d", 1);
                }
                nvs_commit(handle);
                nvs_close(handle);
            }
        }
    });
}

void RealTimeAgent::save_memories_nvs()
{
    memories_dirty_.store(true);
    flush_dirty_storage(true);
}

void RealTimeAgent::save_custom_tools()
{
    tools_dirty_.store(true);
    flush_dirty_storage(true);
}

void RealTimeAgent::play_chime(const std::vector<uint8_t> &pcm)
{
    if (pcm.empty() || !is_active_.load() || !speech_) {
        return;
    }
    chime_bytes_remaining_.fetch_add(pcm.size());
    const uint64_t now_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
    {
        const std::lock_guard<std::mutex> lock(speech_mutex_);
        speech_->push_immediate(pcm.data(), pcm.size(), now_ms);
    }
    if (play_task_) {
        xTaskNotifyGive(static_cast<TaskHandle_t>(play_task_));
    }
}

void RealTimeAgent::sync_timer_face(uint64_t now_ms)
{
    float progress = 0.0F;
    uint32_t rem_s = 0;
    bool active = false;
    {
        const std::lock_guard<std::mutex> lock(timers_mutex_);
        active = timers_.nearest_active_progress(now_ms, progress, rem_s);
    }
    FacePlayer::get_instance().set_timer_detail(active ? progress : 0.0F, active ? rem_s : 0U, active && rem_s <= 10U);
    if (!active || rem_s > 10U) {
        last_countdown_badge_sec_.store(0);
    }
}

void RealTimeAgent::sync_clock_face()
{
    const time_t now = time(nullptr);
    if (now < 1700000000) {
        return;
    }
    std::string posix;
    {
        const std::lock_guard<std::mutex> lock(tz_mutex_);
        posix = tz_posix_;
    }
    if (!posix.empty()) {
        const char *cur = getenv("TZ");
        if (!cur || posix != cur) {
            setenv("TZ", posix.c_str(), 1);
            tzset();
        }
    }
    struct tm local_tm {};
    localtime_r(&now, &local_tm);
    FacePlayer::get_instance().set_clock(local_tm.tm_hour, local_tm.tm_min, true);
}

void RealTimeAgent::apply_demo_mode(bool enabled)
{
    using DeviceHelper = service::helper::Device;
    const bool was_enabled = demo_mode_.exchange(enabled);
    const uint64_t now_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
    if (enabled) {
        if (!was_enabled) {
            if (DeviceHelper::is_available()) {
                if (auto got = DeviceHelper::call_function_sync<double>(DeviceHelper::FunctionId::GetDisplayBacklightBrightness)) {
                    pre_demo_brightness_ = static_cast<int>(got.value());
                }
            }
            const std::lock_guard<std::mutex> lock(idle_sleep_mutex_);
            pre_demo_sleep_s_ = idle_sleep_seconds_;
        }
        {
            const std::lock_guard<std::mutex> lock(idle_sleep_mutex_);
            idle_sleep_timer_.set_timeout_ms(0);
            idle_sleep_timer_.disarm();
        }
        if (DeviceHelper::is_available()) {
            DeviceHelper::call_function_async(DeviceHelper::FunctionId::SetDisplayBacklightBrightness, 50);
            DeviceHelper::call_function_async(DeviceHelper::FunctionId::SetAudioPlayerVolume, 85);
        }
        if (!is_sleeping_.load()) {
            saved_brightness_.store(50);
        }
        FacePlayer::get_instance().show_badge("STUDIO", 0x38D9FF, 2.8F);
        if (!is_speaking_.load()) {
            play_chime(sound_chime::tool_chime(voice_pitch_percent_.load()));
        }
    } else {
        const int restore_bri = std::clamp(pre_demo_brightness_, 15, 100);
        if (DeviceHelper::is_available()) {
            DeviceHelper::call_function_async(DeviceHelper::FunctionId::SetDisplayBacklightBrightness, restore_bri);
        }
        if (!is_sleeping_.load()) {
            saved_brightness_.store(restore_bri);
        }
        {
            const std::lock_guard<std::mutex> lock(idle_sleep_mutex_);
            idle_sleep_timer_.set_timeout_ms(static_cast<uint64_t>(pre_demo_sleep_s_) * 1000ULL);
            if (!is_sleeping_.load() && pre_demo_sleep_s_ > 0) {
                idle_sleep_timer_.arm(now_ms);
            }
        }
        FacePlayer::get_instance().show_badge("NORMAL", 0x34D399, 2.0F);
        if (!is_speaking_.load()) {
            play_chime(sound_chime::confirm_chime(voice_pitch_percent_.load()));
        }
    }
}

std::string RealTimeAgent::format_current_time() const
{
    const time_t now = time(nullptr);
    if (now < 1700000000) {
        return "unsynced";
    }
    std::string posix;
    std::string label;
    {
        const std::lock_guard<std::mutex> lock(tz_mutex_);
        posix = tz_posix_;
        label = tz_label_;
    }
    // Re-apply saved timezone if SvcSNTP reset TZ back to CST-8 during NTP sync.
    if (!posix.empty()) {
        const char *cur = getenv("TZ");
        if (!cur || posix != cur) {
            setenv("TZ", posix.c_str(), 1);
            tzset();
        }
    }
    struct tm local_tm {};
    localtime_r(&now, &local_tm);
    char buf[96];
    strftime(buf, sizeof(buf), "%A, %B %d, %Y at %I:%M %p", &local_tm);
    if (label.empty()) {
        const char *env_tz = getenv("TZ");
        label = (env_tz && env_tz[0]) ? env_tz : "local time";
    }
    return std::string(buf) + " (" + label + ")";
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
    }
    {
        const std::lock_guard<std::mutex> lock(memories_mutex_);
        instructions += memories_.format_for_prompt();
    }
    {
        const std::lock_guard<std::mutex> lock(custom_tools_mutex_);
        instructions += custom_tools_.format_for_prompt();
    }
    cJSON_AddItemToObject(session, "tools", cJSON_Parse(ASSISTANT_TOOLS));
    cJSON_AddStringToObject(session, "instructions", instructions.c_str());

    // audio.input
    cJSON_AddStringToObject(input_format, "type", "audio/pcm");
    cJSON_AddNumberToObject(input_format, "rate", 24000);
    cJSON_AddItemToObject(input, "format", input_format);
    cJSON *noise_reduction = cJSON_CreateObject();
    if (noise_reduction) {
        cJSON_AddStringToObject(noise_reduction, "type", "far_field");  // people talk to it from across a table
        cJSON_AddItemToObject(input, "noise_reduction", noise_reduction);
    }

    cJSON_AddStringToObject(turn_detection, "type", "server_vad");
    cJSON_AddNumberToObject(turn_detection, "threshold", 0.65);
    cJSON_AddNumberToObject(turn_detection, "prefix_padding_ms", 300);
    cJSON_AddNumberToObject(turn_detection, "silence_duration_ms", 850);
    cJSON_AddItemToObject(input, "turn_detection", turn_detection);
    cJSON_AddItemToObject(audio, "input", input);

    // audio.output
    cJSON_AddStringToObject(output_format, "type", "audio/pcm");
    cJSON_AddNumberToObject(output_format, "rate", 24000);
    cJSON_AddItemToObject(output, "format", output_format);
    cJSON_AddStringToObject(output, "voice", voice);
    const int pitch_pct = voice_pitch_percent_.load();
    if (pitch_pct > 100) {
        // Raising the pitch makes the speech faster, so ask for slower speech. The result is a little lively.
        static constexpr int LIVELY_PERCENT = 106;
        cJSON_AddNumberToObject(output, "speed", (LIVELY_PERCENT * 100 / pitch_pct) / 100.0);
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

void RealTimeAgent::notice(Movement movement)
{
    const uint64_t now_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
    if (is_sleeping_.load()) {
        if (movement == Movement::PickedUp || movement == Movement::Shaken) {
            ESP_LOGI(TAG, "Waking up on motion: %s", name_of(movement));
            request_wakeup();
        }
        return;
    }
    if (movement == Movement::Rocked) {
        if (last_rock_ms_ == 0 || now_ms > last_rock_ms_ + 3500ULL) {
            rock_start_ms_ = now_ms;
        }
        last_rock_ms_ = now_ms;
        if (!is_speaking_.load() && now_ms >= rock_start_ms_ + 13000ULL) {
            ESP_LOGI(TAG, "Rocked gently to sleep");
            rock_start_ms_ = 0;
            last_rock_ms_ = 0;
            request_idle_sleep();
        }
        return;
    }
    const char *what = nullptr;
    switch (movement) {
    case Movement::PickedUp: what = "picked you up"; break;
    case Movement::Shaken: what = "shook you, and you feel dizzy"; break;
    case Movement::Spun: what = "spun you around"; break;
    case Movement::UpsideDown: what = "is holding you upside down"; break;
    case Movement::Upright: what = "turned you the right way up again"; break;
    case Movement::Landed: what = "let you fall"; break;
    default: return;
    }
    rock_start_ms_ = 0;
    last_rock_ms_ = 0;
    note_activity();
    if (!session_configured_.load() || (noticed_ms_ != 0 && now_ms < noticed_ms_ + (movement == noticed_ ? 30000 : 3000))) {
        return;
    }
    noticed_ms_ = now_ms;
    noticed_ = movement;
    char json[256];
    snprintf(json, sizeof(json),
             "{\"type\":\"conversation.item.create\",\"item\":{\"type\":\"message\",\"role\":\"system\","
             "\"content\":[{\"type\":\"input_text\",\"text\":\"[The person just %s.]\"}]}}", what);
    send_control(json);
}

// Runs a function call requested by the model and returns a concise result string for the tool output.
std::string RealTimeAgent::execute_tool_call(const char *name, const char *args_json)
{
    using DeviceHelper = service::helper::Device;
    if (!name || !name[0]) {
        return "Unknown tool call.";
    }
    cJSON *args = (args_json && args_json[0]) ? cJSON_Parse(args_json) : nullptr;
    std::string out;

    if (strcmp(name, "show_feeling") == 0) {
        const char *feeling = cjson_str_or_empty(args, "feeling");
        const bool known = FacePlayer::get_instance().feel(feeling);
        ESP_LOGI(TAG, "Feeling: %s%s", feeling, known ? "" : " (unknown)");
        out = "Shown. Go on with your spoken answer if you have not given it yet.";
    } else if (strcmp(name, "set_volume") == 0) {
        if (!DeviceHelper::is_available()) {
            out = "Volume control is not available.";
        } else {
            int cur = 50;
            auto got = DeviceHelper::call_function_sync<double>(DeviceHelper::FunctionId::GetAudioPlayerVolume);
            if (got) {
                cur = static_cast<int>(got.value());
            }
            const cJSON *lvl_item = cJSON_GetObjectItemCaseSensitive(args, "level");
            const cJSON *dlt_item = cJSON_GetObjectItemCaseSensitive(args, "delta");
            const bool has_lvl = cJSON_IsNumber(lvl_item);
            const bool has_dlt = cJSON_IsNumber(dlt_item);
            const int target = device_tools::compute_percent(
                cur, has_lvl, has_lvl ? lvl_item->valueint : 0,
                has_dlt, has_dlt ? dlt_item->valueint : 0, 0, 100
            );
            DeviceHelper::call_function_async(DeviceHelper::FunctionId::SetAudioPlayerVolume, target);
            FacePlayer::get_instance().flash_toast(0x38F2C4, static_cast<float>(target) / 100.0F, 1.35F, false);
            ESP_LOGI(TAG, "Tool set_volume: %d -> %d", cur, target);
            out = "Volume set to " + std::to_string(target) + "%.";
        }
    } else if (strcmp(name, "set_brightness") == 0) {
        if (!DeviceHelper::is_available()) {
            out = "Brightness control is not available.";
        } else {
            int cur = 80;
            auto got = DeviceHelper::call_function_sync<double>(DeviceHelper::FunctionId::GetDisplayBacklightBrightness);
            if (got) {
                cur = static_cast<int>(got.value());
            }
            const cJSON *lvl_item = cJSON_GetObjectItemCaseSensitive(args, "level");
            const cJSON *dlt_item = cJSON_GetObjectItemCaseSensitive(args, "delta");
            const bool has_lvl = cJSON_IsNumber(lvl_item);
            const bool has_dlt = cJSON_IsNumber(dlt_item);
            const int target = device_tools::compute_percent(
                cur, has_lvl, has_lvl ? lvl_item->valueint : 0,
                has_dlt, has_dlt ? dlt_item->valueint : 0, has_lvl ? 0 : 10, 100
            );
            DeviceHelper::call_function_async(DeviceHelper::FunctionId::SetDisplayBacklightBrightness, target);
            FacePlayer::get_instance().flash_toast(0xFFD166, static_cast<float>(target) / 100.0F, 1.35F, false);
            if (!is_sleeping_.load()) {
                saved_brightness_.store(target);
            }
            ESP_LOGI(TAG, "Tool set_brightness: %d -> %d", cur, target);
            out = "Screen brightness set to " + std::to_string(target) + "%.";
        }
    } else if (strcmp(name, "set_coat") == 0) {
        const char *coat_str = cjson_str_or_empty(args, "coat");
        const int coat = device_tools::parse_coat_name(coat_str, true);
        if (coat < 0) {
            out = "Unknown fur color. Valid options are apricot, midnight, blossom, snow, mint, or rainbow.";
        } else if (!FacePlayer::get_instance().set_coat(coat)) {
            out = "Live face is not available on this screen.";
        } else {
            FacePlayer::get_instance().flash_toast(
                device_tools::costume_color_rgb(0, coat), 1.0F, 0.95F, coat == 5
            );
            save_coat_nvs(coat);
            ESP_LOGI(TAG, "Tool set_coat: %s (%d)", device_tools::coat_name(coat), coat);
            out = std::string("Fur color changed to ") + device_tools::coat_name(coat) + " and saved.";
        }
    } else if (strcmp(name, "set_costume") == 0) {
        const char *act_str = cjson_str_or_empty(args, "action");
        const char *col_str = cjson_str_or_empty(args, "color");
        const bool has_act = act_str && act_str[0] != '\0';
        const bool has_col = col_str && col_str[0] != '\0';
        if (!FacePlayer::get_instance().is_available()) {
            out = "Live face is not available on this screen.";
        } else if (!has_act && !has_col) {
            out = "Specify action (on/off/toggle/next) and/or color (auto/red/orange/yellow/lime/green/teal/cyan/blue/purple/pink/white/black/rainbow).";
        } else {
            int coat = FacePlayer::get_instance().coat();
            int costume = FacePlayer::get_instance().costume();
            int color = FacePlayer::get_instance().costume_color();
            bool valid = true;
            if (has_act) {
                const int act = device_tools::parse_costume_action(act_str);
                if (act < 0) {
                    out = "Unknown costume action. Valid options are on, off, toggle, or next.";
                    valid = false;
                } else if (act == 0) {
                    costume = 0;
                } else if (act == 1) {
                    costume = 1;
                } else if (act == 2) {
                    costume = costume ? 0 : 1;
                } else {
                    device_tools::advance_costume_cycle(coat, costume, FACE_COATS);
                    FacePlayer::get_instance().set_coat(coat);
                    save_coat_nvs(coat);
                }
            }
            if (valid && has_col) {
                const int parsed_col = device_tools::parse_costume_color(col_str);
                if (parsed_col < 0) {
                    out = "Unknown costume color. Valid options are auto, red, orange, yellow, lime, green, teal, cyan, blue, purple, pink, white, black, or rainbow.";
                    valid = false;
                } else {
                    color = parsed_col;
                    FacePlayer::get_instance().set_costume_color(color);
                    save_costume_color_nvs(color);
                    if (!has_act) {
                        costume = 1;
                    }
                }
            }
            if (valid) {
                FacePlayer::get_instance().set_costume(costume);
                FacePlayer::get_instance().flash_toast(
                    device_tools::costume_color_rgb(costume ? color : 0, coat), 1.0F, 0.95F,
                    (costume && color == 13) || (coat == 5 && (!costume || color == 0))
                );
                save_costume_nvs(costume);
                if (!is_speaking_.load()) {
                    play_chime(has_col ? sound_chime::color_chime(color, voice_pitch_percent_.load())
                                       : (costume ? sound_chime::hero_chime(voice_pitch_percent_.load())
                                                  : sound_chime::confirm_chime(voice_pitch_percent_.load())));
                }
                const char *cname = device_tools::costume_name(coat, costume);
                const char *colname = device_tools::costume_color_name(color);
                ESP_LOGI(TAG, "Tool set_costume: coat=%s (%d) costume=%s (%d) color=%s (%d)",
                         device_tools::coat_name(coat), coat, cname, costume, colname, color);
                out = std::string("Costume set to ") + cname + " (" + device_tools::coat_name(coat) +
                      " coat, color=" + colname + ") and saved.";
            }
        }
    } else if (strcmp(name, "set_timer") == 0) {
        const cJSON *sec_item = cJSON_GetObjectItemCaseSensitive(args, "seconds");
        const int sec_i = cJSON_IsNumber(sec_item) ? sec_item->valueint : 0;
        const uint32_t sec = sec_i > 0 ? static_cast<uint32_t>(sec_i) : 0U;
        const char *label = cjson_str_or_empty(args, "label");
        const uint64_t now_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
        bool ok = false;
        {
            const std::lock_guard<std::mutex> lock(timers_mutex_);
            ok = timers_.add(now_ms, sec, label ? label : "", out);
        }
        if (ok && countdown_timer_ && !esp_timer_is_active(countdown_timer_)) {
            esp_timer_start_periodic(countdown_timer_, 500000ULL);
        }
        sync_timer_face(now_ms);
        ESP_LOGI(TAG, "Tool set_timer: %s", out.c_str());
    } else if (strcmp(name, "cancel_timer") == 0) {
        const char *label = cjson_str_or_empty(args, "label");
        int cancelled = 0;
        bool still_active = false;
        {
            const std::lock_guard<std::mutex> lock(timers_mutex_);
            cancelled = timers_.cancel(label ? label : "");
            still_active = timers_.has_active();
        }
        if (!still_active && countdown_timer_) {
            esp_timer_stop(countdown_timer_);
        }
        sync_timer_face(static_cast<uint64_t>(esp_timer_get_time() / 1000));
        if (cancelled > 0 && !is_speaking_.load()) {
            play_chime(sound_chime::cancel_chime(voice_pitch_percent_.load()));
        }
        out = cancelled > 0
            ? ("Cancelled " + std::to_string(cancelled) + (cancelled == 1 ? " timer." : " timers."))
            : "No matching active timers found.";
        ESP_LOGI(TAG, "Tool cancel_timer: %s", out.c_str());
    } else if (strcmp(name, "go_to_sleep") == 0) {
        sleep_after_reply_.store(true);
        ESP_LOGI(TAG, "Tool go_to_sleep: will sleep after reply finishes");
        out = "Going to sleep right after you say a brief goodnight.";
    } else if (strcmp(name, "get_current_time") == 0) {
        const char *show_str = cjson_str_or_empty(args, "show");
        const std::string formatted = format_current_time();
        if (formatted != "unsynced") {
            sync_clock_face();
            if (show_str && strcmp(show_str, "date") == 0) {
                time_t now_s = 0;
                struct tm lt{};
                time(&now_s);
                localtime_r(&now_s, &lt);
                FacePlayer::get_instance().show_locket(
                    device_tools::format_date_badge(lt.tm_mon, lt.tm_mday), 7, 0xFFD166u, 6.0F);
            } else if (!show_str || strcmp(show_str, "none") != 0) {
                FacePlayer::get_instance().peek_clock(6.0F);
            }
        }
        ESP_LOGI(TAG, "Tool get_current_time (show=%s): %s",
                 show_str && show_str[0] ? show_str : "time", formatted.c_str());
        out = formatted == "unsynced"
            ? "Clock has not synced with NTP yet."
            : ("Current time is " + formatted + ".");
    } else if (strcmp(name, "show_locket") == 0) {
        const char *txt = cjson_str_or_empty(args, "text");
        const char *icon_str = cjson_str_or_empty(args, "icon");
        const char *col_str = cjson_str_or_empty(args, "color");
        const cJSON *sec_item = cJSON_GetObjectItemCaseSensitive(args, "seconds");
        const float dur = cJSON_IsNumber(sec_item)
            ? std::clamp(static_cast<float>(sec_item->valuedouble), 1.0F, 30.0F)
            : 6.0F;
        if (!txt || txt[0] == '\0') {
            out = "Provide short text (up to 8 characters) to display on the collar locket.";
        } else {
            const int icon = device_tools::parse_locket_icon(icon_str ? icon_str : "");
            const uint32_t col = device_tools::parse_locket_color(col_str ? col_str : "", 0xFFD166u);
            FacePlayer::get_instance().show_locket(txt, icon, col, dur);
            out = std::string("Showing \"") + txt + "\" on collar locket for " +
                  std::to_string(static_cast<int>(dur + 0.5F)) + " s.";
            ESP_LOGI(TAG, "Tool show_locket: '%s' icon=%d col=0x%06lx dur=%.1f",
                     txt, icon, static_cast<unsigned long>(col), dur);
        }
    } else if (strcmp(name, "set_location") == 0) {
        const char *city_in = cjson_str_or_empty(args, "city");
        if (!city_in || city_in[0] == '\0') {
            out = "Please provide a city name.";
        } else {
            std::string geo_body;
            const std::string geo_url =
                "http://geocoding-api.open-meteo.com/v1/search?name=" +
                device_tools::url_encode_simple(city_in) + "&count=1";
            bool ok = false;
            std::string resolved;
            double lat = 0.0, lon = 0.0;
            if (http_get_json_psram(geo_url, geo_body)) {
                cJSON *gj = cJSON_Parse(geo_body.c_str());
                const cJSON *res = gj ? cJSON_GetObjectItemCaseSensitive(gj, "results") : nullptr;
                const cJSON *first = (res && cJSON_IsArray(res) && cJSON_GetArraySize(res) > 0)
                    ? cJSON_GetArrayItem(res, 0) : nullptr;
                const cJSON *jlat = first ? cJSON_GetObjectItemCaseSensitive(first, "latitude") : nullptr;
                const cJSON *jlon = first ? cJSON_GetObjectItemCaseSensitive(first, "longitude") : nullptr;
                const cJSON *jname = first ? cJSON_GetObjectItemCaseSensitive(first, "name") : nullptr;
                if (cJSON_IsNumber(jlat) && cJSON_IsNumber(jlon)) {
                    lat = jlat->valuedouble;
                    lon = jlon->valuedouble;
                    resolved = (jname && cJSON_IsString(jname) && jname->valuestring)
                        ? jname->valuestring : city_in;
                    ok = true;
                }
                if (gj) cJSON_Delete(gj);
            }
            if (ok) {
                {
                    const std::lock_guard<std::mutex> lock(loc_mutex_);
                    home_city_ = resolved;
                    home_lat_ = lat;
                    home_lon_ = lon;
                    has_home_loc_ = true;
                }
                save_location_nvs(resolved, lat, lon);
                std::string short_city = resolved.substr(0, 8);
                FacePlayer::get_instance().show_locket(short_city, 1, 0x34D399u, 5.0F);
                out = "Home location saved as " + resolved + ".";
                if (!is_speaking_.load()) {
                    play_chime(sound_chime::confirm_chime(voice_pitch_percent_.load()));
                }
            } else {
                out = std::string("Could not find location \"") + city_in + "\".";
            }
            ESP_LOGI(TAG, "Tool set_location: %s", out.c_str());
        }
    } else if (strcmp(name, "set_accessory") == 0) {
        const char *mode_str = cjson_str_or_empty(args, "mode");
        const int mode = device_tools::parse_accessory(mode_str ? mode_str : "");
        if (mode < 0) {
            out = "Unknown accessory. Try none, sunglasses, glasses, or party.";
        } else {
            FacePlayer::get_instance().set_accessory(mode);
            save_accessory_nvs(mode);
            if (!is_speaking_.load()) {
                play_chime(mode == 3 ? sound_chime::party_chime(voice_pitch_percent_.load())
                                     : sound_chime::confirm_chime(voice_pitch_percent_.load()));
            }
            out = std::string("Accessory set to ") + device_tools::accessory_name(mode) + " and saved.";
            ESP_LOGI(TAG, "Tool set_accessory: %s (%d)", device_tools::accessory_name(mode), mode);
        }
    } else if (strcmp(name, "give_treat") == 0) {
        const char *kind_str = cjson_str_or_empty(args, "kind");
        const int kind = device_tools::parse_treat_kind(kind_str ? kind_str : "fish");
        FacePlayer::get_instance().toss_treat(kind);
        FacePlayer::get_instance().feel("yummy");
        FacePlayer::get_instance().show_locket("YUM!", 0, 0xFF7EB6u, 3.2F);
        if (!is_speaking_.load()) {
            play_chime(sound_chime::chomp_chime(voice_pitch_percent_.load()));
        }
        out = std::string("Tossed Mango a tasty ") + device_tools::treat_kind_name(kind) + " treat! Nom nom!";
        ESP_LOGI(TAG, "Tool give_treat: %s", device_tools::treat_kind_name(kind));
    } else if (strcmp(name, "fun_buddy") == 0) {
        const char *act_str = cjson_str_or_empty(args, "action");
        const std::string act = (act_str && act_str[0]) ? act_str : "purr";
        const int p = voice_pitch_percent_.load();
        if (act == "purr") {
            FacePlayer::get_instance().feel("proud");
            FacePlayer::get_instance().show_locket("PURRR", 0, 0xFF7EB6u, 3.5F);
            if (!is_speaking_.load()) play_chime(sound_chime::purr_chime(900, p));
            out = "Mango curls up and gives a big cozy purr!";
        } else if (act == "laser") {
            FacePlayer::get_instance().trigger_laser_auto(5.5F);
            FacePlayer::get_instance().show_locket("POUNCE!", 9, 0xFF5A5Fu, 3.5F);
            if (!is_speaking_.load()) play_chime(sound_chime::wake_chime(p));
            out = "Laser dot active! Mango is hunting and chasing it across the screen.";
        } else if (act == "disco") {
            FacePlayer::get_instance().set_accessory(3);
            FacePlayer::get_instance().trigger_weather_fx(4, 8.0F);
            FacePlayer::get_instance().feel("giggling");
            FacePlayer::get_instance().show_locket("DISCO!", 1, 0xF15BB5u, 4.5F);
            if (!is_speaking_.load()) play_chime(sound_chime::party_chime(p));
            out = "Disco party mode started with party hat, rainbow rim, and sparkles!";
        } else if (act == "focus") {
            const cJSON *min_item = cJSON_GetObjectItemCaseSensitive(args, "minutes");
            const int mins = cJSON_IsNumber(min_item) ? std::clamp(min_item->valueint, 1, 120) : 25;
            FacePlayer::get_instance().set_accessory(2);
            FacePlayer::get_instance().set_ambient_mode(1);
            FacePlayer::get_instance().show_locket("FOCUS", 7, 0x38D9FFu, 4.0F);
            const uint64_t now_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
            {
                const std::lock_guard<std::mutex> lock(timers_mutex_);
                std::string timer_msg;
                timers_.add(now_ms, static_cast<uint32_t>(mins) * 60U, "focus", timer_msg);
            }
            if (countdown_timer_) {
                esp_timer_stop(countdown_timer_);
                esp_timer_start_periodic(countdown_timer_, 500 * 1000);
            }
            sync_timer_face(now_ms);
            if (!is_speaking_.load()) play_chime(sound_chime::confirm_chime(p));
            out = "Focus mode on: reading glasses equipped, breathing glow on, " + std::to_string(mins) + "-minute timer started.";
        } else if (act == "sneeze") {
            FacePlayer::get_instance().boop();
            if (!is_speaking_.load()) play_chime(sound_chime::sneeze_chime(p));
            out = "Achoo! Mango did a tiny adorable kitten sneeze!";
        } else if (act == "snow" || act == "rain" || act == "sunbeams") {
            const int fx = device_tools::parse_weather_fx(act);
            FacePlayer::get_instance().trigger_weather_fx(fx, 8.0F);
            out = "Showing " + act + " effect on Mango's screen.";
        } else if (act == "trick") {
            const uint32_t r = esp_random() % 3u;
            if (r == 0u) {
                FacePlayer::get_instance().set_accessory(1);
                FacePlayer::get_instance().feel("smug");
                FacePlayer::get_instance().show_locket("SO COOL", 1, 0xFFD166u, 3.8F);
                out = "Mango flips on cool sunglasses and strikes a smug pose!";
            } else if (r == 1u) {
                FacePlayer::get_instance().trigger_laser_auto(4.5F);
                out = "Mango pounces on a surprise red laser dot!";
            } else {
                FacePlayer::get_instance().feel("dizzy");
                FacePlayer::get_instance().trigger_weather_fx(4, 5.0F);
                out = "Mango does a silly spinning disco dance!";
            }
            if (!is_speaking_.load()) play_chime(sound_chime::party_chime(p));
        } else {
            out = "Unknown fun buddy action.";
        }
        ESP_LOGI(TAG, "Tool fun_buddy: %s -> %s", act.c_str(), out.c_str());
    } else if (strcmp(name, "simon_game") == 0) {
        const char *act_str = cjson_str_or_empty(args, "action");
        const std::string act = (act_str && act_str[0]) ? act_str : "start";
        if (act == "start") {
            start_simon_game();
            int best = 0;
            { const std::lock_guard<std::mutex> lock(simon_mutex_); best = simon_.high_score(); }
            out = "Bezel Simon Says started! Watch the glowing rim colors and tap the matching quadrants. High score is " + std::to_string(best) + ".";
        } else if (act == "stop") {
            stop_simon_game();
            out = "Simon Says stopped.";
        } else {
            int score = 0, best = 0;
            bool playing = false;
            {
                const std::lock_guard<std::mutex> lock(simon_mutex_);
                score = simon_.score();
                best = simon_.high_score();
                playing = simon_.is_active();
            }
            out = std::string(playing ? "Simon Says is active" : "Simon Says is idle") +
                  ": score=" + std::to_string(score) + ", high score=" + std::to_string(best) + ".";
        }
        ESP_LOGI(TAG, "Tool simon_game (%s): %s", act.c_str(), out.c_str());
    } else if (strcmp(name, "get_weather") == 0) {
        const char *kind_str = cjson_str_or_empty(args, "kind");
        const char *city_in = cjson_str_or_empty(args, "city");
        const std::string kind = (kind_str && kind_str[0]) ? kind_str : "temp";
        double lat = 39.7392, lon = -104.9903;
        std::string city_label;
        {
            const std::lock_guard<std::mutex> lock(loc_mutex_);
            if (has_home_loc_) {
                lat = home_lat_; lon = home_lon_; city_label = home_city_;
            }
        }
        if (city_label.empty()) {
            const std::lock_guard<std::mutex> lock(tz_mutex_);
            device_tools::default_city_for_tz(tz_label_, lat, lon, city_label);
        }
        bool geo_ok = true;
        if (city_in && city_in[0]) {
            std::string geo_body;
            const std::string geo_url =
                "http://geocoding-api.open-meteo.com/v1/search?name=" +
                device_tools::url_encode_simple(city_in) + "&count=1";
            if (http_get_json_psram(geo_url, geo_body)) {
                cJSON *gj = cJSON_Parse(geo_body.c_str());
                const cJSON *res = gj ? cJSON_GetObjectItemCaseSensitive(gj, "results") : nullptr;
                const cJSON *first = (res && cJSON_IsArray(res) && cJSON_GetArraySize(res) > 0)
                    ? cJSON_GetArrayItem(res, 0) : nullptr;
                const cJSON *jlat = first ? cJSON_GetObjectItemCaseSensitive(first, "latitude") : nullptr;
                const cJSON *jlon = first ? cJSON_GetObjectItemCaseSensitive(first, "longitude") : nullptr;
                const cJSON *jname = first ? cJSON_GetObjectItemCaseSensitive(first, "name") : nullptr;
                if (cJSON_IsNumber(jlat) && cJSON_IsNumber(jlon)) {
                    lat = jlat->valuedouble;
                    lon = jlon->valuedouble;
                    city_label = (jname && cJSON_IsString(jname) && jname->valuestring)
                        ? jname->valuestring : city_in;
                } else {
                    geo_ok = false;
                }
                if (gj) cJSON_Delete(gj);
            } else {
                geo_ok = false;
            }
        }
        if (!geo_ok) {
            out = std::string("Could not look up location \"") + (city_in ? city_in : "") + "\".";
        } else {
            char coord[64];
            snprintf(coord, sizeof(coord), "latitude=%.4f&longitude=%.4f", lat, lon);
            std::string parts;
            bool any_ok = false;
            int badge_icon = 8;
            uint32_t badge_col = 0xFFD166u;
            std::string badge_txt;
            int wx_fx = 0;

            if (kind == "forecast") {
                std::string fbody;
                const std::string furl = std::string("http://api.open-meteo.com/v1/forecast?") + coord +
                    "&daily=weather_code,temperature_2m_max,temperature_2m_min,precipitation_probability_max&forecast_days=1&temperature_unit=fahrenheit&timezone=auto";
                if (http_get_json_psram(furl, fbody)) {
                    cJSON *fj = cJSON_Parse(fbody.c_str());
                    const cJSON *dl = fj ? cJSON_GetObjectItemCaseSensitive(fj, "daily") : nullptr;
                    const cJSON *jhi = dl ? cJSON_GetObjectItemCaseSensitive(dl, "temperature_2m_max") : nullptr;
                    const cJSON *jlo = dl ? cJSON_GetObjectItemCaseSensitive(dl, "temperature_2m_min") : nullptr;
                    const cJSON *jpp = dl ? cJSON_GetObjectItemCaseSensitive(dl, "precipitation_probability_max") : nullptr;
                    const cJSON *jwc = dl ? cJSON_GetObjectItemCaseSensitive(dl, "weather_code") : nullptr;
                    if (jhi && cJSON_IsArray(jhi) && cJSON_GetArraySize(jhi) > 0 &&
                        jlo && cJSON_IsArray(jlo) && cJSON_GetArraySize(jlo) > 0) {
                        any_ok = true;
                        const int hi = static_cast<int>(std::lround(cJSON_GetArrayItem(jhi, 0)->valuedouble));
                        const int lo = static_cast<int>(std::lround(cJSON_GetArrayItem(jlo, 0)->valuedouble));
                        const int pp = (jpp && cJSON_IsArray(jpp) && cJSON_GetArraySize(jpp) > 0)
                            ? static_cast<int>(std::lround(cJSON_GetArrayItem(jpp, 0)->valuedouble)) : -1;
                        const int wc = (jwc && cJSON_IsArray(jwc) && cJSON_GetArraySize(jwc) > 0)
                            ? cJSON_GetArrayItem(jwc, 0)->valueint : 0;
                        parts = city_label + " forecast: high " + std::to_string(hi) + "°F, low " +
                                std::to_string(lo) + "°F, " + device_tools::wmo_weather_desc(wc);
                        if (pp >= 0) parts += ", " + std::to_string(pp) + "% precip chance";
                        badge_txt = device_tools::format_forecast_badge(hi, lo);
                        badge_icon = device_tools::wmo_weather_icon(wc, true);
                        badge_col = hi >= 82 ? 0xFB923Cu : (lo <= 32 ? 0x60A5FAu : 0xFFD166u);
                        wx_fx = (badge_icon == 1) ? 1 : (badge_icon == 4 ? 2 : ((wc >= 71 && wc <= 77) || wc == 85 || wc == 86 ? 3 : 0));
                    }
                    if (fj) cJSON_Delete(fj);
                }
            } else if (kind == "temp" || kind == "humidity" || kind == "both" || kind == "weather") {
                std::string wbody;
                const std::string wurl = std::string("http://api.open-meteo.com/v1/forecast?") + coord +
                    "&current=temperature_2m,relative_humidity_2m,weather_code,is_day&temperature_unit=fahrenheit";
                if (http_get_json_psram(wurl, wbody)) {
                    cJSON *wj = cJSON_Parse(wbody.c_str());
                    const cJSON *cur = wj ? cJSON_GetObjectItemCaseSensitive(wj, "current") : nullptr;
                    const cJSON *jt = cur ? cJSON_GetObjectItemCaseSensitive(cur, "temperature_2m") : nullptr;
                    const cJSON *jh = cur ? cJSON_GetObjectItemCaseSensitive(cur, "relative_humidity_2m") : nullptr;
                    const cJSON *jc = cur ? cJSON_GetObjectItemCaseSensitive(cur, "weather_code") : nullptr;
                    const cJSON *jd = cur ? cJSON_GetObjectItemCaseSensitive(cur, "is_day") : nullptr;
                    if (cJSON_IsNumber(jt)) {
                        any_ok = true;
                        const int tf = static_cast<int>(std::lround(jt->valuedouble));
                        const int hum = cJSON_IsNumber(jh) ? static_cast<int>(std::lround(jh->valuedouble)) : -1;
                        const int wcode = cJSON_IsNumber(jc) ? jc->valueint : 0;
                        const bool is_day = !cJSON_IsNumber(jd) || jd->valueint != 0;
                        parts = city_label + ": " + std::to_string(tf) + "°F, " + device_tools::wmo_weather_desc(wcode);
                        if (hum >= 0) parts += ", " + std::to_string(hum) + "% humidity";
                        if (kind == "humidity" && hum >= 0) {
                            badge_txt = std::to_string(hum) + "% HUM";
                            badge_icon = 4;
                            badge_col = 0x38D9FFu;
                        } else {
                            badge_txt = device_tools::format_temp_badge(tf);
                            badge_icon = device_tools::wmo_weather_icon(wcode, is_day);
                            badge_col = tf >= 82 ? 0xFB923Cu : (tf <= 40 ? 0x60A5FAu : 0xFFD166u);
                        }
                        if (wcode == 0 && is_day) wx_fx = 1;
                        else if ((wcode >= 51 && wcode <= 67) || (wcode >= 80 && wcode <= 82) || wcode >= 95) wx_fx = 2;
                        else if ((wcode >= 71 && wcode <= 77) || wcode == 85 || wcode == 86) wx_fx = 3;
                    }
                    if (wj) cJSON_Delete(wj);
                }
            }
            if (kind == "aqi" || kind == "both") {
                std::string abody;
                const std::string aurl = std::string("http://air-quality-api.open-meteo.com/v1/air-quality?") +
                    coord + "&current=us_aqi";
                if (http_get_json_psram(aurl, abody)) {
                    cJSON *aj = cJSON_Parse(abody.c_str());
                    const cJSON *cur = aj ? cJSON_GetObjectItemCaseSensitive(aj, "current") : nullptr;
                    const cJSON *ja = cur ? cJSON_GetObjectItemCaseSensitive(cur, "us_aqi") : nullptr;
                    if (cJSON_IsNumber(ja)) {
                        any_ok = true;
                        const int aqi = static_cast<int>(std::lround(ja->valuedouble));
                        if (!parts.empty()) parts += "; ";
                        else parts = city_label + ": ";
                        parts += "US AQI " + std::to_string(aqi) + " (" + device_tools::aqi_label(aqi) + ")";
                        if (kind == "aqi" || badge_txt.empty()) {
                            badge_txt = device_tools::format_aqi_badge(aqi);
                            badge_icon = aqi <= 100 ? 5 : 6;
                            badge_col = device_tools::aqi_accent_color(aqi);
                        }
                    }
                    if (aj) cJSON_Delete(aj);
                }
            }
            if (any_ok) {
                if (!badge_txt.empty()) {
                    FacePlayer::get_instance().show_locket(badge_txt, badge_icon, badge_col, 6.5F);
                }
                if (wx_fx > 0) {
                    FacePlayer::get_instance().trigger_weather_fx(wx_fx, 6.5F);
                }
                out = parts + ".";
            } else {
                out = "Could not reach Open-Meteo right now.";
            }
        }
        ESP_LOGI(TAG, "Tool get_weather (%s, %s): %s", kind.c_str(), city_label.c_str(), out.c_str());
    } else if (strcmp(name, "set_timezone") == 0) {
        const char *tz_in = cjson_str_or_empty(args, "timezone");
        std::string posix_tz;
        std::string tz_lbl;
        if (!device_tools::parse_timezone(tz_in ? tz_in : "", posix_tz, tz_lbl)) {
            out = "Unrecognized timezone. Try Pacific, Mountain, Central, Eastern, UTC, London, Tokyo, or a POSIX TZ string.";
        } else {
            setenv("TZ", posix_tz.c_str(), 1);
            tzset();
            {
                const std::lock_guard<std::mutex> lock(tz_mutex_);
                tz_posix_ = posix_tz;
                tz_label_ = tz_lbl;
            }
            save_timezone_nvs(posix_tz, tz_lbl);
            const std::string now_str = format_current_time();
            if (now_str != "unsynced") {
                sync_clock_face();
                FacePlayer::get_instance().peek_clock(6.0F);
            }
            ESP_LOGI(TAG, "Tool set_timezone: %s (%s) -> %s", tz_lbl.c_str(), posix_tz.c_str(), now_str.c_str());
            out = "Timezone set to " + tz_lbl + " and saved. Local time is now " + now_str + ".";
        }
    } else if (strcmp(name, "set_sleep_timeout") == 0) {
        const cJSON *sec_item = cJSON_GetObjectItemCaseSensitive(args, "seconds");
        const int raw = cJSON_IsNumber(sec_item) ? sec_item->valueint : 90;
        const int clamped = device_tools::clamp_idle_sleep_seconds(raw);
        const uint64_t now_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
        {
            const std::lock_guard<std::mutex> lock(idle_sleep_mutex_);
            idle_sleep_seconds_ = static_cast<uint32_t>(clamped);
            idle_sleep_timer_.set_timeout_ms(static_cast<uint64_t>(clamped) * 1000ULL);
            if (!is_sleeping_.load()) {
                idle_sleep_timer_.arm(now_ms);
            }
        }
        save_idle_sleep_nvs(static_cast<uint32_t>(clamped));
        out = clamped == 0
            ? "Auto-sleep disabled and saved."
            : ("Auto-sleep timeout set to " + device_tools::format_duration_sec(static_cast<uint32_t>(clamped)) + " and saved.");
        ESP_LOGI(TAG, "Tool set_sleep_timeout: %s", out.c_str());
    } else if (strcmp(name, "set_voice_pitch") == 0) {
        const cJSON *pct_item = cJSON_GetObjectItemCaseSensitive(args, "percent");
        const int raw = cJSON_IsNumber(pct_item) ? pct_item->valueint : DEFAULT_VOICE_PITCH_PERCENT;
        const int clamped = device_tools::clamp_voice_pitch(raw);
        voice_pitch_percent_.store(clamped);
        {
            const std::lock_guard<std::mutex> lock(speech_mutex_);
            voice_pitch_.set_percent(clamped);
        }
        save_pitch_nvs(clamped);
        send_session_update();
        out = "Voice pitch set to " + std::to_string(clamped) + "% and saved.";
        ESP_LOGI(TAG, "Tool set_voice_pitch: %d%%", clamped);
    } else if (strcmp(name, "remember_fact") == 0) {
        const char *fact = cjson_str_or_empty(args, "fact");
        bool ok = false;
        {
            const std::lock_guard<std::mutex> lock(memories_mutex_);
            ok = memories_.remember(fact ? fact : "", out);
        }
        if (ok) {
            save_memories_nvs();
            send_session_update();
            if (!is_speaking_.load()) {
                play_chime(sound_chime::confirm_chime(voice_pitch_percent_.load()));
            }
        }
        ESP_LOGI(TAG, "Tool remember_fact: %s", out.c_str());
    } else if (strcmp(name, "forget_fact") == 0) {
        const char *query = cjson_str_or_empty(args, "query");
        int removed = 0;
        {
            const std::lock_guard<std::mutex> lock(memories_mutex_);
            removed = memories_.forget(query ? query : "");
        }
        if (removed > 0) {
            save_memories_nvs();
            send_session_update();
        }
        out = removed > 0
            ? ("Forgot " + std::to_string(removed) + (removed == 1 ? " memory." : " memories."))
            : "No matching memories found.";
        ESP_LOGI(TAG, "Tool forget_fact: %s", out.c_str());
    } else if (strcmp(name, "list_memories") == 0) {
        const char *query = cjson_str_or_empty(args, "query");
        std::string listed;
        {
            const std::lock_guard<std::mutex> lock(memories_mutex_);
            listed = (query && query[0] != '\0') ? memories_.search(query) : memories_.list();
        }
        out = (query && query[0] != '\0')
            ? ("Matching memories for \"" + std::string(query) + "\": " + listed + ".")
            : ("Saved memories: " + listed + ".");
        ESP_LOGI(TAG, "Tool list_memories: %s", out.c_str());
    } else if (strcmp(name, "set_barge_in_mode") == 0) {
        const char *mode_str = cjson_str_or_empty(args, "mode");
        const int mode = device_tools::parse_barge_in_mode(mode_str ? mode_str : "");
        if (mode < 0) {
            out = "Unknown interruption mode. Valid options are normal, sensitive, strict, or off.";
        } else {
            barge_in_mode_.store(mode);
            save_barge_in_mode_nvs(mode);
            out = std::string("Interruption sensitivity set to ") +
                  device_tools::barge_in_mode_name(mode) + " and saved.";
            ESP_LOGI(TAG, "Tool set_barge_in_mode: %s (%d)",
                     device_tools::barge_in_mode_name(mode), mode);
        }
    } else if (strcmp(name, "set_ambient_mode") == 0) {
        const char *mode_str = cjson_str_or_empty(args, "mode");
        const int mode = device_tools::parse_ambient_mode(mode_str ? mode_str : "");
        if (mode < 0) {
            out = "Unknown ambient mode. Valid options are normal, breathing, or nightlight.";
        } else {
            FacePlayer::get_instance().set_ambient_mode(mode);
            save_ambient_mode_nvs(mode);
            out = std::string("Ambient glow mode set to ") +
                  device_tools::ambient_mode_name(mode) + " and saved.";
            ESP_LOGI(TAG, "Tool set_ambient_mode: %s (%d)",
                     device_tools::ambient_mode_name(mode), mode);
        }
    } else if (strcmp(name, "set_clock_mode") == 0) {
        const char *mode_str = cjson_str_or_empty(args, "mode");
        const int mode = device_tools::parse_clock_mode(mode_str ? mode_str : "");
        if (mode < 0) {
            out = "Unknown clock mode. Valid options are on_demand, bedside, or always.";
        } else {
            FacePlayer::get_instance().set_clock_mode(mode);
            save_clock_mode_nvs(mode);
            if (mode == 1) {
                sync_clock_face();
            }
            out = std::string("Collar clock mode set to ") +
                  device_tools::clock_mode_name(mode) + " and saved.";
            ESP_LOGI(TAG, "Tool set_clock_mode: %s (%d)",
                     device_tools::clock_mode_name(mode), mode);
        }
    } else if (strcmp(name, "roll_dice") == 0) {
        const char *spec = cjson_str_or_empty(args, "spec");
        device_tools::DiceRollResult r;
        const bool ok = device_tools::roll_dnd_dice(spec && spec[0] ? spec : "d6", []() { return esp_random(); }, r);
        out = r.message;
        if (ok) {
            const uint32_t anim_seed = esp_random();
            const int flags = (r.show_two_dice ? 1 : 0) |
                              (r.is_coin ? 2 : 0) |
                              (r.is_percentile ? 4 : 0) |
                              (r.is_crit_high ? 8 : 0) |
                              (r.is_crit_low ? 16 : 0);
            if (r.sides >= 2) {
                int vals[FACE_MAX_DICE]{};
                uint8_t kp[FACE_MAX_DICE]{};
                int n_shown = 1;
                if (r.is_percentile) {
                    n_shown = 2;
                    vals[0] = r.primary_die; vals[1] = r.secondary_die;
                    kp[0] = 1; kp[1] = 1;
                } else if (r.count <= FACE_MAX_DICE && !r.rolls.empty()) {
                    n_shown = static_cast<int>(r.rolls.size());
                    for (int i = 0; i < n_shown; ++i) {
                        vals[i] = r.rolls[static_cast<size_t>(i)];
                        kp[i] = (i < static_cast<int>(r.kept.size()) && r.kept[static_cast<size_t>(i)]) ? 1U : 0U;
                    }
                } else if (!r.rolls.empty()) {
                    n_shown = FACE_MAX_DICE;
                    for (int i = 0; i < n_shown; ++i) {
                        const size_t idx = (static_cast<size_t>(i) * r.rolls.size()) / static_cast<size_t>(n_shown);
                        vals[i] = r.rolls[idx];
                        kp[i] = (idx < r.kept.size() && r.kept[idx]) ? 1U : 0U;
                    }
                } else {
                    vals[0] = r.primary_die;
                    kp[0] = 1U;
                }
                FacePlayer::get_instance().roll_dice_many(r.sides, vals, kp, n_shown, r.count, flags, anim_seed);
            }
            if (r.count > 1 || r.modifier != 0 || r.sides == 0 || r.is_crit_high || r.is_crit_low) {
                FacePlayer::get_instance().show_badge(
                    r.badge, r.is_crit_high ? 0xFFE066 : (r.is_crit_low ? 0xFF5A5F : 0xFFD166), 4.8F
                );
            }
            if (r.is_crit_high) {
                FacePlayer::get_instance().feel("excited");
            } else if (r.is_crit_low) {
                FacePlayer::get_instance().feel("surprised");
            }
            if (!is_speaking_.load()) {
                play_chime(sound_chime::dice_tumble_chime(r.sides, r.is_crit_high, r.is_crit_low, esp_random(),
                                                          voice_pitch_percent_.load()));
            }
        }
        ESP_LOGI(TAG, "Tool roll_dice (%s): %s", spec && spec[0] ? spec : "d6", out.c_str());
    } else if (strcmp(name, "set_demo_mode") == 0) {
        const cJSON *en_item = cJSON_GetObjectItemCaseSensitive(args, "enabled");
        const bool enabled = cJSON_IsTrue(en_item);
        apply_demo_mode(enabled);
        out = enabled
            ? "Studio demo mode enabled: brightness set to 50%, volume 85%, auto-sleep paused."
            : "Studio demo mode disabled: brightness and auto-sleep restored.";
        ESP_LOGI(TAG, "Tool set_demo_mode: %s", enabled ? "on" : "off");
    } else if (strcmp(name, "stopwatch") == 0) {
        const char *act = cjson_str_or_empty(args, "action");
        const uint64_t now_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
        if (strcmp(act, "start") == 0) {
            bool resumed = false;
            std::string desc;
            {
                const std::lock_guard<std::mutex> lock(stopwatch_mutex_);
                resumed = stopwatch_.has_elapsed() && !stopwatch_.is_running();
                stopwatch_.start(now_ms);
                desc = stopwatch_.describe(now_ms);
            }
            if (!is_speaking_.load()) {
                play_chime(sound_chime::confirm_chime(voice_pitch_percent_.load()));
            }
            out = resumed ? ("Stopwatch resumed at " + desc + ".") : "Stopwatch started.";
        } else if (strcmp(act, "lap") == 0) {
            uint64_t lap_ms = 0;
            size_t lap_num = 0;
            bool ok = false;
            bool running = false;
            {
                const std::lock_guard<std::mutex> lock(stopwatch_mutex_);
                running = stopwatch_.is_running();
                ok = stopwatch_.lap(now_ms, lap_ms);
                lap_num = stopwatch_.lap_count();
            }
            if (ok) {
                if (!is_speaking_.load()) {
                    play_chime(sound_chime::confirm_chime(voice_pitch_percent_.load()));
                }
                out = "Lap " + std::to_string(lap_num) + " recorded at " + device_tools::Stopwatch::format_ms(lap_ms) + ".";
            } else {
                out = running ? "Maximum of 8 laps reached." : "Stopwatch is not running.";
            }
        } else if (strcmp(act, "stop") == 0) {
            uint64_t total_ms = 0;
            bool stopped = false;
            {
                const std::lock_guard<std::mutex> lock(stopwatch_mutex_);
                stopped = stopwatch_.stop(now_ms, total_ms);
            }
            if (stopped && !is_speaking_.load()) {
                play_chime(sound_chime::cancel_chime(voice_pitch_percent_.load()));
            }
            out = stopped
                ? ("Stopwatch stopped at " + device_tools::Stopwatch::format_ms(total_ms) + ".")
                : ("Stopwatch is already stopped at " + device_tools::Stopwatch::format_ms(total_ms) + ".");
        } else if (strcmp(act, "reset") == 0) {
            {
                const std::lock_guard<std::mutex> lock(stopwatch_mutex_);
                stopwatch_.reset();
            }
            if (!is_speaking_.load()) {
                play_chime(sound_chime::cancel_chime(voice_pitch_percent_.load()));
            }
            out = "Stopwatch reset.";
        } else {
            const std::lock_guard<std::mutex> lock(stopwatch_mutex_);
            out = "Stopwatch: " + stopwatch_.describe(now_ms) + ".";
        }
        ESP_LOGI(TAG, "Tool stopwatch (%s): %s", act && act[0] ? act : "status", out.c_str());
    } else if (strcmp(name, "custom_tool") == 0) {
        const char *act = cjson_str_or_empty(args, "action");
        const char *tname = cjson_str_or_empty(args, "name");
        const char *tdesc = cjson_str_or_empty(args, "description");
        const char *tsteps = cjson_str_or_empty(args, "steps");
        if (strcmp(act, "create") == 0) {
            bool ok = false;
            {
                const std::lock_guard<std::mutex> lock(custom_tools_mutex_);
                ok = custom_tools_.create_or_update(tname, tdesc, tsteps, out);
            }
            if (ok) {
                save_custom_tools();
                send_session_update();
                if (!is_speaking_.load()) {
                    play_chime(sound_chime::tool_chime(voice_pitch_percent_.load()));
                }
            }
            ESP_LOGI(TAG, "Tool custom_tool create (%s): %s", tname, out.c_str());
        } else if (strcmp(act, "run") == 0) {
            std::string steps_copy;
            std::string matched_name;
            int32_t counter_val = 0;
            bool found = false;
            {
                const std::lock_guard<std::mutex> lock(custom_tools_mutex_);
                if (auto *t = custom_tools_.find_mut(tname)) {
                    found = true;
                    matched_name = t->name;
                    steps_copy = t->steps;
                    counter_val = t->counter;
                }
            }
            if (!found) {
                out = std::string("No custom tool matched \"") + tname + "\".";
            } else {
                const auto parsed = device_tools::CustomToolStore::parse_steps(steps_copy);
                std::string summary;
                bool counter_changed = false;
                for (const auto &[k, v] : parsed) {
                    if (!summary.empty()) {
                        summary += "; ";
                    }
                    if (k == "volume") {
                        int cur = 50;
                        if (!v.empty() && (v[0] == '+' || v[0] == '-') && DeviceHelper::is_available()) {
                            if (auto got = DeviceHelper::call_function_sync<double>(DeviceHelper::FunctionId::GetAudioPlayerVolume)) {
                                cur = static_cast<int>(got.value());
                            }
                        }
                        int target = 0;
                        if (device_tools::parse_level_or_delta(v, cur, 0, 100, target)) {
                            if (DeviceHelper::is_available()) {
                                DeviceHelper::call_function_async(DeviceHelper::FunctionId::SetAudioPlayerVolume, target);
                            }
                            FacePlayer::get_instance().flash_toast(0x38F2C4, static_cast<float>(target) / 100.0F, 1.35F, false);
                            summary += "volume=" + std::to_string(target) + "%";
                        }
                    } else if (k == "brightness") {
                        int cur = 80;
                        if (!v.empty() && (v[0] == '+' || v[0] == '-') && DeviceHelper::is_available()) {
                            if (auto got = DeviceHelper::call_function_sync<double>(DeviceHelper::FunctionId::GetDisplayBacklightBrightness)) {
                                cur = static_cast<int>(got.value());
                            }
                        }
                        int target = 0;
                        const int min_b = (!v.empty() && (v[0] == '+' || v[0] == '-')) ? 10 : 0;
                        if (device_tools::parse_level_or_delta(v, cur, min_b, 100, target)) {
                            if (DeviceHelper::is_available()) {
                                DeviceHelper::call_function_async(DeviceHelper::FunctionId::SetDisplayBacklightBrightness, target);
                            }
                            FacePlayer::get_instance().flash_toast(0xFFD166, static_cast<float>(target) / 100.0F, 1.35F, false);
                            if (!is_sleeping_.load()) {
                                saved_brightness_.store(target);
                            }
                            summary += "brightness=" + std::to_string(target) + "%";
                        }
                    } else if (k == "coat") {
                        const int coat = device_tools::parse_coat_name(v, true);
                        if (coat >= 0) {
                            FacePlayer::get_instance().set_coat(coat);
                            FacePlayer::get_instance().flash_toast(
                                device_tools::costume_color_rgb(0, coat), 1.0F, 0.95F, coat == 5
                            );
                            save_coat_nvs(coat);
                            summary += std::string("coat=") + device_tools::coat_name(coat);
                        }
                    } else if (k == "costume") {
                        const int ca = device_tools::parse_costume_action(v);
                        if (ca >= 0) {
                            int coat = FacePlayer::get_instance().coat();
                            int costume = FacePlayer::get_instance().costume();
                            if (ca == 0) costume = 0;
                            else if (ca == 1) costume = 1;
                            else if (ca == 2) costume = costume ? 0 : 1;
                            else {
                                device_tools::advance_costume_cycle(coat, costume, FACE_COATS);
                                FacePlayer::get_instance().set_coat(coat);
                                save_coat_nvs(coat);
                            }
                            FacePlayer::get_instance().set_costume(costume);
                            save_costume_nvs(costume);
                            summary += std::string("costume=") + device_tools::costume_name(coat, costume);
                        }
                    } else if (k == "color") {
                        const int col = device_tools::parse_costume_color(v);
                        if (col >= 0) {
                            FacePlayer::get_instance().set_costume_color(col);
                            save_costume_color_nvs(col);
                            FacePlayer::get_instance().set_costume(1);
                            save_costume_nvs(1);
                            const int coat = FacePlayer::get_instance().coat();
                            FacePlayer::get_instance().flash_toast(
                                device_tools::costume_color_rgb(col, coat), 1.0F, 0.95F,
                                col == 13 || (col == 0 && coat == 5)
                            );
                            summary += std::string("color=") + device_tools::costume_color_name(col);
                        }
                    } else if (k == "pitch") {
                        const int clamped = device_tools::clamp_voice_pitch(std::atoi(v.c_str()));
                        voice_pitch_percent_.store(clamped);
                        {
                            const std::lock_guard<std::mutex> lock(speech_mutex_);
                            voice_pitch_.set_percent(clamped);
                        }
                        save_pitch_nvs(clamped);
                        summary += "pitch=" + std::to_string(clamped) + "%";
                    } else if (k == "timer") {
                        uint32_t sec_u = 0;
                        std::string tlabel;
                        if (device_tools::parse_timer_spec(v, matched_name, sec_u, tlabel)) {
                            std::string tmsg;
                            const uint64_t now_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
                            bool tok = false;
                            {
                                const std::lock_guard<std::mutex> lock(timers_mutex_);
                                tok = timers_.add(now_ms, sec_u, tlabel, tmsg);
                            }
                            if (tok && countdown_timer_ && !esp_timer_is_active(countdown_timer_)) {
                                esp_timer_start_periodic(countdown_timer_, 500000ULL);
                            }
                            sync_timer_face(now_ms);
                            summary += "timer=" + std::to_string(sec_u) + "s:" + tlabel;
                        }
                    } else if (k == "feeling") {
                        if (FacePlayer::get_instance().feel(v)) {
                            summary += "feeling=" + v;
                        }
                    } else if (k == "remember") {
                        std::string mmsg;
                        bool mok = false;
                        {
                            const std::lock_guard<std::mutex> lock(memories_mutex_);
                            mok = memories_.remember(v, mmsg);
                        }
                        if (mok) {
                            save_memories_nvs();
                            summary += "remembered=" + v;
                        }
                    } else if (k == "chime") {
                        const int p = voice_pitch_percent_.load();
                        if (v == "wake") play_chime(sound_chime::wake_chime(p));
                        else if (v == "hero") play_chime(sound_chime::hero_chime(p));
                        else if (v == "timer") play_chime(sound_chime::timer_chime(p));
                        else if (v == "pet") play_chime(sound_chime::pet_chime(p));
                        else if (v == "confirm") play_chime(sound_chime::confirm_chime(p));
                        else if (v == "cancel") play_chime(sound_chime::cancel_chime(p));
                        else if (v == "tool") play_chime(sound_chime::tool_chime(p));
                        else if (v == "sleep") play_chime(sound_chime::sleep_chime(p));
                        summary += "chime=" + v;
                    } else if (k == "ambient") {
                        const int am = device_tools::parse_ambient_mode(v);
                        if (am >= 0) {
                            FacePlayer::get_instance().set_ambient_mode(am);
                            save_ambient_mode_nvs(am);
                            summary += std::string("ambient=") + device_tools::ambient_mode_name(am);
                        }
                    } else if (k == "clock") {
                        const int cm = device_tools::parse_clock_mode(v);
                        if (cm >= 0) {
                            FacePlayer::get_instance().set_clock_mode(cm);
                            save_clock_mode_nvs(cm);
                            if (cm == 1) sync_clock_face();
                            summary += std::string("clock=") + device_tools::clock_mode_name(cm);
                        }
                    } else if (k == "locket" && !v.empty()) {
                        std::string ltxt = v, lico, lcol;
                        float lsec = 6.0F;
                        const size_t c1 = v.find(':');
                        if (c1 != std::string::npos) {
                            ltxt = v.substr(0, c1);
                            const size_t c2 = v.find(':', c1 + 1);
                            lico = (c2 == std::string::npos) ? v.substr(c1 + 1) : v.substr(c1 + 1, c2 - c1 - 1);
                            if (c2 != std::string::npos) {
                                const size_t c3 = v.find(':', c2 + 1);
                                lcol = (c3 == std::string::npos) ? v.substr(c2 + 1) : v.substr(c2 + 1, c3 - c2 - 1);
                                if (c3 != std::string::npos) {
                                    lsec = std::clamp(static_cast<float>(atof(v.substr(c3 + 1).c_str())), 1.0F, 30.0F);
                                }
                            }
                        }
                        FacePlayer::get_instance().show_locket(
                            ltxt, device_tools::parse_locket_icon(lico),
                            device_tools::parse_locket_color(lcol, 0xFFD166u), lsec);
                        summary += "locket=" + ltxt;
                    } else if (k == "accessory") {
                        const int acc = device_tools::parse_accessory(v);
                        if (acc >= 0) {
                            FacePlayer::get_instance().set_accessory(acc);
                            save_accessory_nvs(acc);
                            summary += std::string("accessory=") + device_tools::accessory_name(acc);
                        }
                    } else if (k == "treat") {
                        const int tk = device_tools::parse_treat_kind(v);
                        FacePlayer::get_instance().toss_treat(tk);
                        if (!is_speaking_.load()) play_chime(sound_chime::chomp_chime(voice_pitch_percent_.load()));
                        summary += std::string("treat=") + device_tools::treat_kind_name(tk);
                    } else if (k == "buddy") {
                        const int p = voice_pitch_percent_.load();
                        if (v == "purr") { FacePlayer::get_instance().feel("proud"); if (!is_speaking_.load()) play_chime(sound_chime::purr_chime(850, p)); }
                        else if (v == "laser") FacePlayer::get_instance().trigger_laser_auto(5.0F);
                        else if (v == "disco") { FacePlayer::get_instance().set_accessory(3); FacePlayer::get_instance().trigger_weather_fx(4, 7.0F); if (!is_speaking_.load()) play_chime(sound_chime::party_chime(p)); }
                        else if (v == "sneeze") { FacePlayer::get_instance().boop(); if (!is_speaking_.load()) play_chime(sound_chime::sneeze_chime(p)); }
                        else if (v == "snow" || v == "rain" || v == "sunbeams") FacePlayer::get_instance().trigger_weather_fx(device_tools::parse_weather_fx(v), 7.0F);
                        summary += "buddy=" + v;
                    } else if (k == "barge_in") {
                        const int bm = device_tools::parse_barge_in_mode(v);
                        if (bm >= 0) {
                            barge_in_mode_.store(bm);
                            save_barge_in_mode_nvs(bm);
                            summary += std::string("barge_in=") + device_tools::barge_in_mode_name(bm);
                        }
                    } else if (k == "studio") {
                        const bool on = (v == "on" || v == "1" || v == "true" || v == "yes");
                        apply_demo_mode(on);
                        summary += std::string("studio=") + (on ? "on" : "off");
                    } else if (k == "roll") {
                        device_tools::DiceRollResult r;
                        if (device_tools::roll_dnd_dice(v, []() { return esp_random(); }, r)) {
                            const int flags = (r.show_two_dice ? 1 : 0) |
                                              (r.is_coin ? 2 : 0) |
                                              (r.is_percentile ? 4 : 0) |
                                              (r.is_crit_high ? 8 : 0) |
                                              (r.is_crit_low ? 16 : 0);
                            if (r.sides >= 2) {
                                int vals[FACE_MAX_DICE]{};
                                uint8_t kp[FACE_MAX_DICE]{};
                                int n_shown = 1;
                                if (r.is_percentile) {
                                    n_shown = 2;
                                    vals[0] = r.primary_die; vals[1] = r.secondary_die;
                                    kp[0] = 1; kp[1] = 1;
                                } else if (r.count <= FACE_MAX_DICE && !r.rolls.empty()) {
                                    n_shown = static_cast<int>(r.rolls.size());
                                    for (int i = 0; i < n_shown; ++i) {
                                        vals[i] = r.rolls[static_cast<size_t>(i)];
                                        kp[i] = (i < static_cast<int>(r.kept.size()) && r.kept[static_cast<size_t>(i)]) ? 1U : 0U;
                                    }
                                } else if (!r.rolls.empty()) {
                                    n_shown = FACE_MAX_DICE;
                                    for (int i = 0; i < n_shown; ++i) {
                                        const size_t idx = (static_cast<size_t>(i) * r.rolls.size()) / static_cast<size_t>(n_shown);
                                        vals[i] = r.rolls[idx];
                                        kp[i] = (idx < r.kept.size() && r.kept[idx]) ? 1U : 0U;
                                    }
                                } else {
                                    vals[0] = r.primary_die;
                                    kp[0] = 1U;
                                }
                                FacePlayer::get_instance().roll_dice_many(
                                    r.sides, vals, kp, n_shown, r.count, flags, esp_random()
                                );
                            }
                            if (r.count > 1 || r.modifier != 0 || r.sides == 0 || r.is_crit_high || r.is_crit_low) {
                                FacePlayer::get_instance().show_badge(
                                    r.badge, r.is_crit_high ? 0xFFE066 : (r.is_crit_low ? 0xFF5A5F : 0xFFD166), 4.8F
                                );
                            }
                            if (r.is_crit_high) {
                                FacePlayer::get_instance().feel("excited");
                            } else if (r.is_crit_low) {
                                FacePlayer::get_instance().feel("surprised");
                            }
                            play_chime(sound_chime::dice_tumble_chime(
                                r.sides, r.is_crit_high, r.is_crit_low, esp_random(), voice_pitch_percent_.load()
                            ));
                            summary += r.message;
                        }
                    } else if (k == "sleep") {
                        sleep_after_reply_.store(true);
                        summary += "sleep=pending";
                    } else if (k == "counter") {
                        if (!v.empty() && (v[0] == '+' || v[0] == '-')) {
                            counter_val += static_cast<int32_t>(std::atoi(v.c_str()));
                            counter_changed = true;
                        } else if (!v.empty() && v[0] == '=') {
                            counter_val = static_cast<int32_t>(std::atoi(v.c_str() + 1));
                            counter_changed = true;
                        }
                        summary += "counter=" + std::to_string(counter_val);
                    } else if (k == "say") {
                        summary += "say=" + v;
                    } else if (k == "stopwatch") {
                        const uint64_t now_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
                        const std::lock_guard<std::mutex> lock(stopwatch_mutex_);
                        if (v == "start") stopwatch_.start(now_ms);
                        else if (v == "reset") stopwatch_.reset();
                        else if (v == "stop") { uint64_t tot = 0; stopwatch_.stop(now_ms, tot); }
                        summary += "stopwatch=" + stopwatch_.describe(now_ms);
                    }
                }
                if (counter_changed) {
                    {
                        const std::lock_guard<std::mutex> lock(custom_tools_mutex_);
                        if (auto *t = custom_tools_.find_mut(matched_name)) {
                            t->counter = counter_val;
                        }
                    }
                    save_custom_tools();
                }
                if (!is_speaking_.load()) {
                    play_chime(sound_chime::tool_chime(voice_pitch_percent_.load()));
                }
                out = "Ran custom tool \"" + matched_name + "\": " + summary + ".";
            }
            ESP_LOGI(TAG, "Tool custom_tool run (%s): %s", tname, out.c_str());
        } else if (strcmp(act, "delete") == 0) {
            bool ok = false;
            {
                const std::lock_guard<std::mutex> lock(custom_tools_mutex_);
                ok = custom_tools_.remove(tname, out);
            }
            if (ok) {
                save_custom_tools();
                send_session_update();
            }
            ESP_LOGI(TAG, "Tool custom_tool delete (%s): %s", tname, out.c_str());
        } else {
            const std::lock_guard<std::mutex> lock(custom_tools_mutex_);
            out = "Custom tools (" + std::to_string(custom_tools_.count()) + "/" +
                  std::to_string(device_tools::CustomToolStore::MAX_TOOLS) + "): " + custom_tools_.list() + ".";
            ESP_LOGI(TAG, "Tool custom_tool list: %s", out.c_str());
        }
    } else if (strcmp(name, "get_device_status") == 0) {
        int vol = -1;
        int bri = -1;
        std::string batt_str;
        if (DeviceHelper::is_available()) {
            if (auto v = DeviceHelper::call_function_sync<double>(DeviceHelper::FunctionId::GetAudioPlayerVolume)) {
                vol = static_cast<int>(v.value());
            }
            if (auto b = DeviceHelper::call_function_sync<double>(DeviceHelper::FunctionId::GetDisplayBacklightBrightness)) {
                bri = static_cast<int>(b.value());
            }
            if (auto bs = DeviceHelper::call_function_sync<boost::json::object>(DeviceHelper::FunctionId::GetPowerBatteryState)) {
                DeviceHelper::PowerBatteryState state;
                if (BROOKESIA_DESCRIBE_FROM_JSON(bs.value(), state) && state.is_present && state.percentage.has_value()) {
                    batt_str = ", battery=" + std::to_string(*state.percentage) + "%";
                }
            }
        }
        const uint64_t now_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
        std::string timers_desc;
        {
            const std::lock_guard<std::mutex> lock(timers_mutex_);
            timers_desc = timers_.describe_active(now_ms);
        }
        uint32_t sleep_s = 0;
        {
            const std::lock_guard<std::mutex> lock(idle_sleep_mutex_);
            sleep_s = idle_sleep_seconds_;
        }
        size_t mem_count = 0;
        size_t mem_cap = 0;
        {
            const std::lock_guard<std::mutex> lock(memories_mutex_);
            mem_count = memories_.count();
            mem_cap = memories_.capacity();
        }
        size_t tool_count = 0;
        {
            const std::lock_guard<std::mutex> lock(custom_tools_mutex_);
            tool_count = custom_tools_.count();
        }
        std::string rssi_str;
        wifi_ap_record_t ap{};
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            rssi_str = ", wifi_rssi=" + std::to_string(ap.rssi) + "dBm";
        }
        std::string sw_str;
        {
            const std::lock_guard<std::mutex> lock(stopwatch_mutex_);
            if (stopwatch_.has_elapsed()) {
                sw_str = ", stopwatch=" + stopwatch_.describe(now_ms);
            }
        }
        const unsigned sram_kb = static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024U);
        const unsigned min_sram_kb = static_cast<unsigned>(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL) / 1024U);
        const uint32_t st_total = storage_total_kb_.load();
        const uint32_t st_used = storage_used_kb_.load();
        const bool st_dirty = memories_dirty_.load() || tools_dirty_.load();
        const std::string storage_str = (st_total > 0)
            ? (std::to_string(st_used) + "/" + std::to_string(st_total) + "KB" + (st_dirty ? " (syncing)" : ""))
            : (st_dirty ? std::string("500KB_FAT (syncing)") : std::string("500KB_FAT"));
        const std::string bi_str = std::string(device_tools::barge_in_mode_name(barge_in_mode_.load())) +
            " (" + std::to_string(bi_probes_.load()) + "p/" +
            std::to_string(bi_commits_.load()) + "c/" +
            std::to_string(bi_false_probes_.load()) + "f)";
        out = "volume=" + (vol >= 0 ? std::to_string(vol) + "%" : "unknown") +
              ", brightness=" + (bri >= 0 ? std::to_string(bri) + "%" : "unknown") +
              ", coat=" + device_tools::coat_name(FacePlayer::get_instance().coat()) +
              ", costume=" + device_tools::costume_name(FacePlayer::get_instance().coat(), FacePlayer::get_instance().costume()) +
              ", costume_color=" + device_tools::costume_color_name(FacePlayer::get_instance().costume_color()) +
              ", acc=" + device_tools::accessory_name(FacePlayer::get_instance().accessory()) +
              ", ambient=" + device_tools::ambient_mode_name(FacePlayer::get_instance().ambient_mode()) +
              ", clock=" + device_tools::clock_mode_name(FacePlayer::get_instance().clock_mode()) +
              [&]() {
                  std::string l;
                  { const std::lock_guard<std::mutex> lock(loc_mutex_); if (has_home_loc_) l = ", loc=" + home_city_; }
                  int sb = 0;
                  { const std::lock_guard<std::mutex> lock(simon_mutex_); sb = simon_.high_score(); }
                  if (sb > 0) l += ", simon_best=" + std::to_string(sb);
                  return l;
              }() +
              ", barge_in=" + bi_str +
              (demo_mode_.load() ? std::string(", studio=on") : std::string()) +
              ", pitch=" + std::to_string(voice_pitch_percent_.load()) + "%" +
              ", memories=" + std::to_string(mem_count) + "/" + std::to_string(mem_cap) +
              ", custom_tools=" + std::to_string(tool_count) + "/" + std::to_string(device_tools::CustomToolStore::MAX_TOOLS) +
              ", storage=" + storage_str +
              ", timers=" + timers_desc +
              sw_str +
              ", time=" + format_current_time() +
              ", idle_sleep=" + (sleep_s == 0 ? std::string("off") : (std::to_string(sleep_s) + "s")) +
              ", uptime=" + device_tools::format_duration_sec(static_cast<uint32_t>(now_ms / 1000ULL)) +
              rssi_str +
              ", sram=" + std::to_string(sram_kb) + "KB (min=" + std::to_string(min_sram_kb) + "KB)" +
              ", boot=" + reset_reason_name(esp_reset_reason()) +
              batt_str;
        ESP_LOGI(TAG, "Tool get_device_status: %s", out.c_str());
    } else {
        out = std::string("Unknown tool: ") + name;
        ESP_LOGW(TAG, "%s", out.c_str());
    }

    cJSON_Delete(args);
    return out;
}

void RealTimeAgent::handle_tool_item(const cJSON *item)
{
    if (strcmp(cjson_str_or_empty(item, "type"), "function_call") != 0) {
        return;
    }
    const char *name = cjson_str_or_empty(item, "name");
    const char *call_id = cjson_str_or_empty(item, "call_id");
    const char *args_json = cjson_str_or_empty(item, "arguments");
    if (!call_id[0]) {
        return;
    }
    if (pending_tool_outputs_.size() >= 16) {
        pending_tool_outputs_.clear();
    }
    pending_tool_outputs_[call_id] = execute_tool_call(name, args_json);
}

// Every call needs a result. If the assistant only called tools and said nothing, it is asked to go on.
void RealTimeAgent::finish_tool_calls(const cJSON *response)
{
    const char *status = cjson_str_or_empty(response, "status");
    if (strcmp(status, "completed") != 0) {
        const cJSON *details = cJSON_GetObjectItemCaseSensitive(response, "status_details");
        const cJSON *error = cJSON_GetObjectItemCaseSensitive(details, "error");
        pending_tool_outputs_.clear();
        ESP_LOGI(TAG, "Answer %s: %s %s", status, cjson_str_or_empty(details, "reason"), cjson_str_or_empty(error, "code"));
        return;
    }
    bool has_call = false;
    bool has_action_call = false;
    bool has_message = false;
    const cJSON *item = nullptr;
    cJSON_ArrayForEach(item, cJSON_GetObjectItemCaseSensitive(response, "output")) {
        const char *item_type = cjson_str_or_empty(item, "type");
        has_message = has_message || strcmp(item_type, "message") == 0;
        if (strcmp(item_type, "function_call") != 0) {
            continue;
        }
        has_call = true;
        const char *tool_name = cjson_str_or_empty(item, "name");
        if (strcmp(tool_name, "show_feeling") != 0 && strcmp(tool_name, "go_to_sleep") != 0) {
            has_action_call = true;
        }
        const char *call_id = cjson_str_or_empty(item, "call_id");
        std::string output;
        auto it = pending_tool_outputs_.find(call_id);
        if (it != pending_tool_outputs_.end()) {
            output = std::move(it->second);
            pending_tool_outputs_.erase(it);
        } else {
            output = execute_tool_call(tool_name, cjson_str_or_empty(item, "arguments"));
        }
        cJSON *root = cJSON_CreateObject();
        cJSON *result = cJSON_AddObjectToObject(root, "item");
        cJSON_AddStringToObject(root, "type", "conversation.item.create");
        cJSON_AddStringToObject(result, "type", "function_call_output");
        cJSON_AddStringToObject(result, "call_id", call_id);
        cJSON_AddStringToObject(result, "output", output.c_str());
        char *json = cJSON_PrintUnformatted(root);
        cJSON_Delete(root);
        if (json) {
            send_control(json);
            cJSON_free(json);
        }
    }
    if (speech_reminder_.should_ask(has_call, has_message && !has_action_call)) {
        send_control("{\"type\":\"response.create\"}");
    }
}

bool RealTimeAgent::encode_and_send_audio(const uint8_t *data, size_t len)
{
    if (!is_ws_connected_.load() || !session_configured_.load() || fatal_error_.load() ||
        is_sleeping_.load() || !data || len == 0) {
        // Silently drop — don't log here to avoid flooding the console
        return false;
    }

    if (ws_send_mutex_ && xSemaphoreTake(ws_send_mutex_, pdMS_TO_TICKS(WS_AUDIO_LOCK_TIMEOUT_MS)) != pdTRUE) {
        return false;
    }

    bool ok = false;
    if (is_ws_connected_.load() && session_configured_.load() && !fatal_error_.load() &&
        !is_sleeping_.load() && ws_client_ && json_send_buf_) {
        static constexpr std::string_view START = "{\"type\":\"input_audio_buffer.append\",\"audio\":\"";
        static constexpr std::string_view END = "\"}";
        std::memcpy(json_send_buf_, START.data(), START.size());
        const size_t length = sound_message::encode(
                                  data, len, json_send_buf_ + START.size(), json_send_buf_size_ - START.size() - END.size()
                              );
        if (length == 0) {
            ESP_LOGE(TAG, "A piece of %u bytes of sound is too long to send", (unsigned)len);
        } else {
            std::memcpy(json_send_buf_ + START.size() + length, END.data(), END.size());
            const int sent = esp_websocket_client_send_text(
                                 ws_client_, json_send_buf_, static_cast<int>(START.size() + length + END.size()),
                                 pdMS_TO_TICKS(WS_AUDIO_SEND_TIMEOUT_MS)
                             );
            ok = (sent >= 0);
        }
    }

    if (ws_send_mutex_) {
        xSemaphoreGive(ws_send_mutex_);
    }
    return ok;
}

bool RealTimeAgent::start_playing()
{
    static constexpr size_t SPEECH_BYTES = 40 * 48000;  // 40 seconds, in PSRAM
    if (!speech_) {
        auto *memory = static_cast<uint8_t *>(heap_caps_malloc(SPEECH_BYTES, MALLOC_CAP_SPIRAM));
        if (!memory) {
            ESP_LOGE(TAG, "Not enough memory for the speech");
            return false;
        }
        speech_ = std::make_unique<SpeechBuffer>(memory, SPEECH_BYTES);
    }
    static constexpr size_t HEARD_BYTES = 3 * 48000;  // 3 seconds, in PSRAM
    if (!heard_) {
        auto *memory = static_cast<uint8_t *>(heap_caps_malloc(HEARD_BYTES, MALLOC_CAP_SPIRAM));
        if (!memory) {
            ESP_LOGE(TAG, "Not enough memory for the microphone's sound");
            return false;
        }
        heard_ = std::make_unique<ByteRing>(memory, HEARD_BYTES);
    }
    static constexpr size_t WAKE_BYTES = 32 * 1024;  // 1 s of 16 kHz PCM for offline wake word, in PSRAM
    if (!wake_ring_) {
        auto *memory = static_cast<uint8_t *>(heap_caps_malloc(WAKE_BYTES, MALLOC_CAP_SPIRAM));
        if (!memory) {
            ESP_LOGE(TAG, "Not enough memory for wake word audio ring");
            return false;
        }
        wake_ring_ = std::make_unique<ByteRing>(memory, WAKE_BYTES);
    }
    TaskHandle_t task = nullptr;
    if (!send_task_ && xTaskCreatePinnedToCoreWithCaps(
                send_task, "SendVoice", 12288, this, 8, &task, tskNO_AFFINITY, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT
            ) != pdPASS) {
        ESP_LOGE(TAG, "Failed to start the task that sends the microphone's sound");
        return false;
    }
    if (task) {
        send_task_ = task;
        task = nullptr;
    }
    if (!play_task_ && xTaskCreatePinnedToCoreWithCaps(
                play_task, "PlaySpeech", 6144, this, 6, &task, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT
            ) != pdPASS) {
        ESP_LOGE(TAG, "Failed to start the task that plays the speech");
        return false;
    }
    if (task) {
        play_task_ = task;
    }
    return true;
}

void RealTimeAgent::play_task(void *arg)
{
    auto *self = static_cast<RealTimeAgent *>(arg);
    static constexpr size_t PIECE_BYTES = 1920;  // 40 ms
    std::vector<uint8_t> piece(PIECE_BYTES);
    float duck_gain = 1.0F;
    while (true) {
        size_t size = 0;
        {
            const std::lock_guard<std::mutex> lock(self->speech_mutex_);
            size = self->speech_->take(piece.data(), piece.size(), static_cast<uint64_t>(esp_timer_get_time() / 1000));
            if (size > 0) {
                const size_t raw_size = size;
                bool is_chime = false;
                const size_t chime_rem = self->chime_bytes_remaining_.load();
                if (chime_rem > 0) {
                    is_chime = true;
                    const size_t dec = std::min(chime_rem, raw_size);
                    self->chime_bytes_remaining_.fetch_sub(dec);
                }
                size = self->voice_pitch_.raise(piece.data(), size);
                const bool ducking = self->barge_in_duck_.load();
                if (!is_chime) {
                    FacePlayer::get_instance().voice(piece.data(), size);
                }
                const float target_duck = ducking ? 0.25F : std::min(1.0F, duck_gain + 0.14F);
                float spk_rms = 0.0F;
                duck_gain = BargeInGate::limit_duck_and_rms(piece.data(), size, duck_gain, target_duck, spk_rms);
                self->speaker_rms_.store(spk_rms);
                self->last_speaker_ms_.store(static_cast<uint64_t>(esp_timer_get_time() / 1000));
            } else if (!self->barge_in_duck_.load()) {
                duck_gain = 1.0F;
            }
        }
        if (size > 0) {
            self->feed_audio_decoder_data(piece.data(), size);  // waits while the loudspeaker has enough
        } else {
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(20));
        }
    }
}

// Sending can take a while on a slow network. The microphone must not wait for that: when its sound piles up,
// the audio library stops it for good.
void RealTimeAgent::send_later(const uint8_t *data, size_t size)
{
    {
        const std::lock_guard<std::mutex> lock(heard_mutex_);
        if (heard_->space() < size) {
            ESP_LOGW(TAG, "The network is too slow, so %u ms of sound got lost", static_cast<unsigned>(heard_->size() / 48));
            heard_->clear();
        }
        heard_->push(data, size);
    }
    if (send_task_) {
        xTaskNotifyGive(static_cast<TaskHandle_t>(send_task_));
    }
}

// Boards with this layout have the loudspeaker right next to their two microphones, and their default gain of
// 36 dB cuts the assistant's own voice off. The third channel carries the loudspeaker's signal and is fine.
void RealTimeAgent::quiet_microphone()
{
    static constexpr float GAIN_DB = 12.0F;
    static constexpr float LOUDER = 8.0F;
    if (mic_boosted_.load()) {
        return;
    }
    auto [name, recorder] = esp_brookesia::hal::get_first_interface<esp_brookesia::hal::AudioCodecRecorderIface>();
    if (!recorder || recorder->get_info().mic_layout != "RMNN") {
        return;
    }
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (recorder->set_channel_gains({{0, GAIN_DB}, {1, GAIN_DB}})) {
            voice_input_.make_louder(LOUDER);
            mic_boosted_.store(true);
            ESP_LOGI(TAG, "Microphone gain: %.0f dB, and %.0f times louder after the echo canceller (attempt %d)",
                     GAIN_DB, LOUDER, attempt + 1);
            return;
        }
        ESP_LOGW(TAG, "ES7210 set_channel_gains failed (attempt %d/3), retrying", attempt + 1);
        vTaskDelay(pdMS_TO_TICKS(15));
    }
}

// The echo canceller needs large blocks of internal memory and crashes without them, so the connection waits until
// the microphone is on. Returns how long to wait before trying again, or portMAX_DELAY if there is nothing to do.
uint32_t RealTimeAgent::connect_when_ready()
{
    static constexpr uint64_t LONGEST_WAIT_MS = 5000;  // then it connects without a microphone
    const uint64_t startup_ms = startup_ms_.load();
    if (startup_ms == 0) {
        return portMAX_DELAY;
    }
    const uint64_t now_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
    if (!is_microphone_on_.load() && now_ms < startup_ms + LONGEST_WAIT_MS) {
        return pdMS_TO_TICKS(100);
    }
    if (!ws_send_mutex_ || xSemaphoreTake(ws_send_mutex_, pdMS_TO_TICKS(WS_CTRL_SEND_TIMEOUT_MS)) != pdTRUE) {
        return pdMS_TO_TICKS(100);
    }
    esp_err_t result = ESP_OK;
    if (ws_client_ && is_active_.load() && !fatal_error_.load()) {
        ESP_LOGI(TAG, "Connecting with %u bytes of internal memory free, at most %u in one piece",
                 static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                 static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));
        result = esp_websocket_client_start(ws_client_);
    }
    xSemaphoreGive(ws_send_mutex_);
    if (result != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start the connection: %s", esp_err_to_name(result));
        return pdMS_TO_TICKS(2000);
    }
    startup_ms_.store(0);
    return portMAX_DELAY;
}

void RealTimeAgent::send_task(void *arg)
{
    auto *self = static_cast<RealTimeAgent *>(arg);
    static constexpr size_t PIECE_BYTES = 2880;  // 60 ms
    std::vector<uint8_t> piece(PIECE_BYTES);
    std::string phrase;
    while (true) {
        const uint32_t wait = self->connect_when_ready();
        const uint64_t loop_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
        if (loop_ms >= self->last_clock_sync_ms_ + 10000ULL) {
            self->last_clock_sync_ms_ = loop_ms;
            self->sync_clock_face();
        }
        if (self->is_sleeping_.load()) {
            size_t wake_size = 0;
            if (self->wake_ring_) {
                const std::lock_guard<std::mutex> lock(self->wake_ring_mutex_);
                wake_size = self->wake_ring_->pop(piece.data(), piece.size());
            }
            if (wake_size > 0) {
                float prob = 0.0F;
                const float gain = self->mic_boosted_.load() ? 8.0F : 1.0F;
                if (self->wake_word_.feed(piece.data(), wake_size, gain, phrase, prob)) {
                    ESP_LOGI(TAG, "Wake word detected: %s (prob=%.2f)", phrase.c_str(), prob);
                    if (self->wake_ring_) {
                        const std::lock_guard<std::mutex> lock(self->wake_ring_mutex_);
                        self->wake_ring_->clear();
                    }
                    self->request_wakeup();
                }
            } else {
                ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(50));
            }
            continue;
        }
        if (self->pending_barge_in_cancel_.exchange(false)) {
            ESP_LOGI(TAG, "Sending immediate response.cancel on barge-in");
            self->send_control("{\"type\":\"response.cancel\"}");
        }
        std::string trunc_item;
        unsigned trunc_ms = 0;
        bool do_trunc = false;
        {
            const std::lock_guard<std::mutex> lock(self->cancel_truncate_mutex_);
            if (self->has_pending_truncate_) {
                trunc_item = std::move(self->pending_truncate_item_);
                trunc_ms = self->pending_truncate_ms_;
                self->pending_truncate_item_.clear();
                self->has_pending_truncate_ = false;
                do_trunc = !trunc_item.empty();
            }
        }
        if (do_trunc) {
            ESP_LOGI(TAG, "Interrupted after %u ms (local commit)", trunc_ms);
            char json[256];
            snprintf(json, sizeof(json),
                     "{\"type\":\"conversation.item.truncate\",\"item_id\":\"%s\",\"content_index\":0,\"audio_end_ms\":%u}",
                     trunc_item.c_str(), trunc_ms);
            self->send_control(json);
        }
        size_t size = 0;
        {
            const std::lock_guard<std::mutex> lock(self->heard_mutex_);
            size = self->heard_->pop(piece.data(), piece.size());
        }
        if (size > 0) {
            self->encode_and_send_audio(piece.data(), size);
        } else {
            if (!self->is_speaking_.load() && (self->memories_dirty_.load() || self->tools_dirty_.load())) {
                const uint64_t now_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
                if (now_ms >= self->last_storage_flush_ms_ + 3000ULL) {
                    self->last_storage_flush_ms_ = now_ms;
                    self->flush_dirty_storage(false);
                }
            }
            ulTaskNotifyTake(pdTRUE, wait);
        }
    }
}

void RealTimeAgent::play_later(const uint8_t *data, size_t size)
{
    while (size > 0 && is_active_.load()) {
        size_t count = 0;
        {
            const std::lock_guard<std::mutex> lock(speech_mutex_);
            count = speech_->push(data, size, static_cast<uint64_t>(esp_timer_get_time() / 1000));
        }
        data += count;
        size -= count;
        if (play_task_) {
            xTaskNotifyGive(static_cast<TaskHandle_t>(play_task_));
        }
        if (size > 0) {
            vTaskDelay(pdMS_TO_TICKS(40));  // a very long answer: wait until some of it was played
        }
    }
}

void RealTimeAgent::update_speaker_level(const uint8_t *data, size_t size)
{
    if (!data || size < 8) {
        return;
    }
    float energy = 0.0F;
    size_t count = 0;
    for (size_t i = 0; i + 1 < size; i += 8, ++count) {
        const auto v = static_cast<float>(static_cast<int16_t>(
            static_cast<uint16_t>(data[i]) | (static_cast<uint16_t>(data[i + 1]) << 8)
        ));
        energy += v * v;
    }
    const float rms = count > 0 ? std::sqrt(energy / static_cast<float>(count)) : 0.0F;
    speaker_rms_.store(rms);
    last_speaker_ms_.store(static_cast<uint64_t>(esp_timer_get_time() / 1000));
}

void RealTimeAgent::drop_speech()
{
    chime_bytes_remaining_.store(0);
    barge_in_duck_.store(false);
    const std::lock_guard<std::mutex> lock(speech_mutex_);
    if (speech_) {
        speech_->clear();
        voice_pitch_.reset();
    }
    speaker_rms_.store(0.0F);
}

// Somebody interrupted the answer. Without this, the assistant would believe that they heard all of it.
void RealTimeAgent::commit_local_barge_in_stop(bool play_cancel_tone, bool send_cancel)
{
    size_t unheard = 0;
    {
        const std::lock_guard<std::mutex> lock(speech_mutex_);
        unheard = speech_ ? speech_->size() : 0;
    }
    bool queued_truncate = false;
    if (unheard >= 48 * 100 && !answer_item_.empty() && unheard < answer_bytes_) {
        const unsigned raw_heard_ms = static_cast<unsigned>((answer_bytes_ - unheard) / 48);
        const unsigned heard_ms = raw_heard_ms > 40 ? raw_heard_ms - 40 : 0;
        const std::lock_guard<std::mutex> lock(cancel_truncate_mutex_);
        pending_truncate_item_ = answer_item_;
        pending_truncate_ms_ = heard_ms;
        has_pending_truncate_ = true;
        queued_truncate = true;
    }
    drop_speech();
    playback_cancelled_.store(true);
    barge_in_duck_.store(false);
    FacePlayer::get_instance().quiet();
    FacePlayer::get_instance().barge_in_listening();
    if (playback_mutex_ && xSemaphoreTake(playback_mutex_, portMAX_DELAY) == pdTRUE) {
        if (playback_timer_) {
            esp_timer_stop(playback_timer_);
        }
        playback_watchdog_.reset();
        is_speaking_.store(false);
        set_speaking(false);
        set_listening(true);
        xSemaphoreGive(playback_mutex_);
    } else {
        if (playback_timer_) {
            esp_timer_stop(playback_timer_);
        }
        is_speaking_.store(false);
        set_speaking(false);
        set_listening(true);
    }
    if (send_cancel) {
        pending_barge_in_cancel_.store(true);
    }
    if ((send_cancel || queued_truncate) && send_task_) {
        xTaskNotifyGive(static_cast<TaskHandle_t>(send_task_));
    }
    if (play_cancel_tone) {
        play_chime(sound_chime::cancel_chime(voice_pitch_percent_.load()));
    }
}

void RealTimeAgent::forget_unheard_speech()
{
    size_t unheard = 0;
    {
        const std::lock_guard<std::mutex> lock(speech_mutex_);
        unheard = speech_ ? speech_->size() : 0;
    }
    // Skip truncation if less than 100 ms remains: almost everything was heard, and rounding near the end
    // can make OpenAI reject audio_end_ms as slightly past the item's duration.
    if (unheard < 48 * 100 || answer_item_.empty() || unheard >= answer_bytes_) {
        return;
    }
    const unsigned raw_heard_ms = static_cast<unsigned>((answer_bytes_ - unheard) / 48);
    const unsigned heard_ms = raw_heard_ms > 40 ? raw_heard_ms - 40 : 0;
    ESP_LOGI(TAG, "Interrupted after %u ms, with %u ms left to say", heard_ms, static_cast<unsigned>(unheard / 48));
    char json[256];
    snprintf(json, sizeof(json),
             "{\"type\":\"conversation.item.truncate\",\"item_id\":\"%s\",\"content_index\":0,\"audio_end_ms\":%u}",
             answer_item_.c_str(), heard_ms);
    send_control(json);
}

// Writes to the log how loud the microphone was, once for each time it talked or listened.
void RealTimeAgent::measure_microphone(const uint8_t *data, size_t size, bool is_talking, float known_rms)
{
    if (is_talking != was_talking_) {
        if (loudness_count_ > 0) {
            ESP_LOGI(TAG, "Microphone while it %s: %d on average, %d at most", was_talking_ ? "talked" : "listened",
                     static_cast<int>(loudness_sum_ / static_cast<float>(loudness_count_)), static_cast<int>(loudest_));
        }
        was_talking_ = is_talking;
        loudest_ = loudness_sum_ = 0;
        loudness_count_ = 0;
    }
    float loudness = known_rms;
    if (loudness < 0.0F) {
        float energy = 0;
        for (size_t i = 0; i + 1 < size; i += 2) {
            const auto v = static_cast<float>(static_cast<int16_t>(data[i] | (data[i + 1] << 8)));
            energy += v * v;
        }
        loudness = size >= 2 ? std::sqrt(energy / static_cast<float>(size / 2)) : 0.0F;
    }
    loudest_ = std::max(loudest_, loudness);
    loudness_sum_ += loudness;
    loudness_count_++;
}

bool RealTimeAgent::on_encoder_data_ready(const uint8_t *data, size_t data_size)
{
    if (!is_microphone_on_.exchange(true)) {
        quiet_microphone();
    } else if (!mic_boosted_.load() && mic_gain_retries_ < 3) {
        mic_gain_retries_++;
        quiet_microphone();
    }
    if (is_sleeping_.load()) {
        return true;
    }
    const bool is_talking = is_speaking_.load() || is_speaking();
    const uint64_t now_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
    const bool busy = is_talking || is_user_speaking_.load() ||
        (afe_vad_seen_.load() && afe_vad_active_.load());
    bool should_sleep = false;
    {
        const std::lock_guard<std::mutex> lock(idle_sleep_mutex_);
        should_sleep = idle_sleep_timer_.poll_should_sleep(now_ms, busy);
    }
    if (should_sleep) {
        request_idle_sleep();
        return true;
    }

    voice_piece_.clear();
    voice_input_.convert(data, data_size, voice_piece_);
    data = voice_piece_.data();
    data_size = voice_piece_.size();
    FacePlayer::get_instance().hear(data, data_size);
    const int bi_mode = barge_in_mode_.load();
    if (bi_mode != applied_barge_in_mode_.load()) {
        barge_in_gate_.set_config(BargeInGate::Config::for_mode(static_cast<BargeInGate::Config::Mode>(bi_mode)));
        applied_barge_in_mode_.store(bi_mode);
    }
    const bool barge_in_active = is_barge_in_enabled() &&
        (bi_mode != static_cast<int>(BargeInGate::Config::Mode::Off));
    if (should_drop_mic_while_speaking(
            is_talking,
            barge_in_active,
            is_hardware_aec_active())) {
        measure_microphone(data, data_size, is_talking);
        // Discard microphone audio during playback when voice barge-in is off or AEC is inactive
        return true;
    }

    if (playback_cancelled_.exchange(false)) {
        barge_in_gate_.on_playback_stopped();
    }
    const uint64_t last_spk = last_speaker_ms_.load();
    const float spk_rms = (last_spk != 0 && now_ms < last_spk + 300) ? speaker_rms_.load() : 0.0F;
    const auto gate = barge_in_gate_.process(
        data, data_size, is_talking,
        afe_vad_seen_.load(), afe_vad_active_.load(),
        spk_rms, now_ms, gated_piece_
    );
    measure_microphone(data, data_size, is_talking, gate.rms);
    if (gate.decision == BargeInGate::Decision::BargeInTriggered) {
        barge_in_duck_.store(true);
        bi_probes_.fetch_add(1);
        // Gentle probe-duck (-12 dB) keeps the face talking until Stage 2 confirms real speech (no false ring flash).
        ESP_LOGI(TAG, "Barge-in probe (ducking playback): rms=%d thresh=%d spk=%d zcr=%.2f subs=%d hpf=%.2f lf=%.2f vad=%d",
                 static_cast<int>(gate.rms), static_cast<int>(gate.threshold),
                 static_cast<int>(gate.peak_speaker_rms),
                 gate.zcr, gate.active_subframes, gate.hpf_ratio, gate.lf_ratio, afe_vad_active_.load() ? 1 : 0);
    } else if (gate.should_cancel_response) {
        bi_commits_.fetch_add(1);
        bool send_cancel = false;
        {
            const std::lock_guard<std::mutex> lock(response_tracker_mutex_);
            send_cancel = response_tracker_.consume_cancel_on_barge_in();
        }
        ESP_LOGI(TAG, "Sustained post-duck speech confirmed; local immediate stop (cancel=%d rms=%d zcr=%.2f)",
                 send_cancel ? 1 : 0, static_cast<int>(gate.rms), gate.zcr);
        commit_local_barge_in_stop(false, send_cancel);
        barge_in_gate_.on_playback_stopped();
    } else if (!barge_in_gate_.is_barge_in_open()) {
        if (barge_in_duck_.exchange(false)) {
            bi_false_probes_.fetch_add(1);
            ESP_LOGI(TAG, "Stage-1 duck cleared (no post-duck speech); ramping back");
            FacePlayer::get_instance().clear_barge_in_listening();
        }
    }
    if (gate.decision == BargeInGate::Decision::Suppressed &&
               gate.rms >= 600.0F && now_ms >= last_suppress_log_ms_ + 1000) {
        last_suppress_log_ms_ = now_ms;
        ESP_LOGI(TAG, "Ignored playback noise: rms=%d thresh=%d spk=%d zcr=%.2f subs=%d hpf=%.2f cf=%d vad=%d",
                 static_cast<int>(gate.rms), static_cast<int>(gate.threshold),
                 static_cast<int>(gate.peak_speaker_rms),
                 gate.zcr, gate.active_subframes, gate.hpf_ratio,
                 gate.confirm_frames, afe_vad_active_.load() ? 1 : 0);
    }

    send_later(gated_piece_.data(), gated_piece_.size());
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
        consecutive_ws_errors_.store(0);
        pending_tool_outputs_.clear();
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
        is_user_speaking_.store(false);
        playback_cancelled_.store(true);
        barge_in_duck_.store(false);
        pending_barge_in_cancel_.store(false);
        {
            const std::lock_guard<std::mutex> lock(cancel_truncate_mutex_);
            pending_truncate_item_.clear();
            pending_truncate_ms_ = 0;
            has_pending_truncate_ = false;
        }
        {
            const std::lock_guard<std::mutex> lock(response_tracker_mutex_);
            response_tracker_.reset();
        }
        FacePlayer::get_instance().set_connecting(true);
        speech_reminder_.person_spoke();
        pending_tool_outputs_.clear();
        ws_rx_accumulator_.reset();
        if (heard_) {
            const std::lock_guard<std::mutex> lock(heard_mutex_);
            heard_->clear();
        }
        drop_speech();
        FacePlayer::get_instance().reset();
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
            } else {
                const int errs = consecutive_ws_errors_.fetch_add(1) + 1;
                const size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
                if (errs >= 10 && !is_speaking_.load() && largest < 12288) {
                    ESP_LOGW(TAG, "Internal SRAM fragmented (%u B largest) after %d WS errors; self-healing reboot",
                             static_cast<unsigned>(largest), errs);
                    esp_restart();
                }
            }
        }
        break;
    }
    }
    return true;
}

// A piece of the answer's speech
void RealTimeAgent::handle_sound(const sound_message::Sound &sound)
{
    if (sound.base64.empty() || !decode_buf_) {
        return;
    }
    {
        const std::lock_guard<std::mutex> lock(response_tracker_mutex_);
        if (!response_tracker_.on_audio_delta(sound.response_id)) {
            return;
        }
    }
    note_activity();
    const auto size = sound_message::decode(sound.base64, decode_buf_, decode_buf_size_);
    if (!size) {
        ESP_LOGE(TAG, "Unreadable sound of %u letters", static_cast<unsigned>(sound.base64.size()));
        return;
    }
    const uint64_t now_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);

    if (playback_mutex_ && xSemaphoreTake(playback_mutex_, portMAX_DELAY) == pdTRUE) {
        // A higher pitch makes the speech shorter.
        const int pitch_pct = voice_pitch_percent_.load();
        const auto outcome = playback_watchdog_.on_audio_delta(*size * 100 / pitch_pct, now_ms, sound.response_id);
        if (outcome.started_speaking) {
            ESP_LOGI(TAG, "First audio delta received (gen=%llu), setting speaking=true",
                     (unsigned long long)outcome.generation);
            is_speaking_.store(true);
            set_listening(false);
            set_speaking(true);
        } else if (outcome.new_generation) {
            ESP_LOGI(TAG, "New response audio generation=%llu", (unsigned long long)outcome.generation);
            is_speaking_.store(true);
        }
        if (outcome.new_generation && playback_timer_) {
            esp_timer_stop(playback_timer_);
            esp_timer_start_once(playback_timer_, ms_to_us_saturating(outcome.watchdog_delay_ms));
        }
        last_audio_recv_time_.store(now_ms);
        xSemaphoreGive(playback_mutex_);
    }
    if (answer_item_ != sound.item_id) {
        answer_item_ = sound.item_id;
        answer_bytes_ = 0;
    }
    answer_bytes_ += *size;
    play_later(decode_buf_, *size);
}

bool RealTimeAgent::parse_server_message(const char *data, size_t len)
{
    if (!data || len == 0 || !is_active_.load()) {
        return false;
    }

    if (const auto sound = sound_message::read({data, len})) {
        handle_sound(*sound);
        return true;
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
        if (type_sv == "session.updated") {
            FacePlayer::get_instance().set_connecting(false);
            note_activity();
        }
    }
    else if (type_sv == "response.audio.delta" || type_sv == "response.output_audio.delta") {
        handle_sound({cjson_str_or_empty(root, "response_id"), cjson_str_or_empty(root, "item_id"),
                      cjson_str_or_empty(root, "delta")});
    }
    else if (type_sv == "response.audio.done" || type_sv == "response.output_audio.done") {
        {
            const std::lock_guard<std::mutex> lock(response_tracker_mutex_);
            response_tracker_.on_stream_finished(cjson_str_or_empty(root, "response_id"));
        }
        ESP_LOGI(TAG, "Response audio stream finished");
        // Don't immediately stop speaking — let the last audio chunk play out
    }
    else if (type_sv == "response.output_item.done") {
        handle_tool_item(cJSON_GetObjectItemCaseSensitive(root, "item"));
    }
    else if (type_sv == "response.done") {
        note_activity();
        finish_tool_calls(cJSON_GetObjectItemCaseSensitive(root, "response"));
        const uint64_t now_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
        cJSON *resp = cJSON_GetObjectItemCaseSensitive(root, "response");
        const char *response_id = cjson_str_or_empty(resp, "id");
        {
            const std::lock_guard<std::mutex> lock(response_tracker_mutex_);
            response_tracker_.on_stream_finished(response_id);
        }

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
        {
            const std::lock_guard<std::mutex> lock(response_tracker_mutex_);
            response_tracker_.on_speech_started();
        }
        pending_barge_in_cancel_.store(false);
        pending_tool_outputs_.clear();
        is_user_speaking_.store(true);
        note_activity();
        speech_reminder_.person_spoke();
        forget_unheard_speech();
        drop_speech();
        playback_cancelled_.store(true);
        barge_in_duck_.store(false);
        FacePlayer::get_instance().quiet();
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
        is_user_speaking_.store(false);
        note_activity();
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
