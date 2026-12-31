#include "ui/minimal/minimal_font_pal.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <new>
#include <string>
#include <strings.h>

#include <esp_cpu.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_memory_utils.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include <ft2build.h>
#include FT_FREETYPE_H

#include "boards/common/storage/sd_access.h"
#include "infra/storage/sd_paths.h"
#include "infra/tasks/task_create.h"
#include "ui/common/drawing/font/font_bitmap_expand.h"
#include "ui/common/drawing/font/font_loader.h"
#include "ui/common/drawing/font/rom_font.h"
#include "ui/common/drawing/font/ttf_face.h"

namespace {

constexpr const char *kTag = "MinimalFontPal";
constexpr size_t kGlyphScratchDim = 128u;
constexpr size_t kGlyphScratchBytes = kGlyphScratchDim * kGlyphScratchDim; /* 16 KiB A8 */
constexpr size_t kScratchTaskSlots = 3u;
constexpr size_t kMaxFtSlots = 4u;

/* Ensure single_fontpack.py retains 25@2 & 30@2 glyphs for minimal UI & providers. */
[[maybe_unused]] constexpr const char *kRetainedMinimalUiLiterals =
    "系统中心微信读书本地书库书源扫码登录网络设置离线书架刷新目录离线管理同步进度账号"
    "合并导出删除缓存重试加载章节返回退出阅读字号插图注释页章共本已就绪待展开缺图"
    "传书中心显示与前光显示与刷新字库管理电源按键时间本地固件升级关于与开源许可"
    "前光亮度增加降低色温偏暖偏冷刷新档位极速均衡清晰校准待机关机壁纸面板规格"
    "虚拟盘局域网传书扫描断开密码输入确认连接切换字符页退格删除清空小写大写数字符号"
    "无操作自动待机分钟从不翻页按键方向默认左手翻转网络时间同步立即进入待机浅睡"
    "烧录清除已安装空槽当前使用正在加载确认取消确定重新检测";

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

bool IsZeroWidthFormat(uint32_t cp) {
    return cp == 0x00ADu || cp == 0xFEFFu ||
           (cp >= 0x200Bu && cp <= 0x200Fu) ||
           (cp >= 0x202Au && cp <= 0x202Eu) ||
           (cp >= 0x2060u && cp <= 0x206Fu) ||
           (cp >= 0xFE00u && cp <= 0xFE0Fu);
}

uint16_t FallbackSpaceAdvance(uint32_t cp, uint16_t size) {
    if (cp == 0x2003u || cp == 0x3000u) {
        return size;
    }
    if (cp == 0x2000u || cp == 0x2001u || cp == 0x2002u) {
        return std::max<uint16_t>(1u, size / 2u);
    }
    if (cp == ' ' || cp == '\t' || cp == 0x00A0u || cp == 0x2028u || cp == 0x2029u ||
        cp == 0x202Fu || cp == 0x205Fu || (cp >= 0x2004u && cp <= 0x200Au)) {
        return std::max<uint16_t>(1u, size / 3u);
    }
    return 0u;
}

void EmboldenA8(uint8_t *pixels, uint16_t width, uint16_t height, uint32_t stride, uint8_t expand_px) {
    for (uint16_t y = 0u; y < height; ++y) {
        auto *row = pixels + static_cast<size_t>(y) * stride;
        for (uint32_t x = static_cast<uint32_t>(width) + expand_px; x-- > 0u;) {
            for (uint32_t off = 1u; off <= expand_px && off <= x; ++off) {
                if (row[x - off] > row[x]) {
                    row[x] = row[x - off];
                }
            }
        }
    }
}

struct ScratchSlot {
    TaskHandle_t owner = nullptr;
    uint8_t     *buf = nullptr;
    uint32_t     lru = 0u;
};

struct EfntFaceWrap {
    minimal_font_pal_t *parent = nullptr;
    uint16_t            size = 25u;
    uint16_t            bpp = 2u;
    uint8_t             embolden = 0u;
    rd_face_t           face{};
};

struct FtFaceSlot {
    bool                in_use = false;
    bool                is_rom = false;
    uint16_t            size_px = 0u;
    uint32_t            lru_tick = 0u;
    std::string         path;
    FT_Face             ft_face = nullptr;
    std::atomic<bool>   io_failed{false};
    minimal_font_pal_t *parent = nullptr;
    rd_face_t           face{};
};

struct MmapInitJob {
    SemaphoreHandle_t done = nullptr;
    int               err = FONT_LOADER_ERR_IO;
};

void FlashFontMmapTask(void *arg) {
    auto *job = static_cast<MmapInitJob *>(arg);
    if (!font_loader_is_ready()) {
        job->err = font_loader_init_flash(nullptr);
    } else {
        job->err = FONT_LOADER_OK;
    }
    xSemaphoreGive(job->done);
    vTaskDelete(nullptr);
}

bool EnsureFlashFontReady() {
    if (font_loader_is_ready()) {
        return true;
    }
    const void *sp = reinterpret_cast<const void *>(esp_cpu_get_sp());
    if (esp_ptr_in_dram(sp)) {
        return font_loader_init_flash(nullptr) == FONT_LOADER_OK;
    }
    MmapInitJob job{};
    job.done = xSemaphoreCreateBinary();
    if (job.done == nullptr) {
        return false;
    }
    if (FirmwareCreateTask(FlashFontMmapTask, "min_fp_mmap", 4096, &job,
                           tskIDLE_PRIORITY + 5, nullptr, tskNO_AFFINITY, 0) == pdPASS) {
        (void)xSemaphoreTake(job.done, pdMS_TO_TICKS(10000));
    }
    vSemaphoreDelete(job.done);
    return job.err == FONT_LOADER_OK;
}

}  // namespace

struct minimal_font_pal_s {
    std::mutex        lock;
    std::mutex        ft_lock;
    FT_Library        ft_lib = nullptr;
    uint32_t          tick = 0u;
    std::atomic<bool> sd_suspended{false};
    std::string       book_font_file;

    EfntFaceWrap      ui_small{};
    EfntFaceWrap      ui_normal{};
    EfntFaceWrap      ui_bold{};

    FtFaceSlot        ft_slots[kMaxFtSlots]{};
    ScratchSlot       scratch[kScratchTaskSlots]{};
    uint32_t          scratch_tick = 0u;
};

namespace {

uint8_t *AcquireTaskScratch(minimal_font_pal_t *p) {
    const TaskHandle_t self = xTaskGetCurrentTaskHandle();
    std::lock_guard<std::mutex> guard(p->lock);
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
        auto *buf = static_cast<uint8_t *>(
            heap_caps_malloc(kGlyphScratchBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (buf == nullptr) {
            buf = static_cast<uint8_t *>(heap_caps_malloc(kGlyphScratchBytes, MALLOC_CAP_8BIT));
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

/* -------------------------------------------------------------------------
 * Flash EFNT rd_face_t implementation (zero LVGL)
 * ------------------------------------------------------------------------- */
bool LookupEfntGlyph(const EfntFaceWrap *w, uint32_t cp, GlyphInfo *out_g) {
    if (font_loader_is_ready() && get_glyph(cp, w->size, w->bpp, out_g)) {
        return true;
    }
    if (w->bpp != 2u && font_loader_is_ready() && get_glyph(cp, w->size, 2u, out_g)) {
        return true;
    }
    return false;
}

int16_t EfntMeasureAdvance(void *raw_ctx, uint32_t codepoint) {
    auto *w = static_cast<EfntFaceWrap *>(raw_ctx);
    if (w == nullptr) {
        return 14;
    }
    if (IsZeroWidthFormat(codepoint)) {
        return 0;
    }
    if (codepoint == '\t' || codepoint == 0x2028u || codepoint == 0x2029u) {
        codepoint = ' ';
    } else if (codepoint == 0x2011u) {
        codepoint = '-';
    }
    GlyphInfo g{};
    if (LookupEfntGlyph(w, codepoint, &g)) {
        if (g.advance > 0u) {
            return static_cast<int16_t>(g.advance);
        }
        if (codepoint == ' ') {
            return static_cast<int16_t>(std::max<uint16_t>(1u, w->size / 3u));
        }
    }
    const uint16_t sp = FallbackSpaceAdvance(codepoint, w->size);
    if (sp > 0u) {
        return static_cast<int16_t>(sp);
    }
    return static_cast<int16_t>((codepoint < 0x80u)
                                ? std::max<int>(6, w->size / 2)
                                : static_cast<int>(w->face.em_width));
}

bool EfntGetGlyph(void *raw_ctx, uint32_t codepoint, rd_glyph_t *out) {
    if (out == nullptr) {
        return false;
    }
    std::memset(out, 0, sizeof(*out));
    auto *w = static_cast<EfntFaceWrap *>(raw_ctx);
    if (w == nullptr || w->parent == nullptr) {
        return false;
    }
    if (IsZeroWidthFormat(codepoint)) {
        out->is_a8 = 1u;
        return true;
    }
    if (codepoint == '\t' || codepoint == 0x2028u || codepoint == 0x2029u) {
        codepoint = ' ';
    } else if (codepoint == 0x2011u) {
        codepoint = '-';
    }

    GlyphInfo g{};
    if (!LookupEfntGlyph(w, codepoint, &g)) {
        const uint16_t sp = FallbackSpaceAdvance(codepoint, w->size);
        if (sp > 0u) {
            out->advance = static_cast<int16_t>(sp);
            out->is_a8   = 1u;
            return true;
        }
        return false;
    }

    out->advance = static_cast<int16_t>(g.advance ? g.advance : (w->size / 3u));
    if (g.width == 0u || g.height == 0u || g.bitmap == nullptr) {
        out->is_a8 = 1u;
        return true;
    }
    const uint16_t out_w = static_cast<uint16_t>(g.width + w->embolden);
    if (out_w > kGlyphScratchDim || g.height > kGlyphScratchDim) {
        return false;
    }
    uint8_t *scratch = AcquireTaskScratch(w->parent);
    if (scratch == nullptr) {
        return false;
    }
    const size_t bytes = static_cast<size_t>(out_w) * static_cast<size_t>(g.height);
    std::memset(scratch, 0, bytes);
    FontBitmapExpandUnpackToA8(g.bitmap, static_cast<uint8_t>(w->bpp), g.width, g.height, scratch, out_w);
    if (w->embolden > 0u) {
        EmboldenA8(scratch, g.width, g.height, out_w, w->embolden);
    }

    out->bitmap    = scratch;
    out->width     = out_w;
    out->height    = g.height;
    out->stride    = out_w;
    out->bearing_x = g.x_offset;
    out->bearing_y = static_cast<int16_t>(static_cast<int32_t>(g.height) + static_cast<int32_t>(g.y_offset));
    out->is_a8     = 1u;
    return true;
}

void InitEfntWrap(EfntFaceWrap *w, minimal_font_pal_t *parent,
                  uint16_t size, uint16_t bpp, uint8_t embolden, uint8_t real_styles) {
    w->parent   = parent;
    w->size     = size;
    w->bpp      = bpp;
    w->embolden = embolden;

    int16_t max_asc = 0;
    int16_t max_desc = 0;
    const uint32_t probes[] = {0x0048u, 0x0067u, 0x4F60u, 0x56FDu, 0x0041u, 0x0079u};
    for (uint32_t cp : probes) {
        GlyphInfo g{};
        if (!LookupEfntGlyph(w, cp, &g) || g.height == 0u) {
            continue;
        }
        const int16_t top = static_cast<int16_t>(g.y_offset + g.height);
        const int16_t bot = g.y_offset;
        if (top > max_asc) max_asc = top;
        if (bot < max_desc) max_desc = bot;
    }
    const int16_t lh = (max_asc > 0) ? static_cast<int16_t>(max_asc - max_desc + 2)
                                     : static_cast<int16_t>(size + size / 5u);
    const int16_t asc = (max_asc > 0) ? static_cast<int16_t>(max_asc + 1)
                                      : static_cast<int16_t>(lh - size / 5u);

    int16_t em = static_cast<int16_t>(size);
    GlyphInfo cjk{};
    if (LookupEfntGlyph(w, 0x4E2Du, &cjk) && cjk.advance > 0u) {
        em = static_cast<int16_t>(cjk.advance);
    }

    w->face.size_px         = size;
    w->face.line_height     = lh;
    w->face.ascent          = asc;
    w->face.em_width        = em;
    w->face.real_styles     = real_styles;
    w->face.measure_advance = EfntMeasureAdvance;
    w->face.get_glyph       = EfntGetGlyph;
    w->face.prewarm         = nullptr;
    w->face.ctx             = w;
}

/* -------------------------------------------------------------------------
 * FreeType Vector rd_face_t (ROM @rom.ttf + SD .ttf/.otf, zero LVGL)
 * ------------------------------------------------------------------------- */
int16_t FtMeasureAdvance(void *raw_ctx, uint32_t codepoint) {
    auto *sl = static_cast<FtFaceSlot *>(raw_ctx);
    if (sl == nullptr || sl->parent == nullptr) {
        return 14;
    }
    if (IsZeroWidthFormat(codepoint)) {
        return 0;
    }
    std::lock_guard<std::mutex> guard(sl->parent->ft_lock);
    if (!sl->in_use || sl->ft_face == nullptr) {
        return EfntMeasureAdvance(&sl->parent->ui_normal, codepoint);
    }
    if (!sl->is_rom && sl->parent->sd_suspended.load(std::memory_order_acquire)) {
        return EfntMeasureAdvance(&sl->parent->ui_normal, codepoint);
    }
    TtfFaceGlyphReadScope scope(sl->ft_face);
    if (FT_Load_Char(sl->ft_face, codepoint, FT_LOAD_DEFAULT) == 0 &&
        sl->ft_face->glyph != nullptr) {
        const int adv = static_cast<int>((sl->ft_face->glyph->advance.x + 32) >> 6);
        if (adv > 0) {
            return static_cast<int16_t>(adv);
        }
    }
    const uint16_t sp = FallbackSpaceAdvance(codepoint, sl->size_px);
    if (sp > 0u) {
        return static_cast<int16_t>(sp);
    }
    return EfntMeasureAdvance(&sl->parent->ui_normal, codepoint);
}

bool FtGetGlyph(void *raw_ctx, uint32_t codepoint, rd_glyph_t *out) {
    if (out == nullptr) {
        return false;
    }
    std::memset(out, 0, sizeof(*out));
    auto *sl = static_cast<FtFaceSlot *>(raw_ctx);
    if (sl == nullptr || sl->parent == nullptr) {
        return false;
    }
    if (IsZeroWidthFormat(codepoint)) {
        out->is_a8 = 1u;
        return true;
    }

    std::lock_guard<std::mutex> guard(sl->parent->ft_lock);
    if (!sl->in_use || sl->ft_face == nullptr ||
        (!sl->is_rom && sl->parent->sd_suspended.load(std::memory_order_acquire))) {
        return EfntGetGlyph(&sl->parent->ui_normal, codepoint, out);
    }

    TtfFaceGlyphReadScope scope(sl->ft_face);
    if (FT_Load_Char(sl->ft_face, codepoint, FT_LOAD_RENDER) != 0 ||
        sl->ft_face->glyph == nullptr) {
        return EfntGetGlyph(&sl->parent->ui_normal, codepoint, out);
    }
    FT_GlyphSlot gs = sl->ft_face->glyph;
    const FT_Bitmap &bm = gs->bitmap;
    out->advance = static_cast<int16_t>((gs->advance.x + 32) >> 6);
    if (bm.width == 0u || bm.rows == 0u || bm.buffer == nullptr) {
        out->is_a8 = 1u;
        return true;
    }
    if (bm.width > kGlyphScratchDim || bm.rows > kGlyphScratchDim) {
        return false;
    }

    uint8_t *scratch = AcquireTaskScratch(sl->parent);
    if (scratch == nullptr) {
        return false;
    }
    const uint16_t w = static_cast<uint16_t>(bm.width);
    const uint16_t h = static_cast<uint16_t>(bm.rows);
    const int pitch = bm.pitch >= 0 ? bm.pitch : -bm.pitch;
    for (uint16_t y = 0u; y < h; ++y) {
        const uint8_t *srow = bm.buffer + static_cast<size_t>(y) * static_cast<size_t>(pitch);
        uint8_t *drow = scratch + static_cast<size_t>(y) * static_cast<size_t>(w);
        if (bm.pixel_mode == FT_PIXEL_MODE_MONO) {
            for (uint16_t x = 0u; x < w; ++x) {
                drow[x] = ((srow[x >> 3] & (0x80u >> (x & 7u))) != 0u) ? 255u : 0u;
            }
        } else {
            std::memcpy(drow, srow, w);
        }
    }

    out->bitmap    = scratch;
    out->width     = w;
    out->height    = h;
    out->stride    = w;
    out->bearing_x = static_cast<int16_t>(gs->bitmap_left);
    out->bearing_y = static_cast<int16_t>(gs->bitmap_top);
    out->is_a8     = 1u;
    return true;
}

void CloseFtSlotsLocked(minimal_font_pal_t *p, bool sd_only, bool rom_only) {
    for (size_t i = 0u; i < kMaxFtSlots; ++i) {
        auto &sl = p->ft_slots[i];
        if (!sl.in_use) {
            continue;
        }
        if (sd_only && sl.is_rom) {
            continue;
        }
        if (rom_only && !sl.is_rom) {
            continue;
        }
        if (sl.ft_face != nullptr) {
            FT_Done_Face(sl.ft_face);
            sl.ft_face = nullptr;
        }
        sl.in_use  = false;
        sl.is_rom  = false;
        sl.size_px = 0u;
        sl.path.clear();
    }
}

const rd_face_t *ResolveFtFace(minimal_font_pal_t *p, const char *path,
                               bool is_rom, uint16_t want_px) {
    if (p->ft_lib == nullptr) {
        return nullptr;
    }
    const uint16_t px = static_cast<uint16_t>(std::clamp<int>(want_px, 16, 72));
    std::lock_guard<std::mutex> guard(p->ft_lock);
    for (size_t i = 0u; i < kMaxFtSlots; ++i) {
        auto &sl = p->ft_slots[i];
        if (sl.in_use && sl.is_rom == is_rom && sl.size_px == px && sl.path == path) {
            sl.lru_tick = ++p->tick;
            return &sl.face;
        }
    }

    if (is_rom) {
        if (!RomFontSupported() || !RomFontQuery().installed || !RomFontEnsureMapped()) {
            return nullptr;
        }
    } else {
        if (p->sd_suspended.load(std::memory_order_acquire) || SdAccessIsQuiescing() ||
            SdAccessStatus().code != StorageErrorCode::None) {
            return nullptr;
        }
    }

    size_t victim = 0u;
    for (size_t i = 0u; i < kMaxFtSlots; ++i) {
        if (!p->ft_slots[i].in_use) {
            victim = i;
            break;
        }
        if (p->ft_slots[i].lru_tick < p->ft_slots[victim].lru_tick) {
            victim = i;
        }
    }
    auto &sl = p->ft_slots[victim];
    if (sl.in_use && sl.ft_face != nullptr) {
        FT_Done_Face(sl.ft_face);
        sl.ft_face = nullptr;
        sl.in_use  = false;
    }

    sl.io_failed.store(false, std::memory_order_relaxed);
    FT_Face face = nullptr;
    FT_Error fterr = 0;
    bool opened = false;
    if (is_rom) {
        opened = TtfOpenFace(p->ft_lib, kRomFontFile, &face, &sl.io_failed, &fterr, false);
    } else {
        SdAccessTransaction tx;
        if (tx && !SdAccessIsQuiescing()) {
            opened = TtfOpenFace(p->ft_lib, path, &face, &sl.io_failed, &fterr, /*transient=*/true);
        }
    }
    if (!opened || face == nullptr) {
        return nullptr;
    }
    if (FT_Set_Pixel_Sizes(face, 0, px) != 0) {
        FT_Done_Face(face);
        return nullptr;
    }

    sl.in_use   = true;
    sl.is_rom   = is_rom;
    sl.size_px  = px;
    sl.lru_tick = ++p->tick;
    sl.path     = path;
    sl.ft_face  = face;
    sl.parent   = p;

    const int asc = static_cast<int>(face->size->metrics.ascender >> 6);
    const int lh  = static_cast<int>(face->size->metrics.height >> 6);
    sl.face.size_px         = px;
    sl.face.line_height     = static_cast<int16_t>(lh > px ? lh : (px + px / 4u));
    sl.face.ascent          = static_cast<int16_t>(asc > 0 ? asc : (px * 4u / 5u));
    sl.face.em_width        = static_cast<int16_t>(px);
    sl.face.real_styles     = 0u;
    sl.face.measure_advance = FtMeasureAdvance;
    sl.face.get_glyph       = FtGetGlyph;
    sl.face.prewarm         = nullptr;
    sl.face.ctx             = &sl;
    return &sl.face;
}

const rd_face_t *ResolveUiFont(void *raw_ctx, const rd_text_style_t *style) {
    auto *p = static_cast<minimal_font_pal_t *>(raw_ctx);
    if (p == nullptr) {
        return nullptr;
    }
    const uint16_t want = (style != nullptr && style->size_px > 0u) ? style->size_px : 25u;
    const bool bold = (style != nullptr) && ((style->flags & RD_STYLE_BOLD) != 0u);
    if (want <= 26u) {
        return &p->ui_small.face;
    }
    if (bold) {
        return &p->ui_bold.face;
    }
    return &p->ui_normal.face;
}

const rd_face_t *ResolveBookFont(void *raw_ctx, const rd_text_style_t *style) {
    auto *p = static_cast<minimal_font_pal_t *>(raw_ctx);
    if (p == nullptr) {
        return nullptr;
    }
    const uint16_t want = (style != nullptr && style->size_px > 0u) ? style->size_px : 28u;

    std::string pref;
    {
        std::lock_guard<std::mutex> guard(p->lock);
        pref = p->book_font_file;
    }

    /* 1) 10 MiB ROM XIP vector font (@rom.ttf) when selected or installed by default */
    if (RomFontSupported()) {
        const RomFontInfo rom = RomFontQuery();
        if (rom.installed && (RomFontIsFile(pref.c_str()) || pref.empty())) {
            if (const rd_face_t *f = ResolveFtFace(p, kRomFontFile, true, want)) {
                return f;
            }
        }
    }

    /* 2) SD .ttf/.otf font */
    if (!pref.empty() && !RomFontIsFile(pref.c_str()) && HasVectorExt(pref.c_str()) &&
        !p->sd_suspended.load(std::memory_order_acquire)) {
        char full[SD_FILE_PATH_CAPACITY]{};
        std::snprintf(full, sizeof(full), "%s/%s", SD_PATH_FONT_SRC, pref.c_str());
        if (const rd_face_t *f = ResolveFtFace(p, full, false, want)) {
            return f;
        }
    }
    (void)HasEfExt;

    /* 3) Flash EFNT font_data fallback (25px / 30px) */
    if (want <= 26u) {
        return &p->ui_small.face;
    }
    if (style != nullptr && (style->flags & RD_STYLE_BOLD) != 0u) {
        return &p->ui_bold.face;
    }
    return &p->ui_normal.face;
}

}  // namespace

ikb_err_t minimal_font_pal_create(minimal_font_pal_t **out_fonts) {
    if (out_fonts == nullptr) {
        return IKB_ERR_INVALID_ARG;
    }
    *out_fonts = nullptr;

    const bool fp_ready = EnsureFlashFontReady();
    if (RomFontSupported()) {
        (void)RomFontEnsureMapped();
    }

    void *raw = heap_caps_malloc(sizeof(minimal_font_pal_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (raw == nullptr) {
        raw = heap_caps_malloc(sizeof(minimal_font_pal_t), MALLOC_CAP_8BIT);
    }
    if (raw == nullptr) {
        return IKB_ERR_NOMEM;
    }
    auto *p = new (raw) minimal_font_pal_t();

    if (FT_Init_FreeType(&p->ft_lib) != 0) {
        p->ft_lib = nullptr;
        ESP_LOGW(kTag, "FreeType init failed; using Flash EFNT only");
    }

    InitEfntWrap(&p->ui_small,  p, 25u, 2u, 0u, 0u);
    InitEfntWrap(&p->ui_normal, p, 30u, 2u, 0u, 0u);
    InitEfntWrap(&p->ui_bold,   p, 30u, 2u, 1u, static_cast<uint8_t>(RD_STYLE_BOLD));

    ESP_LOGI(kTag, "minimal font PAL ready: flash_efnt=%d items=%lu freetype=%d rom=%d",
             fp_ready ? 1 : 0,
             static_cast<unsigned long>(font_loader_item_count()),
             p->ft_lib != nullptr ? 1 : 0,
             (RomFontSupported() && RomFontQuery().installed) ? 1 : 0);

    *out_fonts = p;
    return IKB_OK;
}

void minimal_font_pal_destroy(minimal_font_pal_t *fonts) {
    if (fonts == nullptr) {
        return;
    }
    {
        std::lock_guard<std::mutex> ft_guard(fonts->ft_lock);
        CloseFtSlotsLocked(fonts, false, false);
        if (fonts->ft_lib != nullptr) {
            FT_Done_FreeType(fonts->ft_lib);
            fonts->ft_lib = nullptr;
        }
    }
    {
        std::lock_guard<std::mutex> guard(fonts->lock);
        for (size_t i = 0u; i < kScratchTaskSlots; ++i) {
            if (fonts->scratch[i].buf != nullptr) {
                heap_caps_free(fonts->scratch[i].buf);
                fonts->scratch[i].buf = nullptr;
            }
            fonts->scratch[i].owner = nullptr;
        }
    }
    fonts->~minimal_font_pal_s();
    heap_caps_free(fonts);
}

void minimal_font_pal_bind(minimal_font_pal_t *fonts, ibr_pal_t *inout_pal) {
    if (fonts == nullptr || inout_pal == nullptr) {
        return;
    }
    inout_pal->ui_font.resolve   = ResolveUiFont;
    inout_pal->ui_font.ctx       = fonts;
    inout_pal->book_font.resolve = ResolveBookFont;
    inout_pal->book_font.ctx     = fonts;
}

void minimal_font_pal_set_book_font(minimal_font_pal_t *fonts, const char *filename) {
    if (fonts == nullptr) {
        return;
    }
    {
        std::lock_guard<std::mutex> guard(fonts->lock);
        fonts->book_font_file = (filename != nullptr) ? filename : "";
    }
    if (filename != nullptr && RomFontIsFile(filename) && RomFontSupported()) {
        (void)RomFontEnsureMapped();
    }
}

void minimal_font_pal_suspend_sd(minimal_font_pal_t *fonts) {
    if (fonts == nullptr) {
        return;
    }
    fonts->sd_suspended.store(true, std::memory_order_release);
    std::lock_guard<std::mutex> ft_guard(fonts->ft_lock);
    CloseFtSlotsLocked(fonts, /*sd_only=*/true, /*rom_only=*/false);
}

void minimal_font_pal_resume_sd(minimal_font_pal_t *fonts) {
    if (fonts == nullptr) {
        return;
    }
    fonts->sd_suspended.store(false, std::memory_order_release);
}

void minimal_font_pal_release_rom(minimal_font_pal_t *fonts) {
    if (fonts == nullptr) {
        return;
    }
    {
        std::lock_guard<std::mutex> ft_guard(fonts->ft_lock);
        CloseFtSlotsLocked(fonts, /*sd_only=*/false, /*rom_only=*/true);
    }
    RomFontReleaseCache();
}
