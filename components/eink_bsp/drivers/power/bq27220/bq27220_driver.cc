#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include "drivers/power/bq27220/bq27220_driver.h"

#define TAG "Bq27220Gauge"

static constexpr int kI2cTimeoutMs = 200;
static constexpr uint8_t kRegVoltage = 0x08;
static constexpr uint8_t kRegBatteryStatus = 0x0A;
static constexpr uint8_t kRegCurrent = 0x0C;
static constexpr uint8_t kRegRemainingCapacity = 0x10;
static constexpr uint8_t kRegFullChargeCapacity = 0x12;
static constexpr uint8_t kRegSoc = 0x2C;
static constexpr uint8_t kRegOperationStatus = 0x3A;
static constexpr uint8_t kRegDesignCapacity = 0x3C;
static constexpr uint16_t kConfigUpdate = 1u << 10;
static constexpr uint16_t kSecurityMask = 3u << 1;
static constexpr uint16_t kBatteryPresent = 1u << 3;
static constexpr uint16_t kInitializationComplete = 1u << 5;
static constexpr uint16_t kGaugingSuspended = kConfigUpdate | 1u;

static bool read_regs(const power_i2c_t *bus, uint8_t reg, uint8_t *data, size_t size) {
    return bus != nullptr &&
           power_i2c_write_read(bus, BQ27220_I2C_ADDR, reg, data, size, kI2cTimeoutMs) == ESP_OK;
}

static bool write_regs(const power_i2c_t *bus, uint8_t reg, const uint8_t *data, size_t size) {
    return bus != nullptr &&
           power_i2c_write_reg(bus, BQ27220_I2C_ADDR, reg, data, size, kI2cTimeoutMs) == ESP_OK;
}

static bool read_u16(const power_i2c_t *bus, uint8_t reg, uint16_t *out) {
    uint8_t buf[2] = {0};
    if (!read_regs(bus, reg, buf, sizeof(buf))) {
        return false;
    }
    *out = static_cast<uint16_t>(buf[0]) | (static_cast<uint16_t>(buf[1]) << 8);
    return true;
}

static bool write_word(const power_i2c_t *bus, uint8_t reg, uint16_t value) {
    uint8_t data[] = {static_cast<uint8_t>(value), static_cast<uint8_t>(value >> 8)};
    if (!write_regs(bus, reg, data, sizeof(data))) {
        return false;
    }
    vTaskDelay(pdMS_TO_TICKS(10));
    return true;
}

static bool wait_operation_status(const power_i2c_t *bus, uint16_t mask, uint16_t expected, uint16_t &status) {
    for (int i = 0; i <= 10; ++i) {
        if (i > 0) {
            vTaskDelay(pdMS_TO_TICKS(500));
        }
        if (!read_u16(bus, kRegOperationStatus, &status)) {
            return false;
        }
        if ((status & mask) == expected) {
            return true;
        }
    }
    ESP_LOGW(TAG, "operation=wait_status result=timeout mask=0x%04x expected=0x%04x actual=0x%04x",
             mask, expected, status);
    return false;
}

static bool update_data_word(const power_i2c_t *bus, uint16_t address, uint16_t value) {
    if (!write_word(bus, 0x3E, address)) {
        return false;
    }
    uint8_t block[36];
    if (!read_regs(bus, 0x3E, block, sizeof(block)) || block[0] != (address & 0xff) ||
        block[1] != (address >> 8) || block[35] < 6 || block[35] > sizeof(block)) {
        ESP_LOGW(TAG, "operation=data_word stage=read result=invalid_block address=0x%04x", address);
        return false;
    }
    uint8_t sum = 0;
    for (unsigned i = 0; i < block[35] - 2u; ++i) {
        sum += block[i];
    }
    if (static_cast<uint8_t>(sum + block[34]) != 0xff) {
        ESP_LOGW(TAG, "operation=data_word stage=read result=checksum address=0x%04x", address);
        return false;
    }
    if (((block[2] << 8) | block[3]) == value) {
        return true;
    }
    block[2] = static_cast<uint8_t>(value >> 8);
    block[3] = static_cast<uint8_t>(value);
    if (!write_regs(bus, 0x3E, block, 4)) {
        return false;
    }
    vTaskDelay(pdMS_TO_TICKS(10));
    const uint8_t checksum = 0xff - (block[0] + block[1] + block[2] + block[3]);
    if (!write_word(bus, 0x60, checksum | (6u << 8))) {
        return false;
    }
    vTaskDelay(pdMS_TO_TICKS(100));
    uint8_t verify[4];
    if (!write_word(bus, 0x3E, address) || !read_regs(bus, 0x3E, verify, sizeof(verify)) ||
        verify[0] != block[0] || verify[1] != block[1] || ((verify[2] << 8) | verify[3]) != value) {
        ESP_LOGW(TAG, "operation=data_word stage=verify result=failed address=0x%04x", address);
        return false;
    }
    return true;
}

bool bq27220_configure(const power_i2c_t *bus, uint16_t design_mah, const bsp_bq27220_nvs_hooks_t *nvs) {
    if (bus == nullptr || design_mah == 0 || design_mah > 32767) {
        return false;
    }
    constexpr uint16_t factoryCapacity = 3000;
    constexpr int configVersion = 1;
    uint16_t status = 0;
    uint16_t fcc = 0;
    uint16_t design = 0;

    if (!read_u16(bus, kRegOperationStatus, &status)) {
        return false;
    }
    if ((status & kConfigUpdate) &&
        (!write_word(bus, 0x00, 0x0092) || !wait_operation_status(bus, kConfigUpdate, 0, status))) {
        return false;
    }
    if (!(status & kInitializationComplete) &&
        !wait_operation_status(bus, kInitializationComplete, kInitializationComplete, status)) {
        return false;
    }
    if (!read_u16(bus, kRegFullChargeCapacity, &fcc) || !read_u16(bus, kRegDesignCapacity, &design)) {
        return false;
    }

    bool initialized = false;
    int version = 0;
    if (nvs != nullptr && nvs->read_state != nullptr) {
        if (!nvs->read_state(&initialized, &version, nvs->ctx)) {
            ESP_LOGW(TAG, "operation=gauge_config stage=read_init_flag result=failed");
            return false;
        }
    }

    if (version == configVersion && initialized && design == design_mah && fcc != 0 &&
        (status & (kSecurityMask | kGaugingSuspended)) == kSecurityMask) {
        ESP_LOGI(TAG, "operation=gauge_config result=retained design_mah=%u fcc_mah=%u", design, fcc);
        return true;
    }
    if (version && nvs != nullptr && nvs->invalidate_version != nullptr && !nvs->invalidate_version(nvs->ctx)) {
        ESP_LOGW(TAG, "operation=gauge_config stage=invalidate result=failed");
        return false;
    }

    const bool seed_fcc = fcc == factoryCapacity &&
                          (design == factoryCapacity || (!initialized && design == design_mah));
    ESP_LOGI(TAG, "operation=capacity action=%s design_mah=%u fcc_mah=%u",
             seed_fcc ? "initialize" : "preserve", design, fcc);

    bool access = true;
    if ((status & kSecurityMask) == kSecurityMask) {
        access = false;
        for (int i = 0; i < 17; ++i) {
            if (!write_word(bus, 0x00, 0x0414) || !write_word(bus, 0x00, 0x3672)) {
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(500));
            if (!read_u16(bus, kRegOperationStatus, &status)) {
                break;
            }
            const uint16_t security = status & kSecurityMask;
            if (security == (2u << 1) || security == (1u << 1)) {
                access = true;
                break;
            }
        }
        if (!access) {
            ESP_LOGW(TAG, "operation=gauge_config stage=unseal result=failed status=0x%04x", status);
        } else {
            ESP_LOGI(TAG, "operation=gauge_config stage=unseal result=ok status=0x%04x", status);
        }
    }
    if (access && (status & kSecurityMask) != (1u << 1)) {
        access = write_word(bus, 0x00, 0xffff) && write_word(bus, 0x00, 0xffff) &&
                 wait_operation_status(bus, kSecurityMask, 1u << 1, status);
        if (!access) {
            ESP_LOGW(TAG, "operation=gauge_config stage=full_access result=failed");
        }
    }

    const bool entered = access && write_word(bus, 0x00, 0x0090);
    if (access) {
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
    const bool updated = entered && wait_operation_status(bus, kConfigUpdate, kConfigUpdate, status) &&
                         (!seed_fcc || update_data_word(bus, 0x929D, design_mah)) &&
                         update_data_word(bus, 0x929F, design_mah) &&
                         update_data_word(bus, 0x91FD, 4400) && update_data_word(bus, 0x92A5, 100);
    const bool reinit = updated && seed_fcc;
    const bool exited = !access || (write_word(bus, 0x00, reinit ? 0x0091 : 0x0092) &&
                                    wait_operation_status(bus, kConfigUpdate, 0, status) &&
                                    (!reinit || wait_operation_status(bus, kInitializationComplete,
                                                                      kInitializationComplete, status)));
    const bool sealed = write_word(bus, 0x00, 0x0030) &&
                        wait_operation_status(bus, kSecurityMask, kSecurityMask, status);
    if (!exited || !sealed) {
        ESP_LOGE(TAG, "operation=gauge_config stage=cleanup exited=%d sealed=%d", exited, sealed);
        return false;
    }
    if (!updated) {
        return false;
    }
    if (!read_u16(bus, kRegDesignCapacity, &design) || design != design_mah ||
        !read_u16(bus, kRegFullChargeCapacity, &fcc) || !fcc || (seed_fcc && fcc != design_mah)) {
        ESP_LOGW(TAG, "operation=gauge_config stage=verify_capacity result=failed");
        return false;
    }
    if (nvs != nullptr && nvs->save_state != nullptr && !nvs->save_state(true, configVersion, nvs->ctx)) {
        ESP_LOGW(TAG, "operation=gauge_config stage=save result=failed");
        return false;
    }
    ESP_LOGI(TAG, "operation=gauge_config result=verified design_mah=%u fcc_mah=%u", design, fcc);
    return true;
}

bool bq27220_read_sample(const power_i2c_t *bus, uint16_t design_mah, bsp_bq27220_sample_t *out_sample) {
    if (bus == nullptr || out_sample == nullptr) {
        return false;
    }
    *out_sample = {};
    uint8_t data[kRegDesignCapacity - kRegVoltage + 2];
    if (!read_regs(bus, kRegVoltage, data, sizeof(data))) {
        return false;
    }
    auto word = [&](uint8_t reg) {
        const size_t offset = reg - kRegVoltage;
        return static_cast<uint16_t>(data[offset] | (static_cast<uint16_t>(data[offset + 1]) << 8));
    };
    const uint16_t mv = word(kRegVoltage);
    const uint16_t soc = word(kRegSoc);
    const uint16_t status = word(kRegOperationStatus);
    const uint16_t design = word(kRegDesignCapacity);
    const uint16_t fcc = word(kRegFullChargeCapacity);
    const bool gauging = (word(kRegBatteryStatus) & kBatteryPresent) &&
                         (status & kInitializationComplete) && !(status & kGaugingSuspended);
    const bool voltage_valid = mv >= 2500 && mv <= 5000;

    out_sample->mv = voltage_valid ? mv : 0;
    out_sample->ma = static_cast<int16_t>(word(kRegCurrent));
    out_sample->soc = soc;
    out_sample->design_mah = design;
    out_sample->full_mah = fcc;
    out_sample->remaining_mah = word(kRegRemainingCapacity);
    out_sample->status = status;
    out_sample->voltage_valid = voltage_valid;
    out_sample->gauging = gauging;
    out_sample->design_mismatch = gauging && design_mah != 0 && design != design_mah;
    out_sample->soc_valid = voltage_valid && gauging && soc <= 100 && fcc != 0 && !out_sample->design_mismatch;
    return true;
}

const bsp_bq27220_ops_t *bq27220_get_ops(void) {
    static const bsp_bq27220_ops_t s_ops = {
        .configure = bq27220_configure,
        .read_sample = bq27220_read_sample,
    };
    return &s_ops;
}
