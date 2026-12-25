// Decides what the face does: which feeling it shows, and when it listens, thinks, talks and sleeps.
// Without hardware code, so that it can be tested on any computer.
#pragma once

#include <cmath>
#include <cstdint>
#include <string_view>
#include "face.h"
#include "voice_mouth.hpp"
#include "../motion/motion_sense.hpp"

class FaceMind {
public:
    struct Look {
        int expression = FACE_NEUTRAL;
        float talk = 0;
        float shape = 0.5F;
        float hear = 0;
    };

    static constexpr uint64_t THINK_MS = 8000;    // give up waiting for an answer
    static constexpr uint64_t KEEP_MS = 2500;     // a feeling stays this long after the last word
    static constexpr uint64_t SLEEPY_MS = 60000;  // nothing happens
    static constexpr uint64_t YAWN_MS = 85000;
    static constexpr uint64_t ASLEEP_MS = 87600;
    static constexpr uint64_t ROCK_MS = 3200;           // rocking goes on until nothing came for this long
    static constexpr uint64_t ROCKED_ASLEEP_MS = 13000;
    static constexpr uint64_t WAKE_GREET_MS = 1200;

    // The feelings that can be asked for by name, also with the names that other agents use.
    static int find(std::string_view name)
    {
        struct Named {
            std::string_view name;
            int expression;
        };
        static constexpr Named NAMES[] = {
            {"neutral", FACE_NEUTRAL}, {"happy", FACE_HAPPY}, {"giggling", FACE_GIGGLING}, {"loving", FACE_LOVING},
            {"shy", FACE_SHY}, {"excited", FACE_EXCITED}, {"proud", FACE_PROUD}, {"smug", FACE_SMUG},
            {"winking", FACE_WINKING}, {"silly", FACE_SILLY}, {"yummy", FACE_YUMMY}, {"surprised", FACE_SURPRISED},
            {"curious", FACE_CURIOUS}, {"thinking", FACE_THINKING}, {"confused", FACE_CONFUSED}, {"dizzy", FACE_DIZZY},
            {"sleepy", FACE_SLEEPY}, {"sad", FACE_SAD}, {"crying", FACE_CRYING}, {"worried", FACE_WORRIED},
            {"grumpy", FACE_GRUMPY},
            {"laughing", FACE_GIGGLING}, {"funny", FACE_SILLY}, {"angry", FACE_GRUMPY}, {"embarrassed", FACE_SHY},
            {"shocked", FACE_SURPRISED}, {"cool", FACE_SMUG}, {"relaxed", FACE_PROUD}, {"delicious", FACE_YUMMY},
            {"kissy", FACE_LOVING}, {"confident", FACE_PROUD}, {"idle", FACE_NEUTRAL},
            {"calm", FACE_PROUD}, {"cheerful", FACE_HAPPY}, {"joyful", FACE_HAPPY}, {"warm", FACE_HAPPY},
            {"playful", FACE_SILLY}, {"gentle", FACE_LOVING}, {"affectionate", FACE_LOVING},
            {"tired", FACE_SLEEPY}, {"sleep", FACE_ASLEEP}, {"scared", FACE_WORRIED}, {"nervous", FACE_WORRIED},
            {"annoyed", FACE_GRUMPY}, {"focused", FACE_THINKING}, {"attentive", FACE_LISTENING},
            {"amazed", FACE_EXCITED}, {"bored", FACE_SLEEPY},
        };
        for (const auto &item : NAMES) {
            if (item.name == name) {
                return item.expression;
            }
        }
        return -1;
    }

    bool feel(std::string_view name, uint64_t now_ms)
    {
        const int expression = find(name);
        if (expression < 0) {
            return false;
        }
        feeling_ = expression;
        barge_in_ = false;
        felt_ms_ = now_ms;
        active_ms_ = now_ms;
        return true;
    }

    void person_talks(bool talks, uint64_t now_ms)
    {
        if (talks) {
            was_asleep_ = state_expression(now_ms) == FACE_ASLEEP;
            heard_ms_ = now_ms;
            feeling_ = -1;
        } else {
            barge_in_ = false;
        }
        person_talks_ = talks;
        thinks_ = !talks;
        active_ms_ = now_ms;
    }
    void hear(float level)
    {
        hear_ = level;
    }

    void voice(const uint8_t *data, size_t size, uint64_t now_ms)
    {
        mouth_.push(data, size, now_ms);
        knows_sound_ = true;
        thinks_ = false;
        active_ms_ = now_ms;
    }
    void quiet()
    {
        mouth_.stop();
        speaks_ = false;
        barge_in_ = false;
    }
    void barge_in_listening(uint64_t now_ms)
    {
        barge_in_ = true;
        active_ms_ = now_ms;
    }
    void clear_barge_in_listening()
    {
        barge_in_ = false;
    }
    void reset()  // the connection is gone
    {
        quiet();
        person_talks_ = thinks_ = false;
        feeling_ = -1;
    }
    // For agents whose sound doesn't pass through here: the mouth then moves by itself.
    void speaks(bool speaks, uint64_t now_ms)
    {
        speaks_ = speaks;
        if (speaks) {
            thinks_ = false;
        }
        active_ms_ = now_ms;
    }
    bool is_talking(uint64_t now_ms) const
    {
        return mouth_.is_talking(now_ms) || (speaks_ && !knows_sound_);
    }

    void touch(uint64_t now_ms)
    {
        active_ms_ = now_ms;
    }
    void poke(uint64_t now_ms)
    {
        pokes_ = now_ms < poked_ms_ + 1500 ? pokes_ + 1 : 1;
        poked_ms_ = now_ms;
        active_ms_ = now_ms;
    }
    // Somebody moves the board.
    void moved(Movement movement, uint64_t now_ms)
    {
        if (movement == Movement::None) {
            return;
        }
        const bool is_strong = strong_expression(now_ms) >= 0;
        if (movement == Movement::Rocked) {
            if (is_strong) {
                return;
            }
            if (move_ != Movement::Rocked || now_ms > moved_ms_ + ROCK_MS) {
                rock_ms_ = now_ms;
            }
            move_ = movement;
            moved_ms_ = now_ms;
            if (now_ms > rock_ms_ + ROCKED_ASLEEP_MS && now_ms > ASLEEP_MS) {
                active_ms_ = now_ms - ASLEEP_MS;  // and it sleeps on when the rocking stops
            }
            return;
        }
        active_ms_ = now_ms;
        const bool is_gentle = movement == Movement::PickedUp || movement == Movement::PutDown || movement == Movement::Knocked;
        if (is_strong && is_gentle) {
            return;
        }
        if (movement == Movement::Knocked) {
            knocks_ = now_ms < knocked_ms_ + 4000 ? knocks_ + 1 : 1;
            knocked_ms_ = now_ms;
        }
        move_ = movement;
        moved_ms_ = now_ms;
    }

    void rest(bool rests, uint64_t now_ms)
    {
        if (rests_ && !rests) {
            wake_greet_ms_ = now_ms;
        }
        if (rests) {
            barge_in_ = false;
        }
        rests_ = rests;
        rest_ms_ = now_ms;
        if (!rests) {
            active_ms_ = now_ms;
        }
    }

    Look look(uint64_t now_ms)
    {
        Look look;
        if (barge_in_) {
            look.expression = state_expression(now_ms);
            look.talk = 0;
            look.hear = hear_;
            return look;
        }
        if (is_talking(now_ms)) {
            active_ms_ = now_ms;
            const auto pose = knows_sound_ ? mouth_.at(now_ms) : babble(now_ms);
            look.talk = pose.level;
            look.shape = pose.shape;
        }
        look.expression = state_expression(now_ms);
        look.hear = person_talks_ ? hear_ : 0;
        return look;
    }

private:
    // Movements that nobody could ignore, not even while talking or asleep. -1: none
    int strong_expression(uint64_t now_ms) const
    {
        const uint64_t age = now_ms - moved_ms_;
        switch (move_) {
        case Movement::Falling:
            return age < 1500 ? FACE_SURPRISED : -1;
        case Movement::Landed:
            return age < 700 ? FACE_SURPRISED : age < 3200 ? FACE_CRYING : -1;
        case Movement::Shaken:
            return age < 3500 ? FACE_DIZZY : age < 5300 ? FACE_GRUMPY : -1;
        case Movement::Spun:
            return age < 3000 ? FACE_DIZZY : age < 4500 ? FACE_SILLY : -1;
        case Movement::UpsideDown:  // until somebody turns it back
            return age < 900 ? FACE_SURPRISED : age < 6000 ? FACE_WORRIED : age < 60000 ? FACE_CRYING : -1;
        default:
            return -1;
        }
    }
    int gentle_expression(uint64_t now_ms) const
    {
        const uint64_t age = now_ms - moved_ms_;
        const uint64_t rocked = moved_ms_ - rock_ms_;
        switch (move_) {
        case Movement::Upright:
            return age < 2200 ? FACE_PROUD : -1;
        case Movement::PickedUp:
            return age < 700 ? FACE_SURPRISED : age < 2800 ? FACE_EXCITED : -1;
        case Movement::PutDown:
            return age < 1800 ? FACE_HAPPY : -1;
        case Movement::Knocked:
            return age < 900 ? FACE_SURPRISED : age < 2600 ? (knocks_ >= 3 ? FACE_GRUMPY : FACE_CURIOUS) : -1;
        case Movement::Rocked:
            return age >= ROCK_MS ? -1 : rocked < 6000 ? FACE_LOVING : rocked < ROCKED_ASLEEP_MS ? FACE_SLEEPY : FACE_ASLEEP;
        default:
            return -1;
        }
    }

    int state_expression(uint64_t now_ms) const
    {
        const int strong = strong_expression(now_ms);
        if (strong >= 0) {
            return strong;
        }
        if (rests_) {
            return now_ms < rest_ms_ + 2600 ? FACE_YAWNING : FACE_ASLEEP;
        }
        if (barge_in_) {
            return FACE_LISTENING;
        }
        if (is_talking(now_ms)) {
            return feeling_ >= 0 ? feeling_ : FACE_HAPPY;
        }
        if (person_talks_) {
            return was_asleep_ && now_ms < heard_ms_ + 600 ? FACE_SURPRISED : FACE_LISTENING;
        }
        const int gentle = gentle_expression(now_ms);
        if (gentle >= 0) {
            return gentle;
        }
        if (wake_greet_ms_ != 0 && now_ms < wake_greet_ms_ + WAKE_GREET_MS) {
            return FACE_EXCITED;
        }
        if (pokes_ >= 4 && now_ms < poked_ms_ + 3000) {
            return FACE_DIZZY;
        }
        if (pokes_ >= 2 && now_ms < poked_ms_ + 1800) {
            return FACE_GRUMPY;
        }
        const uint64_t idle = now_ms > active_ms_ ? now_ms - active_ms_ : 0;
        if (thinks_ && idle < THINK_MS) {
            return FACE_THINKING;
        }
        if (feeling_ >= 0 && idle < KEEP_MS) {
            return feeling_;
        }
        if (idle >= ASLEEP_MS) {
            return FACE_ASLEEP;
        }
        if (idle >= YAWN_MS) {
            return FACE_YAWNING;
        }
        if (idle >= SLEEPY_MS) {
            return FACE_SLEEPY;
        }
        // Little moods while it waits.
        static constexpr int MOODS[] = {FACE_CURIOUS, FACE_HAPPY, FACE_WINKING, FACE_CURIOUS, FACE_PROUD, FACE_SILLY};
        const uint64_t turn = idle / 9000;
        return turn > 0 && idle % 9000 < 2200 ? MOODS[(turn - 1) % (sizeof(MOODS) / sizeof(MOODS[0]))] : FACE_NEUTRAL;
    }

    static VoiceMouth::Pose babble(uint64_t now_ms)
    {
        const float t = static_cast<float>(now_ms % 60000) / 1000.0F;
        const float word = std::fabs(std::sin(t * 11.0F)) * (0.6F + 0.4F * std::sin(t * 3.7F));
        return {std::sin(t * 1.9F) < -0.75F ? 0.0F : word, 0.5F + 0.45F * std::sin(t * 6.3F)};
    }

    VoiceMouth mouth_;
    int feeling_ = -1;
    int pokes_ = 0;
    int knocks_ = 0;
    Movement move_ = Movement::None;
    float hear_ = 0;
    bool person_talks_ = false;
    bool thinks_ = false;
    bool speaks_ = false;
    bool knows_sound_ = false;
    bool rests_ = false;
    bool was_asleep_ = false;
    bool barge_in_ = false;
    uint64_t felt_ms_ = 0;
    uint64_t heard_ms_ = 0;
    uint64_t poked_ms_ = 0;
    uint64_t rest_ms_ = 0;
    uint64_t moved_ms_ = 0;
    uint64_t knocked_ms_ = 0;
    uint64_t rock_ms_ = 0;
    uint64_t wake_greet_ms_ = 0;
    uint64_t active_ms_ = 0;
};
