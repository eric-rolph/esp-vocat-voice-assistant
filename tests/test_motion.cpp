// The motion sensor: does it recognise each kind of movement, and nothing else?
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <map>
#include <random>
#include "motion/motion_sense.hpp"

namespace {

using Vec = MotionSense::Vec;
constexpr float PI = 3.14159265F;

// A pretend board. It turns and is pushed around, and the sensor measures it like the real one does.
class Board {
public:
    explicit Board(int mounting = 0): mounting_(mounting) {}

    MotionSense sense;
    std::map<Movement, int> seen;

    // turning(t) in degrees a second around the board's own axes (x right, y up, z out of the screen),
    // pushing(t) in g in the room (x right, y up, z to the viewer), and trembling in degrees a second.
    void play(float seconds, const std::function<Vec(float)> &turning, const std::function<Vec(float)> &pushing,
              float tremble = 0.05F, bool falls = false)
    {
        std::normal_distribution<float> noise(0, 1);
        for (float t = 0; t < seconds; t += 0.01F, now_ += 10) {
            const Vec turn = turning(t);
            rotate(turn * (PI / 180.0F * 0.01F));
            Vec force = pushing(t);
            force.y += falls ? 0.0F : 1.0F;  // standing still, a sensor feels the table push up
            Vec felt{force.dot(x_), force.dot(y_), force.dot(z_)};
            const float shiver = 0.002F + tremble * 0.004F;
            felt = felt + Vec{noise(random_), noise(random_), noise(random_)} * shiver;
            const Vec measured = turn + Vec{0.9F, -0.6F, 0.4F} + Vec{noise(random_), noise(random_), noise(random_)} * tremble;
            const Movement movement = sense.feed(mount(felt), mount(measured), now_);
            if (movement != Movement::None) {
                seen[movement]++;
                last = movement;
            }
        }
    }
    void rest(float seconds)
    {
        play(seconds, still, still);
    }
    // Lifts it with a hand: up, leaning a little, never quite still.
    void pick_up()
    {
        play(0.8F, [](float t) { return Vec{22 * std::sin(t * 4), 9, 14 * std::sin(t * 3)}; },
             [](float t) { return Vec{0.02F, 0.18F * std::sin(t * 7.8F), 0.03F}; }, 1.5F);
    }
    void hold(float seconds)
    {
        play(seconds, [](float t) { return Vec{3 * std::sin(t * 5), 2 * std::sin(t * 7), 2 * std::sin(t * 6)}; }, still, 1.5F);
    }
    void turn_by(Vec degrees, float seconds, float tremble = 1.5F)
    {
        play(seconds, [=](float) { return degrees * (1 / seconds); }, still, tremble);
    }
    // Seen exactly these, any number of times. Forgets them afterwards.
    bool only(std::initializer_list<Movement> wanted, const char *what)
    {
        std::printf("%-34s", what);
        bool good = true;
        for (const auto &[movement, count] : seen) {
            std::printf(" %s x%d", name_of(movement), count);
            good = good && std::find(wanted.begin(), wanted.end(), movement) != wanted.end();
        }
        for (const auto movement : wanted) {
            good = good && seen.count(movement) != 0;
        }
        std::printf("%s\n", good ? "" : "   <-- WRONG");
        std::fflush(stdout);
        seen.clear();
        return good;
    }

    static Vec still(float)
    {
        return {};
    }
    Movement last = Movement::None;

private:
    void rotate(const Vec &by)  // small turns around the board's own axes
    {
        const Vec x = x_, y = y_, z = z_;
        x_ = (x + (y * by.z - z * by.y)).unit();
        y_ = (y + (z * by.x - x * by.z)).unit();
        y_ = (y_ - x_ * x_.dot(y_)).unit();
        z_ = x_.cross(y_);
    }
    // The sensor may sit on its circuit board in any direction, but its z axis goes through the screen.
    Vec mount(const Vec &v) const
    {
        switch (mounting_) {
        case 1: return {v.y, -v.x, v.z};
        case 2: return {v.y, v.x, -v.z};
        case 3: return {-v.x, -v.y, v.z};
        default: return v;
        }
    }

    int mounting_;
    uint64_t now_ = 5000;
    std::mt19937 random_{7};
    // The board's axes in the room. The screen leans back by 15 degrees.
    Vec x_{1, 0, 0};
    Vec y_{0, std::cos(15 * PI / 180), -std::sin(15 * PI / 180)};
    Vec z_{0, std::sin(15 * PI / 180), std::cos(15 * PI / 180)};
};

void test_movements(int mounting)
{
    std::printf("Sensor mounted in direction %d\n", mounting);
    bool good = true;
    Board board(mounting);
    board.rest(4);
    assert(board.sense.is_standing());
    good &= board.only({}, "standing");

    // Its own voice makes it hum, and somebody walks past.
    board.play(5, [](float t) { return Vec{3 * std::sin(t * 170), 2 * std::sin(t * 210), 0}; },
               [](float t) { return Vec{0.03F * std::sin(t * 190), 0.04F * std::sin(t * 230), 0.02F}; });
    good &= board.only({}, "talking on the table");
    board.rest(2);

    board.play(0.06F, [](float) { return Vec{8, 0, 5}; }, [](float) { return Vec{0.5F, 0.1F, 0.3F}; });
    board.rest(2);
    good &= board.only({Movement::Knocked}, "a knock");

    board.pick_up();
    good &= board.only({Movement::PickedUp}, "picked up");
    assert(!board.sense.is_standing());
    board.hold(6);
    good &= board.only({}, "held in a trembling hand");

    board.play(7, [](float t) { return Vec{0, 0, 45 * std::sin(2 * PI * t / 1.8F)}; },
               [](float t) { return Vec{0.08F * std::sin(2 * PI * t / 1.8F), 0, 0}; }, 1.5F);
    good &= board.only({Movement::Rocked}, "rocked gently");
    board.hold(3);
    good &= board.only({}, "held again");

    board.play(1.6F, [](float t) { return Vec{0, 60 * std::sin(2 * PI * 4 * t), 0}; },
               [](float t) { return Vec{1.3F * std::sin(2 * PI * 4 * t), 0, 0.2F}; }, 1.5F);
    good &= board.only({Movement::Shaken}, "shaken sideways");
    board.hold(3);
    good &= board.only({}, "held again");
    board.play(1.6F, [](float t) { return Vec{0, 0, 380 * std::cos(2 * PI * 3.5F * t)}; }, Board::still, 1.5F);
    good &= board.only({Movement::Shaken}, "shaken from the wrist");
    board.hold(3);
    board.seen.clear();

    board.turn_by({0, 0, 170}, 1.2F);
    board.hold(2);
    good &= board.only({Movement::UpsideDown}, "turned upside down");
    board.turn_by({0, 0, -170}, 1.2F);
    board.hold(2);
    good &= board.only({Movement::Upright}, "and back");

    board.play(1.6F, [](float) { return Vec{0, 400, 0}; }, Board::still, 1.5F);
    board.hold(2);
    good &= board.only({Movement::Spun}, "spun around");
    board.turn_by({0, 90, 0}, 1.0F);
    board.hold(2);
    good &= board.only({}, "carried round a corner");

    board.play(0.3F, Board::still, Board::still, 0.5F, true);
    good &= board.only({Movement::Falling}, "dropped");
    board.play(0.05F, Board::still, [](float) { return Vec{0, 3, 0}; });
    board.hold(1);
    good &= board.only({Movement::Landed}, "caught");

    board.hold(1);
    board.rest(3);
    good &= board.only({Movement::PutDown}, "put down");
    assert(good);
}

void test_lean()
{
    for (int mounting = 0; mounting < 4; mounting++) {
        Board board(mounting);
        board.rest(4);
        assert(std::fabs(board.sense.lean()) < 0.05F);
        board.pick_up();
        board.hold(1);
        const float before = board.sense.lean();
        board.turn_by({0, 0, -40}, 1);  // clockwise: its right side goes down
        board.hold(1);
        assert(board.sense.lean() > before + 0.4F);
        board.turn_by({0, 0, 80}, 1);
        board.hold(1);
        assert(board.sense.lean() < before - 0.4F);
    }
}

// The sensor's first value is empty. That isn't somebody turning the board over.
void test_start()
{
    for (const Vec up : {Vec{0, 0, -1}, Vec{0, 0, 1}, Vec{0, -1, 0}, Vec{0.7F, 0, -0.7F}}) {
        MotionSense sense;
        assert(sense.feed({0, 0, 0}, {0, 0, 0}, 5000) == Movement::None);
        for (uint64_t now = 5010; now < 9000; now += 10) {
            assert(sense.feed(up, {0, 0, 0}, now) == Movement::None);
        }
        assert(sense.is_standing() && sense.rest_up().dot(up) > 0.95F);
        assert(std::fabs(sense.lean()) < 0.05F);
    }
    // The screen faces straight up: a tiny tilt must not look like a lean to one side.
    MotionSense sense;
    for (uint64_t now = 5000; now < 9000; now += 10) {
        sense.feed({-0.02F, -0.04F, -1}, {0, 0, 0}, now);
    }
    for (uint64_t now = 9000; now < 11000; now += 10) {
        sense.feed({0.5F, 0.2F, -0.84F}, {0, 0, 0}, now);
    }
    assert(sense.lean() == 0);
}

} // namespace

int main()
{
    for (int mounting = 0; mounting < 4; mounting++) {
        test_movements(mounting);
    }
    test_lean();
    test_start();
    std::printf("All motion tests passed\n");
    return 0;
}
