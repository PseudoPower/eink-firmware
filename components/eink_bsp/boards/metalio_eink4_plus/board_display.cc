#include <cstring>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include "bsp_display.h"
#include "boards/metalio_eink4_plus/board_pins.h"
#include "drivers/display/epdiy/epd_panel.h"
#include "drivers/display/epdiy/epdiy.h"
#include "drivers/display/epdiy/panel/epd_board_adapter.h"

static const char *TAG = "BspDisp470";

static constexpr uint16_t kPortraitW = BSP_EPD_WIDTH;   /* 684 */
static constexpr uint16_t kPortraitH = BSP_EPD_HEIGHT;  /* 1216 */
static constexpr uint16_t kPortraitI4Stride = (kPortraitW + 1u) / 2u; /* 342 */

struct EpdiyBspDisplayCtx {
    uint8_t *portrait_fb = nullptr;
    uint32_t seq = 0u;
    bool     initialized = false;
    bool     sleeping = false;
};

static EpdiyBspDisplayCtx s_disp_ctx{};

static inline void epdiy_put_pixel(uint8_t *phys_fb, int px, int py, uint8_t gray4) {
    /* EPDiy physical framebuffer is landscape 1216x684, 2 pixels/byte:
     * even px -> low nibble, odd px -> high nibble (0=black, 15=white). */
    const int row_bytes = epd_width() / 2;
    uint8_t &cell = phys_fb[py * row_bytes + (px >> 1)];
    if ((px & 1) != 0) {
        cell = static_cast<uint8_t>((cell & 0x0Fu) | ((gray4 & 0x0Fu) << 4));
    } else {
        cell = static_cast<uint8_t>((cell & 0xF0u) | (gray4 & 0x0Fu));
    }
}

static void convert_portrait_to_epdiy_fb(uint8_t *phys_fb, const bsp_frame_view_t *frame) {
    const int w = kPortraitW;
    const int h = kPortraitH;
    if (frame->format == BSP_PIXFMT_I4) {
        /* BSP_PIXFMT_I4: high nibble = left pixel, low nibble = right pixel (0=black, 15=white). */
        for (int ly = 0; ly < h; ++ly) {
            const uint8_t *srow = frame->pixels + static_cast<size_t>(ly) * frame->stride_bytes;
            const int px = ly;
            for (int lx = 0; lx < w; ++lx) {
                const uint8_t b = srow[lx >> 1];
                const uint8_t q = ((lx & 1) == 0) ? static_cast<uint8_t>(b >> 4) : static_cast<uint8_t>(b & 0x0Fu);
                epdiy_put_pixel(phys_fb, px, w - 1 - lx, q);
            }
        }
    } else if (frame->format == BSP_PIXFMT_I1) {
        /* BSP_PIXFMT_I1: MSB left, 0=black, 1=white. */
        for (int ly = 0; ly < h; ++ly) {
            const uint8_t *srow = frame->pixels + static_cast<size_t>(ly) * frame->stride_bytes;
            const int px = ly;
            for (int lx = 0; lx < w; ++lx) {
                const bool white = (srow[lx >> 3] & (0x80u >> (lx & 7))) != 0u;
                epdiy_put_pixel(phys_fb, px, w - 1 - lx, white ? 15u : 0u);
            }
        }
    } else {
        /* BSP_PIXFMT_L8: 0=black, 255=white -> 4-bit gray (0..15). */
        for (int ly = 0; ly < h; ++ly) {
            const uint8_t *srow = frame->pixels + static_cast<size_t>(ly) * frame->stride_bytes;
            const int px = ly;
            for (int lx = 0; lx < w; ++lx) {
                epdiy_put_pixel(phys_fb, px, w - 1 - lx, static_cast<uint8_t>(srow[lx] >> 4));
            }
        }
    }
}

static bsp_err_t plus_disp_init(void *raw_ctx) {
    auto *self = static_cast<EpdiyBspDisplayCtx *>(raw_ctx);
    if (self == nullptr) {
        return BSP_ERR_INVALID_ARG;
    }
    if (!EpdPanel_Init()) {
        return BSP_ERR_IO;
    }
    self->initialized = true;
    self->sleeping = false;
    return BSP_OK;
}

static bsp_err_t plus_disp_deinit(void *raw_ctx) {
    auto *self = static_cast<EpdiyBspDisplayCtx *>(raw_ctx);
    if (self == nullptr) {
        return BSP_ERR_INVALID_ARG;
    }
    if (self->portrait_fb != nullptr) {
        heap_caps_free(self->portrait_fb);
        self->portrait_fb = nullptr;
    }
    if (self->initialized) {
        EpdPanel_Deinit();
        self->initialized = false;
    }
    self->sleeping = false;
    return BSP_OK;
}

static void plus_disp_get_caps(void *raw_ctx, bsp_display_caps_t *out_caps) {
    (void)raw_ctx;
    if (out_caps == nullptr) {
        return;
    }
    *out_caps = {};
    out_caps->controller_name       = "EPDiy";
    out_caps->native_format         = BSP_PIXFMT_I4;
    out_caps->supported_formats     = (uint32_t)(BSP_PIXFMT_I1 | BSP_PIXFMT_I4 | BSP_PIXFMT_L8);
    out_caps->gray_levels           = 16u;
    out_caps->gamma_x100            = 200u;
    out_caps->refresh_mode_mask     = (1u << BSP_REFRESH_FAST) |
                                      (1u << BSP_REFRESH_BALANCED) |
                                      (1u << BSP_REFRESH_CLEAR) |
                                      (1u << BSP_REFRESH_FULL);
    out_caps->supports_partial_rect = true;
    out_caps->supports_async_submit = false;
    out_caps->supports_hw_invert    = false;
    out_caps->supports_page_wipe    = true;
    out_caps->supports_temp_sensor  = true;
    out_caps->supports_vcom         = !epd_board_adapter_is_vcom_locked();
    out_caps->default_vcom_mv       = static_cast<int16_t>(epd_board_adapter_get_default_vcom_mv());
    out_caps->min_vcom_mv           = static_cast<int16_t>(epd_board_adapter_get_min_vcom_mv());
    out_caps->max_vcom_mv           = static_cast<int16_t>(epd_board_adapter_get_max_vcom_mv());
}

static bsp_err_t plus_disp_get_framebuffer(void *raw_ctx, bsp_framebuffer_t *out_fb) {
    auto *self = static_cast<EpdiyBspDisplayCtx *>(raw_ctx);
    if (self == nullptr || out_fb == nullptr) {
        return BSP_ERR_INVALID_ARG;
    }
    const size_t bytes = static_cast<size_t>(kPortraitI4Stride) * kPortraitH;
    if (self->portrait_fb == nullptr) {
        self->portrait_fb = static_cast<uint8_t *>(
            heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (self->portrait_fb == nullptr) {
            return BSP_ERR_NO_MEM;
        }
        std::memset(self->portrait_fb, 0xFF, bytes);
    }
    out_fb->pixels       = self->portrait_fb;
    out_fb->width        = kPortraitW;
    out_fb->height       = kPortraitH;
    out_fb->stride_bytes = kPortraitI4Stride;
    out_fb->format       = BSP_PIXFMT_I4;
    return BSP_OK;
}

static bsp_err_t plus_disp_sleep(void *raw_ctx) {
    auto *self = static_cast<EpdiyBspDisplayCtx *>(raw_ctx);
    if (self == nullptr) {
        return BSP_ERR_INVALID_ARG;
    }
    if (self->sleeping) {
        return BSP_OK;
    }
    const esp_err_t err = epd_board_adapter_pmic_enter_sleep();
    if (err != ESP_OK) {
        return bsp_err_from_esp(err);
    }
    epd_board_adapter_bus_hold_low();
    self->sleeping = true;
    return BSP_OK;
}

static bsp_err_t plus_disp_wake(void *raw_ctx) {
    auto *self = static_cast<EpdiyBspDisplayCtx *>(raw_ctx);
    if (self == nullptr) {
        return BSP_ERR_INVALID_ARG;
    }
    if (!self->sleeping) {
        return BSP_OK;
    }
    epd_board_adapter_bus_restore();
    self->sleeping = false;
    return BSP_OK;
}

static bsp_err_t plus_disp_submit(void *raw_ctx,
                                  const bsp_frame_view_t *frame,
                                  const bsp_rect_t *dirty,
                                  bsp_refresh_mode_t mode,
                                  uint32_t *out_seq) {
    (void)dirty;
    auto *self = static_cast<EpdiyBspDisplayCtx *>(raw_ctx);
    if (self == nullptr) {
        return BSP_ERR_INVALID_ARG;
    }
    bsp_frame_view_t view{};
    if (frame == nullptr) {
        if (self->portrait_fb == nullptr) {
            return BSP_ERR_INVALID_STATE;
        }
        view.pixels       = self->portrait_fb;
        view.width        = kPortraitW;
        view.height       = kPortraitH;
        view.stride_bytes = kPortraitI4Stride;
        view.format       = BSP_PIXFMT_I4;
        frame = &view;
    }
    if (frame->pixels == nullptr || frame->width != kPortraitW || frame->height != kPortraitH) {
        return BSP_ERR_INVALID_ARG;
    }
    if (frame->format == BSP_PIXFMT_I4) {
        if (frame->stride_bytes < kPortraitI4Stride) {
            return BSP_ERR_INVALID_ARG;
        }
    } else if (frame->format == BSP_PIXFMT_I1) {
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

    if (!EpdPanel_IsReady()) {
        const bsp_err_t init_err = plus_disp_init(raw_ctx);
        if (init_err != BSP_OK) {
            return init_err;
        }
    }
    if (self->sleeping) {
        (void)plus_disp_wake(raw_ctx);
    }

    EpdiyHighlevelState *hl = EpdPanel_GetHighlevelState();
    if (hl == nullptr || hl->front_fb == nullptr) {
        return BSP_ERR_INVALID_STATE;
    }
    convert_portrait_to_epdiy_fb(hl->front_fb, frame);

    int8_t temp_c = 25;
    (void)epd_board_adapter_read_temperature_c(&temp_c);

    epd_poweron();
    if (!epd_board_adapter_pmic_ok()) {
        epd_poweroff();
        return BSP_ERR_IO;
    }
    EpdDrawError draw_err = EPD_DRAW_SUCCESS;
    switch (mode) {
        case BSP_REFRESH_FAST:
            draw_err = epd_hl_update_screen(hl, static_cast<EpdDrawMode>(MODE_DU | MODE_EQUALIZE_BLACK), temp_c);
            break;
        case BSP_REFRESH_BALANCED:
            draw_err = epd_hl_update_screen(hl, static_cast<EpdDrawMode>(MODE_GL16 | MODE_EQUALIZE_BLACK), temp_c);
            break;
        case BSP_REFRESH_CLEAR:
            draw_err = epd_hl_update_screen_full(hl, MODE_GC16, temp_c);
            break;
        case BSP_REFRESH_FULL:
        default:
            draw_err = epd_clear_checked();
            if (draw_err == EPD_DRAW_SUCCESS) {
                draw_err = epd_hl_update_screen_from_white(hl, MODE_GC16, temp_c);
            }
            break;
    }
    epd_poweroff();

    if (draw_err != EPD_DRAW_SUCCESS) {
        ESP_LOGW(TAG, "submit failed draw_err=0x%x", static_cast<unsigned>(draw_err));
        return BSP_ERR_IO;
    }
    ++self->seq;
    if (out_seq != nullptr) {
        *out_seq = self->seq;
    }
    return BSP_OK;
}

static bsp_err_t plus_disp_wait(void *raw_ctx, uint32_t seq, uint32_t timeout_ms) {
    (void)raw_ctx;
    (void)seq;
    (void)timeout_ms;
    return BSP_OK;
}

static bsp_err_t plus_disp_set_vcom_mv(void *raw_ctx, int16_t mv) {
    (void)raw_ctx;
    if (epd_board_adapter_is_vcom_locked()) {
        return BSP_ERR_NOT_SUPPORTED;
    }
    const int min_mv = epd_board_adapter_get_min_vcom_mv();
    const int max_mv = epd_board_adapter_get_max_vcom_mv();
    if (mv < min_mv || mv > max_mv || (mv % 10) != 0) {
        return BSP_ERR_INVALID_ARG;
    }
    epd_set_vcom(static_cast<uint16_t>(mv));
    return BSP_OK;
}

static bsp_err_t plus_disp_get_vcom_mv(void *raw_ctx, int16_t *out_mv) {
    (void)raw_ctx;
    if (out_mv == nullptr) {
        return BSP_ERR_INVALID_ARG;
    }
    *out_mv = static_cast<int16_t>(epd_board_adapter_get_vcom_mv());
    return BSP_OK;
}

static bsp_err_t plus_disp_get_temperature_c(void *raw_ctx, int8_t *out_temp_c) {
    (void)raw_ctx;
    if (out_temp_c == nullptr) {
        return BSP_ERR_INVALID_ARG;
    }
    return epd_board_adapter_read_temperature_c(out_temp_c) ? BSP_OK : BSP_ERR_IO;
}

static const bsp_display_ops_t s_plus_disp_ops = {
    .init              = plus_disp_init,
    .deinit            = plus_disp_deinit,
    .get_caps          = plus_disp_get_caps,
    .get_framebuffer   = plus_disp_get_framebuffer,
    .submit            = plus_disp_submit,
    .wait              = plus_disp_wait,
    .sleep             = plus_disp_sleep,
    .wake              = plus_disp_wake,
    .abort_pending     = nullptr,
    .set_inverted      = nullptr,
    .set_vcom_mv       = plus_disp_set_vcom_mv,
    .get_vcom_mv       = plus_disp_get_vcom_mv,
    .get_temperature_c = plus_disp_get_temperature_c,
};

static bsp_display_t s_plus_disp = {
    .ops = &s_plus_disp_ops,
    .ctx = &s_disp_ctx,
};

extern "C" bsp_display_t *bsp_display_get(void) {
    return &s_plus_disp;
}
