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
#include "boards/metalio_eink4/board_pins.h"
#include "drivers/bus/peripheral_i2c_bus.h"
#include "drivers/io_expander/tca95xx/tca95xx_driver.h"
#include "drivers/power/bq27220/bq27220_driver.h"
#include "drivers/power/bsp_power_common.h"
#include "drivers/power/cx25601n/cx25601n.h"

static const char *TAG = "BspPower397";

static bsp_err_t eink4_boot_prepare(void *ctx) {
    (void)ctx;
    bsp_power_report_reset_common();
    return BSP_OK;
}

static bsp_wake_reason_t eink4_get_wake_reason(void *ctx) {
    (void)ctx;
    return bsp_power_get_wake_reason_common();
}

static bsp_err_t eink4_read_battery(void *ctx, bsp_battery_info_t *out_info) {
    (void)ctx;
    if (out_info == nullptr) {
        return BSP_ERR_INVALID_ARG;
    }
    *out_info = {};
    out_info->temp_deci_c = INT16_MIN;
    out_info->charge_state = BSP_CHARGE_UNKNOWN;

    uint16_t mv = 0;
    int16_t ma = 0;
    const bool have_vi = bsp_power_read_gauge_voltage_current(&mv, &ma);
    int level = 0;
    bool charging = false;
    bool discharging = false;
    const bool have_level = bsp_power_get_cached_battery_level(&level, &charging, &discharging);

    if (have_vi) {
        out_info->voltage_mv = mv;
        out_info->current_ma = ma;
    }
    if (have_level) {
        out_info->valid = true;
        out_info->percent = static_cast<uint8_t>(level < 0 ? 0 : (level > 100 ? 100 : level));
        if (charging) {
            out_info->charge_state = BSP_CHARGE_CHARGING;
        } else if (discharging) {
            out_info->charge_state = BSP_CHARGE_DISCHARGING;
        } else if (out_info->percent >= 100) {
            out_info->charge_state = BSP_CHARGE_FULL;
        }
    }

    if (cx25601n_is_ready()) {
        uint8_t vbus = 0;
        uint8_t stat = 0;
        const bool have_vbus = (cx25601n_get_vbus_stat(&vbus) == ESP_OK);
        const bool have_stat = (cx25601n_get_chrg_stat(&stat) == ESP_OK);
        const bool active = have_stat && (stat == CX25601N_CHG_STAT_CC || stat == CX25601N_CHG_STAT_CV ||
                                          stat == CX25601N_CHG_STAT_TOPOFF);
        out_info->usb_present = (have_vbus && vbus != 0) || active || charging;
        if (active) {
            out_info->charge_state = BSP_CHARGE_CHARGING;
        }
    }
    return out_info->valid ? BSP_OK : BSP_ERR_INVALID_STATE;
}

static bsp_err_t eink4_set_rail(void *ctx, bsp_power_rail_t rail, bool on) {
    (void)ctx;
    const bsp_power_board_hooks_t *hooks = bsp_power_get_board_hooks();
    if (hooks != nullptr && hooks->set_rail != nullptr) {
        return hooks->set_rail(rail, on);
    }
    if (rail == BSP_RAIL_SCREEN) {
        return bsp_err_from_esp(Tca95xx_SetPinLevel(BSP_TCA_PIN_SCREEN_SOCKET_PWR, on));
    }
    if (rail == BSP_RAIL_PERIPH) {
        return bsp_err_from_esp(Tca95xx_SetPinLevel(BSP_TCA_PIN_MAIN_PWR, on));
    }
    return BSP_OK;
}

static bsp_err_t eink4_prepare_light_sleep(void *ctx) {
    (void)ctx;
    const bsp_power_board_hooks_t *hooks = bsp_power_get_board_hooks();
    if (hooks != nullptr && hooks->prepare_light_sleep != nullptr) {
        return hooks->prepare_light_sleep();
    }
    return BSP_OK;
}

static bsp_err_t eink4_enter_light_sleep(void *ctx, uint64_t max_sleep_us,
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
    gpio_wakeup_disable(BSP_PIN_IOEXP_INT);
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
    gpio_set_level(BSP_PIN_EPD_RST, 1);
    gpio_hold_en(BSP_PIN_EPD_RST);
    cx25601n_vreg_suspend_for_sleep();
    err = esp_light_sleep_start();
    cx25601n_vreg_resume_after_sleep();
    gpio_wakeup_disable(BSP_PIN_POWER_BTN);
    gpio_set_level(BSP_PIN_EPD_RST, 1);
    gpio_hold_dis(BSP_PIN_EPD_RST);
    return bsp_err_from_esp(err);
#else
    (void)max_sleep_us;
    ESP_LOGW(TAG, "light sleep skipped (CONFIG_PM_ENABLE off)");
    return BSP_ERR_NOT_SUPPORTED;
#endif
}

static bsp_err_t eink4_resume_from_sleep(void *ctx) {
    (void)ctx;
    const bsp_power_board_hooks_t *hooks = bsp_power_get_board_hooks();
    if (hooks != nullptr && hooks->resume_from_sleep != nullptr) {
        return hooks->resume_from_sleep();
    }
    return Tca95xx_IsReady() ? bsp_err_from_esp(Tca95xx_SetPinLevel(BSP_TCA_PIN_MAIN_PWR, true)) : BSP_OK;
}

static bsp_err_t eink4_prepare_power_off(void *ctx) {
    (void)ctx;
    const bsp_power_board_hooks_t *hooks = bsp_power_get_board_hooks();
    if (hooks != nullptr && hooks->prepare_power_off != nullptr) {
        return hooks->prepare_power_off();
    }
    if (!Tca95xx_IsReady()) {
        return BSP_ERR_INVALID_STATE;
    }
    const esp_err_t err_main = Tca95xx_SetPinLevel(BSP_TCA_PIN_MAIN_PWR, true);
    const esp_err_t err_sock = Tca95xx_SetPinLevel(BSP_TCA_PIN_SCREEN_SOCKET_PWR, true);
    return bsp_err_from_esp(err_sock != ESP_OK ? err_sock : err_main);
}

static bsp_err_t eink4_power_off(void *ctx) {
    (void)ctx;
    const bsp_power_board_hooks_t *hooks = bsp_power_get_board_hooks();
    if (hooks != nullptr && hooks->power_off != nullptr) {
        return hooks->power_off();
    }
    if (!Tca95xx_IsReady()) {
        return BSP_ERR_INVALID_STATE;
    }
    const esp_err_t high = Tca95xx_SetPinLevel(BSP_TCA_PIN_PWR_KEY_PULSE, true);
    vTaskDelay(pdMS_TO_TICKS(100));
    const esp_err_t low = Tca95xx_SetPinLevel(BSP_TCA_PIN_PWR_KEY_PULSE, false);
    return bsp_err_from_esp(high != ESP_OK ? high : low);
}

static bsp_err_t eink4_enter_deep_sleep(void *ctx) {
    (void)ctx;
    return bsp_power_enter_deep_sleep_gpio(BSP_PIN_POWER_BTN, true);
}

static bsp_err_t eink4_set_charge_current_ma(void *ctx, uint16_t ma) {
    (void)ctx;
    return bsp_err_from_esp(cx25601n_set_ichg_ma(ma));
}

static const bsp_power_ops_t s_eink4_power_ops = {
    .boot_prepare          = eink4_boot_prepare,
    .get_wake_reason       = eink4_get_wake_reason,
    .read_battery          = eink4_read_battery,
    .set_rail              = eink4_set_rail,
    .prepare_light_sleep   = eink4_prepare_light_sleep,
    .enter_light_sleep     = eink4_enter_light_sleep,
    .resume_from_sleep     = eink4_resume_from_sleep,
    .prepare_power_off     = eink4_prepare_power_off,
    .power_off             = eink4_power_off,
    .enter_deep_sleep      = eink4_enter_deep_sleep,
    .set_charge_current_ma = eink4_set_charge_current_ma,
    .set_cpu_freq_mhz      = bsp_power_set_cpu_freq_mhz,
    .get_cpu_freq_mhz      = bsp_power_get_cpu_freq_mhz,
};

static bsp_power_t s_eink4_power = {
    .ops = &s_eink4_power_ops,
    .ctx = nullptr,
};

extern "C" bsp_err_t bsp_board_init(void) {
    return bsp_err_from_esp(PeripheralI2cBus_Init(BSP_PIN_I2C_SDA, BSP_PIN_I2C_SCL));
}

extern "C" bsp_power_t *bsp_power_get(void) {
    return &s_eink4_power;
}

extern "C" const bsp_charger_ops_t *bsp_charger_get_ops(void) {
    return cx25601n_get_ops();
}

extern "C" const bsp_bq27220_ops_t *bsp_bq27220_get_ops(void) {
    return bq27220_get_ops();
}

extern "C" const bsp_cx2271_ops_t *bsp_cx2271_get_ops(void) {
    return nullptr;
}

extern "C" const bsp_adc_charge_ops_t *bsp_adc_charge_get_ops(void) {
    return nullptr;
}
