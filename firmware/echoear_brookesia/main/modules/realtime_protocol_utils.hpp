#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>

namespace esp_brookesia::agent {

enum class WsFrameFeedResult {
    Ignored = 0,
    Incomplete,
    Complete,
    Overflow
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

} // namespace esp_brookesia::agent
