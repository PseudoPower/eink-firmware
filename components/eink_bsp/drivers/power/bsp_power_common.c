#include <limits.h>
#include <driver/gpio.h>
#include <esp_log.h>
#include <esp_pm.h>
#include <esp_private/esp_clk.h>
#include <esp_sleep.h>
#include <esp_system.h>
#include <freertos/FreeRTOS.h>
#include <soc/soc_caps.h>
#include "drivers/power/bsp_power_common.h"

static const char *TAG = "BspPower";

static portMUX_TYPE s_hooks_mux = portMUX_INITIALIZER_UNLOCKED;
static bsp_battery_shutdown_cb_t s_battery_shutdown_cb = NULL;
static bsp_gauge_reader_t s_gauge_reader = {0};
static bsp_power_board_hooks_t s_board_hooks = {0};
static bool s_board_hooks_registered = false;

static uint16_t s_cpu_failed_mhz = 0;
static esp_err_t s_cpu_last_error = ESP_OK;

static esp_err_t apply_cpu_freq(uint16_t mhz) {
#if CONFIG_PM_ENABLE
    esp_pm_config_t cfg = {
        .max_freq_mhz = (int)mhz,
        .min_freq_mhz = (int)mhz,
        .light_sleep_enable = false,
    };
    return esp_pm_configure(&cfg);
#else
    (void)mhz;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

bsp_err_t bsp_power_set_cpu_freq_mhz(void *ctx, uint16_t mhz) {
    (void)ctx;
    if (mhz == 0) {
        return BSP_ERR_INVALID_ARG;
    }
    const esp_err_t err = apply_cpu_freq(mhz);
    const bool failed = err != ESP_OK && (s_cpu_last_error != err || s_cpu_failed_mhz != mhz);
    if (err != ESP_OK) {
        s_cpu_failed_mhz = mhz;
    }
    s_cpu_last_error = err;
    if (failed) {
        ESP_LOGE(TAG, "operation=cpu_frequency target_mhz=%u actual_mhz=%u code=%d",
                 (unsigned)mhz, (unsigned)bsp_power_get_cpu_freq_mhz(NULL), (int)err);
    }
    return bsp_err_from_esp(err);
}

uint16_t bsp_power_get_cpu_freq_mhz(void *ctx) {
    (void)ctx;
    return (uint16_t)(esp_clk_cpu_freq() / 1000000);
}

bsp_wake_reason_t bsp_power_get_wake_reason_common(void) {
    const esp_reset_reason_t rst = esp_reset_reason();
    if (rst == ESP_RST_DEEPSLEEP) {
        switch (esp_sleep_get_wakeup_cause()) {
            case ESP_SLEEP_WAKEUP_TIMER:
                return BSP_WAKE_TIMER;
            case ESP_SLEEP_WAKEUP_EXT0:
            case ESP_SLEEP_WAKEUP_EXT1:
            case ESP_SLEEP_WAKEUP_GPIO:
                return BSP_WAKE_POWER_KEY;
            case ESP_SLEEP_WAKEUP_TOUCHPAD:
                return BSP_WAKE_TOUCH;
            default:
                return BSP_WAKE_OTHER_KEY;
        }
    }
    if (rst == ESP_RST_POWERON) {
        return BSP_WAKE_COLD_BOOT;
    }
#ifdef ESP_RST_USB
    if (rst == ESP_RST_USB) {
        return BSP_WAKE_USB;
    }
#endif
    return BSP_WAKE_RESET;
}

bsp_err_t bsp_power_enter_deep_sleep_gpio(gpio_num_t wake_gpio, bool active_low) {
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
    if (wake_gpio != GPIO_NUM_NC) {
#if SOC_PM_SUPPORT_EXT1_WAKEUP
        if (esp_sleep_is_valid_wakeup_gpio(wake_gpio)) {
            const uint64_t mask = 1ULL << (unsigned)wake_gpio;
            const esp_err_t err = esp_sleep_enable_ext1_wakeup_io(
                mask, active_low ? ESP_EXT1_WAKEUP_ANY_LOW : ESP_EXT1_WAKEUP_ANY_HIGH);
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "deep sleep EXT1 wake cfg failed on GPIO%d: %s", (int)wake_gpio, esp_err_to_name(err));
                return bsp_err_from_esp(err);
            }
        }
#elif SOC_GPIO_SUPPORT_DEEPSLEEP_WAKEUP
        if (esp_sleep_is_valid_wakeup_gpio(wake_gpio)) {
            const uint64_t mask = 1ULL << (unsigned)wake_gpio;
            const esp_err_t err = esp_deep_sleep_enable_gpio_wakeup(
                mask, active_low ? ESP_GPIO_WAKEUP_GPIO_LOW : ESP_GPIO_WAKEUP_GPIO_HIGH);
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "deep sleep GPIO wake cfg failed on GPIO%d: %s", (int)wake_gpio, esp_err_to_name(err));
                return bsp_err_from_esp(err);
            }
        }
#else
        (void)active_low;
#endif
    }
    esp_deep_sleep_start();
    return BSP_OK;
}

void bsp_power_report_reset_common(void) {
    static bool reported = false;
    if (reported) {
        return;
    }
    reported = true;
    ESP_LOGI("PowerHw", "reset reason=%d", (int)esp_reset_reason());
}

void bsp_power_register_battery_shutdown_cb(bsp_battery_shutdown_cb_t cb) {
    portENTER_CRITICAL(&s_hooks_mux);
    s_battery_shutdown_cb = cb;
    portEXIT_CRITICAL(&s_hooks_mux);
}

esp_err_t bsp_power_invoke_battery_shutdown_cb(bool low_voltage) {
    portENTER_CRITICAL(&s_hooks_mux);
    const bsp_battery_shutdown_cb_t cb = s_battery_shutdown_cb;
    portEXIT_CRITICAL(&s_hooks_mux);
    return cb != NULL ? cb(low_voltage) : ESP_ERR_NOT_SUPPORTED;
}

void bsp_power_register_gauge_reader(const bsp_gauge_reader_t *reader) {
    portENTER_CRITICAL(&s_hooks_mux);
    if (reader != NULL) {
        s_gauge_reader = *reader;
    } else {
        s_gauge_reader.read_voltage_current = NULL;
        s_gauge_reader.get_cached_level = NULL;
        s_gauge_reader.ctx = NULL;
    }
    portEXIT_CRITICAL(&s_hooks_mux);
}

bool bsp_power_read_gauge_voltage_current(uint16_t *out_mv, int16_t *out_ma) {
    if (out_mv == NULL || out_ma == NULL) {
        return false;
    }
    portENTER_CRITICAL(&s_hooks_mux);
    const bsp_gauge_reader_t reader = s_gauge_reader;
    portEXIT_CRITICAL(&s_hooks_mux);
    return reader.read_voltage_current != NULL && reader.read_voltage_current(out_mv, out_ma, reader.ctx);
}

bool bsp_power_get_cached_battery_level(int *out_level, bool *out_charging, bool *out_discharging) {
    if (out_level == NULL || out_charging == NULL || out_discharging == NULL) {
        return false;
    }
    portENTER_CRITICAL(&s_hooks_mux);
    const bsp_gauge_reader_t reader = s_gauge_reader;
    portEXIT_CRITICAL(&s_hooks_mux);
    return reader.get_cached_level != NULL &&
           reader.get_cached_level(out_level, out_charging, out_discharging, reader.ctx);
}

void bsp_power_register_board_hooks(const bsp_power_board_hooks_t *hooks) {
    portENTER_CRITICAL(&s_hooks_mux);
    if (hooks != NULL) {
        s_board_hooks = *hooks;
        s_board_hooks_registered = true;
    } else {
        s_board_hooks = (bsp_power_board_hooks_t){0};
        s_board_hooks_registered = false;
    }
    portEXIT_CRITICAL(&s_hooks_mux);
}

const bsp_power_board_hooks_t *bsp_power_get_board_hooks(void) {
    return s_board_hooks_registered ? &s_board_hooks : NULL;
}

#if defined(__GNUC__) || defined(__clang__)
#define BSP_POWER_WEAK __attribute__((weak))
#else
#define BSP_POWER_WEAK
#endif

BSP_POWER_WEAK const bsp_charger_ops_t *bsp_charger_get_ops(void) {
    return NULL;
}

BSP_POWER_WEAK const bsp_bq27220_ops_t *bsp_bq27220_get_ops(void) {
    return NULL;
}

BSP_POWER_WEAK const bsp_cx2271_ops_t *bsp_cx2271_get_ops(void) {
    return NULL;
}

BSP_POWER_WEAK const bsp_adc_charge_ops_t *bsp_adc_charge_get_ops(void) {
    return NULL;
}
