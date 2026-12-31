#include <cstring>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include "drivers/display/ssd1677/epd_i1_rotate.h"
#include "drivers/display/ssd1677/esp_lcd_panel_ssd1677.h"
#include "drivers/display/ssd1677/esp_lcd_ssd1677_commands.h"
#include "drivers/display/ssd1677/ssd1677_bsp_display.h"

static const char *TAG = "BspDispSsd1677";

static constexpr uint16_t kPortraitW = SSD1677_PANEL_HEIGHT; /* 480 */
static constexpr uint16_t kPortraitH = SSD1677_PANEL_WIDTH;  /* 800 */

static uint8_t *ensure_panel_fb(ssd1677_bsp_display_ctx_t *self) {
    if (self->panel_fb != nullptr) {
        return self->panel_fb;
    }
    self->panel_fb = static_cast<uint8_t *>(
        heap_caps_malloc(SSD1677_PANEL_BUFFER_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (self->panel_fb == nullptr) {
        self->panel_fb = static_cast<uint8_t *>(
            heap_caps_malloc(SSD1677_PANEL_BUFFER_SIZE, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    }
    if (self->panel_fb != nullptr) {
        std::memset(self->panel_fb, 0xFF, SSD1677_PANEL_BUFFER_SIZE);
    }
    return self->panel_fb;
}

static void convert_portrait_to_panel_i1(uint8_t *dst, const bsp_frame_view_t *frame) {
    constexpr int panel_w = SSD1677_PANEL_WIDTH;   /* 800 */
    constexpr int panel_h = SSD1677_PANEL_HEIGHT;  /* 480 */
    constexpr int dst_stride = panel_w / 8;        /* 100 */

    if (frame->format == BSP_PIXFMT_I1 && frame->stride_bytes == (kPortraitW / 8)) {
        EpdOverlayPortrait(dst, frame->pixels, panel_w, panel_h, 0, 0, kPortraitW, kPortraitH);
        return;
    }

    std::memset(dst, 0xFF, SSD1677_PANEL_BUFFER_SIZE);
    if (frame->format == BSP_PIXFMT_I1) {
        for (int ly = 0; ly < kPortraitH; ++ly) {
            const uint8_t *srow = frame->pixels + static_cast<size_t>(ly) * frame->stride_bytes;
            const int px = ly;
            const int dst_byte = px >> 3;
            const uint8_t dst_mask = static_cast<uint8_t>(0x80u >> (px & 7));
            for (int lx = 0; lx < kPortraitW; ++lx) {
                const bool white = (srow[lx >> 3] & (0x80u >> (lx & 7))) != 0u;
                const int py = panel_h - 1 - lx;
                if (!white) {
                    dst[py * dst_stride + dst_byte] &= static_cast<uint8_t>(~dst_mask);
                }
            }
        }
        return;
    }

    /* BSP_PIXFMT_L8: 4x4 ordered Bayer dither to 1bpp (0=black, 255=white). */
    static constexpr uint8_t kBayer4x4[4][4] = {
        {0, 8, 2, 10},
        {12, 4, 14, 6},
        {3, 11, 1, 9},
        {15, 7, 13, 5},
    };
    for (int ly = 0; ly < kPortraitH; ++ly) {
        const uint8_t *srow = frame->pixels + static_cast<size_t>(ly) * frame->stride_bytes;
        const int px = ly;
        const int dst_byte = px >> 3;
        const uint8_t dst_mask = static_cast<uint8_t>(0x80u >> (px & 7));
        const uint8_t *bayer_row = kBayer4x4[ly & 3];
        for (int lx = 0; lx < kPortraitW; ++lx) {
            const uint8_t v = srow[lx];
            const uint8_t threshold = static_cast<uint8_t>(bayer_row[lx & 3] * 16u + 8u);
            if (v < threshold) {
                const int py = panel_h - 1 - lx;
                dst[py * dst_stride + dst_byte] &= static_cast<uint8_t>(~dst_mask);
            }
        }
    }
}

esp_err_t ssd1677_bsp_ensure_handles(ssd1677_bsp_display_ctx_t *ctx,
                                     esp_lcd_panel_io_handle_t *out_io,
                                     esp_lcd_panel_handle_t *out_panel) {
    if (ctx == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!ctx->initialized) {
        const esp_err_t err = EpdPanel_InitWithConfig(&ctx->hw_cfg, &ctx->panel_io, &ctx->panel);
        if (err != ESP_OK) {
            return err;
        }
        ctx->initialized = true;
        ctx->sleeping = false;
        ctx->inverted = false;
        ctx->has_previous = false;
    }
    if (out_io != nullptr) {
        *out_io = ctx->panel_io;
    }
    if (out_panel != nullptr) {
        *out_panel = ctx->panel;
    }
    return ESP_OK;
}

static bsp_err_t ssd1677_disp_init(void *raw_ctx) {
    auto *self = static_cast<ssd1677_bsp_display_ctx_t *>(raw_ctx);
    if (self == nullptr) {
        return BSP_ERR_INVALID_ARG;
    }
    return bsp_err_from_esp(ssd1677_bsp_ensure_handles(self, nullptr, nullptr));
}

static bsp_err_t ssd1677_disp_deinit(void *raw_ctx) {
    auto *self = static_cast<ssd1677_bsp_display_ctx_t *>(raw_ctx);
    if (self == nullptr) {
        return BSP_ERR_INVALID_ARG;
    }
    if (self->panel_fb != nullptr) {
        heap_caps_free(self->panel_fb);
        self->panel_fb = nullptr;
    }
    if (self->panel != nullptr) {
        (void)esp_lcd_panel_del(self->panel);
        self->panel = nullptr;
    }
    if (self->panel_io != nullptr) {
        (void)esp_lcd_panel_io_del(self->panel_io);
        self->panel_io = nullptr;
    }
    self->initialized = false;
    self->sleeping = false;
    self->has_previous = false;
    return BSP_OK;
}

static void ssd1677_disp_get_caps(void *raw_ctx, bsp_display_caps_t *out_caps) {
    (void)raw_ctx;
    if (out_caps == nullptr) {
        return;
    }
    *out_caps = {};
    out_caps->controller_name       = "SSD1677";
    out_caps->native_format         = BSP_PIXFMT_I1;
    out_caps->supported_formats     = (uint32_t)(BSP_PIXFMT_I1 | BSP_PIXFMT_L8);
    out_caps->gray_levels           = 2u;
    out_caps->gamma_x100            = 100u;
    out_caps->refresh_mode_mask     = (1u << BSP_REFRESH_FAST) |
                                      (1u << BSP_REFRESH_CLEAR) |
                                      (1u << BSP_REFRESH_FULL);
    out_caps->supports_partial_rect = false;
    out_caps->supports_async_submit = false;
    out_caps->supports_hw_invert    = true;
    out_caps->supports_page_wipe    = false;
    out_caps->supports_temp_sensor  = false;
    out_caps->supports_vcom         = false;
    out_caps->default_vcom_mv       = 0;
    out_caps->min_vcom_mv           = 0;
    out_caps->max_vcom_mv           = 0;
}

static bsp_err_t ssd1677_disp_get_framebuffer(void *raw_ctx, bsp_framebuffer_t *out_fb) {
    (void)raw_ctx;
    (void)out_fb;
    return BSP_ERR_NOT_SUPPORTED;
}

static bsp_err_t ssd1677_disp_wake(void *raw_ctx) {
    auto *self = static_cast<ssd1677_bsp_display_ctx_t *>(raw_ctx);
    if (self == nullptr) {
        return BSP_ERR_INVALID_ARG;
    }
    if (!self->initialized) {
        return ssd1677_disp_init(raw_ctx);
    }
    if (!self->sleeping) {
        return BSP_OK;
    }
    esp_err_t err = esp_lcd_panel_reset(self->panel);
    if (err == ESP_OK) {
        vTaskDelay(pdMS_TO_TICKS(100));
        err = esp_lcd_panel_init(self->panel);
    }
    if (err == ESP_OK) {
        err = esp_lcd_panel_invert_color(self->panel, !self->inverted);
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (err == ESP_OK) {
        self->sleeping = false;
        self->has_previous = false;
    }
    return bsp_err_from_esp(err);
}

static bsp_err_t ssd1677_disp_sleep(void *raw_ctx) {
    auto *self = static_cast<ssd1677_bsp_display_ctx_t *>(raw_ctx);
    if (self == nullptr) {
        return BSP_ERR_INVALID_ARG;
    }
    if (!self->initialized || self->sleeping) {
        return BSP_OK;
    }
    const esp_err_t err = epaper_panel_deep_sleep(self->panel);
    if (err == ESP_OK) {
        self->sleeping = true;
    }
    return bsp_err_from_esp(err);
}

static bsp_err_t ssd1677_disp_submit(void *raw_ctx,
                                     const bsp_frame_view_t *frame,
                                     const bsp_rect_t *dirty,
                                     bsp_refresh_mode_t mode,
                                     uint32_t *out_seq) {
    (void)dirty;
    auto *self = static_cast<ssd1677_bsp_display_ctx_t *>(raw_ctx);
    if (self == nullptr || frame == nullptr || frame->pixels == nullptr) {
        return BSP_ERR_INVALID_ARG;
    }
    if (frame->width != kPortraitW || frame->height != kPortraitH) {
        return BSP_ERR_INVALID_ARG;
    }
    if (frame->format == BSP_PIXFMT_I1) {
        if (frame->stride_bytes < (kPortraitW + 7u) / 8u) {
            return BSP_ERR_INVALID_ARG;
        }
    } else if (frame->format == BSP_PIXFMT_L8) {
        if (frame->stride_bytes < kPortraitW) {
            return BSP_ERR_INVALID_ARG;
        }
    } else {
        return BSP_ERR_NOT_SUPPORTED;
    }

    if (!self->initialized) {
        const bsp_err_t init_err = ssd1677_disp_init(raw_ctx);
        if (init_err != BSP_OK) {
            return init_err;
        }
    } else if (self->sleeping) {
        const bsp_err_t wake_err = ssd1677_disp_wake(raw_ctx);
        if (wake_err != BSP_OK) {
            return wake_err;
        }
    }

    uint8_t *fb = ensure_panel_fb(self);
    if (fb == nullptr) {
        return BSP_ERR_NO_MEM;
    }
    convert_portrait_to_panel_i1(fb, frame);

    const bool partial = (mode == BSP_REFRESH_FAST || mode == BSP_REFRESH_BALANCED) && self->has_previous;
    esp_err_t err = ESP_OK;
    if (partial) {
        err = epaper_panel_prepare_for_partial(self->panel);
        if (err == ESP_OK) {
            err = epaper_panel_set_refresh_mode(self->panel, SSD1677_EPAPER_REFRESH_PARTIAL);
        }
        if (err == ESP_OK) {
            err = epaper_panel_set_bitmap_color(self->panel, SSD1677_EPAPER_BITMAP_CURRENT);
        }
        if (err == ESP_OK) {
            err = esp_lcd_panel_draw_bitmap(self->panel, 0, 0, SSD1677_PANEL_WIDTH, SSD1677_PANEL_HEIGHT, fb);
        }
        if (err == ESP_OK) {
            err = epaper_panel_refresh_screen(self->panel);
        }
        if (err == ESP_OK) {
            err = epaper_panel_wait_busy(self->panel);
        }
        if (err == ESP_OK) {
            err = epaper_panel_set_bitmap_color(self->panel, SSD1677_EPAPER_BITMAP_PREVIOUS);
            if (err == ESP_OK) {
                err = esp_lcd_panel_draw_bitmap(self->panel, 0, 0, SSD1677_PANEL_WIDTH, SSD1677_PANEL_HEIGHT, fb);
            }
        }
    } else {
        const esp_lcd_ssd1677_refresh_mode_t hw_mode =
            (mode == BSP_REFRESH_CLEAR) ? SSD1677_EPAPER_REFRESH_FULL_FAST : SSD1677_EPAPER_REFRESH_FULL;
        err = epaper_panel_set_refresh_mode(self->panel, hw_mode);
        if (err == ESP_OK) {
            err = epaper_panel_set_bitmap_color(self->panel, SSD1677_EPAPER_BITMAP_PREVIOUS);
        }
        if (err == ESP_OK) {
            err = esp_lcd_panel_draw_bitmap(self->panel, 0, 0, SSD1677_PANEL_WIDTH, SSD1677_PANEL_HEIGHT, fb);
        }
        if (err == ESP_OK) {
            err = epaper_panel_set_bitmap_color(self->panel, SSD1677_EPAPER_BITMAP_CURRENT);
        }
        if (err == ESP_OK) {
            err = esp_lcd_panel_draw_bitmap(self->panel, 0, 0, SSD1677_PANEL_WIDTH, SSD1677_PANEL_HEIGHT, fb);
        }
        if (err == ESP_OK) {
            err = epaper_panel_refresh_screen(self->panel);
        }
    }

    if (err != ESP_OK) {
        ESP_LOGW(TAG, "submit failed: %s", esp_err_to_name(err));
        return bsp_err_from_esp(err);
    }

    self->has_previous = true;
    ++self->seq;
    if (out_seq != nullptr) {
        *out_seq = self->seq;
    }
    return BSP_OK;
}

static bsp_err_t ssd1677_disp_wait(void *raw_ctx, uint32_t seq, uint32_t timeout_ms) {
    (void)raw_ctx;
    (void)seq;
    (void)timeout_ms;
    return BSP_OK;
}

static bsp_err_t ssd1677_disp_set_inverted(void *raw_ctx, bool invert) {
    auto *self = static_cast<ssd1677_bsp_display_ctx_t *>(raw_ctx);
    if (self == nullptr) {
        return BSP_ERR_INVALID_ARG;
    }
    self->inverted = invert;
    if (!self->initialized || self->panel == nullptr) {
        return BSP_OK;
    }
    return bsp_err_from_esp(esp_lcd_panel_invert_color(self->panel, !invert));
}

const bsp_display_ops_t k_ssd1677_bsp_display_ops = {
    .init              = ssd1677_disp_init,
    .deinit            = ssd1677_disp_deinit,
    .get_caps          = ssd1677_disp_get_caps,
    .get_framebuffer   = ssd1677_disp_get_framebuffer,
    .submit            = ssd1677_disp_submit,
    .wait              = ssd1677_disp_wait,
    .sleep             = ssd1677_disp_sleep,
    .wake              = ssd1677_disp_wake,
    .abort_pending     = nullptr,
    .set_inverted      = ssd1677_disp_set_inverted,
    .set_vcom_mv       = nullptr,
    .get_vcom_mv       = nullptr,
    .get_temperature_c = nullptr,
};
