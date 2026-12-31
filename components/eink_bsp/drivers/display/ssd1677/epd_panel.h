#pragma once

#include <driver/gpio.h>
#include <driver/spi_master.h>
#include <esp_err.h>
#include <esp_lcd_panel_io.h>
#include <esp_lcd_panel_ops.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    spi_host_device_t spi_host;
    int               spi_clk_hz;
    gpio_num_t        pin_mosi;
    gpio_num_t        pin_sclk;
    gpio_num_t        pin_cs;
    gpio_num_t        pin_dc;
    gpio_num_t        pin_rst;
    gpio_num_t        pin_busy;
} ssd1677_panel_hw_cfg_t;

/**
 * @brief 按显式硬件引脚配置初始化 EPD SPI 与 SSD1677 panel
 */
esp_err_t EpdPanel_InitWithConfig(const ssd1677_panel_hw_cfg_t* cfg,
                                  esp_lcd_panel_io_handle_t* panel_io,
                                  esp_lcd_panel_handle_t* panel);

/**
 * @brief 使用当前板卡默认硬件引脚初始化 SSD1677 panel（由板级 board_display.cc 实现）
 * @param panel_io 出参 panel IO
 * @param panel 出参 panel
 */
void EpdPanel_Init(esp_lcd_panel_io_handle_t* panel_io, esp_lcd_panel_handle_t* panel);

#ifdef __cplusplus
}
#endif
