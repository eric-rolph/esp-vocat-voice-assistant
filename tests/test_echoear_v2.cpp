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

    // 2. Hard startup hold (650 ms) blocks even loud AEC bursts; 900 ms / 1.90x blocks elevated bursts.
    BargeInGate gate(BargeInGate::Config::live_v2());
    std::vector<uint8_t> out;
    uint64_t t = 50000;
    const auto quiet = make_speech(200.0);
    gate.process(quiet.data(), quiet.size(), true, true, false, 1500.0F, t, out);
    t += 480;
    const auto startup_burst = make_speech(15000.0);  // huge burst inside hard_start_hold_ms=650
    for (int k = 0; k < 3; ++k) {
        assert(gate.process(startup_burst.data(), startup_burst.size(), true, true, true, 1500.0F, t, out).decision ==
               BargeInGate::Decision::Suppressed);
        t += 60;
    }
    // At +720 ms (past 650 ms hard hold, inside 900 ms soft hold: 600*1.90 = 1140), moderate burst stays suppressed.
    t += 60;
    const auto soft_burst = make_speech(2500.0);  // ~1007 RMS < 1140
    for (int k = 0; k < 3; ++k) {
        assert(gate.process(soft_burst.data(), soft_burst.size(), true, true, true, 1500.0F, t, out).decision ==
               BargeInGate::Decision::Suppressed);
        t += 60;
    }

    // Clear 900 ms start hold.
    gate.reset();
    gate.process(quiet.data(), quiet.size(), true, true, false, 1500.0F, t, out);
    t += 960;
    gate.process(quiet.data(), quiet.size(), true, true, false, 1500.0F, t, out);
    t += 60;

    // 2b. HF rattle (>3.5 kHz) is rejected by core-voice LF ratio (min_lf_energy_ratio=0.20).
    std::vector<uint8_t> hf_rattle(FRAME_SAMPLES * 2);
    for (size_t i = 0; i < FRAME_SAMPLES; ++i) {
        const auto v = static_cast<int16_t>(6000.0 * std::sin(2.0 * 3.14159265358979 * 3600.0 * i / SR));
        hf_rattle[2 * i] = static_cast<uint8_t>(v & 0xFF);
        hf_rattle[2 * i + 1] = static_cast<uint8_t>((v >> 8) & 0xFF);
    }
    for (int k = 0; k < 5; ++k, t += 60) {
        const auto st = gate.process(hf_rattle.data(), hf_rattle.size(), true, true, true, 1500.0F, t, out);
        assert(st.lf_ratio < 0.20F);
        assert(st.decision == BargeInGate::Decision::Suppressed);
    }

    // 3. Dual-regime + Verify-Before-Send: when speaker is loud (6000 > 1200), Stage-1 requires 3 frames (180 ms)!
    // False echo triggers probe-duck with ZERO bytes leaked, un-ducks in 3 quiet frames, sets 550 ms cooldown.
    const auto strong_user = make_speech(5600.0);  // ~2256 RMS > 6000*0.32=1920
    const auto quiet_user = make_speech(1500.0);   // ~604 RMS (below pre-duck 1920, above post-duck ~330)
    assert(gate.process(strong_user.data(), strong_user.size(), true, true, true, 6000.0F, t, out).decision ==
           BargeInGate::Decision::Suppressed);
    t += 60;
    assert(gate.process(strong_user.data(), strong_user.size(), true, true, true, 6000.0F, t, out).decision ==
           BargeInGate::Decision::Suppressed);  // 2nd frame still suppressed while loud!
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
    // Echo vanishes once speaker is ducked -> 3 quiet frames close gate with zero bytes leaked.
    for (int k = 0; k < 3; ++k) {
        t += 60;
        const auto st = gate.process(quiet.data(), quiet.size(), true, true, false, 120.0F, t, out);
        assert(!st.should_cancel_response);
        assert(is_all_zero(out));
    }
    assert(!gate.is_barge_in_open());

    // Post-unduck cooldown (550 ms, 1.90x): shock right after un-duck stays suppressed (prevents oscillation!).
    t += 120;
    for (int k = 0; k < 3; ++k, t += 60) {
        assert(gate.process(strong_user.data(), strong_user.size(), true, true, true, 6000.0F, t, out).decision ==
               BargeInGate::Decision::Suppressed);
    }

    // Clear cooldown and settle echo floor for quiet-user tests.
    gate.reset();
    gate.process(quiet.data(), quiet.size(), true, true, false, 800.0F, t, out);
    t += 960;
    gate.process(quiet.data(), quiet.size(), true, true, false, 800.0F, t, out);
    t += 60;

    // 3b. During a speaker pause/quiet interval (spk=800 <= 1200), gentler speech (~523 RMS) triggers in 2 frames!
    const auto gentle_pause_user = make_speech(1300.0);  // ~523 RMS (> quiet_barge_in_rms=480, < 600)
    assert(gate.process(gentle_pause_user.data(), gentle_pause_user.size(), true, true, true, 800.0F, t, out).decision ==
           BargeInGate::Decision::Suppressed);
    t += 60;
    assert(gate.process(gentle_pause_user.data(), gentle_pause_user.size(), true, true, true, 800.0F, t, out).decision ==
           BargeInGate::Decision::BargeInTriggered);

    // 4. Verify-Before-Send: real human speech (including quiet ~604 RMS) persisting after 260 ms settle
    // fires should_cancel_response AND flushes the ENTIRE buffered pre_roll (>= 7 frames)!
    gate.reset();
    gate.process(quiet.data(), quiet.size(), true, true, false, 6000.0F, t, out);
    t += 960;
    gate.process(quiet.data(), quiet.size(), true, true, false, 6000.0F, t, out);
    t += 60;
    assert(gate.process(strong_user.data(), strong_user.size(), true, true, true, 6000.0F, t, out).decision ==
           BargeInGate::Decision::Suppressed);
    t += 60;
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
    assert(out.size() >= 7 * strong_user.size());

    // 5. 1-frame syllable dip grace in Stage 2 (speech -> dip -> speech cancels & flushes pre-roll).
    gate.on_playback_stopped();
    t += 960;
    gate.process(quiet.data(), quiet.size(), true, true, false, 1500.0F, t, out);
    t += 960;
    gate.process(strong_user.data(), strong_user.size(), true, true, true, 1500.0F, t, out);
    t += 60;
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

    // 6. Extended 480 ms playback tail covers I2S DMA drain after playback ends.
    gate.on_playback_stopped();
    gate.process(quiet.data(), quiet.size(), true, true, false, 2000.0F, t, out);
    assert(gate.process(quiet.data(), quiet.size(), false, true, false, 0.0F, t + 420, out).in_playback);
    assert(!gate.process(quiet.data(), quiet.size(), false, true, false, 0.0F, t + 500, out).in_playback);
}

void test_costume_helpers_and_hero_chime()
{
    assert(std::string(costume_name(0, 0)) == "casual");
    assert(std::string(costume_name(0, 1)) == "solar hero");
    assert(std::string(costume_name(1, 1)) == "cyber hero");
    assert(std::string(costume_name(2, 1)) == "ribbon hero");
    assert(std::string(costume_name(3, 1)) == "frost hero");
    assert(std::string(costume_name(4, 1)) == "emerald hero");
    assert(std::string(costume_name(5, 1)) == "prism hero");
    assert(std::string(coat_name(5)) == "rainbow");
    assert(parse_coat_name("rainbow") == -1);          // legacy default preserved for locked test
    assert(parse_coat_name("rainbow", true) == 5);
    assert(parse_coat_name("Spectrum", true) == 5);

    // Spectrum custom costume color names, aliases & wrap-around stepping.
    assert(std::string(costume_color_name(0)) == "auto");
    assert(std::string(costume_color_name(1)) == "red");
    assert(std::string(costume_color_name(9)) == "purple");
    assert(std::string(costume_color_name(13)) == "rainbow");
    assert(parse_costume_color("crimson") == 1);
    assert(parse_costume_color("Gold") == 3);
    assert(parse_costume_color("aqua") == 6);
    assert(parse_costume_color("violet") == 9);
    assert(parse_costume_color("obsidian") == 12);
    assert(parse_costume_color("prism") == 13);
    assert(parse_costume_color("nonsense") == -1);
    assert(step_costume_color(0, -1, 14) == 13);
    assert(step_costume_color(13, 1, 14) == 0);
    assert(step_costume_color(5, 1, 14) == 6);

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

    // Verify full 7-step cycle with Rainbow coat (coat 5).
    int rc = 0, rs = 0;
    for (int i = 0; i < 6; ++i) advance_costume_cycle(rc, rs, FACE_COATS);
    assert(rc == 5 && rs == 1);
    advance_costume_cycle(rc, rs, FACE_COATS);
    assert(rc == 0 && rs == 0);

    // Verify animated Rainbow coat shifts over time & renders all 14 custom costume colors cleanly.
    face_init(21);
    face_coat(5);
    face_costume(1);
    face_costume_color(0);
    face_step(1 / 30.0F);
    face_prepare();
    face_rows(0, 20, casual_band);
    for (int i = 0; i < 30; ++i) face_step(0.1F);
    face_prepare();
    face_rows(0, 20, hero_band);
    assert(casual_band[10 * FACE_W + 180] != hero_band[10 * FACE_W + 180]);  // animated rainbow fur shifts!
    assert(hero_band[10 * FACE_W + 179] == hero_band[10 * FACE_W + 180]);    // radially symmetric

    uint16_t red_px = 0, purple_px = 0, rainbow_px0 = 0, rainbow_px1 = 0;
    face_coat(0);
    face_costume(1);
    for (int col = 0; col < FACE_COSTUME_COLORS; ++col) {
        face_costume_color(col);
        assert(face_get_costume_color() == col);
        face_step(1 / 30.0F);
        face_prepare();
        face_rows(130, 150, full_band);
        if (col == 1) red_px = full_band[8 * FACE_W + 52];
        if (col == 9) purple_px = full_band[8 * FACE_W + 52];
        if (col == 13) rainbow_px0 = full_band[8 * FACE_W + 52];
    }
    assert(red_px != purple_px && red_px != rainbow_px0);
    for (int i = 0; i < 20; ++i) face_step(0.1F);
    face_prepare();
    face_rows(130, 150, full_band);
    rainbow_px1 = full_band[8 * FACE_W + 52];
    assert(rainbow_px0 != rainbow_px1);  // rainbow hero suit animates too!
    face_costume_color(0);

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

void test_expanded_memory_and_custom_tools()
{
    // 1. Expanded MemoryStore (64 facts, 120 chars each) + bounded prompt formatting.
    MemoryStore mem(64, 120);
    assert(mem.capacity() == 64);
    std::string msg;
    for (int i = 0; i < 64; ++i) {
        assert(mem.remember("Persistent fact number " + std::to_string(i) + " stored on FATFS", msg));
    }
    assert(mem.count() == 64);
    const std::string prompt = mem.format_for_prompt(600);
    assert(prompt.size() <= 600);
    assert(prompt.find("number 63") != std::string::npos);  // newest facts prioritized!
    MemoryStore mem2(64, 120);
    mem2.deserialize(mem.serialize());
    assert(mem2.count() == 64);

    // 2. CustomToolStore create, update, step parsing, counter, roundtrip, cap & delete.
    CustomToolStore tools;
    assert(!tools.create_or_update("", "bad", "volume=50", msg));
    assert(!tools.create_or_update("empty", "bad", "no_equals_here", msg));
    assert(tools.create_or_update("Water Tracker", "Log water", "counter=+1; coat=rainbow; color=cyan", msg));
    assert(tools.count() == 1);
    auto steps = CustomToolStore::parse_steps("counter=+1; coat=rainbow; color=cyan");
    assert(steps.size() == 3 && steps[0].first == "counter" && steps[0].second == "+1");

    auto *wt = tools.find_mut("water");
    assert(wt != nullptr);
    wt->counter = 5;
    assert(tools.format_for_prompt().find("Water Tracker") != std::string::npos);

    CustomToolStore tools2;
    tools2.deserialize(tools.serialize());
    assert(tools2.count() == 1);
    assert(tools2.find("Water Tracker")->counter == 5);
    assert(tools2.create_or_update("Water Tracker", "Updated desc", "counter=+2; say=hydrate!", msg));
    assert(tools2.count() == 1 && tools2.find("water")->counter == 5);  // counter preserved on update!

    for (int i = 1; i < static_cast<int>(CustomToolStore::MAX_TOOLS); ++i) {
        assert(tools2.create_or_update("Tool" + std::to_string(i), "d", "brightness=40", msg));
    }
    assert(tools2.count() == CustomToolStore::MAX_TOOLS);
    assert(!tools2.create_or_update("Overflow", "d", "brightness=40", msg));
    assert(tools2.remove("water", msg));
    assert(tools2.count() == CustomToolStore::MAX_TOOLS - 1);
    assert(tools2.remove("all", msg));
    assert(tools2.count() == 0);
}

void test_v4_helpers_modes_chimes_and_visuals()
{
    // 1. Device helpers: barge-in modes, ambient modes, level/delta, timer spec, roll, color RGB, memory search.
    assert(parse_barge_in_mode("normal") == 0 && std::string(barge_in_mode_name(0)) == "normal");
    assert(parse_barge_in_mode("Sensitive") == 1 && parse_barge_in_mode("easy") == 1);
    assert(parse_barge_in_mode("story") == 2 && parse_barge_in_mode("STRICT") == 2);
    assert(parse_barge_in_mode("off") == 3 && parse_barge_in_mode("manual") == 3);
    assert(parse_barge_in_mode("bogus") == -1);

    assert(parse_ambient_mode("normal") == 0 && std::string(ambient_mode_name(0)) == "normal");
    assert(parse_ambient_mode("breathing") == 1 && parse_ambient_mode("calm") == 1);
    assert(parse_ambient_mode("nightlight") == 2 && parse_ambient_mode("amber") == 2);
    assert(parse_ambient_mode("disco") == -1);

    int out_lvl = 0;
    assert(parse_level_or_delta("75", 50, 0, 100, out_lvl) && out_lvl == 75);
    assert(parse_level_or_delta("+15", 50, 0, 100, out_lvl) && out_lvl == 65);
    assert(parse_level_or_delta("-80", 50, 10, 100, out_lvl) && out_lvl == 10);
    assert(parse_level_or_delta("150", 50, 0, 100, out_lvl) && out_lvl == 100);
    assert(!parse_level_or_delta("loud", 50, 0, 100, out_lvl));

    uint32_t tsec = 0;
    std::string tlbl;
    assert(parse_timer_spec("60", "def", tsec, tlbl) && tsec == 60 && tlbl == "def");
    assert(parse_timer_spec("300:tea", "def", tsec, tlbl) && tsec == 300 && tlbl == "tea");
    assert(parse_timer_spec("45 : stretch ", "def", tsec, tlbl) && tsec == 45 && tlbl == "stretch");
    assert(!parse_timer_spec("0:bad", "def", tsec, tlbl));
    assert(!parse_timer_spec("90000:long", "def", tsec, tlbl));
    assert(!parse_timer_spec("abc", "def", tsec, tlbl));

    std::string rmsg;
    assert(roll_random_spec("coin", 0, rmsg) && rmsg == "flipped coin: heads");
    assert(roll_random_spec("coin", 1, rmsg) && rmsg == "flipped coin: tails");
    assert(roll_random_spec("d6", 5, rmsg) && rmsg == "rolled d6: 6");
    assert(roll_random_spec("d20", 13, rmsg) && rmsg == "rolled d20: 14");
    assert(roll_random_spec("1-100", 41, rmsg) && rmsg == "picked 1-100: 42");
    assert(!roll_random_spec("d1", 0, rmsg));
    assert(!roll_random_spec("10-5", 0, rmsg));
    assert(!roll_random_spec("banana", 0, rmsg));

    assert(costume_color_rgb(1, 0) != costume_color_rgb(9, 0));
    assert(costume_color_rgb(0, 0) != costume_color_rgb(0, 1));
    assert(costume_color_rgb(13, 0) == 0x22D3EE);

    MemoryStore mem(64, 120);
    std::string mmsg;
    assert(mem.remember("Favorite drink is green tea", mmsg));
    assert(mem.remember("Cat name is Mango", mmsg));
    assert(mem.remember("Morning alarm at 7am", mmsg));
    assert(mem.search("TEA") == "Favorite drink is green tea");
    assert(mem.search("pizza") == "none");
    assert(mem.search("").find("Mango") != std::string::npos);

    // 2. BargeInGate modes, set_config, and ambient room-noise adaptation.
    const auto cfg_n = BargeInGate::Config::for_mode(BargeInGate::Config::Mode::Normal);
    const auto cfg_s = BargeInGate::Config::for_mode(BargeInGate::Config::Mode::Sensitive);
    const auto cfg_t = BargeInGate::Config::for_mode(BargeInGate::Config::Mode::Strict);
    assert(cfg_s.min_barge_in_rms < cfg_n.min_barge_in_rms);
    assert(cfg_t.min_barge_in_rms > cfg_n.min_barge_in_rms);
    assert(cfg_t.confirm_frames_loud > cfg_n.confirm_frames_loud);
    assert(cfg_s.confirm_frames_loud < cfg_n.confirm_frames_loud);

    BargeInGate gate(cfg_n);
    std::vector<uint8_t> out;
    uint64_t t = 1000;
    const auto fan_noise = make_speech(1100.0);  // ~443 RMS steady background noise
    for (int k = 0; k < 80; ++k, t += 60) {
        gate.process(fan_noise.data(), fan_noise.size(), false, true, false, 0.0F, t, out);
    }
    assert(gate.room_noise_floor() > 350.0F);
    const float high_floor = gate.room_noise_floor();
    // Loud speech with afe_vad_speech=true must NOT poison room_noise_floor_.
    const auto user_loud = make_speech(8000.0);
    for (int k = 0; k < 10; ++k, t += 60) {
        gate.process(user_loud.data(), user_loud.size(), false, true, true, 0.0F, t, out);
    }
    assert(std::fabs(gate.room_noise_floor() - high_floor) < 1.0F);
    // Playback threshold adapts safely above ambient room noise.
    const auto st_noisy = gate.process(fan_noise.data(), fan_noise.size(), true, true, false, 500.0F, t, out);
    assert(st_noisy.threshold >= high_floor * cfg_n.room_noise_mult - 1.0F);
    gate.set_config(cfg_t);
    assert(gate.room_noise_floor() >= 80.0F && gate.room_noise_floor() <= cfg_t.room_noise_max);

    // 3. New chimes: color_chime(0..13), tool_chime, sleep_chime.
    for (int c = 0; c < 14; ++c) {
        const auto pcm = esp_brookesia::agent::sound_chime::color_chime(c, 120);
        assert(!pcm.empty() && pcm.size() % 2 == 0);
        assert(std::abs(get_s16(pcm, 0)) < 50);
        assert(std::abs(get_s16(pcm, pcm.size() / 2 - 1)) < 50);
    }
    const auto tool_c = esp_brookesia::agent::sound_chime::tool_chime(120);
    const auto sleep_c = esp_brookesia::agent::sound_chime::sleep_chime(120);
    assert(!tool_c.empty() && tool_c.size() % 2 == 0 && std::abs(get_s16(tool_c, 0)) < 50);
    assert(!sleep_c.empty() && sleep_c.size() % 2 == 0 && std::abs(get_s16(sleep_c, 0)) < 50);
    assert(sleep_c.size() > tool_c.size());

    // 4. Face visual toasts (color halo, rainbow halo, radial 50% gauge) & ambient modes (breathing, nightlight).
    static uint16_t base_row[FACE_W * 20];
    static uint16_t fx_row[FACE_W * 20];
    face_init(42);
    face_expression(FACE_NEUTRAL);
    face_ambient(0);
    assert(face_get_ambient() == 0);
    face_step(1 / 30.0F);
    face_prepare();
    face_rows(170, 190, base_row);

    // Color swatch full halo.
    face_toast(0xFF2D55, 1.0F, 0.9F, 0);
    face_step(0.1F);
    face_prepare();
    assert(face_shapes() <= 80 && face_points() < 1200);
    face_rows(170, 190, fx_row);
    const size_t mid_off = 10 * FACE_W;
    assert(fx_row[mid_off + 357] != base_row[mid_off + 357]);
    assert(fx_row[mid_off + 2] != base_row[mid_off + 2]);

    // Radial 50% gauge (right rim bright, left rim dim track).
    face_toast(0x38F2C4, 0.5F, 1.2F, 0);
    face_step(0.1F);
    face_prepare();
    face_rows(170, 190, fx_row);
    assert(fx_row[mid_off + 357] != fx_row[mid_off + 2]);

    // Rainbow halo sweep across full 360 rows under ASan/UBSan.
    face_toast(0x22D3EE, 1.0F, 0.9F, 1);
    face_step(0.1F);
    face_prepare();
    for (int y = 0; y < FACE_H; y += 20) {
        face_rows(y, y + 20, fx_row);
    }
    // Wait out toast fade -> returns to baseline.
    for (int i = 0; i < 15; ++i) face_step(0.1F);
    face_prepare();
    face_rows(170, 190, fx_row);
    assert(fx_row[mid_off + 357] == base_row[mid_off + 357]);

    // Ambient breathing mode (14 s inhale/hold/exhale) & nightlight mode.
    face_ambient(1);
    assert(face_get_ambient() == 1);
    face_step(0.05F);
    face_prepare();
    for (int y = 0; y < FACE_H; y += 20) {
        face_rows(y, y + 20, fx_row);
    }
    face_rows(170, 190, fx_row);
    assert(fx_row[mid_off + 357] != base_row[mid_off + 357]);

    face_ambient(2);
    assert(face_get_ambient() == 2);
    face_step(0.05F);
    face_prepare();
    for (int y = 0; y < FACE_H; y += 20) {
        face_rows(y, y + 20, fx_row);
    }
    face_rows(170, 190, fx_row);
    assert(fx_row[mid_off + 357] != base_row[mid_off + 357]);
    face_ambient(0);
}

void test_aaa_studio_visuals_and_helpers()
{
    // 1. Roll badge & 12-hour desk clock formatting helpers.
    assert(format_roll_badge("flipped coin: heads") == "HEADS");
    assert(format_roll_badge("flipped coin: tails") == "TAILS");
    assert(format_roll_badge("rolled d20: 17") == "D20: 17");
    assert(format_roll_badge("rolled d6: 6") == "D6: 6");
    assert(format_roll_badge("rolled d100: 99") == "D100: 99");
    assert(format_roll_badge("rolled d1000: 999") == "999");
    assert(format_roll_badge("picked 1-100: 42") == "42");
    assert(format_clock_12h(0, 5) == "12:05");
    assert(format_clock_12h(9, 30) == "9:30");
    assert(format_clock_12h(12, 0) == "12:00");
    assert(format_clock_12h(22, 45) == "10:45");

    // 2. Dice chime PCM sanity.
    const auto dc = esp_brookesia::agent::sound_chime::dice_chime(120);
    assert(!dc.empty() && dc.size() % 2 == 0);
    assert(std::abs(get_s16(dc, 0)) < 50);
    assert(std::abs(get_s16(dc, dc.size() / 2 - 1)) < 50);

    // 3. Smooth coat crossfade after t > 0.05s blends intermediate fur pixels.
    static uint16_t b0[FACE_W * 20];
    static uint16_t bmid[FACE_W * 20];
    static uint16_t b1[FACE_W * 20];
    face_init(99);
    face_coat(0);
    face_expression(FACE_NEUTRAL);
    for (int i = 0; i < 6; ++i) face_step(1 / 30.0F);  // advance past 0.05s snap window
    face_prepare();
    face_rows(0, 20, b0);
    face_coat(1);  // apricot -> midnight starts 0.45s crossfade
    face_step(0.22F);
    face_prepare();
    face_rows(0, 20, bmid);
    for (int i = 0; i < 10; ++i) face_step(0.1F);
    face_prepare();
    face_rows(0, 20, b1);
    const uint16_t p0 = b0[10 * FACE_W + 180];
    const uint16_t pm = bmid[10 * FACE_W + 180];
    const uint16_t p1 = b1[10 * FACE_W + 180];
    assert(p0 != p1 && pm != p0 && pm != p1);

    // 4. Floating HUD badge pill ("D20: 17", "HEADS", "10") renders and fades back cleanly.
    static uint16_t base_chin[FACE_W * 60];
    static uint16_t pill_chin[FACE_W * 60];
    face_init(77);
    face_expression(FACE_NEUTRAL);
    face_clock(22, 45, 0);
    face_step(1 / 30.0F);
    face_prepare();
    assert(face_points() < 450 && face_shapes() <= 80);
    face_rows(260, 320, base_chin);

    for (const char *txt : {"D20: 17", "HEADS", "10", "STUDIO"}) {
        face_badge(txt, 0xFFD166, 2.0F);
        face_step(0.15F);
        face_prepare();
        face_rows(260, 320, pill_chin);
        assert(pill_chin[34 * FACE_W + 180] != base_chin[34 * FACE_W + 180]);
    }
    for (int i = 0; i < 25; ++i) face_step(0.1F);
    face_prepare();
    face_rows(260, 320, pill_chin);
    assert(pill_chin[34 * FACE_W + 180] == base_chin[34 * FACE_W + 180]);

    // 5. Always-On Sleep Clock renders on FACE_ASLEEP across full 360 rows under ASan/UBSan.
    static uint16_t asleep_base[FACE_W * 60];
    static uint16_t asleep_clk[FACE_W * 60];
    static uint16_t sweep[FACE_W * 20];
    face_init(55);
    face_expression(FACE_ASLEEP);
    face_clock_mode(2);  // opt-in bedside mode shows sleep clock
    face_clock(22, 45, 0);
    for (int i = 0; i < 30; ++i) face_step(1 / 30.0F);
    face_prepare();
    face_rows(260, 320, asleep_base);
    face_clock(22, 45, 1);
    for (int i = 0; i < 8; ++i) face_step(1 / 30.0F);
    face_prepare();
    face_rows(260, 320, asleep_clk);
    assert(asleep_clk[34 * FACE_W + 180] != asleep_base[34 * FACE_W + 180]);
    for (int y = 0; y < FACE_H; y += 20) face_rows(y, y + 20, sweep);

    // 6. Idle firefly spawns after >8 s neutral and renders cleanly with zero polygon points added.
    face_init(19);
    face_expression(FACE_NEUTRAL);
    for (int i = 0; i < 90; ++i) face_step(0.1F);  // 9.0 s -> firefly active
    face_prepare();
    assert(face_shapes() <= 80 && face_points() < 450);
    for (int y = 0; y < FACE_H; y += 20) face_rows(y, y + 20, sweep);
}

void test_dnd_dice_and_artistic_timepiece()
{
    uint32_t rng_st = 0x13579BDFu;
    auto next_rng = [&rng_st]() -> uint32_t {
        rng_st ^= rng_st << 13;
        rng_st ^= rng_st >> 17;
        rng_st ^= rng_st << 5;
        return rng_st;
    };

    // 1. Full D&D dice spec coverage
    DiceRollResult r;
    assert(roll_dnd_dice("coin", next_rng, r) && r.is_coin && r.sides == 2 && (r.badge == "HEADS" || r.badge == "TAILS"));
    for (const char *spec : {"d4", "d6", "d8", "d10", "d12", "d20", "d100", "d%", "percentile", "d1000", "1-100"}) {
        assert(roll_dnd_dice(spec, next_rng, r));
        assert(!r.message.empty() && !r.badge.empty() && r.badge.size() <= 8);
    }
    assert(roll_dnd_dice("d%", next_rng, r) && r.is_percentile && r.show_two_dice && r.sides == 100);
    assert(r.total >= 1 && r.total <= 100);
    assert(roll_dnd_dice("4d6dl1", next_rng, r) && r.count == 4 && r.sides == 6 && r.total >= 3 && r.total <= 18);
    assert(roll_dnd_dice("stat", next_rng, r) && r.count == 4 && r.sides == 6);
    assert(roll_dnd_dice("4d6kh3", next_rng, r) && r.count == 4 && r.total >= 3 && r.total <= 18);
    assert(roll_dnd_dice("2d20kh1+5", next_rng, r) && r.count == 2 && r.show_two_dice && r.modifier == 5 && r.total >= 6 && r.total <= 25);
    assert(roll_dnd_dice("d20+5 adv", next_rng, r) && r.count == 2 && r.show_two_dice && r.modifier == 5);
    assert(roll_dnd_dice("d20-2 dis", next_rng, r) && r.count == 2 && r.show_two_dice && r.modifier == -2);
    assert(roll_dnd_dice("8d6", next_rng, r) && r.count == 8 && r.total >= 8 && r.total <= 48);
    assert(roll_dnd_dice("40d6", next_rng, r) && r.count == 40 && r.message.find("min ") != std::string::npos);
    assert(roll_dnd_dice("100d100", next_rng, r) && r.count == 100 && r.total >= 100 && r.total <= 10000);
    // Reject invalid specs
    for (const char *bad : {"0d6", "101d6", "d1", "d1001", "4d6kh0", "4d6dl4", "banana", "10-5"}) {
        assert(!roll_dnd_dice(bad, next_rng, r));
    }
    // Crit detection
    assert(roll_dnd_dice("d20", []() { return 19u; }, r) && r.is_crit_high && !r.is_crit_low && r.badge == "NAT 20!");
    assert(roll_dnd_dice("d20", []() { return 0u; }, r) && r.is_crit_low && !r.is_crit_high && r.badge == "NAT 1!");
    assert(roll_dnd_dice("d100", []() { return 99u; }, r) && r.is_crit_high && r.primary_die == 0 && r.secondary_die == 0);
    // Unbiased spread across 4,000 d20 rolls
    int hist[20] = {};
    for (int i = 0; i < 4000; ++i) {
        assert(roll_dnd_dice("d20", next_rng, r) && r.total >= 1 && r.total <= 20);
        hist[r.total - 1]++;
    }
    for (int b = 0; b < 20; ++b) {
        assert(hist[b] > 120 && hist[b] < 290);
    }

    // 2. Randomized tumble chimes (normal, crit_high, crit_low)
    const auto cn = esp_brookesia::agent::sound_chime::dice_tumble_chime(20, false, false, 111u, 120);
    const auto ch = esp_brookesia::agent::sound_chime::dice_tumble_chime(20, true, false, 222u, 120);
    const auto cl = esp_brookesia::agent::sound_chime::dice_tumble_chime(20, false, true, 333u, 120);
    assert(!cn.empty() && cn.size() % 2 == 0 && std::abs(get_s16(cn, 0)) < 50);
    assert(ch.size() > cn.size() && std::abs(get_s16(ch, ch.size() / 2 - 1)) < 50);
    assert(cl.size() > cn.size() && std::abs(get_s16(cl, cl.size() / 2 - 1)) < 50);

    // 3. Cat-styled timepiece & countdown timer across all 6 coats and 4 times of day
    static uint16_t sweep[FACE_W * 20];
    const int hours[4] = { 6, 13, 18, 22 };
    for (int coat = 0; coat < FACE_COATS; ++coat) {
        face_init(100 + coat);
        face_coat(coat);
        face_expression(coat & 1 ? FACE_ASLEEP : FACE_NEUTRAL);
        face_clock(hours[coat & 3], 45, 1);
        face_clock_peek(coat == 2 ? 4.0F : 0.0F);
        face_step(0.1F);
        face_prepare();
        assert(face_shapes() <= 80 && face_points() < 450);
        for (int y = 0; y < FACE_H; y += 20) face_rows(y, y + 20, sweep);

        face_timer_detail(0.75F, 272U, 0);
        face_step(0.1F);
        face_prepare();
        for (int y = 0; y < FACE_H; y += 20) face_rows(y, y + 20, sweep);

        face_timer_detail(0.15F, 7U, 1);
        face_step(0.1F);
        face_prepare();
        for (int y = 0; y < FACE_H; y += 20) face_rows(y, y + 20, sweep);
        face_timer_detail(0.0F, 0U, 0);
    }

    // 4. All 3D dice shapes tumble, bounce, settle & fade cleanly under ASan+UBSan (0 extra shapes/pts!)
    struct DiceCase { int sides, res, sec, cnt, flags; };
    const DiceCase cases[] = {
        { 2, 1, 0, 1, 2 },        // coin heads
        { 4, 4, 0, 1, 0 },        // d4
        { 6, 5, 0, 1, 0 },        // d6 with 3D pips
        { 8, 7, 0, 1, 0 },        // d8
        { 10, 9, 0, 1, 0 },       // d10
        { 12, 11, 0, 1, 0 },      // d12
        { 20, 20, 0, 1, 8 },      // d20 Nat 20 starburst
        { 20, 1, 0, 1, 16 },      // d20 Nat 1
        { 100, 70, 3, 1, 5 },     // d100 twin percentile
        { 20, 18, 7, 2, 1 },      // 2d20 adv
    };
    for (size_t ci = 0; ci < sizeof(cases) / sizeof(cases[0]); ++ci) {
        const auto &dc = cases[ci];
        face_init(500 + static_cast<uint32_t>(ci));
        face_coat(static_cast<int>(ci % FACE_COATS));
        face_expression(FACE_NEUTRAL);
        face_roll_dice(dc.sides, dc.res, dc.sec, dc.cnt, dc.flags, 0xCAFE0001u + static_cast<uint32_t>(ci) * 997u);
        for (int step = 0; step < 8; ++step) {
            for (int k = 0; k < 20; ++k) face_step(1.0F / 30.0F);
            face_prepare();
            assert(face_shapes() <= 80 && face_points() < 1200);
            for (int y = 0; y < FACE_H; y += 20) face_rows(y, y + 20, sweep);
        }
    }

    // 5. Non-predictability check: two d20 rolls with different seeds produce distinct mid-tumble frames.
    static uint16_t mid_a[FACE_W * FACE_H];
    static uint16_t mid_b[FACE_W * FACE_H];
    face_init(7);
    face_expression(FACE_NEUTRAL);
    face_roll_dice(20, 14, 0, 1, 0, 0x11112222u);
    for (int k = 0; k < 15; ++k) face_step(1.0F / 30.0F);
    face_prepare();
    face_rows(0, FACE_H, mid_a);

    face_init(7);
    face_expression(FACE_NEUTRAL);
    face_roll_dice(20, 14, 0, 1, 0, 0x9999AAAau);
    for (int k = 0; k < 15; ++k) face_step(1.0F / 30.0F);
    face_prepare();
    face_rows(0, FACE_H, mid_b);

    int diff_px = 0;
    for (size_t i = 0; i < static_cast<size_t>(FACE_W * FACE_H); ++i) {
        if (mid_a[i] != mid_b[i]) diff_px++;
    }
    assert(diff_px > 500);

    // 6. Clock visibility modes: on_demand (default hidden awake & asleep; peek still shows), always, bedside.
    assert(parse_clock_mode("on_demand") == 0 && std::string(clock_mode_name(0)) == "on_demand");
    assert(parse_clock_mode("off") == 0 && parse_clock_mode("hide") == 0 && parse_clock_mode("ask") == 0);
    assert(parse_clock_mode("always") == 1 && std::string(clock_mode_name(1)) == "always");
    assert(parse_clock_mode("show") == 1 && parse_clock_mode("on") == 1);
    assert(parse_clock_mode("bedside") == 2 && std::string(clock_mode_name(2)) == "bedside");
    assert(parse_clock_mode("sleep") == 2 && parse_clock_mode("auto") == 2 && parse_clock_mode("invalid") == -1);

    // On-demand locket helpers (icons, colors, AQI, WMO weather, badges, TZ default cities).
    assert(parse_locket_icon("sun") == 1 && parse_locket_icon("moon") == 2 && parse_locket_icon("cloud") == 3);
    assert(parse_locket_icon("drop") == 4 && parse_locket_icon("aqi") == 5 && parse_locket_icon("wind") == 6);
    assert(parse_locket_icon("date") == 7 && parse_locket_icon("temp") == 8 && parse_locket_icon("battery") == 9);
    assert(parse_locket_icon("none") == 10 && parse_locket_icon("coat") == 0);
    assert(parse_locket_color("#12AB34") == 0x12AB34u && parse_locket_color("green") == 0x34D399u);
    assert(aqi_accent_color(28) == 0x34D399u && aqi_accent_color(120) == 0xFB923Cu && aqi_accent_color(180) == 0xFF5A5Fu);
    assert(wmo_weather_icon(0, true) == 1 && wmo_weather_icon(0, false) == 2 && wmo_weather_icon(63, true) == 4 && wmo_weather_icon(95, true) == 9);
    assert(format_temp_badge(72) == "72\xC2\xB0" "F" && format_aqi_badge(28) == "AQI 28" && format_date_badge(11, 26) == "DEC 26");
    assert(url_encode_simple("New York") == "New%20York");
    {
        double lat = 0, lon = 0; std::string city;
        default_city_for_tz("America/Denver (Mountain)", lat, lon, city);
        assert(city == "Denver");
    }

    static uint16_t clean_fb[FACE_W * 80];
    static uint16_t mode_fb[FACE_W * 80];
    face_init(303);
    face_coat(0);
    face_expression(FACE_NEUTRAL);
    face_clock(14, 30, 1);
    face_clock_mode(0);
    assert(face_get_clock_mode() == 0);
    face_step(1 / 30.0F);
    face_prepare();
    face_rows(260, 340, clean_fb);

    // Always mode shows the curved collar clock even while awake!
    face_clock_mode(1);
    for (int i = 0; i < 10; ++i) face_step(1 / 30.0F);
    face_prepare();
    face_rows(260, 340, mode_fb);
    assert(mode_fb[40 * FACE_W + 180] != clean_fb[40 * FACE_W + 180]);

    // On-demand (0) hides collar clock even when asleep; bedside (2) shows it when asleep!
    face_init(304);
    face_expression(FACE_ASLEEP);
    face_clock(22, 45, 1);
    face_clock_mode(0);
    for (int i = 0; i < 10; ++i) face_step(1 / 30.0F);
    face_prepare();
    face_rows(260, 340, clean_fb);
    face_clock_mode(2);
    for (int i = 0; i < 10; ++i) face_step(1 / 30.0F);
    face_prepare();
    face_rows(260, 340, mode_fb);
    assert(mode_fb[40 * FACE_W + 180] != clean_fb[40 * FACE_W + 180]);

    // On-demand peek shows the time even in on_demand mode, and UTF-8 ° renders cleanly on locket!
    face_init(305);
    face_expression(FACE_ASLEEP);
    face_clock(22, 45, 1);
    face_clock_mode(0);
    face_clock_peek(4.0F);
    for (int i = 0; i < 10; ++i) face_step(1 / 30.0F);
    face_prepare();
    face_rows(260, 340, mode_fb);
    assert(mode_fb[40 * FACE_W + 180] != clean_fb[40 * FACE_W + 180]);

    for (int ico = 0; ico <= 10; ++ico) {
        face_badge_icon("72\xC2\xB0" "F", ico, aqi_accent_color(ico * 25), 3.0F);
        face_step(0.15F);
        face_prepare();
        face_rows(260, 340, mode_fb);
    }

    // 7. Multi-die turbo 3D rendering (1, 2, 4, 8, 12, 20 simultaneous dice) under ASan+UBSan.
    const int counts[] = { 1, 2, 4, 8, 12, 20 };
    for (int cnt : counts) {
        int vals[FACE_MAX_DICE] = {};
        uint8_t kp[FACE_MAX_DICE] = {};
        for (int i = 0; i < cnt; ++i) {
            vals[i] = 1 + (i % 6);
            kp[i] = (cnt == 4 && i == 3) ? 0U : 1U;
        }
        face_init(700 + static_cast<uint32_t>(cnt));
        face_coat(cnt % FACE_COATS);
        face_expression(FACE_NEUTRAL);
        face_roll_dice_many(6, vals, kp, cnt, cnt, 0, 0xABCD0001u + static_cast<uint32_t>(cnt) * 31u);
        assert(face_dice_turbo() == 1);
        for (int step = 0; step < 5; ++step) {
            for (int k = 0; k < 25; ++k) face_step(1.0F / 30.0F);
            face_prepare();
            for (int y = 0; y < FACE_H; y += 20) face_rows(y, y + 20, sweep);
        }
        assert(face_dice_turbo() == 0);
    }
}

void test_fun_buddy_and_utility_pack()
{
    // 1. Accessory, treat, weather FX, forecast badge & Simon quadrant helpers.
    assert(parse_accessory("none") == 0 && std::string(accessory_name(0)) == "none");
    assert(parse_accessory("off") == 0 && parse_accessory("remove") == 0);
    assert(parse_accessory("sunglasses") == 1 && parse_accessory("shades") == 1 && std::string(accessory_name(1)) == "sunglasses");
    assert(parse_accessory("glasses") == 2 && parse_accessory("focus") == 2 && parse_accessory("reading") == 2 && std::string(accessory_name(2)) == "glasses");
    assert(parse_accessory("party") == 3 && parse_accessory("party_hat") == 3 && parse_accessory("birthday") == 3 && std::string(accessory_name(3)) == "party");
    assert(parse_accessory("wizard") == -1);

    assert(parse_treat_kind("") == 0 && parse_treat_kind("fish") == 0 && parse_treat_kind("salmon") == 0 && std::string(treat_kind_name(0)) == "fish");
    assert(parse_treat_kind("cookie") == 1 && parse_treat_kind("biscuit") == 1 && std::string(treat_kind_name(1)) == "cookie");
    assert(parse_treat_kind("berry") == 2 && parse_treat_kind("strawberry") == 2 && std::string(treat_kind_name(2)) == "berry");

    assert(parse_weather_fx("sunny") == 1 && parse_weather_fx("clear") == 1);
    assert(parse_weather_fx("rain") == 2 && parse_weather_fx("storm") == 2);
    assert(parse_weather_fx("snow") == 3 && parse_weather_fx("flurries") == 3);
    assert(parse_weather_fx("disco") == 4 && parse_weather_fx("party") == 4);
    assert(parse_weather_fx("foggy") == 0);

    assert(format_forecast_badge(72, 51) == "72/51\xC2\xB0" "F");
    assert(format_forecast_badge(102, 85) == "102/85\xC2\xB0" "F");
    assert(format_forecast_badge(102, -10) == "102/-10F");

    assert(simon_quadrant_from_xy(180, 180) == -1);
    assert(simon_quadrant_from_xy(260, 100) == 0);
    assert(simon_quadrant_from_xy(260, 260) == 1);
    assert(simon_quadrant_from_xy(100, 260) == 2);
    assert(simon_quadrant_from_xy(100, 100) == 3);

    // 2. SimonGame full lifecycle: start -> show -> input -> win & new high score -> wrong tap GameOver -> stop.
    SimonGame sg;
    sg.set_high_score(0);
    assert(!sg.is_active());
    sg.start(0x12345678u, 1000ULL);
    assert(sg.is_active());
    int tone = -1;
    bool won = false, fin = false, over = false, best = false;
    // Wait for first cue to light up.
    sg.tick(1350ULL, tone, won, fin);
    assert(tone >= 0 && tone <= 3 && sg.lit_quad() == tone);
    const int first_quad = tone;
    // Advance past lit duration and into WaitingInput.
    sg.tick(1800ULL, tone, won, fin);
    assert(sg.lit_quad() == -1);
    sg.tick(2000ULL, tone, won, fin);
    assert(sg.lit_quad() == -1);
    // Tap correct quadrant -> round win + new high score!
    assert(sg.tap(first_quad, 2100ULL, tone, won, over, best));
    assert(tone == first_quad && won && !over && best && sg.score() == 1 && sg.high_score() == 1);
    assert(sg.flash_mode() == 1);
    // Advance into round 2 showing.
    sg.tick(2800ULL, tone, won, fin);
    assert(sg.flash_mode() == 0);
    sg.tick(3150ULL, tone, won, fin);
    assert(tone == first_quad);
    sg.tick(3600ULL, tone, won, fin);
    sg.tick(3800ULL, tone, won, fin);
    assert(tone >= 0 && tone <= 3);
    const int second_quad = tone;
    sg.tick(4250ULL, tone, won, fin);
    sg.tick(4450ULL, tone, won, fin);
    // Wrong tap triggers GameOver!
    const int wrong_quad = (first_quad + 1) & 3;
    assert(sg.tap(wrong_quad, 4500ULL, tone, won, over, best));
    assert(over && !won && sg.flash_mode() == 2 && !sg.is_active());
    sg.tick(5700ULL, tone, won, fin);
    assert(fin && sg.flash_mode() == 0);
    // Restart & stop explicitly.
    sg.start(99u, 6000ULL);
    assert(sg.is_active());
    (void)second_quad;
    sg.stop();
    assert(!sg.is_active() && sg.lit_quad() == -1);

    // 3. All 7 new procedural chimes: non-empty, even byte count, click-free fade-in/out.
    const std::vector<uint8_t> chimes[] = {
        esp_brookesia::agent::sound_chime::purr_chime(680, 120),
        esp_brookesia::agent::sound_chime::sneeze_chime(120),
        esp_brookesia::agent::sound_chime::chomp_chime(120),
        esp_brookesia::agent::sound_chime::simon_tone_chime(0, 120),
        esp_brookesia::agent::sound_chime::simon_tone_chime(1, 120),
        esp_brookesia::agent::sound_chime::simon_tone_chime(2, 120),
        esp_brookesia::agent::sound_chime::simon_tone_chime(3, 120),
        esp_brookesia::agent::sound_chime::simon_win_chime(120),
        esp_brookesia::agent::sound_chime::simon_fail_chime(120),
        esp_brookesia::agent::sound_chime::party_chime(120),
    };
    for (const auto &pcm : chimes) {
        assert(!pcm.empty() && pcm.size() % 2 == 0);
        assert(std::abs(get_s16(pcm, 0)) < 50);
        assert(std::abs(get_s16(pcm, pcm.size() / 2 - 1)) < 50);
    }

    // 4. ASan/UBSan sweeps of all new face_* Fun Buddy overlays (0 extra polygon shapes/points).
    static uint16_t sweep[FACE_W * 20];
    static uint16_t base_fb[FACE_W * FACE_H];
    static uint16_t fx_fb[FACE_W * FACE_H];

    face_init(901);
    face_coat(0);
    face_expression(FACE_NEUTRAL);
    face_step(1.0F / 30.0F);
    face_prepare();
    face_rows(0, FACE_H, base_fb);

    // Accessories (0..3)
    for (int acc = 1; acc <= 3; ++acc) {
        face_accessory(acc);
        assert(face_get_accessory() == acc);
        face_step(1.0F / 30.0F);
        face_prepare();
        assert(face_shapes() <= 80 && face_points() < 450);
        face_rows(0, FACE_H, fx_fb);
        int diff = 0;
        for (size_t i = 0; i < static_cast<size_t>(FACE_W * FACE_H); ++i) {
            if (fx_fb[i] != base_fb[i]) diff++;
        }
        assert(diff > 100);
    }
    face_accessory(0);
    assert(face_get_accessory() == 0);

    // Nose boop
    face_boop();
    for (int k = 0; k < 20; ++k) {
        face_step(0.05F);
        face_prepare();
        for (int y = 0; y < FACE_H; y += 20) face_rows(y, y + 20, sweep);
    }

    // Manual laser & autonomous laser chase
    face_laser(260.0F, 210.0F, 1);
    face_step(0.1F);
    face_prepare();
    for (int y = 0; y < FACE_H; y += 20) face_rows(y, y + 20, sweep);
    face_laser(0.0F, 0.0F, 0);

    face_laser_auto(3.0F);
    for (int k = 0; k < 15; ++k) {
        face_step(0.22F);
        face_prepare();
        for (int y = 0; y < FACE_H; y += 20) face_rows(y, y + 20, sweep);
    }

    // Treats (fish, cookie, berry)
    for (int kind = 0; kind <= 2; ++kind) {
        face_treat(kind);
        for (int k = 0; k < 10; ++k) {
            face_step(0.12F);
            face_prepare();
            for (int y = 0; y < FACE_H; y += 20) face_rows(y, y + 20, sweep);
        }
    }

    // Weather & disco particles (1..4)
    for (int fx = 1; fx <= 4; ++fx) {
        face_weather_fx(fx, 4.0F);
        for (int k = 0; k < 6; ++k) {
            face_step(0.1F);
            face_prepare();
            for (int y = 0; y < FACE_H; y += 20) face_rows(y, y + 20, sweep);
        }
    }
    face_weather_fx(0, 0.0F);

    // Simon Says bezel quadrants + win/fail flash modes
    for (int flash = 0; flash <= 2; ++flash) {
        for (int q = -1; q <= 3; ++q) {
            face_simon(1, q, flash);
            face_step(0.05F);
            face_prepare();
            for (int y = 0; y < FACE_H; y += 20) face_rows(y, y + 20, sweep);
        }
    }
    face_simon(0, -1, 0);

    // 5. Simultaneous overlay + dice tumble forces full-frame dirty mask (~0ULL, prevents frozen/torn FX strips).
    int dvals[2] = { 14, 19 };
    uint8_t dkp[2] = { 1U, 1U };
    face_init(912);
    face_coat(0);
    face_accessory(1);
    face_expression(FACE_EXCITED);
    face_weather_fx(2, 4.0F);
    face_roll_dice_many(20, dvals, dkp, 2, 2, 1, 0xBEEF1234u);
    face_step(1.0F / 30.0F);
    face_prepare();
    for (int y = 0; y < FACE_H; y += 20) face_rows(y, y + 20, sweep);
    face_step(1.0F / 30.0F);
    face_prepare();
    assert(face_turbo_dirty_bands() == ~0ULL);
    face_weather_fx(0, 0.0F);
    face_step(1.0F / 30.0F);
    face_prepare();
    assert(face_turbo_dirty_bands() != ~0ULL);
    face_accessory(0);
}

} // namespace

int main()
{
    test_live_v2_barge_in_and_louder_fused_dsp();
    test_costume_helpers_and_hero_chime();
    test_hero_costumes_render();
    test_expanded_memory_and_custom_tools();
    test_v4_helpers_modes_chimes_and_visuals();
    test_aaa_studio_visuals_and_helpers();
    test_dnd_dice_and_artistic_timepiece();
    test_fun_buddy_and_utility_pack();
    std::puts("All EchoEar v2 tests passed");
    return 0;
}
