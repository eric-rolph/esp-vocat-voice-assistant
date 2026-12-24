// Tells from the motion sensor what somebody does with the board: picking it up, rocking it, shaking it...
// Without hardware code, so that it can be tested on any computer.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

enum class Movement {
    None,
    PickedUp,
    PutDown,
    Knocked,     // a short bump while it stands
    Rocked,      // swayed gently. Repeats while it goes on
    Shaken,      // repeats while it goes on
    Spun,        // turned around quickly more than once
    UpsideDown,
    Upright,     // no longer upside down
    Falling,
    Landed,
};

inline const char *name_of(Movement movement)
{
    static constexpr const char *NAMES[] = {
        "none", "picked up", "put down", "knocked", "rocked", "shaken", "spun", "upside down", "upright", "falling",
        "landed",
    };
    return NAMES[static_cast<int>(movement)];
}

class MotionSense {
public:
    struct Vec {
        float x = 0;
        float y = 0;
        float z = 0;
        Vec operator+(const Vec &o) const { return {x + o.x, y + o.y, z + o.z}; }
        Vec operator-(const Vec &o) const { return {x - o.x, y - o.y, z - o.z}; }
        Vec operator*(float k) const { return {x * k, y * k, z * k}; }
        float dot(const Vec &o) const { return x * o.x + y * o.y + z * o.z; }
        float size() const { return std::sqrt(dot(*this)); }
        Vec unit() const { const float s = size(); return s > 1e-6F ? *this * (1 / s) : Vec{0, 0, 1}; }
        Vec cross(const Vec &o) const { return {y * o.z - z * o.y, z * o.x - x * o.z, x * o.y - y * o.x}; }
    };

    // acceleration in g and turning speed in degrees a second, about 100 times a second
    Movement feed(const Vec &acceleration, const Vec &turning, uint64_t now_ms)
    {
        if (last_ms_ == 0) {
            up_ = acceleration;
            rest_up_ = acceleration.unit();
            turning_mean_ = turning;
            last_ms_ = now_ms;
            return Movement::None;
        }
        const float dt = std::clamp(static_cast<float>(now_ms - last_ms_) / 1000.0F, 0.001F, 0.05F);
        last_ms_ = now_ms;

        up_ = follow(up_, acceleration, dt, 0.35F);
        const Vec push = acceleration - up_;
        turning_mean_ = follow(turning_mean_, turning, dt, 0.5F);
        const Vec turn = turning - bias_;
        push_noise_ += (push.size() - push_noise_) * std::min(1.0F, dt / 0.25F);
        turn_noise_ += ((turning - turning_mean_).size() - turn_noise_) * std::min(1.0F, dt / 0.25F);
        settle(now_ms);

        const Vec up = up_.unit();
        const float spin = turn.dot(up);
        Movement movement = fall(acceleration.size(), now_ms);
        const bool is_shaken = shake(push, turn, now_ms);
        const bool is_spun = spun(spin, dt);
        const Movement turned = turn_over(up, now_ms);
        const bool is_rocked = rock(turn - up * spin, dt, now_ms);
        const Movement lifted = lift(push, turn, now_ms);
        if (movement == Movement::None && is_shaken) {
            movement = Movement::Shaken;
        }
        if (movement == Movement::None && is_spun) {
            movement = Movement::Spun;
        }
        if (movement == Movement::None) {
            movement = turned;
        }
        if (movement == Movement::None && now_ms > shaken_ms_ + 1200) {
            movement = lifted != Movement::None ? lifted : is_rocked ? Movement::Rocked : Movement::None;
        }
        return movement;
    }

    bool is_standing() const
    {
        return is_standing_;
    }

    // How far it leans to the side as somebody sees it who looks at the screen: -1 (left) to 1 (right).
    // The sensor's z axis goes through the screen, and the screen of a standing board faces up a little.
    // If it faces straight up, no side is left or right, so it doesn't lean.
    float lean() const
    {
        const Vec out{0, 0, rest_up_.z >= 0 ? 1.0F : -1.0F};
        const Vec side = rest_up_.cross(out);
        if (!knows_rest_ || side.size() < 0.17F) {
            return 0;
        }
        return std::clamp(-up_.unit().dot(side.unit()), -1.0F, 1.0F);
    }

    const Vec &rest_up() const
    {
        return rest_up_;
    }

private:
    static Vec follow(const Vec &from, const Vec &to, float dt, float seconds)
    {
        return from + (to - from) * std::min(1.0F, dt / seconds);
    }

    // On a table there is no trembling at all. Then it learns which way is up, and the sensor's own error.
    void settle(uint64_t now_ms)
    {
        const bool is_steady = push_noise_ < 0.015F && turn_noise_ < 0.8F && turning_mean_.size() < 12.0F;
        if (!is_steady) {
            steady_ms_ = 0;
            return;
        }
        if (steady_ms_ == 0) {
            steady_ms_ = now_ms;
        }
        if (now_ms < steady_ms_ + 800) {
            return;
        }
        bias_ = turning_mean_;
        const Vec up = up_.unit();
        if (!knows_rest_ || up.dot(rest_up_) > 0.8F) {
            rest_up_ = up;
            knows_rest_ = true;
        }
    }

    Movement fall(float weight, uint64_t now_ms)
    {
        if (weight < 0.35F) {
            if (light_ms_ == 0) {
                light_ms_ = now_ms;
            }
            if (!is_falling_ && now_ms >= light_ms_ + 100) {
                is_falling_ = true;
                return Movement::Falling;
            }
            return Movement::None;
        }
        if (light_ms_ != 0 && is_falling_ && (weight > 1.6F || now_ms > light_ms_ + 1500)) {
            is_falling_ = false;
            light_ms_ = 0;
            return Movement::Landed;
        }
        if (!is_falling_) {
            light_ms_ = 0;
        }
        return Movement::None;
    }

    // Strong pushes, or quick turns of the wrist, to and fro
    bool shake(const Vec &push, const Vec &turn, uint64_t now_ms)
    {
        const auto swing = [now_ms](const Vec & now, float strong, Vec & last, uint64_t &when, int &count) {
            if (now.size() < strong) {
                return;
            }
            if (now_ms > when + 450) {
                count = 0;
            } else if (now.dot(last) < 0) {
                count++;
            }
            last = now;
            when = now_ms;
        };
        swing(push, 0.55F, last_push_, push_ms_, pushes_);
        swing(turn, 220.0F, last_turn_, turn_ms_, turns_);
        const bool goes_on = (pushes_ >= 4 && now_ms < push_ms_ + 100) || (turns_ >= 4 && now_ms < turn_ms_ + 100);
        if (goes_on && now_ms > shaken_ms_ + 700) {
            pushes_ = turns_ = 2;  // so that it goes on for as long as the shaking does
            shaken_ms_ = now_ms;
            return true;
        }
        return false;
    }

    bool spun(float spin, float dt)
    {
        if (std::fabs(spin) < 90.0F || spin * spun_ < 0) {
            spun_ = 0;
            return false;
        }
        spun_ += spin * dt;
        if (std::fabs(spun_) > 450.0F) {
            spun_ = 0;
            return true;
        }
        return false;
    }

    Movement turn_over(const Vec &up, uint64_t now_ms)
    {
        if (!knows_rest_) {
            return Movement::None;  // it hasn't stood still yet, so nobody knows which way is up
        }
        const float upright = up.dot(rest_up_);
        const bool changes = is_over_ ? upright > 0.2F : upright < -0.6F;
        if (!changes) {
            over_ms_ = 0;
        } else if (over_ms_ == 0) {
            over_ms_ = now_ms;
        } else if (now_ms >= over_ms_ + 350) {
            over_ms_ = 0;
            is_over_ = !is_over_;
            return is_over_ ? Movement::UpsideDown : Movement::Upright;
        }
        return Movement::None;
    }

    // Slow tilting to and fro
    bool rock(const Vec &tilting, float dt, uint64_t now_ms)
    {
        tilt_ = follow(tilt_, tilting, dt, 0.08F);
        const float speed = tilt_.size();
        bool is_told = false;
        if (speed > 160.0F || push_noise_ > 0.4F || now_ms > rocked_ms_ + 2800) {
            rocks_ = 0;
        }
        if (speed > 12.0F) {
            if (tilt_.dot(last_tilt_) < 0) {
                rocks_ = now_ms < rocked_ms_ + 250 ? 0 : rocks_ + 1;
                rocked_ms_ = now_ms;
                if (rocks_ >= 4 && now_ms > told_rock_ms_ + 700) {
                    told_rock_ms_ = now_ms;
                    is_told = true;
                }
            }
            last_tilt_ = tilt_;
        }
        return is_told;
    }

    // A knock is over at once. Somebody who picks it up keeps moving it, and turns it a little.
    Movement lift(const Vec &push, const Vec &turn, uint64_t now_ms)
    {
        if (!is_standing_) {
            if (steady_ms_ != 0 && now_ms >= steady_ms_ + 800) {
                is_standing_ = true;
                moves_ms_ = 0;
                if (was_lifted_ && !is_over_) {
                    was_lifted_ = false;
                    return Movement::PutDown;
                }
            }
            return Movement::None;
        }
        if (push.size() > 0.1F || turn.size() > 15.0F) {
            if (moves_ms_ == 0) {
                moves_ms_ = now_ms;
                strongest_push_ = strongest_turn_ = 0;
            }
            moved_ms_ = now_ms;
            strongest_push_ = std::max(strongest_push_, push.size());
            strongest_turn_ = std::max(strongest_turn_, turn.size());
        }
        if (moves_ms_ == 0) {
            return Movement::None;
        }
        if (now_ms > moved_ms_ + 250) {
            moves_ms_ = 0;
            return strongest_push_ > 0.18F ? Movement::Knocked : Movement::None;
        }
        if (now_ms > moves_ms_ + 450 && strongest_turn_ > 20.0F) {
            moves_ms_ = 0;
            is_standing_ = false;
            was_lifted_ = true;
            return Movement::PickedUp;
        }
        return Movement::None;
    }

    uint64_t last_ms_ = 0;
    Vec up_;
    Vec rest_up_;
    Vec turning_mean_;
    Vec bias_;
    float push_noise_ = 1;
    float turn_noise_ = 100;
    uint64_t steady_ms_ = 0;
    bool knows_rest_ = false;

    uint64_t light_ms_ = 0;
    bool is_falling_ = false;

    Vec last_push_;
    Vec last_turn_;
    uint64_t push_ms_ = 0;
    uint64_t turn_ms_ = 0;
    uint64_t shaken_ms_ = 0;
    int pushes_ = 0;
    int turns_ = 0;

    float spun_ = 0;

    uint64_t over_ms_ = 0;
    bool is_over_ = false;

    Vec tilt_;
    Vec last_tilt_;
    uint64_t rocked_ms_ = 0;
    uint64_t told_rock_ms_ = 0;
    int rocks_ = 0;

    bool is_standing_ = false;
    bool was_lifted_ = false;
    uint64_t moves_ms_ = 0;
    uint64_t moved_ms_ = 0;
    float strongest_push_ = 0;
    float strongest_turn_ = 0;
};
