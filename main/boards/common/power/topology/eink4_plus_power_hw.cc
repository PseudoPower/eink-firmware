/**
 * @brief S31 板型的原厂音频/蜂窝/蓝牙/SD/屏幕过渡钩子；核心电源机制由 eink_bsp 提供。
 */
#include <atomic>
#include <stdio.h>
#include <driver/gpio.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_rom_sys.h>
#include <esp_sleep.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include "bsp_input.h"
#include "bsp_power.h"
#include "boards/common/audio/bluetooth/bluetooth_audio.h"
#include "boards/common/audio/bluetooth/simple_uart.hpp"
#include "boards/common/bluetooth/ble_page_turner.h"
#include "boards/common/bus/flash_access.h"
#include "drivers/display/epdiy/panel/epd_board_adapter.h"
#include "boards/common/display/frontlight.h"
#include "boards/common/haptics/vibration.h"
#include "boards/common/input/buttons/io_expander/expander_button_input.h"
#include "boards/common/input/input.h"
#include "boards/common/power/power_hw.h"
#include "boards/common/sensor/sc7a20h/accelerometer.h"
#include "boards/common/storage/SdCardManager.hpp"
#include "boards/common/storage/sd_access.h"
#include "config.h"
#include "drivers/power/bsp_power_common.h"
#include "drivers/touch/bsp_input_common.h"
#include "infra/storage/key_bindings.h"
#include "soc/esp32s31/s31_sleep.h"

#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG_ENABLED
#include <hal/usb_serial_jtag_ll.h>

extern "C" bool usb_serial_jtag_is_connected(void);
#endif

#define TAG "PowerHw"

#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG_ENABLED
static constexpr int kUsjReviveWaitConnectedMs = 800;
#endif

static std::atomic<int> s_main_rail_state{-1};  // -1=未知，0=关闭，1=开启；策略与联网任务共享
static bool s_sd_parked = false;
static bool s_standby_rails_prepared = false;  // 首次断电尝试后登记，退出待机或关机绘图前恢复

void power_hw_report_sleep_reset(void) {
    S31SleepReportReset();
}

esp_err_t power_hw_sleep_init(void) {
    return S31SleepInit();
}

// 确认共享 INT 线为空闲高
static bool WaitIntLineHigh(void) {
    gpio_set_direction(IO_EXPANDER_INT_GPIO, GPIO_MODE_INPUT);
    gpio_pullup_en(IO_EXPANDER_INT_GPIO);
    gpio_pulldown_dis(IO_EXPANDER_INT_GPIO);

    for (int i = 0; i < 30; ++i) {
        if (gpio_get_level(IO_EXPANDER_INT_GPIO) != 0) {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    ESP_LOGW(TAG, "GPIO2 still low after mask");
    return false;
}

// EXT1：GPIO2 低电平唤醒（电源键 P17 → TCA INT）
static bool EnableGpio2Wake(void) {
    if (!esp_sleep_is_valid_wakeup_gpio(IO_EXPANDER_INT_GPIO)) {
        ESP_LOGE(TAG, "GPIO%d not valid for EXT1 wake", (int)IO_EXPANDER_INT_GPIO);
        return false;
    }
    const uint64_t wake_mask = 1ULL << static_cast<unsigned>(IO_EXPANDER_INT_GPIO);
    esp_err_t err = esp_sleep_enable_ext1_wakeup_io(wake_mask, ESP_EXT1_WAKEUP_ANY_LOW);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ext1 wake failed: %s", esp_err_to_name(err));
        return false;
    }
    return true;
}

enum : unsigned {
    kLsSd = 1u << 0,
    kLsPmic = 1u << 1,
    kLsBus = 1u << 2,
    kLsRails = 1u << 3,
};

constexpr unsigned kLightSleepHw = kLsSd | kLsPmic | kLsBus | kLsRails;

static void ReviveUsjAfterSdRestore(void) {
#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG_ENABLED
    usb_serial_jtag_ll_enable_bus_clock(true);
    usb_serial_jtag_ll_phy_set_defaults();
    usb_serial_jtag_ll_phy_enable_pad(true);

    int waited = 0;
    while (waited < kUsjReviveWaitConnectedMs && !usb_serial_jtag_is_connected()) {
        vTaskDelay(pdMS_TO_TICKS(20));
        waited += 20;
    }
    esp_rom_printf("PowerHw: usj revive after SD conn=%d wait=%d\n", usb_serial_jtag_is_connected() ? 1 : 0, waited);
    ESP_LOGI(TAG, "usj revive after SD conn=%d waited=%dms", usb_serial_jtag_is_connected() ? 1 : 0, waited);
    fflush(stdout);
#endif
}

esp_err_t power_hw_sd_park(void) {
    SdAccessTransition transition;
    if (!transition) {
        return ESP_ERR_TIMEOUT;
    }
    if (s_sd_parked) {
        return ESP_OK;
    }
    if (!SdAccessIsQuiescing() || !SdAccessIsIdle()) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!SdCardManager::GetInstance().ParkForSleep()) {
        return ESP_FAIL;
    }
    s_sd_parked = true;
    return ESP_OK;
}

esp_err_t power_hw_sd_restore(void) {
    SdAccessTransition transition;
    if (!transition) {
        return ESP_ERR_TIMEOUT;
    }
    if (!s_sd_parked) {
        return ESP_OK;
    }
    const bool restored = SdCardManager::GetInstance().RestoreFromSleep();
    if (restored) {
        s_sd_parked = false;
    }
    ReviveUsjAfterSdRestore();
    return restored ? ESP_OK : ESP_FAIL;
}

esp_err_t power_hw_cellular_voice_route_set(bool cellular) {
    return epd_board_adapter_audio_route_set(cellular);
}

static void ResetAudioRouteToBluetooth() {
    const esp_err_t err = power_hw_cellular_voice_route_set(false);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "operation=park_audio_route code=%d", int(err));
    }
}

static esp_err_t CutStandbyRails(void) {
    if (!s_standby_rails_prepared) {
        Frontlight::GetInstance().ForceAllLow();
        power_hw_network_prepare_off();
        s_standby_rails_prepared = true;
    }
    return epd_board_adapter_sleep_cut_rails();
}

static esp_err_t RestoreStandbyRails(void) {
    if (!s_standby_rails_prepared) {
        return ESP_OK;
    }
    const esp_err_t err = epd_board_adapter_sleep_restore_rails();
    if (err == ESP_OK) {
        s_standby_rails_prepared = false;
        power_hw_network_restored(false);
    }
    Frontlight::GetInstance().ForceAllLow();
    return err;
}

static bsp_err_t StandbyRailsParkHook(void) {
    ResetAudioRouteToBluetooth();
    if (!s_standby_rails_prepared) {
        const esp_err_t err = epd_board_adapter_pmic_enter_sleep();
        if (err != ESP_OK) {
            return bsp_err_from_esp(err);
        }
        epd_board_adapter_bus_hold_low();
    }
    return bsp_err_from_esp(CutStandbyRails());
}

static bsp_err_t StandbyRailsRestoreHook(void) {
    const esp_err_t err = RestoreStandbyRails();
    if (err == ESP_OK) {
        epd_board_adapter_bus_restore();
    }
    return bsp_err_from_esp(err);
}

static void SleepAbort(const char* why, unsigned applied) {
    gpio_wakeup_disable(BOOT_BUTTON_GPIO);
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
    ESP_LOGW(TAG, "%s (applied=0x%x)", why, applied);
    if ((applied & kLsRails) != 0) {
        const esp_err_t err = RestoreStandbyRails();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "sleep abort: rail restore failed: %s", esp_err_to_name(err));
        }
    }
    if ((applied & kLsBus) != 0) {
        epd_board_adapter_bus_restore();
    }
    const esp_err_t keys_err = ExpanderButtonInput_ResumeAfterSleep();
    if (keys_err != ESP_OK) {
        ESP_LOGE(TAG, "sleep abort: key restore failed: %s", esp_err_to_name(keys_err));
    }
    if ((applied & kLsSd) != 0) {
        power_hw_sd_restore();
    }
}

esp_err_t power_hw_pa_set(bool on) {
#if !CONFIG_METALIO_READER
    return BluetoothAudio_SetPa(on);
#else
    return on ? ESP_ERR_NOT_SUPPORTED : epd_board_adapter_pa_set(false);
#endif
}

esp_err_t power_hw_bt_power_reset(void) {
#if !CONFIG_METALIO_READER
    std::lock_guard<std::recursive_timed_mutex> transaction(SimpleUart::getInstance().commandMutex());
    power_hw_network_prepare_off();
    esp_err_t err;
    {
        FlashCacheGuard panel_guard;
        Vibration_Set(false);
        BluetoothAudio_SetPa(false);
        BluetoothAudio_OnPowerOff();
        err = epd_board_adapter_bt_power_reset();
        if (err == ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(POWER_RAIL_SETTLE_MS));
        }
    }
    if (err == ESP_OK) {
        BluetoothAudio_OnPowerRestored();
        power_hw_network_restored(true);
    }
    return err;
#else
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

esp_err_t power_hw_main_rail_set(bool on) {
    const int next = on ? 1 : 0;
    if (s_main_rail_state.exchange(next) == next) {
        return ESP_OK;
    }
    if (on) {
        power_hw_network_resume();
    }
    ESP_LOGD(TAG, "main_rail_set(%d) policy only", on ? 1 : 0);
    return ESP_OK;
}

bool power_hw_main_rail_is_on(void) {
    return s_main_rail_state.load() != 0;
}

bool power_hw_main_rail_is_known(void) {
    return s_main_rail_state.load() >= 0;
}

static bsp_err_t PreparePowerOffHook(void) {
    ResetAudioRouteToBluetooth();
    return StandbyRailsRestoreHook();
}

static bsp_err_t PowerOffHook(void) {
    Frontlight::GetInstance().ForceAllLow();
    epd_board_adapter_pwr_key_pulse_train();
    return BSP_OK;
}

static bsp_err_t SetRailHook(bsp_power_rail_t rail, bool on) {
    if (rail == BSP_RAIL_SCREEN) {
        return bsp_err_from_esp(on ? epd_board_adapter_sleep_restore_rails() : epd_board_adapter_sleep_cut_rails());
    }
    return BSP_OK;
}

static bsp_err_t LightSleepCycleHook(uint64_t max_sleep_us, bsp_sleep_cancel_fn_t cancel_cb, void* cancel_ctx) {
    const auto is_cancelled = [&]() -> bool {
        return (cancel_cb != nullptr && cancel_cb(cancel_ctx)) || power_hw_sleep_cancelled();
    };
    if (!SdAccessIsQuiescing() || !SdAccessIsIdle() || is_cancelled()) {
        return BSP_ERR_ABORTED;
    }
#if !CONFIG_METALIO_READER
    if (!BlePageTurnerPrepareSleep()) {
        return BSP_ERR_INVALID_STATE;
    }
#endif
    SdAccessTransition transition;
    if (!transition) {
        return BSP_ERR_TIMEOUT;
    }
    unsigned applied = s_standby_rails_prepared ? kLsPmic | kLsBus | kLsRails : 0;
    S31SleepBeginCycle();
    S31SleepCheckpoint(S31SleepPhase::Admission, applied);
    ESP_LOGI(TAG, "light sleep once max_us=%llu hw=0x%x (sd=%d pmic=%d bus=%d rails=%d)",
             (unsigned long long)max_sleep_us, kLightSleepHw, (kLightSleepHw & kLsSd) ? 1 : 0,
             (kLightSleepHw & kLsPmic) ? 1 : 0, (kLightSleepHw & kLsBus) ? 1 : 0, (kLightSleepHw & kLsRails) ? 1 : 0);

    if ((kLightSleepHw & kLsSd) != 0) {
        if (power_hw_sd_park() != ESP_OK) {
            return BSP_ERR_INVALID_STATE;
        }
        applied |= kLsSd;
    }
    if ((kLightSleepHw & kLsPmic) != 0 && !s_standby_rails_prepared) {
        const esp_err_t err = epd_board_adapter_pmic_enter_sleep();
        if (err != ESP_OK) {
            SleepAbort("abort light sleep: PMIC sleep failed", applied);
            return bsp_err_from_esp(err);
        }
        applied |= kLsPmic;
    }
    if ((kLightSleepHw & kLsBus) != 0 && !s_standby_rails_prepared) {
        epd_board_adapter_bus_hold_low();
        applied |= kLsBus;
    }

    Accelerometer_ReleaseIntLine();
    S31SleepCheckpoint(S31SleepPhase::HardwareParked, applied);
    const esp_err_t mask_err = ExpanderButtonInput_MaskForSleep();
    if (mask_err != ESP_OK) {
        SleepAbort("abort light sleep: key mask failed", applied);
        return bsp_err_from_esp(mask_err);
    }
    if (InputHasStandbyKey() || is_cancelled()) {
        SleepAbort("abort light sleep: pending key", applied);
        return BSP_ERR_ABORTED;
    }

    uint8_t wake_inputs = 0;
    if (KeyBindingsNeedsWake(BindingKey::Power)) wake_inputs |= 1u << (EPD_IO_POWER & 7);
    if (KeyBindingsNeedsWake(BindingKey::VolumeUp)) wake_inputs |= 1u << (EPD_IO_VOL_UP & 7);
    if (KeyBindingsNeedsWake(BindingKey::VolumeDown)) wake_inputs |= 1u << (EPD_IO_VOL_DOWN & 7);
    if (!epd_board_adapter_ioexp_enable_key_wake_pins(wake_inputs)) {
        SleepAbort("abort light sleep: key inputs failed", applied);
        return BSP_ERR_INVALID_STATE;
    }
    if (!WaitIntLineHigh()) {
        SleepAbort("abort light sleep: GPIO2 low", applied);
        return BSP_ERR_INVALID_STATE;
    }

    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
    if (!EnableGpio2Wake()) {
        SleepAbort("abort light sleep: wake cfg fail", applied);
        return BSP_ERR_INVALID_STATE;
    }
    const bool boot_armed = KeyBindingsNeedsWake(BindingKey::Boot);
    if (boot_armed) {
        esp_err_t boot_error = gpio_wakeup_enable(BOOT_BUTTON_GPIO, GPIO_INTR_LOW_LEVEL);
        if (boot_error == ESP_OK) {
            boot_error = esp_sleep_enable_gpio_wakeup();
        }
        if (boot_error != ESP_OK) {
            ESP_LOGE(TAG, "operation=arm_keys stage=boot code=%d", int(boot_error));
            SleepAbort("abort light sleep: BOOT wake", applied);
            return bsp_err_from_esp(boot_error);
        }
        if (gpio_get_level(BOOT_BUTTON_GPIO) == 0) {
            bsp_input_common_record_wake_key_mask(1u << BSP_KEY_BOOT);
            SleepAbort("abort light sleep: BOOT pressed", applied);
            return BSP_ERR_ABORTED;
        }
    }
    if (max_sleep_us > 0) {
        esp_err_t terr = esp_sleep_enable_timer_wakeup(max_sleep_us);
        if (terr != ESP_OK) {
            ESP_LOGW(TAG, "timer wake cfg failed: %s", esp_err_to_name(terr));
            SleepAbort("abort light sleep: timer", applied);
            return bsp_err_from_esp(terr);
        }
    }

    if ((kLightSleepHw & kLsRails) != 0) {
        S31SleepCheckpoint(S31SleepPhase::WakeArmed, applied);
        applied |= kLsRails;
        const esp_err_t err = CutStandbyRails();
        if (err != ESP_OK) {
            SleepAbort("abort light sleep: rail cut failed", applied);
            return bsp_err_from_esp(err);
        }
    }
    if ((kLightSleepHw & kLsBus) != 0) {
        epd_board_adapter_bus_latch_for_sleep();
    }

    fflush(stdout);
    S31SleepCheckpoint(S31SleepPhase::BeforeSleep, applied);
    esp_err_t err = S31SleepLightSleep(applied);
    const esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();

    const bool boot_woke = boot_armed && err == ESP_OK &&
                           (esp_sleep_get_wakeup_causes() & (1u << ESP_SLEEP_WAKEUP_GPIO));
    const bool boot_low = gpio_get_level(BOOT_BUTTON_GPIO) == 0;
    bool power_low = false;
    uint32_t bsp_wake_mask = (boot_low || boot_woke) ? (1u << BSP_KEY_BOOT) : 0u;
    uint8_t wake_port = 0xFF;
    if (epd_board_adapter_ioexp_read_port(1, &wake_port)) {
        power_low = !(wake_port & (1u << (EPD_IO_POWER & 7)));
        if (power_low) bsp_wake_mask |= (1u << BSP_KEY_POWER);
        if (!(wake_port & (1u << (EPD_IO_VOL_UP & 7)))) bsp_wake_mask |= (1u << BSP_KEY_VOL_UP);
        if (!(wake_port & (1u << (EPD_IO_VOL_DOWN & 7)))) bsp_wake_mask |= (1u << BSP_KEY_VOL_DOWN);
    }
    bsp_input_common_record_wake_key_mask(bsp_wake_mask);
    if (boot_armed) {
        gpio_wakeup_disable(BOOT_BUTTON_GPIO);
        esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_GPIO);
    }

    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_EXT1);
    if (max_sleep_us > 0) {
        esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_TIMER);
    }
    const esp_err_t keys_err = ExpanderButtonInput_ResumeAfterSleep();
    if (keys_err == ESP_OK) {
        S31SleepCheckpoint(S31SleepPhase::KeysRestored, applied);
    } else {
        ESP_LOGE(TAG, "wake: key restore failed: %s", esp_err_to_name(keys_err));
        if (err == ESP_OK) {
            err = keys_err;
        }
    }
    if (err == ESP_OK) {
        return BSP_OK;
    }
    if ((applied & kLsRails) != 0) {
        const esp_err_t rail_err = RestoreStandbyRails();
        if (rail_err != ESP_OK) {
            ESP_LOGE(TAG, "wake: rail restore failed: %s", esp_err_to_name(rail_err));
        }
    }
    if ((applied & kLsSd) != 0) {
        S31SleepCheckpoint(S31SleepPhase::BeforeSdRestore, applied);
        power_hw_sd_restore();
    }
    if ((applied & kLsBus) != 0) {
        S31SleepCheckpoint(S31SleepPhase::BeforeBusRestore, applied);
        epd_board_adapter_bus_restore();
    }
    ESP_LOGI(TAG, "light_sleep wake err=%s cause=%d power_low=%d restore result applied=0x%x", esp_err_to_name(err),
             (int)cause, power_low ? 1 : 0, applied);
    S31SleepCheckpoint(S31SleepPhase::Restored, applied);
    return bsp_err_from_esp(err);
}

void power_hw_register_topology_hooks(void) {
    static const bsp_power_board_hooks_t kHooks = {
        .set_rail = SetRailHook,
        .prepare_light_sleep = StandbyRailsParkHook,
        .light_sleep_cycle = LightSleepCycleHook,
        .resume_from_sleep = StandbyRailsRestoreHook,
        .prepare_power_off = PreparePowerOffHook,
        .power_off = PowerOffHook,
    };
    bsp_power_register_board_hooks(&kHooks);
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
