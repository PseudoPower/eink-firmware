#pragma once

#include <esp_lcd_panel_io.h>
#include <esp_lcd_panel_ops.h>
#include "bsp_display.h"
#include "drivers/display/ssd1677/epd_panel.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    ssd1677_panel_hw_cfg_t    hw_cfg;
    esp_lcd_panel_io_handle_t panel_io;
    esp_lcd_panel_handle_t    panel;
    uint8_t                  *panel_fb;
    uint32_t                  seq;
    bool                      initialized;
    bool                      sleeping;
    bool                      inverted;
    bool                      has_previous;
} ssd1677_bsp_display_ctx_t;

extern const bsp_display_ops_t k_ssd1677_bsp_display_ops;

/**
 * @brief Ensure the SSD1677 panel is initialized and return its native handles.
 *        Shares the exact handles managed by bsp_display_ops_t.
 */
esp_err_t ssd1677_bsp_ensure_handles(ssd1677_bsp_display_ctx_t *ctx,
                                     esp_lcd_panel_io_handle_t *out_io,
                                     esp_lcd_panel_handle_t *out_panel);

#ifdef __cplusplus
}
#endif
