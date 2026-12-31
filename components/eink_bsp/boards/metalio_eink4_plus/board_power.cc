#include <limits.h>
#include <stdio.h>
#include <driver/gpio.h>
#include <esp_log.h>
#include <esp_private/periph_ctrl.h>
#include <esp_sleep.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <hal/gpio_ll.h>
#include <hal/uhci_ll.h>
#include "bsp_power.h"
#include "bsp_profile.h"
#include "boards/metalio_eink4_plus/board_pins.h"
#include "drivers/bus/shared_i2c_bus.h"
#include "drivers/io_expander/pca9555/pca9555.h"
#include "drivers/power/bq27220/bq27220_driver.h"
#include "drivers/power/bsp_power_common.h"
#include "drivers/power/cx2271/cx2271_driver.h"
#include "drivers/power/cx25601n/cx25601n.h"
#include "soc/esp32s31/s31_sleep.h"

static const char *TAG = "BspPower470";

static void release_boot_holds(void) {
    static bool s_peripherals_cleared = false;
    if (!s_peripherals_cleared) {
        const gpio_num_t irq_pins[] = {
            BSP_PIN_CELL_SRDY,
            BSP_PIN_IOEXP_INT,
            BSP_PIN_TOUCH_INT,
            BSP_PIN_BOOT_BTN,
        };
        uint64_t retained = 0;
        for (gpio_num_t pin : irq_pins) {
            if (GPIO.pin[pin].int_ena != 0) {
                retained |= 1ULL << pin;
            }
            ESP_ERROR_CHECK(gpio_intr_disable(pin));
            ESP_ERROR_CHECK(gpio_wakeup_disable(pin));
            ESP_ERROR_CHECK(gpio_set_intr_type(pin, GPIO_INTR_DISABLE));
            if (pin < 32) {
                gpio_ll_clear_intr_status(&GPIO, 1U << pin);
            } else {
                gpio_ll_clear_intr_status_high(&GPIO, 1U << (pin - 32));
            }
        }
        PERIPH_RCC_ATOMIC() {
            for (int i = 0; i < UHCI_LL_NUM; ++i) {
                uhci_ll_enable_bus_clock(i, true);
                uhci_ll_reset_register(i);
                uhci_ll_enable_bus_clock(i, false);
            }
        }
        if (retained != 0) {
            ESP_LOGW(TAG, "boot: cleared retained GPIO interrupt mask=0x%llx",
                     static_cast<unsigned long long>(retained));
        }
        s_peripherals_cleared = true;
    }

    static const gpio_num_t kHoldPins[] = {
        BSP_PIN_EPD_D0,    BSP_PIN_EPD_D1,    BSP_PIN_EPD_D2,   BSP_PIN_EPD_D3,
        BSP_PIN_EPD_D4,    BSP_PIN_EPD_D5,    BSP_PIN_EPD_D6,   BSP_PIN_EPD_D7,
        BSP_PIN_EPD_XCL,   BSP_PIN_EPD_XLE,   BSP_PIN_EPD_XOE,  BSP_PIN_EPD_XSTL,
        BSP_PIN_EPD_SPV,   BSP_PIN_EPD_CKV,   BSP_PIN_EPD_MODE, BSP_PIN_EPD_BORDER,
        BSP_PIN_SDMMC_CLK, BSP_PIN_SDMMC_CMD, BSP_PIN_SDMMC_D0, BSP_PIN_SDMMC_D1,
        BSP_PIN_SDMMC_D2,  BSP_PIN_SDMMC_D3,  BSP_PIN_I2C_SDA,  BSP_PIN_I2C_SCL,
        BSP_PIN_FL_COOL,   BSP_PIN_FL_WARM,
    };
    for (gpio_num_t pin : kHoldPins) {
        gpio_hold_dis(pin);
    }
}

static bsp_err_t plus_boot_prepare(void *ctx) {
    (void)ctx;
    S31SleepCaptureReset();
    release_boot_holds();
    return BSP_OK;
}

static bsp_wake_reason_t plus_get_wake_reason(void *ctx) {
    (void)ctx;
    return bsp_power_get_wake_reason_common();
}

static bsp_err_t plus_read_battery(void *ctx, bsp_battery_info_t *out_info) {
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

static bsp_err_t plus_set_rail(void *ctx, bsp_power_rail_t rail, bool on) {
    (void)ctx;
    const bsp_power_board_hooks_t *hooks = bsp_power_get_board_hooks();
    if (hooks != nullptr && hooks->set_rail != nullptr) {
        return hooks->set_rail(rail, on);
    }
    return BSP_OK;
}

static bsp_err_t plus_prepare_light_sleep(void *ctx) {
    (void)ctx;
    const bsp_power_board_hooks_t *hooks = bsp_power_get_board_hooks();
    if (hooks != nullptr && hooks->prepare_light_sleep != nullptr) {
        return hooks->prepare_light_sleep();
    }
    return BSP_OK;
}

static bsp_err_t plus_enter_light_sleep(void *ctx, uint64_t max_sleep_us,
                                        bsp_sleep_cancel_fn_t cancel_cb, void *cancel_ctx) {
    (void)ctx;
    if (cancel_cb != nullptr && cancel_cb(cancel_ctx)) {
        return BSP_ERR_ABORTED;
    }
    const bsp_power_board_hooks_t *hooks = bsp_power_get_board_hooks();
    if (hooks != nullptr && hooks->light_sleep_cycle != nullptr) {
        return hooks->light_sleep_cycle(max_sleep_us, cancel_cb, cancel_ctx);
    }
    // Standalone pure-hardware light sleep path when no main/ board hook is installed.
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
    if (esp_sleep_is_valid_wakeup_gpio(BSP_PIN_IOEXP_INT)) {
        const esp_err_t wake_err = esp_sleep_enable_ext1_wakeup_io(
            1ULL << static_cast<unsigned>(BSP_PIN_IOEXP_INT), ESP_EXT1_WAKEUP_ANY_LOW);
        if (wake_err != ESP_OK) {
            return bsp_err_from_esp(wake_err);
        }
    }
    if (max_sleep_us > 0) {
        const esp_err_t timer_err = esp_sleep_enable_timer_wakeup(max_sleep_us);
        if (timer_err != ESP_OK) {
            esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
            return bsp_err_from_esp(timer_err);
        }
    }
    if (cancel_cb != nullptr && cancel_cb(cancel_ctx)) {
        esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
        return BSP_ERR_ABORTED;
    }
    S31SleepBeginCycle();
    fflush(stdout);
    const esp_err_t err = S31SleepLightSleep(0);
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
    return bsp_err_from_esp(err);
}

static bsp_err_t plus_resume_from_sleep(void *ctx) {
    (void)ctx;
    const bsp_power_board_hooks_t *hooks = bsp_power_get_board_hooks();
    if (hooks != nullptr && hooks->resume_from_sleep != nullptr) {
        return hooks->resume_from_sleep();
    }
    return BSP_OK;
}

static bsp_err_t plus_prepare_power_off(void *ctx) {
    (void)ctx;
    const bsp_power_board_hooks_t *hooks = bsp_power_get_board_hooks();
    if (hooks != nullptr && hooks->prepare_power_off != nullptr) {
        return hooks->prepare_power_off();
    }
    return plus_resume_from_sleep(ctx);
}

static bsp_err_t plus_power_off(void *ctx) {
    (void)ctx;
    const bsp_power_board_hooks_t *hooks = bsp_power_get_board_hooks();
    if (hooks != nullptr && hooks->power_off != nullptr) {
        return hooks->power_off();
    }
    uint8_t port1 = 0;
    if (pca9555_read_input_ex(I2C_NUM_1, 1, &port1) != ESP_OK) {
        return BSP_ERR_IO;
    }
    for (int i = 0; i < BSP_PWR_PULSE_COUNT; ++i) {
        pca9555_set_value(I2C_NUM_1, static_cast<uint8_t>(port1 | BSP_IOEXP_PWR_PULSE_BIT), 1);
        vTaskDelay(pdMS_TO_TICKS(BSP_PWR_PULSE_INTERVAL_MS));
        pca9555_set_value(I2C_NUM_1, static_cast<uint8_t>(port1 & ~BSP_IOEXP_PWR_PULSE_BIT), 1);
        vTaskDelay(pdMS_TO_TICKS(BSP_PWR_PULSE_INTERVAL_MS));
    }
    return BSP_OK;
}

static bsp_err_t plus_enter_deep_sleep(void *ctx) {
    (void)ctx;
    return bsp_power_enter_deep_sleep_gpio(BSP_PIN_IOEXP_INT, true);
}

static bsp_err_t plus_set_charge_current_ma(void *ctx, uint16_t ma) {
    (void)ctx;
    return bsp_err_from_esp(cx25601n_set_ichg_ma(ma));
}

static const bsp_power_ops_t s_plus_power_ops = {
    .boot_prepare          = plus_boot_prepare,
    .get_wake_reason       = plus_get_wake_reason,
    .read_battery          = plus_read_battery,
    .set_rail              = plus_set_rail,
    .prepare_light_sleep   = plus_prepare_light_sleep,
    .enter_light_sleep     = plus_enter_light_sleep,
    .resume_from_sleep     = plus_resume_from_sleep,
    .prepare_power_off     = plus_prepare_power_off,
    .power_off             = plus_power_off,
    .enter_deep_sleep      = plus_enter_deep_sleep,
    .set_charge_current_ma = plus_set_charge_current_ma,
    .set_cpu_freq_mhz      = bsp_power_set_cpu_freq_mhz,
    .get_cpu_freq_mhz      = bsp_power_get_cpu_freq_mhz,
};

static bsp_power_t s_plus_power = {
    .ops = &s_plus_power_ops,
    .ctx = nullptr,
};

extern "C" bsp_err_t bsp_board_init(void) {
    static bool s_inited = false;
    if (s_inited) {
        return BSP_OK;
    }
    const esp_err_t i2c_err = shared_i2c_bus_init(BSP_PIN_I2C_SDA, BSP_PIN_I2C_SCL);
    if (i2c_err != ESP_OK) {
        return bsp_err_from_esp(i2c_err);
    }
    const esp_err_t sleep_err = S31SleepInit();
    if (sleep_err != ESP_OK) {
        return bsp_err_from_esp(sleep_err);
    }
    s_inited = true;
    return BSP_OK;
}

extern "C" bsp_power_t *bsp_power_get(void) {
    return &s_plus_power;
}

extern "C" const bsp_charger_ops_t *bsp_charger_get_ops(void) {
    return cx25601n_get_ops();
}

extern "C" const bsp_bq27220_ops_t *bsp_bq27220_get_ops(void) {
    return bq27220_get_ops();
}

extern "C" const bsp_cx2271_ops_t *bsp_cx2271_get_ops(void) {
    return cx2271_get_ops(BSP_CX2271_SENSE_MOHM);
}

extern "C" const bsp_adc_charge_ops_t *bsp_adc_charge_get_ops(void) {
    return nullptr;
}
