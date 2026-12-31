#include <limits.h>
#include <stdio.h>
#include <driver/gpio.h>
#include <esp_log.h>
#include <esp_sleep.h>
#include "bsp_input.h"
#include "bsp_power.h"
#include "bsp_profile.h"
#include "boards/generic_s3_spi_epd/board_pins.h"
#include "drivers/power/bsp_power_common.h"
#include "drivers/touch/bsp_input_common.h"

namespace {

const char *TAG = "BspPowerGenericS3";

constexpr struct {
    bsp_key_t  key;
    gpio_num_t gpio;
} kWakeButtons[] = {
    {BSP_KEY_BOOT,      BSP_PIN_BTN_BOOT},
    {BSP_KEY_PAGE_PREV, BSP_PIN_BTN_PAGE_PREV},
    {BSP_KEY_PAGE_NEXT, BSP_PIN_BTN_PAGE_NEXT},
    {BSP_KEY_BACK,      BSP_PIN_BTN_BACK},
    {BSP_KEY_CONFIRM,   BSP_PIN_BTN_CONFIRM},
};

bsp_err_t generic_boot_prepare(void *ctx) {
    (void)ctx;
    gpio_hold_dis(BSP_PIN_EPD_RST);
    bsp_power_report_reset_common();
    return BSP_OK;
}

bsp_wake_reason_t generic_get_wake_reason(void *ctx) {
    (void)ctx;
    return bsp_power_get_wake_reason_common();
}

bsp_err_t generic_read_battery(void *ctx, bsp_battery_info_t *out_info) {
    (void)ctx;
    if (out_info == nullptr) {
        return BSP_ERR_INVALID_ARG;
    }
    *out_info = {};
    out_info->valid        = false;
    out_info->temp_deci_c  = INT16_MIN;
    out_info->charge_state = BSP_CHARGE_UNKNOWN;
    return BSP_ERR_NOT_SUPPORTED;
}

bsp_err_t generic_set_rail(void *ctx, bsp_power_rail_t rail, bool on) {
    (void)ctx;
    (void)rail;
    (void)on;
    return BSP_OK;
}

bsp_err_t generic_prepare_light_sleep(void *ctx) {
    (void)ctx;
    return BSP_OK;
}

bsp_err_t generic_enter_light_sleep(void *ctx,
                                    uint64_t max_sleep_us,
                                    bsp_sleep_cancel_fn_t cancel_cb,
                                    void *cancel_ctx) {
    (void)ctx;
    if (cancel_cb != nullptr && cancel_cb(cancel_ctx)) {
        return BSP_ERR_ABORTED;
    }
#if CONFIG_PM_ENABLE
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
    esp_err_t err = ESP_OK;
    for (const auto &btn : kWakeButtons) {
        gpio_wakeup_disable(btn.gpio);
        if (err == ESP_OK) {
            err = gpio_wakeup_enable(btn.gpio, GPIO_INTR_LOW_LEVEL);
        }
    }
    if (err == ESP_OK) {
        err = esp_sleep_enable_gpio_wakeup();
    }
    if (err == ESP_OK && max_sleep_us > 0u) {
        err = esp_sleep_enable_timer_wakeup(max_sleep_us);
    }
    if (err != ESP_OK) {
        for (const auto &btn : kWakeButtons) {
            gpio_wakeup_disable(btn.gpio);
        }
        return bsp_err_from_esp(err);
    }
    if (cancel_cb != nullptr && cancel_cb(cancel_ctx)) {
        for (const auto &btn : kWakeButtons) {
            gpio_wakeup_disable(btn.gpio);
        }
        esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
        return BSP_ERR_ABORTED;
    }
    fflush(stdout);
    gpio_set_level(BSP_PIN_EPD_RST, 1);
    gpio_hold_en(BSP_PIN_EPD_RST);
    err = esp_light_sleep_start();
    uint32_t wake_mask = 0u;
    for (const auto &btn : kWakeButtons) {
        if (gpio_get_level(btn.gpio) == 0) {
            wake_mask |= (1u << static_cast<unsigned>(btn.key));
        }
        gpio_wakeup_disable(btn.gpio);
    }
    bsp_input_common_record_wake_key_mask(wake_mask);
    gpio_set_level(BSP_PIN_EPD_RST, 1);
    gpio_hold_dis(BSP_PIN_EPD_RST);
    return bsp_err_from_esp(err);
#else
    (void)max_sleep_us;
    ESP_LOGW(TAG, "light sleep skipped (CONFIG_PM_ENABLE off)");
    return BSP_ERR_NOT_SUPPORTED;
#endif
}

bsp_err_t generic_resume_from_sleep(void *ctx) {
    (void)ctx;
    return BSP_OK;
}

bsp_err_t generic_prepare_power_off(void *ctx) {
    (void)ctx;
    return BSP_OK;
}

bsp_err_t generic_power_off(void *ctx) {
    (void)ctx;
    return BSP_ERR_NOT_SUPPORTED;
}

bsp_err_t generic_enter_deep_sleep(void *ctx) {
    (void)ctx;
    return bsp_power_enter_deep_sleep_gpio(BSP_PIN_BTN_BOOT, true);
}

const bsp_power_ops_t s_generic_power_ops = {
    .boot_prepare          = generic_boot_prepare,
    .get_wake_reason       = generic_get_wake_reason,
    .read_battery          = generic_read_battery,
    .set_rail              = generic_set_rail,
    .prepare_light_sleep   = generic_prepare_light_sleep,
    .enter_light_sleep     = generic_enter_light_sleep,
    .resume_from_sleep     = generic_resume_from_sleep,
    .prepare_power_off     = generic_prepare_power_off,
    .power_off             = generic_power_off,
    .enter_deep_sleep      = generic_enter_deep_sleep,
    .set_charge_current_ma = nullptr,
    .set_cpu_freq_mhz      = bsp_power_set_cpu_freq_mhz,
    .get_cpu_freq_mhz      = bsp_power_get_cpu_freq_mhz,
};

bsp_power_t s_generic_power = {
    .ops = &s_generic_power_ops,
    .ctx = nullptr,
};

}  // namespace

extern "C" bsp_err_t bsp_board_init(void) {
    return BSP_OK;
}

extern "C" bsp_power_t *bsp_power_get(void) {
    return &s_generic_power;
}
