// Keeps the assistant's speech until the loudspeaker needs it.
//
// The server sends speech much faster than it plays. Keeping it here leaves the connection free to
// notice at once that somebody interrupts, and then the rest is thrown away.
#pragma once

#include "byte_ring.hpp"

class SpeechBuffer {
public:
    // An answer starts when this much has arrived, so that a slow network doesn't cut up its first words.
    static constexpr size_t START_BYTES = 7200;   // 150 ms at 24 kHz
    static constexpr uint64_t START_MS = 200;     // but it never waits longer than this

    SpeechBuffer(uint8_t *memory, size_t capacity): ring_(memory, capacity) {}

    // Returns how much fitted.
    size_t push(const uint8_t *data, size_t size, uint64_t now_ms)
    {
        if (ring_.size() == 0 && !is_playing_) {
            first_ms_ = now_ms;
        }
        return ring_.push(data, size);
    }

    // Pushes local zero-jitter audio (e.g. chimes) so playback starts immediately without waiting for START_BYTES.
    size_t push_immediate(const uint8_t *data, size_t size, uint64_t now_ms)
    {
        const size_t pushed = push(data, size, now_ms);
        if (ring_.size() > 0) {
            is_playing_ = true;
        }
        return pushed;
    }

    // The next piece to play. 0: nothing to play yet
    size_t take(uint8_t *out, size_t max, uint64_t now_ms)
    {
        if (ring_.size() == 0) {
            is_playing_ = false;
            return 0;
        }
        if (!is_playing_ && ring_.size() < START_BYTES && now_ms < first_ms_ + START_MS) {
            return 0;
        }
        is_playing_ = true;
        return ring_.pop(out, max);
    }

    void clear()
    {
        ring_.clear();
        is_playing_ = false;
    }

    size_t size() const
    {
        return ring_.size();
    }

private:
    ByteRing ring_;
    uint64_t first_ms_ = 0;
    bool is_playing_ = false;
};
