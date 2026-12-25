// The face: does the mouth follow the voice, and does it show the right feeling at the right time?
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>
#include "face/face_mind.hpp"

namespace {

std::vector<uint8_t> tone(float hz, float loud, int ms)
{
    std::vector<uint8_t> out;
    for (int i = 0; i < 24 * ms; i++) {
        const auto v = static_cast<int16_t>(loud * std::sin(2 * 3.14159265F * hz * static_cast<float>(i) / 24000.0F));
        out.push_back(static_cast<uint8_t>(v & 255));
        out.push_back(static_cast<uint8_t>((v >> 8) & 255));
    }
    return out;
}

void test_mouth_follows_the_voice()
{
    VoiceMouth mouth;
    assert(!mouth.is_talking(0) && mouth.at(0).level == 0);

    // 200 ms of sound, 200 ms of silence, 200 ms of sound, handed over at once in uneven pieces.
    auto sound = tone(300, 8000, 200);
    const auto silence = tone(300, 0, 200);
    const auto again = tone(300, 8000, 200);
    sound.insert(sound.end(), silence.begin(), silence.end());
    sound.insert(sound.end(), again.begin(), again.end());
    for (size_t at = 0; at < sound.size(); at += 777) {
        mouth.push(sound.data() + at, std::min<size_t>(777, sound.size() - at), 1000);
    }
    const uint64_t start = 1000 + VoiceMouth::Config{}.start_delay_ms;
    assert(mouth.at(1000).level == 0);          // not heard yet
    assert(mouth.at(start + 80).level > 0.8F);  // open
    assert(mouth.at(start + 280).level == 0);   // closed in the pause
    assert(mouth.at(start + 480).level > 0.8F);
    assert(mouth.is_talking(start + 590) && !mouth.is_talking(start + 610));

    // More sound in time joins on. Sound after a gap starts again.
    mouth.push(again.data(), again.size(), start + 500);
    assert(mouth.is_talking(start + 790) && !mouth.is_talking(start + 810));
    mouth.push(again.data(), again.size(), start + 5000);
    assert(mouth.at(start + 5000).level == 0 && mouth.is_talking(start + 5200));
    mouth.stop();
    assert(!mouth.is_talking(start + 5200) && mouth.at(start + 5200).level == 0);
}

void test_mouth_shape()
{
    VoiceMouth round, wide;
    const auto low = tone(300, 8000, 200), high = tone(1800, 8000, 200);
    round.push(low.data(), low.size(), 0);
    wide.push(high.data(), high.size(), 0);
    assert(round.at(200).shape < 0.35F && wide.at(200).shape > 0.65F);
}

void test_long_answers_stay_within_bounds()
{
    VoiceMouth::Config config;
    config.max_entries = 10;
    VoiceMouth mouth(config);
    const auto sound = tone(300, 8000, 1000);
    mouth.push(sound.data(), sound.size(), 0);
    assert(mouth.is_talking(config.start_delay_ms + 190) && !mouth.is_talking(config.start_delay_ms + 210));
}

void test_feelings()
{
    FaceMind mind;
    uint64_t now = 100000;
    mind.touch(now);
    assert(mind.look(now).expression == FACE_NEUTRAL);
    mind.person_talks(true, now);
    mind.hear(0.7F);
    assert(mind.look(now + 100).expression == FACE_LISTENING && mind.look(now + 100).hear > 0.6F);
    mind.person_talks(false, now + 1000);
    assert(mind.look(now + 1100).expression == FACE_THINKING && mind.look(now + 1100).hear == 0);

    assert(!mind.feel("hungry for JSON", now + 1200) && mind.feel("loving", now + 1200));
    const auto sound = tone(300, 8000, 1000);
    mind.voice(sound.data(), sound.size(), now + 1300);
    const auto look = mind.look(now + 1600);
    assert(look.expression == FACE_LOVING && look.talk > 0.8F);
    assert(mind.look(now + 3000).expression == FACE_LOVING && mind.look(now + 3000).talk == 0);
    assert(mind.look(now + 3000 + FaceMind::KEEP_MS).expression != FACE_LOVING);

    // Interrupted: the mouth closes at once.
    mind.voice(sound.data(), sound.size(), now + 20000);
    assert(mind.look(now + 20300).talk > 0.8F);
    mind.quiet();
    mind.person_talks(true, now + 20310);
    assert(mind.look(now + 20320).talk == 0 && mind.look(now + 20320).expression == FACE_LISTENING);
    mind.person_talks(false, now + 21000);

    // No answer comes: stop thinking, get sleepy, yawn, fall asleep. A voice wakes it with a start.
    assert(mind.look(now + 21000 + FaceMind::THINK_MS).expression != FACE_THINKING);
    assert(mind.look(now + 21000 + FaceMind::SLEEPY_MS).expression == FACE_SLEEPY);
    assert(mind.look(now + 21000 + FaceMind::YAWN_MS).expression == FACE_YAWNING);
    assert(mind.look(now + 21000 + FaceMind::ASLEEP_MS).expression == FACE_ASLEEP);
    now += 200000;
    mind.person_talks(true, now);
    assert(mind.look(now + 100).expression == FACE_SURPRISED && mind.look(now + 700).expression == FACE_LISTENING);
}

void test_agents_without_sound_still_move_the_mouth()
{
    FaceMind mind;
    mind.speaks(true, 1000);
    float most = 0, least = 1;
    for (uint64_t t = 1000; t < 6000; t += 33) {
        const auto look = mind.look(t);
        most = std::max(most, look.talk);
        least = std::min(least, look.talk);
        assert(look.talk >= 0 && look.talk <= 1);
    }
    assert(most > 0.6F && least < 0.1F);
    mind.speaks(false, 6000);
    assert(mind.look(6100).talk == 0);
}

void test_pokes()
{
    FaceMind mind;
    mind.poke(1000);
    assert(mind.look(1100).expression == FACE_NEUTRAL);
    mind.poke(1500);
    assert(mind.look(1600).expression == FACE_GRUMPY);
    mind.poke(2000);
    mind.poke(2500);
    assert(mind.look(2600).expression == FACE_DIZZY && mind.look(6000).expression == FACE_NEUTRAL);
}

// The drawn mouth itself, for every feeling: open while it talks, shut in a pause.
void test_movements()
{
    const auto at = [](Movement movement, uint64_t after_ms) {
        FaceMind mind;
        mind.touch(100000);
        mind.moved(movement, 100000);
        return mind.look(100000 + after_ms).expression;
    };
    assert(at(Movement::PickedUp, 100) == FACE_SURPRISED && at(Movement::PickedUp, 1500) == FACE_EXCITED);
    assert(at(Movement::Knocked, 100) == FACE_SURPRISED && at(Movement::Knocked, 1500) == FACE_CURIOUS);
    assert(at(Movement::Shaken, 1000) == FACE_DIZZY && at(Movement::Shaken, 4500) == FACE_GRUMPY);
    assert(at(Movement::Spun, 1000) == FACE_DIZZY && at(Movement::Spun, 4000) == FACE_SILLY);
    assert(at(Movement::UpsideDown, 3000) == FACE_WORRIED && at(Movement::UpsideDown, 20000) == FACE_CRYING);
    assert(at(Movement::Falling, 300) == FACE_SURPRISED && at(Movement::Landed, 2000) == FACE_CRYING);
    assert(at(Movement::PutDown, 500) == FACE_HAPPY && at(Movement::PutDown, 3000) == FACE_NEUTRAL);
    assert(at(Movement::Shaken, 6000) == FACE_NEUTRAL && at(Movement::None, 500) == FACE_NEUTRAL);

    // Turning it back ends the fright at once.
    FaceMind mind;
    uint64_t now = 200000;
    mind.moved(Movement::UpsideDown, now);
    mind.moved(Movement::Knocked, now + 2000);  // no surprise while it is upside down
    assert(mind.look(now + 2100).expression == FACE_WORRIED);
    mind.moved(Movement::Upright, now + 3000);
    assert(mind.look(now + 3100).expression == FACE_PROUD);

    // Rocking makes it content, then sleepy, and then it sleeps on until something happens.
    now = 300000;
    for (int i = 0; i <= 20; i++, now += 900) {
        mind.moved(Movement::Rocked, now);
        const int expression = mind.look(now + 100).expression;
        assert(expression == (i < 7 ? FACE_LOVING : i < 15 ? FACE_SLEEPY : FACE_ASLEEP));
    }
    assert(mind.look(now + 20000).expression == FACE_ASLEEP);
    mind.moved(Movement::PickedUp, now + 21000);
    assert(mind.look(now + 21100).expression == FACE_SURPRISED && mind.look(now + 25000).expression == FACE_NEUTRAL);

    // While it talks, only strong movements change its face, and its mouth goes on.
    const auto sound = tone(300, 8000, 4000);
    now = 400000;
    mind.feel("happy", now);
    mind.voice(sound.data(), sound.size(), now);
    mind.moved(Movement::PickedUp, now + 500);
    assert(mind.look(now + 600).expression == FACE_HAPPY);
    mind.moved(Movement::Shaken, now + 1000);
    assert(mind.look(now + 1500).expression == FACE_DIZZY && mind.look(now + 1500).talk > 0.8F);
}

void test_drawn_mouth_moves()
{
    static uint16_t rows[FACE_W * 20];
    for (int expression = 0; expression < FACE_EXPRESSIONS; expression++) {
        face_init(7);
        face_expression(expression);
        for (int i = 0; i < 90; i++) {
            face_step(1 / 30.0F);
        }
        float loud = 0, pause = 0;
        for (int i = 0; i < 60; i++) {
            const bool sound = i / 10 % 2 == 0;
            face_talk(sound ? 1.0F : 0.03F, 0.5F);
            face_step(1 / 30.0F);
            face_prepare();
            for (int y = 0; y < FACE_H; y += 20) {
                face_rows(y, y + 20, rows);
            }
            if (i % 10 == 9) {
                (sound ? loud : pause) = face_mouth();
            }
        }
        if (!(loud > 18 && pause < 6)) {
            std::printf("expression %d: loud %.1f, pause %.1f\n", expression, loud, pause);
            assert(false);
        }
        face_talk(0, 0.5F);
    }
}

void test_listening_and_timer_rim()
{
    static uint16_t base_mid[FACE_W * 20];
    static uint16_t listen_mid[FACE_W * 20];
    static uint16_t timer_mid[FACE_W * 20];
    static uint16_t urgent_top[FACE_W * 20];

    // Baseline neutral face with no timer ring.
    face_init(11);
    face_expression(FACE_NEUTRAL);
    face_timer(0.0F, 0);
    face_step(1 / 30.0F);
    face_prepare();
    face_rows(170, 190, base_mid);

    // Analytical listening ring lights up the outer rim at 3 o'clock and 9 o'clock.
    face_expression(FACE_LISTENING);
    face_hear(0.8F);
    for (int i = 0; i < 10; ++i) {
        face_step(1 / 30.0F);
    }
    face_prepare();
    for (int y = 0; y < FACE_H; y += 20) {
        face_rows(y, y + 20, listen_mid);
        if (y == 170) {
            break;
        }
    }
    face_rows(170, 190, listen_mid);
    const size_t row_off = 10 * FACE_W;  // y = 180
    assert(listen_mid[row_off + 357] != base_mid[row_off + 357]);
    assert(listen_mid[row_off + 2] != base_mid[row_off + 2]);

    // Countdown timer ring at 50%: 3 o'clock is active spark, 9 o'clock is faint track.
    face_init(11);
    face_expression(FACE_NEUTRAL);
    face_timer(0.5F, 0);
    face_step(1 / 30.0F);
    face_prepare();
    face_rows(170, 190, timer_mid);
    assert(timer_mid[row_off + 357] != base_mid[row_off + 357]);
    assert(timer_mid[row_off + 357] != timer_mid[row_off + 2]);

    // Urgent timer ring at 10% across full 360 rows under ASan/UBSan.
    face_timer(0.1F, 1);
    face_step(1 / 30.0F);
    face_prepare();
    for (int y = 0; y < FACE_H; y += 20) {
        face_rows(y, y + 20, urgent_top);
    }
    face_timer(0.0F, 0);

    // Connecting radar arc sweeps cleanly across 360 rows under ASan/UBSan.
    face_status(1);
    for (int k = 0; k < 5; ++k) {
        face_step(1 / 30.0F);
    }
    face_prepare();
    for (int y = 0; y < FACE_H; y += 20) {
        face_rows(y, y + 20, urgent_top);
    }
    face_status(0);

    // Waking from rest triggers a brief excited joy greeting.
    FaceMind mind;
    mind.rest(true, 10000);
    assert(mind.look(15000).expression == FACE_ASLEEP);
    mind.rest(false, 16000);
    assert(mind.look(16200).expression == FACE_EXCITED);
    assert(mind.look(16000 + FaceMind::WAKE_GREET_MS + 100).expression != FACE_EXCITED);

    // Confirmed barge-in immediately switches expression to listening and closes mouth.
    mind.speaks(true, 20000);
    assert(mind.look(20100).talk > 0.0F || mind.look(20200).expression == FACE_HAPPY);
    mind.barge_in_listening(20300);
    const auto bi_look = mind.look(20310);
    assert(bi_look.expression == FACE_LISTENING);
    assert(bi_look.talk == 0.0F);
    mind.quiet();
    assert(mind.look(20400).expression != FACE_LISTENING);

    // Verify precomputed fur bounds render symmetrically across all 3 coats (allowing +-1 LSB for Bayer 4x4 dither).
    auto near_565 = [](uint16_t a, uint16_t b) {
        auto sw = [](uint16_t v) -> uint16_t { return static_cast<uint16_t>((v >> 8) | (v << 8)); };
        const uint16_t x = FACE_SWAP_BYTES ? sw(a) : a;
        const uint16_t y = FACE_SWAP_BYTES ? sw(b) : b;
        return std::abs(int((x >> 11) & 31) - int((y >> 11) & 31)) <= 1 &&
               std::abs(int((x >> 5) & 63) - int((y >> 5) & 63)) <= 1 &&
               std::abs(int(x & 31) - int(y & 31)) <= 1;
    };
    uint16_t band[FACE_W * 20];
    uint16_t coat_sample[FACE_COATS] = {};
    for (int coat = 0; coat < FACE_COATS; ++coat) {
        face_init(13 + coat);
        face_coat(coat);
        face_expression(FACE_NEUTRAL);
        face_step(1 / 30.0F);
        face_prepare();
        face_rows(0, 20, band);
        assert(near_565(band[10 * FACE_W + 179], band[10 * FACE_W + 180]));
        coat_sample[coat] = band[10 * FACE_W + 180];
        face_rows(340, 360, band);
        assert(near_565(band[10 * FACE_W + 179], band[10 * FACE_W + 180]));
        face_rows(170, 190, band);
        assert(near_565(band[10 * FACE_W + 1], band[10 * FACE_W + 358]));
    }
    assert(coat_sample[0] != coat_sample[1] && coat_sample[1] != coat_sample[2]);
    assert(coat_sample[2] != coat_sample[3] && coat_sample[3] != coat_sample[4]);
    assert(coat_sample[0] != coat_sample[3] && coat_sample[0] != coat_sample[4]);

    // Natural emotion synonyms resolve cleanly.
    assert(FaceMind::find("calm") == FACE_PROUD);
    assert(FaceMind::find("cheerful") == FACE_HAPPY);
    assert(FaceMind::find("playful") == FACE_SILLY);
    assert(FaceMind::find("focused") == FACE_THINKING);
    assert(FaceMind::find("amazed") == FACE_EXCITED);

    // Analytical eye ellipses keep neutral face polygon count lean.
    face_init(7);
    face_expression(FACE_NEUTRAL);
    face_step(1 / 30.0F);
    face_prepare();
    assert(face_points() < 450);
}

} // namespace

int main()
{
    test_mouth_follows_the_voice();
    test_mouth_shape();
    test_long_answers_stay_within_bounds();
    test_feelings();
    test_agents_without_sound_still_move_the_mouth();
    test_pokes();
    test_movements();
    test_drawn_mouth_moves();
    test_listening_and_timer_rim();
    std::printf("All face tests passed\n");
    return 0;
}
