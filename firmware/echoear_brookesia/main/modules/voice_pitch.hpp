// Raises the pitch of the voice while it plays, for a smaller and brighter voice.
//
// The sound is simply played faster, which also makes it shorter. To keep the talking speed, ask the
// server for slower speech: its "speed" setting changes the speed without changing the pitch.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>

class VoicePitch {
public:
    explicit VoicePitch(int percent):
        percent_(std::clamp(percent, 100, 200)),
        step_(static_cast<float>(percent_) / 100.0F) {}

    void set_percent(int percent)
    {
        percent_ = std::clamp(percent, 100, 200);
        step_ = static_cast<float>(percent_) / 100.0F;
    }

    int percent() const { return percent_; }

    // Changes 16-bit little-endian sound in place and returns its new size in bytes, which is never
    // larger. Pieces of one answer join without a click.
    size_t raise(uint8_t *data, size_t size)
    {
        if (step_ <= 1.0F || !data) {
            return size;
        }
        size_t written = 0;
        float a = a_, b = b_, c = c_, d = d_, at = at_;
        const float step = step_;
        for (size_t i = 0; i + 1 < size; i += 2) {
            a = b;
            b = c;
            c = d;
            d = static_cast<float>(static_cast<int16_t>(
                static_cast<uint16_t>(data[i]) | (static_cast<uint16_t>(data[i + 1]) << 8)
            ));
            if (at < 1.0F) {  // the next sample to play lies between b and c
                const float t = at;
                const float c1 = c - a;
                const float c2 = 2.0F * a - 5.0F * b + 4.0F * c - d;
                const float c3 = 3.0F * (b - c) + d - a;
                const float smooth = b + 0.5F * t * (c1 + t * (c2 + t * c3));
                const float clamped = smooth < -32768.0F ? -32768.0F : (smooth > 32767.0F ? 32767.0F : smooth);
                const auto sample = static_cast<int16_t>(clamped);
                data[written++] = static_cast<uint8_t>(sample & 255);
                data[written++] = static_cast<uint8_t>((sample >> 8) & 255);
                at += step;
            }
            at -= 1.0F;
        }
        a_ = a; b_ = b; c_ = c; d_ = d; at_ = at;
        return written;
    }

    void reset()
    {
        a_ = b_ = c_ = d_ = at_ = 0;
    }

private:
    int percent_ = 100;
    float step_;
    float a_ = 0;
    float b_ = 0;
    float c_ = 0;
    float d_ = 0;
    float at_ = 0;
};
