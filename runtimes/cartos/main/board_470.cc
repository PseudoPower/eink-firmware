// Metalio E-Ink4-Plus 的启动顺序，与 main/boards/metalio-e-ink4-plus 的板级构造一致，
// 去掉了界面与网络。修改一处时须核对另一处。
#include <algorithm>
#include <atomic>
#include <mutex>
#include <string>
#include <vector>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include "board.h"
#include "boards/common/display/frontlight.h"
#include "boards/common/display/panel_calibration_storage.h"
#include "boards/common/haptics/vibration.h"
#include "boards/common/input/buttons/io_expander/expander_button_input.h"
#include "boards/common/io/simple_uart.hpp"
#include "boards/common/monitor/system_monitor.h"
#include "boards/common/power/battery_gauge/battery_gauge.h"
#include "boards/common/power/cx25601n/charger_control.h"
#include "boards/common/rtc/pcf8563/rtc_service.h"
#include "boards/common/sensor/sc7a20h/accelerometer.h"
#include "boards/common/storage/SdCardManager.hpp"
#include "config.h"
#include "drivers/bus/shared_i2c_bus.h"
#include "drivers/display/epdiy/panel/epd_board_adapter.h"
#include "hal/usb_serial_jtag_ll.h"
#include "infra/storage/settings.h"
#include "infra/tasks/task_create.h"
#include "sysmgmt/power/policy/power_policy.h"
#include "usb_disk.h"

static constexpr const char* TAG = "Board470";
static std::atomic<int> s_vcom_mv{0};
static int s_fallback_vcom_mv;  // 读不到校准值时使用，由启动任务在读取前写入

static bool PrepareTouchController() {
    for (int attempt = 0; attempt < 2; ++attempt) {
        epd_board_adapter_tp_reset();
        if (!shared_i2c_bus_lock(1000)) {
            ESP_LOGW(TAG, "touch init I2C lock timeout");
            continue;
        }
        const auto read = [](uint8_t reg, uint8_t expected) {
            uint8_t value = 0;
            return shared_i2c_bus_transmit_receive_locked(I2C_NUM_1, TOUCH_I2C_ADDR, &reg, 1, &value, 1, 500) ==
                       ESP_OK &&
                   value == expected;
        };
        const uint8_t mode = 0;  // 中断触发模式
        const bool ready =
            read(0xa3, 0x64) && read(0x9f, 0x26) &&
            shared_i2c_bus_write_reg_locked(I2C_NUM_1, TOUCH_I2C_ADDR, 0xa4, &mode, 1, 50) == ESP_OK;
        shared_i2c_bus_unlock();
        if (ready) {
            return true;
        }
    }
    ESP_LOGE(TAG, "touch controller not ready, input disabled");
    return false;
}

// 前光沿用旧固件保存的亮度与色温，CartOS 暂时没有调节入口。
static void ApplySavedFrontlight() {
    Settings settings("frontlight", false);
    const int saved = settings.GetInt("cct", static_cast<int>(FrontlightCct::kOff));
    const bool known = saved >= static_cast<int>(FrontlightCct::kWarm) && saved <= static_cast<int>(FrontlightCct::kOff);
    auto& light = Frontlight::GetInstance();
    light.SetCct(known ? static_cast<FrontlightCct>(saved) : FrontlightCct::kOff);
    light.RestoreBrightness();
}

// 旧固件读不到校准值时按保存的黑色深度取电压，这里保持一致，画面才不会变浓或变淡。
static int SavedBlackDepthMv() {
    static constexpr int kDepthMv[] = {1200, 1600, 2000};
    Settings settings("screen", false);
    const int depth = settings.GetInt("black_depth", 0);
    return std::min(kDepthMv[depth >= 0 && depth <= 2 ? depth : 0], EPD_VCOM_MAX_MV);
}

static void SelectSpeaker();

// 校准值存放在蓝牙芯片中，读取要等它启动，因此先用板级默认电压出图。
static void UseAudioChip(void*) {
    SelectSpeaker();  // 会重试，成功说明芯片已经启动
    const auto result = PanelCalibrationStorageRead();
    if (result.error) {
        ESP_LOGW(TAG, "panel calibration stage=%s code=%s; VCOM -%d mV", result.stage, result.error,
                 s_fallback_vcom_mv);
        s_vcom_mv.store(s_fallback_vcom_mv);
    } else {
        s_vcom_mv.store(-result.vcom_mv);  // 存储的是负值，驱动要绝对值
    }
    vTaskDelete(nullptr);
}

// 音频芯片默认等待蓝牙连接，切到本地喇叭后才播放送去的声音，断电前一直有效。
static void SelectSpeaker() {
    auto& uart = SimpleUart::getInstance();
    static std::mutex mutex;
    static std::string reply;
    uart.registerCallback([](const std::vector<uint8_t>& data) {
        std::lock_guard<std::mutex> lock(mutex);
        reply.append(data.begin(), data.end());
    });
    bool selected = false;
    for (int attempt = 0; attempt < 3 && !selected; ++attempt) {
        std::lock_guard<std::recursive_timed_mutex> transaction(uart.commandMutex());
        uart.sendString("AT+RX=2\r\n");  // 播放方向：主控到芯片
        vTaskDelay(pdMS_TO_TICKS(700));
        {
            std::lock_guard<std::mutex> lock(mutex);
            reply.clear();
        }
        uart.sendString("AT+MODE=1\r\n");
        for (int i = 0; i < 20 && !selected; ++i) {
            vTaskDelay(pdMS_TO_TICKS(50));
            std::lock_guard<std::mutex> lock(mutex);
            selected = reply.find("SET MODE 1") != std::string::npos;
        }
    }
    uart.registerCallback(nullptr);
    ESP_LOGI(TAG, "speaker %s", selected ? "selected" : "did not answer");
}

const bsp_display_t* BoardStart(bsp_input_event_cb_t on_input) {
    const epd_board_adapter_cfg_t epd_cfg = {
#if CONFIG_METALIO_SINGLE_SLOT
        .audio_sel_as_output = false,
#else
        .audio_sel_as_output = true,
#endif
        .vcom_locked = false,
        .initial_vcom_mv = EPD_VCOM_MV,
        .min_vcom_mv = EPD_VCOM_MIN_MV,
        .max_vcom_mv = EPD_VCOM_MAX_MV,
    };
    epd_board_adapter_configure(&epd_cfg);
    const bsp_display_t* display = bsp_display_get();
    if (display->ops->init(display->ctx) != BSP_OK) {
        ESP_LOGE(TAG, "panel init failed");
        return nullptr;
    }
    SdCardManager::GetInstance().PrepareBootPins();
    SdCardManager::GetInstance().Mount();
    const bool touch = PrepareTouchController();
    const power_i2c_t bus = {I2C_NUM_1, shared_i2c_bus_lock, shared_i2c_bus_unlock, shared_i2c_bus_device_locked};
    BatteryGauge::GetInstance().Begin(&bus);
    ChargerControl_Init(&bus, "charger", "current_ma");
    auto& light = Frontlight::GetInstance();
    light.Init(FL_COOL_PIN, FL_WARM_PIN);
    light.SetOutputDeferred(true);
    ApplySavedFrontlight();
    RtcService_Init();
    Accelerometer_Init(&bus, [] { epd_board_adapter_gpio2_irq_subscribe(xTaskGetCurrentTaskHandle()); });
    if (const bsp_input_t* input = bsp_input_get(); touch && input->ops->init(input->ctx, on_input, nullptr) != BSP_OK) {
        ESP_LOGE(TAG, "touch input unavailable");
    }
    const VibrationConfig vibration = {
        .drive = VibrationDrive::Pwm,
        .output = VibrationOutput::ExpandedPin,
        .gpio = GPIO_NUM_NC,
        .active_high = true,
        .write_expanded = epd_board_adapter_motor_set,
        .feedback_pulse_ms = BOARD_VIBRATION_FEEDBACK_PULSE_MS,
        .pulse_ms = VIBRATION_MOTOR_PULSE_MS,
    };
    if (!epd_board_adapter_ioexp_ok() || Vibration_Init(vibration) != ESP_OK) {
        ESP_LOGW(TAG, "vibration unavailable");
    }
    ExpanderButtonInput_Init();
    SystemMonitor_Start();
    PowerPolicy::GetInstance().Init();
    epd_board_adapter_pa_set(false);

    auto& uart = SimpleUart::getInstance();
    if (uart.begin(BT_AUDIO_TX_PIN, BT_AUDIO_RX_PIN, 115200, UART_NUM_1)) {
        uart.registerObserver(PanelCalibrationStorageOnUartData);
        s_fallback_vcom_mv = SavedBlackDepthMv();
        if (FirmwareCreateTask(UseAudioChip, "audio_chip", 6144, nullptr, 2, nullptr, tskNO_AFFINITY, 0) != pdPASS) {
            ESP_LOGW(TAG, "panel calibration not read, no sound: no memory");
        }
    } else {
        ESP_LOGW(TAG, "audio chip UART unavailable");
    }
    light.SetOutputDeferred(false);
    return display;
}

int BoardTakePanelVcom() { return s_vcom_mv.exchange(0); }

// 串口与 U 盘各有引脚，共用一个插口，由模拟开关选择。换线前先让串口断开，电脑才会重新识别。
void BoardRouteUsb(bool to_disk) {
    usb_serial_jtag_ll_phy_enable_pad(false);
    epd_board_adapter_ana_sw_set(!to_disk);
    if (to_disk) {
        return;
    }
    vTaskDelay(pdMS_TO_TICKS(USB_DISK_QUIET_MS));
    usb_serial_jtag_ll_phy_set_defaults();
    usb_serial_jtag_ll_phy_enable_pad(true);
}

bool BoardTouchSleep() { return false; }
bool BoardTouchWake() { return false; }
