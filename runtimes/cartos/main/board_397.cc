// Metalio E-Ink4 的启动顺序，与 main/boards/metalio-e-ink-4 的板级构造一致，
// 去掉了界面与网络。修改一处时须核对另一处。
#include <memory>
#include <driver/i2c_master.h>
#include <esp_lcd_touch.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include "board.h"
#include "boards/common/haptics/vibration.h"
#include "boards/common/input/buttons/gpio/gpio_button_input.h"
#include "boards/common/io/IOExpander.hpp"
#include "boards/common/monitor/system_monitor.h"
#include "boards/common/power/battery_gauge/battery_gauge.h"
#include "boards/common/power/cx25601n/charger_control.h"
#include "boards/common/power/power_hw.h"
#include "boards/common/sensor/sc7a20h/accelerometer.h"
#include "boards/common/storage/SdCardManager.hpp"
#include "config.h"
#include "drivers/bus/peripheral_i2c_bus.h"
#include "drivers/io_expander/tca95xx/tca95xx_driver.h"
#include "drivers/rtc/pcf8563/pcf8563.h"
#include "drivers/touch/cst816s/touch_input.h"
#include "infra/time/time_service.h"
#include "sysmgmt/power/policy/power_policy.h"

static constexpr const char* TAG = "Board397";
static bool s_touch_ready = false;

static esp_err_t SetTouchReset(int level) {
    return IOExpander::getInstance().setLevel(IOExpander::Pin::TOUCH_RST, level != 0);
}

static bool InitExpander(i2c_master_bus_handle_t* bus) {
    auto& io = IOExpander::getInstance();
    const esp_err_t mapping = io.setPinMap({
        {IOExpander::Pin::SCREEN_SOCKET_PWR, IOX_PIN_SCREEN_SOCKET_PWR},
        {IOExpander::Pin::MAIN_PWR, IOX_PIN_MAIN_PWR},
        {IOExpander::Pin::PA, IOX_PIN_PA},
        {IOExpander::Pin::PA_SWITCH, IOX_PIN_PA_SWITCH},
        {IOExpander::Pin::VOLUME_DOWN, IOX_PIN_VOLUME_DOWN, IOExpander::Direction::kInput},
        {IOExpander::Pin::VOLUME_UP, IOX_PIN_VOLUME_UP, IOExpander::Direction::kInput},
        {IOExpander::Pin::TOUCH_RST, IOX_PIN_TOUCH_RST},
        {IOExpander::Pin::PWR_KEY_PULSE, IOX_PIN_PWR_KEY_PULSE},
        {IOExpander::Pin::ACCEL_INT, IOX_PIN_ACCEL_INT, IOExpander::Direction::kInput},
        {IOExpander::Pin::USB_MUX_SEL, IOX_PIN_USB_MUX_SEL},
    });
    if (mapping != ESP_OK) {
        ESP_LOGE(TAG, "expander pin map: %s", esp_err_to_name(mapping));
        return false;
    }
    esp_err_t err = io.begin(*bus, IO_EXPANDER_I2C_ADDR);
    if (err != ESP_OK && io.handle() == nullptr) {
        PeripheralI2cBus_Recreate(bus);
        vTaskDelay(pdMS_TO_TICKS(50));
        err = io.begin(*bus, IO_EXPANDER_I2C_ADDR);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "expander unavailable: %s", esp_err_to_name(err));
        return false;
    }
    ESP_ERROR_CHECK(io.setLevel(IOExpander::Pin::MAIN_PWR, true));
    power_hw_main_rail_set(true);
    ESP_ERROR_CHECK(io.setLevel(IOExpander::Pin::SCREEN_SOCKET_PWR, true));
    ESP_ERROR_CHECK(io.setLevel(IOExpander::Pin::PA_SWITCH, false));
    ESP_ERROR_CHECK(io.setLevel(IOExpander::Pin::PA, false));
    ESP_ERROR_CHECK(io.setLevel(IOExpander::Pin::PWR_KEY_PULSE, true));
    ESP_ERROR_CHECK(io.setLevel(IOExpander::Pin::USB_MUX_SEL, true));
    ESP_ERROR_CHECK(touch_input_hw_reset_power_on(SetTouchReset));
    if (const esp_err_t irq = Tca95xx_ConfigureIntGpio(IO_EXPANDER_INT_GPIO); irq != ESP_OK) {
        ESP_LOGW(TAG, "expander interrupt: %s", esp_err_to_name(irq));
    }
    return true;
}

const bsp_display_t* BoardStart(bsp_input_event_cb_t on_input) {
    static i2c_master_bus_handle_t bus = nullptr;
    PeripheralI2cBus_Create(&bus, I2C_SDA_PIN, I2C_SCL_PIN);
    const bool expander = InitExpander(&bus);
    SdCardManager::GetInstance().PrepareBootPins();
    SdCardManager::GetInstance().Mount();
    const power_i2c_t* power_bus = PeripheralI2cBus_PowerBus();
    BatteryGauge::GetInstance().Begin(power_bus);
    const VibrationConfig vibration = {
        .drive = VibrationDrive::Gpio,
        .output = VibrationOutput::DirectPin,
        .gpio = VIBRATION_MOTOR_GPIO,
        .active_high = true,
        .write_expanded = nullptr,
        .feedback_pulse_ms = BOARD_VIBRATION_FEEDBACK_PULSE_MS,
        .pulse_ms = VIBRATION_MOTOR_PULSE_MS,
    };
    if (Vibration_Init(vibration) != ESP_OK) {
        ESP_LOGW(TAG, "vibration unavailable");
    }
    Accelerometer_Init(power_bus, nullptr);
    if (Pcf8563::GetInstance().Begin(power_bus)) {
        TimeServiceRestoreRtc();
    }
    ChargerControl_Init(power_bus, "charge", "ichg_ma");

    const bsp_display_t* display = bsp_display_get();
    if (!expander || display->ops->init(display->ctx) != BSP_OK) {
        ESP_LOGE(TAG, "panel init failed");
        return nullptr;
    }
    const bsp_input_t* input = bsp_input_get();
    esp_lcd_touch_handle_t touch = nullptr;
    s_touch_ready = touch_input_init(bus, &touch) == ESP_OK &&
                    input->ops->init(input->ctx, on_input, nullptr) == BSP_OK;
    if (!s_touch_ready) {
        ESP_LOGE(TAG, "touch input unavailable");
    }
    static Button boot(BOOT_BUTTON_GPIO, false, kBootLongPressMs);
    static Button power(POWER_BUTTON_GPIO, false, kPowerLongPressMs);
    static std::unique_ptr<Button> volume_up, volume_down;
    static PowerKeyGestureState power_key;
    GpioButtonInput_Init(boot, power, volume_up, volume_down, power_key);
    SystemMonitor_Start();
    PowerPolicy::GetInstance().Init();
    return display;
}

int BoardTakePanelVcom() { return 0; }

void BoardRouteUsb(bool) {}

bool BoardTouchSleep() {
    const bsp_input_t* input = bsp_input_get();
    return s_touch_ready && input->ops->sleep(input->ctx) == BSP_OK;
}

bool BoardTouchWake() {
    const bsp_input_t* input = bsp_input_get();
    return s_touch_ready && input->ops->wake(input->ctx) == BSP_OK;
}
