#pragma once

#include <cctype>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>

namespace esp_brookesia::agent {

enum class WsFrameFeedResult {
    Ignored = 0,
    Incomplete,
    Complete,
    Overflow
};

/**
 * Decides whether to ask for the spoken answer when the assistant only chose a feeling.
 *
 * It asks twice at most, so that an assistant that never speaks can't go on for ever. Every new turn of the
 * person starts from zero: an interrupted answer never completes, so it can't do that.
 */
class SpeechReminder {
public:
    void person_spoke() {
        reminders_ = 0;
    }

    // Call it for every completed response. True: ask for the spoken answer.
    bool should_ask(bool has_call, bool has_message) {
        if (!has_call || has_message) {
            reminders_ = 0;
            return false;
        }
        if (reminders_ >= MAX_REMINDERS) {
            return false;
        }
        reminders_++;
        return true;
    }

private:
    static constexpr int MAX_REMINDERS = 2;
    int reminders_ = 0;
};

/**
 * Tracks idle silence so the assistant can sleep from boot without waiting for a wake word first.
 * Disarmed while asleep or stopped; a timeout of 0 disables auto-sleep.
 */
class IdleSleepTimer {
public:
    explicit IdleSleepTimer(uint64_t timeout_ms = 0) : timeout_ms_(timeout_ms) {}

    void set_timeout_ms(uint64_t timeout_ms) {
        timeout_ms_ = timeout_ms;
        if (timeout_ms_ == 0) {
            armed_ = false;
            sleep_requested_ = false;
        }
    }

    uint64_t timeout_ms() const { return timeout_ms_; }

    void arm(uint64_t now_ms) {
        armed_ = (timeout_ms_ > 0);
        sleep_requested_ = false;
        last_activity_ms_ = now_ms;
    }

    void disarm() {
        armed_ = false;
        sleep_requested_ = false;
    }

    void note_activity(uint64_t now_ms) {
        if (armed_) {
            last_activity_ms_ = now_ms;
        }
    }

    bool poll_should_sleep(uint64_t now_ms, bool busy) {
        if (!armed_ || sleep_requested_ || timeout_ms_ == 0) {
            return false;
        }
        if (busy) {
            last_activity_ms_ = now_ms;
            return false;
        }
        if (now_ms >= last_activity_ms_ && (now_ms - last_activity_ms_) >= timeout_ms_) {
            sleep_requested_ = true;
            return true;
        }
        return false;
    }

    bool is_armed() const { return armed_; }
    bool is_sleep_requested() const { return sleep_requested_; }

private:
    uint64_t timeout_ms_ = 0;
    uint64_t last_activity_ms_ = 0;
    bool armed_ = false;
    bool sleep_requested_ = false;
};

/**
 * Bounded RFC 6455 WebSocket text-frame reassembler.
 *
 * Handles both chunked single frames (op_code 0x01 with advancing payload_offset)
 * and multi-frame fragmented messages (op_code 0x01 followed by op_code 0x00
 * continuation frames until fin == true). Oversized messages clear internal state
 * and cause all remaining chunks/continuations of that message to be ignored until
 * a fresh text frame starts at payload_offset == 0.
 */
class WsTextFrameAccumulator {
public:
    explicit WsTextFrameAccumulator(size_t max_size = 128 * 1024)
        : max_size_(max_size) {}

    void reset() {
        buffer_.clear();
        receiving_text_frame_ = false;
    }

    WsFrameFeedResult feed(
        uint8_t op_code,
        const char *data_ptr,
        int data_len,
        int payload_offset,
        int payload_len,
        bool fin
    ) {
        if (op_code != 0x01 && op_code != 0x00) {
            return WsFrameFeedResult::Ignored;
        }
        if (data_len < 0 || payload_offset < 0 || payload_len < 0 ||
            payload_offset > payload_len ||
            data_len > payload_len - payload_offset ||
            (data_len > 0 && data_ptr == nullptr)) {
            reset();
            return WsFrameFeedResult::Ignored;
        }

        if (op_code == 0x01 && payload_offset == 0) {
            buffer_.clear();
            receiving_text_frame_ = true;
        } else if (op_code == 0x01 && payload_offset > 0) {
            if (!receiving_text_frame_) {
                return WsFrameFeedResult::Ignored;
            }
            if (static_cast<size_t>(payload_offset) != buffer_.size()) {
                reset();
                return WsFrameFeedResult::Ignored;
            }
        } else {
            if (!receiving_text_frame_) {
                return WsFrameFeedResult::Ignored;
            }
        }

        if (data_len > 0) {
            const size_t chunk_len = static_cast<size_t>(data_len);
            if (chunk_len > max_size_ - buffer_.size()) {
                reset();
                return WsFrameFeedResult::Overflow;
            }
            buffer_.append(data_ptr, chunk_len);
        }

        const bool frame_complete = (data_len == payload_len - payload_offset);
        if (frame_complete && fin) {
            receiving_text_frame_ = false;
            return WsFrameFeedResult::Complete;
        }

        return WsFrameFeedResult::Incomplete;
    }

    const std::string &payload() const {
        return buffer_;
    }

    void clear_payload() {
        buffer_.clear();
    }

    bool is_receiving() const {
        return receiving_text_frame_;
    }

private:
    size_t max_size_;
    std::string buffer_;
    bool receiving_text_frame_ = false;
};

/**
 * Convert milliseconds to microseconds with saturation on uint64_t overflow.
 */
inline uint64_t ms_to_us_saturating(uint64_t ms) {
    constexpr uint64_t kMaxMs = (std::numeric_limits<uint64_t>::max)() / 1000ULL;
    if (ms >= kMaxMs) {
        return (std::numeric_limits<uint64_t>::max)();
    }
    return ms * 1000ULL;
}

/**
 * Compute remaining audio playback delay in milliseconds (plus tail padding)
 * without division-by-zero or uint64_t multiplication overflow.
 */
inline uint64_t compute_playback_timer_delay_ms(
    uint64_t total_audio_bytes,
    uint32_t sample_rate_hz,
    uint32_t bytes_per_sample,
    uint64_t start_time_ms,
    uint64_t current_time_ms,
    uint64_t padding_ms
) {
    if (sample_rate_hz == 0 || bytes_per_sample == 0) {
        return padding_ms;
    }

    const uint64_t bytes_per_sec =
        static_cast<uint64_t>(sample_rate_hz) * static_cast<uint64_t>(bytes_per_sample);

    // Split quotient and remainder so total_audio_bytes * 1000 never overflows uint64_t
    const uint64_t full_secs = total_audio_bytes / bytes_per_sec;
    const uint64_t rem_bytes = total_audio_bytes % bytes_per_sec;

    uint64_t rem_ms = 0;
    if (rem_bytes <= (std::numeric_limits<uint64_t>::max)() / 1000ULL) {
        rem_ms = (rem_bytes * 1000ULL) / bytes_per_sec;
    } else {
        // Overflow-safe shift-add quotient/remainder over the 10 bits of 1000 (no __uint128_t)
        uint64_t acc = 0;
        uint64_t cur_q = 0;
        uint64_t cur = rem_bytes;
        for (uint32_t m = 1000U; m > 0U; m >>= 1U) {
            if (m & 1U) {
                rem_ms += cur_q;
                if (acc >= bytes_per_sec - cur) {
                    acc -= (bytes_per_sec - cur);
                    rem_ms += 1ULL;
                } else {
                    acc += cur;
                }
            }
            if (m > 1U) {
                cur_q <<= 1U;
                if (cur >= bytes_per_sec - cur) {
                    cur -= (bytes_per_sec - cur);
                    cur_q += 1ULL;
                } else {
                    cur += cur;
                }
            }
        }
    }

    uint64_t total_duration_ms = 0;
    constexpr uint64_t kMaxSecs = (std::numeric_limits<uint64_t>::max)() / 1000ULL;
    if (full_secs >= kMaxSecs) {
        total_duration_ms = (std::numeric_limits<uint64_t>::max)();
    } else {
        const uint64_t sec_ms = full_secs * 1000ULL;
        if (rem_ms > (std::numeric_limits<uint64_t>::max)() - sec_ms) {
            total_duration_ms = (std::numeric_limits<uint64_t>::max)();
        } else {
            total_duration_ms = sec_ms + rem_ms;
        }
    }

    const uint64_t elapsed_ms =
        (current_time_ms >= start_time_ms) ? (current_time_ms - start_time_ms) : 0ULL;
    const uint64_t remaining_ms =
        (total_duration_ms > elapsed_ms) ? (total_duration_ms - elapsed_ms) : 0ULL;

    if (padding_ms > (std::numeric_limits<uint64_t>::max)() - remaining_ms) {
        return (std::numeric_limits<uint64_t>::max)();
    }
    return remaining_ms + padding_ms;
}

/**
 * Compute required Base64 decode buffer capacity (bytes) for an upper bound on
 * JSON payload size, ensuring >= (3/4)*json_max_size + padding.
 */
constexpr size_t compute_base64_decode_buf_size(size_t json_max_size, size_t padding = 256U) {
    return ((json_max_size / 4U) * 3U) + (((json_max_size % 4U) * 3U) / 4U) + padding;
}

namespace detail {

inline uint64_t add_saturating_u64(uint64_t a, uint64_t b) {
    constexpr uint64_t kMax = (std::numeric_limits<uint64_t>::max)();
    return (b > kMax - a) ? kMax : (a + b);
}

inline bool contains_ascii_icase(std::string_view haystack, std::string_view needle) {
    if (needle.empty()) {
        return true;
    }
    if (haystack.size() < needle.size()) {
        return false;
    }
    for (size_t i = 0; i <= haystack.size() - needle.size(); ++i) {
        bool match = true;
        for (size_t j = 0; j < needle.size(); ++j) {
            const unsigned char hc = static_cast<unsigned char>(haystack[i + j]);
            const unsigned char nc = static_cast<unsigned char>(needle[j]);
            if (std::tolower(hc) != std::tolower(nc)) {
                match = false;
                break;
            }
        }
        if (match) {
            return true;
        }
    }
    return false;
}

} // namespace detail

/**
 * Classify WebSocket HTTP upgrade handshake status codes that indicate a
 * non-retryable configuration/auth error rather than a transient network fault.
 */
constexpr bool is_fatal_ws_handshake_status(int status_code) {
    return status_code == 401 || status_code == 403 || status_code == 404 || status_code == 410;
}

/**
 * Classify OpenAI Realtime API "error" payloads as fatal (non-retryable) vs
 * transient/turn-level errors. Fatal errors (auth, permissions, quota, invalid
 * model) should stop reconnect storms instead of retrying indefinitely.
 */
inline bool is_fatal_openai_error(
    std::string_view error_type,
    std::string_view error_code,
    std::string_view error_message = {}
) {
    if (error_type == "authentication_error" ||
        error_type == "permission_error" ||
        error_type == "insufficient_quota") {
        return true;
    }

    if (error_code == "invalid_api_key" ||
        error_code == "expired_api_key" ||
        error_code == "incorrect_api_key" ||
        error_code == "account_deactivated" ||
        error_code == "insufficient_quota" ||
        error_code == "billing_hard_limit_reached" ||
        error_code == "billing_not_active" ||
        error_code == "model_not_found" ||
        error_code == "invalid_model" ||
        error_code == "access_terminated" ||
        error_code == "organization_not_found" ||
        error_code == "invalid_organization" ||
        error_code == "unsupported_country_region_territory" ||
        error_code == "missing_bearer_token" ||
        error_code == "invalid_auth_header") {
        return true;
    }

    if (error_type == "invalid_request_error" || error_code.empty()) {
        if (detail::contains_ascii_icase(error_message, "does not exist or you do not have access") ||
            detail::contains_ascii_icase(error_message, "incorrect api key") ||
            detail::contains_ascii_icase(error_message, "invalid api key") ||
            detail::contains_ascii_icase(error_message, "exceeded your current quota") ||
            detail::contains_ascii_icase(error_message, "model not found") ||
            detail::contains_ascii_icase(error_message, "billing hard limit") ||
            detail::contains_ascii_icase(error_message, "account deactivated")) {
            return true;
        }
    }

    return false;
}

/**
 * Check whether an audio recorder mic layout string includes a speaker
 * reference channel ('R' / 'r') required by hardware AEC.
 */
constexpr bool mic_layout_has_reference_channel(std::string_view mic_layout) {
    for (size_t i = 0; i < mic_layout.size(); ++i) {
        if (mic_layout[i] == 'R' || mic_layout[i] == 'r') {
            return true;
        }
    }
    return false;
}

/**
 * Decide whether uplink mic frames should be dropped during assistant playback.
 * When hardware AEC is active and barge-in is enabled, mic frames continue to
 * stream so server VAD can detect user speech interruption.
 */
constexpr bool should_drop_mic_while_speaking(
    bool is_speaking,
    bool barge_in_enabled,
    bool hardware_aec_active
) {
    return is_speaking && !(barge_in_enabled && hardware_aec_active);
}

/**
 * Tracks speaking state, response generation/sequence boundaries, playback drain
 * deadlines, and an idle watchdog in case `response.done` is lost.
 */
class PlaybackWatchdog {
public:
    struct Config {
        uint32_t sample_rate_hz = 24000;
        uint32_t bytes_per_sample = 2;
        uint64_t end_padding_ms = 500;
        uint64_t idle_watchdog_ms = 2000;
    };

    struct AudioDeltaOutcome {
        bool started_speaking = false;
        bool new_generation = false;
        uint64_t generation = 0;
        uint64_t watchdog_delay_ms = 0;
    };

    struct ResponseDoneOutcome {
        bool should_schedule_timer = false;
        uint64_t generation = 0;
        uint64_t timer_delay_ms = 0;
    };

    struct TimerOutcome {
        enum class Action {
            Ignore = 0,
            Rearm,
            ResetSpeaking
        };
        Action action = Action::Ignore;
        uint64_t delay_ms = 0;
        bool watchdog_expired = false;
    };

    PlaybackWatchdog() = default;
    explicit PlaybackWatchdog(const Config &config) : config_(config) {}

    void reset() {
        speaking_ = false;
        response_done_ = false;
        ++generation_;
        total_audio_bytes_ = 0;
        start_playback_time_ms_ = 0;
        last_audio_recv_time_ms_ = 0;
        timer_deadline_ms_ = 0;
        active_response_id_.clear();
    }

    AudioDeltaOutcome on_audio_delta(
        size_t decoded_bytes,
        uint64_t now_ms,
        std::string_view response_id = {}
    ) {
        AudioDeltaOutcome out;
        if (decoded_bytes == 0) {
            out.generation = generation_;
            return out;
        }

        const bool was_speaking = speaking_;
        const bool response_id_changed =
            !response_id.empty() &&
            !active_response_id_.empty() &&
            response_id != active_response_id_;
        const bool new_gen = !was_speaking || response_done_ || response_id_changed;

        if (new_gen) {
            uint64_t carry_over_bytes = 0ULL;
            if (was_speaking && config_.sample_rate_hz > 0U && config_.bytes_per_sample > 0U) {
                const uint64_t elapsed_ms =
                    (now_ms > start_playback_time_ms_) ? (now_ms - start_playback_time_ms_) : 0ULL;
                const uint64_t bytes_per_sec =
                    static_cast<uint64_t>(config_.sample_rate_hz) *
                    static_cast<uint64_t>(config_.bytes_per_sample);
                const uint64_t played_secs = elapsed_ms / 1000ULL;
                const uint64_t played_rem_ms = elapsed_ms % 1000ULL;
                const uint64_t max_u64 = (std::numeric_limits<uint64_t>::max)();
                const uint64_t played_sec_bytes =
                    (played_secs <= max_u64 / bytes_per_sec) ? (played_secs * bytes_per_sec) : max_u64;
                const uint64_t played_rem_bytes =
                    (bytes_per_sec <= max_u64 / 1000ULL)
                        ? ((bytes_per_sec * played_rem_ms) / 1000ULL)
                        : ((bytes_per_sec / 1000ULL) * played_rem_ms);
                const uint64_t played_bytes = detail::add_saturating_u64(played_sec_bytes, played_rem_bytes);
                if (total_audio_bytes_ > played_bytes) {
                    carry_over_bytes = total_audio_bytes_ - played_bytes;
                }
            }

            ++generation_;
            speaking_ = true;
            response_done_ = false;
            total_audio_bytes_ = carry_over_bytes;
            start_playback_time_ms_ = now_ms;
            active_response_id_.assign(response_id.data(), response_id.size());
            timer_deadline_ms_ = detail::add_saturating_u64(now_ms, config_.idle_watchdog_ms);
            out.started_speaking = !was_speaking;
            out.new_generation = true;
            out.watchdog_delay_ms = config_.idle_watchdog_ms;
        } else if (active_response_id_.empty() && !response_id.empty()) {
            active_response_id_.assign(response_id.data(), response_id.size());
        }

        total_audio_bytes_ = detail::add_saturating_u64(
            total_audio_bytes_, static_cast<uint64_t>(decoded_bytes)
        );
        last_audio_recv_time_ms_ = now_ms;
        out.generation = generation_;
        return out;
    }

    ResponseDoneOutcome on_response_done(uint64_t now_ms, std::string_view response_id = {}) {
        ResponseDoneOutcome out;
        out.generation = generation_;
        if (!speaking_) {
            return out;
        }
        if (!response_id.empty() &&
            !active_response_id_.empty() &&
            response_id != active_response_id_) {
            return out;
        }

        response_done_ = true;
        const uint64_t delay_ms = compute_playback_timer_delay_ms(
            total_audio_bytes_,
            config_.sample_rate_hz,
            config_.bytes_per_sample,
            start_playback_time_ms_,
            now_ms,
            config_.end_padding_ms
        );
        timer_deadline_ms_ = detail::add_saturating_u64(now_ms, delay_ms);
        out.should_schedule_timer = true;
        out.timer_delay_ms = delay_ms;
        return out;
    }

    TimerOutcome evaluate_timer(uint64_t now_ms) {
        TimerOutcome out;
        if (!speaking_) {
            return out;
        }
        if (now_ms < timer_deadline_ms_) {
            return out;
        }
        if (response_done_) {
            reset();
            out.action = TimerOutcome::Action::ResetSpeaking;
            out.watchdog_expired = false;
            return out;
        }

        const uint64_t idle_elapsed_ms =
            (now_ms >= last_audio_recv_time_ms_) ? (now_ms - last_audio_recv_time_ms_) : 0ULL;
        const uint64_t idle_remaining_ms =
            (idle_elapsed_ms < config_.idle_watchdog_ms)
                ? (config_.idle_watchdog_ms - idle_elapsed_ms)
                : 0ULL;
        const uint64_t audio_remaining_ms = compute_playback_timer_delay_ms(
            total_audio_bytes_,
            config_.sample_rate_hz,
            config_.bytes_per_sample,
            start_playback_time_ms_,
            now_ms,
            0ULL
        );
        const uint64_t audio_wait_ms =
            (audio_remaining_ms > 0ULL)
                ? detail::add_saturating_u64(audio_remaining_ms, config_.end_padding_ms)
                : 0ULL;
        const uint64_t wait_ms =
            (idle_remaining_ms > audio_wait_ms) ? idle_remaining_ms : audio_wait_ms;

        if (wait_ms == 0ULL) {
            reset();
            out.action = TimerOutcome::Action::ResetSpeaking;
            out.watchdog_expired = true;
            return out;
        }

        timer_deadline_ms_ = detail::add_saturating_u64(now_ms, wait_ms);
        out.action = TimerOutcome::Action::Rearm;
        out.delay_ms = wait_ms;
        return out;
    }

    TimerOutcome evaluate_timer_for_generation(uint64_t expected_generation, uint64_t now_ms) {
        if (expected_generation != generation_) {
            return TimerOutcome{};
        }
        return evaluate_timer(now_ms);
    }

    bool is_speaking() const { return speaking_; }
    bool is_response_done() const { return response_done_; }
    uint64_t generation() const { return generation_; }
    uint64_t total_audio_bytes() const { return total_audio_bytes_; }
    uint64_t last_audio_recv_time_ms() const { return last_audio_recv_time_ms_; }
    uint64_t timer_deadline_ms() const { return timer_deadline_ms_; }
    const std::string &active_response_id() const { return active_response_id_; }

private:
    Config config_{};
    bool speaking_ = false;
    bool response_done_ = false;
    uint64_t generation_ = 0;
    uint64_t total_audio_bytes_ = 0;
    uint64_t start_playback_time_ms_ = 0;
    uint64_t last_audio_recv_time_ms_ = 0;
    uint64_t timer_deadline_ms_ = 0;
    std::string active_response_id_;
};

/**
 * Tracks the currently streaming response audio so barge-in can send response.cancel at most once
 * and immediately discard any stale in-flight deltas belonging to a cancelled response before decode.
 */
class ResponseStreamTracker {
public:
    // Returns false when `response_id` matches an already-cancelled response (stale delta).
    bool on_audio_delta(std::string_view response_id) {
        if (!cancelled_response_id_.empty() && !response_id.empty() && response_id == cancelled_response_id_) {
            return false;
        }
        if (response_id != active_response_id_) {
            active_response_id_.assign(response_id);
            cancelled_response_id_.clear();
            cancel_sent_ = false;
        }
        streaming_ = true;
        return true;
    }

    void on_stream_finished(std::string_view response_id = "") {
        if (response_id.empty() || response_id == active_response_id_) {
            streaming_ = false;
        }
    }

    // Returns true once when a streaming response should be cancelled due to user barge-in or double-tap.
    bool consume_cancel_on_barge_in() {
        if (!streaming_ || cancel_sent_) {
            return false;
        }
        cancel_sent_ = true;
        streaming_ = false;
        cancelled_response_id_ = active_response_id_;
        return true;
    }

    void on_speech_started() {
        if (streaming_ && !active_response_id_.empty()) {
            cancelled_response_id_ = active_response_id_;
        }
        streaming_ = false;
        cancel_sent_ = true;
    }

    void reset() {
        streaming_ = false;
        cancel_sent_ = false;
        active_response_id_.clear();
        cancelled_response_id_.clear();
    }

    bool is_streaming() const { return streaming_; }

private:
    bool streaming_ = false;
    bool cancel_sent_ = false;
    std::string active_response_id_;
    std::string cancelled_response_id_;
};

} // namespace esp_brookesia::agent
