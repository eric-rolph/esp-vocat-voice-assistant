// Procedural 24 kHz 16-bit mono PCM acoustic chimes for EchoEar (wake acknowledgement & timer ring).
// Header-only pure C++ with zero hardware dependencies so it is unit-tested under ASan/UBSan.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace esp_brookesia::agent::sound_chime {

struct Note {
    float freq_hz = 0.0F;
    uint32_t duration_ms = 0;
    float amp = 0.0F;
};

inline std::vector<uint8_t> render_notes_pcm24k(
    const Note *notes,
    size_t count,
    int pitch_percent = 100
)
{
    static constexpr double SAMPLE_RATE = 24000.0;
    static constexpr double TWO_PI = 6.28318530717958647692;
    const double scale = static_cast<double>(std::clamp(pitch_percent, 100, 200)) / 100.0;

    std::vector<uint8_t> out;
    if (!notes || count == 0) {
        return out;
    }

    size_t total_samples = 0;
    for (size_t i = 0; i < count; ++i) {
        total_samples += static_cast<size_t>(std::lround(notes[i].duration_ms * scale * 24.0));
    }
    out.reserve(total_samples * 2);

    const size_t env_samples = static_cast<size_t>(std::lround(12.0 * scale * 24.0));  // ~12 ms raised-cosine ramp
    double phase = 0.0;

    for (size_t i = 0; i < count; ++i) {
        const size_t n = static_cast<size_t>(std::lround(notes[i].duration_ms * scale * 24.0));
        if (n == 0) {
            continue;
        }
        const double freq = static_cast<double>(notes[i].freq_hz) / scale;
        const double dphase = TWO_PI * freq / SAMPLE_RATE;
        const double amp = static_cast<double>(std::clamp(notes[i].amp, 0.0F, 0.9F));
        const size_t fade = std::min(env_samples, n / 2);

        phase = 0.0;
        for (size_t s = 0; s < n; ++s) {
            double env = 1.0;
            if (fade > 0 && s < fade) {
                env = 0.5 * (1.0 - std::cos(3.14159265358979323846 * static_cast<double>(s) / static_cast<double>(fade)));
            } else if (fade > 0 && s >= n - fade) {
                const size_t rem = (n - 1) - s;
                env = 0.5 * (1.0 - std::cos(3.14159265358979323846 * static_cast<double>(rem) / static_cast<double>(fade)));
            }
            // Fundamental + subtle 2nd harmonic for a warm marimba/bell character.
            const double wave = (std::sin(phase) + 0.18 * std::sin(2.0 * phase)) / 1.18;
            const auto sample = static_cast<int16_t>(
                std::clamp(std::lround(wave * env * amp * 32767.0), -32768L, 32767L)
            );
            out.push_back(static_cast<uint8_t>(sample & 0xFF));
            out.push_back(static_cast<uint8_t>((sample >> 8) & 0xFF));
            phase += dphase;
        }
    }
    return out;
}

// Gentle ~155 ms rising fifth (C6 -> G6) played on wake; quiet enough for HW AEC to reject cleanly.
inline std::vector<uint8_t> wake_chime(int pitch_percent = 100)
{
    static constexpr Note NOTES[] = {
        {1046.5F, 65U, 0.18F},  // C6
        {1568.0F, 90U, 0.22F},  // G6
    };
    return render_notes_pcm24k(NOTES, 2, pitch_percent);
}

// Cheerful ~340 ms three-note arpeggio (C6 -> E6 -> G6) played when a countdown timer completes.
inline std::vector<uint8_t> timer_chime(int pitch_percent = 100)
{
    static constexpr Note NOTES[] = {
        {1046.5F, 90U, 0.26F},   // C6
        {1318.5F, 90U, 0.28F},   // E6
        {1568.0F, 160U, 0.32F},  // G6
    };
    return render_notes_pcm24k(NOTES, 3, pitch_percent);
}

// Crisp ~70 ms warm marimba pip (E6) played when confirming a saved memory or preference.
inline std::vector<uint8_t> confirm_chime(int pitch_percent = 100)
{
    static constexpr Note NOTES[] = {
        {1318.5F, 70U, 0.20F},  // E6
    };
    return render_notes_pcm24k(NOTES, 1, pitch_percent);
}

// Soft ~120 ms affectionate two-note chirp (G5 -> B5) played when gently petting Mango.
inline std::vector<uint8_t> pet_chime(int pitch_percent = 100)
{
    static constexpr Note NOTES[] = {
        {784.0F, 55U, 0.15F},  // G5
        {987.8F, 65U, 0.17F},  // B5
    };
    return render_notes_pcm24k(NOTES, 2, pitch_percent);
}

// Crisp ~90 ms gentle descending tone (B5 -> G5) played when cancelling a timer or tapping to interrupt.
inline std::vector<uint8_t> cancel_chime(int pitch_percent = 100)
{
    static constexpr Note NOTES[] = {
        {987.8F, 40U, 0.16F},  // B5
        {784.0F, 50U, 0.14F},  // G5
    };
    return render_notes_pcm24k(NOTES, 2, pitch_percent);
}

// Bright ~240 ms ascending heroic four-note fanfare (G5 -> C6 -> E6 -> G6) played when putting on a hero suit.
inline std::vector<uint8_t> hero_chime(int pitch_percent = 100)
{
    static constexpr Note NOTES[] = {
        {784.0F, 50U, 0.18F},   // G5
        {1046.5F, 55U, 0.21F},  // C6
        {1318.5F, 55U, 0.23F},  // E6
        {1568.0F, 80U, 0.26F},  // G6
    };
    return render_notes_pcm24k(NOTES, 4, pitch_percent);
}

} // namespace esp_brookesia::agent::sound_chime
