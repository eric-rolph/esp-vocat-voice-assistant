// Reads the board's motion sensor (Bosch BMI270) and reports what somebody does with the board.
#pragma once

#include "motion_sense.hpp"

class MotionSensor {
public:
    struct Config {
        void (*on_movement)(Movement movement) = nullptr;
        void (*on_lean)(float lean, bool is_standing) = nullptr;  // -1 (left) to 1 (right), 25 times a second
    };

    static MotionSensor &get_instance()
    {
        static MotionSensor instance;
        return instance;
    }

    // Starts looking for the sensor. Boards without one just don't report anything.
    bool start(const Config &config);

private:
    MotionSensor() = default;

    static void task(void *arg);
    bool open();
    bool set_up();
    bool write(uint8_t reg, uint8_t value);
    bool read(uint8_t reg, uint8_t *data, size_t size);
    void run();

    Config config_;
    void *device_ = nullptr;
    bool is_started_ = false;
};
