#pragma once

#include "sdkconfig.h"
#include "brookesia/agent_manager/base.hpp"
#include "esp_websocket_client.h"
#include "esp_timer.h"
#include "cJSON.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "realtime_protocol_utils.hpp"
#include "voice_pitch.hpp"
#include "speech_buffer.hpp"
#include "voice_input.hpp"
#include "barge_in_gate.hpp"
#include "device_tools.hpp"
#include "sound_chime.hpp"
#include "wake_word.hpp"
#include "sound_message.hpp"
#include "motion/motion_sense.hpp"
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace esp_brookesia::agent {

class RealTimeAgent: public Base {
public:
    static RealTimeAgent &get_instance()
    {
        static RealTimeAgent instance;
        return instance;
    }

    void reset_speaking_state() {
        is_speaking_.store(false);
        set_speaking(false);
        if (!is_sleeping_.load()) {
            set_listening(true);
        }
    }

    // Tells the assistant what somebody does with the board, so that it can mention it. It doesn't answer to this.
    void notice(Movement movement);
    // Resets the idle auto-sleep timer when the user touches the screen or speaks.
    void note_activity();
    // Wakes the assistant if asleep, otherwise resets the idle auto-sleep timer.
    void on_screen_touch();
    // Rate-limited conversation awareness when somebody pets or pokes the face while awake.
    void notice_touch(bool is_poke, bool is_long_press = false, bool is_nose_boop = false);
    bool handle_simon_tap(int x, int y);
    // Cycles hero costume / coat on bottom-edge swipe up and persists to NVS.
    void cycle_costume();
    // Steps custom hero costume color across the full spectrum on side/horizontal swipe.
    void step_costume_color(int delta);

    RealTimeAgent();
    ~RealTimeAgent();

protected:
    bool on_activate() override;
    bool on_startup() override;
    void on_shutdown() override;
    bool on_sleep() override;
    bool on_wakeup() override;
    bool on_encoder_data_ready(const uint8_t *data, size_t data_size) override;

private:
    static void websocket_event_handler(void *handler_args, esp_event_base_t base, int32_t event_id, void *event_data);
    static void playback_timer_callback(void *arg);
    static void countdown_timer_callback(void *arg);
    bool on_websocket_event(int32_t event_id, void *event_data);
    void on_playback_timer();
    void on_countdown_timer();
    void announce_expired_timer(const device_tools::CountdownTimerQueue::ExpiredTimer &expired);
    bool parse_server_message(const char *data, size_t len);
    bool send_session_update();
    bool send_control(const char *json);
    std::string execute_tool_call(const char *name, const char *args_json);
    void handle_tool_item(const cJSON *item);
    void finish_tool_calls(const cJSON *response);
    bool encode_and_send_audio(const uint8_t *data, size_t len);
    void handle_fatal_error(const char *reason);
    void request_idle_sleep();
    void request_wakeup();
    void dim_for_sleep();
    void restore_brightness_on_wake();
    void load_preferences();
    void save_coat_nvs(int coat);
    void save_costume_nvs(int costume);
    void save_costume_color_nvs(int color);
    void save_timezone_nvs(const std::string &posix_tz, const std::string &label);
    void save_idle_sleep_nvs(uint32_t seconds);
    void save_pitch_nvs(int percent);
    void save_barge_in_mode_nvs(int mode);
    void save_ambient_mode_nvs(int mode);
    void save_clock_mode_nvs(int mode);
    void save_location_nvs(const std::string &city, double lat, double lon);
    void save_accessory_nvs(int mode);
    void save_simon_high_nvs(int best);
    void on_simon_timer();
    void start_simon_game();
    void stop_simon_game();
    void save_memories_nvs();
    void save_custom_tools();
    void flush_dirty_storage(bool allow_nvs_fallback);
    void play_chime(const std::vector<uint8_t> &pcm);
    void sync_timer_face(uint64_t now_ms);
    void sync_clock_face();
    void apply_demo_mode(bool enabled);
    std::string format_current_time() const;
    void free_psram_buffers();

    esp_websocket_client_handle_t ws_client_ = nullptr;
    std::atomic<bool> is_ws_connected_{false};
    std::atomic<bool> session_configured_{false};
    std::atomic<bool> is_speaking_{false};
    std::atomic<bool> is_active_{false};
    std::atomic<bool> is_sleeping_{false};
    std::atomic<bool> is_user_speaking_{false};
    std::atomic<bool> sleep_after_reply_{false};
    std::atomic<bool> did_dim_for_sleep_{false};
    std::atomic<bool> mic_boosted_{false};
    std::atomic<bool> woke_by_touch_{false};
    std::atomic<int> saved_brightness_{-1};
    std::atomic<bool> fatal_error_{false};
    std::atomic<uint64_t> last_audio_recv_time_{0};
    // Speech on its way to the loudspeaker
    void handle_sound(const sound_message::Sound &sound);
    bool start_playing();
    static void play_task(void *arg);
    void play_later(const uint8_t *data, size_t size);
    void drop_speech();
    void forget_unheard_speech();
    void commit_local_barge_in_stop(bool play_cancel_tone, bool send_cancel = true);
    std::unique_ptr<SpeechBuffer> speech_;
    std::mutex speech_mutex_;
    void *play_task_ = nullptr;
    std::string answer_item_;
    size_t answer_bytes_ = 0;

    // Sound from the microphone on its way to the server
    static void send_task(void *arg);
    void send_later(const uint8_t *data, size_t size);
    void quiet_microphone();
    uint32_t connect_when_ready();
    void update_speaker_level(const uint8_t *data, size_t size);
    std::atomic<bool> is_microphone_on_{false};
    std::atomic<uint64_t> startup_ms_{0};  // when it should have connected, 0 once it did
    std::atomic<bool> afe_vad_seen_{false};
    std::atomic<bool> afe_vad_active_{false};
    std::atomic<bool> playback_cancelled_{false};
    std::atomic<bool> barge_in_duck_{false};
    std::atomic<bool> pending_barge_in_cancel_{false};
    std::mutex cancel_truncate_mutex_;
    std::string pending_truncate_item_;
    unsigned pending_truncate_ms_ = 0;
    bool has_pending_truncate_ = false;
    std::atomic<int> consecutive_ws_errors_{0};
    std::atomic<size_t> chime_bytes_remaining_{0};
    std::atomic<float> speaker_rms_{0.0F};
    std::atomic<uint64_t> last_speaker_ms_{0};
    service::EventRegistry::SignalConnection afe_vad_connection_;
    service::EventRegistry::SignalConnection wake_audio_connection_;
    WakeWord wake_word_;
    std::unique_ptr<ByteRing> wake_ring_;
    std::mutex wake_ring_mutex_;
    VoiceInput voice_input_;
    BargeInGate barge_in_gate_{BargeInGate::Config::live_v2()};
    std::vector<uint8_t> voice_piece_;
    std::vector<uint8_t> gated_piece_;
    uint64_t last_suppress_log_ms_ = 0;
    std::unique_ptr<ByteRing> heard_;
    std::mutex heard_mutex_;
    void *send_task_ = nullptr;

    void measure_microphone(const uint8_t *data, size_t size, bool is_talking, float known_rms = -1.0F);
    float loudest_ = 0;
    float loudness_sum_ = 0;
    int loudness_count_ = 0;
    bool was_talking_ = false;

    uint64_t noticed_ms_ = 0;
    Movement noticed_ = Movement::None;
    uint64_t rock_start_ms_ = 0;
    uint64_t last_rock_ms_ = 0;
    uint64_t last_touch_notice_ms_ = 0;
    uint64_t last_talk_tap_ms_ = 0;
    bool last_touch_was_poke_ = false;
    SpeechReminder speech_reminder_;
    ResponseStreamTracker response_tracker_;
    std::mutex response_tracker_mutex_;
    IdleSleepTimer idle_sleep_timer_;
    std::mutex idle_sleep_mutex_;
    uint32_t idle_sleep_seconds_ = 90;
    std::string tz_posix_;
    std::string tz_label_;
    mutable std::mutex tz_mutex_;
    std::unordered_map<std::string, std::string> pending_tool_outputs_;
    device_tools::CountdownTimerQueue timers_;
    std::mutex timers_mutex_;
    std::vector<device_tools::CountdownTimerQueue::ExpiredTimer> pending_expired_timers_;
    device_tools::MemoryStore memories_{64, 120};
    std::mutex memories_mutex_;
    device_tools::CustomToolStore custom_tools_;
    std::mutex custom_tools_mutex_;
    std::mutex storage_io_mutex_;
    std::atomic<bool> memories_dirty_{false};
    std::atomic<bool> tools_dirty_{false};
    std::atomic<uint32_t> storage_total_kb_{0};
    std::atomic<uint32_t> storage_used_kb_{0};
    std::atomic<int> barge_in_mode_{0};
    std::atomic<int> applied_barge_in_mode_{0};
    std::atomic<uint32_t> bi_probes_{0};
    std::atomic<uint32_t> bi_commits_{0};
    std::atomic<uint32_t> bi_false_probes_{0};
    uint64_t last_storage_flush_ms_ = 0;
    uint64_t last_clock_sync_ms_ = 0;
    std::atomic<uint32_t> last_countdown_badge_sec_{0};
    std::atomic<bool> demo_mode_{false};
    int pre_demo_brightness_ = 80;
    uint32_t pre_demo_sleep_s_ = 90;
    device_tools::Stopwatch stopwatch_;
    std::mutex stopwatch_mutex_;
    device_tools::SimonGame simon_;
    std::mutex simon_mutex_;
    std::string home_city_;
    double home_lat_ = 39.7392;
    double home_lon_ = -104.9903;
    bool has_home_loc_ = false;
    mutable std::mutex loc_mutex_;
    esp_timer_handle_t simon_timer_ = nullptr;
    int mic_gain_retries_ = 0;

    SemaphoreHandle_t ws_send_mutex_ = nullptr;
    SemaphoreHandle_t playback_mutex_ = nullptr;
    PlaybackWatchdog playback_watchdog_;
#if CONFIG_EXAMPLE_KITTEN_VOICE
    static constexpr int DEFAULT_VOICE_PITCH_PERCENT = CONFIG_EXAMPLE_KITTEN_VOICE_PITCH;
#else
    static constexpr int DEFAULT_VOICE_PITCH_PERCENT = 100;
#endif
    std::atomic<int> voice_pitch_percent_{DEFAULT_VOICE_PITCH_PERCENT};
    VoicePitch voice_pitch_{DEFAULT_VOICE_PITCH_PERCENT};

    // Reusable buffers allocated in PSRAM to avoid fragmentation
    uint8_t *decode_buf_ = nullptr;    // For Base64 decoding incoming audio
    size_t decode_buf_size_ = 0;
    char *json_send_buf_ = nullptr;    // For building JSON messages to send
    size_t json_send_buf_size_ = 0;

    // For accumulating fragmented WebSocket text frames
    WsTextFrameAccumulator ws_rx_accumulator_;

    // Authorization header string (built once at activation, must outlive ws_client_)
    std::string ws_uri_;
    std::string auth_header_;

    esp_timer_handle_t playback_timer_ = nullptr;
    esp_timer_handle_t countdown_timer_ = nullptr;
};

} // namespace esp_brookesia::agent
