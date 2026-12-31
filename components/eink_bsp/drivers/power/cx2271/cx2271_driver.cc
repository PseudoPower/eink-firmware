#include <limits.h>
#include <esp_log.h>
#include "drivers/power/cx2271/cx2271_driver.h"

static constexpr int kI2cTimeoutMs = 200;
static uint16_t s_sense_milliohm = 10;

static bool cx2271_can_sample(uint8_t state) {
    // 厂家确认正常计量也可能报告 Sleep，仍须通过实际采样校验。
    return state == 0x08 || state == 0x10;
}

static bool cx2271_check_active(const power_i2c_t *bus, uint8_t *out_state) {
    if (bus == nullptr) {
        return false;
    }
    uint8_t state = 0;
    if (power_i2c_write_read(bus, CX2271_I2C_ADDR, 0x09, &state, 1, kI2cTimeoutMs) != ESP_OK) {
        return false;
    }
    if (out_state != nullptr) {
        *out_state = state;
    }
    return true;
}

static bool cx2271_init_chip(const power_i2c_t *bus, uint8_t *out_state) {
    if (bus == nullptr) {
        return false;
    }
    uint8_t id = 0;
    if (power_i2c_write_read(bus, CX2271_I2C_ADDR, 0x00, &id, 1, kI2cTimeoutMs) != ESP_OK) {
        return false;
    }
    // 先确认 CX2271 身份，禁止仅凭地址 ACK 写唤醒命令。
    if (id != 0x01) {
        ESP_LOGW("Cx2271", "unexpected identity=0x%02x", id);
        return false;
    }
    uint8_t state = 0;
    if (!cx2271_check_active(bus, &state)) {
        return false;
    }
    if (out_state != nullptr) {
        *out_state = state;
    }
    if (state == 0x02) {
        // V0.0.11：先解锁，再按顺序退出 shutdown 并启动计量。
        const uint8_t commands[][2] = {{0x90, 0x00}, {0x91, 0x55}, {0x08, 0x26}, {0x08, 0x06}};
        for (const auto &command : commands) {
            if (power_i2c_write_reg(bus, CX2271_I2C_ADDR, command[0], &command[1], 1, kI2cTimeoutMs) != ESP_OK) {
                return false;
            }
        }
        return true;
    }
    return cx2271_can_sample(state);
}

static bool cx2271_read_u16_be(const power_i2c_t *bus, uint8_t reg, uint16_t *out) {
    uint8_t buf[2] = {0};
    if (bus == nullptr || out == nullptr ||
        power_i2c_write_read(bus, CX2271_I2C_ADDR, reg, buf, sizeof(buf), kI2cTimeoutMs) != ESP_OK) {
        return false;
    }
    *out = static_cast<uint16_t>((static_cast<uint16_t>(buf[0]) << 8) | buf[1]);
    return true;
}

static bool cx2271_read_voltage_mv(const power_i2c_t *bus, int32_t *out_mv) {
    uint16_t raw = 0;
    if (out_mv == nullptr || !cx2271_read_u16_be(bus, 0x02, &raw)) {
        return false;
    }
    // V0.0.11：VCELL 高两位保留，低 14 位采样结果换算为 mV。
    *out_mv = static_cast<int32_t>(((raw & 0x3fffu) * 73242u + 50000u) / 100000u);
    return true;
}

static bool cx2271_read_current_ma(const power_i2c_t *bus, int32_t *out_ma) {
    uint16_t raw = 0;
    if (out_ma == nullptr || s_sense_milliohm == 0 || !cx2271_read_u16_be(bus, 0x0e, &raw)) {
        return false;
    }
    // CURRENT 的 LSB 为 3.662µV，按板级采样电阻换算为 mA。
    const int32_t value = static_cast<int32_t>(static_cast<int16_t>(raw)) * 3662 / (s_sense_milliohm * 1000);
    if (value < INT16_MIN || value > INT16_MAX) {
        return false;
    }
    *out_ma = value;
    return true;
}

const bsp_cx2271_ops_t *cx2271_get_ops(uint16_t sense_milliohm) {
    if (sense_milliohm == 0) {
        return nullptr;
    }
    s_sense_milliohm = sense_milliohm;
    static bsp_cx2271_ops_t s_ops = {
        .i2c_addr = CX2271_I2C_ADDR,
        .sense_milliohm = 10,
        .can_sample = cx2271_can_sample,
        .check_active = cx2271_check_active,
        .init_chip = cx2271_init_chip,
        .read_voltage_mv = cx2271_read_voltage_mv,
        .read_current_ma = cx2271_read_current_ma,
    };
    s_ops.sense_milliohm = sense_milliohm;
    return &s_ops;
}
