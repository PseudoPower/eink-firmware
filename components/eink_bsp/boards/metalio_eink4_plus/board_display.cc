#include <algorithm>
#include <cstring>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include "bsp_display.h"
#include "boards/metalio_eink4_plus/board_pins.h"
#include "drivers/display/epdiy/epd_panel.h"
#include "drivers/display/epdiy/epdiy.h"
#include "drivers/display/epdiy/panel/epd_board_adapter.h"
#include "drivers/display/epdiy/waveforms/my_waveform.h"

static const char *TAG = "BspDisp470";

static constexpr uint16_t kPortraitW = BSP_EPD_WIDTH;   /* 684 */
static constexpr uint16_t kPortraitH = BSP_EPD_HEIGHT;  /* 1216 */
static constexpr uint16_t kPortraitI4Stride = (kPortraitW + 1u) / 2u; /* 342 */

static constexpr int64_t kPowerRestUs = 25000;

struct EpdiyBspDisplayCtx {
    uint8_t *portrait_fb = nullptr;
    uint32_t seq = 0u;
    bool     initialized = false;
    bool     sleeping = false;
    bool     failed = false; /* the last picture did not reach the panel as a whole */
    int64_t  off_at = -kPowerRestUs;
};

static EpdiyBspDisplayCtx s_disp_ctx{};

/* One pixel as 4-bit gray, 0 = black. BSP_PIXFMT_I4 and I1 have the left pixel in the high bits. */
static inline uint8_t gray_at(const uint8_t *row, bsp_pixel_format_t format, int x) {
    switch (format) {
        case BSP_PIXFMT_I4: return (x & 1) == 0 ? static_cast<uint8_t>(row[x >> 1] >> 4) : row[x >> 1] & 0x0Fu;
        case BSP_PIXFMT_I1: return (row[x >> 3] & (0x80u >> (x & 7))) != 0u ? 15u : 0u;
        default:            return static_cast<uint8_t>(row[x] >> 4);
    }
}

/* EPDiy's framebuffer is landscape 1216x684, two pixels per byte, the even one in the low
 * nibble. Portrait (lx, ly) is landscape (ly, w - 1 - lx). In squares, because both buffers
 * are in PSRAM and one of them is always read or written across its lines. */
template <bsp_pixel_format_t Format>
static void rotate(uint8_t *phys_fb, const bsp_frame_view_t *frame, int x0, int y0, int x1, int y1) {
    constexpr int kSide = 32;
    const int row_bytes = epd_width() / 2;
    for (int ty = y0; ty < y1; ty += kSide) {
        const int ey = std::min(ty + kSide, y1);
        for (int tx = x0; tx < x1; tx += kSide) {
            const int ex = std::min(tx + kSide, x1);
            for (int lx = tx; lx < ex; ++lx) {
                uint8_t *out = phys_fb + static_cast<size_t>(kPortraitW - 1 - lx) * row_bytes + (ty >> 1);
                const uint8_t *in = frame->pixels + static_cast<size_t>(ty) * frame->stride_bytes;
                for (int ly = ty; ly < ey; ly += 2, in += 2u * frame->stride_bytes) {
                    *out++ = static_cast<uint8_t>(gray_at(in, Format, lx) |
                                                  gray_at(in + frame->stride_bytes, Format, lx) << 4);
                }
            }
        }
    }
}

static void convert_portrait_to_epdiy_fb(uint8_t *phys_fb, const bsp_frame_view_t *frame, const bsp_rect_t *dirty) {
    int x0 = 0, y0 = 0, x1 = kPortraitW, y1 = kPortraitH;
    if (dirty != nullptr) {
        x0 = std::clamp<int>(dirty->x, 0, x1);
        y0 = std::clamp<int>(dirty->y, 0, y1) & ~1; /* whole bytes */
        x1 = std::clamp<int>(dirty->x + dirty->width, x0, x1);
        y1 = std::clamp<int>((dirty->y + dirty->height + 1) & ~1, y0, y1);
    }
    switch (frame->format) {
        case BSP_PIXFMT_I4: rotate<BSP_PIXFMT_I4>(phys_fb, frame, x0, y0, x1, y1); break;
        case BSP_PIXFMT_I1: rotate<BSP_PIXFMT_I1>(phys_fb, frame, x0, y0, x1, y1); break;
        default:            rotate<BSP_PIXFMT_L8>(phys_fb, frame, x0, y0, x1, y1); break;
    }
}

/* Whether a pixel that changes becomes neither black nor white. */
static bool writes_gray(const uint8_t *from, const uint8_t *to, size_t bytes) {
    typedef uint32_t __attribute__((may_alias)) word;
    const auto *a = reinterpret_cast<const word *>(from);
    const auto *b = reinterpret_cast<const word *>(to);
    for (size_t i = 0; i < bytes / 4u; ++i) {
        uint32_t d = a[i] ^ b[i];
        if (d == 0u) {
            continue;
        }
        d = (d | d >> 1 | d >> 2 | d >> 3) & 0x11111111u;
        const uint32_t g = ((b[i] ^ b[i] >> 1) | (b[i] ^ b[i] >> 2) | (b[i] ^ b[i] >> 3)) & 0x11111111u;
        if ((d & g) != 0u) {
            return true;
        }
    }
    return false;
}

/* The shortest waveform that can draw the change: 14 phases into black and white, 30 into gray. */
static EpdDrawError draw_change(EpdiyHighlevelState *hl, int temp_c) {
    const bool gray = writes_gray(hl->back_fb, hl->front_fb, static_cast<size_t>(epd_width() / 2) * epd_height());
    epd_hl_waveform(hl, gray ? my_waveform_gray8() : my_waveform_fast_du());
    const EpdDrawError err = epd_hl_update_screen(
        hl, static_cast<EpdDrawMode>((gray ? MODE_GL16 : MODE_DU) | MODE_EQUALIZE_BLACK), temp_c);
    epd_hl_waveform(hl, &MY_WAVEFORM);
    return err;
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
    if (mode >= BSP_REFRESH_CLEAR || self->failed) {
        dirty = nullptr;
    }
    convert_portrait_to_epdiy_fb(hl->front_fb, frame, dirty);

    int8_t temp_c = 25;
    (void)epd_board_adapter_read_temperature_c(&temp_c);

    /* Woken too early, the power chip does not answer and the retry costs 100 ms. */
    const int64_t rested = esp_timer_get_time() - self->off_at;
    if (rested < kPowerRestUs) {
        vTaskDelay(pdMS_TO_TICKS((kPowerRestUs - rested) / 1000) + 1);
    }
    epd_poweron();
    if (!epd_board_adapter_pmic_ok()) {
        epd_poweroff();
        return BSP_ERR_IO;
    }
    EpdDrawError draw_err = EPD_DRAW_SUCCESS;
    switch (mode) {
        case BSP_REFRESH_FAST:
        case BSP_REFRESH_BALANCED:
            draw_err = draw_change(hl, temp_c);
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
    self->off_at = esp_timer_get_time();
    self->failed = draw_err != EPD_DRAW_SUCCESS;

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
