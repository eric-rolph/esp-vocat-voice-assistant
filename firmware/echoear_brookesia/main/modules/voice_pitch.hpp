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
        for (size_t i = 0; i + 1 < size; i += 2) {
            a_ = b_;
            b_ = c_;
            c_ = d_;
            d_ = static_cast<float>(static_cast<int16_t>(data[i] | (data[i + 1] << 8)));
            if (at_ < 1.0F) {  // the next sample to play lies between b and c
                const float t = at_;
                const float smooth = b_ + 0.5F * t * (c_ - a_ + t * (2 * a_ - 5 * b_ + 4 * c_ - d_ +
                                                      t * (3 * (b_ - c_) + d_ - a_)));
                const auto sample = static_cast<int16_t>(std::clamp(smooth, -32768.0F, 32767.0F));
                data[written++] = static_cast<uint8_t>(sample & 255);
                data[written++] = static_cast<uint8_t>((sample >> 8) & 255);
                at_ += step_;
            }
            at_ -= 1.0F;
        }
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
