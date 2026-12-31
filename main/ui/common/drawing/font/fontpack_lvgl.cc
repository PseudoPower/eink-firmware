#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <new>
#include <esp_cpu.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_memory_utils.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include "fontpack_lvgl.h"
#include "infra/tasks/task_create.h"
#include "boards/common/storage/sd_access.h"
#include "infra/storage/sd_paths.h"
#include "config.h"
#include "font_bitmap_expand.h"
#include "font_loader.h"
#include "epdfont.h"
#include "ui_fonts.h"
#include "ui/common/drawing/ui_profile.h"

static constexpr const char* TAG = "fontpack_lv";

struct FontpackLvglFontpackLvFont {
    lv_font_t lv{};
    lv_font_t sd{};      // 与主字库同规格的 SD 回退字体
    lv_font_t scaled{};  // 裁剪单槽字库缺 25px 字形时，从 Flash 30px 实时缩放回退
    uint16_t size = 0;
    uint16_t bpp = 0;
    uint16_t scaled_src_size = 0;
    uint8_t embolden = 0;  // 在 LVGL 字形绘制缓冲内向右扩展的像素数
    bool inited = false;
};

// 系统界面25/30@2、30@4及数学专用18/28/36@2共享规格槽。
static constexpr int kMaxFonts = 12;
static FontpackLvglFontpackLvFont s_fonts[kMaxFonts];
static std::mutex s_fonts_mutex;
static bool s_flash_tried = false;
static bool s_flash_ok = false;

struct FontpackLvglSdGlyphCacheEntry {
    uint64_t key;       // 字符、字号和灰度组合
    TickType_t loaded;  // 缓存有效期起点
    int result;         // 成功或正常缺字
    GlyphData glyph;    // 单字位图，不向 LVGL 暴露缓存地址
};

static bool GetSdGlyph(uint32_t letter, uint16_t size, uint16_t bpp, GlyphData* glyph, bool* absent) {
    static std::mutex mutex;
    static FontpackLvglSdGlyphCacheEntry* cache = nullptr;
    static unsigned next = 0;
    static unsigned generation = 0;
    static TickType_t retry_at = 0;
    static bool retry = false;
    static int last_error = FONT_LOADER_OK;
    static bool available = false;
    constexpr unsigned capacity = 16;
    constexpr TickType_t ttl = pdMS_TO_TICKS(5000);
    if (absent != nullptr) {
        *absent = false;
    }
    std::lock_guard<std::mutex> lock(mutex);
    SdAccessTransaction transaction;
    if (!transaction) {
        return false;
    }
    const unsigned mounted = SdAccessMountGeneration();
    if (generation != mounted) {
        if (cache) {
            std::memset(cache, 0, sizeof(*cache) * capacity);
        }
        generation = mounted;
        retry = false;
        last_error = FONT_LOADER_OK;
        available = false;
    }
    const TickType_t now = xTaskGetTickCount();
    if (retry && now - retry_at < ttl) {
        if (absent != nullptr && last_error == FONT_LOADER_ERR_FILE_MISSING) {
            *absent = true;
        }
        return false;
    }
    const uint64_t key = fontpack_make_key(letter, size, bpp);
    for (unsigned i = 0; cache && i < capacity; ++i) {
        if (cache[i].key == key && now - cache[i].loaded < ttl) {
            if (cache[i].result != FONT_LOADER_OK) {
                return false;
            }
            *glyph = cache[i].glyph;
            return true;
        }
    }
    const int err = font_loader_read_sd(SD_PATH_FONT_EXT, letter, size, bpp, glyph);
    if (err != FONT_LOADER_OK && err != FONT_LOADER_ERR_NOT_FOUND) {
        // 缺少可选文件保持静默；损坏及 I/O 原因已在读取层记录，延后重试避免刷屏。
        if (absent != nullptr && err == FONT_LOADER_ERR_FILE_MISSING) {
            *absent = true;
        }
        retry = true;
        retry_at = now;
        last_error = err;
        available = false;
        return false;
    }
    if (!cache) {
        cache = static_cast<FontpackLvglSdGlyphCacheEntry*>(
            heap_caps_calloc(capacity, sizeof(*cache), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (!cache) {
            if (last_error != FONT_LOADER_ERR_STATE) {
                ESP_LOGE(TAG, "SD glyph cache allocation failed");
            }
            last_error = FONT_LOADER_ERR_STATE;
            retry = true;
            retry_at = now;
            return false;
        }
    }
    if (!available) {
        ESP_LOGI(TAG, "SD extension font available");
    }
    available = true;
    last_error = FONT_LOADER_OK;
    retry = false;
    auto& slot = cache[next++ % capacity];
    slot.glyph = *glyph;
    slot.key = key;
    slot.loaded = now;
    slot.result = err;
    return err == FONT_LOADER_OK;
}

static bool LookupGlyph(const lv_font_t* font, uint32_t letter, GlyphInfo* glyph, GlyphData* sd, bool* sd_absent) {
    auto* f = static_cast<const FontpackLvglFontpackLvFont*>(font->dsc);
    if (font != &f->sd) {
        return get_glyph(letter, f->size, f->bpp, glyph);
    }
    if (!GetSdGlyph(letter, f->size, f->bpp, sd, sd_absent)) {
        return false;
    }
    *glyph = {sd->width, sd->height, sd->x_offset, sd->y_offset, sd->advance, sd->bmp_len, sd->bitmap};
    return true;
}

static lv_font_glyph_format_t FormatForBpp(uint16_t bpp) {
    if (bpp <= 1) {
        return LV_FONT_GLYPH_FORMAT_A1;
    }
    if (bpp == 2) {
        return LV_FONT_GLYPH_FORMAT_A2;
    }
    return LV_FONT_GLYPH_FORMAT_A4;
}

static bool IsZeroWidthFormat(uint32_t cp) {
    return cp == 0x00ADu || cp == 0xFEFFu ||
           (cp >= 0x200Bu && cp <= 0x200Fu) ||
           (cp >= 0x202Au && cp <= 0x202Eu) ||
           (cp >= 0x2060u && cp <= 0x206Fu) ||
           (cp >= 0xFE00u && cp <= 0xFE0Fu);
}

static uint16_t FallbackSpaceAdvance(uint32_t cp, uint16_t size) {
    if (cp == 0x2003u || cp == 0x3000u) {
        return size;  // EM SPACE / IDEOGRAPHIC SPACE
    }
    if (cp == 0x2000u || cp == 0x2001u || cp == 0x2002u) {
        return std::max<uint16_t>(1, size / 2);  // EN QUAD / EM QUAD / EN SPACE
    }
    if (cp == ' ' || cp == '\t' || cp == 0x00A0u || cp == 0x2028u || cp == 0x2029u ||
        cp == 0x202Fu || cp == 0x205Fu || (cp >= 0x2004u && cp <= 0x200Au)) {
        return std::max<uint16_t>(1, size / 3);
    }
    return 0;
}

static bool GetGlyphDscCb(const lv_font_t* font, lv_font_glyph_dsc_t* dsc_out, uint32_t letter,
                          uint32_t /*letter_next*/) {
    auto* f = static_cast<FontpackLvglFontpackLvFont*>(const_cast<void*>(font->dsc));
    if (f == nullptr || dsc_out == nullptr || (font != &f->sd && !font_loader_is_ready())) {
        return false;
    }
    if (IsZeroWidthFormat(letter)) {
        *dsc_out = {};
        dsc_out->format = LV_FONT_GLYPH_FORMAT_A8;
        return true;
    }
    if (letter == '\t' || letter == 0x2028u || letter == 0x2029u) {
        letter = ' ';
    } else if (letter == 0x2011u) {
        letter = '-';
    }
    GlyphInfo g{};
    GlyphData sd;
    bool sd_absent = false;
    if (!LookupGlyph(font, letter, &g, &sd, &sd_absent)) {
        const uint16_t space_adv = FallbackSpaceAdvance(letter, f->size);
        if (space_adv > 0) {
            *dsc_out = {};
            dsc_out->adv_w = space_adv;
            dsc_out->format = LV_FONT_GLYPH_FORMAT_A8;
            return true;
        }
        // 大字库文件不在卡上才提示。系统字体为 TTF 或可由缩放回退补齐时不提示。
        if (sd_absent && letter >= 0x20 && UiFontFile()[0] == '\0') {
            GlyphInfo scaled_probe{};
            const bool has_scaled = (font->fallback == &f->scaled && f->scaled_src_size != 0 &&
                                     get_glyph(letter, f->scaled_src_size, f->bpp, &scaled_probe));
            if (!has_scaled) {
                epdfont_notify_missing_glyph(true);
            }
        }
        return false;
    }
    dsc_out->adv_w = g.advance;
    if (letter == ' ' || letter == '\t') {
        // 空格可能无位图，仍要有步进
        if (dsc_out->adv_w == 0) {
            dsc_out->adv_w = f->size / 3;
        }
    }
    if (f->embolden && g.width > UINT16_MAX - f->embolden) {
        return false;
    }
    dsc_out->box_w = g.width + (g.width > 0 ? f->embolden : 0);
    dsc_out->box_h = g.height;
    dsc_out->ofs_x = g.x_offset;
    dsc_out->ofs_y = g.y_offset;
    dsc_out->stride = 0;
    dsc_out->format = f->embolden ? LV_FONT_GLYPH_FORMAT_A8 : FormatForBpp(f->bpp);
    dsc_out->is_placeholder = 0;
    dsc_out->gid.index = letter;  // 位图回调按同一字符查询 Flash 或 SD 缓存
    return true;
}

static void EmboldenGlyphA8(uint8_t* pixels, uint16_t width, uint16_t height, uint32_t stride, uint8_t expand_px) {
    // 从右向左扩展，防止本轮写入继续传播；扩展列由调用方预留并清零。
    for (uint16_t y = 0; y < height; ++y) {
        auto* row = pixels + static_cast<size_t>(y) * stride;
        for (uint32_t x = static_cast<uint32_t>(width) + expand_px; x-- > 0;) {
            for (uint32_t offset = 1; offset <= expand_px && offset <= x; ++offset) {
                if (row[x - offset] > row[x]) {
                    row[x] = row[x - offset];
                }
            }
        }
    }
}

static bool GlyphMatchesDescriptor(const GlyphInfo& glyph, const lv_font_glyph_dsc_t& descriptor, uint8_t embolden) {
    return glyph.width > 0 && glyph.height > 0 && glyph.bmp_len > 0 && glyph.bitmap &&
           glyph.width <= UINT16_MAX - embolden && glyph.width + embolden == descriptor.box_w &&
           glyph.height == descriptor.box_h;
}

static const void* GetGlyphBitmapCb(lv_font_glyph_dsc_t* g_dsc, lv_draw_buf_t* draw_buf) {
    if (g_dsc == nullptr || g_dsc->resolved_font == nullptr) {
        return nullptr;
    }
    auto* f = static_cast<FontpackLvglFontpackLvFont*>(const_cast<void*>(g_dsc->resolved_font->dsc));
    if (f == nullptr || g_dsc->gid.index == 0) {
        return nullptr;
    }
    if (g_dsc->req_raw_bitmap) {
        if (f->embolden || g_dsc->resolved_font == &f->sd) {
            return nullptr;
        }
        GlyphInfo mapped{};
        if (!get_glyph(g_dsc->gid.index, f->size, f->bpp, &mapped) || !GlyphMatchesDescriptor(mapped, *g_dsc, 0)) {
            return nullptr;
        }
        return mapped.bitmap;
    }
    GlyphInfo g{};
    GlyphData sd;
    if (!LookupGlyph(g_dsc->resolved_font, g_dsc->gid.index, &g, &sd, nullptr) ||
        !GlyphMatchesDescriptor(g, *g_dsc, f->embolden)) {
        return nullptr;
    }
    const uint16_t output_width = g_dsc->box_w;

    if (draw_buf == nullptr || draw_buf->data == nullptr) {
        return nullptr;
    }
    const uint32_t stride_out = draw_buf->header.stride != 0
                                    ? draw_buf->header.stride
                                    : lv_draw_buf_width_to_stride(output_width, LV_COLOR_FORMAT_A8);
    const size_t need = static_cast<size_t>(stride_out) * g.height;
    if (stride_out < output_width || need > draw_buf->data_size) {
        return nullptr;
    }
    std::memset(draw_buf->data, 0, need);
    FontBitmapExpandUnpackToA8(g.bitmap, static_cast<uint8_t>(f->bpp), g.width, g.height, draw_buf->data, stride_out);
    if (f->embolden) {
        EmboldenGlyphA8(draw_buf->data, g.width, g.height, stride_out, f->embolden);
    }
    draw_buf->header.w = output_width;
    draw_buf->header.h = g.height;
    draw_buf->header.cf = LV_COLOR_FORMAT_A8;
    draw_buf->header.stride = stride_out;
    lv_draw_buf_flush_cache(draw_buf, nullptr);
    return draw_buf;
}

static uint16_t ScaleDimRounded(uint16_t value, uint16_t num, uint16_t den) {
    if (value == 0 || den == 0) {
        return 0;
    }
    const uint32_t scaled = (static_cast<uint32_t>(value) * num + den / 2u) / den;
    return static_cast<uint16_t>(std::max<uint32_t>(1u, scaled));
}

static int16_t ScaleOffsetRounded(int16_t value, uint16_t num, uint16_t den) {
    if (value == 0 || den == 0) {
        return 0;
    }
    const int32_t prod = static_cast<int32_t>(value) * num;
    const int32_t half = static_cast<int32_t>(den) / 2;
    return static_cast<int16_t>(prod >= 0 ? (prod + half) / den : (prod - half) / den);
}

static inline uint8_t SamplePackedGlyphA8(const GlyphInfo& g, uint16_t bpp, uint32_t sx, uint32_t sy) {
    const uint32_t pos = sy * g.width + sx;
    if (bpp == 1) {
        const uint32_t byte_idx = pos >> 3;
        if (byte_idx >= g.bmp_len) return 0;
        return ((g.bitmap[byte_idx] >> (7u - (pos & 7u))) & 1u) ? 255u : 0u;
    }
    if (bpp == 2) {
        const uint32_t byte_idx = pos >> 2;
        if (byte_idx >= g.bmp_len) return 0;
        const uint32_t shift = (3u - (pos & 3u)) * 2u;
        return static_cast<uint8_t>(((g.bitmap[byte_idx] >> shift) & 3u) * 85u);
    }
    const uint32_t byte_idx = pos >> 1;
    if (byte_idx >= g.bmp_len) return 0;
    const uint32_t shift = (1u - (pos & 1u)) * 4u;
    return static_cast<uint8_t>(((g.bitmap[byte_idx] >> shift) & 15u) * 17u);
}

static bool GetScaledGlyphDscCb(const lv_font_t* font, lv_font_glyph_dsc_t* dsc_out, uint32_t letter,
                                uint32_t /*letter_next*/) {
    auto* f = static_cast<FontpackLvglFontpackLvFont*>(const_cast<void*>(font->dsc));
    if (f == nullptr || dsc_out == nullptr || f->scaled_src_size == 0 || !font_loader_is_ready()) {
        return false;
    }
    if (IsZeroWidthFormat(letter)) {
        *dsc_out = {};
        dsc_out->format = LV_FONT_GLYPH_FORMAT_A8;
        return true;
    }
    if (letter == '\t' || letter == 0x2028u || letter == 0x2029u) {
        letter = ' ';
    } else if (letter == 0x2011u) {
        letter = '-';
    }
    GlyphInfo g{};
    if (!get_glyph(letter, f->scaled_src_size, f->bpp, &g)) {
        return false;
    }
    uint16_t dst_w = ScaleDimRounded(g.width, f->size, f->scaled_src_size);
    uint16_t dst_h = ScaleDimRounded(g.height, f->size, f->scaled_src_size);
    if (dst_h > f->lv.line_height) {
        dst_h = f->lv.line_height;
    }
    uint16_t dst_adv = ScaleDimRounded(g.advance, f->size, f->scaled_src_size);
    if ((letter == ' ' || letter == '\t') && dst_adv == 0) {
        dst_adv = f->size / 3;
    }
    if (f->embolden && dst_w > UINT16_MAX - f->embolden) {
        return false;
    }
    const int16_t dst_ox = ScaleOffsetRounded(g.x_offset, f->size, f->scaled_src_size);
    const int16_t raw_oy = ScaleOffsetRounded(g.y_offset, f->size, f->scaled_src_size);
    const int32_t min_oy = -static_cast<int32_t>(f->lv.base_line);
    const int32_t max_oy = static_cast<int32_t>(f->lv.line_height) - static_cast<int32_t>(f->lv.base_line) - dst_h;
    const int16_t dst_oy = static_cast<int16_t>(std::clamp<int32_t>(raw_oy, min_oy, std::max(min_oy, max_oy)));

    dsc_out->adv_w = dst_adv;
    dsc_out->box_w = dst_w + (dst_w > 0 ? f->embolden : 0);
    dsc_out->box_h = dst_h;
    dsc_out->ofs_x = dst_ox;
    dsc_out->ofs_y = dst_oy;
    dsc_out->stride = 0;
    dsc_out->format = LV_FONT_GLYPH_FORMAT_A8;
    dsc_out->is_placeholder = 0;
    dsc_out->gid.index = letter;
    return true;
}

static const void* GetScaledGlyphBitmapCb(lv_font_glyph_dsc_t* g_dsc, lv_draw_buf_t* draw_buf) {
    if (g_dsc == nullptr || g_dsc->resolved_font == nullptr || g_dsc->req_raw_bitmap) {
        return nullptr;
    }
    auto* f = static_cast<FontpackLvglFontpackLvFont*>(const_cast<void*>(g_dsc->resolved_font->dsc));
    if (f == nullptr || f->scaled_src_size == 0 || g_dsc->gid.index == 0) {
        return nullptr;
    }
    GlyphInfo g{};
    if (!get_glyph(g_dsc->gid.index, f->scaled_src_size, f->bpp, &g) ||
        g.width == 0 || g.height == 0 || g.bmp_len == 0 || g.bitmap == nullptr) {
        return nullptr;
    }
    const uint16_t out_w = g_dsc->box_w;
    const uint16_t dst_h = g_dsc->box_h;
    if (out_w == 0 || dst_h == 0 || (f->embolden && out_w <= f->embolden)) {
        return nullptr;
    }
    const uint16_t dst_w = static_cast<uint16_t>(out_w - f->embolden);
    if (draw_buf == nullptr || draw_buf->data == nullptr) {
        return nullptr;
    }
    const uint32_t stride_out = draw_buf->header.stride != 0
                                    ? draw_buf->header.stride
                                    : lv_draw_buf_width_to_stride(out_w, LV_COLOR_FORMAT_A8);
    const size_t need = static_cast<size_t>(stride_out) * dst_h;
    if (stride_out < out_w || need > draw_buf->data_size) {
        return nullptr;
    }
    std::memset(draw_buf->data, 0, need);

    /* Exact rational box-filter downsampling (sw x sh -> dst_w x dst_h) with zero extra heap/stack. */
    const uint32_t sw = g.width;
    const uint32_t sh = g.height;
    const uint32_t dw = dst_w;
    const uint32_t dh = dst_h;
    const uint32_t total_w = sw * sh;
    for (uint32_t dy = 0; dy < dh; ++dy) {
        const uint32_t y0 = dy * sh;
        const uint32_t y1 = y0 + sh;
        const uint32_t sy_begin = y0 / dh;
        const uint32_t sy_end = std::min(sh, (y1 + dh - 1u) / dh);
        uint8_t* dst_row = draw_buf->data + static_cast<size_t>(dy) * stride_out;
        for (uint32_t dx = 0; dx < dw; ++dx) {
            const uint32_t x0 = dx * sw;
            const uint32_t x1 = x0 + sw;
            const uint32_t sx_begin = x0 / dw;
            const uint32_t sx_end = std::min(sw, (x1 + dw - 1u) / dw);
            uint32_t acc = 0;
            for (uint32_t sy = sy_begin; sy < sy_end; ++sy) {
                const uint32_t wy = std::min(y1, (sy + 1u) * dh) - std::max(y0, sy * dh);
                for (uint32_t sx = sx_begin; sx < sx_end; ++sx) {
                    const uint32_t wx = std::min(x1, (sx + 1u) * dw) - std::max(x0, sx * dw);
                    acc += static_cast<uint32_t>(SamplePackedGlyphA8(g, f->bpp, sx, sy)) * wx * wy;
                }
            }
            const uint8_t avg = static_cast<uint8_t>((acc + total_w / 2u) / total_w);
            /* Suppress faint sub-pixel fringe (< 1/6 coverage) so 1-bit E-Ink labels stay crisp. */
            dst_row[dx] = (avg >= 42u) ? avg : 0u;
        }
    }
    if (f->embolden) {
        EmboldenGlyphA8(draw_buf->data, dst_w, dst_h, stride_out, f->embolden);
    }
    draw_buf->header.w = out_w;
    draw_buf->header.h = dst_h;
    draw_buf->header.cf = LV_COLOR_FORMAT_A8;
    draw_buf->header.stride = stride_out;
    lv_draw_buf_flush_cache(draw_buf, nullptr);
    return draw_buf;
}

static void EstimateMetrics(FontpackLvglFontpackLvFont* f) {
    // 用若干典型字估算行高 / 基线
    int16_t max_ascent = 0;
    int16_t max_descent = 0;
    const uint32_t probes[] = {0x0048u, 0x0067u, 0x4F60u, 0x56FDu, 0x0041u, 0x0079u};  // H g 你 国 A y
    for (uint32_t cp : probes) {
        GlyphInfo g{};
        if (!get_glyph(cp, f->size, f->bpp, &g) || g.height == 0) {
            continue;
        }
        // y_offset = bitmap_top - height → 顶相对基线 = y_offset + height
        const int16_t top = static_cast<int16_t>(g.y_offset + g.height);
        const int16_t bottom = g.y_offset;  // 盒底相对基线（常 ≤0）
        if (top > max_ascent) {
            max_ascent = top;
        }
        if (bottom < max_descent) {
            max_descent = bottom;
        }
    }
    if (max_ascent <= 0) {
        f->lv.line_height = static_cast<uint16_t>(f->size + f->size / 5);
        f->lv.base_line = static_cast<int16_t>(f->size / 5);
        return;
    }
    f->lv.line_height = static_cast<uint16_t>(max_ascent - max_descent + 2);
    f->lv.base_line = static_cast<int16_t>(-max_descent + 1);
}

static FontpackLvglFontpackLvFont* FindOrCreate(uint16_t size, uint16_t bpp, uint8_t embolden = 0) {
    std::lock_guard<std::mutex> lock(s_fonts_mutex);
    for (int i = 0; i < kMaxFonts; ++i) {
        if (s_fonts[i].inited && s_fonts[i].size == size && s_fonts[i].bpp == bpp && s_fonts[i].embolden == embolden) {
            return &s_fonts[i];
        }
    }
    FontpackLvglFontpackLvFont* slot = nullptr;
    for (int i = 0; i < kMaxFonts; ++i) {
        if (!s_fonts[i].inited) {
            slot = &s_fonts[i];
            break;
        }
    }
    if (slot == nullptr) {
        ESP_LOGE(TAG, "no free font slot");
        return nullptr;
    }

    *slot = FontpackLvglFontpackLvFont{};
    slot->size = size;
    slot->bpp = bpp;
    slot->embolden = embolden;
    slot->lv.get_glyph_dsc = GetGlyphDscCb;
    slot->lv.get_glyph_bitmap = GetGlyphBitmapCb;
    slot->lv.release_glyph = nullptr;
    slot->lv.subpx = LV_FONT_SUBPX_NONE;
    slot->lv.kerning = LV_FONT_KERNING_NONE;
    slot->lv.static_bitmap = !embolden;  // 合成字形必须走绘制缓冲，普通字形可直接读取 mmap
    slot->lv.underline_position = -1;
    slot->lv.underline_thickness = 1;
    slot->lv.dsc = slot;
    slot->lv.fallback = &slot->sd;
    slot->lv.user_data = nullptr;
    if (font_loader_is_ready()) {
        EstimateMetrics(slot);
    } else {
        slot->lv.line_height = size + size / 5;
        slot->lv.base_line = size / 5;
    }
    slot->sd = slot->lv;
    slot->sd.static_bitmap = 0;
    slot->sd.fallback = nullptr;
    if (size == 25 && bpp == 2 && font_loader_is_ready()) {
        GlyphInfo probe{};
        if (get_glyph(0x4E2Du /* 中 */, 30, bpp, &probe)) {
            slot->scaled_src_size = 30;
            slot->scaled = slot->lv;
            slot->scaled.get_glyph_dsc = GetScaledGlyphDscCb;
            slot->scaled.get_glyph_bitmap = GetScaledGlyphBitmapCb;
            slot->scaled.static_bitmap = 0;
            slot->scaled.fallback = nullptr;
            slot->sd.fallback = &slot->scaled;
        }
    }
    slot->inited = true;
    ESP_LOGI(TAG, "lv_font size=%u bpp=%u synth=%u scaled_fb=%u line_h=%u base=%d", size, bpp,
             static_cast<unsigned>(embolden), static_cast<unsigned>(slot->scaled_src_size),
             slot->lv.line_height, static_cast<int>(slot->lv.base_line));
    return slot;
}

struct FontpackLvglMmapJob {
    SemaphoreHandle_t done = nullptr;     // 两方归还请求后释放
    int err = FONT_LOADER_ERR_IO;         // 成功取得完成信号后才可读取
    std::atomic<unsigned> references{1};  // 调用方持有，启动前为工作任务增加一份
};

static void ReleaseMmapJob(FontpackLvglMmapJob* job) {
    if (job->references.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        if (job->done) {
            vSemaphoreDelete(job->done);
        }
        delete job;
    }
}

static void FontpackMmapTask(void* arg) {
    auto* job = static_cast<FontpackLvglMmapJob*>(arg);
    job->err = font_loader_init_flash(nullptr);
    xSemaphoreGive(job->done);
    ReleaseMmapJob(job);
    vTaskDelete(nullptr);
}

const lv_font_t* fontpack_lv_font_get(uint16_t size, uint16_t bpp) {
    if (!fontpack_lv_ensure_ready()) {
        return nullptr;
    }
    // 冒烟：确认该规格在包内
    GlyphInfo g{};
    if (!get_glyph(0x4E2Du /* 中 */, size, bpp, &g) && !get_glyph(0x0041u /* A */, size, bpp, &g)) {
        ESP_LOGW(TAG, "no glyphs for size=%u bpp=%u", size, bpp);
        return nullptr;
    }
    FontpackLvglFontpackLvFont* slot = FindOrCreate(size, bpp);
    return slot != nullptr ? &slot->lv : nullptr;
}

const lv_font_t* fontpack_lv_font_emphasis(uint16_t size, uint16_t native_bpp, uint8_t expand_px) {
    if (native_bpp != 0) {
        if (const auto* font = fontpack_lv_font_get(size, native_bpp)) {
            return font;
        }
    }
    const auto* normal = fontpack_lv_font_get(size, 2);
    if (expand_px == 0 || normal == nullptr) {
        return normal;
    }
    auto* slot = FindOrCreate(size, 2, expand_px);
    return slot ? &slot->lv : normal;
}

const lv_font_t* fontpack_lv_font_sd(uint16_t size, uint16_t bpp) {
    if (size == 0 || (bpp != 1 && bpp != 2 && bpp != 4)) {
        return nullptr;
    }
    FontpackLvglFontpackLvFont* slot = FindOrCreate(size, bpp);
    return slot != nullptr ? &slot->sd : nullptr;
}

const lv_font_t* fontpack_lv_font_ui(void) {
    static const lv_font_t* const s_ui = []() -> const lv_font_t* {
        const int size = GetUiResourceProfile().ui_font_size;
        const auto* font = fontpack_lv_font_get(size, 2);
        if (font == nullptr) {
            ESP_LOGE(TAG, "required UI font unavailable: size=%d bpp=2", size);
            std::abort();
        }
        ESP_LOGI(TAG, "UI default font size=%d bpp=2", size);
        return font;
    }();
    return s_ui;
}

bool fontpack_lv_ensure_ready(void) {
    // LVGL worker 栈在 PSRAM；esp_partition_mmap 冻结 cache 时要求当前栈在内部 DRAM。
    // 因此 mmap 一律丢到短命内部栈任务里做。
    static SemaphoreHandle_t s_lock = nullptr;
    if (s_lock == nullptr) {
        s_lock = xSemaphoreCreateMutex();
    }
    if (s_lock == nullptr) {
        return false;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_flash_tried) {
        const bool ok = s_flash_ok;
        xSemaphoreGive(s_lock);
        return ok;
    }
    s_flash_tried = true;

    auto* job = new (std::nothrow) FontpackLvglMmapJob();
    if (job) {
        job->done = xSemaphoreCreateBinary();
    }
    if (!job || !job->done) {
        if (job) {
            ReleaseMmapJob(job);
        }
        ESP_LOGE(TAG, "operation=font_map stage=allocate result=failed");
        s_flash_ok = false;
        xSemaphoreGive(s_lock);
        return false;
    }

    // 内部RAM工作栈持有独立请求，等待超时不释放其仍在使用的参数或信号量。
    job->references.fetch_add(1);
    const BaseType_t created = FirmwareCreateTask(FontpackMmapTask, "fp_mmap", 4096, job, tskIDLE_PRIORITY + 5, nullptr, tskNO_AFFINITY, 0);
    int error = FONT_LOADER_ERR_IO;
    const char* failure_stage = "map";
    if (created != pdPASS) {
        ReleaseMmapJob(job);
        const void* sp = reinterpret_cast<const void*>(esp_cpu_get_sp());
        if (esp_ptr_in_dram(sp)) {
            error = font_loader_init_flash(nullptr);
        } else {
            error = FONT_LOADER_ERR_STATE;
            failure_stage = "start";
        }
    } else if (xSemaphoreTake(job->done, pdMS_TO_TICKS(10000)) == pdTRUE) {
        error = job->err;
    } else {
        failure_stage = "wait";
    }
    ReleaseMmapJob(job);
    s_flash_ok = error == FONT_LOADER_OK;
    if (!s_flash_ok) {
        ESP_LOGE(TAG, "operation=font_map stage=%s result=failed code=%d", failure_stage, error);
    } else {
        ESP_LOGI(TAG, "fontpack ready items=%lu", static_cast<unsigned long>(font_loader_item_count()));
    }
    xSemaphoreGive(s_lock);
    return s_flash_ok;
}
