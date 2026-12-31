#include <limits.h>
#include <stdio.h>
#include <driver/gpio.h>
#include <driver/uart.h>
#include <esp_log.h>
#include <esp_sleep.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include "bsp_power.h"
#include "bsp_profile.h"
#include "boards/metalio_eink4_lite/board_pins.h"
#include "drivers/bus/peripheral_i2c_bus.h"
#include "drivers/power/adc_charge/adc_charge.h"
#include "drivers/power/bsp_power_common.h"

static const char *TAG = "BspPower397Lite";

static bsp_err_t lite_boot_prepare(void *ctx) {
    (void)ctx;
    bsp_power_report_reset_common();
    gpio_config_t config = {};
    config.pin_bit_mask = 1ULL << BSP_PIN_POWER_OFF;
    config.mode = GPIO_MODE_OUTPUT;
    // 先预置空闲高电平，再启用输出，避免启动时产生关机低脉冲。
    esp_err_t result = gpio_set_level(BSP_PIN_POWER_OFF, 1);
    if (result == ESP_OK) {
        result = gpio_config(&config);
    }
    if (result != ESP_OK) {
        ESP_LOGE(TAG, "operation=boot stage=power_pulse_gpio code=%d", static_cast<int>(result));
        return bsp_err_from_esp(result);
    }
    return BSP_OK;
}

static bsp_wake_reason_t lite_get_wake_reason(void *ctx) {
    (void)ctx;
    return bsp_power_get_wake_reason_common();
}

static bsp_err_t lite_read_battery(void *ctx, bsp_battery_info_t *out_info) {
    (void)ctx;
    if (out_info == nullptr) {
        return BSP_ERR_INVALID_ARG;
    }
    *out_info = {};
    out_info->temp_deci_c = INT16_MIN;
    out_info->charge_state = bsp_adc_charge_get_state();
    out_info->usb_present = (out_info->charge_state == BSP_CHARGE_CHARGING ||
                             out_info->charge_state == BSP_CHARGE_FULL);

    uint16_t mv = 0;
    int16_t ma = 0;
    if (bsp_power_read_gauge_voltage_current(&mv, &ma)) {
        out_info->voltage_mv = mv;
        out_info->current_ma = ma;
    }
    int level = 0;
    bool charging = false;
    bool discharging = false;
    if (bsp_power_get_cached_battery_level(&level, &charging, &discharging)) {
        out_info->valid = true;
        out_info->percent = static_cast<uint8_t>(level < 0 ? 0 : (level > 100 ? 100 : level));
    }
    return out_info->valid ? BSP_OK : BSP_ERR_INVALID_STATE;
}

static bsp_err_t lite_set_rail(void *ctx, bsp_power_rail_t rail, bool on) {
    (void)ctx;
    const bsp_power_board_hooks_t *hooks = bsp_power_get_board_hooks();
    if (hooks != nullptr && hooks->set_rail != nullptr) {
        return hooks->set_rail(rail, on);
    }
    return BSP_OK;
}

static bsp_err_t lite_prepare_light_sleep(void *ctx) {
    (void)ctx;
    const bsp_power_board_hooks_t *hooks = bsp_power_get_board_hooks();
    if (hooks != nullptr && hooks->prepare_light_sleep != nullptr) {
        return hooks->prepare_light_sleep();
    }
    return BSP_OK;
}

static bsp_err_t lite_enter_light_sleep(void *ctx, uint64_t max_sleep_us,
                                        bsp_sleep_cancel_fn_t cancel_cb, void *cancel_ctx) {
    (void)ctx;
    if (cancel_cb != nullptr && cancel_cb(cancel_ctx)) {
        return BSP_ERR_ABORTED;
    }
    const bsp_power_board_hooks_t *hooks = bsp_power_get_board_hooks();
    if (hooks != nullptr && hooks->light_sleep_cycle != nullptr) {
        return hooks->light_sleep_cycle(max_sleep_us, cancel_cb, cancel_ctx);
    }
#if CONFIG_PM_ENABLE
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
    gpio_wakeup_disable(BSP_PIN_BOOT_BTN);
    gpio_wakeup_disable(BSP_PIN_POWER_BTN);
    esp_err_t err = gpio_wakeup_enable(BSP_PIN_POWER_BTN, GPIO_INTR_LOW_LEVEL);
    if (err == ESP_OK) {
        err = esp_sleep_enable_gpio_wakeup();
    }
    if (err == ESP_OK && max_sleep_us > 0) {
        err = esp_sleep_enable_timer_wakeup(max_sleep_us);
    }
    if (err != ESP_OK) {
        return bsp_err_from_esp(err);
    }
    if (cancel_cb != nullptr && cancel_cb(cancel_ctx)) {
        gpio_wakeup_disable(BSP_PIN_POWER_BTN);
        esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
        return BSP_ERR_ABORTED;
    }
    fflush(stdout);
#if defined(CONFIG_ESP_CONSOLE_UART_NUM) && (CONFIG_ESP_CONSOLE_UART_NUM >= 0)
    uart_wait_tx_idle_polling(static_cast<uart_port_t>(CONFIG_ESP_CONSOLE_UART_NUM));
#endif
    err = esp_light_sleep_start();
    gpio_wakeup_disable(BSP_PIN_POWER_BTN);
    return bsp_err_from_esp(err);
#else
    (void)max_sleep_us;
    ESP_LOGW(TAG, "light sleep skipped (CONFIG_PM_ENABLE off)");
    return BSP_ERR_NOT_SUPPORTED;
#endif
}

static bsp_err_t lite_resume_from_sleep(void *ctx) {
    (void)ctx;
    const bsp_power_board_hooks_t *hooks = bsp_power_get_board_hooks();
    if (hooks != nullptr && hooks->resume_from_sleep != nullptr) {
        return hooks->resume_from_sleep();
    }
    return BSP_OK;
}

static bsp_err_t lite_prepare_power_off(void *ctx) {
    (void)ctx;
    const bsp_power_board_hooks_t *hooks = bsp_power_get_board_hooks();
    if (hooks != nullptr && hooks->prepare_power_off != nullptr) {
        return hooks->prepare_power_off();
    }
    return BSP_OK;
}

static bsp_err_t lite_power_off(void *ctx) {
    (void)ctx;
    const esp_err_t high = gpio_set_level(BSP_PIN_POWER_OFF, 1);
    if (high != ESP_OK) {
        ESP_LOGE(TAG, "operation=power_off stage=pulse_high code=%d", static_cast<int>(high));
        return bsp_err_from_esp(high);
    }
    vTaskDelay(pdMS_TO_TICKS(100));
    const esp_err_t low = gpio_set_level(BSP_PIN_POWER_OFF, 0);
    if (low != ESP_OK) {
        ESP_LOGE(TAG, "operation=power_off stage=pulse_low code=%d", static_cast<int>(low));
    }
    return bsp_err_from_esp(low);
}

static bsp_err_t lite_enter_deep_sleep(void *ctx) {
    (void)ctx;
    return bsp_power_enter_deep_sleep_gpio(BSP_PIN_POWER_BTN, true);
}

static const bsp_power_ops_t s_lite_power_ops = {
    .boot_prepare          = lite_boot_prepare,
    .get_wake_reason       = lite_get_wake_reason,
    .read_battery          = lite_read_battery,
    .set_rail              = lite_set_rail,
    .prepare_light_sleep   = lite_prepare_light_sleep,
    .enter_light_sleep     = lite_enter_light_sleep,
    .resume_from_sleep     = lite_resume_from_sleep,
    .prepare_power_off     = lite_prepare_power_off,
    .power_off             = lite_power_off,
    .enter_deep_sleep      = lite_enter_deep_sleep,
    .set_charge_current_ma = nullptr,
    .set_cpu_freq_mhz      = bsp_power_set_cpu_freq_mhz,
    .get_cpu_freq_mhz      = bsp_power_get_cpu_freq_mhz,
};

static bsp_power_t s_lite_power = {
    .ops = &s_lite_power_ops,
    .ctx = nullptr,
};

extern "C" bsp_err_t bsp_board_init(void) {
    const esp_err_t i2c_err = PeripheralI2cBus_Init(BSP_PIN_I2C_SDA, BSP_PIN_I2C_SCL);
    if (i2c_err != ESP_OK) {
        return bsp_err_from_esp(i2c_err);
    }
    (void)bsp_adc_charge_init(BSP_PIN_CHARGE_STAT, BSP_PIN_CHARGE_DONE, BSP_CHARGE_USB_ABSENT_MAX_MV);
    return BSP_OK;
}

extern "C" bsp_power_t *bsp_power_get(void) {
    return &s_lite_power;
}

extern "C" const bsp_charger_ops_t *bsp_charger_get_ops(void) {
    return nullptr;
}

extern "C" const bsp_bq27220_ops_t *bsp_bq27220_get_ops(void) {
    return nullptr;
}

extern "C" const bsp_cx2271_ops_t *bsp_cx2271_get_ops(void) {
    return nullptr;
}

extern "C" const bsp_adc_charge_ops_t *bsp_adc_charge_get_ops(void) {
    return bsp_adc_charge_get_driver_ops(BSP_PIN_CHARGE_STAT, BSP_PIN_CHARGE_DONE, BSP_CHARGE_USB_ABSENT_MAX_MV);
}
