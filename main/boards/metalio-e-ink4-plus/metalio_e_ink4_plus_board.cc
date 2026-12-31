/**
 * @file metalio_e_ink4_plus_board.cc
 * @brief Metalio E-Ink4-Plus：纯 Wi-Fi 电子书固件 + EPDiy
 */

#include <esp_log.h>
#include "boards/common/board/wifi_board.h"
#include "boards/common/display/frontlight.h"
#include "boards/common/display/panel_calibration_storage.h"
#include "boards/common/haptics/vibration.h"
#include "boards/common/input/buttons/io_expander/expander_button_input.h"
#include "boards/common/input/touch/ft6336u/touch_firmware.h"
#include "boards/common/io/simple_uart.hpp"
#include "boards/common/monitor/system_monitor.h"
#include "boards/common/power/battery_gauge/battery_gauge.h"
#include "boards/common/power/cx25601n/charger_control.h"
#include "boards/common/power/power_hw.h"
#include "boards/common/rtc/pcf8563/rtc_service.h"
#include "boards/common/sensor/sc7a20h/accelerometer.h"
#include "boards/common/storage/SdCardManager.hpp"
#include "boards/common/storage/wifi_config_storage.h"
#include "business/diagnostics/panel_vcom.h"
#include "config.h"
#include "drivers/bus/shared_i2c_bus.h"
#include "drivers/display/epdiy/epd_panel.h"
#include "drivers/display/epdiy/panel/epd_board_adapter.h"
#include "drivers/touch/ft6336u/touch_input.h"
#include "infra/storage/settings.h"
#include "infra/time/time_service.h"
#include "sysmgmt/power/policy/power_policy.h"
#include "ui/common/drawing/adapter/epd_refresh.h"
#include "ui/common/drawing/adapter/epdiy/display_setup.h"
#include "ui/common/drawing/rendering/panel_vcom_notice.h"

#define TAG "MetalioEInk4Plus"

static void SubscribeAccelIrq() {
    epd_board_adapter_gpio2_irq_subscribe(xTaskGetCurrentTaskHandle());
}

#if !CONFIG_METALIO_LINKUI
// 档位不变时仍打开备用电压，供校准记录缺失后使用。
static bool EnableSavedBlackDepth() {
    return EpdSetBlackDepth(EpdGetBlackDepth());
}
#endif

static FrontlightCct NormalizeFrontlightCct(int value) {
    if (value < static_cast<int>(FrontlightCct::kWarm) || value > static_cast<int>(FrontlightCct::kOff)) {
        return FrontlightCct::kOff;
    }
    return static_cast<FrontlightCct>(value);
}

static void ApplySavedFrontlight() {
    auto& fl = Frontlight::GetInstance();
    Settings settings("frontlight", false);
    const FrontlightCct cct =
        NormalizeFrontlightCct(static_cast<int>(settings.GetInt("cct", static_cast<int>(FrontlightCct::kOff))));
    fl.SetCct(cct);
    fl.RestoreBrightness();
    ESP_LOGI(TAG, "frontlight cct=%d brightness=%u", static_cast<int>(cct), fl.target_brightness());
}

class MetalioEInk4PlusBoard : public WifiBoard {
public:
    MetalioEInk4PlusBoard() : WifiBoard() {
        epd_board_adapter_cfg_t epd_cfg = {
            .audio_sel_as_output =
#if !CONFIG_METALIO_LINKUI && !CONFIG_METALIO_SINGLE_SLOT
                true,
#else
                false,
#endif
            .vcom_locked =
#if CONFIG_METALIO_LINKUI
                true,
#else
                false,
#endif
            .initial_vcom_mv = EPD_VCOM_MV,
            .min_vcom_mv     = EPD_VCOM_MIN_MV,
            .max_vcom_mv     = EPD_VCOM_MAX_MV,
        };
        epd_board_adapter_configure(&epd_cfg);
        if (!EpdPanel_Init()) {
            ESP_LOGE(TAG, "epd init fail");
            return;
        }
        SdCardManager::GetInstance().PrepareBootPins();
        SdCardManager::GetInstance().Mount();
        LoadPreferences();
        const bool touch_ready = TouchFirmware_PrepareOnBoot();
        const power_i2c_t power_bus = {I2C_NUM_1, shared_i2c_bus_lock, shared_i2c_bus_unlock,
                                       shared_i2c_bus_device_locked};
        BatteryGauge::GetInstance().Begin(&power_bus);
        ChargerControl_Init(&power_bus, "charger", "current_ma");
        auto& fl = Frontlight::GetInstance();
        fl.Init(FL_COOL_PIN, FL_WARM_PIN);
        fl.SetOutputDeferred(true);
        ApplySavedFrontlight();

        RtcService_Init();
        Accelerometer_Init(&power_bus, SubscribeAccelIrq);
        if (touch_ready) {
            touch_input_init();
        }
        display_ = DisplaySetup_Create(false);

        if (epd_board_adapter_ioexp_ok()) {
            if (Vibration_Init({
                    .drive = VibrationDrive::Pwm,
                    .output = VibrationOutput::ExpandedPin,
                    .gpio = GPIO_NUM_NC,
                    .active_high = true,
                    .write_expanded = epd_board_adapter_motor_set,
                    .feedback_pulse_ms = BOARD_VIBRATION_FEEDBACK_PULSE_MS,
                    .pulse_ms = VIBRATION_MOTOR_PULSE_MS,
                }) != ESP_OK) {
                ESP_LOGW(TAG, "vibration unavailable");
            }
        } else {
            ESP_LOGW(TAG, "vibration unavailable: IO expander missing");
        }
#if !CONFIG_METALIO_LINKUI
        WifiConfigStorage_Init();
#endif
        ExpanderButtonInput_Init();

        SystemMonitor_Start();
        PowerPolicy::GetInstance().Init(this);

        if (display_ != nullptr) {
            DisplaySetup_SetSystemReady(display_);
        }
        epd_board_adapter_pa_set(false);
#if !CONFIG_METALIO_LINKUI
        // UART1 保留用于面板 VCOM 校准存储通道。
        auto& uart = SimpleUart::getInstance();
        if (uart.begin(BT_AUDIO_TX_PIN, BT_AUDIO_RX_PIN, 115200, UART_NUM_1)) {
            uart.registerObserver(PanelCalibrationStorageOnUartData);
        } else {
            ESP_LOGW(TAG, "Panel calibration UART unavailable");
        }
#endif
        fl.SetOutputDeferred(false);
#if !CONFIG_METALIO_LINKUI
        PanelVcomInit({EpdSetVcomMv, EpdGetVcomMv, UiNotifyPanelVcom, EnableSavedBlackDepth});
#endif
        ESP_LOGI(TAG, "board ready display=%s sd=%s", display_ ? "ok" : "FAIL",
                 SdCardManager::GetInstance().IsMounted() ? "ok" : "FAIL");
    }

    void OnNetworkTimeSynced() override {
        if (!TimeServiceStoreRtc()) {
            ESP_LOGW(TAG, "network time applied but RTC writeback failed");
        }
    }

    Display* GetDisplay() override {
        return display_;
    }

    bool GetBatteryLevel(int& level, bool& charging, bool& discharging) override {
        return BatteryGauge::GetInstance().GetCachedBatteryLevel(level, charging, discharging);
    }

    void SetVibration(bool on) override {
        Vibration_Set(on);
    }

    esp_err_t TouchEnterSleep() override {
        return ESP_ERR_NOT_SUPPORTED;
    }

    esp_err_t TouchWakeByReset() override {
        return ESP_ERR_NOT_SUPPORTED;
    }

private:
    Display* display_ = nullptr;
};

DECLARE_BOARD(MetalioEInk4PlusBoard);
