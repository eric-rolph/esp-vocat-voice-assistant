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

// Pentatonic spectrum chime mapped across custom costume colors (0=auto, 1..12=scale, 13=rainbow shimmer).
inline std::vector<uint8_t> color_chime(int color_idx, int pitch_percent = 100)
{
    if (color_idx == 13) {
        static constexpr Note RAINBOW_NOTES[] = {
            {1046.5F, 45U, 0.18F},  // C6
            {1568.0F, 45U, 0.20F},  // G6
            {2093.0F, 75U, 0.22F},  // C7
        };
        return render_notes_pcm24k(RAINBOW_NOTES, 3, pitch_percent);
    }
    if (color_idx <= 0 || color_idx > 12) {
        static constexpr Note AUTO_NOTE[] = {
            {1046.5F, 70U, 0.19F},  // C6
        };
        return render_notes_pcm24k(AUTO_NOTE, 1, pitch_percent);
    }
    static constexpr float PENTATONIC[12] = {
        523.3F,   // C5
        587.3F,   // D5
        659.3F,   // E5
        784.0F,   // G5
        880.0F,   // A5
        1046.5F,  // C6
        1174.7F,  // D6
        1318.5F,  // E6
        1568.0F,  // G6
        1760.0F,  // A6
        2093.0F,  // C7
        2349.3F,  // D7
    };
    const Note note{PENTATONIC[color_idx - 1], 75U, 0.20F};
    return render_notes_pcm24k(&note, 1, pitch_percent);
}

// Bright ~165 ms major triad (E6 -> G#6 -> B6) played when creating or running a custom tool.
inline std::vector<uint8_t> tool_chime(int pitch_percent = 100)
{
    static constexpr Note NOTES[] = {
        {1318.5F, 50U, 0.18F},  // E6
        {1661.2F, 50U, 0.20F},  // G#6
        {1975.5F, 65U, 0.22F},  // B6
    };
    return render_notes_pcm24k(NOTES, 3, pitch_percent);
}

// Soft ~250 ms descending lullaby (E6 -> C6 -> G5) played when Mango goes to sleep.
inline std::vector<uint8_t> sleep_chime(int pitch_percent = 100)
{
    static constexpr Note NOTES[] = {
        {1318.5F, 75U, 0.14F},  // E6
        {1046.5F, 80U, 0.12F},  // C6
        {784.0F, 95U, 0.10F},   // G5
    };
    return render_notes_pcm24k(NOTES, 3, pitch_percent);
}

// Playful ~190 ms 4-note wooden/marimba roll (G5 -> B5 -> D6 -> G6) played on dice/coin rolls.
inline std::vector<uint8_t> dice_chime(int pitch_percent = 100)
{
    static constexpr Note NOTES[] = {
        {784.0F, 35U, 0.16F},   // G5
        {987.8F, 35U, 0.18F},   // B5
        {1174.7F, 35U, 0.20F},  // D6
        {1568.0F, 85U, 0.24F},  // G6
    };
    return render_notes_pcm24k(NOTES, 4, pitch_percent);
}

// Hardware-seeded randomized clatter & landing chime for 3D polyhedral dice rolls.
// Upgrades the landing phrase to a bright golden fanfare on Nat 20 or a playful descending sigh on Nat 1.
inline std::vector<uint8_t> dice_tumble_chime(
    int sides,
    bool crit_high,
    bool crit_low,
    uint32_t seed,
    int pitch_percent = 100
)
{
    uint32_t s = seed | 1U;
    auto next = [&s]() -> uint32_t {
        s ^= s << 13;
        s ^= s >> 17;
        s ^= s << 5;
        return s;
    };
    // Subtle acoustic pitch shift: tiny coin/d4 clink higher, hefty d20/d100 resonate slightly lower.
    const float size_mul = (sides <= 2) ? 1.28F : (sides <= 6) ? 1.08F : (sides <= 12) ? 0.96F : 0.88F;
    static constexpr float WOOD_POOL[6] = {659.3F, 784.0F, 880.0F, 1046.5F, 1174.7F, 1318.5F};
    Note notes[9];
    size_t count = 0;
    const size_t clacks = 4U + static_cast<size_t>(next() % 2U);  // 4 or 5 random bounces
    for (size_t i = 0; i < clacks; ++i) {
        const float base = WOOD_POOL[next() % 6U] * size_mul;
        const float jitter = 0.94F + 0.12F * static_cast<float>(next() & 255U) / 255.0F;
        const uint32_t dur = 28U + (next() % 26U);  // 28..53 ms
        const float amp = 0.13F + 0.06F * static_cast<float>(i) / static_cast<float>(clacks);
        notes[count++] = Note{base * jitter, dur, amp};
    }
    if (crit_high) {
        notes[count++] = Note{1046.5F, 55U, 0.22F};  // C6
        notes[count++] = Note{1318.5F, 55U, 0.24F};  // E6
        notes[count++] = Note{1568.0F, 65U, 0.26F};  // G6
        notes[count++] = Note{2093.0F, 130U, 0.28F}; // C7 starburst
    } else if (crit_low) {
        notes[count++] = Note{587.3F, 70U, 0.18F};   // D5
        notes[count++] = Note{493.9F, 85U, 0.17F};   // B4
        notes[count++] = Note{392.0F, 140U, 0.16F};  // G4 sigh
    } else {
        notes[count++] = Note{1568.0F * size_mul, 80U, 0.22F};
    }
    return render_notes_pcm24k(notes, count, pitch_percent);
}

// Cozy procedural feline purr (26 Hz fundamental + soft harmonics, ~1.3 Hz inhale/exhale swell, gentle breath texture).
inline std::vector<uint8_t> purr_chime(int duration_ms = 680, int pitch_percent = 100)
{
    static constexpr double SAMPLE_RATE = 24000.0;
    static constexpr double TWO_PI = 6.28318530717958647692;
    const int clamped_ms = std::clamp(duration_ms, 180, 2000);
    const size_t n = static_cast<size_t>(clamped_ms * 24);
    const size_t fade = std::min<size_t>(25U * 24U, n / 3U);
    const double pitch_mul = 1.0 - 0.10 * (static_cast<double>(std::clamp(pitch_percent, 100, 140)) - 100.0) / 40.0;
    const double base_hz = 26.0 * pitch_mul;

    std::vector<uint8_t> out;
    out.reserve(n * 2);
    uint32_t rng = 0x7A3D91E5u;
    double smooth_noise = 0.0;
    for (size_t s = 0; s < n; ++s) {
        const double t = static_cast<double>(s) / SAMPLE_RATE;
        double env = 1.0;
        if (fade > 0 && s < fade) {
            env = 0.5 * (1.0 - std::cos(3.14159265358979323846 * static_cast<double>(s) / static_cast<double>(fade)));
        } else if (fade > 0 && s >= n - fade) {
            const size_t rem = (n - 1) - s;
            env = 0.5 * (1.0 - std::cos(3.14159265358979323846 * static_cast<double>(rem) / static_cast<double>(fade)));
        }
        // Inhale/exhale breathing modulation (~1.3 Hz cycle).
        const double swell = 0.62 + 0.38 * std::sin(TWO_PI * 1.32 * t);
        // Warm low purr motor harmonics (audible on a small 3W speaker via missing-fundamental harmonics).
        const double p = TWO_PI * base_hz * t;
        const double motor = (0.30 * std::sin(p) +
                              0.42 * std::sin(2.0 * p) +
                              0.32 * std::sin(3.0 * p) +
                              0.22 * std::sin(4.0 * p) +
                              0.14 * std::sin(5.0 * p) +
                              0.08 * std::sin(6.0 * p)) / 1.48;
        // Soft low-passed breath texture locked to the purr pulse.
        rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
        const double raw_n = (static_cast<double>(rng & 1023U) / 511.5) - 1.0;
        smooth_noise = smooth_noise * 0.90 + raw_n * 0.10;
        const double pulse = 0.5 + 0.5 * std::sin(p);
        const double wave = (motor * 0.85 + smooth_noise * pulse * 0.30) * env * swell * 0.22;
        const auto sample = static_cast<int16_t>(std::clamp(std::lround(wave * 32767.0), -32768L, 32767L));
        out.push_back(static_cast<uint8_t>(sample & 0xFF));
        out.push_back(static_cast<uint8_t>((sample >> 8) & 0xFF));
    }
    return out;
}

// Cute ~260 ms kitten sneeze (soft rising intake -> tiny puff -> giggle pip, click-free).
inline std::vector<uint8_t> sneeze_chime(int pitch_percent = 100)
{
    static constexpr double SAMPLE_RATE = 24000.0;
    const size_t n = 260U * 24U;
    const size_t puff_at = 95U * 24U;
    const size_t puff_end = 175U * 24U;
    const size_t fade = 10U * 24U;
    const double scale = static_cast<double>(std::clamp(pitch_percent, 100, 140)) / 100.0;
    std::vector<uint8_t> out;
    out.reserve(n * 2);
    uint32_t rng = 0x12AB34CDu;
    double lp = 0.0;
    double phase = 0.0;
    for (size_t s = 0; s < n; ++s) {
        double wave = 0.0;
        rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
        const double wn = (static_cast<double>(rng & 1023U) / 511.5) - 1.0;
        if (s < puff_at) {
            const double u = static_cast<double>(s) / static_cast<double>(puff_at);
            lp = lp * 0.85 + wn * 0.15;
            phase += 6.283185307179586 * (900.0 + 750.0 * u) * scale / SAMPLE_RATE;
            wave = (std::sin(phase) * 0.55 + lp * 0.45) * (u * u) * 0.14;
        } else if (s < puff_end) {
            const double u = static_cast<double>(s - puff_at) / static_cast<double>(puff_end - puff_at);
            lp = lp * 0.55 + wn * 0.45;
            const double burst = std::sin(3.141592653589793 * std::min(1.0, u * 1.15)) * (1.0 - 0.55 * u);
            phase += 6.283185307179586 * (1900.0 - 900.0 * u) * scale / SAMPLE_RATE;
            wave = (lp * 0.72 + std::sin(phase) * 0.28) * burst * 0.24;
        } else {
            const double u = static_cast<double>(s - puff_end) / static_cast<double>(n - puff_end);
            phase += 6.283185307179586 * (1280.0 + 380.0 * u) * scale / SAMPLE_RATE;
            const double e = std::sin(3.141592653589793 * u);
            wave = std::sin(phase) * e * 0.16;
        }
        if (s < fade) wave *= static_cast<double>(s) / static_cast<double>(fade);
        else if (s >= n - fade) wave *= static_cast<double>((n - 1) - s) / static_cast<double>(fade);
        const auto sample = static_cast<int16_t>(std::clamp(std::lround(wave * 32767.0), -32768L, 32767L));
        out.push_back(static_cast<uint8_t>(sample & 0xFF));
        out.push_back(static_cast<uint8_t>((sample >> 8) & 0xFF));
    }
    return out;
}

// Playful ~320 ms double-crunch + happy ascending chirp for treat tosses.
inline std::vector<uint8_t> chomp_chime(int pitch_percent = 100)
{
    static constexpr Note NOTES[] = {
        {523.3F, 45U, 0.20F},   // C5 crunch
        {392.0F, 35U, 0.14F},   // G4
        {587.3F, 45U, 0.21F},   // D5 crunch
        {440.0F, 30U, 0.13F},   // A4
        {987.8F, 70U, 0.20F},   // B5 yummy!
        {1318.5F, 95U, 0.23F},  // E6
    };
    return render_notes_pcm24k(NOTES, 6, pitch_percent);
}

// Musical 220 ms tone per Bezel Simon Says quadrant (0=TR, 1=BR, 2=BL, 3=TL).
inline std::vector<uint8_t> simon_tone_chime(int quad, int pitch_percent = 100)
{
    static constexpr float TONES[4] = { 659.3F, 880.0F, 1108.7F, 1318.5F };  // E5, A5, C#6, E6
    const int q = std::clamp(quad, 0, 3);
    const Note note{ TONES[q], 220U, 0.24F };
    return render_notes_pcm24k(&note, 1, pitch_percent);
}

inline std::vector<uint8_t> simon_win_chime(int pitch_percent = 100)
{
    static constexpr Note NOTES[] = {
        {880.0F, 65U, 0.20F},   // A5
        {1108.7F, 65U, 0.22F},  // C#6
        {1318.5F, 110U, 0.25F}, // E6
    };
    return render_notes_pcm24k(NOTES, 3, pitch_percent);
}

inline std::vector<uint8_t> simon_fail_chime(int pitch_percent = 100)
{
    static constexpr Note NOTES[] = {
        {493.9F, 120U, 0.19F},  // B4
        {369.9F, 220U, 0.17F},  // F#4 gentle sigh
    };
    return render_notes_pcm24k(NOTES, 2, pitch_percent);
}

inline std::vector<uint8_t> party_chime(int pitch_percent = 100)
{
    static constexpr Note NOTES[] = {
        {784.0F, 55U, 0.19F},   // G5
        {987.8F, 55U, 0.20F},   // B5
        {1174.7F, 55U, 0.22F},  // D6
        {1568.0F, 65U, 0.24F},  // G6
        {1975.5F, 115U, 0.26F}, // B6
    };
    return render_notes_pcm24k(NOTES, 5, pitch_percent);
}

} // namespace esp_brookesia::agent::sound_chime
