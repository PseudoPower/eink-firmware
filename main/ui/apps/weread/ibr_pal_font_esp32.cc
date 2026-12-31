#include "ui/apps/weread/ibr_pal_font_esp32.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <new>
#include <string>
#include <strings.h>
#include <vector>

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <lvgl.h>

#include "boards/common/storage/sd_access.h"
#include "business/reader/book_reader_prefs.h"
#include "infra/storage/sd_paths.h"
#include "ui/apps/book/book_font_runtime.h"
#include "ui/common/drawing/font/font_bitmap_expand.h"
#include "ui/common/drawing/font/fontpack_lvgl.h"
#include "ui/common/drawing/font/rom_font.h"
#include "ui/common/drawing/font/ttf_runtime.h"
#include "ui/common/drawing/font/ui_fonts.h"

namespace {

constexpr const char *kTag = "IbrPalFont";
constexpr size_t kGlyphScratchDim = 128u;
constexpr size_t kGlyphScratchHalf = kGlyphScratchDim * kGlyphScratchDim; /* 16 KiB */
constexpr size_t kGlyphScratchBytes = kGlyphScratchHalf * 2u;             /* 32 KiB: draw + unpack */
constexpr size_t kScratchTaskSlots = 3u;
constexpr size_t kMaxVectorSlots = 6u;

/* Ensure single_fontpack.py retains 25@2 & 30@2 glyphs for all ibreader,
 * ibr_ui_lvgl, and weread-app declarative UI labels on 470-reader-single builds. */
[[maybe_unused]] constexpr const char *kRetainedIbrUiLiterals =
    "微信读书本地书库书源扫码登录网络设置离线书架刷新目录离线管理同步进度账号"
    "合并导出删除缓存重试加载章节返回退出阅读字号插图注释页章共本已就绪待展开"
    "缺图需购买未缓存损坏整书已合并使用手机微信扫描二维码确认正在后台连接拉取"
    "全部仅行内仅占位隐藏关闭当前处于模式请重试选择书籍清理失败禁止"
    "上一页下一页暂无内容上一章下一章读完字体行距紧凑标准宽松特宽段距无边距"
    "窄宽缩进开关两端对齐左对齐抗锯齿黑白字页脚已显示沉浸阅读下一章预载已开"
    "已关更多本页脚注上一条下一条我的书架书籍与离线操作采用云端保留本地稍后"
    "处理阅读进度冲突取消小大内置默认"
    "全书后续批量停止继续完成中断新增跳过受限存储网络异常休眠暂停唤醒直接";

uint32_t DecodeUtf8One(const uint8_t *s, size_t rem, size_t *out_adv) {
    if (rem == 0u) {
        *out_adv = 0u;
        return 0u;
    }
    const uint8_t b0 = s[0];
    if (b0 < 0x80u) {
        *out_adv = 1u;
        return b0;
    }
    if (b0 < 0xC2u || b0 > 0xF4u) {
        *out_adv = 1u;
        return 0xFFFDu;
    }
    const size_t need = (b0 < 0xE0u) ? 2u : ((b0 < 0xF0u) ? 3u : 4u);
    if (rem < need) {
        *out_adv = rem;
        return 0xFFFDu;
    }
    uint32_t cp = static_cast<uint32_t>(b0 & static_cast<uint8_t>(0x7Fu >> need));
    for (size_t i = 1u; i < need; ++i) {
        if ((s[i] & 0xC0u) != 0x80u) {
            *out_adv = 1u;
            return 0xFFFDu;
        }
        cp = (cp << 6) | static_cast<uint32_t>(s[i] & 0x3Fu);
    }
    *out_adv = need;
    return cp;
}

bool HasVectorExt(const char *name) {
    if (name == nullptr) {
        return false;
    }
    const char *ext = std::strrchr(name, '.');
    return ext != nullptr && (::strcasecmp(ext, ".ttf") == 0 || ::strcasecmp(ext, ".otf") == 0);
}

bool HasEfExt(const char *name) {
    if (name == nullptr) {
        return false;
    }
    const char *ext = std::strrchr(name, '.');
    return ext != nullptr && ::strcasecmp(ext, ".ef") == 0;
}

struct ScratchSlot {
    TaskHandle_t owner = nullptr;
    uint8_t     *buf = nullptr;
    uint32_t     lru = 0u;
};

struct FaceWrap {
    ibr_pal_font_esp32_t *parent = nullptr;
    const lv_font_t      *render_font = nullptr;
    const lv_font_t      *layout_font = nullptr;
    const lv_font_t      *fallback_font = nullptr;
    TtfRuntime           *ttf = nullptr;
    bool                  uses_book_ef = false;
    bool                  is_dynamic = false;
    rd_face_t             face{};
};

struct VectorFaceSlot {
    bool        in_use = false;
    bool        is_rom = false;
    uint16_t    size_px = 0u;
    uint32_t    lru_tick = 0u;
    std::string path;
    TtfRuntime *ttf = nullptr;
    FaceWrap    wrap{};
};

struct BookFaceCacheEntry {
    uint16_t         want_px = 0u;
    bool             bold = false;
    const rd_face_t *face = nullptr;
};

constexpr size_t kBookFaceCacheSlots = 8u;

}  // namespace

struct ibr_pal_font_esp32_s {
    std::mutex        lock;
    std::mutex        scratch_lock;
    uint32_t          tick = 0u;
    std::atomic<bool> sd_suspended{false};
    bool              owns_book_ef = false;

    /* ibreader-owned rendering prefs (from /sdcard/ibreader/ibreader.conf) */
    std::atomic<bool>    antialias{false};
    std::atomic<uint8_t> aa_strength{1u};
    std::string          font_file_override;
    uint16_t             active_font_size_px = 0u;
    std::atomic<uint32_t> resolve_epoch{1u};
    BookFaceCacheEntry   resolve_cache[kBookFaceCacheSlots]{};
    uint32_t             resolve_cache_epoch = 0u;

    FaceWrap       ui_small{};
    FaceWrap       ui_normal{};
    FaceWrap       ui_bold{};
    FaceWrap       book_ef{};

    VectorFaceSlot vec_slots[kMaxVectorSlots]{};
    ScratchSlot    scratch[kScratchTaskSlots]{};
    uint32_t       scratch_tick = 0u;
};

namespace {

uint8_t *AcquireTaskScratch(ibr_pal_font_esp32_t *p) {
    const TaskHandle_t self = xTaskGetCurrentTaskHandle();
    std::lock_guard<std::mutex> guard(p->scratch_lock);
    for (size_t i = 0u; i < kScratchTaskSlots; ++i) {
        if (p->scratch[i].owner == self && p->scratch[i].buf != nullptr) {
            p->scratch[i].lru = ++p->scratch_tick;
            return p->scratch[i].buf;
        }
    }
    size_t victim = 0u;
    for (size_t i = 0u; i < kScratchTaskSlots; ++i) {
        if (p->scratch[i].buf == nullptr) {
            victim = i;
            break;
        }
        if (p->scratch[i].lru < p->scratch[victim].lru) {
            victim = i;
        }
    }
    if (p->scratch[victim].buf == nullptr) {
        uint8_t *buf = static_cast<uint8_t *>(
            heap_caps_malloc(kGlyphScratchBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (buf == nullptr) {
            buf = static_cast<uint8_t *>(
                heap_caps_malloc(kGlyphScratchBytes, MALLOC_CAP_8BIT));
        }
        if (buf == nullptr) {
            return nullptr;
        }
        p->scratch[victim].buf = buf;
    }
    p->scratch[victim].owner = self;
    p->scratch[victim].lru   = ++p->scratch_tick;
    return p->scratch[victim].buf;
}

int16_t FaceMeasureAdvance(void *raw_ctx, uint32_t codepoint) {
    auto *w = static_cast<FaceWrap *>(raw_ctx);
    if (w == nullptr) {
        return 14;
    }
    std::unique_lock<std::mutex> guard;
    if (w->is_dynamic && w->parent != nullptr) {
        guard = std::unique_lock<std::mutex>(w->parent->lock);
    }
    const lv_font_t *primary = (w->layout_font != nullptr) ? w->layout_font : w->render_font;
    lv_font_glyph_dsc_t gdsc{};
    if (primary != nullptr && lv_font_get_glyph_dsc(primary, &gdsc, codepoint, 0) && !gdsc.is_placeholder) {
        return static_cast<int16_t>(gdsc.adv_w);
    }
    if (w->fallback_font != nullptr && w->fallback_font != primary &&
        lv_font_get_glyph_dsc(w->fallback_font, &gdsc, codepoint, 0)) {
        return static_cast<int16_t>(gdsc.adv_w);
    }
    return static_cast<int16_t>((codepoint < 0x80u)
                                ? std::max<int>(6, w->face.size_px / 2)
                                : static_cast<int>(w->face.em_width));
}

/* Coverage remap equivalent to page_text_raster: mono => any coverage is ink;
 * antialias => darken gray edges by aa_strength (FinishTextRaster).
 * Uses ibreader's own antialias / aa_strength settings from ibreader.conf. */
const uint8_t *ReaderInkLut(const ibr_pal_font_esp32_t *p) {
    static uint8_t s_lut[2][3][256];
    static std::atomic<bool> s_ready{false};
    if (!s_ready.load(std::memory_order_acquire)) {
        for (int strength = 0; strength < 3; ++strength) {
            for (int a = 0; a < 256; ++a) {
                s_lut[0][strength][a] = a != 0 ? 255u : 0u;
                int p_val = 255 - a;
                if (p_val != 0 && p_val != 255) {
                    p_val -= p_val * (2 - strength) * 2 / 5;
                }
                s_lut[1][strength][a] = static_cast<uint8_t>(255 - p_val);
            }
        }
        s_ready.store(true, std::memory_order_release);
    }
    const int aa = (p != nullptr && p->antialias.load(std::memory_order_relaxed)) ? 1 : 0;
    const int strength = (p != nullptr)
                       ? std::clamp<int>(p->aa_strength.load(std::memory_order_relaxed), 0, 2)
                       : 1;
    return s_lut[aa][strength];
}

bool FaceGetGlyph(void *raw_ctx, uint32_t codepoint, rd_glyph_t *out) {
    if (out == nullptr) {
        return false;
    }
    std::memset(out, 0, sizeof(*out));
    auto *w = static_cast<FaceWrap *>(raw_ctx);
    if (w == nullptr || w->parent == nullptr) {
        return false;
    }
    std::unique_lock<std::mutex> guard;
    if (w->is_dynamic) {
        guard = std::unique_lock<std::mutex>(w->parent->lock);
    }
    if (w->render_font == nullptr) {
        return false;
    }

    const lv_font_t *active_font = w->render_font;
    lv_font_glyph_dsc_t gdsc{};
    if (!lv_font_get_glyph_dsc(active_font, &gdsc, codepoint, 0) || gdsc.is_placeholder) {
        if (w->fallback_font == nullptr || w->fallback_font == active_font ||
            !lv_font_get_glyph_dsc(w->fallback_font, &gdsc, codepoint, 0)) {
            return false;
        }
        active_font = w->fallback_font;
    }

    out->advance = static_cast<int16_t>(gdsc.adv_w);
    if (gdsc.box_w == 0u || gdsc.box_h == 0u) {
        out->is_a8 = 1u;
        return true;
    }
    if (gdsc.box_w > kGlyphScratchDim || gdsc.box_h > kGlyphScratchDim) {
        return false;
    }

    uint8_t *scratch = AcquireTaskScratch(w->parent);
    if (scratch == nullptr) {
        return false;
    }
    uint8_t *draw_mem = scratch;
    uint8_t *unpack_mem = scratch + kGlyphScratchHalf;

    if (gdsc.resolved_font == nullptr) {
        gdsc.resolved_font = active_font;
    }
    gdsc.req_raw_bitmap = 0;

    const uint32_t req_stride = lv_draw_buf_width_to_stride(gdsc.box_w, LV_COLOR_FORMAT_A8);
    if (static_cast<size_t>(req_stride) * gdsc.box_h > kGlyphScratchHalf) {
        return false;
    }
    lv_draw_buf_t draw_buf{};
    lv_draw_buf_init(&draw_buf, gdsc.box_w, gdsc.box_h, LV_COLOR_FORMAT_A8,
                     req_stride, draw_mem, kGlyphScratchHalf);

    const void *bm = lv_font_get_glyph_bitmap(&gdsc, &draw_buf);
    if (bm == nullptr) {
        return false;
    }

    const uint8_t *a8_ptr = nullptr;
    uint16_t a8_stride = static_cast<uint16_t>(req_stride);

    if (bm == &draw_buf) {
        const lv_color_format_t cf = static_cast<lv_color_format_t>(draw_buf.header.cf);
        const uint32_t db_stride = draw_buf.header.stride ? draw_buf.header.stride : req_stride;
        if (cf == LV_COLOR_FORMAT_A8) {
            a8_ptr    = static_cast<const uint8_t *>(draw_buf.data);
            a8_stride = static_cast<uint16_t>(db_stride);
        } else if (cf == LV_COLOR_FORMAT_A1 || cf == LV_COLOR_FORMAT_A2 || cf == LV_COLOR_FORMAT_A4) {
            const uint8_t bpp = (cf == LV_COLOR_FORMAT_A1) ? 1u : ((cf == LV_COLOR_FORMAT_A2) ? 2u : 4u);
            std::memset(unpack_mem, 0, static_cast<size_t>(gdsc.box_w) * gdsc.box_h);
            FontBitmapExpandUnpackToA8(static_cast<const uint8_t *>(draw_buf.data), bpp,
                                       gdsc.box_w, gdsc.box_h, unpack_mem, gdsc.box_w);
            a8_ptr    = unpack_mem;
            a8_stride = gdsc.box_w;
        }
    } else {
        const auto fmt = static_cast<lv_font_glyph_format_t>(gdsc.format);
        uint8_t bpp = 8u;
        if (fmt == LV_FONT_GLYPH_FORMAT_A1) bpp = 1u;
        else if (fmt == LV_FONT_GLYPH_FORMAT_A2) bpp = 2u;
        else if (fmt == LV_FONT_GLYPH_FORMAT_A4) bpp = 4u;
        if (bpp == 8u) {
            const size_t nbytes = static_cast<size_t>(gdsc.box_w) * gdsc.box_h;
            std::memcpy(unpack_mem, bm, nbytes);
        } else {
            std::memset(unpack_mem, 0, static_cast<size_t>(gdsc.box_w) * gdsc.box_h);
            FontBitmapExpandUnpackToA8(static_cast<const uint8_t *>(bm), bpp,
                                       gdsc.box_w, gdsc.box_h, unpack_mem, gdsc.box_w);
        }
        a8_ptr    = unpack_mem;
        a8_stride = gdsc.box_w;
    }

    if (gdsc.resolved_font != nullptr && gdsc.resolved_font->release_glyph != nullptr) {
        gdsc.resolved_font->release_glyph(gdsc.resolved_font, &gdsc);
    }
    if (a8_ptr == nullptr) {
        return false;
    }

    /* Match the local reader's glyph weight (page_text_raster.cc): ibreader blends
     * coverage linearly and later thresholds at ~50%, which drops thin CJK strokes. */
    {
        const uint8_t *lut = ReaderInkLut(w->parent);
        uint8_t *dst = unpack_mem;
        for (uint16_t y = 0u; y < gdsc.box_h; ++y) {
            const uint8_t *s = a8_ptr + static_cast<size_t>(y) * a8_stride;
            uint8_t *d = dst + static_cast<size_t>(y) * gdsc.box_w;
            for (uint16_t x = 0u; x < gdsc.box_w; ++x) {
                d[x] = lut[s[x]];
            }
        }
        a8_ptr    = dst;
        a8_stride = gdsc.box_w;
    }

    out->bitmap    = a8_ptr;
    out->width     = gdsc.box_w;
    out->height    = gdsc.box_h;
    out->stride    = a8_stride;
    out->bearing_x = static_cast<int16_t>(gdsc.ofs_x);
    out->bearing_y = static_cast<int16_t>(static_cast<int32_t>(gdsc.box_h) + static_cast<int32_t>(gdsc.ofs_y));
    out->is_a8     = 1u;
    return true;
}

bool FacePrewarm(void *raw_ctx, const char *utf8, size_t len) {
    auto *w = static_cast<FaceWrap *>(raw_ctx);
    if (w == nullptr || utf8 == nullptr || len == 0u) {
        return true;
    }
    std::vector<uint32_t> codepoints;
    bool decoded_codepoints = false;
    auto ensure_codepoints = [&]() {
        if (decoded_codepoints) {
            return;
        }
        decoded_codepoints = true;
        try {
            std::vector<uint8_t> seen(65536u / 8u, 0u);
            codepoints.reserve(512u);
            const auto *bytes = reinterpret_cast<const uint8_t *>(utf8);
            size_t pos = 0u;
            while (pos < len) {
                size_t adv = 0u;
                const uint32_t cp = DecodeUtf8One(bytes + pos, len - pos, &adv);
                if (adv == 0u) {
                    break;
                }
                pos += adv;
                if (cp < 0x20u || cp >= 65536u) {
                    continue;
                }
                const size_t idx = cp >> 3;
                const uint8_t mask = static_cast<uint8_t>(1u << (cp & 7u));
                if ((seen[idx] & mask) == 0u) {
                    seen[idx] |= mask;
                    codepoints.push_back(cp);
                }
            }
        } catch (...) {
            codepoints.clear();
        }
    };

    /* Pre-decode UTF-8 before acquiring p->lock for vector TTF slots (pointer comparison is immutable). */
    if (w->parent == nullptr || w != &w->parent->book_ef) {
        ensure_codepoints();
    }

    std::unique_lock<std::mutex> guard;
    if (w->is_dynamic && w->parent != nullptr) {
        guard = std::unique_lock<std::mutex>(w->parent->lock);
    }
    if (w->ttf != nullptr) {
        ensure_codepoints();
        if (!codepoints.empty()) {
            (void)TtfRuntimePrewarmAdvances(w->ttf, codepoints.data(), codepoints.size(), nullptr);
        }
        return true;
    }
    if (w->uses_book_ef) {
        (void)PrewarmBookFontAdvances(utf8, len, nullptr);
        (void)PrewarmBookFontText(utf8, std::min<size_t>(len, 4096u), nullptr);
    }
    return true;
}

void InitFaceWrap(FaceWrap *w, ibr_pal_font_esp32_t *parent,
                  const lv_font_t *render_font, const lv_font_t *layout_font,
                  const lv_font_t *fallback_font, uint16_t nominal_px,
                  uint8_t real_styles, TtfRuntime *ttf = nullptr,
                  bool uses_book_ef = false, bool is_dynamic = false) {
    w->parent        = parent;
    w->render_font   = render_font;
    w->layout_font   = (layout_font != nullptr) ? layout_font : render_font;
    w->fallback_font = fallback_font;
    w->ttf           = ttf;
    w->uses_book_ef  = uses_book_ef;
    w->is_dynamic    = is_dynamic;

    const int lh = (render_font != nullptr && render_font->line_height > 0)
                 ? static_cast<int>(render_font->line_height)
                 : static_cast<int>(nominal_px + nominal_px / 4u);
    const int base = (render_font != nullptr) ? static_cast<int>(render_font->base_line) : (lh / 5);
    const int asc = std::max(1, lh - base);

    int16_t em = static_cast<int16_t>(nominal_px);
    lv_font_glyph_dsc_t cjk{};
    const lv_font_t *probe = w->layout_font ? w->layout_font : render_font;
    if (probe != nullptr && lv_font_get_glyph_dsc(probe, &cjk, 0x4E2Du /* 中 */, 0) && cjk.adv_w > 0) {
        em = static_cast<int16_t>(cjk.adv_w);
    }

    w->face.size_px         = nominal_px;
    w->face.line_height     = static_cast<int16_t>(lh);
    w->face.ascent          = static_cast<int16_t>(asc);
    w->face.em_width        = em;
    w->face.real_styles     = real_styles;
    w->face.measure_advance = FaceMeasureAdvance;
    w->face.get_glyph       = FaceGetGlyph;
    w->face.prewarm         = (ttf != nullptr || uses_book_ef) ? FacePrewarm : nullptr;
    w->face.ctx             = w;
}

void ClearResolveCacheForFaceLocked(ibr_pal_font_esp32_t *p, const rd_face_t *face) {
    for (size_t i = 0u; i < kBookFaceCacheSlots; ++i) {
        if (face == nullptr || p->resolve_cache[i].face == face) {
            p->resolve_cache[i] = BookFaceCacheEntry{};
        }
    }
}

void CloseVectorSlotsLocked(ibr_pal_font_esp32_t *p, bool sd_only) {
    for (size_t i = 0u; i < kMaxVectorSlots; ++i) {
        auto &sl = p->vec_slots[i];
        if (!sl.in_use) {
            continue;
        }
        if (sd_only && sl.is_rom) {
            continue;
        }
        ClearResolveCacheForFaceLocked(p, &sl.wrap.face);
        /* Reset wrap pointers to the immutable Flash fallback BEFORE closing TtfRuntime
         * so any caller still holding &sl.wrap.face can never dereference freed memory. */
        sl.wrap.ttf         = nullptr;
        sl.wrap.render_font = sl.wrap.fallback_font;
        sl.wrap.layout_font = sl.wrap.fallback_font;
        if (sl.ttf != nullptr) {
            TtfRuntimeClose(sl.ttf);
            sl.ttf = nullptr;
        }
        sl.in_use  = false;
        sl.is_rom  = false;
        sl.size_px = 0u;
        sl.path.clear();
    }
}

const rd_face_t *ResolveVectorFace(ibr_pal_font_esp32_t *p, const char *path,
                                   bool is_rom, uint16_t want_px,
                                   const lv_font_t *fallback_lv) {
    const uint16_t clamped_px = static_cast<uint16_t>(std::clamp<int>(want_px, 20, 80));
    std::lock_guard<std::mutex> guard(p->lock);
    bool any_in_use = false;
    for (size_t i = 0u; i < kMaxVectorSlots; ++i) {
        auto &sl = p->vec_slots[i];
        if (sl.in_use) {
            any_in_use = true;
            if (sl.is_rom == is_rom && sl.size_px == clamped_px && sl.path == path) {
                sl.lru_tick = ++p->tick;
                return &sl.wrap.face;
            }
        }
    }

    if (!is_rom) {
        if (p->sd_suspended.load(std::memory_order_acquire) || SdAccessIsQuiescing() ||
            SdAccessStatus().code != StorageErrorCode::None) {
            return nullptr;
        }
    } else {
        if (!RomFontSupported() || !RomFontQuery().installed || !RomFontEnsureMapped()) {
            return nullptr;
        }
    }

    const bool is_primary = (p->active_font_size_px != 0u)
                          ? (clamped_px == p->active_font_size_px)
                          : !any_in_use;
    const TtfRuntimeUse runtime_use = is_primary ? TtfRuntimeUse::Reader : TtfRuntimeUse::ReaderCompact;

    const int64_t t_open_start = esp_timer_get_time();
    TtfRuntime *ttf = nullptr;
    if (is_rom) {
        ttf = TtfRuntimeOpen(kRomFontFile, static_cast<int>(clamped_px), runtime_use);
    } else {
        SdAccessTransaction tx;
        if (!tx || SdAccessIsQuiescing()) {
            return nullptr;
        }
        ttf = TtfRuntimeOpen(path, static_cast<int>(clamped_px), runtime_use);
    }
    if (ttf == nullptr) {
        return nullptr;
    }
    ESP_LOGI(kTag, "open_ttf size=%u rom=%d compact=%d us=%lld",
             static_cast<unsigned>(clamped_px),
             is_rom ? 1 : 0,
             is_primary ? 0 : 1,
             static_cast<long long>(esp_timer_get_time() - t_open_start));

    size_t victim = kMaxVectorSlots;
    for (size_t i = 0u; i < kMaxVectorSlots; ++i) {
        if (!p->vec_slots[i].in_use) {
            victim = i;
            break;
        }
    }
    if (victim == kMaxVectorSlots) {
        /* Prefer evicting a non-primary (heading/footnote) slot so rd_layout's cached
         * normal_face pointer (active_font_size_px) is never evicted mid-chapter. */
        size_t fallback_victim = 0u;
        for (size_t i = 0u; i < kMaxVectorSlots; ++i) {
            if (p->vec_slots[i].lru_tick < p->vec_slots[fallback_victim].lru_tick) {
                fallback_victim = i;
            }
            const bool slot_is_primary = (p->active_font_size_px != 0u &&
                                          p->vec_slots[i].size_px == p->active_font_size_px);
            if (!slot_is_primary &&
                (victim == kMaxVectorSlots || p->vec_slots[i].lru_tick < p->vec_slots[victim].lru_tick)) {
                victim = i;
            }
        }
        if (victim == kMaxVectorSlots) {
            victim = fallback_victim;
        }
    }
    auto &sl = p->vec_slots[victim];
    if (sl.in_use) {
        ClearResolveCacheForFaceLocked(p, &sl.wrap.face);
        sl.wrap.ttf         = nullptr;
        sl.wrap.render_font = fallback_lv;
        sl.wrap.layout_font = fallback_lv;
        if (sl.ttf != nullptr) {
            TtfRuntimeClose(sl.ttf);
            sl.ttf = nullptr;
        }
    }
    sl.in_use   = true;
    sl.is_rom   = is_rom;
    sl.size_px  = clamped_px;
    sl.lru_tick = ++p->tick;
    sl.path     = path;
    sl.ttf      = ttf;
    InitFaceWrap(&sl.wrap, p, TtfRuntimeFont(ttf), TtfRuntimeLayoutFont(ttf),
                 fallback_lv, clamped_px, 0u, ttf, false, true);
    return &sl.wrap.face;
}

const rd_face_t *ResolveUiFont(void *raw_ctx, const rd_text_style_t *style) {
    auto *p = static_cast<ibr_pal_font_esp32_t *>(raw_ctx);
    if (p == nullptr) {
        return nullptr;
    }
    const uint16_t want = (style != nullptr && style->size_px > 0u) ? style->size_px : 25u;
    const bool bold = (style != nullptr) && ((style->flags & RD_STYLE_BOLD) != 0u);
    if (want <= 26u && p->ui_small.render_font != nullptr) {
        return &p->ui_small.face;
    }
    if (bold && p->ui_bold.render_font != nullptr) {
        return &p->ui_bold.face;
    }
    return &p->ui_normal.face;
}

/* Log the selected reader face once per change (kind/size/aa) for field diagnostics. */
const rd_face_t *LogBookFace(const ibr_pal_font_esp32_t *p, const rd_face_t *face,
                             const char *kind, uint16_t want_px) {
    static std::atomic<uint32_t> s_last_sig{0u};
    const int aa = (p != nullptr && p->antialias.load(std::memory_order_relaxed)) ? 1 : 0;
    const int strength = (p != nullptr)
                       ? std::clamp<int>(p->aa_strength.load(std::memory_order_relaxed), 0, 2)
                       : 1;
    /* Size is deliberately excluded: headings resolve larger faces on every layout. */
    const uint32_t sig = static_cast<uint32_t>(static_cast<uint8_t>(kind[0])) |
                         (static_cast<uint32_t>(static_cast<uint8_t>(kind[1])) << 8) |
                         (static_cast<uint32_t>(aa) << 24) | (static_cast<uint32_t>(strength) << 25) |
                         (1u << 28);
    if (s_last_sig.exchange(sig, std::memory_order_relaxed) != sig) {
        ESP_LOGI(kTag, "book_face kind=%s want=%u size=%d line_h=%d aa=%d aa_strength=%d ink=%s",
                 kind, static_cast<unsigned>(want_px), face ? face->size_px : -1,
                 face ? face->line_height : -1, aa, strength, aa ? "darken" : "any_coverage");
    }
    return face;
}

void CacheBookFace(ibr_pal_font_esp32_t *p, uint16_t want, bool bold, uint32_t epoch,
                   const rd_face_t *face) {
    if (p == nullptr || face == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> guard(p->lock);
    if (p->resolve_epoch.load(std::memory_order_acquire) != epoch) {
        return;
    }
    if (p->resolve_cache_epoch != epoch) {
        for (size_t i = 0u; i < kBookFaceCacheSlots; ++i) {
            p->resolve_cache[i] = BookFaceCacheEntry{};
        }
        p->resolve_cache_epoch = epoch;
    }
    for (size_t i = 0u; i < kBookFaceCacheSlots; ++i) {
        if (p->resolve_cache[i].face == nullptr ||
            (p->resolve_cache[i].want_px == want && p->resolve_cache[i].bold == bold)) {
            p->resolve_cache[i] = {want, bold, face};
            return;
        }
    }
    p->resolve_cache[0] = {want, bold, face};
}

const rd_face_t *ResolveBookFont(void *raw_ctx, const rd_text_style_t *style) {
    auto *p = static_cast<ibr_pal_font_esp32_t *>(raw_ctx);
    if (p == nullptr) {
        return nullptr;
    }
    const uint16_t want = (style != nullptr && style->size_px > 0u) ? style->size_px : 28u;
    const bool bold = (style != nullptr) && ((style->flags & RD_STYLE_BOLD) != 0u);
    const uint32_t epoch = p->resolve_epoch.load(std::memory_order_acquire);

    /* Fast cache hit: avoids RomFontQuery() + snprintf() + std::string checks on every line. */
    {
        std::lock_guard<std::mutex> guard(p->lock);
        if (p->resolve_cache_epoch == epoch) {
            for (size_t i = 0u; i < kBookFaceCacheSlots; ++i) {
                const auto &ce = p->resolve_cache[i];
                if (ce.face != nullptr && ce.want_px == want && ce.bold == bold) {
                    return ce.face;
                }
            }
        }
    }

    const lv_font_t *fallback_lv = p->ui_normal.render_font;

    /* Prefer explicit font_file from ibreader.conf; when empty, fall back to device font pref. */
    std::string pref_copy;
    {
        std::lock_guard<std::mutex> guard(p->lock);
        pref_copy = p->font_file_override;
    }
    const char *pref_file = pref_copy.empty() ? nullptr : pref_copy.c_str();
    if (pref_file == nullptr) {
        BookReaderPrefsEnsureLoaded();
        pref_file = BookReaderPrefsFontFile();
    }

    /* 1) 10 MiB XIP ROM vector font (@rom.ttf) when selected or installed without explicit SD override */
    if (RomFontSupported()) {
        const RomFontInfo rom = RomFontQuery();
        if (rom.installed && (RomFontIsFile(pref_file) || pref_file == nullptr || pref_file[0] == '\0')) {
            if (const rd_face_t *rom_face = ResolveVectorFace(p, kRomFontFile, true, want, fallback_lv)) {
                CacheBookFace(p, want, bold, epoch, rom_face);
                return LogBookFace(p, rom_face, "rom", want);
            }
        }
    }

    /* 2) SD card .ttf/.otf or .ef reader font */
    if (!p->sd_suspended.load(std::memory_order_acquire) &&
        pref_file != nullptr && pref_file[0] != '\0' && !RomFontIsFile(pref_file)) {
        if (HasVectorExt(pref_file) && std::strstr(pref_file, "..") == nullptr) {
            char full_path[SD_FILE_PATH_CAPACITY]{};
            if (pref_file[0] == '/') {
                std::snprintf(full_path, sizeof(full_path), "%s", pref_file);
            } else {
                std::snprintf(full_path, sizeof(full_path), "%s/%s", SD_PATH_FONT_SRC, pref_file);
            }
            if (const rd_face_t *sd_ttf = ResolveVectorFace(p, full_path, false, want, fallback_lv)) {
                CacheBookFace(p, want, bold, epoch, sd_ttf);
                return LogBookFace(p, sd_ttf, "sd_ttf", want);
            }
        } else if (HasEfExt(pref_file) && !SdAccessIsQuiescing() &&
                   SdAccessStatus().code == StorageErrorCode::None) {
            std::lock_guard<std::mutex> guard(p->lock);
            if (!p->owns_book_ef) {
                EnsureBookFont();
                p->owns_book_ef = true;
            }
            const lv_font_t *bf = BookFont();
            if (bf != nullptr && bf != UiFont()) {
                InitFaceWrap(&p->book_ef, p, bf, BookLayoutFont(), fallback_lv,
                             static_cast<uint16_t>(bf->line_height > 4 ? bf->line_height - 4 : 30),
                             0u, nullptr, true, true);
                return LogBookFace(p, &p->book_ef.face, "ef", want);
            }
        }
    }

    /* 3) Built-in Flash fontpack (25px / 30px / UiFont()) fallback */
    if (want <= 26u && p->ui_small.render_font != nullptr) {
        CacheBookFace(p, want, bold, epoch, &p->ui_small.face);
        return LogBookFace(p, &p->ui_small.face, "fp25", want);
    }
    if (bold && p->ui_bold.render_font != nullptr) {
        CacheBookFace(p, want, bold, epoch, &p->ui_bold.face);
        return &p->ui_bold.face;
    }
    CacheBookFace(p, want, bold, epoch, &p->ui_normal.face);
    return LogBookFace(p, &p->ui_normal.face, "fp30", want);
}

}  // namespace

ikb_err_t ibr_pal_font_esp32_create(ibr_pal_font_esp32_t **out_fonts) {
    if (out_fonts == nullptr) {
        return IKB_ERR_INVALID_ARG;
    }
    *out_fonts = nullptr;

    (void)fontpack_lv_ensure_ready();
    if (RomFontSupported()) {
        (void)RomFontEnsureMapped();
    }

    void *raw = heap_caps_malloc(sizeof(ibr_pal_font_esp32_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (raw == nullptr) {
        raw = heap_caps_malloc(sizeof(ibr_pal_font_esp32_t), MALLOC_CAP_8BIT);
    }
    if (raw == nullptr) {
        return IKB_ERR_NOMEM;
    }
    auto *p = new (raw) ibr_pal_font_esp32_t();
    p->book_ef.is_dynamic = true;
    for (size_t i = 0u; i < kMaxVectorSlots; ++i) {
        p->vec_slots[i].wrap.is_dynamic = true;
    }

    const lv_font_t *ui_default = UiFont(UiFontRole::Body);
    const lv_font_t *fp_30 = fontpack_lv_font_get(30, 2);
    const lv_font_t *fp_25 = fontpack_lv_font_get(25, 2);
    const lv_font_t *ui_emph = UiFont(UiFontRole::Emphasis);

    const lv_font_t *normal_lv = (fp_30 != nullptr) ? fp_30 : ui_default;
    const lv_font_t *small_lv  = (fp_25 != nullptr) ? fp_25 : normal_lv;
    const lv_font_t *bold_lv   = (ui_emph != nullptr) ? ui_emph : normal_lv;

    InitFaceWrap(&p->ui_normal, p, normal_lv, normal_lv, ui_default,
                 (fp_30 != nullptr) ? 30u : 25u, 0u);
    InitFaceWrap(&p->ui_small, p, small_lv, small_lv, normal_lv, 25u, 0u);
    InitFaceWrap(&p->ui_bold, p, bold_lv, bold_lv, normal_lv,
                 (fp_30 != nullptr) ? 30u : 25u,
                 (bold_lv != normal_lv) ? static_cast<uint8_t>(RD_STYLE_BOLD) : 0u);

    ESP_LOGI(kTag, "font bridge ready: fp25=%d fp30=%d rom_supported=%d rom_installed=%d",
             fp_25 != nullptr ? 1 : 0,
             fp_30 != nullptr ? 1 : 0,
             RomFontSupported() ? 1 : 0,
             (RomFontSupported() && RomFontQuery().installed) ? 1 : 0);
    *out_fonts = p;
    return IKB_OK;
}

void ibr_pal_font_esp32_destroy(ibr_pal_font_esp32_t *fonts) {
    if (fonts == nullptr) {
        return;
    }
    {
        std::lock_guard<std::mutex> guard(fonts->lock);
        CloseVectorSlotsLocked(fonts, false);
        if (fonts->owns_book_ef) {
            fonts->book_ef.render_font  = fonts->ui_normal.render_font;
            fonts->book_ef.layout_font  = fonts->ui_normal.render_font;
            fonts->book_ef.uses_book_ef = false;
            ReleaseBookFont(false);
            fonts->owns_book_ef = false;
        }
        std::lock_guard<std::mutex> scratch_guard(fonts->scratch_lock);
        for (size_t i = 0u; i < kScratchTaskSlots; ++i) {
            if (fonts->scratch[i].buf != nullptr) {
                heap_caps_free(fonts->scratch[i].buf);
                fonts->scratch[i].buf = nullptr;
            }
            fonts->scratch[i].owner = nullptr;
        }
    }
    fonts->~ibr_pal_font_esp32_s();
    heap_caps_free(fonts);
}

void ibr_pal_font_esp32_bind(ibr_pal_font_esp32_t *fonts, ibr_pal_t *inout_pal) {
    if (fonts == nullptr || inout_pal == nullptr) {
        return;
    }
    inout_pal->ui_font.resolve   = ResolveUiFont;
    inout_pal->ui_font.ctx       = fonts;
    inout_pal->book_font.resolve = ResolveBookFont;
    inout_pal->book_font.ctx     = fonts;
}

void ibr_pal_font_esp32_apply_prefs(ibr_pal_font_esp32_t *fonts,
                                    bool antialias,
                                    uint8_t aa_strength,
                                    const char *font_file,
                                    uint16_t font_size_px) {
    if (fonts == nullptr) {
        return;
    }
    const uint8_t clamped_strength = static_cast<uint8_t>(std::min<unsigned>(aa_strength, 2u));
    const bool aa_changed = fonts->antialias.exchange(antialias, std::memory_order_acq_rel) != antialias;
    const bool strength_changed =
        fonts->aa_strength.exchange(clamped_strength, std::memory_order_acq_rel) != clamped_strength;
    std::lock_guard<std::mutex> guard(fonts->lock);
    const std::string next_file = (font_file != nullptr) ? font_file : "";
    const bool file_changed = (fonts->font_file_override != next_file);
    const bool size_changed = (fonts->active_font_size_px != 0u &&
                               font_size_px != 0u &&
                               fonts->active_font_size_px != font_size_px);
    if (file_changed) {
        fonts->font_file_override = next_file;
    }
    if (font_size_px != 0u) {
        fonts->active_font_size_px = font_size_px;
    }
    if (file_changed || size_changed) {
        /* Release obsolete TtfRuntime instances (~1.3 MiB PSRAM each) before the
         * upcoming relayout opens the new size/file, so PSRAM never crosses
         * kFirmwarePsramReserveBytes and evicts TtfFace's 2 MiB SD read cache. */
        CloseVectorSlotsLocked(fonts, false);
    }
    if (aa_changed || strength_changed || file_changed || size_changed) {
        fonts->resolve_epoch.fetch_add(1u, std::memory_order_acq_rel);
    }
}

void ibr_pal_font_esp32_suspend_sd(ibr_pal_font_esp32_t *fonts) {
    if (fonts == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> guard(fonts->lock);
    fonts->sd_suspended.store(true, std::memory_order_release);
    fonts->resolve_epoch.fetch_add(1u, std::memory_order_acq_rel);
    CloseVectorSlotsLocked(fonts, true);
    if (fonts->owns_book_ef) {
        ClearResolveCacheForFaceLocked(fonts, &fonts->book_ef.face);
        fonts->book_ef.render_font  = fonts->ui_normal.render_font;
        fonts->book_ef.layout_font  = fonts->ui_normal.render_font;
        fonts->book_ef.uses_book_ef = false;
        ReleaseBookFont(false);
        fonts->owns_book_ef = false;
    }
}

void ibr_pal_font_esp32_resume_sd(ibr_pal_font_esp32_t *fonts) {
    if (fonts == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> guard(fonts->lock);
    fonts->sd_suspended.store(false, std::memory_order_release);
    fonts->resolve_epoch.fetch_add(1u, std::memory_order_acq_rel);
}
