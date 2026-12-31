/**
 * @brief 397-Lite 板型的协处理器休眠/唤醒、电量查询与 P10 / UART GPIO 过渡钩子；
 *        启动引脚准备、ADC 充电检测与 GPIO15 关机脉冲由 eink_bsp 提供。
 */
#include <stdio.h>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstring>
#include <mutex>
#include <driver/gpio.h>
#include <driver/uart.h>
#include <esp_check.h>
#include <esp_lcd_touch_cst816s.h>
#include <esp_log.h>
#include <esp_sleep.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <iot_button.h>
#include <hal/gpio_ll.h>
#include "bsp_input.h"
#include "bsp_power.h"
#include "bsp_profile.h"
#include "boards/common/input/input.h"
#include "boards/common/io/IOExpander.hpp"
#include "boards/common/io/simple_uart.hpp"
#include "boards/common/io/uart_gpio/uart_gpio.h"
#include "boards/common/power/power_hw.h"
#include "boards/common/storage/SdCardManager.hpp"
#include "boards/common/storage/sd_access.h"
#include "config.h"
#include "drivers/bus/peripheral_i2c_bus.h"
#include "drivers/power/bsp_power_common.h"
#include "drivers/touch/bsp_input_common.h"
#include "drivers/touch/cst816s/touch_input.h"
#include "infra/storage/key_bindings.h"
#include "lite_power.h"

static const char* TAG = "PowerHw";

enum class PeripheralSupply { On, Off, Unknown };

static std::mutex s_peripheral_mutex;
static esp_lcd_panel_handle_t s_panel = nullptr;
static PeripheralSupply s_supply = PeripheralSupply::On;
static void (*s_after_touch_wake)() = nullptr;
static bool s_panel_needs_init = false;
static bool s_touch_held = false;
static bool s_sd_parked = false;
static bool s_standby_rails_prepared = false;

static std::atomic<bool> s_mode4_ack{false};
static std::atomic<bool> s_bt_chip_sleeping{false};
static bool s_wake_sent = false;
static bool s_wake_retried = false;

static std::mutex s_battery_mutex;
static char s_uart_line[128]{};
static size_t s_uart_line_len = 0;
static bool s_uart_line_overflow = false;
static int64_t s_battery_valid_until_us = 0;
static uint16_t s_battery_percent = 0;
static uint16_t s_battery_mv = 0;

static bool VolumeWakeEnabled() {
    return KeyBindingsNeedsWake(BindingKey::VolumeUp) || KeyBindingsNeedsWake(BindingKey::VolumeDown);
}

static void ParseBatteryReplyLocked(const char* reply, const char* end) {
    uint16_t percent = 0;
    uint16_t mv = 0;
    const auto soc = std::from_chars(reply, end, percent);
    if (soc.ec != std::errc{} || soc.ptr == end || *soc.ptr != ',' || percent > 100) {
        return;
    }
    const auto voltage = std::from_chars(soc.ptr + 1, end, mv);
    if (voltage.ec == std::errc{} && voltage.ptr == end && mv >= 2500 && mv <= 5000) {
        s_battery_percent = percent;
        s_battery_mv = mv;
        s_battery_valid_until_us = esp_timer_get_time() + 2LL * 1000 * 1000;
    }
}

void LitePowerOnUartData(const std::vector<uint8_t>& data) {
    static constexpr char kAck[] = "SET MODE 4";
    static size_t matched = 0;
    std::lock_guard<std::mutex> lock(s_battery_mutex);
    for (uint8_t ch : data) {
        matched = ch == kAck[matched] ? matched + 1 : size_t(ch == kAck[0]);
        if (matched == sizeof(kAck) - 1) {
            s_mode4_ack.store(true);
            matched = 0;
        }
        if (ch == '\r' || ch == '\n') {
            s_uart_line[s_uart_line_len] = '\0';
            if (!s_uart_line_overflow && !bsp_has_cap(BSP_CAP_BATTERY_GAUGE) && !s_bt_chip_sleeping.load()) {
                const char* reply = s_uart_line;
                while (*reply == ' ') {
                    ++reply;
                }
                size_t reply_len = std::strlen(reply);
                while (reply_len > 0 && reply[reply_len - 1] == ' ') {
                    --reply_len;
                }
                static constexpr char kBatteryPrefix[] = "AT+GBAT=";
                if (reply_len > sizeof(kBatteryPrefix) - 1 &&
                    std::strncmp(reply, kBatteryPrefix, sizeof(kBatteryPrefix) - 1) == 0) {
                    ParseBatteryReplyLocked(reply + sizeof(kBatteryPrefix) - 1, reply + reply_len);
                }
            }
            s_uart_line_len = 0;
            s_uart_line_overflow = false;
        } else if (ch >= 32 && ch < 127) {
            if (s_uart_line_len + 1 < sizeof(s_uart_line)) {
                s_uart_line[s_uart_line_len++] = static_cast<char>(ch);
            } else {
                s_uart_line_overflow = true;
            }
        }
    }
}

int64_t LitePollBattery(uint16_t& percent, uint16_t& voltage_mv) {
    if (bsp_has_cap(BSP_CAP_BATTERY_GAUGE)) {
        percent = 0;
        voltage_mv = 0;
        return 0;
    }
    auto& uart = SimpleUart::getInstance();
    esp_err_t result = ESP_ERR_INVALID_STATE;
    {
        std::unique_lock<std::recursive_timed_mutex> transaction(uart.commandMutex(), std::defer_lock);
        if (transaction.try_lock_for(std::chrono::milliseconds(50)) && !s_bt_chip_sleeping.load() &&
            uart.isInitialized()) {
            result = uart.sendString("AT+GBAT=1\r\n") ? ESP_OK : ESP_FAIL;
        }
    }
    int64_t valid_until = 0;
    {
        std::lock_guard<std::mutex> lock(s_battery_mutex);
        valid_until = s_battery_valid_until_us;
        const bool valid = valid_until && esp_timer_get_time() <= valid_until;
        percent = valid ? s_battery_percent : 0;
        voltage_mv = valid ? s_battery_mv : 0;
    }
    static unsigned failures = 0;
    if (result == ESP_FAIL || (result == ESP_OK && !voltage_mv)) {
        if (++failures == 2 || failures % 60 == 0) {
            ESP_LOGW(TAG, "operation=GBAT stage=%s failures=%u", result == ESP_FAIL ? "send" : "no_valid_reply",
                     failures);
        }
    } else {
        failures = 0;
    }
    return valid_until;
}

struct LitePeripheralPin {
    gpio_num_t pin;
    gpio_io_config_t saved;
};

static LitePeripheralPin s_comm_pins[] = {
    {BT_AUDIO_TX_PIN, {}}, {BT_AUDIO_RX_PIN, {}}, {AUDIO_I2S_SPK_GPIO_DOUT, {}},
    {AUDIO_I2S_MIC_GPIO_WS, {}}, {AUDIO_I2S_MIC_GPIO_DIN, {}}, {BT_CHIP_WAKE_GPIO, {}},
};

static LitePeripheralPin s_panel_pins[] = {
    {EPD_PIN_CS, {}}, {EPD_PIN_DC, {}}, {EPD_PIN_MOSI, {}}, {EPD_PIN_SCLK, {}},
};
static bool s_panel_pins_parked = false;

template<size_t N>
static esp_err_t SetPeripheralPinsParked(bool park, LitePeripheralPin (&pins)[N]) {
    for (auto& [pin, saved] : pins) {
        if (park) {
            ESP_RETURN_ON_ERROR(gpio_output_disable(pin), TAG, "park peripheral IO");
            ESP_RETURN_ON_ERROR(gpio_set_pull_mode(pin, GPIO_FLOATING), TAG, "float peripheral IO");
        } else {
            if (saved.oe) {
                gpio_ll_output_enable(&GPIO, pin);
            }
            gpio_ll_set_output_enable_ctrl(&GPIO, pin, saved.oe_ctrl_by_periph, saved.oe_inv);
            const auto pull = saved.pu ? (saved.pd ? GPIO_PULLUP_PULLDOWN : GPIO_PULLUP_ONLY)
                                       : (saved.pd ? GPIO_PULLDOWN_ONLY : GPIO_FLOATING);
            ESP_RETURN_ON_ERROR(gpio_set_pull_mode(pin, pull), TAG, "restore peripheral IO");
        }
    }
    return ESP_OK;
}

static esp_err_t SleepBtChipLocked() {
    if (VolumeWakeEnabled()) {
        ESP_LOGI(TAG, "Co-processor stays active for volume keys");
        return ESP_OK;
    }
    auto& uart = SimpleUart::getInstance();
    std::unique_lock<std::recursive_timed_mutex> transaction(uart.commandMutex(), std::defer_lock);
    if (!transaction.try_lock_for(std::chrono::milliseconds(100))) {
        ESP_LOGW(TAG, "Co-processor sleep skipped: UART busy");
        return ESP_OK;
    }
    for (auto& [pin, saved] : s_comm_pins) {
        ESP_RETURN_ON_ERROR(gpio_get_io_config(pin, &saved), TAG, "save peripheral IO");
    }
    s_mode4_ack.store(false);
    if (!uart.sendString("AT+MODE=4\r")) {
        ESP_LOGW(TAG, "Co-processor sleep command failed");
        return ESP_OK;
    }
    for (int i = 0; i < 50 && !s_mode4_ack.load(); ++i) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (!s_mode4_ack.load()) {
        if (IOExpander::getInstance().setLevel(IOExpander::Pin::SCREEN_SOCKET_PWR, false) == ESP_OK) {
            ESP_LOGW(TAG, "Co-processor mode 4 unconfirmed, UART active");
            return ESP_OK;
        }
        ESP_LOGW(TAG, "Co-processor mode 4 reply lost, UART offline");
    }
    UartGpioPause();
    s_bt_chip_sleeping.store(true);
    ESP_RETURN_ON_ERROR(SetPeripheralPinsParked(true, s_comm_pins), TAG, "park co-processor");
    ESP_LOGI(TAG, "Co-processor parked mode4_ack=%d", int(s_mode4_ack.load()));
    return ESP_OK;
}

esp_err_t LitePulseBtChipWake() {
    ESP_RETURN_ON_ERROR(gpio_set_direction(BT_CHIP_WAKE_GPIO, GPIO_MODE_INPUT), TAG, "sample BCLK");
    const int initial = gpio_get_level(BT_CHIP_WAKE_GPIO);
    for (int i = 0; i < 512; ++i) {
        if (gpio_get_level(BT_CHIP_WAKE_GPIO) != initial) {
            ESP_LOGI(TAG, "Co-processor BCLK active, skipping wake pulse");
            return ESP_OK;
        }
    }
    ESP_RETURN_ON_ERROR(gpio_set_level(BT_CHIP_WAKE_GPIO, 0), TAG, "preset co-processor wake");
    ESP_RETURN_ON_ERROR(gpio_od_enable(BT_CHIP_WAKE_GPIO), TAG, "co-processor open drain");
    ESP_RETURN_ON_ERROR(gpio_output_enable(BT_CHIP_WAKE_GPIO), TAG, "assert co-processor wake");
    vTaskDelay(pdMS_TO_TICKS(700) + 1);
    const int asserted = gpio_get_level(BT_CHIP_WAKE_GPIO);
    ESP_RETURN_ON_ERROR(gpio_output_disable(BT_CHIP_WAKE_GPIO), TAG, "release co-processor wake");
    ESP_RETURN_ON_ERROR(gpio_od_disable(BT_CHIP_WAKE_GPIO), TAG, "restore BCLK input");
    ESP_LOGI(TAG, "Co-processor wake BCLK before=%d low=%d released=%d", initial, asserted,
             gpio_get_level(BT_CHIP_WAKE_GPIO));
    return ESP_OK;
}

static esp_err_t WakeBtChip(std::unique_lock<std::mutex>& lock) {
    if (!s_bt_chip_sleeping.load()) {
        return ESP_OK;
    }
    if (!s_wake_sent) {
        ESP_RETURN_ON_ERROR(LitePulseBtChipWake(), TAG, "wake co-processor");
        ESP_RETURN_ON_ERROR(SetPeripheralPinsParked(false, s_comm_pins), TAG, "restore co-processor");
        ESP_RETURN_ON_ERROR(uart_set_pin(BT_AUDIO_UART_PORT, BT_AUDIO_TX_PIN, BT_AUDIO_RX_PIN,
                                         UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE), TAG, "restore co-processor UART");
        s_wake_sent = true;
    }
    lock.unlock();
    vTaskDelay(pdMS_TO_TICKS(700));
    lock.lock();
    if (!s_bt_chip_sleeping.load()) {
        return ESP_OK;
    }
    const esp_err_t protocol = UartGpioResume();
    if (protocol != ESP_OK) {
        if (protocol == ESP_ERR_TIMEOUT && !s_wake_retried) {
            s_wake_retried = true;
            ESP_LOGW(TAG, "Co-processor wake timeout, retrying once RX=%d", gpio_get_level(BT_AUDIO_RX_PIN));
            ESP_RETURN_ON_ERROR(SetPeripheralPinsParked(true, s_comm_pins), TAG, "park co-processor for retry");
            s_wake_sent = false;
        }
        return protocol;
    }
    ESP_RETURN_ON_ERROR(IOExpander::getInstance().setLevel(IOExpander::Pin::PA, false), TAG, "restore PA off");
    ESP_RETURN_ON_ERROR(IOExpander::getInstance().setLevel(IOExpander::Pin::CELL_RESET, false), TAG, "restore cellular reset");
    s_bt_chip_sleeping.store(false);
    s_wake_sent = false;
    s_wake_retried = false;
    ESP_LOGI(TAG, "Co-processor awake, GPIO restored");
    return ESP_OK;
}

static esp_err_t RestoreSupplyLocked() {
    if (s_bt_chip_sleeping.load()) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_supply == PeripheralSupply::On) {
        return ESP_OK;
    }
    ESP_RETURN_ON_ERROR(LiteSetTouchReset(0), TAG, "hold touch before P10");
    ESP_RETURN_ON_ERROR(gpio_set_level(SDMMC_CLK_PIN, 0), TAG, "preset SD CLK");
    gpio_config_t clock{};
    clock.pin_bit_mask = BIT64(SDMMC_CLK_PIN);
    clock.mode = GPIO_MODE_OUTPUT;
    ESP_RETURN_ON_ERROR(gpio_config(&clock), TAG, "hold SD CLK");
    ESP_RETURN_ON_ERROR(IOExpander::getInstance().setLevel(IOExpander::Pin::SCREEN_SOCKET_PWR, true), TAG, "restore P10");
    gpio_config_t lines{};
    lines.pin_bit_mask = BIT64(SDMMC_CMD_PIN) | BIT64(SDMMC_D0_PIN) | BIT64(SDMMC_DAT3_PIN);
    lines.mode = GPIO_MODE_INPUT;
    lines.pull_up_en = GPIO_PULLUP_ENABLE;
    ESP_RETURN_ON_ERROR(gpio_config(&lines), TAG, "restore SD pull-ups");
    vTaskDelay(pdMS_TO_TICKS(20));
    if (s_panel_pins_parked) {
        ESP_RETURN_ON_ERROR(SetPeripheralPinsParked(false, s_panel_pins), TAG, "restore panel IO");
        s_panel_pins_parked = false;
    }
    s_supply = PeripheralSupply::On;
    ESP_LOGI(TAG, "P10 on");
    return ESP_OK;
}

static esp_err_t RecoverTouchBus() {
    if (!PeripheralI2cBus_Lock(200)) {
        return ESP_ERR_TIMEOUT;
    }
    i2c_master_bus_handle_t bus = nullptr;
    esp_err_t err = i2c_master_get_bus_handle(PeripheralI2cBus_PowerBus()->port, &bus);
    if (err == ESP_OK) {
        err = i2c_master_bus_reset(bus);
    }
    if (err == ESP_OK) {
        err = i2c_master_probe(bus, ESP_LCD_TOUCH_IO_I2C_CST816S_ADDRESS, 100);
    }
    PeripheralI2cBus_Unlock();
    if (err != ESP_OK) {
        return err;
    }
    constexpr uint8_t kChipIdReg = 0xA7;
    uint8_t id = 0;
    err = power_i2c_write_read(PeripheralI2cBus_PowerBus(), ESP_LCD_TOUCH_IO_I2C_CST816S_ADDRESS,
                               kChipIdReg, &id, sizeof(id), 100);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "CST816S wake OK id=%u", unsigned(id));
    }
    return err;
}

static esp_err_t RestoreTouchLocked() {
    if (s_touch_held) {
        ESP_RETURN_ON_ERROR(touch_input_hw_reset_power_on(LiteSetTouchReset), TAG, "restore touch");
        s_touch_held = false;
    } else {
        ESP_RETURN_ON_ERROR(touch_input_hw_reset_pulse(LiteSetTouchReset), TAG, "wake touch");
    }
    esp_err_t err = RecoverTouchBus();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "touch wake probe code=%d SDA=%d SCL=%d, retry reset", int(err),
                 gpio_get_level(I2C_SDA_PIN), gpio_get_level(I2C_SCL_PIN));
        ESP_RETURN_ON_ERROR(touch_input_hw_reset_pulse(LiteSetTouchReset), TAG, "retry touch reset");
        err = RecoverTouchBus();
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "touch wake failed code=%d SDA=%d SCL=%d", int(err),
                 gpio_get_level(I2C_SDA_PIN), gpio_get_level(I2C_SCL_PIN));
        return err;
    }
    return ESP_OK;
}

static esp_err_t RestorePanelLocked() {
    ESP_RETURN_ON_ERROR(RestoreSupplyLocked(), TAG, "panel supply");
    if (!s_panel_needs_init) {
        return ESP_OK;
    }
    ESP_RETURN_ON_ERROR(esp_lcd_panel_reset(s_panel), TAG, "reset SSD1677");
    vTaskDelay(pdMS_TO_TICKS(100));
    ESP_RETURN_ON_ERROR(esp_lcd_panel_init(s_panel), TAG, "init SSD1677");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_invert_color(s_panel, true), TAG, "restore SSD1677 polarity");
    vTaskDelay(pdMS_TO_TICKS(100));
    s_panel_needs_init = false;
    ESP_LOGI(TAG, "SSD1677 restored");
    return ESP_OK;
}

void LitePowerBindPanel(esp_lcd_panel_handle_t panel, void (*after_touch_wake)()) {
    s_panel = panel;
    s_after_touch_wake = after_touch_wake;
}

esp_err_t LiteSetTouchReset(int level) {
    return IOExpander::getInstance().setLevel(IOExpander::Pin::TOUCH_RST, level != 0);
}

esp_err_t LiteWakeTouch() {
    std::lock_guard<std::mutex> lock(s_peripheral_mutex);
    const esp_err_t err = RestoreSupplyLocked();
    if (err != ESP_OK) {
        return err;
    }
    return RestoreTouchLocked();
}

bool power_hw_main_rail_is_on(void) {
    return true;
}

bool power_hw_main_rail_is_known(void) {
    return true;
}

esp_err_t power_hw_main_rail_set(bool on) {
    return on ? ESP_OK : ESP_ERR_NOT_SUPPORTED;
}

static bsp_err_t PreparePowerOffHook(void) {
    std::unique_lock<std::mutex> lock(s_peripheral_mutex);
    const esp_err_t wake = WakeBtChip(lock);
    if (wake != ESP_OK) {
        return bsp_err_from_esp(wake);
    }
    (void)IOExpander::getInstance().setLevel(IOExpander::Pin::PA, false);
    return bsp_err_from_esp(RestorePanelLocked());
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

    esp_err_t err = esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
    if (err != ESP_OK) {
        return bsp_err_from_esp(err);
    }
    gpio_wakeup_disable(BOOT_BUTTON_GPIO);
    gpio_wakeup_disable(POWER_BUTTON_GPIO);
    if (KeyBindingsNeedsWake(BindingKey::Boot)) {
        err = gpio_wakeup_enable(BOOT_BUTTON_GPIO, GPIO_INTR_LOW_LEVEL);
        if (err != ESP_OK) {
            return bsp_err_from_esp(err);
        }
    }
    if (KeyBindingsNeedsWake(BindingKey::Power)) {
        err = gpio_wakeup_enable(POWER_BUTTON_GPIO, GPIO_INTR_LOW_LEVEL);
        if (err != ESP_OK) {
            return bsp_err_from_esp(err);
        }
    }
    err = esp_sleep_enable_gpio_wakeup();
    if (err != ESP_OK) {
        return bsp_err_from_esp(err);
    }
    if (VolumeWakeEnabled()) {
        if (max_sleep_us == 0 || max_sleep_us > BOARD_STANDBY_KEY_POLL_US) {
            max_sleep_us = BOARD_STANDBY_KEY_POLL_US;
        }
    }
    if (max_sleep_us > 0) {
        err = esp_sleep_enable_timer_wakeup(max_sleep_us);
        if (err != ESP_OK) {
            return bsp_err_from_esp(err);
        }
    }

    fflush(stdout);
#if defined(CONFIG_ESP_CONSOLE_UART_NUM) && (CONFIG_ESP_CONSOLE_UART_NUM >= 0)
    uart_wait_tx_idle_polling(static_cast<uart_port_t>(CONFIG_ESP_CONSOLE_UART_NUM));
#endif
    {
        auto& uart = SimpleUart::getInstance();
        std::unique_lock<std::recursive_timed_mutex> transaction(uart.commandMutex(), std::defer_lock);
        if (!transaction.try_lock_for(std::chrono::milliseconds(100))) {
            return BSP_ERR_TIMEOUT;
        }
        err = esp_light_sleep_start();
    }

    const bool boot_low = gpio_get_level(BOOT_BUTTON_GPIO) == 0;
    const bool power_low = gpio_get_level(POWER_BUTTON_GPIO) == 0;
    uint32_t bsp_mask = (boot_low ? (1u << BSP_KEY_BOOT) : 0u) | (power_low ? (1u << BSP_KEY_POWER) : 0u);
    if (!s_bt_chip_sleeping.load()) {
        UartGpioRefreshInputs();
        auto& io = IOExpander::getInstance();
        uint8_t level = 1;
        if (io.getLevel(IOExpander::Pin::VOLUME_UP, &level) == ESP_OK && level == 0) {
            bsp_mask |= (1u << BSP_KEY_VOL_UP);
        }
        if (io.getLevel(IOExpander::Pin::VOLUME_DOWN, &level) == ESP_OK && level == 0) {
            bsp_mask |= (1u << BSP_KEY_VOL_DOWN);
        }
    }
    bsp_input_common_record_wake_key_mask(bsp_mask);
    gpio_wakeup_disable(BOOT_BUTTON_GPIO);
    gpio_wakeup_disable(POWER_BUTTON_GPIO);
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

esp_err_t power_hw_sd_park(void) {
    std::lock_guard<std::mutex> lock(s_peripheral_mutex);
    auto& sd = SdCardManager::GetInstance();
    if (s_sd_parked && !sd.HasCard()) {
        return ESP_OK;
    }
    if (!SdAccessIsQuiescing() || !SdAccessIsIdle()) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!sd.ParkForSleep()) {
        ESP_LOGE(TAG, "standby SD park failed");
        return ESP_FAIL;
    }
    s_sd_parked = true;
    return ESP_OK;
}

esp_err_t power_hw_sd_restore(void) {
    std::lock_guard<std::mutex> lock(s_peripheral_mutex);
    if (!s_sd_parked) {
        return ESP_OK;
    }
    ESP_RETURN_ON_ERROR(RestoreSupplyLocked(), TAG, "SD supply");
    const int cmd = gpio_get_level(SDMMC_CMD_PIN);
    const int d0 = gpio_get_level(SDMMC_D0_PIN);
    const int dat3 = gpio_get_level(SDMMC_DAT3_PIN);
    if (!SdCardManager::GetInstance().RestoreFromSleep()) {
        ESP_LOGE(TAG, "standby SD restore failed, pre-mount CMD=%d D0=%d DAT3=%d", cmd, d0, dat3);
        return ESP_FAIL;
    }
    s_sd_parked = false;
    return ESP_OK;
}

static bsp_err_t StandbyRailsParkHook(void) {
    if (!s_standby_rails_prepared) {
        power_hw_network_prepare_off();
        s_standby_rails_prepared = true;
    }
    if (power_hw_sleep_cancelled()) {
        return BSP_ERR_ABORTED;
    }
    std::lock_guard<std::mutex> lock(s_peripheral_mutex);
    if (s_supply == PeripheralSupply::Off) {
        return BSP_OK;
    }
    if (!s_panel || !s_sd_parked || !SdAccessIsQuiescing() || !SdAccessIsIdle() ||
        SdCardManager::GetInstance().HasCard()) {
        return BSP_ERR_INVALID_STATE;
    }
    s_touch_held = true;
    if (LiteSetTouchReset(0) != ESP_OK) {
        return BSP_ERR_IO;
    }
    s_panel_needs_init = true;
    if (gpio_set_level(EPD_PIN_RST, 0) != ESP_OK) {
        return BSP_ERR_IO;
    }
    gpio_config_t sd_pins{};
    sd_pins.pin_bit_mask = BIT64(SDMMC_CLK_PIN) | BIT64(SDMMC_CMD_PIN) |
                           BIT64(SDMMC_D0_PIN) | BIT64(SDMMC_DAT3_PIN);
    sd_pins.mode = GPIO_MODE_INPUT;
    sd_pins.pull_down_en = GPIO_PULLDOWN_ENABLE;
    s_supply = PeripheralSupply::Unknown;
    if (gpio_config(&sd_pins) != ESP_OK) {
        return BSP_ERR_IO;
    }
    for (auto& [pin, saved] : s_panel_pins) {
        if (gpio_get_io_config(pin, &saved) != ESP_OK) {
            return BSP_ERR_IO;
        }
    }
    s_panel_pins_parked = true;
    if (SetPeripheralPinsParked(true, s_panel_pins) != ESP_OK) {
        return BSP_ERR_IO;
    }
    if (IOExpander::getInstance().setLevel(IOExpander::Pin::SCREEN_SOCKET_PWR, false) != ESP_OK) {
        return BSP_ERR_IO;
    }
    s_supply = PeripheralSupply::Off;
    ESP_LOGI(TAG, "P10 off");
    return bsp_err_from_esp(SleepBtChipLocked());
}

static bsp_err_t StandbyRailsRestoreHook(void) {
    {
        std::unique_lock<std::mutex> lock(s_peripheral_mutex);
        const esp_err_t wake = WakeBtChip(lock);
        if (wake != ESP_OK) {
            return bsp_err_from_esp(wake);
        }
        const esp_err_t panel = RestorePanelLocked();
        if (panel != ESP_OK) {
            return bsp_err_from_esp(panel);
        }
        if (s_touch_held) {
            if (RestoreTouchLocked() == ESP_OK && s_after_touch_wake) {
                s_after_touch_wake();
            }
        }
    }
    if (!s_standby_rails_prepared) {
        return BSP_OK;
    }
    s_standby_rails_prepared = false;
    power_hw_network_restored(true);
    return BSP_OK;
}

static bsp_err_t SetRailHook(bsp_power_rail_t rail, bool on) {
    if (rail == BSP_RAIL_SCREEN) {
        return bsp_err_from_esp(IOExpander::getInstance().setLevel(IOExpander::Pin::SCREEN_SOCKET_PWR, on));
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
        .power_off = nullptr,  // 由 eink_bsp/boards/metalio_eink4_lite/board_power.cc 直接经 GPIO15 执行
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
