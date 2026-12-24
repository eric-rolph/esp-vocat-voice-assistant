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
#include <atomic>
#include <cstdint>
#include <string>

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
        set_listening(true);
    }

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
    bool on_websocket_event(int32_t event_id, void *event_data);
    void on_playback_timer();
    bool parse_server_message(const char *data, size_t len);
    bool send_session_update();
    bool send_control(const char *json);
    void show_feeling(const cJSON *item);
    void finish_feeling_calls(const cJSON *response);
    bool encode_and_send_audio(const uint8_t *data, size_t len);
    void handle_fatal_error(const char *reason);
    void free_psram_buffers();

    esp_websocket_client_handle_t ws_client_ = nullptr;
    std::atomic<bool> is_ws_connected_{false};
    std::atomic<bool> session_configured_{false};
    std::atomic<bool> is_speaking_{false};
    std::atomic<bool> is_active_{false};
    std::atomic<bool> fatal_error_{false};
    std::atomic<uint64_t> last_audio_recv_time_{0};
    int silent_answers_ = 0;  // answers in a row that only chose a feeling

    SemaphoreHandle_t ws_send_mutex_ = nullptr;
    SemaphoreHandle_t playback_mutex_ = nullptr;
    PlaybackWatchdog playback_watchdog_;
#if CONFIG_EXAMPLE_KITTEN_VOICE
    static constexpr int VOICE_PITCH_PERCENT = CONFIG_EXAMPLE_KITTEN_VOICE_PITCH;
#else
    static constexpr int VOICE_PITCH_PERCENT = 100;
#endif
    VoicePitch voice_pitch_{VOICE_PITCH_PERCENT};

    // Reusable buffers allocated in PSRAM to avoid fragmentation
    char *base64_buf_ = nullptr;       // For Base64 encoding outgoing audio
    size_t base64_buf_size_ = 0;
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
};

} // namespace esp_brookesia::agent
