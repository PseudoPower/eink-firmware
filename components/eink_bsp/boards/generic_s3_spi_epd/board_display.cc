#include <esp_check.h>
#include "bsp_display.h"
#include "boards/generic_s3_spi_epd/board_pins.h"
#include "drivers/display/ssd1677/epd_panel.h"
#include "drivers/display/ssd1677/ssd1677_bsp_display.h"

static ssd1677_bsp_display_ctx_t s_generic_disp_ctx = {
    .hw_cfg = {
        .spi_host   = BSP_EPD_SPI_HOST,
        .spi_clk_hz = BSP_EPD_SPI_CLK_HZ,
        .pin_mosi   = BSP_PIN_EPD_MOSI,
        .pin_sclk   = BSP_PIN_EPD_SCLK,
        .pin_cs     = BSP_PIN_EPD_CS,
        .pin_dc     = BSP_PIN_EPD_DC,
        .pin_rst    = BSP_PIN_EPD_RST,
        .pin_busy   = BSP_PIN_EPD_BUSY,
    },
    .panel_io     = nullptr,
    .panel        = nullptr,
    .panel_fb     = nullptr,
    .seq          = 0u,
    .initialized  = false,
    .sleeping     = false,
    .inverted     = false,
    .has_previous = false,
};

static bsp_display_t s_generic_disp = {
    .ops = &k_ssd1677_bsp_display_ops,
    .ctx = &s_generic_disp_ctx,
};

extern "C" void EpdPanel_Init(esp_lcd_panel_io_handle_t *panel_io, esp_lcd_panel_handle_t *panel) {
    if (panel_io == nullptr || panel == nullptr) {
        return;
    }
    ESP_ERROR_CHECK(ssd1677_bsp_ensure_handles(&s_generic_disp_ctx, panel_io, panel));
}

extern "C" bsp_display_t *bsp_display_get(void) {
    return &s_generic_disp;
}
