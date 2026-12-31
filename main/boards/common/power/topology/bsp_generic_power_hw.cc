/**
 * @file bsp_generic_power_hw.cc
 * @brief Pure-BSP power_hw topology bridge for non-Metalio boards.
 *
 * Delegates all hardware power, wake, and storage parking directly to
 * bsp_power_get(), bsp_input_get(), and SdCardManager, without referencing
 * Metalio IO expanders, cellular modems, or audio amplifiers.
 *
 * Also supplies weak no-op fallbacks for legacy Metalio I2C/RTC/IMU symbols
 * still referenced by shared main/ code so boards without those chips compile
 * with zero I2C/RTC/IMU drivers in libeink_bsp.a.
 */

#include <esp_err.h>
#include <esp_log.h>
#include "bsp_input.h"
#include "bsp_power.h"
#include "bsp_profile.h"
#include "boards/common/input/input.h"
#include "boards/common/power/power_hw.h"
#include "boards/common/storage/SdCardManager.hpp"
#include "boards/common/storage/sd_access.h"
#include "drivers/bus/power_i2c.h"
#include "drivers/power/bsp_power_common.h"
#include "drivers/rtc/pcf8563/pcf8563.h"
#include "drivers/sensor/sc7a20h/sc7a20h.h"
#include "drivers/touch/bsp_input_common.h"

static constexpr const char* TAG = "BspGenericPowerHw";
static bool s_sd_parked = false;
static bool s_main_rail_on = true;

void power_hw_register_topology_hooks(void) {
    /* Generic BSP boards execute directly via bsp_power_get(); no legacy transition hooks needed. */
}

esp_err_t power_hw_sleep_init(void) {
    return ESP_OK;
}

void power_hw_report_sleep_reset(void) {
    bsp_power_report_reset_common();
}

esp_err_t power_hw_pa_set(bool /*on*/) {
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t power_hw_cellular_voice_route_set(bool /*cellular*/) {
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t power_hw_bt_power_reset(void) {
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t power_hw_main_rail_set(bool on) {
    bsp_power_t* pwr = bsp_power_get();
    if (pwr != nullptr && pwr->ops != nullptr && pwr->ops->set_rail != nullptr) {
        const bsp_err_t err = pwr->ops->set_rail(pwr->ctx, BSP_RAIL_PERIPH, on);
        if (err != BSP_OK) {
            return ESP_FAIL;
        }
    }
    s_main_rail_on = on;
    return ESP_OK;
}

bool power_hw_main_rail_is_on(void) {
    return s_main_rail_on;
}

bool power_hw_main_rail_is_known(void) {
    return true;
}

esp_err_t power_hw_sd_park(void) {
    if (s_sd_parked || !bsp_has_cap(BSP_CAP_SD_CARD)) {
        return ESP_OK;
    }
    if (!SdAccessIsIdle()) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!SdCardManager::GetInstance().ParkForSleep()) {
        ESP_LOGE(TAG, "standby SD park failed");
        return ESP_FAIL;
    }
    s_sd_parked = true;
    return ESP_OK;
}

esp_err_t power_hw_sd_restore(void) {
    if (!s_sd_parked || !bsp_has_cap(BSP_CAP_SD_CARD)) {
        return ESP_OK;
    }
    if (!SdCardManager::GetInstance().RestoreFromSleep()) {
        ESP_LOGE(TAG, "standby SD restore failed");
        return ESP_FAIL;
    }
    s_sd_parked = false;
    return ESP_OK;
}

uint32_t power_hw_take_key_wake_latch(void) {
    uint32_t bsp_mask = 0u;
    if (bsp_input_t* inp = bsp_input_get();
        inp != nullptr && inp->ops != nullptr && inp->ops->take_wake_key_mask != nullptr) {
        bsp_mask = inp->ops->take_wake_key_mask(inp->ctx);
    } else {
        bsp_mask = bsp_input_common_take_wake_key_mask();
    }
    uint32_t legacy = 0u;
    if (bsp_mask & ((1u << BSP_KEY_BOOT) | (1u << BSP_KEY_CONFIRM))) {
        legacy |= (1u << InputKeyBoot);
    }
    if (bsp_mask & (1u << BSP_KEY_POWER)) {
        legacy |= (1u << InputKeyPower);
    }
    if (bsp_mask & ((1u << BSP_KEY_VOL_UP) | (1u << BSP_KEY_PAGE_PREV) | (1u << BSP_KEY_BACK))) {
        legacy |= (1u << InputKeyVolumeUp);
    }
    if (bsp_mask & ((1u << BSP_KEY_VOL_DOWN) | (1u << BSP_KEY_PAGE_NEXT))) {
        legacy |= (1u << InputKeyVolumeDown);
    }
    return legacy;
}

/*
 * Weak fallbacks for legacy Metalio I2C/RTC/IMU drivers when the active
 * non-Metalio board does not link those drivers in libeink_bsp.a.
 */
extern "C" {

__attribute__((weak)) esp_err_t power_i2c_probe(const power_i2c_t* /*bus*/, uint8_t /*addr_7bit*/,
                                                int /*timeout_ms*/) {
    return ESP_ERR_NOT_SUPPORTED;
}

__attribute__((weak)) esp_err_t power_i2c_write_reg(const power_i2c_t* /*bus*/, uint8_t /*addr_7bit*/, uint8_t /*reg*/,
                                                    const uint8_t* /*data*/, size_t /*len*/, int /*timeout_ms*/) {
    return ESP_ERR_NOT_SUPPORTED;
}

__attribute__((weak)) esp_err_t power_i2c_write_read(const power_i2c_t* /*bus*/, uint8_t /*addr_7bit*/, uint8_t /*reg*/,
                                                     uint8_t* /*data*/, size_t /*len*/, int /*timeout_ms*/) {
    return ESP_ERR_NOT_SUPPORTED;
}

}  // extern "C"

__attribute__((weak)) bool Pcf8563::Begin(const power_i2c_t* /*bus*/, uint8_t /*addr*/) {
    return false;
}

__attribute__((weak)) bool Pcf8563::GetTime(struct tm& /*out*/, bool* valid) {
    if (valid != nullptr) {
        *valid = false;
    }
    return false;
}

__attribute__((weak)) bool Pcf8563::SetTime(const struct tm& /*in*/) {
    return false;
}

__attribute__((weak)) bool Sc7a20h::Begin(const power_i2c_t* /*bus*/, uint8_t /*addr*/) {
    return false;
}

__attribute__((weak)) bool Sc7a20h::ReadAccelMg(int& /*ax*/, int& /*ay*/, int& /*az*/) {
    return false;
}

__attribute__((weak)) bool Sc7a20h::ReadAndClearAoi1(void) {
    return false;
}

__attribute__((weak)) void Sc7a20h::Deinit(void) {}

__attribute__((weak)) bool Sc7a20h::SilenceSharedInt(const power_i2c_t* /*bus*/, uint8_t /*addr*/) {
    return false;
}
