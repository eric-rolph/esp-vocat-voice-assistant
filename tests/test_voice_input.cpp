// Tests the way of the microphone's sound to the server.
#include <cassert>
#include <cmath>
#include <cstdio>
#include <vector>

#include "voice_input.hpp"

namespace {

constexpr float LOUDER = 4.0F;

std::vector<uint8_t> tone(float hz, float size, int samples)
{
    std::vector<uint8_t> pcm;
    for (int i = 0; i < samples; i++) {
        const auto v = static_cast<int16_t>(std::lround(size * std::sin(2 * M_PI * hz * i / 16000)));
        pcm.push_back(v & 255);
        pcm.push_back((v >> 8) & 255);
    }
    return pcm;
}

int at(const std::vector<uint8_t> &pcm, size_t i)
{
    return static_cast<int16_t>(pcm[2 * i] | (pcm[2 * i + 1] << 8));
}

void test_tone_in_uneven_pieces()
{
    const auto in = tone(440, 3000, 16000);
    std::vector<uint8_t> out;
    VoiceInput input;
    input.make_louder(LOUDER);
    for (size_t i = 0, size = 2; i < in.size(); i += size, size = 2 + (size * 7 + 34) % 3584) {
        size &= ~size_t{1};
        input.convert(in.data() + i, std::min(size, in.size() - i), out);
    }
    assert(out.size() == 48000);
    // The sound is two samples late, because the curve needs to know what comes next.
    double worst = 0;
    for (size_t i = 100; i < 24000; i++) {
        const double t = i / 24000.0 - 2.0 / 16000.0;
        worst = std::max(worst, std::fabs(at(out, i) - 3000 * LOUDER * std::sin(2 * M_PI * 440 * t)));
    }
    std::printf("440 Hz: largest error %.1f of %.0f\n", worst, 3000 * LOUDER);
    assert(worst < 40);
}

void test_loud_sound_is_not_cut_off()
{
    const auto in = tone(300, 32000, 8000);
    std::vector<uint8_t> out;
    VoiceInput input;
    input.make_louder(LOUDER);
    input.convert(in.data(), in.size(), out);
    int highest = 0;
    int flat = 0;
    for (size_t i = 10; i < out.size() / 2; i++) {
        highest = std::max(highest, std::abs(at(out, i)));
        flat += at(out, i) == at(out, i - 1);
    }
    assert(highest > 28000 && highest < 32700);
    assert(flat < 1200);  // the peaks stay round
}

} // namespace

int main()
{
    test_tone_in_uneven_pieces();
    test_loud_sound_is_not_cut_off();
    std::puts("All voice input tests passed");
}
