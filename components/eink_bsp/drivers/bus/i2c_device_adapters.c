#include <stdlib.h>
#include <esp_lcd_panel_io_interface.h>
#include <esp_check.h>
#include "drivers/bus/i2c_device_adapters.h"
#include "drivers/bus/peripheral_i2c_bus.h"

static const char* TAG = "I2cDeviceAdapters";

typedef struct {
    esp_lcd_panel_io_t base;  // 保留 CST816S 托管驱动的传输接口
    uint8_t addr;             // 设备地址，句柄由共享总线持有
} touch_io_t;

esp_err_t I2cDeviceAdapters_Probe(uint8_t addr, int timeout_ms) {
    return power_i2c_probe(PeripheralI2cBus_PowerBus(), addr, timeout_ms);
}

static esp_err_t touch_read(esp_lcd_panel_io_t* io, int cmd, void* data, size_t len) {
    if (cmd < 0 || cmd > 255) {
        return ESP_ERR_INVALID_ARG;
    }
    return power_i2c_write_read(PeripheralI2cBus_PowerBus(), ((touch_io_t*)io)->addr, (uint8_t)cmd, data, len, 50);
}

static esp_err_t touch_write(esp_lcd_panel_io_t* io, int cmd, const void* data, size_t len) {
    if (cmd < 0 || cmd > 255) {
        return ESP_ERR_INVALID_ARG;
    }
    return power_i2c_write_reg(PeripheralI2cBus_PowerBus(), ((touch_io_t*)io)->addr, (uint8_t)cmd, data, len, 50);
}

static esp_err_t touch_delete(esp_lcd_panel_io_t* io) {
    free(io);
    return ESP_OK;
}

esp_err_t I2cDeviceAdapters_NewTouch(uint8_t addr, esp_lcd_panel_io_handle_t* out) {
    ESP_RETURN_ON_FALSE(out && addr <= 0x7f, ESP_ERR_INVALID_ARG, TAG, "invalid touch arguments");
    *out = NULL;
    touch_io_t* io = calloc(1, sizeof(*io));
    ESP_RETURN_ON_FALSE(io, ESP_ERR_NO_MEM, TAG, "touch transport allocation failed");
    io->addr = addr;
    io->base.rx_param = touch_read;
    io->base.tx_param = touch_write;
    io->base.del = touch_delete;
    *out = &io->base;
    return ESP_OK;
}
