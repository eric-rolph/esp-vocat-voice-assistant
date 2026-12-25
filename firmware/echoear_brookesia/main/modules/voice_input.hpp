// Prepares the microphone's sound for the server: from 16 to 24 thousand samples a second, and louder.
//
// The microphone's own amplifier must stay low, because the loudspeaker is right next to it. Too loud a
// signal is cut off, and then the echo canceller can't remove the assistant's voice from it. So the sound
// is made louder here, after the echo is gone.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

class VoiceInput {
public:
    void make_louder(float times)
    {
        louder_ = times;
    }

    // Takes 16-bit little-endian sound and adds the result to `out`. Pieces join without a click.
    void convert(const uint8_t *data, size_t size, std::vector<uint8_t> &out)
    {
        if (!data || size < 2) {
            return;
        }
        out.reserve(out.size() + (size / 2) * 3 + 4);
        for (size_t i = 0; i + 1 < size; i += 2) {
            a_ = b_;
            b_ = c_;
            c_ = d_;
            d_ = static_cast<float>(static_cast<int16_t>(data[i] | (data[i + 1] << 8)));
            for (; at_ < 3; at_ += 2) {  // the samples to make lie at thirds between b and c
                const float t = static_cast<float>(at_) / 3.0F;
                const float smooth = b_ + 0.5F * t * (c_ - a_ + t * (2 * a_ - 5 * b_ + 4 * c_ - d_ +
                                                      t * (3 * (b_ - c_) + d_ - a_)));
                const auto sample = static_cast<int16_t>(soft(smooth * louder_));
                out.push_back(static_cast<uint8_t>(sample & 255));
                out.push_back(static_cast<uint8_t>((sample >> 8) & 255));
            }
            at_ -= 3;
        }
    }

private:
    // Loud sounds bend towards the limit instead of being cut off.
    static float soft(float v)
    {
        static constexpr float BEND = 20000.0F;
        static constexpr float ROOM = 32700.0F - BEND;
        const float size = std::fabs(v);
        if (size <= BEND) {
            return v;
        }
        const float over = size - BEND;
        return std::copysign(BEND + ROOM * over / (ROOM + over), v);
    }

    float louder_ = 1.0F;
    float a_ = 0;
    float b_ = 0;
    float c_ = 0;
    float d_ = 0;
    int at_ = 0;  // in thirds
};
