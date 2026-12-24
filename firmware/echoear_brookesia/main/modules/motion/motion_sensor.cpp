#include "motion_sensor.hpp"

#include <algorithm>
#include <cstring>
#include "driver/i2c_master.h"
#include "esp_board_manager.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "bmi270_setup.h"

namespace {

constexpr const char *TAG = "Motion";
constexpr const char *BUS = "i2c_master";
constexpr uint8_t ADDRESS = 0x68;
constexpr int TIMEOUT_MS = 50;
constexpr uint32_t STACK_BYTES = 6 * 1024;

constexpr uint8_t REG_CHIP_ID = 0x00;
constexpr uint8_t REG_DATA = 0x0C;
constexpr uint8_t REG_INTERNAL_STATUS = 0x21;
constexpr uint8_t REG_ACC_CONF = 0x40;
constexpr uint8_t REG_ACC_RANGE = 0x41;
constexpr uint8_t REG_GYR_CONF = 0x42;
constexpr uint8_t REG_GYR_RANGE = 0x43;
constexpr uint8_t REG_INIT_CTRL = 0x59;
constexpr uint8_t REG_INIT_ADDR_0 = 0x5B;
constexpr uint8_t REG_INIT_ADDR_1 = 0x5C;
constexpr uint8_t REG_INIT_DATA = 0x5E;
constexpr uint8_t REG_PWR_CONF = 0x7C;
constexpr uint8_t REG_PWR_CTRL = 0x7D;
constexpr uint8_t REG_CMD = 0x7E;
constexpr uint8_t CHIP_ID = 0x24;

constexpr float PUSH_UNIT = 8.0F / 32768.0F;     // +-8 g
constexpr float TURN_UNIT = 1000.0F / 32768.0F;  // +-1000 degrees a second

} // namespace

bool MotionSensor::start(const Config &config)
{
    if (is_started_) {
        return true;
    }
    config_ = config;
    is_started_ = xTaskCreatePinnedToCoreWithCaps(
                      task, "Motion", STACK_BYTES, this, 3, nullptr, tskNO_AFFINITY, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT
                  ) == pdPASS;
    if (!is_started_) {
        ESP_LOGE(TAG, "Failed to start the motion task");
    }
    return is_started_;
}

bool MotionSensor::write(uint8_t reg, uint8_t value)
{
    const uint8_t message[] = {reg, value};
    return i2c_master_transmit(static_cast<i2c_master_dev_handle_t>(device_), message, sizeof(message), TIMEOUT_MS) == ESP_OK;
}

bool MotionSensor::read(uint8_t reg, uint8_t *data, size_t size)
{
    return i2c_master_transmit_receive(
               static_cast<i2c_master_dev_handle_t>(device_), &reg, 1, data, size, TIMEOUT_MS
           ) == ESP_OK;
}

bool MotionSensor::open()
{
    if (device_) {
        return true;
    }
    void *bus = nullptr;
    if (esp_board_manager_get_periph_handle(BUS, &bus) != ESP_OK || !bus) {
        return false;
    }
    if (i2c_master_probe(static_cast<i2c_master_bus_handle_t>(bus), ADDRESS, TIMEOUT_MS) != ESP_OK) {
        return false;
    }
    i2c_device_config_t config = {};
    config.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    config.device_address = ADDRESS;
    config.scl_speed_hz = 400000;
    i2c_master_dev_handle_t device = nullptr;
    if (i2c_master_bus_add_device(static_cast<i2c_master_bus_handle_t>(bus), &config, &device) != ESP_OK) {
        return false;
    }
    device_ = device;
    return true;
}

// The start-up steps from Bosch's data sheet. Without its setup data, the sensor doesn't measure.
bool MotionSensor::set_up()
{
    uint8_t id = 0;
    if (!read(REG_CHIP_ID, &id, 1) || id != CHIP_ID) {
        ESP_LOGW(TAG, "Unexpected chip number 0x%02x", id);
        return false;
    }
    write(REG_CMD, 0xB6);  // restart
    vTaskDelay(pdMS_TO_TICKS(10));
    read(REG_CHIP_ID, &id, 1);
    if (!write(REG_PWR_CONF, 0x00)) {
        return false;
    }
    vTaskDelay(pdMS_TO_TICKS(2));

    static_assert(sizeof(BMI270_SETUP) % 2 == 0);
    constexpr size_t PIECE = 32;
    bool is_good = write(REG_INIT_CTRL, 0x00);
    for (size_t at = 0; is_good && at < sizeof(BMI270_SETUP); at += PIECE) {
        const size_t size = std::min(PIECE, sizeof(BMI270_SETUP) - at);
        uint8_t message[1 + PIECE] = {REG_INIT_DATA};
        std::memcpy(message + 1, BMI270_SETUP + at, size);
        is_good = write(REG_INIT_ADDR_0, (at / 2) & 0x0F) && write(REG_INIT_ADDR_1, (at / 2) >> 4) &&
                  i2c_master_transmit(
                      static_cast<i2c_master_dev_handle_t>(device_), message, 1 + size, TIMEOUT_MS
                  ) == ESP_OK;
    }
    is_good = is_good && write(REG_INIT_CTRL, 0x01);
    uint8_t status = 0;
    for (int i = 0; is_good && i < 10 && (status & 0x0F) != 1; i++) {
        vTaskDelay(pdMS_TO_TICKS(20));
        is_good = read(REG_INTERNAL_STATUS, &status, 1);
    }
    if (!is_good || (status & 0x0F) != 1) {
        ESP_LOGW(TAG, "The sensor refused its setup data (status 0x%02x)", status);
        return false;
    }
    // Both 100 times a second, filtered. +-8 g and +-1000 degrees a second.
    return write(REG_ACC_CONF, 0xA8) && write(REG_ACC_RANGE, 0x02) && write(REG_GYR_CONF, 0xE8) &&
           write(REG_GYR_RANGE, 0x01) && write(REG_PWR_CTRL, 0x0E) && write(REG_PWR_CONF, 0x02);
}

void MotionSensor::run()
{
    MotionSense sense;
    bool was_standing = false;
    int failures = 0;
    uint32_t count = 0;
    TickType_t wake = xTaskGetTickCount();
    while (failures < 100) {
        if (xTaskDelayUntil(&wake, pdMS_TO_TICKS(10)) == pdFALSE) {
            wake = xTaskGetTickCount();  // it was held up: don't try to catch up
        }
        uint8_t raw[12];
        if (!read(REG_DATA, raw, sizeof(raw))) {
            failures++;
            continue;
        }
        failures = 0;
        const auto value = [&raw](int i) {
            return static_cast<float>(static_cast<int16_t>(raw[2 * i] | (raw[2 * i + 1] << 8)));
        };
        const MotionSense::Vec push{value(0) * PUSH_UNIT, value(1) * PUSH_UNIT, value(2) * PUSH_UNIT};
        const MotionSense::Vec turn{value(3) * TURN_UNIT, value(4) * TURN_UNIT, value(5) * TURN_UNIT};
        const Movement movement = sense.feed(push, turn, static_cast<uint64_t>(esp_timer_get_time() / 1000));
        if (movement != Movement::None) {
            ESP_LOGI(TAG, "%s", name_of(movement));
            if (config_.on_movement) {
                config_.on_movement(movement);
            }
        }
        if (sense.is_standing() && !was_standing) {
            const auto &up = sense.rest_up();
            ESP_LOGI(TAG, "Standing still. Up is (%.2f, %.2f, %.2f)", up.x, up.y, up.z);
        }
        was_standing = sense.is_standing();
        if (++count % 4 == 0 && config_.on_lean) {
            config_.on_lean(sense.lean(), sense.is_standing());
        }
    }
}

void MotionSensor::task(void *arg)
{
    auto *self = static_cast<MotionSensor *>(arg);
    for (int tries = 0; tries < 5; tries++) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        if (self->open() && self->set_up()) {
            ESP_LOGI(TAG, "Ready");
            tries = 0;
            self->run();
            ESP_LOGW(TAG, "The sensor stopped answering, starting it again");
        }
    }
    ESP_LOGW(TAG, "No motion sensor, so the face won't react to movement");
    vTaskDeleteWithCaps(nullptr);
}
