/**
 * @brief 397 (E-Ink4) 板型的原厂音频/蜂窝/蓝牙/SD/按键过渡钩子；核心电源与关机脉冲由 eink_bsp 提供。
 */
#include <stdio.h>
#include <atomic>
#include <driver/gpio.h>
#include <driver/uart.h>
#include <esp_log.h>
#include <esp_sleep.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <iot_button.h>
#include "bsp_input.h"
#include "bsp_power.h"
#include "boards/common/audio/bluetooth/bluetooth_audio.h"
#include "boards/common/bluetooth/ble_page_turner.h"
#include "boards/common/io/IOExpander.hpp"
#include "boards/common/input/input.h"
#include "boards/common/power/power_hw.h"
#include "boards/common/storage/SdCardManager.hpp"
#include "boards/common/sensor/sc7a20h/accelerometer.h"
#include "boards/common/storage/sd_access.h"
#include "config.h"
#include "drivers/power/bsp_power_common.h"
#include "drivers/touch/bsp_input_common.h"
#include "infra/storage/key_bindings.h"

static const char* TAG = "PowerHw";

static bool s_main_rail_known = false;
static bool s_main_rail_on = false;

static void EpdRstHoldForLightSleep(void) {
    gpio_set_level(EPD_PIN_RST, 1);
    esp_err_t err = gpio_hold_en(EPD_PIN_RST);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "gpio_hold_en(RST): %s", esp_err_to_name(err));
    }
}

static void EpdRstReleaseAfterLightSleep(void) {
    gpio_set_level(EPD_PIN_RST, 1);
    gpio_hold_dis(EPD_PIN_RST);
}

esp_err_t power_hw_cellular_voice_route_set(bool cellular) {
    auto& io = IOExpander::getInstance();
    return io.isInitialized() ? io.setLevel(IOExpander::Pin::PA_SWITCH, cellular) : ESP_ERR_INVALID_STATE;
}

static void ResetAudioRouteToBluetooth() {
    const esp_err_t err = power_hw_cellular_voice_route_set(false);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "operation=park_audio_route code=%d", int(err));
    }
}

esp_err_t power_hw_pa_set(bool on) {
    static bool known = false;
    static bool last_on = false;
    if (known && last_on == on) {
        return ESP_OK;
    }

    auto& io = IOExpander::getInstance();
    if (!io.isInitialized()) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t err = io.setLevel(IOExpander::Pin::PA, on);
    if (err == ESP_OK) {
        known = true;
        last_on = on;
        ESP_LOGI(TAG, "PA %s", on ? "on" : "off");
    }
    return err;
}

bool power_hw_main_rail_is_on(void) {
    return s_main_rail_known && s_main_rail_on;
}

bool power_hw_main_rail_is_known(void) {
    return s_main_rail_known;
}

static esp_err_t MainRailSetImpl(bool on, bool reinit_peripherals_on_rise) {
    if (s_main_rail_known && s_main_rail_on == on) {
        return ESP_OK;
    }

    auto& io = IOExpander::getInstance();
    if (!io.isInitialized()) {
        ESP_LOGW(TAG, "MAIN_PWR %s skipped (IO not ready)", on ? "on" : "off");
        return ESP_ERR_INVALID_STATE;
    }

    const bool rising = on && s_main_rail_known && !s_main_rail_on;
    const bool falling = !on && (!s_main_rail_known || s_main_rail_on);

    if (falling) {
#if !CONFIG_METALIO_READER
        BluetoothAudio_OnPowerOff();
#endif
        power_hw_network_prepare_off();
    }

    esp_err_t err = io.setLevel(IOExpander::Pin::MAIN_PWR, on);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "MAIN_PWR %s failed: %s", on ? "on" : "off", esp_err_to_name(err));
        if (falling) {
#if !CONFIG_METALIO_READER
            BluetoothAudio_OnPowerRestored();
            BluetoothAudio_RequestModeInit();
#endif
            ESP_LOGW(TAG, "MAIN_PWR off failed after cellular teardown; re-init");
            power_hw_network_restored(true);
        }
        return err;
    }

    s_main_rail_known = true;
    s_main_rail_on = on;
    ESP_LOGD(TAG, "MAIN_PWR %s", on ? "on" : "off");

    if (rising && reinit_peripherals_on_rise) {
#if !CONFIG_METALIO_READER
        BluetoothAudio_OnPowerRestored();
        BluetoothAudio_RequestModeInit();
#endif
        power_hw_network_restored(true);
    }
    return ESP_OK;
}

esp_err_t power_hw_main_rail_set(bool on) {
    return on ? MainRailSetImpl(true, true) : ESP_OK;
}

static bsp_err_t PreparePowerOffHook(void) {
    auto& io = IOExpander::getInstance();
    if (!io.isInitialized()) {
        return BSP_ERR_INVALID_STATE;
    }
    power_hw_pa_set(false);
    ResetAudioRouteToBluetooth();
    esp_err_t err_main = MainRailSetImpl(true, false);
    esp_err_t err_sock = io.setLevel(IOExpander::Pin::SCREEN_SOCKET_PWR, true);
    if (err_sock != ESP_OK || err_main != ESP_OK) {
        ESP_LOGW(TAG, "power-off prep rails: sock=%s main=%s", esp_err_to_name(err_sock), esp_err_to_name(err_main));
        return bsp_err_from_esp((err_sock != ESP_OK) ? err_sock : err_main);
    }
    ESP_LOGD(TAG, "power-off prep: PA off, MAIN/SCREEN rails held");
    return BSP_OK;
}

static bsp_err_t LightSleepCycleHook(uint64_t max_sleep_us, bsp_sleep_cancel_fn_t cancel_cb, void* cancel_ctx) {
    const bool cancelled = (cancel_cb != nullptr && cancel_cb(cancel_ctx)) || power_hw_sleep_cancelled();
    if (cancelled || !SdAccessIsQuiescing() || !SdAccessIsIdle()) {
        return BSP_ERR_ABORTED;
    }
#if CONFIG_PM_ENABLE
    const esp_err_t buttons = iot_button_stop();
    if (buttons != ESP_OK) {
        ESP_LOGW(TAG, "sleep button pause failed: code=%d", int(buttons));
        return bsp_err_from_esp(buttons);
    }

    struct ButtonResume {
        ~ButtonResume() {
            const auto result = iot_button_resume();
            if (result != ESP_OK) {
                ESP_LOGE(TAG, "sleep button resume failed: code=%d", int(result));
            }
        }
    } button_resume;
    if (InputHasStandbyKey()) {
        return BSP_ERR_ABORTED;
    }

    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
    gpio_wakeup_disable(BOOT_BUTTON_GPIO);
    gpio_wakeup_disable(POWER_BUTTON_GPIO);
    gpio_wakeup_disable(IO_EXPANDER_INT_GPIO);
    esp_err_t err = ESP_OK;
    if (KeyBindingsNeedsWake(BindingKey::Boot)) err = gpio_wakeup_enable(BOOT_BUTTON_GPIO, GPIO_INTR_LOW_LEVEL);
    if (err == ESP_OK && KeyBindingsNeedsWake(BindingKey::Power)) err = gpio_wakeup_enable(POWER_BUTTON_GPIO, GPIO_INTR_LOW_LEVEL);
    if (err == ESP_OK && (KeyBindingsNeedsWake(BindingKey::VolumeUp) || KeyBindingsNeedsWake(BindingKey::VolumeDown))) {
        if (Accelerometer_Ok()) {
            Accelerometer_ReleaseIntLine();
        }
        vTaskDelay(pdMS_TO_TICKS(21));
        uint8_t idle = 1;
        auto& io = IOExpander::getInstance();
        err = io.getLevel(IOExpander::Pin::VOLUME_UP, &idle);
        if (err == ESP_OK) err = io.getLevel(IOExpander::Pin::VOLUME_DOWN, &idle);
        if (err == ESP_OK) err = gpio_wakeup_enable(IO_EXPANDER_INT_GPIO, GPIO_INTR_LOW_LEVEL);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "operation=arm_keys code=%d", int(err));
        return bsp_err_from_esp(err);
    }
    err = esp_sleep_enable_gpio_wakeup();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "gpio wake enable failed: %s", esp_err_to_name(err));
        return bsp_err_from_esp(err);
    }
    if (max_sleep_us > 0) {
        err = esp_sleep_enable_timer_wakeup(max_sleep_us);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "timer wake cfg failed: %s", esp_err_to_name(err));
            return bsp_err_from_esp(err);
        }
    }

    ESP_LOGD(TAG, "blocking light sleep; POWER GPIO%d%s", static_cast<int>(POWER_BUTTON_GPIO),
             max_sleep_us > 0 ? " + timer" : "");
    fflush(stdout);
#if defined(CONFIG_ESP_CONSOLE_UART_NUM) && (CONFIG_ESP_CONSOLE_UART_NUM >= 0)
    uart_wait_tx_idle_polling(static_cast<uart_port_t>(CONFIG_ESP_CONSOLE_UART_NUM));
#endif
#if !CONFIG_METALIO_READER
    if (!BlePageTurnerPrepareSleep()) {
        return BSP_ERR_INVALID_STATE;
    }
#endif
    EpdRstHoldForLightSleep();

    const bsp_charger_ops_t* charger = bsp_charger_get_ops();
    if (charger && charger->vreg_suspend_for_sleep) {
        charger->vreg_suspend_for_sleep();
    }
    err = esp_light_sleep_start();
    if (charger && charger->vreg_resume_after_sleep) {
        charger->vreg_resume_after_sleep();
    }

    const bool boot_low = gpio_get_level(BOOT_BUTTON_GPIO) == 0;
    const bool power_low = gpio_get_level(POWER_BUTTON_GPIO) == 0;
    uint32_t bsp_mask = (boot_low ? (1u << BSP_KEY_BOOT) : 0u) | (power_low ? (1u << BSP_KEY_POWER) : 0u);
    uint8_t level = 1;
    auto& io = IOExpander::getInstance();
    if (io.getLevel(IOExpander::Pin::VOLUME_UP, &level) == ESP_OK && level == 0) bsp_mask |= (1u << BSP_KEY_VOL_UP);
    if (io.getLevel(IOExpander::Pin::VOLUME_DOWN, &level) == ESP_OK && level == 0) bsp_mask |= (1u << BSP_KEY_VOL_DOWN);
    bsp_input_common_record_wake_key_mask(bsp_mask);
    gpio_wakeup_disable(BOOT_BUTTON_GPIO);
    gpio_wakeup_disable(POWER_BUTTON_GPIO);
    gpio_wakeup_disable(IO_EXPANDER_INT_GPIO);
    EpdRstReleaseAfterLightSleep();
    const esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();
    ESP_LOGD(TAG, "woke from light sleep: %s cause=%d power=%d wake_us=%llu", esp_err_to_name(err), (int)cause,
             power_low ? 1 : 0, static_cast<unsigned long long>(esp_timer_get_time()));
    return bsp_err_from_esp(err);
#else
    (void)max_sleep_us;
    ESP_LOGW(TAG, "light sleep skipped (CONFIG_PM_ENABLE off)");
    return BSP_ERR_NOT_SUPPORTED;
#endif
}

esp_err_t power_hw_sleep_init(void) {
    return ESP_OK;
}

void power_hw_report_sleep_reset(void) {
    bsp_power_report_reset_common();
}

static bool s_sd_parked = false;

esp_err_t power_hw_sd_park(void) {
    if (s_sd_parked) {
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
    if (!s_sd_parked) {
        return ESP_OK;
    }
    if (!SdCardManager::GetInstance().RestoreFromSleep()) {
        ESP_LOGE(TAG, "standby SD restore failed");
        return ESP_FAIL;
    }
    s_sd_parked = false;
    return ESP_OK;
}

static bool s_standby_rails_prepared = false;

static bsp_err_t StandbyRailsParkHook(void) {
    const esp_err_t err = power_hw_pa_set(false);
    if (err != ESP_OK) {
        return bsp_err_from_esp(err);
    }
    ResetAudioRouteToBluetooth();
    if (!s_standby_rails_prepared) {
        power_hw_network_prepare_off();
        s_standby_rails_prepared = true;
    }
    return BSP_OK;
}

static bsp_err_t StandbyRailsRestoreHook(void) {
    if (!s_standby_rails_prepared) {
        return BSP_OK;
    }
    const esp_err_t err = power_hw_main_rail_set(true);
    if (err == ESP_OK) {
        s_standby_rails_prepared = false;
    }
    return bsp_err_from_esp(err);
}

static bsp_err_t SetRailHook(bsp_power_rail_t rail, bool on) {
    if (rail == BSP_RAIL_PERIPH) {
        return bsp_err_from_esp(power_hw_main_rail_set(on));
    }
    if (rail == BSP_RAIL_SCREEN) {
        auto& io = IOExpander::getInstance();
        return io.isInitialized() ? bsp_err_from_esp(io.setLevel(IOExpander::Pin::SCREEN_SOCKET_PWR, on))
                                  : BSP_ERR_INVALID_STATE;
    }
    return BSP_OK;
}

void power_hw_register_topology_hooks(void) {
    static const bsp_power_board_hooks_t kHooks = {
        .set_rail = SetRailHook,
        .prepare_light_sleep = StandbyRailsParkHook,
        .light_sleep_cycle = LightSleepCycleHook,
        .resume_from_sleep = StandbyRailsRestoreHook,
        .prepare_power_off = PreparePowerOffHook,
        .power_off = nullptr,  // 由 eink_bsp/boards/metalio_eink4/board_power.cc 直接经 TCA9555 执行
    };
    bsp_power_register_board_hooks(&kHooks);
}

esp_err_t power_hw_bt_power_reset(void) {
    ESP_LOGW(TAG, "BT hardware reset unsupported on this board");
    return ESP_ERR_NOT_SUPPORTED;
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
    if (bsp_mask & (1u << BSP_KEY_BOOT)) legacy |= (1u << InputKeyBoot);
    if (bsp_mask & (1u << BSP_KEY_POWER)) legacy |= (1u << InputKeyPower);
    if (bsp_mask & (1u << BSP_KEY_VOL_UP)) legacy |= (1u << InputKeyVolumeUp);
    if (bsp_mask & (1u << BSP_KEY_VOL_DOWN)) legacy |= (1u << InputKeyVolumeDown);
    return legacy;
}
