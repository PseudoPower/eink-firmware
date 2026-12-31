#pragma once

#include <stdint.h>
#include <esp_lcd_panel_io.h>
#include <driver/i2c_master.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief 通过共享外设总线接入触摸传输接口 */
esp_err_t I2cDeviceAdapters_NewTouch(uint8_t addr, esp_lcd_panel_io_handle_t* out);

/** @brief 通过共享外设总线探测外设 */
esp_err_t I2cDeviceAdapters_Probe(uint8_t addr, int timeout_ms);

#ifdef __cplusplus
}
#endif
