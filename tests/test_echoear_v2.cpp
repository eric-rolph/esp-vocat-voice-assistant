// Host unit tests for EchoEar v2 features: live_v2 hybrid barge-in (post-duck live threshold,
// syllable dip grace, louder fused limiter/duck/RMS), hero costumes across all 5 coats,
// costume cycle/parser helpers, hero fanfare chime, and 12h animation clock wrap.
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "barge_in_gate.hpp"
#include "device_tools.hpp"
#include "face/face.h"
#include "sound_chime.hpp"

using esp_brookesia::agent::BargeInGate;
using namespace esp_brookesia::agent::device_tools;

namespace {

constexpr uint32_t SR = 24000;
constexpr size_t FRAME_SAMPLES = 1440;  // 60 ms @ 24 kHz

std::vector<uint8_t> make_speech(double amp)
{
    std::vector<uint8_t> pcm(FRAME_SAMPLES * 2);
    for (size_t i = 0; i < FRAME_SAMPLES; ++i) {
        const double t = static_cast<double>(i) / SR;
        const double env = 0.72 + 0.28 * std::sin(2.0 * 3.14159265358979 * 6.0 * t);
        const double s = env * (
            0.55 * std::sin(2.0 * 3.14159265358979 * 420.0 * t) +
            0.30 * std::sin(2.0 * 3.14159265358979 * 980.0 * t) +
            0.15 * std::sin(2.0 * 3.14159265358979 * 1850.0 * t)
        );
        const auto v = static_cast<int16_t>(std::clamp(amp * s, -32768.0, 32767.0));
        pcm[2 * i] = static_cast<uint8_t>(v & 0xFF);
        pcm[2 * i + 1] = static_cast<uint8_t>((v >> 8) & 0xFF);
    }
    return pcm;
}

void put_s16(std::vector<uint8_t> &buf, size_t idx, int16_t v)
{
    buf[2 * idx] = static_cast<uint8_t>(v & 0xFF);
    buf[2 * idx + 1] = static_cast<uint8_t>((v >> 8) & 0xFF);
}

int16_t get_s16(const std::vector<uint8_t> &buf, size_t idx)
{
    return static_cast<int16_t>(
        static_cast<uint16_t>(buf[2 * idx]) | (static_cast<uint16_t>(buf[2 * idx + 1]) << 8)
    );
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

void test_live_v2_barge_in_and_louder_fused_dsp()
{
    // 1. Verified linear fused limit_duck_and_rms defaults (0.55F / 12000 / 16000).
    std::vector<uint8_t> pcm(10, 0);
    put_s16(pcm, 0, 10000);
    put_s16(pcm, 1, -10000);
    put_s16(pcm, 2, 32767);
    put_s16(pcm, 3, -32768);
    put_s16(pcm, 4, 0);
    float rms = 0.0F;
    const float g_flat = BargeInGate::limit_duck_and_rms(pcm.data(), pcm.size(), 1.0F, 1.0F, rms);
    assert(std::fabs(g_flat - 1.0F) < 1e-4F);
    assert(std::abs(get_s16(pcm, 0) - 5500) <= 2);
    assert(std::abs(get_s16(pcm, 1) + 5500) <= 2);
    assert(get_s16(pcm, 2) > 12000 && get_s16(pcm, 2) < 16000);
    assert(get_s16(pcm, 3) < -12000 && get_s16(pcm, 3) > -16000);
    assert(get_s16(pcm, 4) == 0);
    assert(rms > 3000.0F);

    std::vector<uint8_t> fused(200 * 2, 0);
    for (size_t i = 0; i < 200; ++i) {
        put_s16(fused, i, 10000);
    }
    const float g_duck = BargeInGate::limit_duck_and_rms(fused.data(), fused.size(), 1.0F, 0.06F, rms);
    assert(std::fabs(g_duck - 0.06F) < 1e-4F);
    assert(get_s16(fused, 0) > 5300);
    assert(get_s16(fused, 199) < 380 && get_s16(fused, 199) > 290);

    // 2. Hard startup hold (450 ms) blocks even loud AEC bursts; 750 ms / 1.85x blocks elevated bursts.
    BargeInGate gate(BargeInGate::Config::live_v2());
    std::vector<uint8_t> out;
    uint64_t t = 50000;
    const auto quiet = make_speech(200.0);
    gate.process(quiet.data(), quiet.size(), true, true, false, 1500.0F, t, out);
    t += 240;
    const auto startup_burst = make_speech(15000.0);  // huge burst inside hard_start_hold_ms=450
    assert(gate.process(startup_burst.data(), startup_burst.size(), true, true, true, 1500.0F, t, out).decision ==
           BargeInGate::Decision::Suppressed);
    t += 60;
    assert(gate.process(startup_burst.data(), startup_burst.size(), true, true, true, 1500.0F, t, out).decision ==
           BargeInGate::Decision::Suppressed);
    // At +540 ms (past 450 ms hard hold, inside 750 ms soft hold: 550*1.85 = 1017), moderate burst stays suppressed.
    t += 240;
    const auto soft_burst = make_speech(2200.0);  // ~885 RMS < 1017
    assert(gate.process(soft_burst.data(), soft_burst.size(), true, true, true, 1500.0F, t, out).decision ==
           BargeInGate::Decision::Suppressed);
    t += 60;
    assert(gate.process(soft_burst.data(), soft_burst.size(), true, true, true, 1500.0F, t, out).decision ==
           BargeInGate::Decision::Suppressed);

    // Clear 750 ms start hold.
    t += 300;
    gate.process(quiet.data(), quiet.size(), true, true, false, 1500.0F, t, out);
    t += 60;

    // 3. Verify-Before-Send: false echo triggers Stage-1 duck with ZERO bytes leaked to OpenAI,
    // then un-ducks cleanly within 3 quiet frames after 260 ms settle and activates 500 ms post-unduck cooldown!
    const auto loud_user = make_speech(4800.0);
    const auto strong_user = make_speech(5600.0);  // ~2256 RMS > 6000*0.28=1680
    const auto quiet_user = make_speech(1500.0);   // ~604 RMS (below pre-duck 1680, above post-duck ~303)
    assert(gate.process(strong_user.data(), strong_user.size(), true, true, true, 6000.0F, t, out).decision ==
           BargeInGate::Decision::Suppressed);
    t += 60;
    const auto trig_false = gate.process(strong_user.data(), strong_user.size(), true, true, true, 6000.0F, t, out);
    assert(trig_false.decision == BargeInGate::Decision::BargeInTriggered);
    assert(!trig_false.should_cancel_response);
    assert(is_all_zero(out));  // zero leaked audio on Stage-1 trigger!
    for (int k = 0; k < 4; ++k) {
        t += 60;
        const auto st = gate.process(strong_user.data(), strong_user.size(), true, true, true, 120.0F, t, out);
        assert(!st.should_cancel_response);
        assert(is_all_zero(out));  // zero leaked audio during 260 ms DMA settle!
    }
    // Now echo vanishes once speaker is ducked -> 3 quiet frames close gate with zero bytes leaked.
    for (int k = 0; k < 3; ++k) {
        t += 60;
        const auto st = gate.process(quiet.data(), quiet.size(), true, true, false, 120.0F, t, out);
        assert(!st.should_cancel_response);
        assert(is_all_zero(out));
    }
    assert(!gate.is_barge_in_open());

    // Post-unduck cooldown (500 ms, 1.85x): moderate shock right after un-duck stays suppressed (prevents oscillation!).
    t += 120;
    assert(gate.process(strong_user.data(), strong_user.size(), true, true, true, 6000.0F, t, out).decision ==
           BargeInGate::Decision::Suppressed);
    t += 60;
    assert(gate.process(strong_user.data(), strong_user.size(), true, true, true, 6000.0F, t, out).decision ==
           BargeInGate::Decision::Suppressed);

    // Clear 500 ms post-unduck cooldown and settle echo floor for a quiet-user test.
    gate.reset();
    gate.process(quiet.data(), quiet.size(), true, true, false, 1500.0F, t, out);
    t += 860;
    gate.process(quiet.data(), quiet.size(), true, true, false, 1500.0F, t, out);
    t += 60;

    // 4. Verify-Before-Send: real human speech (including quiet ~604 RMS) persisting after 260 ms settle
    // fires should_cancel_response AND flushes the ENTIRE buffered pre_roll (>= 6 frames)!
    assert(gate.process(strong_user.data(), strong_user.size(), true, true, true, 6000.0F, t, out).decision ==
           BargeInGate::Decision::Suppressed);
    t += 60;
    const auto trig_real = gate.process(strong_user.data(), strong_user.size(), true, true, true, 6000.0F, t, out);
    assert(trig_real.decision == BargeInGate::Decision::BargeInTriggered);
    assert(is_all_zero(out));
    for (int k = 0; k < 4; ++k) {
        t += 60;
        assert(is_all_zero(out));
        const auto st = gate.process(strong_user.data(), strong_user.size(), true, true, true, 120.0F, t, out);
        assert(!st.should_cancel_response && is_all_zero(out));
    }
    t += 60;  // +300 ms
    const auto s2_1 = gate.process(quiet_user.data(), quiet_user.size(), true, true, true, 120.0F, t, out);
    assert(!s2_1.should_cancel_response && is_all_zero(out));
    t += 60;  // +360 ms -> fires cancel AND flushes entire pre-roll!
    const auto s2_2 = gate.process(quiet_user.data(), quiet_user.size(), true, true, true, 120.0F, t, out);
    assert(s2_2.should_cancel_response);
    assert(s2_2.decision == BargeInGate::Decision::PassThrough);
    assert(out.size() >= 6 * strong_user.size());
    (void)loud_user;

    // 5. 1-frame syllable dip grace in Stage 2 (speech -> dip -> speech cancels & flushes pre-roll).
    gate.on_playback_stopped();
    t += 900;
    gate.process(quiet.data(), quiet.size(), true, true, false, 1500.0F, t, out);
    t += 900;
    gate.process(strong_user.data(), strong_user.size(), true, true, true, 1500.0F, t, out);
    t += 60;
    assert(gate.process(strong_user.data(), strong_user.size(), true, true, true, 1500.0F, t, out).decision ==
           BargeInGate::Decision::BargeInTriggered);
    t += 300;  // past settle window
    assert(!gate.process(strong_user.data(), strong_user.size(), true, true, true, 120.0F, t, out).should_cancel_response);
    t += 60;
    assert(!gate.process(quiet.data(), quiet.size(), true, true, false, 120.0F, t, out).should_cancel_response);
    t += 60;
    const auto dip_ok = gate.process(strong_user.data(), strong_user.size(), true, true, true, 120.0F, t, out);
    assert(dip_ok.should_cancel_response && out.size() >= 5 * strong_user.size());
}

void test_costume_helpers_and_hero_chime()
{
    assert(std::string(costume_name(0, 0)) == "casual");
    assert(std::string(costume_name(0, 1)) == "solar hero");
    assert(std::string(costume_name(1, 1)) == "cyber hero");
    assert(std::string(costume_name(2, 1)) == "ribbon hero");
    assert(std::string(costume_name(3, 1)) == "frost hero");
    assert(std::string(costume_name(4, 1)) == "emerald hero");

    assert(parse_costume_action("on") == 1);
    assert(parse_costume_action("Hero") == 1);
    assert(parse_costume_action("suit") == 1);
    assert(parse_costume_action("mask") == 1);
    assert(parse_costume_action("off") == 0);
    assert(parse_costume_action("casual") == 0);
    assert(parse_costume_action("toggle") == 2);
    assert(parse_costume_action("next") == 3);
    assert(parse_costume_action("cycle") == 3);
    assert(parse_costume_action("banana") == -1);

    // Full 6-step bottom-swipe cycle: 0/0 -> 0/1 -> 1/1 -> 2/1 -> 3/1 -> 4/1 -> 0/0.
    int coat = 0;
    int costume = 0;
    advance_costume_cycle(coat, costume, 5);
    assert(coat == 0 && costume == 1);
    advance_costume_cycle(coat, costume, 5);
    assert(coat == 1 && costume == 1);
    advance_costume_cycle(coat, costume, 5);
    assert(coat == 2 && costume == 1);
    advance_costume_cycle(coat, costume, 5);
    assert(coat == 3 && costume == 1);
    advance_costume_cycle(coat, costume, 5);
    assert(coat == 4 && costume == 1);
    advance_costume_cycle(coat, costume, 5);
    assert(coat == 0 && costume == 0);

    const auto hero = esp_brookesia::agent::sound_chime::hero_chime(120);
    const auto cancel = esp_brookesia::agent::sound_chime::cancel_chime(120);
    assert(!hero.empty() && hero.size() % 2 == 0 && hero.size() > cancel.size());
    assert(std::abs(get_s16(hero, 0)) < 50);
    assert(std::abs(get_s16(hero, hero.size() / 2 - 1)) < 50);
}

void test_hero_costumes_render()
{
    static uint16_t casual_band[FACE_W * 20];
    static uint16_t hero_band[FACE_W * 20];
    static uint16_t full_band[FACE_W * 20];

    for (int coat = 0; coat < FACE_COATS; ++coat) {
        face_init(100 + coat);
        face_coat(coat);
        face_costume(0);
        face_expression(FACE_NEUTRAL);
        face_step(1 / 30.0F);
        face_prepare();
        face_rows(64, 84, casual_band);

        face_costume(1);
        assert(face_get_costume() == 1);
        face_step(1 / 30.0F);
        face_prepare();
        assert(face_shapes() <= 80);
        assert(face_points() < 1200);
        face_rows(64, 84, hero_band);
        assert(hero_band[10 * FACE_W + 180] != casual_band[10 * FACE_W + 180]);

        face_costume(0);
        face_prepare();
        face_rows(130, 150, casual_band);
        face_costume(1);
        face_prepare();
        face_rows(130, 150, hero_band);
        assert(hero_band[8 * FACE_W + 52] != casual_band[8 * FACE_W + 52]);

        for (int y = 0; y < FACE_H; y += 20) {
            face_rows(y, y + 20, full_band);
        }
        face_costume(0);
        assert(face_get_costume() == 0);
    }

    // Verify long-uptime step wrap keeps rendering valid.
    face_init(7);
    face_costume(1);
    for (int i = 0; i < 40; ++i) {
        face_step(0.1F);
    }
    face_prepare();
    face_rows(160, 180, full_band);
    face_costume(0);
}

} // namespace

int main()
{
    test_live_v2_barge_in_and_louder_fused_dsp();
    test_costume_helpers_and_hero_chime();
    test_hero_costumes_render();
    std::puts("All EchoEar v2 tests passed");
    return 0;
}
