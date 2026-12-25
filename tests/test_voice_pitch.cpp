#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>
#include "voice_pitch.hpp"

namespace {

std::vector<uint8_t> tone(double hz, double loud, int samples)
{
    std::vector<uint8_t> out;
    for (int i = 0; i < samples; i++) {
        const auto v = static_cast<int16_t>(loud * std::sin(2 * 3.14159265358979 * hz * i / 24000.0));
        out.push_back(static_cast<uint8_t>(v & 255));
        out.push_back(static_cast<uint8_t>((v >> 8) & 255));
    }
    return out;
}

int16_t at(const std::vector<uint8_t> &sound, size_t i)
{
    return static_cast<int16_t>(sound[2 * i] | (sound[2 * i + 1] << 8));
}

void test_pitch_and_length()
{
    auto sound = tone(440, 12000, 24000);
    VoicePitch pitch(120);
    sound.resize(pitch.raise(sound.data(), sound.size()));
    assert(std::abs(static_cast<int>(sound.size() / 2) - 20000) <= 2);  // 1 s becomes 1 / 1.2 s

    // Compare with a clean 528 Hz tone, two samples later because of the interpolation.
    double worst = 0;
    for (size_t i = 10; i < sound.size() / 2 - 10; i++) {
        const double expected = 12000 * std::sin(2 * 3.14159265358979 * 528 * (static_cast<double>(i) - 2 / 1.2) / 24000.0);
        worst = std::max(worst, std::fabs(expected - at(sound, i)));
    }
    std::printf("440 Hz at 120%%: largest error %.1f of 12000\n", worst);
    assert(worst < 40);
}

void test_pieces_join_without_a_click()
{
    const auto sound = tone(700, 9000, 9000);
    auto whole = sound;
    VoicePitch one(125);
    whole.resize(one.raise(whole.data(), whole.size()));

    VoicePitch many(125);
    std::vector<uint8_t> joined;
    for (size_t from = 0, size = 2; from < sound.size(); from += size, size = size * 3 % 1022 + 2) {
        size -= size % 2;
        std::vector<uint8_t> piece(sound.begin() + static_cast<long>(from),
                                   sound.begin() + static_cast<long>(std::min(from + size, sound.size())));
        piece.resize(many.raise(piece.data(), piece.size()));
        joined.insert(joined.end(), piece.begin(), piece.end());
    }
    assert(joined == whole);
}

void test_edges()
{
    auto sound = tone(440, 12000, 500);
    const auto before = sound;
    VoicePitch same(100);
    assert(same.raise(sound.data(), sound.size()) == before.size() && sound == before);

    // The loudest possible jumps must not wrap around into the opposite sign.
    std::vector<uint8_t> square;
    for (int i = 0; i < 4000; i++) {
        const int16_t v = i / 20 % 2 ? 32767 : -32768;
        square.push_back(static_cast<uint8_t>(v & 255));
        square.push_back(static_cast<uint8_t>((v >> 8) & 255));
    }
    VoicePitch high(140);
    square.resize(high.raise(square.data(), square.size()));
    int flips = 0;
    for (size_t i = 5; i < square.size() / 2; i++) {
        flips += (at(square, i) > 0) != (at(square, i - 1) > 0);
    }
    assert(std::abs(flips - 199) <= 2);

    VoicePitch pitch(120);
    uint8_t one[1] = {7};
    assert(pitch.raise(one, 1) == 0 && pitch.raise(nullptr, 0) == 0);
}

void test_runtime_set_percent()
{
    VoicePitch pitch(120);
    assert(pitch.percent() == 120);
    auto sound = tone(440, 10000, 12000);
    const auto orig = sound;
    pitch.set_percent(100);
    assert(pitch.percent() == 100);
    assert(pitch.raise(sound.data(), sound.size()) == orig.size() && sound == orig);

    pitch.set_percent(130);
    assert(pitch.percent() == 130);
    const size_t n = pitch.raise(sound.data(), sound.size());
    assert(std::abs(static_cast<int>(n / 2) - static_cast<int>(12000 / 1.3)) <= 3);
}

} // namespace

int main()
{
    test_pitch_and_length();
    test_pieces_join_without_a_click();
    test_edges();
    test_runtime_set_percent();
    std::printf("All voice pitch tests passed\n");
    return 0;
}
