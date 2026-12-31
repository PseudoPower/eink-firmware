#include "weread_screen.h"
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <strings.h>
#include <unordered_map>
#include <utility>
#include <vector>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include "src/misc/cache/instance/lv_image_cache.h"
#include "src/misc/cache/instance/lv_image_header_cache.h"
#include "boards/common/storage/sd_access.h"
#include "business/reader/book_reader_prefs.h"
#include "business/reader/book_tap_zones.h"
#include "business/reader/page_text_raster.h"
#include "business/reader/reader_page_render.h"
#include "business/weread/weread_service.h"
#include "infra/diagnostics/firmware_memory.h"
#include "infra/storage/sd_paths.h"
#include "infra/tasks/task_create.h"
#include "sysmgmt/power/policy/power_policy.h"
#include "ui/apps/book/book_font_runtime.h"
#include "ui/apps/book/book_screen.h"
#include "ui/common/drawing/adapter/epd_refresh.h"
#include "ui/common/drawing/adapter/lv_adapter_display.h"
#include "ui/common/drawing/font/fontpack_lvgl.h"
#include "ui/common/drawing/font/rom_font.h"
#include "ui/common/drawing/rendering/epd_content_policy.h"
#include "ui/common/drawing/ui_profile.h"
#include "ui/common/drawing/ui_theme.h"
#include "ui/common/runtime/input/vk_key_handler.h"
#include "ui/common/runtime/lvgl/ui_dispatch.h"
#include "ui/common/runtime/page_lifecycle.h"
#include "ui/common/runtime/screen_common_nav.h"
#include "ui/common/widgets/screen_common.h"
#include "ui/common/widgets/screen_layout.h"
#include "ui/common/widgets/screen_options.h"

namespace {
using namespace WeRead;
using Publication = std::shared_ptr<const Result>;
constexpr const char* kPerfTag = "WeReadPerf";
constexpr int kWidth = kScreenListContentWidth;
constexpr int kButton = UiSy(42);
constexpr int kGap = UiSy(8);
constexpr int kTop = kButton + UiSy(48);
constexpr int kReaderFooterH = UiSy(38);
constexpr int kParaPresets[] = {0, 20, 36, 56};
constexpr size_t kFontPickerPageSize = 5;
constexpr size_t kSettingsFontPageSize = 10;
constexpr size_t kMaxCoverCache = 32;

UiPageLifecycle lifecycle;
lv_obj_t* body = nullptr;
lv_obj_t* reader_root = nullptr;
lv_obj_t* page_header = nullptr;
lv_obj_t* status_bar = nullptr;
lv_obj_t* status_overlay = nullptr;
lv_display_t* perf_display = nullptr;
int status_height = 0;
int height = 0;

struct ReaderCanvas {
    lv_obj_t* page_box = nullptr;
    lv_obj_t* text_image = nullptr;
    lv_obj_t* img_layer = nullptr;
    lv_obj_t* footer_bar = nullptr;
    lv_obj_t* footer_left = nullptr;
    lv_obj_t* footer_right = nullptr;
    lv_obj_t* footer_note = nullptr;
    lv_obj_t* notice_btn = nullptr;
    std::string left_text;
    std::string right_text;
    size_t note_count = 0;
    bool has_overlay = false;
    bool has_footer = false;
    bool has_images = false;
    int ml = 0, mt = 0, w = 0, h = 0;
} rcanvas;

struct TextRasterHolder {
    std::shared_ptr<RasterImage> raster;
};

struct RenderSignature {
    const lv_font_t* font = nullptr;
    const lv_font_t* layout_font = nullptr;
    int font_mode = 0;
    int width = 0;
    int height = 0;
    int line_height = 0;
    int line_gap = 0;
    int para_gap = 0;
    int indent_px = 0;
    int letter_gap = 0;
    int aa_strength = 1;
    bool justify = false;
    bool antialias = false;
    bool show_images = true;
    bool operator==(const RenderSignature& o) const {
        return font == o.font && layout_font == o.layout_font && font_mode == o.font_mode &&
               width == o.width && height == o.height && line_height == o.line_height &&
               line_gap == o.line_gap && para_gap == o.para_gap && indent_px == o.indent_px &&
               letter_gap == o.letter_gap && aa_strength == o.aa_strength && justify == o.justify &&
               antialias == o.antialias && show_images == o.show_images;
    }
    bool operator!=(const RenderSignature& o) const { return !(*this == o); }
};

struct RenderKey {
    uint64_t page_gen = 0;
    size_t page = 0;
    bool operator==(const RenderKey& o) const { return page_gen == o.page_gen && page == o.page; }
};

struct CachedPage {
    RenderKey key{};
    std::shared_ptr<RasterImage> raster;
    bool has_text = false;
    bool from_next_chapter = false;
    int64_t prewarm_us = 0;
    int64_t raster_us = 0;
};

struct PreparedNextChapter {
    uint64_t font_gen = 0;
    size_t chapter_index = SIZE_MAX;
    Publication pub;
    Pagination layout;
    std::shared_ptr<RasterImage> first_raster;
    bool first_has_text = false;
    int64_t paginate_us = 0;
    int64_t prewarm_us = 0;
    int64_t raster_us = 0;
};

struct PreRenderState {
    std::mutex mutex;
    std::vector<CachedPage> pages;
    std::unique_ptr<PreparedNextChapter> next_chapter;
    std::atomic<bool> running{false};
    std::atomic<bool> cancel{false};
    std::atomic<bool> reclaim_pending{false};
    std::atomic<bool> wake_queued{false};
    SemaphoreHandle_t idle_sem = nullptr;
    TaskHandle_t task = nullptr;
    RenderKey inflight_key{};
    bool inflight_next_chapter = false;
    int last_direction = 1;
    uint64_t page_gen = 1;
    uint64_t font_gen = 1;
    RenderSignature last_sig{};
    size_t failed_page = SIZE_MAX;
    uint64_t failed_gen = 0;
    size_t next_failed_index = SIZE_MAX;
    uint64_t next_failed_gen = 0;
} prerender;

struct TurnPerf {
    bool active = false;
    bool draw_done = false;
    bool flushed = false;
    bool in_render = false;
    bool cf_i1 = true;
    bool src_i1 = false;
    bool dark = false;
    int dir = 0;
    unsigned coalesced = 0;
    unsigned stripes = 0;
    size_t page = 0;
    size_t pages = 0;
    const char* source = "miss";
    int64_t t_turn_us = 0;
    int64_t t_draw_start_us = 0;
    int64_t t_draw_end_us = 0;
    int64_t t_render_start_us = 0;
    int64_t t_phase_us = 0;
    int64_t lvgl_us = 0;
    int64_t flush_us = 0;
    int64_t t_flush_us = 0;
    int64_t prewarm_us = 0;
    int64_t raster_us = 0;
    uint32_t seq_before = 0;
    uint32_t seq_target = 0;
} perf;

struct OpenPerf {
    bool active = false;
    bool draw_done = false;
    bool flushed = false;
    bool in_render = false;
    bool fast_open = false;
    bool from_catalog = false;
    bool cf_i1 = true;
    bool src_i1 = false;
    bool dark = false;
    unsigned stripes = 0;
    std::string book_id;
    int uid = -1;
    size_t page = 0;
    size_t pages = 0;
    std::string src;
    const char* cache_source = "miss";
    int64_t t_tap_us = 0;
    int64_t t_svc_start_us = 0;
    int64_t t_svc_pub_us = 0;
    int64_t t_ui_recv_us = 0;
    int64_t svc_init_us = 0;
    int64_t svc_mark_us = 0;
    int64_t svc_toc_us = 0;
    int64_t svc_read_us = 0;
    int64_t svc_img_us = 0;
    int64_t font_us = 0;
    int64_t adv_us = 0;
    int64_t layout_us = 0;
    int64_t t_draw_start_us = 0;
    int64_t t_draw_end_us = 0;
    int64_t t_render_start_us = 0;
    int64_t t_phase_us = 0;
    int64_t lvgl_us = 0;
    int64_t flush_us = 0;
    int64_t t_flush_us = 0;
    int64_t prewarm_us = 0;
    int64_t raster_us = 0;
    uint32_t seq_before = 0;
    uint32_t seq_target = 0;
} open_perf;

ScreenPaintCoalesce s_weread_paint;
ScreenUiCompletion s_prerender_wake;
ScreenUiCompletion s_service_wake;
std::atomic<bool> s_service_wake_queued{false};

enum class Entry { Resume, First, Last, Cloud };

struct FontChoice {
    std::string label;
    std::string file;
    int builtin_px = 0;  // 25 or 30 for built-in Flash fontpack; 0 for SD font
    bool vector = false; // true for .ttf/.otf, false for .ef
};

struct View {
    Action action = Action::Open;
    bool busy = false, dirty = true, confirm = false, in_catalog = false;
    bool catalog_scanned = false;
    uint32_t splash_defer_until_ms = 0;
    bool standby_paused = false, menu_open = false, font_picker = false;
    bool footnote_open = false, download_open = false, catalog_online = false;
    bool settings_open = false, settings_layout_dirty = false;
    int settings_subpage = 0;  // 0=主设置页, 1=九宫格触控分区, 2=字体选择
    int tap_pick_cell = -1;
    std::string settings_notice;
    bool resume_interrupted = false;
    Action resume_action = Action::Open;
    std::string message, shelf_status, account, name;
    std::shared_ptr<const Shelf> shelf;
    std::shared_ptr<const Catalog> catalog;
    Publication images;
    Publication chapter_images;
    Publication next;
    std::unordered_map<std::string, std::shared_ptr<const RasterImage>> cover_cache;
    int reader_flags = kPrefetch;
    bool preload_pending = false;
    uint32_t opened_at = 0;
    std::shared_ptr<const ChapterText> chapter;
    Pagination layout;
    Position position;
    std::vector<Position> positions;
    size_t latest = SIZE_MAX;
    uint32_t sequence = 0;
    bool resume_latest = false;
    bool cloud_open = false, cloud_checked = false;
    wr_progress_t cloud{};
    int32_t local_units = -1;
    int local_chapter_idx = 0;
    int local_chapter_progress = 0;
    int local_book_progress = -1;
    std::string local_summary;
    bool session_progress_dirty = false;
    bool applying_cloud = false, sync_conflict = false;
    bool sync_due = true, sync_online = false;
    uint32_t last_scan_ms = 0, poll_ms = 0;
    bool need_bg_cloud_check = false;
    bool auto_synced_banner = false;
    uint32_t last_active_ms = 0;
    int session_reading_sec = 0;
    uint32_t last_upload_ms = 0;
    int turns_since_upload = 0;
    bool library_open = false, confirm_remove = false, paused = false, retry = false;
    size_t library_page = 0, download_limit = 0;
    unsigned cache_mount = 0;
    uint64_t cache_bytes = 0, free_bytes = UINT64_MAX;
    std::vector<CachedBook> library;
    std::vector<int> stored_uids;
    bool epub_ready = false;
    std::string epub_path;
    size_t batch_cached = 0, offline_count = 0, wrt_count = 0;
    bool batch_wrt = false, health_ready = false;
    CacheHealth health;
    std::string restriction_note;
    size_t download_done = 0, download_total = 0;
    SaveTicket save;
    std::string catalog_status, source;
    Entry entry = Entry::Resume;
    size_t target = 0, current = 0, page = 0;
    bool save_failed = false;
    size_t book = 0, shelf_page = 0, catalog_page = 0;
    int font_mode = 0;  // 0 = auto/SD BookFont, 25 = built-in 25px, 30 = built-in 30px
    std::vector<FontChoice> font_choices;
    size_t font_page = 0;
    bool chrome_reading = false, chrome_menu = false, owns_book_font = false;

    size_t ResumeIndex() const {
        if (catalog && position.uid >= 0) {
            for (size_t i = 0; i < catalog->size(); ++i)
                if (catalog->at(i).uid == position.uid) return i;
        }
        return SIZE_MAX;
    }
    size_t Count() const {
        if (in_catalog) return catalog ? catalog->size() : 0;
        if (library_open) return library.size();
        return shelf ? shelf->size() : 0;
    }
    size_t& Page() { return in_catalog ? catalog_page : (library_open ? library_page : shelf_page); }
    size_t Rows() const { return in_catalog ? 10 : 5; }
    size_t Pages() const { return std::max<size_t>(1, (Count() + Rows() - 1) / Rows()); }
} view;

void Draw();
void Update();
void Turn(int step);
void ShowChapter(const Publication& result);
bool RelayoutChapter(Entry entry, bool remember, bool mark_dirty = false);
void StopPreRender(bool wait_for_exit);
void ClearPreRenderCache(bool drop_next_chapter);
void MaybeSchedulePreRender();
void FlushPerfLog();
void MaybeBeginCovers();
void ResortVisibleShelf(bool keep_current_book_selected = true);
void AccumulateReadingTime();
void MaybeAutoUploadProgress();

void KickDisplayRefresh() {
    if (auto* disp = lv_display_get_default()) {
        if (auto* refr = lv_display_get_refr_timer(disp)) lv_timer_ready(refr);
    }
}

void PaintCoalesced() {
    if (view.standby_paused || !view.dirty) return;
    Draw();
    KickDisplayRefresh();
}

void RequestDraw() {
    view.dirty = true;
    if (!view.standby_paused) {
        s_weread_paint.paint = PaintCoalesced;
        ScreenPaintCoalesceRequest(&s_weread_paint);
    }
}

void NotifyServiceReady() {
    if (!s_service_wake_queued.exchange(true, std::memory_order_acq_rel)) {
        s_service_wake.apply = [](ScreenUiCompletion*) {
            s_service_wake_queued.store(false, std::memory_order_release);
            if (body && lv_obj_is_valid(body) && !view.standby_paused) Update();
        };
        ScreenCompleteWork(&s_service_wake, false);
    }
}

void RecordOpenPerfFromResult(const Publication& result) {
    if (!result || !open_perf.active || open_perf.draw_done) return;
    open_perf.t_ui_recv_us = esp_timer_get_time();
    open_perf.t_svc_start_us = result->t_worker_start_us;
    open_perf.t_svc_pub_us = result->t_publish_us;
    open_perf.svc_init_us = result->svc_init_us;
    open_perf.svc_mark_us = result->svc_mark_us;
    open_perf.svc_toc_us = result->svc_toc_us;
    open_perf.svc_read_us = result->svc_read_us;
    open_perf.svc_img_us = result->svc_img_us;
    open_perf.fast_open = result->fast_opened;
    if (!result->perf_src.empty()) open_perf.src = result->perf_src;
}

void ClearReaderWidgets() {
    rcanvas = {};
    if (reader_root && lv_obj_is_valid(reader_root)) lv_obj_clean(reader_root);
}

void EnsureReaderFont() {
    BookReaderPrefsEnsureLoaded();
    if (view.font_mode == 0) {
        EnsureBookFont();
        view.owns_book_font = true;
    }
}

void DropReaderFont(bool cancel_prepared = true) {
    StopPreRender(true);
    ClearPreRenderCache(true);
    if (view.owns_book_font) {
        ReleaseBookFont(cancel_prepared);
        view.owns_book_font = false;
    }
}

const lv_font_t* ActiveReaderFont() {
    if (view.font_mode == 25) {
        const auto* small = fontpack_lv_font_get(25, 2);
        return small ? small : UiFont();
    }
    if (view.font_mode == 30) return UiFont();
    const auto* font = BookFont();
    return font ? font : UiFont();
}

const lv_font_t* ActiveLayoutFont() {
    if (view.font_mode != 0) return ActiveReaderFont();
    const auto* font = BookLayoutFont();
    return font ? font : ActiveReaderFont();
}

bool UsingSdFont() {
    return view.font_mode == 0 && BookFont() != UiFont();
}

bool UsingTtfFont() {
    return UsingSdFont() && BookReaderPrefsFontSize() > 0;
}

std::string CurrentFontSummary() {
    if (view.font_mode == 25) return "内置 25px";
    if (view.font_mode == 30 || !UsingSdFont()) return "内置 30px";
    const char* cur = BookReaderPrefsFontFile();
    if (RomFontIsFile(cur)) {
        const auto rom = RomFontQuery();
        return (rom.installed ? rom.display_name : std::string("ROM字体")) + " (ROM)";
    }
    std::string name = cur;
    if (const auto dot = name.rfind('.'); dot != std::string::npos) name.resize(dot);
    if (UsingTtfFont()) name += " " + std::to_string(BookReaderPrefsFontSize());
    return name;
}

std::string FormatBytes(uint64_t bytes) {
    char buf[32];
    if (bytes >= 1024ULL * 1024 * 1024) {
        std::snprintf(buf, sizeof(buf), "%.1f GB", double(bytes) / (1024.0 * 1024 * 1024));
    } else if (bytes >= 1024 * 1024) {
        std::snprintf(buf, sizeof(buf), "%.1f MB", double(bytes) / (1024.0 * 1024.0));
    } else if (bytes >= 1024) {
        std::snprintf(buf, sizeof(buf), "%u KB", unsigned((bytes + 512) / 1024));
    } else {
        std::snprintf(buf, sizeof(buf), "%u B", unsigned(bytes));
    }
    return buf;
}

int ActiveParaGap(int /*line_height*/) {
    const int custom = BookReaderPrefsTextValue(BookTextOption::ParaGap);
    if (custom >= 0) return custom;
    return kParaPresets[std::clamp(BookReaderPrefsParaGapPreset(), 0, 3)];
}

void ScanFontChoices() {
    view.font_choices.clear();
    view.font_choices.push_back({"内置字体 · 小 (25px)", "", 25, false});
    view.font_choices.push_back({"内置字体 · 标准 (30px)", "", 30, false});
    const auto rom = RomFontQuery();
    if (rom.installed) {
        view.font_choices.push_back({rom.display_name + "  (ROM)", kRomFontFile, 0, true});
    }
    SdAccessTransaction access;
    if (!access || SdAccessIsQuiescing()) return;

    auto collect = [&](const char* dir_path, bool vector) {
        std::unique_ptr<DIR, decltype(&closedir)> dir(opendir(dir_path), closedir);
        if (!dir) return;
        std::vector<std::string> names;
        while (!SdAccessIsQuiescing() && names.size() < 24) {
            auto* de = readdir(dir.get());
            if (!de) break;
            if (de->d_name[0] == '.') continue;
            const char* ext = std::strrchr(de->d_name, '.');
            if (!ext) continue;
            const bool match = vector ? (strcasecmp(ext, ".ttf") == 0 || strcasecmp(ext, ".otf") == 0)
                                      : (strcasecmp(ext, ".ef") == 0);
            if (match && SdIsValidFileName(de->d_name)) names.emplace_back(de->d_name);
        }
        std::sort(names.begin(), names.end());
        for (const auto& name : names) {
            std::string label = name;
            if (const auto dot = label.rfind('.'); dot != std::string::npos) label.resize(dot);
            label += vector ? "  (TTF)" : "  (EF)";
            view.font_choices.push_back({std::move(label), name, 0, vector});
        }
    };
    collect(SD_PATH_FONT_SRC, true);
    collect(SD_PATH_FONTS, false);
}

void SetChrome(bool reading, bool menu) {
    const bool closing_menu = view.chrome_reading && view.chrome_menu && reading && !menu;
    view.chrome_reading = reading;
    view.chrome_menu = reading && menu;
    BookReaderPrefsSyncGlyphAa(reading ? 1 : 0);

    if (body && lv_obj_is_valid(body)) {
        if (reading) lv_obj_add_flag(body, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_clear_flag(body, LV_OBJ_FLAG_HIDDEN);
    }
    if (page_header && lv_obj_is_valid(page_header)) {
        if (reading) lv_obj_add_flag(page_header, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_clear_flag(page_header, LV_OBJ_FLAG_HIDDEN);
    }
    if (reader_root && lv_obj_is_valid(reader_root)) {
        if (reading) {
            lv_obj_clear_flag(reader_root, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(reader_root, LV_OBJ_FLAG_HIDDEN);
            ClearReaderWidgets();
        }
    }
    const bool show_status = !reading || menu;
    if (status_bar && lv_obj_is_valid(status_bar)) {
        if (show_status) {
            lv_obj_set_style_bg_color(status_bar, UiColorBackground(), 0);
            lv_obj_set_style_bg_opa(status_bar, LV_OPA_COVER, 0);
            lv_obj_clear_flag(status_bar, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(status_bar, LV_OBJ_FLAG_HIDDEN);
            lv_obj_set_style_bg_opa(status_bar, LV_OPA_TRANSP, 0);
        }
    }
    if (status_overlay && lv_obj_is_valid(status_overlay)) {
        if (show_status) {
            lv_obj_set_style_bg_opa(status_overlay, LV_OPA_TRANSP, 0);
            lv_obj_clear_flag(status_overlay, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(status_overlay, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (closing_menu) {
        EpdRequestContentChange();
        EpdRequestBlackEqualization();
    }
}

bool DownloadAction(Action action) {
    return action == Action::CacheChapters || action == Action::BuildEpub || action == Action::ExportEpub ||
           action == Action::Inspect || action == Action::Remove;
}

bool IngestCovers(const Publication& result) {
    if (!result || result->covers.empty()) return false;
    bool changed = false;
    for (const auto& pic : result->covers) {
        if (pic.cover_key.empty() || !pic.image || pic.image->empty()) continue;
        auto it = view.cover_cache.find(pic.cover_key);
        if (it == view.cover_cache.end()) {
            view.cover_cache.emplace(pic.cover_key, pic.image);
            changed = true;
        } else if (it->second != pic.image) {
            it->second = pic.image;
            changed = true;
        }
    }
    if (view.cover_cache.size() > kMaxCoverCache) {
        const size_t first = view.shelf_page * view.Rows();
        const size_t end = view.shelf ? std::min(view.shelf->size(), first + view.Rows()) : 0;
        for (auto it = view.cover_cache.begin();
             it != view.cover_cache.end() && view.cover_cache.size() > kMaxCoverCache;) {
            bool on_page = false;
            if (view.shelf) {
                for (size_t i = first; i < end; ++i) {
                    if (view.shelf->at(i).cover_key == it->first) {
                        on_page = true;
                        break;
                    }
                }
            }
            if (!on_page) it = view.cover_cache.erase(it);
            else ++it;
        }
    }
    return changed;
}

bool CurrentShelfPageNeedsCovers() {
    if (!view.shelf || view.shelf->empty() || view.in_catalog || view.library_open || view.chapter) return false;
    const size_t first = view.shelf_page * view.Rows();
    const size_t end = std::min(view.shelf->size(), first + view.Rows());
    for (size_t i = first; i < end; ++i) {
        const auto& key = view.shelf->at(i).cover_key;
        if (!key.empty() && view.cover_cache.find(key) == view.cover_cache.end()) return true;
    }
    return false;
}

void RecomputeLatest() {
    view.latest = SIZE_MAX;
    view.sequence = 0;
    int64_t best_ts = 0;
    uint32_t best_seq = 0;
    const size_t n = view.shelf ? view.shelf->size() : view.positions.size();
    for (size_t i = 0; i < n; ++i) {
        const bool has_local = (i < view.positions.size() && view.positions[i].uid >= 0);
        const uint32_t seq = has_local ? view.positions[i].sequence : 0;
        if (seq > view.sequence) view.sequence = seq;
        const int64_t local_ts = has_local ? NormalizeTimestampSec(view.positions[i].updated) : 0;
        const int64_t cloud_ts = (view.shelf && i < view.shelf->size())
                                     ? NormalizeTimestampSec(view.shelf->at(i).cloud_updated)
                                     : 0;
        const bool has_cloud = (view.shelf && i < view.shelf->size() &&
                                (view.shelf->at(i).cloud_uid > 0 || cloud_ts > 0));
        if (!has_local && !has_cloud) continue;
        const int64_t ts = std::max(local_ts, cloud_ts);
        if (view.latest == SIZE_MAX ||
            ts > best_ts ||
            (ts == best_ts && seq > best_seq)) {
            view.latest = i;
            best_ts = ts;
            best_seq = seq;
        }
    }
}

void ResortVisibleShelf(bool keep_current_book_selected) {
    if (!view.shelf || view.shelf->empty()) return;
    std::string cur_id;
    int cur_ver = 0;
    const bool had_book = keep_current_book_selected && view.book < view.shelf->size();
    if (had_book) {
        cur_id = view.shelf->at(view.book).id;
        cur_ver = view.shelf->at(view.book).version;
    }
    auto sorted = std::make_shared<Shelf>(*view.shelf);
    if (view.positions.size() != sorted->size()) view.positions.resize(sorted->size());
    if ((view.reader_flags & kSortDefault) != 0) {
        SortShelfByDefaultOrder(*sorted, view.positions);
    } else {
        SortShelfByRecency(*sorted, view.positions);
    }
    view.shelf = std::move(sorted);
    if (had_book) {
        for (size_t i = 0; i < view.shelf->size(); ++i) {
            if (view.shelf->at(i).id == cur_id && view.shelf->at(i).version == cur_ver) {
                view.book = i;
                break;
            }
        }
    }
    RecomputeLatest();
}

void UpdateBookCloudState(const std::string& book_id, int book_version, const wr_progress_t& cloud) {
    if (book_id.empty() || !view.shelf) return;
    for (size_t i = 0; i < view.shelf->size(); ++i) {
        const auto& b = view.shelf->at(i);
        if (b.id != book_id || b.version != book_version) continue;
        if (cloud.present) {
            auto updated_shelf = std::make_shared<Shelf>(*view.shelf);
            auto& dst = updated_shelf->at(i);
            dst.cloud_uid = cloud.chapter_uid;
            dst.cloud_index = cloud.chapter_idx;
            dst.cloud_offset = cloud.chapter_offset;
            const int64_t ts = NormalizeTimestampSec(cloud.updated);
            if (ts > NormalizeTimestampSec(dst.cloud_updated)) dst.cloud_updated = ts;
            if (cloud.percent >= 0) dst.progress = cloud.percent;
            view.shelf = std::move(updated_shelf);
        }
        if (i == view.book && (view.in_catalog || view.chapter)) {
            view.cloud = cloud;
            view.cloud_checked = true;
        }
        break;
    }
}

std::string TrimUtf8Summary(const std::string& text, size_t offset, size_t max_bytes = 60) {
    if (offset >= text.size()) return {};
    std::string out;
    out.reserve(max_bytes);
    size_t i = offset;
    while (i < text.size() && out.size() < max_bytes) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        if (c == '\r' || c == '\n' || c == '\t') {
            if (!out.empty() && out.back() != ' ') out.push_back(' ');
            ++i;
            continue;
        }
        if (c < 0x20) {
            ++i;
            continue;
        }
        size_t seq = 1;
        if ((c & 0x80) == 0) seq = 1;
        else if ((c & 0xe0) == 0xc0) seq = 2;
        else if ((c & 0xf0) == 0xe0) seq = 3;
        else if ((c & 0xf8) == 0xf0) seq = 4;
        else { ++i; continue; }
        if (i + seq > text.size() || out.size() + seq > max_bytes) break;
        out.append(text, i, seq);
        i += seq;
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

void AccumulateReadingTime() {
    const uint32_t now = lv_tick_get();
    if (view.last_active_ms != 0) {
        const uint32_t elapsed_sec = lv_tick_elaps(view.last_active_ms) / 1000u;
        if (elapsed_sec > 0) {
            const int add = static_cast<int>(std::min<uint32_t>(elapsed_sec, 120u));
            view.session_reading_sec = std::min(600, view.session_reading_sec + add);
        }
    }
    view.last_active_ms = now;
}

void MaybeAutoUploadProgress() {
    if (view.session_progress_dirty && !(view.reader_flags & kNoAutoUpload)) view.sync_due = true;
}

void PollSync() {
    if (!view.shelf || view.account.empty() || (view.reader_flags & kNoAutoUpload) ||
        (view.poll_ms && lv_tick_elaps(view.poll_ms) < 1000u)) return;
    view.poll_ms = lv_tick_get();
    const bool online = ProgressOnline();
    if (online && !view.sync_online) view.sync_due = true;
    view.sync_online = online;
    if (!online || view.save || view.busy || view.cloud_open || view.confirm ||
        (!view.sync_due && lv_tick_elaps(view.last_scan_ms) < 60000u)) return;
    if (DrainProgressAsync(view.account, view.shelf)) {
        view.sync_due = false;
        view.last_scan_ms = lv_tick_get();
        view.turns_since_upload = 0;
        view.last_upload_ms = view.last_scan_ms;
    }
}

void Begin(Action action) {
    Request req;
    req.action = action;
    if (action == Action::Logout) CancelUploads();
    if (action == Action::Open || action == Action::Login || action == Action::Refresh) {
        req.first = view.shelf_page * view.Rows();
        req.count = view.Rows();
    }
    if (action == Action::Progress || action == Action::Handoff) {
        req.account = view.account;
        req.book = view.shelf->at(view.book);
        req.first = view.book;
        req.expected = view.cloud;
        req.local = view.position;
        req.units = view.local_units;
        if (action == Action::Handoff) {
            req.chapter_idx = view.local_chapter_idx;
            req.chapter_progress = view.local_chapter_progress;
            req.book_progress = view.local_book_progress;
            req.reading_time = view.session_reading_sec;
            req.summary = view.local_summary;
        }
    }
    if (action == Action::Catalog || action == Action::Covers || action == Action::Library || DownloadAction(action))
        req.account = view.account;
    if (action == Action::Catalog || DownloadAction(action)) req.book = view.shelf->at(view.book);
    if (DownloadAction(action)) {
        req.catalog = view.catalog;
        req.mount = view.cache_mount;
        view.download_done = view.download_total = 0;
    }
    if (action == Action::Library) req.shelf = view.shelf;
    if (action == Action::Catalog) {
        req.local_only = view.library_open;
        req.fast_open = view.resume_latest && !view.library_open;
        req.reader_flags = view.reader_flags;
        BookReaderPrefsEnsureLoaded();
        req.show_images = BookReaderPrefsInlineImages() != 0;
        if (open_perf.active && !open_perf.draw_done) req.t_submit_us = open_perf.t_tap_us;
    }
    const bool defer_splash = (action == Action::Catalog && req.fast_open);
    if (action == Action::Covers) {
        if (!view.shelf || view.shelf->empty() || view.in_catalog || view.library_open || view.busy || view.chapter) return;
        req.shelf = view.shelf;
        req.first = view.shelf_page * view.Rows();
        req.count = view.Rows();
    } else {
        view.message = action == Action::Login ? "正在获取二维码" :
                       action == Action::Logout ? "正在退出登录" :
                       action == Action::Catalog ? "正在读取目录" :
                       action == Action::Progress ? "正在核对云端进度" :
                       action == Action::Handoff ? "正在上传进度到云端" :
                       action == Action::Remove ? "正在清除本书缓存" :
                       action == Action::Inspect || action == Action::Library ? "正在统计缓存" :
                       action == Action::CacheChapters ? "准备批量缓存" :
                       action == Action::BuildEpub ? "准备生成完整 EPUB" :
                       action == Action::ExportEpub ? "正在导出到本机书库" : "正在读取书架";
        if (defer_splash) {
            view.splash_defer_until_ms = lv_tick_get() + 300u;
        } else {
            view.splash_defer_until_ms = 0;
            view.dirty = true;
        }
    }
    view.action = action;
    if (!DownloadAction(action) && action != Action::Covers) view.images.reset();
    const bool started = Start(std::move(req));
    view.busy = started && action != Action::Covers;
    if (!started && action != Action::Covers) {
        view.splash_defer_until_ms = 0;
        view.message = "任务繁忙，请重试";
        view.dirty = true;
    }
}

void MaybeBeginCovers() {
    if (CurrentShelfPageNeedsCovers() && !view.busy) Begin(Action::Covers);
}

void StartBatchCache(size_t count, bool wrt = false, bool repair = false) {
    if (!view.shelf || !view.catalog || view.catalog->empty() || view.busy) return;
    Request req;
    req.action = Action::CacheChapters;
    req.cache_wrt = view.batch_wrt = wrt;
    req.mount = view.cache_mount;
    req.repair = repair;
    req.local_only = wrt && !(repair ? ProgressOnline() : view.catalog_online);
    req.account = view.account;
    req.book = view.shelf->at(view.book);
    req.catalog = view.catalog;
    const size_t resume = view.ResumeIndex();
    req.first = (count > 0 && resume != SIZE_MAX) ? resume : 0;
    req.count = count;
    view.action = Action::CacheChapters;
    view.restriction_note.clear();
    view.paused = view.retry = false;
    view.download_limit = count;
    view.batch_cached = wrt ? view.wrt_count : view.offline_count;
    view.download_done = 0;
    view.download_total = count > 0 ? std::min(count, view.catalog->size()) : view.catalog->size();
    view.busy = Start(std::move(req));
    view.message = view.busy ? "正在准备缓存任务" : "任务繁忙，请重试";
    view.dirty = true;
}

void OpenDownloads() {
    view.download_open = true;
    view.health_ready = false;
    view.health = {};
    view.download_total = 0;
    view.confirm_remove = view.paused = view.retry = false;
    view.cache_bytes = 0;
    view.free_bytes = UINT64_MAX;
    Begin(Action::Inspect);
}

void StartBuildEpub() {
    if (!view.shelf || !view.catalog || view.catalog->empty() || view.busy) return;
    view.download_done = 0;
    view.download_total = view.catalog->size();
    Begin(Action::BuildEpub);
}

void Remember(bool preserve_anchor = false, bool mark_dirty = true) {
    if (!view.catalog || !view.shelf || view.current >= view.catalog->size() ||
        view.book >= view.shelf->size() || !view.layout.Pages()) return;
    const auto& ch = view.catalog->at(view.current);
    const int64_t prev_updated = view.position.updated;
    // Only an observed empty record or an aligned reading position is a safe
    // baseline. A query arriving after an offline turn must not rebase it.
    const bool trusted = view.cloud_checked && (!view.cloud.present || view.applying_cloud ||
        (view.cloud.chapter_uid == view.position.uid && view.local_units == view.cloud.chapter_offset));
    if (!preserve_anchor) {
        view.position = {ch.uid, view.layout.Start(view.page)};
        view.position.updated = prev_updated;
    }
    if (!ToClientOffset(view.chapter->text, view.position.offset, view.local_units)) view.local_units = -1;
    view.position.chapter = view.current + 1;
    view.position.chapters = view.catalog->size();
    view.position.page = view.page + 1;
    view.position.pages = view.layout.Pages();
    const bool resume_pending = !mark_dirty && !view.applying_cloud && view.session_progress_dirty;
    if (!resume_pending) view.position.sequence = ++view.sequence;
    if (mark_dirty || view.position.updated <= 0) {
        const time_t now = std::time(nullptr);
        if (now >= 1700000000) {
            view.position.updated = static_cast<int64_t>(now);
        } else if (mark_dirty) {
            int64_t max_ts = 0;
            for (const auto& b : *view.shelf) max_ts = std::max(max_ts, NormalizeTimestampSec(b.cloud_updated));
            for (const auto& p : view.positions) max_ts = std::max(max_ts, NormalizeTimestampSec(p.updated));
            if (max_ts > 0) view.position.updated = max_ts + 1;
        }
    }
    const size_t pages = view.layout.Pages();
    view.local_chapter_idx = ch.index > 0 ? ch.index : int(view.current + 1);
    view.local_chapter_progress = pages > 1 ? std::clamp(int((view.page * 100) / (pages - 1)), 0, 100) : 0;
    const size_t total_ch = view.catalog->size();
    if (total_ch > 0) {
        const double frac =
            (double(view.current) + (pages > 0 ? double(view.page + 1) / double(pages) : 0.0)) / double(total_ch);
        view.local_book_progress = std::clamp(int(frac * 100.0 + 0.5), 0, 100);
    } else {
        view.local_book_progress = -1;
    }
    view.local_summary = TrimUtf8Summary(view.chapter->text, view.position.offset);
    if (resume_pending) return;
    if (view.applying_cloud) {
        view.session_progress_dirty = view.sync_conflict = false;
        view.session_reading_sec = 0;
    }
    if (mark_dirty) view.session_progress_dirty = true;
    view.latest = view.book;
    if (view.book < view.positions.size()) view.positions[view.book] = view.position;
    const auto mode = view.applying_cloud ? SaveMode::AdoptCloud : !mark_dirty ? SaveMode::Resume :
                      (view.reader_flags & kNoAutoUpload) ? SaveMode::ManualOnly : SaveMode::Move;
    SyncRecord record{view.position, view.local_units, view.local_chapter_idx, view.local_chapter_progress,
                      view.local_book_progress, view.session_reading_sec, mode == SaveMode::Move};
    record.known = trusted || (!mark_dirty && view.cloud_checked && AtTarget(record, view.cloud));
    if (record.known) record.base = view.cloud;
    view.save = SavePosition(view.account, view.shelf->at(view.book), record, mode);
    view.save_failed = !view.save;
}

void ReadChapter(size_t index, Entry entry) {
    if (!view.catalog || index >= view.catalog->size() ||
        ((view.action == Action::Read || view.action == Action::Prefetch) && view.busy)) return;
    Request req;
    req.action = Action::Read;
    req.account = view.account;
    req.book = view.shelf->at(view.book);
    req.chapter = view.catalog->at(index);
    req.uid = req.chapter.uid;
    BookReaderPrefsEnsureLoaded();
    req.show_images = BookReaderPrefsInlineImages() != 0;
    if (!view.chapter && !open_perf.active) {
        open_perf = {};
        open_perf.active = true;
        open_perf.from_catalog = true;
        if (view.shelf && view.book < view.shelf->size()) open_perf.book_id = view.shelf->at(view.book).id;
        open_perf.uid = req.chapter.uid;
        open_perf.t_tap_us = esp_timer_get_time();
    }
    if (open_perf.active && !open_perf.draw_done) req.t_submit_us = open_perf.t_tap_us;
    view.target = index;
    view.cloud_open = false;
    view.entry = entry;
    view.menu_open = false;
    view.font_picker = false;
    view.footnote_open = false;
    view.download_open = false;
    if (view.chapter && index == view.current + 1) {
        if (view.next) {
            auto loaded = std::move(view.next);
            view.action = Action::Read;
            ShowChapter(loaded);
            return;
        }
        if (view.action == Action::Prefetch) {
            // Promote the in-flight load instead of cancelling and downloading twice.
            view.busy = view.dirty = true;
            view.message = "正在读取正文";
            return;
        }
    }
    const bool likely_local = !view.chapter && (view.epub_ready ||
        std::binary_search(view.stored_uids.begin(), view.stored_uids.end(), req.chapter.uid));
    view.next.reset();
    view.preload_pending = false;
    view.action = Action::Read;
    view.busy = Start(std::move(req));
    view.message = view.busy ? "正在读取正文" : "任务繁忙，请重试";
    if (view.busy && likely_local) {
        view.splash_defer_until_ms = lv_tick_get() + 300u;
    } else {
        view.splash_defer_until_ms = 0;
        view.dirty = true;
    }
}

void MaybePreload() {
    if (!view.preload_pending || view.busy || !view.chapter || view.menu_open || view.footnote_open ||
        lv_tick_elaps(view.opened_at) < 500) return;
    view.preload_pending = false;
    if (!(view.reader_flags & kPrefetch) || view.current + 1 >= view.catalog->size()) return;
    Request req;
    req.action = Action::Prefetch;
    req.account = view.account;
    req.book = view.shelf->at(view.book);
    req.chapter = view.catalog->at(view.current + 1);
    BookReaderPrefsEnsureLoaded();
    req.show_images = BookReaderPrefsInlineImages() != 0;
    const bool cached = view.epub_ready || !view.catalog_scanned ||
        std::binary_search(view.stored_uids.begin(), view.stored_uids.end(), req.chapter.uid);
    if (!cached && (req.chapter.paid || !view.catalog_online)) return;
    if (Start(std::move(req))) view.action = Action::Prefetch;
}

void DropPreload() {
    StopPreRender(false);
    {
        std::lock_guard<std::mutex> lock(prerender.mutex);
        prerender.next_chapter.reset();
        prerender.next_failed_index = SIZE_MAX;
    }
    if (view.action == Action::Prefetch) {
        Cancel();
        view.action = Action::Read;
    }
    view.next.reset();
    view.preload_pending = false;
}

int MeasureGlyph(uint32_t cp, const void* font) {
    return lv_font_get_glyph_width(static_cast<const lv_font_t*>(font), cp, 0);
}

LayoutConfig BuildLayoutConfig(const lv_font_t* font, int& ml, int& mr, int& mt, int& mb) {
    BookReaderPrefsEnsureLoaded();
    ml = BookReaderPrefsMarginLeft();
    mr = BookReaderPrefsMarginRight();
    mt = BookReaderPrefsMarginTop();
    mb = BookReaderPrefsMarginBottom();
    LayoutConfig cfg;
    cfg.width = std::max<int>(80, LV_HOR_RES - ml - mr);
    cfg.height = std::max<int>(80, LV_VER_RES - mt - mb - ((view.reader_flags & kFooter) ? kReaderFooterH : 0));
    cfg.line_height = std::max<int>(16, font->line_height);
    const int custom_line = BookReaderPrefsTextValue(BookTextOption::LineGap);
    cfg.line_gap = custom_line >= 0
                       ? custom_line
                       : (cfg.line_height * BookReaderPrefsLineSpacingPercent() + 50) / 100;
    cfg.para_gap = ActiveParaGap(cfg.line_height);
    const int indent_ch = BookReaderPrefsTextValue(BookTextOption::Indent);
    cfg.indent_px = indent_ch > 0 ? ParaIndentPadPx(font, indent_ch) : 0;
    cfg.letter_gap = BookReaderPrefsTextValue(BookTextOption::LetterGap);
    cfg.show_images = BookReaderPrefsInlineImages() != 0;
    return cfg;
}

RenderSignature BuildRenderSignature(const LayoutConfig& cfg, const lv_font_t* font, const lv_font_t* layout_font) {
    RenderSignature sig;
    sig.font = font;
    sig.layout_font = layout_font;
    sig.font_mode = view.font_mode;
    sig.width = cfg.width;
    sig.height = cfg.height;
    sig.line_height = cfg.line_height;
    sig.line_gap = cfg.line_gap;
    sig.para_gap = cfg.para_gap;
    sig.indent_px = cfg.indent_px;
    sig.letter_gap = cfg.letter_gap;
    sig.aa_strength = BookReaderPrefsTextValue(BookTextOption::AaStrength);
    sig.justify = BookReaderPrefsTextAlign() == kBookReaderTextAlignJustify;
    sig.antialias = BookReaderPrefsAntialias() != 0;
    sig.show_images = cfg.show_images;
    return sig;
}

void EnsurePreRenderInit() {
    if (!prerender.idle_sem) {
        prerender.idle_sem = xSemaphoreCreateBinary();
        if (prerender.idle_sem) xSemaphoreGive(prerender.idle_sem);
    }
    static FirmwareCacheReclaimer reclaimer([](void*) {
        prerender.reclaim_pending.store(true, std::memory_order_release);
        prerender.cancel.store(true, std::memory_order_release);
        std::unique_lock<std::mutex> lock(prerender.mutex, std::try_to_lock);
        if (lock.owns_lock()) {
            prerender.pages.clear();
            prerender.next_chapter.reset();
        }
    }, nullptr);
    (void)reclaimer;
}

size_t PreRenderBytesLocked() {
    size_t bytes = 0;
    for (const auto& entry : prerender.pages) {
        if (entry.raster) bytes += entry.raster->pixels.capacity();
    }
    if (prerender.next_chapter && prerender.next_chapter->first_raster) {
        bytes += prerender.next_chapter->first_raster->pixels.capacity();
    }
    return bytes;
}

bool CanPreRenderFrameLocked(int w, int h, bool antialias) {
    const size_t row = antialias ? size_t(std::max(0, w)) : size_t((std::max(0, w) + 7) >> 3);
    const size_t frame = row * size_t(std::max(0, h));
    const size_t used = PreRenderBytesLocked();
    return frame > 0 && FirmwarePrefetchAllowed() &&
           used + frame <= FirmwarePsramCacheBudget(used) &&
           FirmwarePsramCanAllocate(frame + 64 * 1024);
}

void RequestPreRenderUiWake() {
    if (!prerender.wake_queued.exchange(true, std::memory_order_acq_rel)) {
        s_prerender_wake.apply = [](ScreenUiCompletion*) {
            prerender.wake_queued.store(false, std::memory_order_release);
            if (prerender.reclaim_pending.exchange(false, std::memory_order_acq_rel)) {
                ClearPreRenderCache(true);
            }
            FlushPerfLog();
            MaybeSchedulePreRender();
        };
        ScreenCompleteWork(&s_prerender_wake, false);
    }
}

void StopPreRender(bool wait_for_exit) {
    prerender.cancel.store(true, std::memory_order_release);
    if (wait_for_exit && prerender.idle_sem) {
        if (xSemaphoreTake(prerender.idle_sem, pdMS_TO_TICKS(5000)) == pdTRUE) {
            xSemaphoreGive(prerender.idle_sem);
        } else {
            ESP_LOGW(kPerfTag, "prerender stop timeout");
        }
    }
}

void ClearPreRenderCache(bool drop_next_chapter) {
    prerender.cancel.store(true, std::memory_order_release);
    std::lock_guard<std::mutex> lock(prerender.mutex);
    prerender.pages.clear();
    ++prerender.page_gen;
    prerender.failed_page = SIZE_MAX;
    prerender.failed_gen = 0;
    if (drop_next_chapter) {
        prerender.next_chapter.reset();
        ++prerender.font_gen;
        prerender.next_failed_index = SIZE_MAX;
        prerender.next_failed_gen = 0;
    }
}

void PrunePreRenderWindow(size_t current_page) {
    std::lock_guard<std::mutex> lock(prerender.mutex);
    const uint64_t gen = prerender.page_gen;
    prerender.pages.erase(
        std::remove_if(prerender.pages.begin(), prerender.pages.end(), [&](const CachedPage& p) {
            if (p.key.page_gen != gen) return true;
            const bool keep = (p.key.page == current_page) ||
                              (current_page > 0 && p.key.page == current_page - 1) ||
                              (p.key.page == current_page + 1) ||
                              (p.key.page == current_page + 2);
            return !keep;
        }),
        prerender.pages.end());
}

void SyncRenderSignature(const RenderSignature& sig) {
    std::lock_guard<std::mutex> lock(prerender.mutex);
    if (prerender.last_sig != sig) {
        prerender.last_sig = sig;
        prerender.pages.clear();
        prerender.next_chapter.reset();
        ++prerender.page_gen;
        ++prerender.font_gen;
        prerender.failed_page = SIZE_MAX;
        prerender.next_failed_index = SIZE_MAX;
        prerender.cancel.store(true, std::memory_order_release);
    }
}

bool RasterizePageSlice(const ChapterText& chapter, const LayoutLine* lines, size_t count,
                        const RenderSignature& sig, bool uses_book_font,
                        std::shared_ptr<RasterImage>& out_raster, bool& out_has_text,
                        int64_t& out_prewarm_us, int64_t& out_raster_us,
                        const std::atomic<bool>* cancelled) {
    out_raster.reset();
    out_has_text = false;
    out_prewarm_us = 0;
    out_raster_us = 0;
    if (!lines || count == 0 || !sig.font) return true;

    std::vector<RasterTextLine> rlines;
    rlines.reserve(count);
    size_t min_off = SIZE_MAX, max_end = 0;
    for (size_t i = 0; i < count; ++i) {
        const auto& ln = lines[i];
        if (ln.image_index >= 0 || ln.length == 0 || ln.offset > chapter.text.size()) continue;
        const size_t safe_len = std::min<size_t>(ln.length, chapter.text.size() - ln.offset);
        if (safe_len == 0) continue;
        RasterTextLine rl{};
        rl.text = chapter.text.data() + ln.offset;
        rl.length = safe_len;
        rl.x = ln.x;
        rl.y = ln.y;
        rl.max_width = static_cast<int16_t>(std::max<int>(1, sig.width - int(ln.x)));
        rl.justify = !ln.heading && sig.justify && ln.wrapped;
        rl.faux_bold = ln.heading;
        rlines.push_back(rl);
        if (ln.offset < min_off) min_off = ln.offset;
        if (ln.offset + safe_len > max_end) max_end = ln.offset + safe_len;
    }
    if (rlines.empty()) return true;
    out_has_text = true;
    if (cancelled && cancelled->load(std::memory_order_relaxed)) return false;

    if (uses_book_font && max_end > min_off) {
        const int64_t t0 = esp_timer_get_time();
        if (!PrewarmBookFontText(chapter.text.data() + min_off, max_end - min_off, cancelled)) {
            return false;
        }
        out_prewarm_us = esp_timer_get_time() - t0;
    }
    if (cancelled && cancelled->load(std::memory_order_relaxed)) return false;

    auto raster = std::make_shared<RasterImage>();
    const int64_t t1 = esp_timer_get_time();
    const bool ok = sig.antialias
                        ? RasterPositionedLinesToL8(rlines.data(), rlines.size(), sig.font, sig.width, sig.height,
                                                    *raster, true, sig.letter_gap, sig.aa_strength, cancelled)
                        : RasterPositionedLinesToI1(rlines.data(), rlines.size(), sig.font, sig.width, sig.height,
                                                    *raster, sig.letter_gap, cancelled);
    out_raster_us = esp_timer_get_time() - t1;
    if (!ok) return false;
    out_raster = std::move(raster);
    return true;
}

struct PreRenderJob {
    bool next_chapter = false;
    RenderKey key{};
    uint64_t font_gen = 0;
    size_t next_index = SIZE_MAX;
    uint32_t reclaim_gen = 0;
    bool uses_book_font = false;
    RenderSignature sig{};
    LayoutConfig layout_cfg{};
    std::shared_ptr<const ChapterText> chapter;
    Publication next_pub;
    std::vector<LayoutLine> page_lines;
};

void PreRenderWorker(void* arg) {
    {
        PowerCpuWorkHold cpu_work;
        std::unique_ptr<PreRenderJob> job(static_cast<PreRenderJob*>(arg));
        if (job && !prerender.cancel.load(std::memory_order_acquire)) {
            const size_t row = job->sig.antialias ? size_t(std::max(0, job->sig.width))
                                                  : size_t((std::max(0, job->sig.width) + 7) >> 3);
            const size_t frame = row * size_t(std::max(0, job->sig.height));
            FirmwarePrefetchScope prefetch(frame, true);
            SdAccessPermit permit;
            if (prefetch.Valid() && !prerender.cancel.load(std::memory_order_acquire)) {
                if (job->next_chapter) {
                    const int64_t tp0 = esp_timer_get_time();
                    Pagination next_layout;
                    bool ok = false;
                    try {
                        if (job->uses_book_font) {
                            PrewarmBookFontAdvances(job->next_pub->chapter->text.data(),
                                                    job->next_pub->chapter->text.size(), &prerender.cancel);
                        }
                        if (!prerender.cancel.load(std::memory_order_acquire)) {
                            next_layout = Paginate(*job->next_pub->chapter, job->layout_cfg, MeasureGlyph,
                                                   job->sig.layout_font);
                            ok = next_layout.Pages() > 0;
                        }
                    } catch (const std::bad_alloc&) {
                        ok = false;
                    }
                    const int64_t paginate_us = esp_timer_get_time() - tp0;
                    if (ok && !prerender.cancel.load(std::memory_order_acquire)) {
                        std::shared_ptr<RasterImage> first_raster;
                        bool first_has_text = false;
                        int64_t prewarm_us = 0, raster_us = 0;
                        const size_t b = next_layout.PageBegin(0), e = next_layout.PageEnd(0);
                        const bool r_ok = RasterizePageSlice(*job->next_pub->chapter, next_layout.lines.data() + b,
                                                             e - b, job->sig, job->uses_book_font, first_raster,
                                                             first_has_text, prewarm_us, raster_us, &prerender.cancel);
                        if (r_ok && !prerender.cancel.load(std::memory_order_acquire) &&
                            prefetch.Valid() &&
                            job->reclaim_gen == FirmwareMemoryReclaimGeneration()) {
                            auto prep = std::unique_ptr<PreparedNextChapter>(new (std::nothrow) PreparedNextChapter);
                            if (prep) {
                                prep->font_gen = job->font_gen;
                                prep->chapter_index = job->next_index;
                                prep->pub = std::move(job->next_pub);
                                prep->layout = std::move(next_layout);
                                prep->first_raster = std::move(first_raster);
                                prep->first_has_text = first_has_text;
                                prep->paginate_us = paginate_us;
                                prep->prewarm_us = prewarm_us;
                                prep->raster_us = raster_us;
                                std::lock_guard<std::mutex> lock(prerender.mutex);
                                if (prerender.font_gen == job->font_gen) {
                                    prerender.next_chapter = std::move(prep);
                                    ESP_LOGD(kPerfTag,
                                             "prerender next_ch=%u pages=%u paginate=%lldms prewarm=%lldms raster=%lldms",
                                             unsigned(job->next_index),
                                             unsigned(prerender.next_chapter->layout.Pages()),
                                             static_cast<long long>(paginate_us / 1000),
                                             static_cast<long long>(prewarm_us / 1000),
                                             static_cast<long long>(raster_us / 1000));
                                }
                            }
                        } else if (!prerender.cancel.load(std::memory_order_acquire)) {
                            std::lock_guard<std::mutex> lock(prerender.mutex);
                            prerender.next_failed_index = job->next_index;
                            prerender.next_failed_gen = job->font_gen;
                        }
                    } else if (!prerender.cancel.load(std::memory_order_acquire)) {
                        std::lock_guard<std::mutex> lock(prerender.mutex);
                        prerender.next_failed_index = job->next_index;
                        prerender.next_failed_gen = job->font_gen;
                    }
                } else {
                    std::shared_ptr<RasterImage> raster;
                    bool has_text = false;
                    int64_t prewarm_us = 0, raster_us = 0;
                    const bool ok = RasterizePageSlice(*job->chapter, job->page_lines.data(), job->page_lines.size(),
                                                       job->sig, job->uses_book_font, raster, has_text,
                                                       prewarm_us, raster_us, &prerender.cancel);
                    if (ok && !prerender.cancel.load(std::memory_order_acquire) &&
                        prefetch.Valid() &&
                        job->reclaim_gen == FirmwareMemoryReclaimGeneration()) {
                        std::lock_guard<std::mutex> lock(prerender.mutex);
                        if (prerender.page_gen == job->key.page_gen) {
                            auto it = std::find_if(prerender.pages.begin(), prerender.pages.end(),
                                                   [&](const CachedPage& c) { return c.key == job->key; });
                            CachedPage entry{job->key, std::move(raster), has_text, false, prewarm_us, raster_us};
                            if (it != prerender.pages.end()) *it = std::move(entry);
                            else prerender.pages.push_back(std::move(entry));
                            ESP_LOGD(kPerfTag, "prerender page=%u prewarm=%lldms raster=%lldms cache_kb=%u",
                                     unsigned(job->key.page + 1), static_cast<long long>(prewarm_us / 1000),
                                     static_cast<long long>(raster_us / 1000),
                                     unsigned(PreRenderBytesLocked() / 1024));
                        }
                    } else if (!prerender.cancel.load(std::memory_order_acquire)) {
                        std::lock_guard<std::mutex> lock(prerender.mutex);
                        prerender.failed_page = job->key.page;
                        prerender.failed_gen = job->key.page_gen;
                    }
                }
            }
        }
        {
            std::lock_guard<std::mutex> lock(prerender.mutex);
            prerender.task = nullptr;
            prerender.inflight_key = {};
            prerender.inflight_next_chapter = false;
        }
        prerender.running.store(false, std::memory_order_release);
        if (prerender.idle_sem) xSemaphoreGive(prerender.idle_sem);
        RequestPreRenderUiWake();
    }
    vTaskDeleteWithCaps(nullptr);
}

bool LaunchPreRenderJob(std::unique_ptr<PreRenderJob> job) {
    EnsurePreRenderInit();
    if (!job || !prerender.idle_sem || prerender.running.load(std::memory_order_acquire)) return false;
    if (xSemaphoreTake(prerender.idle_sem, 0) != pdTRUE) return false;
    prerender.cancel.store(false, std::memory_order_release);
    prerender.running.store(true, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(prerender.mutex);
        prerender.inflight_key = job->key;
        prerender.inflight_next_chapter = job->next_chapter;
    }
    TaskHandle_t handle = nullptr;
    if (FirmwareCreateTask(PreRenderWorker, "wr_prerender", 24 * 1024, job.get(), tskIDLE_PRIORITY + 1,
                           &handle, tskNO_AFFINITY, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        {
            std::lock_guard<std::mutex> lock(prerender.mutex);
            prerender.inflight_key = {};
            prerender.inflight_next_chapter = false;
        }
        prerender.running.store(false, std::memory_order_release);
        xSemaphoreGive(prerender.idle_sem);
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(prerender.mutex);
        if (prerender.running.load(std::memory_order_acquire)) prerender.task = handle;
    }
    job.release();
    return true;
}

void MaybeSchedulePreRender() {
    if (view.standby_paused || !view.chapter || !view.layout.Pages() || view.dirty ||
        view.menu_open || view.footnote_open || !FirmwarePrefetchAllowed()) return;
    if (prerender.running.load(std::memory_order_acquire)) return;

    EnsurePreRenderInit();
    EnsureReaderFont();
    const auto* font = ActiveReaderFont();
    const auto* layout_font = ActiveLayoutFont();
    int ml = 0, mr = 0, mt = 0, mb = 0;
    const auto cfg = BuildLayoutConfig(font, ml, mr, mt, mb);
    const auto sig = BuildRenderSignature(cfg, font, layout_font);
    SyncRenderSignature(sig);
    PrunePreRenderWindow(view.page);

    // 优先按当前翻页方向预渲 -1 / +1 / +2 页（共 3 页邻近缓存）
    std::vector<size_t> targets;
    targets.reserve(3);
    auto push_if_valid = [&](int64_t p) {
        if (p >= 0 && static_cast<size_t>(p) < view.layout.Pages() && static_cast<size_t>(p) != view.page) {
            targets.push_back(static_cast<size_t>(p));
        }
    };
    const int64_t cur = static_cast<int64_t>(view.page);
    if (prerender.last_direction < 0) {
        push_if_valid(cur - 1);
        push_if_valid(cur + 1);
        push_if_valid(cur + 2);
    } else {
        push_if_valid(cur + 1);
        push_if_valid(cur - 1);
        push_if_valid(cur + 2);
    }

    std::unique_ptr<PreRenderJob> job;
    {
        std::lock_guard<std::mutex> lock(prerender.mutex);
        const uint64_t pgen = prerender.page_gen;
        const uint64_t fgen = prerender.font_gen;
        for (size_t target : targets) {
            if (prerender.failed_gen == pgen && prerender.failed_page == target) continue;
            const RenderKey key{pgen, target};
            const bool have = std::any_of(prerender.pages.begin(), prerender.pages.end(),
                                          [&](const CachedPage& c) { return c.key == key; });
            if (have) continue;
            if (!CanPreRenderFrameLocked(sig.width, sig.height, sig.antialias)) break;
            job.reset(new (std::nothrow) PreRenderJob);
            if (!job) break;
            job->next_chapter = false;
            job->key = key;
            job->font_gen = fgen;
            job->reclaim_gen = FirmwareMemoryReclaimGeneration();
            job->uses_book_font = (view.font_mode == 0);
            job->sig = sig;
            job->chapter = view.chapter;
            const size_t b = view.layout.PageBegin(target), e = view.layout.PageEnd(target);
            job->page_lines.assign(view.layout.lines.begin() + b, view.layout.lines.begin() + e);
            break;
        }
        // 邻近页齐备后，顺手把已预载的下一章后台分页 + 预渲首页
        if (!job && view.next && view.next->chapter && view.catalog && view.current + 1 < view.catalog->size()) {
            const size_t next_idx = view.current + 1;
            const bool have_next = prerender.next_chapter &&
                                   prerender.next_chapter->font_gen == fgen &&
                                   prerender.next_chapter->chapter_index == next_idx;
            const bool failed_next = (prerender.next_failed_gen == fgen && prerender.next_failed_index == next_idx);
            if (!have_next && !failed_next && CanPreRenderFrameLocked(sig.width, sig.height, sig.antialias)) {
                job.reset(new (std::nothrow) PreRenderJob);
                if (job) {
                    job->next_chapter = true;
                    job->font_gen = fgen;
                    job->next_index = next_idx;
                    job->reclaim_gen = FirmwareMemoryReclaimGeneration();
                    job->uses_book_font = (view.font_mode == 0);
                    job->sig = sig;
                    job->layout_cfg = cfg;
                    job->next_pub = view.next;
                }
            }
        }
    }
    if (job) LaunchPreRenderJob(std::move(job));
}

const char* EpdModeName(int mode) {
    if (mode == 1) return "DU";
    if (mode == 2) return "GC16";
    if (mode == 5) return "GL16";
    return "?";
}

void FlushPerfLog() {
    const auto st = EpdGetStats();
    if (perf.active && perf.flushed && static_cast<int32_t>(st.completed - perf.seq_target) >= 0) {
        const int64_t wait_ms = std::max<int64_t>(0, (perf.t_draw_start_us - perf.t_turn_us) / 1000);
        const int64_t draw_ms = std::max<int64_t>(0, (perf.t_draw_end_us - perf.t_draw_start_us) / 1000);
        const int64_t pre_ms = perf.t_render_start_us > perf.t_draw_end_us
                                   ? (perf.t_render_start_us - perf.t_draw_end_us) / 1000
                                   : 0;
        const int64_t lvgl_ms = std::max<int64_t>(0, perf.lvgl_us / 1000);
        const int64_t flush_ms = std::max<int64_t>(0, perf.flush_us / 1000);
        const int64_t sw_ms = std::max<int64_t>(0, (perf.t_flush_us - perf.t_turn_us) / 1000);
        const int64_t wall_ms = st.last_done_us > perf.t_turn_us
                                    ? (st.last_done_us - perf.t_turn_us) / 1000
                                    : (sw_ms + static_cast<int64_t>(st.last_prep_ms) + static_cast<int64_t>(st.last_ms));
        ESP_LOGI(kPerfTag,
                 "turn dir=%+d page=%u/%u cache=%s cf=%s src=%s dark=%d st=%u wait=%lldms draw=%lldms pre=%lldms lvgl=%lldms flush=%lldms prep=%ums epd=%ums(%s) sw=%lldms wall=%lldms prewarm=%lldms raster=%lldms coal=%u",
                 perf.dir, unsigned(perf.page + 1), unsigned(perf.pages), perf.source,
                 perf.cf_i1 ? "I1" : "L8", perf.src_i1 ? "I1" : "L8", perf.dark ? 1 : 0, perf.stripes,
                 static_cast<long long>(wait_ms), static_cast<long long>(draw_ms),
                 static_cast<long long>(pre_ms), static_cast<long long>(lvgl_ms),
                 static_cast<long long>(flush_ms), unsigned(st.last_prep_ms),
                 unsigned(st.last_ms), EpdModeName(st.mode),
                 static_cast<long long>(sw_ms), static_cast<long long>(wall_ms),
                 static_cast<long long>(perf.prewarm_us / 1000),
                 static_cast<long long>(perf.raster_us / 1000), perf.coalesced);
        perf.active = false;
        perf.draw_done = false;
        perf.flushed = false;
        perf.in_render = false;
        perf.coalesced = 0;
    }
    if (open_perf.active && open_perf.flushed && static_cast<int32_t>(st.completed - open_perf.seq_target) >= 0) {
        const int64_t queue_ms = open_perf.t_svc_start_us > open_perf.t_tap_us
                                     ? (open_perf.t_svc_start_us - open_perf.t_tap_us) / 1000
                                     : 0;
        const int64_t svc_ms = open_perf.t_svc_pub_us > open_perf.t_svc_start_us
                                   ? (open_perf.t_svc_pub_us - open_perf.t_svc_start_us) / 1000
                                   : 0;
        const int64_t wake_ms = open_perf.t_ui_recv_us > open_perf.t_svc_pub_us
                                    ? (open_perf.t_ui_recv_us - open_perf.t_svc_pub_us) / 1000
                                    : 0;
        const int64_t draw_ms = std::max<int64_t>(0, (open_perf.t_draw_end_us - open_perf.t_draw_start_us) / 1000);
        const int64_t lvgl_ms = std::max<int64_t>(0, open_perf.lvgl_us / 1000);
        const int64_t flush_ms = std::max<int64_t>(0, open_perf.flush_us / 1000);
        const int64_t sw_ms = std::max<int64_t>(0, (open_perf.t_flush_us - open_perf.t_tap_us) / 1000);
        const int64_t wall_ms = st.last_done_us > open_perf.t_tap_us
                                    ? (st.last_done_us - open_perf.t_tap_us) / 1000
                                    : (sw_ms + static_cast<int64_t>(st.last_prep_ms) + static_cast<int64_t>(st.last_ms));
        ESP_LOGI(kPerfTag,
                 "open_book book=%s uid=%d page=%u/%u fast=%d from=%s src=%s cf=%s/%s queue=%lldms svc=%lldms(init=%lld,mark=%lld,toc=%lld,read=%lld,img=%lld) wake=%lldms font=%lldms adv=%lldms layout=%lldms draw=%lldms(prewarm=%lld,raster=%lld) lvgl=%lldms flush=%lldms prep=%ums epd=%ums(%s) sw=%lldms wall=%lldms",
                 open_perf.book_id.c_str(), open_perf.uid, unsigned(open_perf.page + 1), unsigned(open_perf.pages),
                 open_perf.fast_open ? 1 : 0, open_perf.from_catalog ? "toc" : "shelf",
                 open_perf.src.empty() ? "?" : open_perf.src.c_str(),
                 open_perf.cf_i1 ? "I1" : "L8", open_perf.src_i1 ? "I1" : "L8",
                 static_cast<long long>(queue_ms), static_cast<long long>(svc_ms),
                 static_cast<long long>(open_perf.svc_init_us / 1000),
                 static_cast<long long>(open_perf.svc_mark_us / 1000),
                 static_cast<long long>(open_perf.svc_toc_us / 1000),
                 static_cast<long long>(open_perf.svc_read_us / 1000),
                 static_cast<long long>(open_perf.svc_img_us / 1000),
                 static_cast<long long>(wake_ms),
                 static_cast<long long>(open_perf.font_us / 1000),
                 static_cast<long long>(open_perf.adv_us / 1000),
                 static_cast<long long>(open_perf.layout_us / 1000),
                 static_cast<long long>(draw_ms),
                 static_cast<long long>(open_perf.prewarm_us / 1000),
                 static_cast<long long>(open_perf.raster_us / 1000),
                 static_cast<long long>(lvgl_ms), static_cast<long long>(flush_ms),
                 unsigned(st.last_prep_ms), unsigned(st.last_ms), EpdModeName(st.mode),
                 static_cast<long long>(sw_ms), static_cast<long long>(wall_ms));
        open_perf = {};
    }
}

void OnDisplayPerfEvent(lv_event_t* e) {
    const auto code = lv_event_get_code(e);
    if (code != LV_EVENT_RENDER_START && code != LV_EVENT_FLUSH_START &&
        code != LV_EVENT_FLUSH_FINISH && code != LV_EVENT_RENDER_READY) {
        return;
    }
    const int64_t now = esp_timer_get_time();
    if (code == LV_EVENT_RENDER_START) {
        auto* disp = static_cast<lv_display_t*>(lv_event_get_target(e));
        const bool is_i1 = (disp && lv_display_get_color_format(disp) == LV_COLOR_FORMAT_I1);
        const bool is_dark = UiThemeIsDark();
        if (perf.active && perf.draw_done && !perf.flushed) {
            perf.in_render = true;
            perf.t_render_start_us = now;
            perf.t_phase_us = now;
            perf.lvgl_us = 0;
            perf.flush_us = 0;
            perf.stripes = 0;
            perf.cf_i1 = is_i1;
            perf.dark = is_dark;
        }
        if (open_perf.active && open_perf.draw_done && !open_perf.flushed) {
            open_perf.in_render = true;
            open_perf.t_render_start_us = now;
            open_perf.t_phase_us = now;
            open_perf.lvgl_us = 0;
            open_perf.flush_us = 0;
            open_perf.stripes = 0;
            open_perf.cf_i1 = is_i1;
            open_perf.dark = is_dark;
        }
        return;
    }
    if (code == LV_EVENT_FLUSH_START) {
        if (perf.in_render) {
            perf.lvgl_us += (now - perf.t_phase_us);
            perf.t_phase_us = now;
            ++perf.stripes;
        }
        if (open_perf.in_render) {
            open_perf.lvgl_us += (now - open_perf.t_phase_us);
            open_perf.t_phase_us = now;
            ++open_perf.stripes;
        }
        return;
    }
    if (code == LV_EVENT_FLUSH_FINISH) {
        if (perf.in_render) {
            perf.flush_us += (now - perf.t_phase_us);
            perf.t_phase_us = now;
        }
        if (open_perf.in_render) {
            open_perf.flush_us += (now - open_perf.t_phase_us);
            open_perf.t_phase_us = now;
        }
        return;
    }
    // LV_EVENT_RENDER_READY
    if (perf.in_render) {
        perf.lvgl_us += (now - perf.t_phase_us);
        perf.in_render = false;
    }
    if (open_perf.in_render) {
        open_perf.lvgl_us += (now - open_perf.t_phase_us);
        open_perf.in_render = false;
    }
    if ((perf.active && perf.draw_done && !perf.flushed) ||
        (open_perf.active && open_perf.draw_done && !open_perf.flushed)) {
        const auto st = EpdGetStats();
        if (perf.active && perf.draw_done && !perf.flushed && st.submitted > perf.seq_before) {
            perf.t_flush_us = now;
            perf.seq_target = st.submitted;
            perf.flushed = true;
        }
        if (open_perf.active && open_perf.draw_done && !open_perf.flushed && st.submitted > open_perf.seq_before) {
            open_perf.t_flush_us = now;
            open_perf.seq_target = st.submitted;
            open_perf.flushed = true;
        }
    }
    if (view.chapter && !view.standby_paused && !view.dirty && !view.menu_open && !view.footnote_open &&
        !prerender.running.load(std::memory_order_acquire)) {
        RequestPreRenderUiWake();
    }
}

bool RelayoutChapter(Entry entry, bool remember, bool mark_dirty) try {
    if (!view.chapter || !view.catalog || view.current >= view.catalog->size()) return false;
    PowerCpuWorkHold cpu_work;
    const int64_t t_f0 = esp_timer_get_time();
    EnsureReaderFont();
    const int64_t t_f1 = esp_timer_get_time();
    const auto* font = ActiveReaderFont();
    const auto* layout_font = ActiveLayoutFont();
    int ml = 0, mr = 0, mt = 0, mb = 0;
    const auto cfg = BuildLayoutConfig(font, ml, mr, mt, mb);
    const auto sig = BuildRenderSignature(cfg, font, layout_font);
    SyncRenderSignature(sig);
    ClearPreRenderCache(false);
    int64_t adv_us = 0;
    if (view.font_mode == 0) {
        const int64_t t_a0 = esp_timer_get_time();
        PrewarmBookFontAdvances(view.chapter->text.data(), view.chapter->text.size());
        adv_us = esp_timer_get_time() - t_a0;
    }
    const int64_t t_p0 = esp_timer_get_time();
    auto layout = Paginate(*view.chapter, cfg, MeasureGlyph, layout_font);
    const int64_t t_p1 = esp_timer_get_time();
    if (open_perf.active && !open_perf.draw_done) {
        open_perf.uid = view.catalog->at(view.current).uid;
        open_perf.font_us = t_f1 - t_f0;
        open_perf.adv_us = adv_us;
        open_perf.layout_us = t_p1 - t_p0;
    }
    if (!layout.Pages()) {
        open_perf = {};
        view.message = "本章没有文字";
        RequestDraw();
        return false;
    }
    const auto uid = view.catalog->at(view.current).uid;
    size_t page = 0;
    if (entry == Entry::Last) page = layout.Pages() - 1;
    else if (entry == Entry::Resume && view.position.uid == uid &&
             view.position.offset <= view.chapter->text.size()) page = layout.PageAt(view.position.offset);
    view.page = page;
    view.layout = std::move(layout);
    RequestDraw();
    // Reflow may move the first line backwards. Keep the actual reading anchor
    // until the user turns a page, even across multiple changes and cold boots.
    if (remember) Remember(entry == Entry::Resume && view.position.uid == uid &&
                           view.position.offset <= view.chapter->text.size(), mark_dirty);
    return true;
} catch (const std::bad_alloc&) {
    view.message = "本章过长，内存不足";
    RequestDraw();
    return false;
}

void MarkStored(int uid) {
    auto it = std::lower_bound(view.stored_uids.begin(), view.stored_uids.end(), uid);
    if (it == view.stored_uids.end() || *it != uid) view.stored_uids.insert(it, uid);
}

void ShowChapter(const Publication& result) {
    const size_t old_index = view.current;
    const auto old_chapter = view.chapter;
    const auto old_position = view.position;
    const Entry orig_entry = view.entry;
    const bool show_sync_banner = view.auto_synced_banner;
    view.auto_synced_banner = false;
    Entry entry = view.entry;
    if (entry == Entry::Cloud) {
        uint32_t anchor = 0;
        if (CloudChapter(*view.catalog, view.cloud) != view.target) {
            view.message = "云端位置与正文不匹配，保留本地进度";
            RequestDraw();
            return;
        }
        if (!ToLocalOffset(result->chapter->text, view.cloud.chapter_offset, anchor)) {
            if (view.position.uid >= 0) {
                view.message = "云端位置与正文不匹配，保留本地进度";
                RequestDraw();
                return;
            }
            anchor = 0;
        }
        view.position = {view.cloud.chapter_uid, anchor};
        view.position.updated = NormalizeTimestampSec(view.cloud.updated);
        entry = Entry::Resume;
    }
    const bool moved_pos =
        (orig_entry != Entry::Cloud) &&
        (old_chapter != nullptr ||
         (!(orig_entry == Entry::Resume && old_position.uid == view.catalog->at(view.target).uid) &&
          !(old_position.uid < 0 && view.target == 0)));
    if (old_chapter) AccumulateReadingTime();
    view.chapter = result->chapter;
    view.current = view.target;
    view.footnote_open = false;

    // 优先接管后台已预分页 + 预渲染首页的下一章，实现跨章零停顿翻页
    bool adopted_next = false;
    if (entry == Entry::First) {
        EnsureReaderFont();
        const auto* font = ActiveReaderFont();
        const auto* layout_font = ActiveLayoutFont();
        int ml = 0, mr = 0, mt = 0, mb = 0;
        const auto cfg = BuildLayoutConfig(font, ml, mr, mt, mb);
        const auto sig = BuildRenderSignature(cfg, font, layout_font);
        SyncRenderSignature(sig);
        std::unique_ptr<PreparedNextChapter> prepared;
        {
            std::lock_guard<std::mutex> lock(prerender.mutex);
            if (prerender.next_chapter &&
                prerender.next_chapter->font_gen == prerender.font_gen &&
                prerender.next_chapter->chapter_index == view.target &&
                prerender.next_chapter->pub &&
                prerender.next_chapter->pub->chapter == result->chapter &&
                prerender.next_chapter->layout.Pages() > 0) {
                prepared = std::move(prerender.next_chapter);
            }
        }
        if (prepared) {
            ClearPreRenderCache(false);
            view.page = 0;
            view.layout = std::move(prepared->layout);
            if (prepared->first_raster || !prepared->first_has_text) {
                std::lock_guard<std::mutex> lock(prerender.mutex);
                prerender.pages.push_back(CachedPage{
                    RenderKey{prerender.page_gen, 0},
                    std::move(prepared->first_raster),
                    prepared->first_has_text,
                    true,
                    prepared->prewarm_us,
                    prepared->raster_us,
                });
            }
            Remember(false, moved_pos);
            RequestDraw();
            adopted_next = true;
        }
    }

    view.applying_cloud = orig_entry == Entry::Cloud;
    const bool laid_out = adopted_next || RelayoutChapter(entry, true, moved_pos);
    view.applying_cloud = false;
    if (!laid_out) {
        view.position = old_position;
        view.current = old_index;
        view.chapter = old_chapter;
        return;
    }
    const uint32_t now_ms = lv_tick_get();
    view.opened_at = now_ms;
    view.last_active_ms = now_ms;
    if (!old_chapter) {
        view.last_upload_ms = now_ms;
        view.turns_since_upload = 0;
        view.session_reading_sec = 0;
    }
    if (moved_pos && old_chapter) MaybeAutoUploadProgress();
    if (!old_chapter && view.need_bg_cloud_check) {
        view.need_bg_cloud_check = false;
        if (!(view.reader_flags & kNoAutoUpload) && !view.library_open && !view.account.empty() &&
            view.shelf && view.book < view.shelf->size()) {
            CheckProgressAsync(view.account, view.shelf->at(view.book));
        }
    }
    view.preload_pending = true;
    view.chapter_images = result;
    view.catalog_page = view.current / view.Rows();
    view.source = result->message;
    if (result->stored) MarkStored(view.catalog->at(view.target).uid);
    if (show_sync_banner) {
        view.message = "已同步云端进度";
    } else {
        view.message.clear();
    }
}

void LeaveReaderToCatalog() {
    AccumulateReadingTime();
    DropPreload();
    Cancel();
    MaybeAutoUploadProgress();
    ClearReaderWidgets();
    StopPreRender(true);
    ClearPreRenderCache(true);
    view.busy = false;
    view.menu_open = false;
    view.font_picker = false;
    view.footnote_open = false;
    view.settings_open = false;
    view.settings_subpage = 0;
    view.tap_pick_cell = -1;
    view.resume_latest = false;
    view.splash_defer_until_ms = 0;
    open_perf = {};
    view.action = Action::Catalog;
    view.chapter.reset();
    view.chapter_images.reset();
    view.layout = {};
    view.message = view.sync_conflict ? "云端位置有变，点进度选择" :
                   view.session_progress_dirty && !(view.reader_flags & kNoAutoUpload) ?
                   "本地进度待同步" : view.catalog_status;
    if (view.catalog && !view.catalog_scanned) {
        Begin(Action::Catalog);
        RequestDraw();
    } else {
        RequestDraw();
    }
}

void LeaveReaderToShelf() {
    AccumulateReadingTime();
    DropPreload();
    Cancel();
    MaybeAutoUploadProgress();
    ClearReaderWidgets();
    StopPreRender(true);
    ClearPreRenderCache(true);
    view.busy = false;
    view.splash_defer_until_ms = 0;
    open_perf = {};
    view.menu_open = false;
    view.font_picker = false;
    view.footnote_open = false;
    view.settings_open = false;
    view.settings_subpage = 0;
    view.tap_pick_cell = -1;
    view.download_open = false;
    view.cloud_open = false;
    view.resume_latest = false;
    view.catalog_scanned = false;
    view.chapter.reset();
    view.chapter_images.reset();
    view.layout = {};
    view.position = {};
    view.catalog.reset();
    view.epub_ready = false;
    view.epub_path.clear();
    view.catalog_online = false;
    view.in_catalog = false;
    if (!view.library_open && !(view.reader_flags & kSortDefault)) {
        ResortVisibleShelf(true);
        if (view.book == 0) view.shelf_page = 0;
    }
    view.dirty = true;
    view.message = view.shelf_status;
    if (view.library_open) Begin(Action::Library);
    else MaybeBeginCovers();
}

void OpenSettingsPage(int subpage = 0) {
    BookReaderPrefsEnsureLoaded();
    BookTapZonesEnsureLoaded();
    if (view.font_mode == 0 && !view.owns_book_font) {
        EnsureReaderFont();
    }
    view.menu_open = false;
    view.font_picker = false;
    view.footnote_open = false;
    view.settings_open = true;
    view.settings_subpage = subpage;
    view.tap_pick_cell = -1;
    view.settings_layout_dirty = false;
    view.settings_notice.clear();
    if (subpage == 2) {
        ScanFontChoices();
        view.font_page = 0;
    }
    RequestDraw();
}

void CloseSettingsPage() {
    const bool need_relayout = view.settings_layout_dirty && view.chapter && view.catalog;
    view.settings_open = false;
    view.settings_subpage = 0;
    view.tap_pick_cell = -1;
    view.settings_layout_dirty = false;
    view.settings_notice.clear();
    if (need_relayout) {
        RelayoutChapter(Entry::Resume, true);
        return;
    }
    RequestDraw();
}

const char* TapZoneActionLabel(BookTapZoneAction action) {
    switch (action) {
        case BookTapZoneAction::kNone: return "无";
        case BookTapZoneAction::kPrev: return "上一页";
        case BookTapZoneAction::kMenu: return "唤醒菜单";
        case BookTapZoneAction::kNext: return "下一页";
        case BookTapZoneAction::kBack: return "回书架";
        case BookTapZoneAction::kToc: return "目录";
        case BookTapZoneAction::kFullRefresh: return "全刷一次";
        case BookTapZoneAction::kBookmarks: return "书签";
        case BookTapZoneAction::kFontSettings: return "字体";
        case BookTapZoneAction::kSettings: return "设置";
        default: return "无";
    }
}

void DispatchReaderTapAction(BookTapZoneAction action) {
    switch (action) {
        case BookTapZoneAction::kNone:
            break;
        case BookTapZoneAction::kPrev:
            Turn(-1);
            break;
        case BookTapZoneAction::kNext:
            Turn(1);
            break;
        case BookTapZoneAction::kMenu:
            view.menu_open = true;
            view.font_picker = false;
            RequestDraw();
            break;
        case BookTapZoneAction::kBack:
            LeaveReaderToShelf();
            break;
        case BookTapZoneAction::kToc:
            LeaveReaderToCatalog();
            break;
        case BookTapZoneAction::kFullRefresh:
            if (auto* display = LVAdapterDisplay::Instance()) {
                display->RequestFullOnNextCommit();
            }
            if (auto* scr = lv_screen_active()) {
                lv_obj_invalidate(scr);
            }
            break;
        case BookTapZoneAction::kFontSettings:
            ScanFontChoices();
            view.font_page = 0;
            view.menu_open = true;
            view.font_picker = true;
            RequestDraw();
            break;
        case BookTapZoneAction::kSettings:
            OpenSettingsPage(0);
            break;
        case BookTapZoneAction::kBookmarks:
        default:
            break;
    }
}

void Back(lv_event_t*) {
    if (view.confirm) {
        view.confirm = false;
        RequestDraw();
    } else if (view.settings_open) {
        if (view.settings_subpage == 1 && view.tap_pick_cell >= 0) {
            view.tap_pick_cell = -1;
            view.settings_notice.clear();
            RequestDraw();
        } else if (view.settings_subpage != 0) {
            view.settings_subpage = 0;
            view.tap_pick_cell = -1;
            view.settings_notice.clear();
            RequestDraw();
        } else {
            CloseSettingsPage();
        }
    } else if (view.chapter && view.footnote_open) {
        view.footnote_open = false;
        EpdRequestContentChange();
        EpdRequestBlackEqualization();
        RequestDraw();
    } else if (view.chapter && view.font_picker) {
        view.font_picker = false;
        RequestDraw();
    } else if (view.chapter && view.menu_open) {
        view.menu_open = false;
        RequestDraw();
    } else if (view.chapter || (view.action == Action::Read && view.busy)) {
        LeaveReaderToShelf();
    } else if (view.cloud_open) {
        Cancel();
        view.cloud_open = view.busy = false;
        view.action = Action::Catalog;
        view.message = view.catalog_status;
        view.dirty = true;
    } else if (view.confirm_remove) {
        view.confirm_remove = false;
        view.dirty = true;
    } else if (view.download_open && view.busy) {
        if (view.action == Action::Remove || view.action == Action::Inspect) return;
        view.paused = view.action == Action::CacheChapters;
        Cancel();
        Begin(Action::Inspect);
    } else if (view.download_open && !view.library_open) {
        view.download_open = false;
        view.message = view.catalog_status;
        view.dirty = true;
    } else if (view.in_catalog) {
        Cancel();
        view.download_open = view.resume_latest = false;
        view.splash_defer_until_ms = 0;
        view.catalog_scanned = false;
        open_perf = {};
        view.position = {};
        view.catalog.reset();
        view.epub_ready = false;
        view.epub_path.clear();
        view.catalog_online = false;
        view.in_catalog = view.busy = false;
        if (!view.library_open && !(view.reader_flags & kSortDefault)) {
            ResortVisibleShelf(true);
            if (view.book == 0) view.shelf_page = 0;
        }
        view.dirty = true;
        view.message = view.shelf_status;
        if (view.library_open) Begin(Action::Library);
        else MaybeBeginCovers();
    } else if (view.library_open) {
        Cancel();
        view.busy = view.library_open = false;
        view.library.clear();
        if (!(view.reader_flags & kSortDefault)) ResortVisibleShelf(false);
        view.dirty = true;
        view.message = view.shelf_status;
        MaybeBeginCovers();
    } else {
        ScreenNavigateBack();
    }
}

void Turn(int step) {
    if (view.confirm || view.download_open || view.cloud_open || view.account.empty()) return;
    if (view.settings_open) {
        if (view.settings_subpage == 2 && view.font_choices.size() > kSettingsFontPageSize) {
            const size_t pages = (view.font_choices.size() + kSettingsFontPageSize - 1) / kSettingsFontPageSize;
            if (step < 0 && view.font_page > 0) {
                --view.font_page;
                RequestDraw();
            } else if (step > 0 && view.font_page + 1 < pages) {
                ++view.font_page;
                RequestDraw();
            }
        }
        return;
    }
    if (view.busy && (view.action == Action::Read || view.action == Action::Prefetch)) return;
    if (view.chapter) {
        FlushPerfLog();
        const int64_t now_us = esp_timer_get_time();
        if (view.footnote_open) {
            view.footnote_open = false;
            EpdRequestContentChange();
            EpdRequestBlackEqualization();
        }
        if (view.menu_open) {
            view.menu_open = false;
            view.font_picker = false;
        }
        prerender.last_direction = step < 0 ? -1 : 1;
        if (perf.active && !perf.draw_done) {
            ++perf.coalesced;
            perf.t_turn_us = now_us;
            perf.dir = prerender.last_direction;
        } else {
            perf = {};
            perf.active = true;
            perf.dir = prerender.last_direction;
            perf.t_turn_us = now_us;
        }
        if (step < 0 && !view.page) {
            if (view.current) ReadChapter(view.current - 1, Entry::Last);
            else perf.active = false;
        } else if (step > 0 && view.page + 1 == view.layout.Pages()) {
            if (view.current + 1 < view.catalog->size()) ReadChapter(view.current + 1, Entry::First);
            else perf.active = false;
        } else {
            if (step < 0) --view.page;
            else ++view.page;
            view.message.clear();
            AccumulateReadingTime();
            Remember(false, true);
            RequestDraw();
            if (view.catalog_online && !(view.reader_flags & kNoAutoUpload)) {
                ++view.turns_since_upload;
                if (view.turns_since_upload >= 8 ||
                    (view.last_upload_ms && lv_tick_elaps(view.last_upload_ms) >= 60000u)) {
                    MaybeAutoUploadProgress();
                }
            }
        }
        return;
    }
    auto& page = view.Page();
    if ((step < 0 && !page) || (step > 0 && page + 1 >= view.Pages())) return;
    if (step < 0) --page;
    else ++page;
    RequestDraw();
    MaybeBeginCovers();
}

void SelectBook(size_t index, bool resume = false) {
    if (!view.shelf || index >= view.shelf->size() || view.in_catalog || view.confirm) return;
    if (!view.library_open) view.shelf_status = view.busy ? "本地书架" : view.message;
    view.resume_latest = resume;
    view.cloud = {};
    view.cloud_open = view.cloud_checked = false;
    view.local_units = -1;
    view.local_chapter_idx = 0;
    view.local_chapter_progress = 0;
    view.local_book_progress = -1;
    view.local_summary.clear();
    view.session_progress_dirty = view.sync_conflict = false;
    view.need_bg_cloud_check = false;
    view.auto_synced_banner = false;
    view.last_active_ms = 0;
    view.session_reading_sec = 0;
    view.last_upload_ms = 0;
    view.turns_since_upload = 0;
    if (resume) view.shelf_page = index / view.Rows();
    view.book = index;
    view.in_catalog = true;
    view.catalog_scanned = false;
    view.splash_defer_until_ms = 0;
    view.download_open = false;
    view.catalog_online = false;
    view.epub_ready = false;
    view.epub_path.clear();
    view.catalog_page = 0;
    view.position = {};
    view.stored_uids.clear();
    view.offline_count = view.wrt_count = 0;
    view.catalog_status.clear();
    if (resume && !view.library_open) {
        open_perf = {};
        open_perf.active = true;
        open_perf.from_catalog = false;
        open_perf.book_id = view.shelf->at(index).id;
        open_perf.t_tap_us = esp_timer_get_time();
    } else {
        open_perf = {};
    }
    Begin(Action::Catalog);
}

void Select(lv_event_t* e) {
    const size_t idx = reinterpret_cast<uintptr_t>(lv_event_get_user_data(e));
    const bool direct_resume = !view.library_open && ((view.reader_flags & kOpenCatalog) == 0);
    SelectBook(idx, direct_resume);
}

void Text(lv_obj_t* parent, const std::string& value, int x, int y, int width,
          UiFontRole role = UiFontRole::Body, lv_text_align_t align = LV_TEXT_ALIGN_CENTER) {
    auto* label = lv_label_create(parent);
    const auto* font = UiFont(role);
    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_set_style_text_align(label, align, 0);
    lv_label_set_long_mode(label, LV_LABEL_LONG_DOT);
    lv_obj_set_size(label, width, font->line_height);
    lv_label_set_text(label, value.c_str());
    lv_obj_align(label, LV_ALIGN_LEFT_MID, x, y);
}

lv_obj_t* PosText(lv_obj_t* parent, const std::string& value, int x, int y, int width, int h,
                  UiFontRole role = UiFontRole::Body, lv_text_align_t align = LV_TEXT_ALIGN_CENTER) {
    auto* label = lv_label_create(parent);
    const auto* font = UiFont(role);
    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_set_style_text_color(label, UiColorForeground(), 0);
    lv_obj_set_style_text_align(label, align, 0);
    lv_label_set_long_mode(label, LV_LABEL_LONG_DOT);
    lv_obj_set_size(label, width, font->line_height);
    lv_label_set_text(label, value.c_str());
    lv_obj_set_pos(label, x, y + std::max<int>(0, (h - font->line_height) / 2));
    lv_obj_clear_flag(label, LV_OBJ_FLAG_CLICKABLE);
    return label;
}

void Button(const char* title, int x, int y, int w, lv_event_cb_t cb) {
    auto* btn = ScreenCreateOutlineButton(body, title, w, kButton, cb);
    lv_obj_set_pos(btn, x, y);
}

lv_obj_t* SheetButton(lv_obj_t* parent, const char* title, int x, int y, int w, int h,
                      bool selected, lv_event_cb_t cb, intptr_t data = 0) {
    auto* btn = ScreenCreateOutlineButton(parent, title, w, h, cb, data, UiSx(4));
    lv_obj_set_pos(btn, x, y);
    if (auto* lbl = lv_obj_get_child(btn, 0)) {
        lv_obj_set_style_text_font(lbl, UiFont(UiFontRole::Caption), 0);
        ScreenStyleSelectable(btn, lbl, selected);
    }
    lv_obj_set_style_border_width(btn, UiSx(1), 0);
    return btn;
}

void ApplyBuiltinFont(int px) {
    ClearReaderWidgets();
    view.font_mode = px;
    SaveFontMode(px);
    DropReaderFont();
    view.font_picker = false;
    if (view.settings_open) {
        view.settings_layout_dirty = true;
        view.settings_subpage = 0;
        RequestDraw();
        return;
    }
    RelayoutChapter(Entry::Resume, true);
}

void ApplySdFont(const FontChoice& choice) {
    StopPreRender(true);
    ClearPreRenderCache(true);
    ClearReaderWidgets();
    int size = 0;
    if (choice.vector) {
        size = BookReaderPrefsFontSize();
        const auto& prof = GetUiResourceProfile();
        if (size < prof.reader_font_min || size > prof.reader_font_max) size = 34;
    }
    const bool same_pref = (size == BookReaderPrefsFontSize() && choice.file == BookReaderPrefsFontFile());
    bool ok = false;
    if (same_pref) {
        EnsureBookFont();
        view.owns_book_font = true;
        ok = (BookFont() != UiFont());
    } else if (PrepareBookFont(choice.file.c_str(), size) && ReloadBookFont()) {
        view.owns_book_font = true;
        ok = true;
    }
    if (!ok) {
        EnsureBookFont();
        view.owns_book_font = true;
        view.message = "字体加载失败";
        view.settings_notice = "字体加载失败";
        RequestDraw();
        return;
    }
    view.font_mode = 0;
    SaveFontMode(0);
    view.font_picker = false;
    if (view.settings_open) {
        view.settings_layout_dirty = true;
        view.settings_subpage = 0;
        view.settings_notice.clear();
        RequestDraw();
        return;
    }
    RelayoutChapter(Entry::Resume, true);
}

void StepTtfSize(int delta) {
    if (!UsingTtfFont()) return;
    const auto& prof = GetUiResourceProfile();
    const int cur = BookReaderPrefsFontSize();
    const int next = std::clamp(cur + delta, prof.reader_font_min, std::min(prof.reader_font_max, 60));
    if (next == cur) return;
    StopPreRender(true);
    ClearPreRenderCache(true);
    ClearReaderWidgets();
    if (PrepareBookFont(BookReaderPrefsFontFile(), next) && ReloadBookFont()) {
        view.owns_book_font = true;
        if (view.settings_open) {
            view.settings_layout_dirty = true;
            RequestDraw();
            return;
        }
        RelayoutChapter(Entry::Resume, true);
    } else {
        EnsureBookFont();
        view.owns_book_font = true;
        view.message = "字号切换失败";
        view.settings_notice = "字号切换失败";
        RequestDraw();
    }
}

void Image(lv_obj_t* parent, const std::shared_ptr<const RasterImage>& raster_ref,
           int cx, int cy, int w, int h, bool qr, EpdContentRole role = EpdContentRole::Cover) {
    if (!raster_ref || raster_ref->empty()) return;
    // Navigation can keep the outgoing screen alive after the model has changed.
    auto* owner = new (std::nothrow) std::shared_ptr<const RasterImage>(raster_ref);
    if (!owner) return;
    auto* image = lv_image_create(parent);
    lv_obj_add_event_cb(image, [](lv_event_t* e) {
        auto* ref = static_cast<std::shared_ptr<const RasterImage>*>(lv_event_get_user_data(e));
        if (ref && *ref) {
            lv_image_cache_drop(&(*ref)->dsc);
            lv_image_header_cache_drop(&(*ref)->dsc);
        }
        delete ref;
    }, LV_EVENT_DELETE, owner);
    lv_image_set_src(image, &raster_ref->dsc);
    lv_image_set_antialias(image, !qr);
    const int scale = std::min(w * 256 / std::max<int>(1, raster_ref->width),
                               h * 256 / std::max<int>(1, raster_ref->height));
    lv_image_set_scale(image, qr ? scale : std::min(scale, 256));
    lv_obj_set_pos(image, cx - raster_ref->width / 2, cy - raster_ref->height / 2);
    lv_obj_clear_flag(image, LV_OBJ_FLAG_CLICKABLE);
    if (!qr) EpdSetContentRole(image, role);
}

void DrawRow(size_t i, int y, int h) {
    auto* row = lv_obj_create(body);
    lv_obj_remove_style_all(row);
    lv_obj_set_pos(row, 0, y);
    lv_obj_set_size(row, kWidth, h);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_border_side(row, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(row, 1, 0);
    lv_obj_set_style_border_color(row, UiColorForeground(), 0);
    if (!view.in_catalog && view.library_open) {
        const auto& entry = view.library.at(i);
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(row, Select, LV_EVENT_CLICKED, reinterpret_cast<void*>(entry.row));
        Text(row, view.shelf->at(entry.row).title, 0, -h / 6, kWidth, UiFontRole::Emphasis, LV_TEXT_ALIGN_LEFT);
        const auto caption = "本地文件 " + std::to_string(entry.chapters) + " / " + std::to_string(entry.total) + " 章" +
                             (entry.epub ? "  ·  EPUB" : "") + "  ·  " + FormatBytes(entry.bytes);
        Text(row, caption, 0, h / 6, kWidth - UiSx(72), UiFontRole::Caption, LV_TEXT_ALIGN_LEFT);
        Text(row, "管理", kWidth - UiSx(72), h / 6, UiSx(72), UiFontRole::Caption, LV_TEXT_ALIGN_RIGHT);
        return;
    }
    if (view.in_catalog) {
        const auto& ch = view.catalog->at(i);
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(row, [](lv_event_t* event) {
            ReadChapter(reinterpret_cast<uintptr_t>(lv_event_get_user_data(event)), Entry::Resume);
        }, LV_EVENT_CLICKED, reinterpret_cast<void*>(i));
        int x = UiSx(4 + 12 * (std::clamp(ch.level, 1, 4) - 1));
        const bool cached = view.epub_ready ||
                            std::binary_search(view.stored_uids.begin(), view.stored_uids.end(), ch.uid);
        const auto title = (view.position.uid == ch.uid ? "续  " : "") + std::to_string(i + 1) + "  " + ch.title;
        Text(row, title, x, 0, kWidth - x - UiSx(cached || ch.paid ? 64 : 4),
             UiFontRole::Body, LV_TEXT_ALIGN_LEFT);
        if (cached || ch.paid)
            Text(row, view.epub_ready ? "EPUB" : (cached ? "已缓存" : "付费"),
                 kWidth - UiSx(60), 0, UiSx(60), UiFontRole::Caption);
        return;
    }
    lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(row, Select, LV_EVENT_CLICKED, reinterpret_cast<void*>(i));
    const auto& b = view.shelf->at(i);
    const int x = UiSx(90);
    auto cover_it = b.cover_key.empty() ? view.cover_cache.end() : view.cover_cache.find(b.cover_key);
    if (cover_it != view.cover_cache.end() && cover_it->second && !cover_it->second->empty())
        Image(row, cover_it->second, x / 2, h / 2, x - 2 * kGap, h - kGap, false, EpdContentRole::Cover);
    else Text(row, std::to_string(i + 1), 0, 0, x, UiFontRole::Large);
    Text(row, b.title, x, -h / 4, kWidth - x, UiFontRole::Emphasis, LV_TEXT_ALIGN_LEFT);
    Text(row, b.author, x, 0, kWidth - x, UiFontRole::Caption, LV_TEXT_ALIGN_LEFT);
    std::string detail = (b.chapters > 0 ? std::to_string(b.chapters) + " 章  ·  " : "") +
                         "已读 " + std::to_string(b.progress) + "%";
    const bool has_local = (i < view.positions.size() && view.positions[i].uid >= 0);
    const Position local_pos = has_local ? view.positions[i] : Position{};
    const bool cloud_newer = has_local && CloudIsNewerThanLocal(ShelfCloudHint(b), local_pos, -1);
    if (has_local && !cloud_newer) {
        detail = i == view.latest ? "最近阅读" : "本地进度";
        if (local_pos.chapter)
            detail += "  ·  第 " + std::to_string(local_pos.chapter) + " / " + std::to_string(local_pos.chapters) + " 章";
        if (local_pos.pages)
            detail += "  ·  " + std::to_string(local_pos.page) + " / " + std::to_string(local_pos.pages) + " 页";
        if (i == view.latest && view.save_failed) detail = "阅读进度未保存";
    } else if (cloud_newer) {
        detail = (i == view.latest ? "最近阅读  ·  云端更新  ·  已读 " : "云端有新进度  ·  已读 ") +
                 std::to_string(b.progress) + "%";
    } else if (i == view.latest && (b.cloud_uid > 0 || b.cloud_updated > 0)) {
        detail = "最近阅读  ·  云端已读 " + std::to_string(b.progress) + "%";
    }
    Text(row, detail, x, h / 4, kWidth - x, UiFontRole::Caption, LV_TEXT_ALIGN_LEFT);
}

void DrawFootnotePopup(const std::vector<size_t>& notes) {
    if (notes.empty()) return;
    const int card_w = LV_HOR_RES - 2 * UiSx(24);
    const int pad = UiSx(18);
    const int inner_w = card_w - 2 * pad;
    const int header_h = UiSy(44);
    const int max_body_h = LV_VER_RES / 2;

    auto* card = lv_obj_create(reader_root);
    lv_obj_remove_style_all(card);
    lv_obj_set_width(card, card_w);
    lv_obj_set_height(card, LV_SIZE_CONTENT);
    lv_obj_set_style_max_height(card, max_body_h + header_h + 2 * pad + kGap, 0);
    lv_obj_set_style_bg_color(card, UiColorBackground(), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(card, UiSx(2), 0);
    lv_obj_set_style_border_color(card, UiColorForeground(), 0);
    lv_obj_set_style_radius(card, UiSx(10), 0);
    lv_obj_set_style_pad_all(card, pad, 0);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(card, UiSy(10), 0);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(card, [](lv_event_t* e) { lv_event_stop_bubbling(e); }, LV_EVENT_CLICKED, nullptr);

    auto* hdr = lv_obj_create(card);
    lv_obj_remove_style_all(hdr);
    lv_obj_set_size(hdr, inner_w, header_h);
    lv_obj_clear_flag(hdr, LV_OBJ_FLAG_SCROLLABLE);
    const int close_w = UiSx(84);
    PosText(hdr, "本页注释 (" + std::to_string(notes.size()) + ")", 0, 0,
            inner_w - close_w - kGap, header_h, UiFontRole::Emphasis, LV_TEXT_ALIGN_LEFT);
    SheetButton(hdr, "关闭", inner_w - close_w, (header_h - UiSy(38)) / 2, close_w, UiSy(38), false,
                [](lv_event_t* e) {
        lv_event_stop_bubbling(e);
        view.footnote_open = false;
        EpdRequestContentChange();
        EpdRequestBlackEqualization();
        view.dirty = true;
    });

    std::string combined;
    for (size_t k = 0; k < notes.size(); ++k) {
        const size_t idx = notes[k];
        if (k) combined += "\n\n";
        combined += "[注" + std::to_string(idx + 1) + "] " + view.chapter->footnotes[idx].note;
    }
    auto* scroll = lv_obj_create(card);
    lv_obj_remove_style_all(scroll);
    lv_obj_set_width(scroll, inner_w);
    lv_obj_set_height(scroll, LV_SIZE_CONTENT);
    lv_obj_set_style_max_height(scroll, max_body_h, 0);
    auto* lbl = lv_label_create(scroll);
    lv_obj_set_width(lbl, inner_w);
    lv_obj_set_style_text_font(lbl, UiFont(UiFontRole::Body), 0);
    lv_obj_set_style_text_color(lbl, UiColorForeground(), 0);
    lv_obj_set_style_text_line_space(lbl, UiSy(6), 0);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);
    lv_label_set_text(lbl, combined.c_str());

    lv_obj_center(card);
}

bool CloudAligned() {
    return view.cloud_checked && view.cloud.present && view.position.uid == view.cloud.chapter_uid &&
           view.local_units >= 0 && view.local_units == view.cloud.chapter_offset;
}

void DrawCloudPanel() {
    const int back_w = UiSx(84);
    Button("返回", kWidth - back_w, 0, back_w, Back);
    PosText(body, "阅读进度", 0, 0, kWidth - back_w, kButton, UiFontRole::Emphasis, LV_TEXT_ALIGN_LEFT);
    int y = kTop;
    auto line = [&](const std::string& text, UiFontRole role = UiFontRole::Caption) {
        PosText(body, text, 0, y, kWidth, kButton, role, LV_TEXT_ALIGN_LEFT);
        y += kButton;
    };
    line(view.shelf->at(view.book).title, UiFontRole::Emphasis);
    const size_t local = view.ResumeIndex();
    const size_t remote = CloudChapter(*view.catalog, view.cloud);
    const auto chapter = [](size_t index) {
        return "第 " + std::to_string(index + 1) + " 章  " + view.catalog->at(index).title;
    };
    const auto& p = view.position;
    line(local == SIZE_MAX ? "本地  ·  暂无进度" : "本地  ·  " + chapter(local));
    if (local != SIZE_MAX && p.pages)
        line("第 " + std::to_string(p.page) + " / " + std::to_string(p.pages) + " 页" +
             (view.save_failed ? "  ·  未保存" : ""));
    line(!view.cloud_checked ? "云端  ·  尚未核实" :
         !view.cloud.present ? "云端  ·  暂无进度" :
         remote == SIZE_MAX ? "云端  ·  章节与目录不匹配" : "云端  ·  " + chapter(remote));
    if (view.cloud_checked && view.cloud.present)
        line("章内位置 " + std::to_string(view.cloud.chapter_offset) +
             "  ·  已读 " + std::to_string(view.cloud.percent) + "%");
    line(view.message.empty() ? "选择要继续阅读的位置" : view.message);
    y += kGap;
    if (view.busy) return;
    if (view.cloud_checked && remote != SIZE_MAX && !CloudAligned()) {
        SheetButton(body, "从云端位置续读并保存到本机", 0, y, kWidth, kButton, true, [](lv_event_t*) {
            ReadChapter(CloudChapter(*view.catalog, view.cloud), Entry::Cloud);
        });
        y += kButton + kGap;
    }
    if (local != SIZE_MAX) {
        SheetButton(body, "从本地位置续读", 0, y, kWidth, kButton, false, [](lv_event_t*) {
            ReadChapter(view.ResumeIndex(), Entry::Resume);
        });
        y += kButton + kGap;
    }
    if (view.cloud_checked && local != SIZE_MAX && !view.save_failed && !view.save &&
        !CloudAligned() && (!view.cloud.present || remote != SIZE_MAX)) {
        if (view.local_units >= 0) {
            SheetButton(body, "上传本机进度到云端", 0, y, kWidth, kButton, false, [](lv_event_t*) {
                Begin(Action::Handoff);
            });
            y += kButton + kGap;
        } else {
            line("先打开本地进度后再上传到云端");
        }
    }
    SheetButton(body, "检查云端进度", 0, y, kWidth, kButton, false, [](lv_event_t*) {
        Begin(Action::Progress);
    });
}

void DrawDownloadPanel() {
    if (!view.shelf || !view.catalog || view.book >= view.shelf->size()) return;
    const auto& book = view.shelf->at(view.book);
    const size_t total = view.catalog->size();
    const bool downloading = view.busy && view.action == Action::CacheChapters;
    const size_t cached = view.epub_ready ? total :
                          downloading && !view.batch_wrt ? view.batch_cached : view.offline_count;
    const size_t wrt = downloading && view.batch_wrt ? view.batch_cached : view.wrt_count;
    const auto& health = view.health;

    int y = 0;
    const int back_w = UiSx(84);
    if (view.confirm_remove) {
        const int half = (kWidth - kGap) / 2;
        Text(body, book.title, 0, -3 * kButton, kWidth, UiFontRole::Emphasis);
        Text(body, "清除本书的章节和离线 EPUB？", 0, -2 * kButton, kWidth);
        Text(body, "保留阅读进度、目录和已导出的书籍", 0, -kButton, kWidth, UiFontRole::Caption);
        Button("取消", 0, height / 2, half, Back);
        Button("确认清除", half + kGap, height / 2, half, [](lv_event_t*) {
            view.confirm_remove = view.paused = view.retry = false;
            Begin(Action::Remove);
        });
        return;
    }
    if (!view.busy || (view.action != Action::Inspect && view.action != Action::Remove))
        Button(view.busy ? (view.action == Action::CacheChapters ? "暂停" : "取消") : "返回",
               kWidth - back_w, y, back_w, Back);
    if (!view.busy)
        Button("复检", kWidth - 2 * back_w - kGap, y, back_w, [](lv_event_t*) { OpenDownloads(); });
    PosText(body, "全书缓存检查", 0, y, kWidth - 2 * (back_w + kGap), kButton, UiFontRole::Emphasis, LV_TEXT_ALIGN_LEFT);
    y += kButton + UiSy(12);

    // Status summary card
    const int card_pad = UiSx(16);
    const int card_h = UiSy(view.busy && view.download_total ? 210 : 172);
    auto* card = lv_obj_create(body);
    lv_obj_remove_style_all(card);
    lv_obj_set_pos(card, 0, y);
    lv_obj_set_size(card, kWidth, card_h);
    lv_obj_set_style_bg_color(card, UiColorBackground(), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(card, UiSx(2), 0);
    lv_obj_set_style_border_color(card, UiColorForeground(), 0);
    lv_obj_set_style_radius(card, UiSx(10), 0);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    int cy = card_pad;
    const int cw = kWidth - 2 * card_pad;
    PosText(card, book.title, card_pad, cy, cw, UiSy(34), UiFontRole::Emphasis, LV_TEXT_ALIGN_LEFT);
    cy += UiSy(38);
    const std::string counts = "完整 " + std::to_string(health.complete) + "/" + std::to_string(total) +
                               "  ·  WRT " + std::to_string(wrt) + "  ·  离线包 " + std::to_string(cached);
    PosText(card, view.health_ready ? counts : (view.busy ? "正在校验全书…" : "检查未完成"),
            card_pad, cy, cw, UiSy(30), UiFontRole::Caption, LV_TEXT_ALIGN_LEFT);
    cy += UiSy(34);
    auto storage = std::string(view.epub_ready ? "含 EPUB  ·  " : "") + "本书 " + FormatBytes(view.cache_bytes);
    if (view.free_bytes != UINT64_MAX) storage += "  ·  剩余 " + FormatBytes(view.free_bytes);
    std::string status;
    if (view.health_ready)
        status = "损坏 " + std::to_string(health.damaged) + "  ·  缺失 " + std::to_string(health.missing) +
                 "  ·  受限 " + std::to_string(health.restricted);
    if (downloading) status = view.restriction_note.empty() ? "仅下载有权限的章节，暂停后可继续" : view.restriction_note;
    PosText(card, status, card_pad, cy, cw, UiSy(30), UiFontRole::Caption, LV_TEXT_ALIGN_LEFT);
    cy += UiSy(34);
    if (!ProgressOnline() && (health.damaged || health.missing)) storage = "联网后可补齐缺章  ·  " + storage;
    PosText(card, view.message.empty() ? storage : view.message,
            card_pad, cy, cw, UiSy(30), UiFontRole::Caption, LV_TEXT_ALIGN_LEFT);
    if (view.busy && view.download_total > 0) {
        cy += UiSy(38);
        auto* bar = lv_bar_create(card);
        lv_obj_set_pos(bar, card_pad, cy);
        lv_obj_set_size(bar, cw, UiSy(16));
        lv_bar_set_range(bar, 0, int(view.download_total));
        lv_bar_set_value(bar, int(std::min(view.download_done, view.download_total)), LV_ANIM_OFF);
        lv_obj_set_style_bg_color(bar, UiColorBackground(), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_set_style_border_width(bar, UiSx(1), LV_PART_MAIN);
        lv_obj_set_style_border_color(bar, UiColorForeground(), LV_PART_MAIN);
        lv_obj_set_style_bg_color(bar, UiColorForeground(), LV_PART_INDICATOR);
        lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, LV_PART_INDICATOR);
    }
    y += card_h + UiSy(22);

    const int btn_h = UiSy(46);
    const int btn_gap = UiSy(12);
    if (view.busy) {
        if (view.action != Action::Inspect && view.action != Action::Remove)
            SheetButton(body, view.action == Action::CacheChapters ? "暂停下载" : "取消任务",
                        0, y, kWidth, btn_h, false, Back);
        return;
    }

    if (!view.health_ready) return;
    if (book.format != WR_FORMAT_PDF && wrt < total && (view.catalog_online || cached)) {
        const char* label = view.batch_wrt && view.retry ? "重试缺失章节（WRT）" :
                            wrt ? "继续缓存全书（WRT 纯文本）" : "全书缓存为 WRT 纯文本";
        SheetButton(body, label, 0, y, kWidth, btn_h, true, [](lv_event_t*) { StartBatchCache(0, true); });
        y += btn_h + btn_gap;
    }
    const bool online = ProgressOnline();
    if (book.format != WR_FORMAT_PDF && (health.local || (online && (health.damaged || health.missing)))) {
        SheetButton(body, online ? "一键修复并补齐" : "一键修复（本地）", 0, y, kWidth, btn_h, false,
                    [](lv_event_t*) { StartBatchCache(0, true, true); });
        y += btn_h + btn_gap;
    }
    if (view.catalog_online && book.format != WR_FORMAT_PDF) {
        if (cached < total) {
            const char* all = !view.batch_wrt && !view.download_limit && view.retry ? "重试全书离线缓存" :
                              cached ? "继续缓存全书（原包）" : "缓存全书（原包 WRZ）";
            SheetButton(body, all, 0, y, kWidth, btn_h, false, [](lv_event_t*) { StartBatchCache(0); });
            y += btn_h + btn_gap;
            SheetButton(body, view.download_limit && view.retry ? "重试后续 20 章" :
                              view.download_limit && view.paused ? "继续后续 20 章" : "从阅读位置缓存 20 章",
                        0, y, kWidth, btn_h, false, [](lv_event_t*) { StartBatchCache(20); });
            y += btn_h + btn_gap;
        }
        SheetButton(body, view.epub_ready ? "重新生成完整 EPUB 3" : "生成完整 EPUB 3（含封面与插图）",
                    0, y, kWidth, btn_h, false, [](lv_event_t*) { StartBuildEpub(); });
        y += btn_h + btn_gap;
    }

    if (view.epub_ready && !view.epub_path.empty()) {
        SheetButton(body, "用本机原生阅读器打开 EPUB", 0, y, kWidth, btn_h, true, [](lv_event_t*) {
            const std::string epub = view.epub_path;
            if (epub.empty()) return;
            Cancel();
            ClearReaderWidgets();
            DropReaderFont();
            ScreenLoadReplace(BookScreen::CreateRecent(epub));
        });
        y += btn_h + btn_gap;
        SheetButton(body, "导出 EPUB 到本机书库目录", 0, y, kWidth, btn_h, false,
                    [](lv_event_t*) { Begin(Action::ExportEpub); });
        y += btn_h + btn_gap;
    }
    if (view.cache_bytes && !view.busy)
        SheetButton(body, "清除本书缓存", 0, y, kWidth, btn_h, false, [](lv_event_t*) {
            view.confirm_remove = view.dirty = true;
        });
}

void DrawReaderOverlay(const std::vector<size_t>& page_notes) {
    const int bar_h = UiSy(54);
    auto* top_bar = lv_obj_create(reader_root);
    lv_obj_remove_style_all(top_bar);
    lv_obj_set_pos(top_bar, 0, status_height);
    lv_obj_set_size(top_bar, LV_HOR_RES, bar_h);
    lv_obj_set_style_bg_color(top_bar, UiColorBackground(), 0);
    lv_obj_set_style_bg_opa(top_bar, LV_OPA_COVER, 0);
    lv_obj_set_style_border_side(top_bar, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(top_bar, UiSx(2), 0);
    lv_obj_set_style_border_color(top_bar, UiColorForeground(), 0);
    lv_obj_add_flag(top_bar, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(top_bar, [](lv_event_t* e) { lv_event_stop_bubbling(e); }, LV_EVENT_CLICKED, nullptr);

    const int pad = kScreenListSideInset;
    const int btn_w = UiSx(84);
    const int btn_h = UiSy(38);
    const int btn_y = (bar_h - btn_h) / 2;
    SheetButton(top_bar, "目录", pad, btn_y, btn_w, btn_h, false, [](lv_event_t* e) {
        lv_event_stop_bubbling(e);
        LeaveReaderToCatalog();
    });
    int right_edge = LV_HOR_RES - pad - btn_w;
    SheetButton(top_bar, "关闭", right_edge, btn_y, btn_w, btn_h, false, [](lv_event_t* e) {
        lv_event_stop_bubbling(e);
        view.menu_open = false;
        view.font_picker = false;
        view.dirty = true;
    });
    const int set_w = UiSx(76);
    right_edge -= set_w + kGap;
    SheetButton(top_bar, "设置", right_edge, btn_y, set_w, btn_h, false, [](lv_event_t* e) {
        lv_event_stop_bubbling(e);
        OpenSettingsPage(0);
    });
    if (!page_notes.empty()) {
        const int note_w = UiSx(72);
        right_edge -= note_w + kGap;
        const std::string nlbl = "注(" + std::to_string(page_notes.size()) + ")";
        SheetButton(top_bar, nlbl.c_str(), right_edge, btn_y, note_w, btn_h, false, [](lv_event_t* e) {
            lv_event_stop_bubbling(e);
            view.menu_open = false;
            view.font_picker = false;
            view.footnote_open = true;
            view.dirty = true;
        });
    }
    const auto& ch = view.catalog->at(view.current);
    const auto title = std::to_string(view.current + 1) + "  " + ch.title;
    const int title_x = pad + btn_w + kGap;
    PosText(top_bar, title, title_x, 0, std::max<int>(40, right_edge - title_x - kGap), bar_h,
            UiFontRole::Emphasis, LV_TEXT_ALIGN_CENTER);

    const int sheet_pad = UiSx(16);
    const int sheet_w = LV_HOR_RES - 2 * kGap;
    const int inner_w = sheet_w - 2 * sheet_pad;
    const int row_h = UiSy(44);
    const int row_gap = UiSy(12);
    const int label_w = UiSx(64);
    const int ctrl_x = sheet_pad + label_w;
    const int ctrl_w = inner_w - label_w;

    int sheet_h = 0;
    if (view.font_picker) {
        const size_t total = view.font_choices.size();
        const size_t visible = std::min(kFontPickerPageSize, total > view.font_page * kFontPickerPageSize
                                                                 ? total - view.font_page * kFontPickerPageSize
                                                                 : 0);
        const bool hint = total <= 2;
        sheet_h = 2 * sheet_pad + row_h + row_gap + int(visible) * (row_h + row_gap) +
                  (total > kFontPickerPageSize ? row_h + row_gap : 0) + (hint ? UiSy(36) : 0);
    } else {
        sheet_h = 2 * sheet_pad + 7 * row_h + 6 * row_gap;
    }

    auto* sheet = lv_obj_create(reader_root);
    lv_obj_remove_style_all(sheet);
    lv_obj_set_size(sheet, sheet_w, sheet_h);
    lv_obj_set_pos(sheet, kGap, LV_VER_RES - sheet_h - kGap);
    lv_obj_set_style_bg_color(sheet, UiColorBackground(), 0);
    lv_obj_set_style_bg_opa(sheet, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(sheet, UiSx(2), 0);
    lv_obj_set_style_border_color(sheet, UiColorForeground(), 0);
    lv_obj_set_style_radius(sheet, UiSx(10), 0);
    lv_obj_clear_flag(sheet, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(sheet, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(sheet, [](lv_event_t* e) { lv_event_stop_bubbling(e); }, LV_EVENT_CLICKED, nullptr);

    int y = sheet_pad;
    if (view.font_picker) {
        SheetButton(sheet, "返回", sheet_pad, y, UiSx(86), row_h, false, [](lv_event_t* e) {
            lv_event_stop_bubbling(e);
            view.font_picker = false;
            view.dirty = true;
        });
        PosText(sheet, "选择阅读字体", sheet_pad + UiSx(94), y, inner_w - UiSx(94), row_h,
                UiFontRole::Emphasis, LV_TEXT_ALIGN_LEFT);
        y += row_h + row_gap;
        const size_t first = view.font_page * kFontPickerPageSize;
        const size_t end = std::min(view.font_choices.size(), first + kFontPickerPageSize);
        const std::string cur_file = BookReaderPrefsFontFile();
        for (size_t i = first; i < end; ++i) {
            const auto& fc = view.font_choices[i];
            const bool selected = fc.builtin_px
                                      ? (view.font_mode == fc.builtin_px ||
                                         (view.font_mode == 0 && !UsingSdFont() && fc.builtin_px == 30))
                                      : (UsingSdFont() && cur_file == fc.file);
            SheetButton(sheet, fc.label.c_str(), sheet_pad, y, inner_w, row_h, selected, [](lv_event_t* e) {
                lv_event_stop_bubbling(e);
                const size_t idx = reinterpret_cast<uintptr_t>(lv_event_get_user_data(e));
                if (idx >= view.font_choices.size()) return;
                const auto choice = view.font_choices[idx];
                if (choice.builtin_px) ApplyBuiltinFont(choice.builtin_px);
                else ApplySdFont(choice);
            }, static_cast<intptr_t>(i));
            y += row_h + row_gap;
        }
        if (view.font_choices.size() > kFontPickerPageSize) {
            const size_t pages = (view.font_choices.size() + kFontPickerPageSize - 1) / kFontPickerPageSize;
            const int pw = UiSx(100);
            if (view.font_page > 0) {
                SheetButton(sheet, "上一页", sheet_pad, y, pw, row_h, false, [](lv_event_t* e) {
                    lv_event_stop_bubbling(e);
                    if (view.font_page > 0) --view.font_page;
                    view.dirty = true;
                });
            }
            if (view.font_page + 1 < pages) {
                SheetButton(sheet, "下一页", sheet_pad + inner_w - pw, y, pw, row_h, false, [](lv_event_t* e) {
                    lv_event_stop_bubbling(e);
                    ++view.font_page;
                    view.dirty = true;
                });
            }
            PosText(sheet, std::to_string(view.font_page + 1) + " / " + std::to_string(pages),
                    sheet_pad + pw, y, inner_w - 2 * pw, row_h, UiFontRole::Caption);
        } else if (view.font_choices.size() <= 2) {
            PosText(sheet,
                    RomFontSupported() ? "可在「设置→系统字体」将 SD 字体烧入 10 MB ROM"
                                       : "放 .ttf/.otf 到 SD 卡 fonts_ttf/ 可解决生僻字缺字",
                    sheet_pad, y, inner_w, UiSy(32), UiFontRole::Caption, LV_TEXT_ALIGN_CENTER);
        }
        return;
    }

    // Row 1: Chapter navigation & progress summary
    const int nav_w = UiSx(110);
    if (view.current > 0) {
        SheetButton(sheet, "上一章", sheet_pad, y, nav_w, row_h, false, [](lv_event_t* e) {
            lv_event_stop_bubbling(e);
            ReadChapter(view.current - 1, Entry::First);
        });
    }
    if (view.current + 1 < view.catalog->size()) {
        SheetButton(sheet, "下一章", sheet_pad + inner_w - nav_w, y, nav_w, row_h, false, [](lv_event_t* e) {
            lv_event_stop_bubbling(e);
            ReadChapter(view.current + 1, Entry::First);
        });
    } else {
        SheetButton(sheet, "读完", sheet_pad + inner_w - nav_w, y, nav_w, row_h, false, [](lv_event_t* e) {
            lv_event_stop_bubbling(e);
            LeaveReaderToCatalog();
        });
    }
    const auto status = std::to_string(view.page + 1) + " / " + std::to_string(view.layout.Pages()) +
                        "  ·  " + (view.save_failed ? "进度未保存" : view.source);
    PosText(sheet, status, sheet_pad + nav_w + kGap, y, inner_w - 2 * (nav_w + kGap), row_h, UiFontRole::Caption);
    y += row_h + row_gap;

    // Row 2: Font selection & size controls
    PosText(sheet, "字体", sheet_pad, y, label_w, row_h, UiFontRole::Caption, LV_TEXT_ALIGN_LEFT);
    const int size_area = UiSx(176);
    const int font_btn_w = ctrl_w - size_area - kGap;
    const auto font_label = CurrentFontSummary() + " >";
    SheetButton(sheet, font_label.c_str(), ctrl_x, y, font_btn_w, row_h, false, [](lv_event_t* e) {
        lv_event_stop_bubbling(e);
        ScanFontChoices();
        view.font_page = 0;
        view.font_picker = true;
        view.dirty = true;
    });
    const int sx = ctrl_x + font_btn_w + kGap;
    if (UsingTtfFont()) {
        const int bw = UiSx(52);
        SheetButton(sheet, "A-", sx, y, bw, row_h, false, [](lv_event_t* e) {
            lv_event_stop_bubbling(e);
            StepTtfSize(-2);
        });
        PosText(sheet, std::to_string(BookReaderPrefsFontSize()), sx + bw, y, size_area - 2 * bw, row_h,
                UiFontRole::Caption);
        SheetButton(sheet, "A+", sx + size_area - bw, y, bw, row_h, false, [](lv_event_t* e) {
            lv_event_stop_bubbling(e);
            StepTtfSize(2);
        });
    } else if (!UsingSdFont()) {
        const int bw = (size_area - kGap) / 2;
        const bool is_small = view.font_mode == 25;
        SheetButton(sheet, "小 25", sx, y, bw, row_h, is_small, [](lv_event_t* e) {
            lv_event_stop_bubbling(e);
            ApplyBuiltinFont(25);
        });
        SheetButton(sheet, "大 30", sx + bw + kGap, y, size_area - bw - kGap, row_h, !is_small, [](lv_event_t* e) {
            lv_event_stop_bubbling(e);
            ApplyBuiltinFont(30);
        });
    } else {
        PosText(sheet, "位图固定", sx, y, size_area, row_h, UiFontRole::Caption);
    }
    y += row_h + row_gap;

    auto draw_four = [&](const char* name, const char* const labels[4], int active, lv_event_cb_t cb) {
        PosText(sheet, name, sheet_pad, y, label_w, row_h, UiFontRole::Caption, LV_TEXT_ALIGN_LEFT);
        const int bw = (ctrl_w - 3 * kGap) / 4;
        for (int i = 0; i < 4; ++i) {
            const int bx = ctrl_x + i * (bw + kGap);
            const int w = i == 3 ? (ctrl_x + ctrl_w - bx) : bw;
            SheetButton(sheet, labels[i], bx, y, w, row_h, active == i, cb, i);
        }
        y += row_h + row_gap;
    };

    // Row 3: Line spacing
    static constexpr const char* kSpacingNames[4] = {"紧凑", "标准", "宽松", "特宽"};
    const int sp = BookReaderPrefsTextValue(BookTextOption::LineGap) < 0 ? BookReaderPrefsSpacingPreset() : -1;
    draw_four("行距", kSpacingNames, sp, [](lv_event_t* e) {
        lv_event_stop_bubbling(e);
        const int preset = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
        BookReaderPrefsSetTextValue(BookTextOption::LineGap, -1);
        BookReaderPrefsSetSpacingPreset(preset);
        RelayoutChapter(Entry::Resume, true);
    });

    // Row 4: Paragraph gap
    static constexpr const char* kParaNames[4] = {"无", "标准", "宽松", "特宽"};
    const int cur_para = ActiveParaGap(ActiveReaderFont()->line_height);
    int para_sel = -1;
    for (int i = 0; i < 4; ++i) {
        if (cur_para == kParaPresets[i]) para_sel = i;
    }
    draw_four("段距", kParaNames, para_sel, [](lv_event_t* e) {
        lv_event_stop_bubbling(e);
        const int idx = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
        if (idx >= 0 && idx < 4) {
            BookReaderPrefsSetParaGapPreset(idx);
            BookReaderPrefsSetTextValue(BookTextOption::ParaGap, kParaPresets[idx]);
            RelayoutChapter(Entry::Resume, true);
        }
    });

    // Row 5: Margins
    static constexpr const char* kMarginNames[4] = {"窄", "标准", "宽", "特宽"};
    const int mp = BookReaderPrefsTextValue(BookTextOption::MarginLeft) < 0 ? BookReaderPrefsMarginPreset() : -1;
    draw_four("边距", kMarginNames, mp, [](lv_event_t* e) {
        lv_event_stop_bubbling(e);
        const int preset = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
        for (auto opt : {BookTextOption::Margin, BookTextOption::MarginTop, BookTextOption::MarginBottom,
                         BookTextOption::MarginLeft, BookTextOption::MarginRight})
            BookReaderPrefsSetTextValue(opt, -1);
        BookReaderPrefsSetMarginPreset(preset);
        RelayoutChapter(Entry::Resume, true);
    });

    // Row 6: Toggles (Indent, Alignment, Illustrations, Antialias)
    const int tw = (inner_w - 3 * kGap) / 4;
    const bool indent_on = BookReaderPrefsTextValue(BookTextOption::Indent) > 0;
    const bool justify_on = BookReaderPrefsTextAlign() == kBookReaderTextAlignJustify;
    const bool img_on = BookReaderPrefsInlineImages() != 0;
    const bool aa_on = BookReaderPrefsAntialias() != 0;
    SheetButton(sheet, indent_on ? "缩进:开" : "缩进:关", sheet_pad, y, tw, row_h, indent_on,
                [](lv_event_t* e) {
        lv_event_stop_bubbling(e);
        BookReaderPrefsSetTextValue(BookTextOption::Indent,
                                    BookReaderPrefsTextValue(BookTextOption::Indent) > 0 ? 0 : 2);
        RelayoutChapter(Entry::Resume, true);
    });
    SheetButton(sheet, justify_on ? "两端对齐" : "左对齐", sheet_pad + tw + kGap, y, tw, row_h, justify_on,
                [](lv_event_t* e) {
        lv_event_stop_bubbling(e);
        BookReaderPrefsSetTextAlign(BookReaderPrefsTextAlign() == kBookReaderTextAlignJustify
                                        ? kBookReaderTextAlignLeft
                                        : kBookReaderTextAlignJustify);
        RequestDraw();
    });
    SheetButton(sheet, img_on ? "插图:开" : "插图:关", sheet_pad + 2 * (tw + kGap), y, tw, row_h, img_on,
                [](lv_event_t* e) {
        lv_event_stop_bubbling(e);
        BookReaderPrefsSetInlineImages(BookReaderPrefsInlineImages() ? 0 : 1);
        RelayoutChapter(Entry::Resume, true);
    });
    SheetButton(sheet, aa_on ? "抗锯齿" : "黑白字", sheet_pad + 3 * (tw + kGap), y,
                inner_w - 3 * (tw + kGap), row_h, aa_on, [](lv_event_t* e) {
        lv_event_stop_bubbling(e);
        BookReaderPrefsSetAntialias(BookReaderPrefsAntialias() ? 0 : 1);
        BookReaderPrefsSyncGlyphAa(1);
        RequestDraw();
    });

    y += row_h + row_gap;
    const int half = (inner_w - kGap) / 2;
    const bool footer = view.reader_flags & kFooter;
    const bool preload = view.reader_flags & kPrefetch;
    SheetButton(sheet, footer ? "页脚已显示" : "沉浸阅读", sheet_pad, y, half, row_h, !footer, [](lv_event_t* e) {
        lv_event_stop_bubbling(e);
        view.reader_flags ^= kFooter;
        SaveReaderFlags(view.reader_flags);
        RelayoutChapter(Entry::Resume, true);
    });
    SheetButton(sheet, preload ? "下一章预载已开" : "下一章预载已关",
                sheet_pad + half + kGap, y, half, row_h, preload, [](lv_event_t* e) {
        lv_event_stop_bubbling(e);
        if (view.busy) return;
        view.reader_flags ^= kPrefetch;
        SaveReaderFlags(view.reader_flags);
        if (view.reader_flags & kPrefetch) view.preload_pending = true;
        else DropPreload();
        RequestDraw();
    });
}

void DrawReaderLabelsFallback(lv_obj_t* parent, const lv_font_t* font, const LayoutConfig& cfg, bool justify,
                              size_t begin, size_t end) {
    for (size_t i = begin; i < end; ++i) {
        const auto& ln = view.layout.lines[i];
        if (ln.image_index >= 0 || ln.length == 0 || ln.offset > view.chapter->text.size()) continue;
        const std::string line_text = view.chapter->text.substr(ln.offset, ln.length);
        const int copies = ln.heading ? 2 : 1;
        for (int dx = 0; dx < copies; ++dx) {
            auto* label = lv_label_create(parent);
            lv_obj_set_style_text_font(label, font, 0);
            lv_obj_set_style_text_color(label, UiColorForeground(), 0);
            lv_obj_set_style_text_letter_space(label, cfg.letter_gap, 0);
            lv_obj_set_style_text_opa(label, LV_OPA_TRANSP, 0);
            lv_label_set_long_mode(label, LV_LABEL_LONG_CLIP);
            lv_obj_set_size(label, std::max<int>(1, cfg.width - int(ln.x)), cfg.line_height);
            lv_obj_set_pos(label, ln.x + dx, ln.y);
            lv_obj_clear_flag(label, LV_OBJ_FLAG_CLICKABLE);
            lv_label_set_text(label, line_text.c_str());
            lv_obj_add_event_cb(label, (!ln.heading && justify && ln.wrapped) ? DrawJustifiedTextLabel : DrawCompactTextLabel,
                                LV_EVENT_DRAW_MAIN_END, nullptr);
        }
    }
}

void BuildFooterBar(int ml, int width, const std::string& left_text, const std::string& right_text,
                    const std::vector<size_t>& page_notes) {
    const int footer_y = LV_VER_RES - kReaderFooterH;
    if (!rcanvas.footer_bar || !lv_obj_is_valid(rcanvas.footer_bar)) {
        rcanvas.footer_bar = lv_obj_create(reader_root);
        lv_obj_remove_style_all(rcanvas.footer_bar);
        lv_obj_set_pos(rcanvas.footer_bar, 0, footer_y);
        lv_obj_set_size(rcanvas.footer_bar, LV_HOR_RES, kReaderFooterH);
        lv_obj_clear_flag(rcanvas.footer_bar, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_clear_flag(rcanvas.footer_bar, LV_OBJ_FLAG_CLICKABLE);
    }
    const bool note_presence_changed = (page_notes.empty() != (rcanvas.note_count == 0));
    const bool ready = rcanvas.footer_left && lv_obj_is_valid(rcanvas.footer_left) &&
                       rcanvas.footer_right && lv_obj_is_valid(rcanvas.footer_right) &&
                       !note_presence_changed;
    if (ready) {
        if (left_text != rcanvas.left_text) {
            rcanvas.left_text = left_text;
            lv_label_set_text(rcanvas.footer_left, left_text.c_str());
        }
        if (right_text != rcanvas.right_text) {
            rcanvas.right_text = right_text;
            lv_label_set_text(rcanvas.footer_right, right_text.c_str());
        }
        if (page_notes.size() != rcanvas.note_count && rcanvas.footer_note && lv_obj_is_valid(rcanvas.footer_note)) {
            rcanvas.note_count = page_notes.size();
            if (auto* lbl = lv_obj_get_child(rcanvas.footer_note, 0)) {
                const std::string nlbl = "注 " + std::to_string(page_notes.size());
                lv_label_set_text(lbl, nlbl.c_str());
            }
        }
        return;
    }

    lv_obj_clean(rcanvas.footer_bar);
    rcanvas.footer_left = nullptr;
    rcanvas.footer_right = nullptr;
    rcanvas.footer_note = nullptr;
    rcanvas.left_text = left_text;
    rcanvas.right_text = right_text;
    rcanvas.note_count = page_notes.size();

    int right_limit = ml + width;
    if (!page_notes.empty()) {
        const int note_w = UiSx(68);
        const int note_h = UiSy(30);
        right_limit -= note_w + kGap;
        const std::string nlbl = "注 " + std::to_string(page_notes.size());
        rcanvas.footer_note = SheetButton(rcanvas.footer_bar, nlbl.c_str(), right_limit + kGap,
                                          (kReaderFooterH - note_h) / 2, note_w, note_h, false, [](lv_event_t* e) {
            lv_event_stop_bubbling(e);
            view.menu_open = false;
            view.font_picker = false;
            view.footnote_open = true;
            RequestDraw();
        });
    }
    const int avail_footer = std::max<int>(80, right_limit - ml);
    const int right_w = std::min<int>(avail_footer / 2, UiSx(260));
    rcanvas.footer_left = PosText(rcanvas.footer_bar, left_text, ml, 0,
                                  std::max<int>(40, avail_footer - right_w - kGap), kReaderFooterH,
                                  UiFontRole::Caption, LV_TEXT_ALIGN_LEFT);
    rcanvas.footer_right = PosText(rcanvas.footer_bar, right_text, right_limit - right_w, 0, right_w,
                                   kReaderFooterH, UiFontRole::Caption, LV_TEXT_ALIGN_RIGHT);
}

void DrawReader() {
    const int64_t draw_start_us = esp_timer_get_time();
    SetChrome(true, view.menu_open);
    EnsurePreRenderInit();
    EnsureReaderFont();
    const auto* font = ActiveReaderFont();
    const auto* layout_font = ActiveLayoutFont();
    int ml = 0, mr = 0, mt = 0, mb = 0;
    const auto cfg = BuildLayoutConfig(font, ml, mr, mt, mb);
    const auto sig = BuildRenderSignature(cfg, font, layout_font);
    SyncRenderSignature(sig);
    PrunePreRenderWindow(view.page);

    const size_t begin = view.layout.PageBegin(view.page);
    const size_t end = view.layout.PageEnd(view.page);

    // 1. 尝试命中预渲染缓存；若该页正好在后台光栅化中则提权等待接管；否则同步光栅化单张 L8 位图
    std::shared_ptr<RasterImage> page_raster;
    bool page_has_text = false;
    bool page_from_next = false;
    int64_t prewarm_us = 0, raster_us = 0;
    const char* cache_source = "miss";
    uint64_t pgen = 0;
    bool found = false;
    auto try_lookup = [&]() {
        std::lock_guard<std::mutex> lock(prerender.mutex);
        pgen = prerender.page_gen;
        const RenderKey wanted{pgen, view.page};
        for (const auto& entry : prerender.pages) {
            if (entry.key == wanted) {
                page_raster = entry.raster;
                page_has_text = entry.has_text;
                page_from_next = entry.from_next_chapter;
                prewarm_us = entry.prewarm_us;
                raster_us = entry.raster_us;
                return true;
            }
        }
        return false;
    };
    found = try_lookup();
    if (found) {
        cache_source = !page_has_text ? "img" : (page_from_next ? "next_ch" : "hit");
    } else {
        // 检查后台是否正好在渲本页：提权等一小会直接复用，避免重做
        bool wait_inflight = false;
        {
            std::lock_guard<std::mutex> lock(prerender.mutex);
            if (prerender.running.load(std::memory_order_acquire) && !prerender.inflight_next_chapter &&
                prerender.inflight_key == RenderKey{prerender.page_gen, view.page}) {
                wait_inflight = true;
                if (prerender.task) vTaskPrioritySet(prerender.task, tskIDLE_PRIORITY + 2);
            }
        }
        if (wait_inflight && prerender.idle_sem) {
            if (xSemaphoreTake(prerender.idle_sem, pdMS_TO_TICKS(250)) == pdTRUE) {
                xSemaphoreGive(prerender.idle_sem);
                found = try_lookup();
                if (found) cache_source = page_has_text ? "inflight" : "img";
            }
        }
    }
    if (!found) {
        if (prerender.running.load(std::memory_order_acquire)) {
            prerender.cancel.store(true, std::memory_order_release);
        }
        const bool ok = RasterizePageSlice(*view.chapter, view.layout.lines.data() + begin, end - begin, sig,
                                           view.font_mode == 0, page_raster, page_has_text, prewarm_us, raster_us,
                                           nullptr);
        if (ok) {
            cache_source = page_has_text ? "miss" : "img";
            std::lock_guard<std::mutex> lock(prerender.mutex);
            if (prerender.page_gen == pgen) {
                prerender.pages.push_back(CachedPage{RenderKey{pgen, view.page}, page_raster, page_has_text,
                                                     false, prewarm_us, raster_us});
            }
        } else {
            cache_source = "fallback";
        }
    }

    // 2. 纯阅读翻页优先复用 page_box / text_image / footer，避免整棵控件树销毁重建
    const bool want_overlay = view.menu_open || view.footnote_open;
    const bool want_footer = !want_overlay && (view.reader_flags & kFooter) != 0;
    const bool want_notice = !want_overlay && !want_footer && (!view.message.empty() || view.save_failed);
    const bool can_reuse = !want_overlay && !rcanvas.has_overlay && !want_notice && !rcanvas.notice_btn &&
                           rcanvas.page_box && lv_obj_is_valid(rcanvas.page_box) &&
                           rcanvas.img_layer && lv_obj_is_valid(rcanvas.img_layer) &&
                           rcanvas.has_footer == want_footer &&
                           rcanvas.ml == ml && rcanvas.mt == mt && rcanvas.w == cfg.width && rcanvas.h == cfg.height;

    const auto content_role = sig.antialias ? EpdContentRole::UiAntialias : EpdContentRole::UiMonochrome;
    if (!can_reuse) {
        ClearReaderWidgets();
        rcanvas.page_box = lv_obj_create(reader_root);
        lv_obj_remove_style_all(rcanvas.page_box);
        lv_obj_set_pos(rcanvas.page_box, ml, mt);
        lv_obj_set_size(rcanvas.page_box, cfg.width, cfg.height);
        lv_obj_clear_flag(rcanvas.page_box, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_clear_flag(rcanvas.page_box, LV_OBJ_FLAG_CLICKABLE);
        EpdSetContentRole(rcanvas.page_box, content_role);

        rcanvas.text_image = lv_image_create(rcanvas.page_box);
        lv_obj_remove_style_all(rcanvas.text_image);
        lv_obj_set_pos(rcanvas.text_image, 0, 0);
        lv_obj_clear_flag(rcanvas.text_image, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_clear_flag(rcanvas.text_image, LV_OBJ_FLAG_CLICKABLE);
        auto* holder = new (std::nothrow) TextRasterHolder{};
        lv_obj_set_user_data(rcanvas.text_image, holder);
        lv_obj_add_event_cb(
            rcanvas.text_image,
            [](lv_event_t* e) {
                auto* target = static_cast<lv_obj_t*>(lv_event_get_target(e));
                auto* h = static_cast<TextRasterHolder*>(lv_obj_get_user_data(target));
                if (h) {
                    if (h->raster) {
                        lv_image_cache_drop(&h->raster->dsc);
                        lv_image_header_cache_drop(&h->raster->dsc);
                    }
                    delete h;
                    lv_obj_set_user_data(target, nullptr);
                }
                if (rcanvas.text_image == target) rcanvas.text_image = nullptr;
            },
            LV_EVENT_DELETE, nullptr);

        rcanvas.img_layer = lv_obj_create(rcanvas.page_box);
        lv_obj_remove_style_all(rcanvas.img_layer);
        lv_obj_set_pos(rcanvas.img_layer, 0, 0);
        lv_obj_set_size(rcanvas.img_layer, cfg.width, cfg.height);
        lv_obj_clear_flag(rcanvas.img_layer, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_clear_flag(rcanvas.img_layer, LV_OBJ_FLAG_CLICKABLE);

        rcanvas.ml = ml;
        rcanvas.mt = mt;
        rcanvas.w = cfg.width;
        rcanvas.h = cfg.height;
        rcanvas.has_footer = want_footer;
        rcanvas.has_overlay = want_overlay;
        rcanvas.has_images = false;
    } else {
        EpdSetContentRole(rcanvas.page_box, content_role);
    }

    // 3. 更新正文位图（非抗锯齿走 1-bit I1，抗锯齿走 L8；命中缓存仅替换描述符指针，零重建）
    bool fallback_labels = false;
    bool active_src_i1 = false;
    if (rcanvas.text_image && lv_obj_is_valid(rcanvas.text_image)) {
        auto* holder = static_cast<TextRasterHolder*>(lv_obj_get_user_data(rcanvas.text_image));
        if (holder && page_raster && !page_raster->empty()) {
            if (holder->raster) {
                lv_image_cache_drop(&holder->raster->dsc);
                lv_image_header_cache_drop(&holder->raster->dsc);
            }
            holder->raster = std::move(page_raster);
            active_src_i1 = holder->raster->binary_i1;
            lv_image_set_src(rcanvas.text_image, &holder->raster->dsc);
            lv_obj_set_size(rcanvas.text_image, holder->raster->width, holder->raster->height);
            lv_obj_clear_flag(rcanvas.text_image, LV_OBJ_FLAG_HIDDEN);
            EpdSetContentRole(rcanvas.text_image, content_role);
        } else {
            if (holder && holder->raster) {
                lv_image_cache_drop(&holder->raster->dsc);
                lv_image_header_cache_drop(&holder->raster->dsc);
                holder->raster.reset();
            }
            lv_obj_add_flag(rcanvas.text_image, LV_OBJ_FLAG_HIDDEN);
            if (page_has_text) fallback_labels = true;
        }
    } else if (page_has_text) {
        fallback_labels = true;
    }
    lv_obj_invalidate(rcanvas.page_box);

    // 4. 仅在有插图或 OOM 回退时更新 img_layer（纯文字页零开销）
    bool page_has_imgs = false;
    for (size_t i = begin; i < end; ++i) {
        const auto& ln = view.layout.lines[i];
        if (ln.image_index >= 0 && size_t(ln.image_index) < view.chapter->images.size()) {
            page_has_imgs = true;
            break;
        }
    }
    if (rcanvas.has_images || page_has_imgs || fallback_labels) {
        lv_obj_clean(rcanvas.img_layer);
        rcanvas.has_images = page_has_imgs || fallback_labels;
        if (fallback_labels) {
            DrawReaderLabelsFallback(rcanvas.img_layer, font, cfg, sig.justify, begin, end);
        }
        if (page_has_imgs) {
            for (size_t i = begin; i < end; ++i) {
                const auto& ln = view.layout.lines[i];
                if (ln.image_index < 0 || size_t(ln.image_index) >= view.chapter->images.size()) continue;
                const auto& img_meta = view.chapter->images[size_t(ln.image_index)];
                const Picture* pic = nullptr;
                if (view.chapter_images) {
                    for (const auto& p : view.chapter_images->chapter_images) {
                        if (p.row == size_t(ln.image_index)) {
                            pic = &p;
                            break;
                        }
                    }
                }
                auto* slot = lv_obj_create(rcanvas.img_layer);
                lv_obj_remove_style_all(slot);
                lv_obj_set_pos(slot, ln.x, ln.y);
                lv_obj_set_size(slot, ln.draw_w, ln.draw_h);
                lv_obj_clear_flag(slot, LV_OBJ_FLAG_SCROLLABLE);
                lv_obj_clear_flag(slot, LV_OBJ_FLAG_CLICKABLE);
                if (pic && pic->image && !pic->image->empty()) {
                    Image(slot, pic->image, ln.draw_w / 2, ln.draw_h / 2,
                          ln.draw_w, ln.draw_h, false, EpdContentRole::Illustration);
                } else {
                    lv_obj_set_style_border_width(slot, UiSx(1), 0);
                    lv_obj_set_style_border_color(slot, UiColorForeground(), 0);
                    const std::string caption = img_meta.alt.empty() ? "[插图]" : ("[插图] " + img_meta.alt);
                    PosText(slot, caption, UiSx(8), 0, std::max<int>(20, ln.draw_w - UiSx(16)), ln.draw_h,
                            UiFontRole::Caption, LV_TEXT_ALIGN_CENTER);
                }
            }
        }
    }

    const auto page_notes = view.layout.PageFootnotes(*view.chapter, view.page);
    if (want_notice) {
        rcanvas.notice_btn = SheetButton(reader_root, view.save_failed ? "进度未保存" : view.message.c_str(),
                                         kGap, LV_VER_RES - kReaderFooterH, LV_HOR_RES - 2 * kGap, kReaderFooterH, true,
                                         [](lv_event_t*) {
            view.menu_open = true;
            RequestDraw();
        });
    }
    if (want_footer) {
        const auto& ch = view.catalog->at(view.current);
        const auto left_text = view.message.empty() ? ch.title : view.message;
        const auto right_text = std::to_string(view.page + 1) + " / " + std::to_string(view.layout.Pages()) +
                                "  ·  " + (view.save_failed ? "进度未保存" : view.source);
        BuildFooterBar(ml, cfg.width, left_text, right_text, page_notes);
    }

    if (view.footnote_open) DrawFootnotePopup(page_notes);
    else if (view.menu_open) DrawReaderOverlay(page_notes);

    if (perf.active && !perf.draw_done) {
        perf.t_draw_start_us = draw_start_us;
        perf.t_draw_end_us = esp_timer_get_time();
        perf.page = view.page;
        perf.pages = view.layout.Pages();
        perf.source = cache_source;
        perf.src_i1 = active_src_i1;
        perf.prewarm_us = prewarm_us;
        perf.raster_us = raster_us;
        perf.seq_before = EpdGetStats().submitted;
        perf.draw_done = true;
    }
    if (open_perf.active && !open_perf.draw_done) {
        open_perf.t_draw_start_us = draw_start_us;
        open_perf.t_draw_end_us = esp_timer_get_time();
        open_perf.page = view.page;
        open_perf.pages = view.layout.Pages();
        open_perf.cache_source = cache_source;
        open_perf.src_i1 = active_src_i1;
        open_perf.prewarm_us = prewarm_us;
        open_perf.raster_us = raster_us;
        open_perf.seq_before = EpdGetStats().submitted;
        open_perf.draw_done = true;
    }
}

void DrawSettingsTapZones() {
    BookTapZonesEnsureLoaded();
    const int row_h = UiSy(44);
    const int reset_w = UiSx(116);
    PosText(body, "触控分区（九宫格 · 与本地阅读共用）", 0, 0, kWidth - reset_w - kGap, row_h,
            UiFontRole::Emphasis, LV_TEXT_ALIGN_LEFT);
    SheetButton(body, "恢复默认", kWidth - reset_w, 0, reset_w, row_h, false, [](lv_event_t*) {
        BookTapZonesResetDefaults();
        view.tap_pick_cell = -1;
        view.settings_notice = "已恢复默认分区（左/中/右）";
        RequestDraw();
    });

    int y = row_h + kGap;
    const std::string hint =
        !view.settings_notice.empty()
            ? view.settings_notice
            : (view.tap_pick_cell >= 0 ? "请在下方为选中区域选择点击动作"
                                       : "点击任意一格修改动作（至少保留 1 格「唤醒菜单」）");
    PosText(body, hint, 0, y, kWidth, UiSy(30), UiFontRole::Caption, LV_TEXT_ALIGN_LEFT);
    y += UiSy(34) + kGap;

    static constexpr const char* kCellPosNames[9] = {
        "左上", "上中", "右上", "左中", "中央", "右中", "左下", "下中", "右下"
    };
    const int grid_gap = UiSx(10);
    const int cell_w = (kWidth - 2 * grid_gap) / 3;
    const int cell_h = UiSy(142);
    for (int cell = 0; cell < kBookTapZoneCellCount; ++cell) {
        const int r = cell / 3;
        const int c = cell % 3;
        const int cx = c * (cell_w + grid_gap);
        const int cy = y + r * (cell_h + grid_gap);
        const int cw = c == 2 ? (kWidth - cx) : cell_w;
        const bool selected = (view.tap_pick_cell == cell);
        auto* card = lv_button_create(body);
        lv_obj_remove_style_all(card);
        lv_obj_set_pos(card, cx, cy);
        lv_obj_set_size(card, cw, cell_h);
        lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(card, selected ? UiColorForeground() : UiColorBackground(), 0);
        lv_obj_set_style_border_width(card, UiSx(2), 0);
        lv_obj_set_style_border_color(card, UiColorForeground(), 0);
        lv_obj_set_style_radius(card, UiSx(8), 0);
        lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_event_cb(
            card,
            [](lv_event_t* e) {
                const int idx = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
                view.tap_pick_cell = (view.tap_pick_cell == idx) ? -1 : idx;
                view.settings_notice.clear();
                RequestDraw();
            },
            LV_EVENT_CLICKED, reinterpret_cast<void*>(static_cast<intptr_t>(cell)));

        auto* pos_lbl = lv_label_create(card);
        lv_obj_set_style_text_font(pos_lbl, UiFont(UiFontRole::Caption), 0);
        lv_obj_set_style_text_color(pos_lbl, selected ? UiColorBackground() : UiColorForeground(), 0);
        lv_obj_set_style_text_align(pos_lbl, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_width(pos_lbl, cw - UiSx(8));
        lv_label_set_text(pos_lbl, kCellPosNames[cell]);
        lv_obj_align(pos_lbl, LV_ALIGN_TOP_MID, 0, UiSy(26));

        auto* act_lbl = lv_label_create(card);
        lv_obj_set_style_text_font(act_lbl, UiFont(UiFontRole::Emphasis), 0);
        lv_obj_set_style_text_color(act_lbl, selected ? UiColorBackground() : UiColorForeground(), 0);
        lv_obj_set_style_text_align(act_lbl, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_width(act_lbl, cw - UiSx(8));
        lv_label_set_text(act_lbl, TapZoneActionLabel(BookTapZonesActionAt(cell)));
        lv_obj_align(act_lbl, LV_ALIGN_BOTTOM_MID, 0, -UiSy(28));
    }

    y += 3 * cell_h + 2 * grid_gap + UiSy(20);
    if (view.tap_pick_cell >= 0 && view.tap_pick_cell < kBookTapZoneCellCount) {
        const auto cur_action = BookTapZonesActionAt(view.tap_pick_cell);
        const std::string pick_title =
            std::string("设置「") + kCellPosNames[view.tap_pick_cell] + "」动作：";
        PosText(body, pick_title, 0, y, kWidth, UiSy(32), UiFontRole::Emphasis, LV_TEXT_ALIGN_LEFT);
        y += UiSy(36) + kGap;

        static constexpr BookTapZoneAction kWeReadTapActions[] = {
            BookTapZoneAction::kPrev,         BookTapZoneAction::kNext,     BookTapZoneAction::kMenu,
            BookTapZoneAction::kToc,          BookTapZoneAction::kBack,     BookTapZoneAction::kFullRefresh,
            BookTapZoneAction::kFontSettings, BookTapZoneAction::kSettings, BookTapZoneAction::kNone,
        };
        const int aw = (kWidth - 2 * grid_gap) / 3;
        const int ah = UiSy(50);
        for (int i = 0; i < 9; ++i) {
            const int r = i / 3;
            const int c = i % 3;
            const int ax = c * (aw + grid_gap);
            const int ay = y + r * (ah + grid_gap);
            const int w = c == 2 ? (kWidth - ax) : aw;
            const auto act = kWeReadTapActions[i];
            SheetButton(
                body, TapZoneActionLabel(act), ax, ay, w, ah, cur_action == act,
                [](lv_event_t* e) {
                    const auto chosen =
                        static_cast<BookTapZoneAction>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
                    if (view.tap_pick_cell < 0 || view.tap_pick_cell >= kBookTapZoneCellCount) return;
                    if (BookTapZonesSetAction(view.tap_pick_cell, chosen)) {
                        view.tap_pick_cell = -1;
                        view.settings_notice = "已保存（本地阅读同步生效）";
                    } else {
                        view.settings_notice = "至少保留 1 个「唤醒菜单」区域";
                    }
                    RequestDraw();
                },
                static_cast<intptr_t>(act));
        }
    }
}

void DrawSettingsFontPicker() {
    const int row_h = UiSy(48);
    const int gap = UiSy(12);
    PosText(body, "选择阅读字体（与本地阅读同步）", 0, 0, kWidth, row_h, UiFontRole::Emphasis, LV_TEXT_ALIGN_LEFT);
    int y = row_h + gap;
    const size_t per_page = kSettingsFontPageSize;
    const size_t total = view.font_choices.size();
    const size_t pages = std::max<size_t>(1, (total + per_page - 1) / per_page);
    if (view.font_page >= pages) view.font_page = pages - 1;
    const size_t first = view.font_page * per_page;
    const size_t end = std::min(total, first + per_page);
    const std::string cur_file = BookReaderPrefsFontFile();
    for (size_t i = first; i < end; ++i) {
        const auto& fc = view.font_choices[i];
        const bool selected = fc.builtin_px
                                  ? (view.font_mode == fc.builtin_px ||
                                     (view.font_mode == 0 && !UsingSdFont() && fc.builtin_px == 30))
                                  : (UsingSdFont() && cur_file == fc.file);
        SheetButton(
            body, fc.label.c_str(), 0, y, kWidth, row_h, selected,
            [](lv_event_t* e) {
                const size_t idx = reinterpret_cast<uintptr_t>(lv_event_get_user_data(e));
                if (idx >= view.font_choices.size()) return;
                const auto choice = view.font_choices[idx];
                if (choice.builtin_px) ApplyBuiltinFont(choice.builtin_px);
                else ApplySdFont(choice);
            },
            static_cast<intptr_t>(i));
        y += row_h + gap;
    }
    if (total <= 2) {
        PosText(body,
                RomFontSupported() ? "可在「设置→系统字体」将 SD 字体烧入 10 MB ROM"
                                   : "放 .ttf/.otf 到 SD 卡 fonts_ttf/ 可解决生僻字缺字",
                0, y + gap, kWidth, UiSy(34), UiFontRole::Caption, LV_TEXT_ALIGN_CENTER);
    }
    if (pages > 1) {
        const int footer = height - kButton;
        const int pw = UiSx(110);
        if (view.font_page > 0) {
            Button("上一页", 0, footer, pw, [](lv_event_t*) {
                if (view.font_page > 0) --view.font_page;
                RequestDraw();
            });
        }
        if (view.font_page + 1 < pages) {
            Button("下一页", kWidth - pw, footer, pw, [](lv_event_t*) {
                ++view.font_page;
                RequestDraw();
            });
        }
        PosText(body, std::to_string(view.font_page + 1) + " / " + std::to_string(pages), pw, footer,
                kWidth - 2 * pw, kButton, UiFontRole::Caption);
    }
}

void DrawSettingsPage() {
    BookReaderPrefsEnsureLoaded();
    BookTapZonesEnsureLoaded();
    if (view.settings_subpage == 1) {
        DrawSettingsTapZones();
        return;
    }
    if (view.settings_subpage == 2) {
        DrawSettingsFontPicker();
        return;
    }

    const int row_h = UiSy(46);
    const int row_gap = UiSy(12);
    const int sec_h = UiSy(30);
    const int label_w = UiSx(96);
    const int ctrl_x = label_w;
    const int ctrl_w = kWidth - label_w;
    int y = 0;

    PosText(body, "微信读书设置", 0, y, kWidth, row_h, UiFontRole::Emphasis, LV_TEXT_ALIGN_LEFT);
    y += row_h + row_gap;

    // 分组一：交互与打开方式
    PosText(body, "阅读交互", 0, y, kWidth, sec_h, UiFontRole::Caption, LV_TEXT_ALIGN_LEFT);
    y += sec_h + UiSy(6);

    const std::string tz_btn =
        std::string("触控分区（九宫格）  ·  ") + (BookTapZonesIsDefault() ? "默认(左/中/右)  >" : "已自定义  >");
    SheetButton(body, tz_btn.c_str(), 0, y, kWidth, UiSy(56), false, [](lv_event_t*) {
        view.settings_subpage = 1;
        view.tap_pick_cell = -1;
        view.settings_notice.clear();
        RequestDraw();
    });
    y += UiSy(56) + row_gap;

    PosText(body, "点击书本", 0, y, label_w, row_h, UiFontRole::Caption, LV_TEXT_ALIGN_LEFT);
    const bool open_catalog = (view.reader_flags & kOpenCatalog) != 0;
    const int half_ctrl = (ctrl_w - kGap) / 2;
    SheetButton(body, "直接续读", ctrl_x, y, half_ctrl, row_h, !open_catalog, [](lv_event_t*) {
        if (view.reader_flags & kOpenCatalog) {
            view.reader_flags &= ~kOpenCatalog;
            SaveReaderFlags(view.reader_flags);
            RequestDraw();
        }
    });
    SheetButton(body, "打开目录", ctrl_x + half_ctrl + kGap, y, ctrl_w - half_ctrl - kGap, row_h, open_catalog,
                [](lv_event_t*) {
        if (!(view.reader_flags & kOpenCatalog)) {
            view.reader_flags |= kOpenCatalog;
            SaveReaderFlags(view.reader_flags);
            RequestDraw();
        }
    });
    y += row_h + row_gap;

    const int half_full = (kWidth - kGap) / 2;
    const bool footer = (view.reader_flags & kFooter) != 0;
    const bool preload = (view.reader_flags & kPrefetch) != 0;
    SheetButton(body, footer ? "页脚:显示" : "沉浸阅读(无页脚)", 0, y, half_full, row_h, !footer, [](lv_event_t*) {
        view.reader_flags ^= kFooter;
        SaveReaderFlags(view.reader_flags);
        view.settings_layout_dirty = true;
        RequestDraw();
    });
    SheetButton(body, preload ? "下一章预载:开" : "下一章预载:关", half_full + kGap, y, kWidth - half_full - kGap,
                row_h, preload, [](lv_event_t*) {
        view.reader_flags ^= kPrefetch;
        SaveReaderFlags(view.reader_flags);
        if (view.reader_flags & kPrefetch) view.preload_pending = true;
        RequestDraw();
    });
    y += row_h + row_gap;

    const bool sort_default = (view.reader_flags & kSortDefault) != 0;
    const bool auto_upload = (view.reader_flags & kNoAutoUpload) == 0;
    SheetButton(body, sort_default ? "书架排序: 默认" : "书架排序: 最近阅读", 0, y, half_full, row_h, !sort_default,
                [](lv_event_t*) {
        view.reader_flags ^= kSortDefault;
        SaveReaderFlags(view.reader_flags);
        ResortVisibleShelf(true);
        if (!view.chapter && !view.in_catalog && !view.library_open) {
            view.shelf_page = 0;
            MaybeBeginCovers();
        }
        RequestDraw();
    });
    SheetButton(body, auto_upload ? "云端同步: 自动" : "云端同步: 手动", half_full + kGap, y,
                kWidth - half_full - kGap, row_h, auto_upload, [](lv_event_t*) {
        view.reader_flags ^= kNoAutoUpload;
        if (view.reader_flags & kNoAutoUpload) CancelUploads();
        else view.sync_due = true;
        SaveReaderFlags(view.reader_flags);
        RequestDraw();
    });
    y += row_h + UiSy(22);

    // 分组二：字体与排版（与本地阅读同步）
    PosText(body, "字体与排版（与本地阅读同步）", 0, y, kWidth, sec_h, UiFontRole::Caption, LV_TEXT_ALIGN_LEFT);
    y += sec_h + UiSy(6);

    PosText(body, "字体", 0, y, label_w, row_h, UiFontRole::Caption, LV_TEXT_ALIGN_LEFT);
    const int size_area = UiSx(184);
    const int font_btn_w = ctrl_w - size_area - kGap;
    const auto font_label = CurrentFontSummary() + " >";
    SheetButton(body, font_label.c_str(), ctrl_x, y, font_btn_w, row_h, false, [](lv_event_t*) {
        ScanFontChoices();
        view.font_page = 0;
        view.settings_subpage = 2;
        RequestDraw();
    });
    const int sx = ctrl_x + font_btn_w + kGap;
    if (UsingTtfFont()) {
        const int bw = UiSx(54);
        SheetButton(body, "A-", sx, y, bw, row_h, false, [](lv_event_t*) { StepTtfSize(-2); });
        PosText(body, std::to_string(BookReaderPrefsFontSize()), sx + bw, y, size_area - 2 * bw, row_h,
                UiFontRole::Caption);
        SheetButton(body, "A+", sx + size_area - bw, y, bw, row_h, false, [](lv_event_t*) { StepTtfSize(2); });
    } else if (!UsingSdFont()) {
        const int bw = (size_area - kGap) / 2;
        const bool is_small = view.font_mode == 25;
        SheetButton(body, "小 25", sx, y, bw, row_h, is_small, [](lv_event_t*) { ApplyBuiltinFont(25); });
        SheetButton(body, "大 30", sx + bw + kGap, y, size_area - bw - kGap, row_h, !is_small,
                    [](lv_event_t*) { ApplyBuiltinFont(30); });
    } else {
        PosText(body, "位图固定", sx, y, size_area, row_h, UiFontRole::Caption);
    }
    y += row_h + row_gap;

    auto draw_four = [&](const char* name, const char* const labels[4], int active, lv_event_cb_t cb) {
        PosText(body, name, 0, y, label_w, row_h, UiFontRole::Caption, LV_TEXT_ALIGN_LEFT);
        const int bw = (ctrl_w - 3 * kGap) / 4;
        for (int i = 0; i < 4; ++i) {
            const int bx = ctrl_x + i * (bw + kGap);
            const int w = i == 3 ? (ctrl_x + ctrl_w - bx) : bw;
            SheetButton(body, labels[i], bx, y, w, row_h, active == i, cb, i);
        }
        y += row_h + row_gap;
    };

    static constexpr const char* kSpacingNames[4] = {"紧凑", "标准", "宽松", "特宽"};
    const int sp = BookReaderPrefsTextValue(BookTextOption::LineGap) < 0 ? BookReaderPrefsSpacingPreset() : -1;
    draw_four("行距", kSpacingNames, sp, [](lv_event_t* e) {
        const int preset = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
        BookReaderPrefsSetTextValue(BookTextOption::LineGap, -1);
        BookReaderPrefsSetSpacingPreset(preset);
        view.settings_layout_dirty = true;
        RequestDraw();
    });

    static constexpr const char* kParaNames[4] = {"无", "标准", "宽松", "特宽"};
    const int cur_para = ActiveParaGap(ActiveReaderFont()->line_height);
    int para_sel = -1;
    for (int i = 0; i < 4; ++i) {
        if (cur_para == kParaPresets[i]) para_sel = i;
    }
    draw_four("段距", kParaNames, para_sel, [](lv_event_t* e) {
        const int idx = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
        if (idx >= 0 && idx < 4) {
            BookReaderPrefsSetParaGapPreset(idx);
            BookReaderPrefsSetTextValue(BookTextOption::ParaGap, kParaPresets[idx]);
            view.settings_layout_dirty = true;
            RequestDraw();
        }
    });

    static constexpr const char* kMarginNames[4] = {"窄", "标准", "宽", "特宽"};
    const int mp = BookReaderPrefsTextValue(BookTextOption::MarginLeft) < 0 ? BookReaderPrefsMarginPreset() : -1;
    draw_four("边距", kMarginNames, mp, [](lv_event_t* e) {
        const int preset = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
        for (auto opt : {BookTextOption::Margin, BookTextOption::MarginTop, BookTextOption::MarginBottom,
                         BookTextOption::MarginLeft, BookTextOption::MarginRight})
            BookReaderPrefsSetTextValue(opt, -1);
        BookReaderPrefsSetMarginPreset(preset);
        view.settings_layout_dirty = true;
        RequestDraw();
    });

    const int tw = (kWidth - 3 * kGap) / 4;
    const bool indent_on = BookReaderPrefsTextValue(BookTextOption::Indent) > 0;
    const bool justify_on = BookReaderPrefsTextAlign() == kBookReaderTextAlignJustify;
    const bool img_on = BookReaderPrefsInlineImages() != 0;
    const bool aa_on = BookReaderPrefsAntialias() != 0;
    SheetButton(body, indent_on ? "缩进:开" : "缩进:关", 0, y, tw, row_h, indent_on, [](lv_event_t*) {
        BookReaderPrefsSetTextValue(BookTextOption::Indent,
                                    BookReaderPrefsTextValue(BookTextOption::Indent) > 0 ? 0 : 2);
        view.settings_layout_dirty = true;
        RequestDraw();
    });
    SheetButton(body, justify_on ? "两端对齐" : "左对齐", tw + kGap, y, tw, row_h, justify_on, [](lv_event_t*) {
        BookReaderPrefsSetTextAlign(BookReaderPrefsTextAlign() == kBookReaderTextAlignJustify
                                        ? kBookReaderTextAlignLeft
                                        : kBookReaderTextAlignJustify);
        view.settings_layout_dirty = true;
        RequestDraw();
    });
    SheetButton(body, img_on ? "插图:开" : "插图:关", 2 * (tw + kGap), y, tw, row_h, img_on, [](lv_event_t*) {
        BookReaderPrefsSetInlineImages(BookReaderPrefsInlineImages() ? 0 : 1);
        view.settings_layout_dirty = true;
        RequestDraw();
    });
    SheetButton(body, aa_on ? "抗锯齿" : "黑白字", 3 * (tw + kGap), y, kWidth - 3 * (tw + kGap), row_h, aa_on,
                [](lv_event_t*) {
        BookReaderPrefsSetAntialias(BookReaderPrefsAntialias() ? 0 : 1);
        BookReaderPrefsSyncGlyphAa(view.chapter ? 1 : 0);
        view.settings_layout_dirty = true;
        RequestDraw();
    });
    y += row_h + UiSy(22);

    // 分组三：账号与缓存（仅从书架进入设置时显示）
    if (!view.chapter && !view.account.empty()) {
        PosText(body, "书架与账号", 0, y, kWidth, sec_h, UiFontRole::Caption, LV_TEXT_ALIGN_LEFT);
        y += sec_h + UiSy(6);
        SheetButton(body, "本地缓存管理", 0, y, half_full, row_h, false, [](lv_event_t*) {
            CloseSettingsPage();
            view.shelf_status = view.busy ? "本地书架" : view.message;
            view.library_open = true;
            view.library_page = 0;
            Begin(Action::Library);
        });
        SheetButton(body, "退出登录", half_full + kGap, y, kWidth - half_full - kGap, row_h, false, [](lv_event_t*) {
            CloseSettingsPage();
            view.confirm = true;
            RequestDraw();
        });
    }
}

void Draw() {
    if (view.standby_paused) return;
    view.dirty = false;
    if (view.settings_open) {
        SetChrome(false, false);
        lv_obj_clean(body);
        DrawSettingsPage();
        return;
    }
    if (view.chapter && view.layout.Pages()) {
        DrawReader();
        return;
    }
    SetChrome(false, false);
    lv_obj_clean(body);
    if (view.in_catalog && !view.download_open && !view.cloud_open &&
        (view.resume_latest || (view.action == Action::Read && view.busy))) {
        const std::string title =
            (view.shelf && view.book < view.shelf->size()) ? view.shelf->at(view.book).title : "正在打开";
        Text(body, title, 0, -kButton, kWidth, UiFontRole::Emphasis);
        Text(body, view.message.empty() ? "正在续读..." : view.message, 0, kGap, kWidth, UiFontRole::Caption);
        return;
    }
    if (view.in_catalog && view.cloud_open && view.catalog) {
        DrawCloudPanel();
        return;
    }
    if (view.in_catalog && view.download_open) {
        DrawDownloadPanel();
        return;
    }
    const int half = (kWidth - kGap) / 2;
    if (view.confirm) {
        Text(body, "退出登录并保留 SD 卡缓存？", 0, -kButton, kWidth);
        Button("取消", 0, height / 2, half, Back);
        Button("退出登录", half + kGap, height / 2, half, [](lv_event_t*) {
            view.confirm = false;
            Begin(Action::Logout);
            if (view.busy) {
                view.account.clear();
                view.shelf.reset();
            }
        });
        return;
    }
    if (view.account.empty()) {
        if (view.images && view.images->qr) {
            int edge = std::min(kWidth - 2 * kGap, height - 4 * kButton);
            Image(body, view.images->qr, kWidth / 2, height / 2 - kButton, edge, edge, true);
        }
        Text(body, view.message, 0, height / 2 - 2 * kButton, kWidth);
        if (!view.busy)
            Button("微信扫码登录", (kWidth - half) / 2, height - kButton, half,
                   [](lv_event_t*) { Begin(Action::Login); });
        return;
    }
    const int action_w = UiSx(view.in_catalog ? 84 : 58);
    const std::string heading = view.in_catalog ? view.shelf->at(view.book).title :
                                view.library_open ? "缓存管理" : (view.name.empty() ? "我的书架" : view.name + " 的书架");
    int available = kWidth;
    if (!view.in_catalog && view.library_open) {
        available -= action_w + kGap;
        Button("返回", available + kGap, 0, action_w, Back);
    } else if (!view.in_catalog) {
        available -= action_w + kGap;
        Button("设置", available + kGap, 0, action_w, [](lv_event_t*) { OpenSettingsPage(0); });
    }
    if (view.in_catalog && view.ResumeIndex() != SIZE_MAX) {
        available -= action_w + kGap;
        Button("续读", available + kGap, 0, action_w, [](lv_event_t*) {
            ReadChapter(view.ResumeIndex(), Entry::Resume);
        });
    }
    // Keep shelf shortcuts stationary while an online refresh finishes.
    if (view.busy && !view.in_catalog && !view.library_open) available -= action_w + kGap;
    if (!view.busy) {
        available -= action_w + kGap;
        Button("刷新", available + kGap, 0, action_w, [](lv_event_t*) {
            Begin(view.in_catalog ? Action::Catalog : (view.library_open ? Action::Library : Action::Refresh));
        });
    }
    if (!view.in_catalog && !view.library_open && view.shelf) {
        available -= action_w + kGap;
        Button("缓存", available + kGap, 0, action_w, [](lv_event_t*) {
            view.shelf_status = view.busy ? "本地书架" : view.message;
            view.library_open = true;
            view.library_page = 0;
            Begin(Action::Library);
        });
        if (view.latest != SIZE_MAX) {
            available -= action_w + kGap;
            Button("续读", available + kGap, 0, action_w, [](lv_event_t*) { SelectBook(view.latest, true); });
        }
    }
    if (view.in_catalog && !view.busy && view.catalog && !view.catalog->empty()) {
        available -= action_w + kGap;
        Button(view.epub_ready ? "EPUB" : "离线", available + kGap, 0, action_w, [](lv_event_t*) {
            OpenDownloads();
        });
    }
    Text(body, heading, 0, (kButton - height) / 2, available, UiFontRole::Emphasis, LV_TEXT_ALIGN_LEFT);
    int status_width = kWidth;
    if (view.in_catalog && view.catalog && !view.busy && !view.library_open &&
        (view.session_progress_dirty || view.catalog_online || view.cloud_checked || view.shelf->at(view.book).cloud_uid > 0)) {
        const int w = UiSx(84);
        SheetButton(body, "进度", kWidth - w, kButton + kGap, w, kTop - kButton - kGap, false, [](lv_event_t*) {
            view.cloud_open = true;
            Begin(Action::Progress);
        });
        status_width -= w + kGap;
    }
    Text(body, view.message, 0, (kButton + kTop - height) / 2, status_width, UiFontRole::Caption, LV_TEXT_ALIGN_LEFT);
    const int footer = height - kButton;
    int row_h = (footer - kTop - kGap) / int(view.Rows());
    const size_t first = view.Page() * view.Rows();
    for (size_t i = first; i < std::min(first + view.Rows(), view.Count()); ++i)
        DrawRow(i, kTop + int(i - first) * row_h, row_h);
    if (!view.Count() && !view.busy && (view.in_catalog ? bool(view.catalog) : bool(view.shelf)))
        Text(body, view.in_catalog ? "暂无章节" : view.library_open ? "书架中暂无缓存" : "书架为空", 0, 0, kWidth);
    constexpr int w = UiSx(105);
    if (view.Page()) Button("上一页", 0, footer, w, [](lv_event_t*) { Turn(-1); });
    if (view.Page() + 1 < view.Pages())
        Button("下一页", kWidth - w, footer, w, [](lv_event_t*) { Turn(1); });
    Text(body, std::to_string(view.Page() + 1) + " / " + std::to_string(view.Pages()),
         w, footer / 2, kWidth - 2 * w, UiFontRole::Caption);
}

void Update() {
    if (view.standby_paused) return;
    PollSync();
    UploadNotice notice;
    while (TakeUploadNotice(notice)) {
        if (notice.account != view.account || !view.shelf) continue;
        const bool here = view.book < view.shelf->size() && view.in_catalog &&
                          view.shelf->at(view.book).id == notice.book_id &&
                          view.shelf->at(view.book).version == notice.book_version &&
                          SameAnchor(view.position, notice.local);
        if (notice.outcome == SyncOutcome::Confirmed || notice.outcome == SyncOutcome::Conflict) {
            UpdateBookCloudState(notice.book_id, notice.book_version, notice.cloud);
            view.sync_due = true;  // check other pending books
            if (here) {
                view.sync_conflict = notice.outcome == SyncOutcome::Conflict;
                if (!view.sync_conflict) {
                    view.session_progress_dirty = false;
                    view.session_reading_sec = 0;
                }
                if (!view.chapter && !view.busy && !view.download_open)
                    view.message = view.sync_conflict ? "云端位置有变，点进度选择" : "已同步到微信读书云端";
            }
            if (!view.chapter || view.cloud_open) view.dirty = true;
        } else if (here && !view.chapter && !view.busy && !view.download_open) {
            view.message = "云端尚未确认，稍后自动重试";
            view.dirty = true;
        }
    }
    CloudCheckNotice check;
    if (TakeCloudCheckNotice(check) && check.account == view.account) {
        UpdateBookCloudState(check.book_id, check.book_version, check.cloud);
        if (view.chapter && view.catalog && !view.busy && view.shelf && view.book < view.shelf->size() &&
            !view.session_progress_dirty && !(view.reader_flags & kNoAutoUpload) && !view.library_open) {
            const auto& cur_book = view.shelf->at(view.book);
            if (cur_book.id == check.book_id && cur_book.version == check.book_version &&
                CloudIsNewerThanLocal(check.cloud, view.position, view.local_units)) {
                const size_t remote = CloudChapter(*view.catalog, check.cloud);
                if (remote != SIZE_MAX) {
                    if (remote == view.current) {
                        uint32_t anchor = 0;
                        if (ToLocalOffset(view.chapter->text, check.cloud.chapter_offset, anchor)) {
                            const size_t target_page = view.layout.PageAt(anchor);
                            view.position.uid = check.cloud.chapter_uid;
                            view.position.offset = anchor;
                            view.position.updated = NormalizeTimestampSec(check.cloud.updated);
                            view.applying_cloud = true;
                            if (target_page != view.page) {
                                view.page = target_page;
                                Remember(true, false);
                                view.message = "已同步云端进度";
                                RequestDraw();
                            } else {
                                Remember(true, false);
                            }
                            view.applying_cloud = false;
                        }
                    } else {
                        view.auto_synced_banner = true;
                        ReadChapter(remote, Entry::Cloud);
                        view.message = "正在同步云端第 " + std::to_string(remote + 1) + " 章";
                    }
                }
            }
        } else if (!view.chapter || view.cloud_open) {
            view.dirty = true;
        }
    }
    if (auto result = Take()) {
        if ((view.action == Action::Progress || view.action == Action::Handoff) &&
            result->signed_in && result->account == view.account) {
            view.busy = false;
            view.cloud_checked = result->cloud_checked;
            view.cloud = result->cloud;
            view.message = result->message;
            if (result->cloud_checked && result->cloud.present && view.shelf && view.book < view.shelf->size()) {
                const auto& b = view.shelf->at(view.book);
                UpdateBookCloudState(b.id, b.version, result->cloud);
            }
            if (result->handoff) {
                view.sync_conflict = false;
                view.session_progress_dirty = false;
                view.session_reading_sec = 0;
                view.turns_since_upload = 0;
                view.last_upload_ms = lv_tick_get();
                if (view.message.empty()) view.message = "已同步到微信读书云端";
            } else if (view.action == Action::Progress && CloudAligned()) {
                view.message = "已核实，两端位置一致";
            }
            view.dirty = true;
        } else if (view.action == Action::Prefetch && result->signed_in && result->account == view.account) {
            view.action = Action::Read;
            if (view.busy) {
                view.busy = false;
                if (result->chapter) ShowChapter(result);
                else ReadChapter(view.target, view.entry);
            } else if (result->chapter) {
                view.next = result;
                if (result->stored) MarkStored(view.catalog->at(view.current + 1).uid);
                MaybeSchedulePreRender();
            }
        } else if (view.action == Action::Read && result->signed_in && result->account == view.account) {
            view.busy = false;
            view.splash_defer_until_ms = 0;
            view.dirty = true;
            if (result->chapter) {
                RecordOpenPerfFromResult(result);
                ShowChapter(result);
            } else {
                open_perf = {};
                view.message = result->message;
            }
        } else if (view.action == Action::Covers) {
            if (result->account == view.account && IngestCovers(result)) {
                view.dirty = true;
            }
        } else if (view.action == Action::Library && result->signed_in && result->account == view.account) {
            view.busy = false;
            view.library = result->library;
            view.library_page = std::min(view.library_page, view.Pages() - 1);
            view.message = result->message;
            if (view.message.empty()) {
                view.message = std::to_string(view.Count()) + " 本  ·  " + FormatBytes(result->cache_bytes);
                if (result->free_bytes != UINT64_MAX) view.message += "  ·  剩余 " + FormatBytes(result->free_bytes);
            }
            view.dirty = true;
        } else if (DownloadAction(view.action)) {
            if (!result->signed_in || result->account != view.account) {
                const Action action = view.action;
                const int saved_font_mode = view.font_mode;
                ClearReaderWidgets();
                DropReaderFont();
                open_perf = {};
                view = {};
                view.action = action;
                view.font_mode = saved_font_mode;
                view.message = result->message;
                view.dirty = true;
            } else {
                view.busy = !result->done;
                view.message = result->message;
                if (view.action == Action::Inspect && view.paused && view.message.empty())
                    view.message = "下载已暂停，可继续缓存";
                if (view.action == Action::CacheChapters) {
                    view.batch_cached = result->stored_count;
                    view.restriction_note = result->restriction_note;
                    if (result->done) view.retry = result->retry;
                }
                if (result->done) view.health_ready = result->scanned;
                if (result->scanned) {
                    view.health = result->health;
                    view.cache_bytes = result->cache_bytes;
                    view.cache_mount = result->mount;
                    view.wrt_count = result->wrt_uids.size();
                    view.free_bytes = result->free_bytes;
                    view.stored_uids = result->stored_uids;
                    view.offline_count = result->offline_uids.size();
                    view.epub_ready = result->epub_ready;
                    view.epub_path = result->epub_path;
                }
                view.download_done = result->progress_done;
                view.download_total = result->progress_total;
                view.dirty = true;
            }
        } else {
            if (!result->signed_in || result->account != view.account) {
                const Action action = view.action;
                const int saved_font_mode = view.font_mode;
                ClearReaderWidgets();
                DropReaderFont();
                open_perf = {};
                view = {};
                view.action = action;
                view.font_mode = saved_font_mode;
            }
            view.busy = !result->done;
            if (result->reader_flags >= 0) view.reader_flags = result->reader_flags;
            if (result->font_mode >= 0) view.font_mode = result->font_mode;
            view.account = result->account;
            view.name = result->name;
            view.message = result->message;
            view.images = result->qr ? result : nullptr;
            if (result->shelf) {
                view.shelf = result->shelf;
                if (result->done) view.sync_due = true;
                view.positions = result->positions;
                RecomputeLatest();
            }
            IngestCovers(result);
            if (result->catalog) {
                if (result->fast_opened && result->chapter && result->fast_open_index < result->catalog->size()) {
                    view.busy = false;
                    view.splash_defer_until_ms = 0;
                    view.catalog = result->catalog;
                    view.catalog_scanned = result->scanned;
                    if (result->cloud_checked) {
                        view.cloud = result->cloud;
                        view.cloud_checked = true;
                    }
                    if (view.position.sequence != result->position.sequence) view.local_units = -1;
                    view.position = result->position;
                    view.sequence = std::max(view.sequence, view.position.sequence);
                    view.session_progress_dirty = result->pending_sync;
                    view.sync_conflict = result->sync_conflict;
                    view.stored_uids = result->stored_uids;
                    view.offline_count = result->offline_uids.size();
                    view.epub_ready = result->epub_ready;
                    view.epub_path = result->epub_path;
                    view.catalog_online = result->online;
                    view.catalog_status = "本地目录";
                    view.resume_latest = false;
                    view.target = result->fast_open_index;
                    view.entry = result->fast_open_cloud
                                     ? Entry::Cloud
                                     : (view.position.uid >= 0 &&
                                        view.catalog->at(view.target).uid == view.position.uid
                                            ? Entry::Resume
                                            : Entry::First);
                    view.auto_synced_banner = result->fast_open_cloud && view.ResumeIndex() != SIZE_MAX;
                    const bool auto_sync = !view.session_progress_dirty && !(view.reader_flags & kNoAutoUpload);
                    view.need_bg_cloud_check =
                        !result->cloud_checked && auto_sync && !view.library_open && view.catalog_online;
                    view.action = Action::Read;
                    RecordOpenPerfFromResult(result);
                    ShowChapter(result);
                    view.Page() = std::min(view.Page(), view.Pages() - 1);
                    view.dirty = true;
                } else if (result->fast_opened && !result->chapter) {
                    view.busy = false;
                    view.splash_defer_until_ms = 0;
                    view.resume_latest = false;
                    view.catalog = result->catalog;
                    view.catalog_scanned = result->scanned;
                    if (result->cloud_checked) {
                        view.cloud = result->cloud;
                        view.cloud_checked = true;
                    }
                    if (view.position.sequence != result->position.sequence) view.local_units = -1;
                    view.position = result->position;
                    view.sequence = std::max(view.sequence, view.position.sequence);
                    view.session_progress_dirty = result->pending_sync;
                    view.sync_conflict = result->sync_conflict;
                    view.stored_uids = result->stored_uids;
                    view.offline_count = result->offline_uids.size();
                    view.epub_ready = result->epub_ready;
                    view.epub_path = result->epub_path;
                    view.catalog_online = result->online;
                    view.catalog_status = result->message;
                    view.message = result->message;
                    const size_t resume = view.ResumeIndex();
                    if (resume != SIZE_MAX) view.catalog_page = resume / view.Rows();
                    open_perf = {};
                    view.Page() = std::min(view.Page(), view.Pages() - 1);
                    view.dirty = true;
                } else {
                const bool first_catalog = !view.catalog;
                view.catalog = result->catalog;
                view.catalog_scanned = result->scanned;
                if (result->cloud_checked) {
                    view.cloud = result->cloud;
                    view.cloud_checked = true;
                }
                if (view.position.sequence != result->position.sequence) view.local_units = -1;
                view.position = result->position;
                view.sequence = std::max(view.sequence, view.position.sequence);
                view.session_progress_dirty = result->pending_sync;
                view.sync_conflict = result->sync_conflict;
                view.stored_uids = result->stored_uids;
                view.offline_count = result->offline_uids.size();
                view.epub_ready = result->epub_ready;
                view.epub_path = result->epub_path;
                view.catalog_online = result->online;
                view.catalog_status = result->done ? result->message : "本地目录";
                if (view.cloud_checked && view.cloud.present && CloudChapter(*view.catalog, view.cloud) != SIZE_MAX) {
                    const auto remote = CloudChapter(*view.catalog, view.cloud);
                    if (view.ResumeIndex() == SIZE_MAX) view.catalog_page = remote / view.Rows();
                    view.catalog_status = "云端  ·  第 " + std::to_string(remote + 1) + " 章  ·  点进度查看";
                    view.message = view.catalog_status;
                }
                if (view.session_progress_dirty) {
                    view.catalog_status = view.sync_conflict ? "云端位置有变，点进度选择" : "本地进度待同步";
                    view.message = view.catalog_status;
                }
                if (first_catalog) {
                    const size_t resume = view.ResumeIndex();
                    if (resume != SIZE_MAX) view.catalog_page = resume / view.Rows();
                }
                const auto index = view.ResumeIndex();
                const bool auto_sync = !view.session_progress_dirty && !(view.reader_flags & kNoAutoUpload);
                const wr_progress_t shelf_cloud = (view.shelf && view.book < view.shelf->size())
                                                      ? ShelfCloudHint(view.shelf->at(view.book))
                                                      : wr_progress_t{};
                const bool shelf_cloud_newer =
                    auto_sync && !view.library_open && CloudIsNewerThanLocal(shelf_cloud, view.position, -1);
                if (!result->done && view.resume_latest && index != SIZE_MAX &&
                    (!shelf_cloud_newer || !view.catalog_online) &&
                    (view.epub_ready ||
                     std::binary_search(view.stored_uids.begin(), view.stored_uids.end(), view.position.uid))) {
                    view.resume_latest = false;
                    view.need_bg_cloud_check = auto_sync && !view.library_open && view.catalog_online;
                    ReadChapter(index, Entry::Resume);
                } else if (!result->done && view.resume_latest && shelf_cloud_newer && view.catalog_online) {
                    view.message = "正在同步云端最新进度";
                } else if (result->done && view.library_open) {
                    OpenDownloads();
                } else if (result->done && view.resume_latest) {
                    view.resume_latest = false;
                    const size_t remote =
                        (view.cloud_checked && view.cloud.present) ? CloudChapter(*view.catalog, view.cloud) : SIZE_MAX;
                    const bool adopt_cloud =
                        auto_sync && !view.library_open && remote != SIZE_MAX &&
                        CloudIsNewerThanLocal(view.cloud, view.position, -1);
                    if (adopt_cloud) {
                        view.auto_synced_banner = (index != SIZE_MAX);
                        ReadChapter(remote, Entry::Cloud);
                    } else if (index != SIZE_MAX) {
                        ReadChapter(index, Entry::Resume);
                    } else if (remote != SIZE_MAX && !view.session_progress_dirty) {
                        ReadChapter(remote, Entry::Cloud);
                    } else if (view.session_progress_dirty) {
                        view.message = "本地进度与目录不匹配，请核对";
                    } else if (!view.catalog->empty()) {
                        ReadChapter(0, Entry::First);
                    } else {
                        open_perf = {};
                        view.message = "暂无章节";
                    }
                }
                }
            } else if (result->done && view.resume_latest) {
                view.resume_latest = false;
                view.splash_defer_until_ms = 0;
                open_perf = {};
            }
            if (!result->fast_opened) {
                view.splash_defer_until_ms = 0;
                view.Page() = std::min(view.Page(), view.Pages() - 1);
                view.dirty = true;
                if (result->done) MaybeBeginCovers();
            }
        }
    }
    if (view.splash_defer_until_ms != 0) {
        if (!view.busy || view.chapter) {
            view.splash_defer_until_ms = 0;
        } else if (static_cast<int32_t>(lv_tick_get() - view.splash_defer_until_ms) >= 0) {
            view.splash_defer_until_ms = 0;
            view.dirty = true;
        }
    }
    if (prerender.reclaim_pending.exchange(false, std::memory_order_acq_rel)) {
        ClearPreRenderCache(true);
    }
    FlushPerfLog();
    if (view.save && view.save->load() != SaveState::Pending) {
        if (view.save->load() == SaveState::Failed) {
            view.save_failed = true;
            RequestDraw();
        }
        view.save.reset();
    }
    MaybePreload();
    if (view.dirty) {
        Draw();
        KickDisplayRefresh();
    } else {
        MaybeSchedulePreRender();
    }
}

void Power(UiPagePowerEvent event) {
    if (event == UiPagePowerEvent::StopTransfers || event == UiPagePowerEvent::PauseApplications) {
        if (view.busy && view.action != Action::Covers) {
            if (DownloadAction(view.action)) {
                view.paused = view.action == Action::CacheChapters;
                view.message = "待机已暂停任务，可重新继续";
            } else {
                view.resume_interrupted = true;
                view.resume_action = view.action;
            }
            view.busy = false;
        }
        view.standby_paused = true;
        ScreenPaintCoalesceReset(&s_weread_paint);
        StopPreRender(true);
        ClearPreRenderCache(true);
        DropPreload();
        CancelUploads();
        Cancel();
    } else if (event == UiPagePowerEvent::PauseViews) {
        view.standby_paused = true;
        ScreenPaintCoalesceReset(&s_weread_paint);
        StopPreRender(true);
        ClearPreRenderCache(true);
        // Release SD-backed reader fonts only after destroying labels that reference them.
        ClearReaderWidgets();
        if (body && lv_obj_is_valid(body)) lv_obj_clean(body);
        BookReaderPrefsSyncGlyphAa(0);
        DropReaderFont(false);
    } else if (event == UiPagePowerEvent::ResumeViews) {
        view.standby_paused = false;
        view.sync_due = true;
        const bool interrupted = view.resume_interrupted;
        const Action resume_action = view.resume_action;
        view.resume_interrupted = false;
        if (view.settings_open) {
            if (view.chapter && view.catalog) {
                view.preload_pending = true;
                view.settings_layout_dirty = true;
            } else if (view.font_mode == 0 && !view.owns_book_font) {
                EnsureReaderFont();
            }
            view.dirty = true;
            Draw();
        } else if (view.chapter && view.catalog) {
            view.last_active_ms = lv_tick_get();
            view.preload_pending = true;
            RelayoutChapter(Entry::Resume, false);
            Draw();
            if (!view.session_progress_dirty && !(view.reader_flags & kNoAutoUpload) && !view.library_open &&
                !view.account.empty() && view.shelf && view.book < view.shelf->size()) {
                CheckProgressAsync(view.account, view.shelf->at(view.book));
            }
        } else if (interrupted && resume_action == Action::Read && view.catalog) {
            ReadChapter(view.target, view.entry);
            Draw();
        } else if (view.cloud_open && view.catalog) {
            Begin(Action::Progress);
            Draw();
        } else if (view.download_open && view.catalog) {
            view.confirm_remove = false;
            Begin(Action::Inspect);
            Draw();
        } else if (view.library_open && !view.in_catalog) {
            Begin(Action::Library);
            Draw();
        } else if (view.in_catalog) {
            if (view.catalog) {
                view.dirty = true;
                Draw();
            } else {
                Begin(Action::Catalog);
                Draw();
            }
        } else if (!view.account.empty() && view.shelf) {
            view.dirty = true;
            Draw();
            MaybeBeginCovers();
        } else {
            Begin(Action::Open);
            Draw();
        }
    }
}

bool BootClick() {
    if (view.settings_open) {
        Back(nullptr);
        return true;
    }
    if (!view.chapter) return false;
    if (view.footnote_open) {
        view.footnote_open = false;
        EpdRequestContentChange();
        EpdRequestBlackEqualization();
    } else if (view.font_picker) {
        view.font_picker = false;
    } else {
        view.menu_open = !view.menu_open;
    }
    RequestDraw();
    return true;
}

bool Key(const char* key) {
    if (!key) return false;
    if (!std::strcmp(key, "vk_home")) Back(nullptr);
    else if (!std::strcmp(key, "vk_prev")) Turn(-1);
    else if (!std::strcmp(key, "vk_next")) Turn(1);
    else return false;
    return true;
}
}  // namespace

lv_obj_t* WeReadScreen::Create() {
    lifecycle.Unbind();
    ScreenSetIsHome(false);
    auto* scr = lv_obj_create(nullptr);
    lv_obj_clear_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(scr, UiColorBackground(), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_set_style_text_font(scr, UiFont(), 0);
    lv_obj_set_style_text_color(scr, UiColorForeground(), 0);

    auto status = ScreenCreateStatusBar(scr);
    status_bar = status.bar;
    status_overlay = status.overlay;
    status_height = status.height;

    page_header = ScreenCreatePageHeader(scr, status.height);
    lv_obj_align(ScreenCreateBackButton(page_header, Back), LV_ALIGN_LEFT_MID, kScreenListSideInset, 0);
    ScreenCreatePageTitle(page_header, "微信读书", kScreenTitleSide);

    const int top = status.height + kScreenListContentTop;
    height = LV_VER_RES - top - 2 * kGap;
    body = lv_obj_create(scr);
    lv_obj_remove_style_all(body);
    lv_obj_clear_flag(body, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(body, kWidth, height);
    lv_obj_align(body, LV_ALIGN_TOP_MID, 0, top);

    reader_root = lv_obj_create(scr);
    lv_obj_remove_style_all(reader_root);
    lv_obj_clear_flag(reader_root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(reader_root, LV_HOR_RES, LV_VER_RES);
    lv_obj_set_pos(reader_root, 0, 0);
    lv_obj_set_style_bg_color(reader_root, UiColorBackground(), 0);
    lv_obj_set_style_bg_opa(reader_root, LV_OPA_COVER, 0);
    lv_obj_add_flag(reader_root, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(reader_root, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(reader_root, [](lv_event_t* e) {
        if (!view.chapter) return;
        if (view.footnote_open) {
            view.footnote_open = false;
            EpdRequestContentChange();
            EpdRequestBlackEqualization();
            RequestDraw();
            return;
        }
        if (view.menu_open) {
            view.menu_open = false;
            view.font_picker = false;
            RequestDraw();
            return;
        }
        lv_point_t point{};
        lv_indev_get_point(lv_event_get_indev(e), &point);
        BookTapZonesEnsureLoaded();
        const int cell = BookTapZonesHit(point.x, point.y, LV_HOR_RES, LV_VER_RES);
        if (cell >= 0) {
            DispatchReaderTapAction(BookTapZonesActionAt(cell));
        }
    }, LV_EVENT_CLICKED, nullptr);

    if (status_bar) lv_obj_move_foreground(status_bar);
    if (status_overlay) lv_obj_move_foreground(status_overlay);

    if (perf_display) {
        lv_display_remove_event_cb_with_user_data(perf_display, OnDisplayPerfEvent, nullptr);
        perf_display = nullptr;
    }
    if (auto* disp = lv_display_get_default()) {
        perf_display = disp;
        lv_display_add_event_cb(disp, OnDisplayPerfEvent, LV_EVENT_ALL, nullptr);
    }

    VkKeyScreenDesc keys;
    keys.factory = WeReadScreen::Create;
    keys.on_key = Key;
    keys.on_boot_click = BootClick;
    keys.volume_keys_turn_pages = [] { return true; };
    keys.on_page_key = [](const char* key, bool) { return Key(key); };
    VkKey_AttachScreen(scr, "WeRead", keys);
    SetWakeCallback(NotifyServiceReady);
    lifecycle.Bind(scr, {Update, Power, [] {
        SetWakeCallback(nullptr);
        if (perf_display) {
            lv_display_remove_event_cb_with_user_data(perf_display, OnDisplayPerfEvent, nullptr);
            perf_display = nullptr;
        }
        ScreenPaintCoalesceReset(&s_weread_paint);
        StopPreRender(true);
        ClearPreRenderCache(true);
        perf = {};
        open_perf = {};
        CancelUploads();
        Cancel();
        ClearReaderWidgets();
        BookReaderPrefsSyncGlyphAa(0);
        DropReaderFont();
        view = {};
        body = nullptr;
        reader_root = nullptr;
        page_header = nullptr;
        status_bar = nullptr;
        status_overlay = nullptr;
        status_height = 0;
    }, 50u});
    view = {};
    Begin(Action::Open);
    Draw();
    return scr;
}
