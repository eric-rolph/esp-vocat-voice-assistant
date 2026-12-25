// Host unit tests for BargeInGate: verifies echo/noise suppression during playback,
// responsive human barge-in with first-syllable pre-roll preservation, and transparent listening.
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

#include "barge_in_gate.hpp"

namespace {

using esp_brookesia::agent::BargeInGate;

constexpr double PI = 3.14159265358979323846;
constexpr size_t FRAME_SAMPLES = 1440;  // 60 ms at 24 kHz

std::vector<uint8_t> make_sine(double hz, double amp, size_t samples = FRAME_SAMPLES, double phase0 = 0.0)
{
    std::vector<uint8_t> out(samples * 2);
    for (size_t i = 0; i < samples; ++i) {
        const auto v = static_cast<int16_t>(std::lround(amp * std::sin(phase0 + 2.0 * PI * hz * static_cast<double>(i) / 24000.0)));
        out[2 * i] = static_cast<uint8_t>(v & 0xFF);
        out[2 * i + 1] = static_cast<uint8_t>((v >> 8) & 0xFF);
    }
    return out;
}

// Synthetic speech-like complex waveform (fundamental + formants).
std::vector<uint8_t> make_speech(double amp, size_t samples = FRAME_SAMPLES)
{
    std::vector<uint8_t> out(samples * 2);
    for (size_t i = 0; i < samples; ++i) {
        const double t = static_cast<double>(i) / 24000.0;
        const double sig = 0.50 * std::sin(2.0 * PI * 240.0 * t)
                         + 0.35 * std::sin(2.0 * PI * 720.0 * t)
                         + 0.25 * std::sin(2.0 * PI * 1450.0 * t);
        const auto v = static_cast<int16_t>(std::clamp(std::lround(amp * sig), -32768L, 32767L));
        out[2 * i] = static_cast<uint8_t>(v & 0xFF);
        out[2 * i + 1] = static_cast<uint8_t>((v >> 8) & 0xFF);
    }
    return out;
}

// Sharp 10 ms mechanical click/knock inside a 60 ms silent frame.
std::vector<uint8_t> make_click(double amp)
{
    std::vector<uint8_t> out(FRAME_SAMPLES * 2, 0);
    for (size_t i = 100; i < 340; ++i) {  // 10 ms burst inside first subframe
        const double env = std::sin(PI * static_cast<double>(i - 100) / 240.0);
        const auto v = static_cast<int16_t>(std::lround(amp * env * std::sin(2.0 * PI * 900.0 * static_cast<double>(i) / 24000.0)));
        out[2 * i] = static_cast<uint8_t>(v & 0xFF);
        out[2 * i + 1] = static_cast<uint8_t>((v >> 8) & 0xFF);
    }
    return out;
}

bool is_all_zero(const std::vector<uint8_t> &buf)
{
    for (uint8_t b : buf) {
        if (b != 0) {
            return false;
        }
    }
    return true;
}

double pcm_rms(const std::vector<uint8_t> &buf)
{
    if (buf.size() < 2) {
        return 0.0;
    }
    double e = 0.0;
    const size_t n = buf.size() / 2;
    for (size_t i = 0; i < n; ++i) {
        const auto v = static_cast<double>(static_cast<int16_t>(
            static_cast<uint16_t>(buf[2 * i]) | (static_cast<uint16_t>(buf[2 * i + 1]) << 8)
        ));
        e += v * v;
    }
    return std::sqrt(e / static_cast<double>(n));
}

void test_listening_passes_through_and_strips_dc_rumble()
{
    BargeInGate gate;
    std::vector<uint8_t> out;

    // Normal human speech while listening passes through immediately with strong RMS.
    const auto voice = make_speech(4000.0);
    const auto st = gate.process(voice.data(), voice.size(), false, true, true, 0.0F, 1000, out);
    assert(st.decision == BargeInGate::Decision::PassThrough);
    assert(!st.in_playback);
    assert(out.size() == voice.size());
    assert(pcm_rms(out) > 1500.0);

    // Pure 25 Hz desk rumble is heavily attenuated by the 120 Hz HPF.
    const auto rumble = make_sine(25.0, 10000.0);
    for (int k = 0; k < 4; ++k) {
        gate.process(rumble.data(), rumble.size(), false, false, false, 0.0F, 1100 + k * 60, out);
    }
    assert(pcm_rms(out) < 3500.0);
}

void test_playback_suppresses_echo_clicks_and_thumps()
{
    BargeInGate gate;
    std::vector<uint8_t> out;
    uint64_t t = 5000;

    // 1. Steady residual echo (~400 RMS) during loud speaker playback -> always suppressed.
    const auto echo = make_speech(750.0);  // ~400 RMS
    for (int k = 0; k < 20; ++k, t += 60) {
        const auto st = gate.process(echo.data(), echo.size(), true, true, true, 8000.0F, t, out);
        assert(st.decision == BargeInGate::Decision::Suppressed);
        assert(out.size() == echo.size() && is_all_zero(out));
    }

    // 2. Sharp mechanical click (even very loud!) -> rejected by subframe continuity & duration.
    const auto click = make_click(14000.0);
    for (int k = 0; k < 4; ++k, t += 60) {
        const auto st = gate.process(click.data(), click.size(), true, true, true, 6000.0F, t, out);
        assert(st.decision == BargeInGate::Decision::Suppressed);
        assert(is_all_zero(out));
    }

    // 3. Low-frequency chassis thump (40 Hz, very loud) -> rejected by HPF ratio & ZCR.
    const auto thump = make_sine(40.0, 15000.0);
    for (int k = 0; k < 6; ++k, t += 60) {
        const auto st = gate.process(thump.data(), thump.size(), true, true, true, 6000.0F, t, out);
        assert(st.decision == BargeInGate::Decision::Suppressed);
        assert(is_all_zero(out));
    }

    // 4a. Brief 1-frame (60 ms) echo syllable burst with VAD -> does NOT confirm (< 2 frames).
    const auto burst = make_speech(7000.0);
    {
        const auto st = gate.process(burst.data(), burst.size(), true, true, true, 6000.0F, t, out);
        assert(st.decision == BargeInGate::Decision::Suppressed);
        assert(is_all_zero(out));
        t += 60;
    }
    assert(gate.process(echo.data(), echo.size(), true, true, true, 6000.0F, t, out).decision == BargeInGate::Decision::Suppressed);
    t += 60;

    // 4b. Brief 3-frame (180 ms) burst without VAD -> does NOT confirm (< 4 frames).
    for (int k = 0; k < 3; ++k, t += 60) {
        const auto st = gate.process(burst.data(), burst.size(), true, true, false, 6000.0F, t, out);
        assert(st.decision == BargeInGate::Decision::Suppressed);
        assert(is_all_zero(out));
    }
    // 5. Delayed peak speaker envelope holds threshold high for 600 ms after a loud speaker syllable.
    const auto delayed_echo = make_speech(3200.0);  // ~1400 RMS (above min_barge_in_rms=650, below 8000*0.24=1920)
    assert(gate.process(echo.data(), echo.size(), true, true, true, 8000.0F, t, out).decision == BargeInGate::Decision::Suppressed);
    t += 60;
    for (int k = 0; k < 8; ++k, t += 60) {
        const auto st = gate.process(delayed_echo.data(), delayed_echo.size(), true, true, true, 200.0F, t, out);
        assert(st.peak_speaker_rms >= 8000.0F);
        assert(st.threshold >= 1850.0F);
        assert(st.decision == BargeInGate::Decision::Suppressed);
    }
    // Followed by quiet echo -> counter resets cleanly.
    const auto reset_st = gate.process(echo.data(), echo.size(), true, true, true, 6000.0F, t, out);
    assert(reset_st.decision == BargeInGate::Decision::Suppressed);
    assert(!gate.is_barge_in_open());
}

void test_sustained_human_barge_in_flushes_preroll()
{
    BargeInGate gate;
    std::vector<uint8_t> out;
    uint64_t t = 10000;

    // Warm up playback past the 700 ms start hold window with low residual echo.
    const auto echo = make_speech(400.0);
    for (int k = 0; k < 13; ++k, t += 60) {
        const auto st = gate.process(echo.data(), echo.size(), true, true, false, 7000.0F, t, out);
        assert(st.decision == BargeInGate::Decision::Suppressed);
    }

    // Now a human starts speaking over the assistant (strong speech ~2200 RMS > 7000*0.24=1680).
    const auto user = make_speech(5000.0);
    // Frame 1 buffers silently while confirming.
    assert(gate.process(user.data(), user.size(), true, true, true, 7000.0F, t, out).decision == BargeInGate::Decision::Suppressed);
    t += 60;

    // Frame 2 (120 ms post-VAD) confirms barge-in and flushes lead-in + 2 speech frames (3 frames total!).
    const auto trig = gate.process(user.data(), user.size(), true, true, true, 7000.0F, t, out);
    assert(trig.decision == BargeInGate::Decision::BargeInTriggered);
    assert(gate.is_barge_in_open());
    assert(out.size() == 3 * user.size());
    assert(pcm_rms(out) > 1500.0);

    // Subsequent frame streams immediately as PassThrough.
    t += 60;
    const auto cont = gate.process(user.data(), user.size(), true, true, true, 7000.0F, t, out);
    assert(cont.decision == BargeInGate::Decision::PassThrough);
    assert(out.size() == user.size());

    // When server VAD confirms and playback stops, gate returns cleanly to listening mode.
    gate.on_playback_stopped();
    t += 60;
    const auto listen = gate.process(user.data(), user.size(), false, true, true, 0.0F, t, out);
    assert(listen.decision == BargeInGate::Decision::PassThrough);
    assert(!listen.in_playback);
}

void test_playback_tail_protects_reverb_then_reopens()
{
    BargeInGate gate;
    std::vector<uint8_t> out;

    const auto echo = make_speech(700.0);
    // Speaking at t=20000
    assert(gate.process(echo.data(), echo.size(), true, true, false, 6000.0F, 20000, out).decision == BargeInGate::Decision::Suppressed);
    // 180 ms after playback ended -> still inside 360 ms reverb tail, suppressed!
    const auto tail = gate.process(echo.data(), echo.size(), false, true, false, 0.0F, 20180, out);
    assert(tail.in_playback && tail.decision == BargeInGate::Decision::Suppressed);
    // 400 ms after playback ended -> back in transparent listening mode!
    const auto after = gate.process(echo.data(), echo.size(), false, true, false, 0.0F, 20400, out);
    assert(!after.in_playback && after.decision == BargeInGate::Decision::PassThrough);
}

void test_negative_vad_requires_stronger_sustained_speech()
{
    BargeInGate gate;
    std::vector<uint8_t> out;
    uint64_t t = 30000;

    const auto echo = make_speech(300.0);
    for (int k = 0; k < 13; ++k, t += 60) {
        gate.process(echo.data(), echo.size(), true, true, false, 5000.0F, t, out);
    }

    // Moderate noise (~1100 RMS) when AFE VAD says silence -> stays suppressed even after 4 frames (< 5000*0.24*1.25=1500).
    const auto moderate = make_speech(2500.0);
    for (int k = 0; k < 4; ++k, t += 60) {
        const auto st = gate.process(moderate.data(), moderate.size(), true, true, false, 5000.0F, t, out);
        assert(st.decision == BargeInGate::Decision::Suppressed);
    }

    // Very strong sustained speech (>1.25x threshold = 1500 RMS for 4 frames) can still override if VAD misses it.
    const auto loud = make_speech(5500.0);
    BargeInGate::Decision last = BargeInGate::Decision::Suppressed;
    for (int k = 0; k < 4; ++k, t += 60) {
        last = gate.process(loud.data(), loud.size(), true, true, false, 5000.0F, t, out).decision;
    }
    assert(last == BargeInGate::Decision::BargeInTriggered);
}

void test_clipping_spike_does_not_poison_echo_floor()
{
    BargeInGate gate;
    std::vector<uint8_t> out;
    uint64_t t = 40000;

    // Warm up playback past start hold.
    const auto echo = make_speech(400.0);
    for (int k = 0; k < 13; ++k, t += 60) {
        gate.process(echo.data(), echo.size(), true, true, false, 4000.0F, t, out);
    }

    // Massive 17,000 RMS low-freq clipping/spike bursts (non-candidates) must not poison echo_floor_.
    const auto spike = make_sine(40.0, 24000.0);  // ~17000 RMS
    for (int k = 0; k < 10; ++k, t += 60) {
        assert(gate.process(spike.data(), spike.size(), true, true, false, 4000.0F, t, out).decision == BargeInGate::Decision::Suppressed);
    }
    assert(gate.echo_floor() <= 450.0F);

    // Subsequent sustained human speech still triggers cleanly on frame 2.
    const auto user = make_speech(4500.0);
    assert(gate.process(user.data(), user.size(), true, true, true, 4000.0F, t, out).decision == BargeInGate::Decision::Suppressed);
    t += 60;
    const auto trig = gate.process(user.data(), user.size(), true, true, true, 4000.0F, t, out);
    assert(trig.decision == BargeInGate::Decision::BargeInTriggered);
    assert(trig.confirm_frames == 2);
    assert(out.size() == 3 * user.size());
}

void test_limit_playback_for_aec()
{
    // Helper to encode/decode int16 little-endian samples.
    auto put_s16 = [](std::vector<uint8_t> &buf, size_t idx, int16_t v) {
        buf[2 * idx] = static_cast<uint8_t>(v & 0xFF);
        buf[2 * idx + 1] = static_cast<uint8_t>((v >> 8) & 0xFF);
    };
    auto get_s16 = [](const std::vector<uint8_t> &buf, size_t idx) -> int16_t {
        return static_cast<int16_t>(
            static_cast<uint16_t>(buf[2 * idx]) | (static_cast<uint16_t>(buf[2 * idx + 1]) << 8)
        );
    };

    // Null / empty / odd-length safety.
    BargeInGate::limit_playback_for_aec(nullptr, 10);
    std::vector<uint8_t> one = {0x42};
    BargeInGate::limit_playback_for_aec(one.data(), one.size());
    assert(one[0] == 0x42);

    // Linear region (10000 * 0.55 = 5500), negative mirror, and full-scale soft limiting (< 16000).
    std::vector<uint8_t> pcm(10, 0);
    put_s16(pcm, 0, 10000);
    put_s16(pcm, 1, -10000);
    put_s16(pcm, 2, 32767);
    put_s16(pcm, 3, -32768);
    put_s16(pcm, 4, 0);
    BargeInGate::limit_playback_for_aec(pcm.data(), pcm.size());

    assert(std::abs(get_s16(pcm, 0) - 5500) <= 2);
    assert(std::abs(get_s16(pcm, 1) + 5500) <= 2);
    assert(get_s16(pcm, 2) > 12000 && get_s16(pcm, 2) < 16000);
    assert(get_s16(pcm, 3) < -12000 && get_s16(pcm, 3) > -16000);
    assert(get_s16(pcm, 4) == 0);
}

void test_duck_playback_smooth()
{
    assert(std::fabs(BargeInGate::duck_playback_smooth(nullptr, 10, 1.0F, 0.18F) - 0.18F) < 1e-4F);
    std::vector<uint8_t> pcm(200 * 2, 0);
    for (size_t i = 0; i < 200; ++i) {
        const int16_t v = 10000;
        pcm[2 * i] = static_cast<uint8_t>(v & 0xFF);
        pcm[2 * i + 1] = static_cast<uint8_t>((v >> 8) & 0xFF);
    }
    const float g1 = BargeInGate::duck_playback_smooth(pcm.data(), pcm.size(), 1.0F, 0.18F);
    assert(std::fabs(g1 - 0.18F) < 1e-4F);
    auto read_s16 = [](const std::vector<uint8_t> &buf, size_t idx) -> int16_t {
        return static_cast<int16_t>(
            static_cast<uint16_t>(buf[2 * idx]) | (static_cast<uint16_t>(buf[2 * idx + 1]) << 8)
        );
    };
    assert(read_s16(pcm, 0) > 9900);   // starts smoothly near full level
    assert(read_s16(pcm, 199) < 1900 && read_s16(pcm, 199) > 1700);  // ends smoothly at 0.18x

    // Ramp back up cleanly.
    const float g2 = BargeInGate::duck_playback_smooth(pcm.data(), pcm.size(), 0.18F, 1.0F);
    assert(std::fabs(g2 - 1.0F) < 1e-4F);
}

void test_startup_hold_and_post_duck_cancel_verification()
{
    BargeInGate gate;
    std::vector<uint8_t> out;
    uint64_t t = 50000;

    // Startup AEC burst at t=+420 ms (rms ~900 < 650*1.65=1072) is cleanly suppressed.
    const auto quiet = make_speech(200.0);
    gate.process(quiet.data(), quiet.size(), true, true, false, 1500.0F, t, out);
    t += 420;
    const auto startup_burst = make_speech(2050.0);  // ~900 RMS
    assert(gate.process(startup_burst.data(), startup_burst.size(), true, true, true, 1500.0F, t, out).decision == BargeInGate::Decision::Suppressed);
    t += 60;
    assert(gate.process(startup_burst.data(), startup_burst.size(), true, true, true, 1500.0F, t, out).decision == BargeInGate::Decision::Suppressed);

    // Clear 700 ms start hold window cleanly.
    t += 300;
    gate.process(quiet.data(), quiet.size(), true, true, false, 1500.0F, t, out);
    t += 60;

    // Case 1: Stage-1 opens on a brief noise burst, then echo vanishes after -22 dB duck -> NO cancel!
    const auto user = make_speech(4000.0);  // ~1760 RMS, zcr >= 0.030
    assert(gate.process(user.data(), user.size(), true, true, true, 1500.0F, t, out).decision == BargeInGate::Decision::Suppressed);
    t += 60;
    const auto trig1 = gate.process(user.data(), user.size(), true, true, true, 1500.0F, t, out);
    assert(trig1.decision == BargeInGate::Decision::BargeInTriggered);
    assert(!trig1.should_cancel_response);
    t += 60;
    for (int k = 0; k < 12; ++k, t += 60) {
        const auto tail = gate.process(quiet.data(), quiet.size(), true, true, false, 200.0F, t, out);
        assert(!tail.should_cancel_response);
    }
    assert(!gate.is_barge_in_open());

    // Case 2: Real human speech persists post-duck -> should_cancel_response fires ONCE on frame 3.
    assert(gate.process(user.data(), user.size(), true, true, true, 1500.0F, t, out).decision == BargeInGate::Decision::Suppressed);
    t += 60;
    const auto trig2 = gate.process(user.data(), user.size(), true, true, true, 1500.0F, t, out);
    assert(trig2.decision == BargeInGate::Decision::BargeInTriggered);
    assert(!trig2.should_cancel_response);
    t += 60;
    assert(!gate.process(user.data(), user.size(), true, true, true, 1500.0F, t, out).should_cancel_response);
    t += 60;
    assert(!gate.process(user.data(), user.size(), true, true, true, 1500.0F, t, out).should_cancel_response);
    t += 60;
    assert(gate.process(user.data(), user.size(), true, true, true, 1500.0F, t, out).should_cancel_response);
    t += 60;
    assert(!gate.process(user.data(), user.size(), true, true, true, 1500.0F, t, out).should_cancel_response);
}

} // namespace

int main()
{
    test_listening_passes_through_and_strips_dc_rumble();
    test_playback_suppresses_echo_clicks_and_thumps();
    test_sustained_human_barge_in_flushes_preroll();
    test_playback_tail_protects_reverb_then_reopens();
    test_negative_vad_requires_stronger_sustained_speech();
    test_clipping_spike_does_not_poison_echo_floor();
    test_limit_playback_for_aec();
    test_duck_playback_smooth();
    test_startup_hold_and_post_duck_cancel_verification();
    std::puts("All barge-in gate tests passed");
    return 0;
}
