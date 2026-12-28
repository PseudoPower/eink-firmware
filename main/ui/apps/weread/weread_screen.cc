#include "weread_screen.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <memory>
#include <new>
#include <string>
#include <strings.h>
#include <utility>
#include <vector>
#include "boards/common/storage/sd_access.h"
#include "business/reader/book_reader_prefs.h"
#include "business/reader/reader_page_render.h"
#include "business/weread/weread_service.h"
#include "infra/storage/sd_paths.h"
#include "ui/apps/book/book_font_runtime.h"
#include "ui/apps/book/book_screen.h"
#include "ui/common/drawing/adapter/epd_refresh.h"
#include "ui/common/drawing/font/fontpack_lvgl.h"
#include "ui/common/drawing/rendering/epd_content_policy.h"
#include "ui/common/drawing/ui_profile.h"
#include "ui/common/runtime/input/vk_key_handler.h"
#include "ui/common/runtime/page_lifecycle.h"
#include "ui/common/runtime/screen_common_nav.h"
#include "ui/common/widgets/screen_common.h"
#include "ui/common/widgets/screen_layout.h"
#include "ui/common/widgets/screen_options.h"

namespace {
using namespace WeRead;
using Publication = std::shared_ptr<const Result>;
constexpr int kWidth = kScreenListContentWidth;
constexpr int kButton = UiSy(42);
constexpr int kGap = UiSy(8);
constexpr int kTop = kButton + UiSy(48);
constexpr int kReaderFooterH = UiSy(38);
constexpr int kParaPresets[] = {0, 20, 36, 56};
constexpr size_t kFontPickerPageSize = 5;

UiPageLifecycle lifecycle;
lv_obj_t* body = nullptr;
lv_obj_t* reader_root = nullptr;
lv_obj_t* page_header = nullptr;
lv_obj_t* status_bar = nullptr;
lv_obj_t* status_overlay = nullptr;
int status_height = 0;
int height = 0;

enum class Entry { Resume, First, Last };

struct FontChoice {
    std::string label;
    std::string file;
    int builtin_px = 0;  // 25 or 30 for built-in Flash fontpack; 0 for SD font
    bool vector = false; // true for .ttf/.otf, false for .ef
};

struct View {
    Action action = Action::Open;
    bool busy = false, dirty = true, confirm = false, in_catalog = false;
    bool standby_paused = false, menu_open = false, font_picker = false;
    bool footnote_open = false, download_open = false, catalog_online = false;
    bool resume_interrupted = false;
    Action resume_action = Action::Open;
    std::string message, shelf_status, account, name;
    std::shared_ptr<const Shelf> shelf;
    std::shared_ptr<const Catalog> catalog;
    Publication images;
    Publication chapter_images;
    Publication next;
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
    bool library_open = false, confirm_remove = false, paused = false, retry = false;
    size_t library_page = 0, download_limit = 0;
    unsigned cache_mount = 0;
    uint64_t cache_bytes = 0, free_bytes = UINT64_MAX;
    std::vector<CachedBook> library;
    std::vector<int> stored_uids;
    bool epub_ready = false;
    std::string epub_path;
    size_t batch_cached = 0;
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
void ShowChapter(const Publication& result);
bool RelayoutChapter(Entry entry, bool remember);

void ClearReaderWidgets() {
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
    std::string name = BookReaderPrefsFontFile();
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
            lv_obj_clean(reader_root);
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

void Begin(Action action) {
    Request req;
    req.action = action;
    if (action == Action::Catalog || action == Action::Covers || action == Action::Library || DownloadAction(action))
        req.account = view.account;
    if (action == Action::Catalog || DownloadAction(action)) req.book = view.shelf->at(view.book);
    if (DownloadAction(action)) {
        req.catalog = view.catalog;
        req.mount = view.cache_mount;
        view.download_done = view.download_total = 0;
    }
    if (action == Action::Library) req.shelf = view.shelf;
    if (action == Action::Catalog) req.local_only = view.library_open;
    if (action == Action::Covers) {
        if (!view.shelf || view.shelf->empty() || view.in_catalog || view.library_open || view.busy || view.chapter) return;
        req.shelf = view.shelf;
        req.first = view.shelf_page * view.Rows();
        req.count = view.Rows();
    } else {
        view.message = action == Action::Login ? "正在获取二维码" :
                       action == Action::Logout ? "正在退出登录" :
                       action == Action::Catalog ? "正在读取目录" :
                       action == Action::Remove ? "正在清除本书缓存" :
                       action == Action::Inspect || action == Action::Library ? "正在统计缓存" :
                       action == Action::CacheChapters ? "准备批量缓存" :
                       action == Action::BuildEpub ? "准备生成完整 EPUB" :
                       action == Action::ExportEpub ? "正在导出到本机书库" : "正在读取书架";
        view.dirty = true;
    }
    view.action = action;
    if (!DownloadAction(action)) view.images.reset();
    const bool started = Start(std::move(req));
    view.busy = started && action != Action::Covers;
    if (!started && action != Action::Covers) view.message = "任务繁忙，请重试";
}

void StartBatchCache(size_t count) {
    if (!view.shelf || !view.catalog || view.catalog->empty() || view.busy) return;
    Request req;
    req.action = Action::CacheChapters;
    req.account = view.account;
    req.book = view.shelf->at(view.book);
    req.catalog = view.catalog;
    const size_t resume = view.ResumeIndex();
    req.first = (count > 0 && resume != SIZE_MAX) ? resume : 0;
    req.count = count;
    view.action = Action::CacheChapters;
    view.paused = view.retry = false;
    view.download_limit = count;
    view.batch_cached = view.stored_uids.size();
    view.download_done = 0;
    view.download_total = count > 0 ? std::min(count, view.catalog->size()) : view.catalog->size();
    view.busy = Start(std::move(req));
    view.message = view.busy ? "正在准备缓存任务" : "任务繁忙，请重试";
    view.dirty = true;
}

void OpenDownloads() {
    view.download_open = true;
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

void Remember(bool preserve_anchor = false) {
    if (!view.catalog || !view.shelf || view.current >= view.catalog->size() ||
        view.book >= view.shelf->size() || !view.layout.Pages()) return;
    if (!preserve_anchor)
        view.position = {view.catalog->at(view.current).uid, view.layout.Start(view.page)};
    view.position.chapter = view.current + 1;
    view.position.chapters = view.catalog->size();
    view.position.page = view.page + 1;
    view.position.pages = view.layout.Pages();
    view.position.sequence = ++view.sequence;
    view.latest = view.book;
    if (view.book < view.positions.size()) view.positions[view.book] = view.position;
    view.save = SavePosition(view.account, view.shelf->at(view.book), view.position);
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
    view.target = index;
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
    view.next.reset();
    view.preload_pending = false;
    view.action = Action::Read;
    view.busy = Start(std::move(req));
    view.message = view.busy ? "正在读取正文" : "任务繁忙，请重试";
    view.dirty = true;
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
    const bool cached = view.epub_ready ||
        std::binary_search(view.stored_uids.begin(), view.stored_uids.end(), req.chapter.uid);
    if (!cached && (req.chapter.paid || !view.catalog_online)) return;
    if (Start(std::move(req))) view.action = Action::Prefetch;
}

void DropPreload() {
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

bool RelayoutChapter(Entry entry, bool remember) try {
    if (!view.chapter || !view.catalog || view.current >= view.catalog->size()) return false;
    EnsureReaderFont();
    const auto* font = ActiveReaderFont();
    const auto* layout_font = ActiveLayoutFont();
    int ml = 0, mr = 0, mt = 0, mb = 0;
    const auto cfg = BuildLayoutConfig(font, ml, mr, mt, mb);
    auto layout = Paginate(*view.chapter, cfg, MeasureGlyph, layout_font);
    if (!layout.Pages()) {
        view.message = "本章没有文字";
        view.dirty = true;
        return false;
    }
    const auto uid = view.catalog->at(view.current).uid;
    size_t page = 0;
    if (entry == Entry::Last) page = layout.Pages() - 1;
    else if (entry == Entry::Resume && view.position.uid == uid &&
             view.position.offset <= view.chapter->text.size()) page = layout.PageAt(view.position.offset);
    view.page = page;
    view.layout = std::move(layout);
    view.dirty = true;
    // Reflow may move the first line backwards. Keep the actual reading anchor
    // until the user turns a page, even across multiple changes and cold boots.
    if (remember) Remember(entry == Entry::Resume && view.position.uid == uid &&
                           view.position.offset <= view.chapter->text.size());
    return true;
} catch (const std::bad_alloc&) {
    view.message = "本章过长，内存不足";
    view.dirty = true;
    return false;
}

void MarkStored(int uid) {
    auto it = std::lower_bound(view.stored_uids.begin(), view.stored_uids.end(), uid);
    if (it == view.stored_uids.end() || *it != uid) view.stored_uids.insert(it, uid);
}

void ShowChapter(const Publication& result) {
    const size_t old_index = view.current;
    const auto old_chapter = view.chapter;
    view.chapter = result->chapter;
    view.current = view.target;
    view.footnote_open = false;
    if (!RelayoutChapter(view.entry, true)) {
        view.current = old_index;
        view.chapter = old_chapter;
        return;
    }
    view.opened_at = lv_tick_get();
    view.preload_pending = true;
    view.chapter_images = result;
    view.catalog_page = view.current / view.Rows();
    view.source = result->message;
    if (result->stored) MarkStored(view.catalog->at(view.target).uid);
    view.message.clear();
}

void LeaveReaderToCatalog() {
    DropPreload();
    Cancel();
    ClearReaderWidgets();
    DropReaderFont();
    view.busy = false;
    view.menu_open = false;
    view.font_picker = false;
    view.footnote_open = false;
    view.action = Action::Catalog;
    view.chapter.reset();
    view.chapter_images.reset();
    view.layout = {};
    view.message = view.catalog_status;
    view.dirty = true;
}

void Back(lv_event_t*) {
    if (view.confirm) {
        view.confirm = false;
        view.dirty = true;
    } else if (view.chapter && view.footnote_open) {
        view.footnote_open = false;
        EpdRequestContentChange();
        EpdRequestBlackEqualization();
        view.dirty = true;
    } else if (view.chapter && view.font_picker) {
        view.font_picker = false;
        view.dirty = true;
    } else if (view.chapter && view.menu_open) {
        view.menu_open = false;
        view.dirty = true;
    } else if (view.chapter || (view.action == Action::Read && view.busy)) {
        LeaveReaderToCatalog();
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
        view.position = {};
        view.catalog.reset();
        view.epub_ready = false;
        view.epub_path.clear();
        view.catalog_online = false;
        view.in_catalog = view.busy = false;
        view.dirty = true;
        view.message = view.shelf_status;
        Begin(view.library_open ? Action::Library : Action::Covers);
    } else if (view.library_open) {
        Cancel();
        view.busy = view.library_open = false;
        view.library.clear();
        view.dirty = true;
        view.message = view.shelf_status;
        Begin(Action::Covers);
    } else {
        ScreenNavigateBack();
    }
}

void Turn(int step) {
    if (view.confirm || view.download_open || view.account.empty()) return;
    if (view.busy && (view.action == Action::Read || view.action == Action::Prefetch)) return;
    if (view.chapter) {
        if (view.footnote_open) {
            view.footnote_open = false;
            EpdRequestContentChange();
            EpdRequestBlackEqualization();
        }
        if (view.menu_open) {
            view.menu_open = false;
            view.font_picker = false;
        }
        if (step < 0 && !view.page) {
            if (view.current) ReadChapter(view.current - 1, Entry::Last);
        } else if (step > 0 && view.page + 1 == view.layout.Pages()) {
            ReadChapter(view.current + 1, Entry::First);
        } else {
            if (step < 0) --view.page;
            else ++view.page;
            view.message.clear();
            Remember();
            view.dirty = true;
        }
        return;
    }
    auto& page = view.Page();
    if ((step < 0 && !page) || (step > 0 && page + 1 >= view.Pages())) return;
    if (step < 0) --page;
    else ++page;
    view.dirty = true;
    Begin(Action::Covers);
}

void SelectBook(size_t index, bool resume = false) {
    if (!view.shelf || index >= view.shelf->size() || view.in_catalog || view.confirm) return;
    if (!view.library_open) view.shelf_status = view.busy ? "本地书架" : view.message;
    view.resume_latest = resume;
    if (resume) view.shelf_page = index / view.Rows();
    view.book = index;
    view.in_catalog = true;
    view.download_open = false;
    view.catalog_online = false;
    view.epub_ready = false;
    view.epub_path.clear();
    view.catalog_page = 0;
    view.position = {};
    view.stored_uids.clear();
    view.catalog_status.clear();
    Begin(Action::Catalog);
}

void Select(lv_event_t* e) {
    SelectBook(reinterpret_cast<uintptr_t>(lv_event_get_user_data(e)));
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

void PosText(lv_obj_t* parent, const std::string& value, int x, int y, int width, int h,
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
    RelayoutChapter(Entry::Resume, true);
}

void ApplySdFont(const FontChoice& choice) {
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
        view.dirty = true;
        return;
    }
    view.font_mode = 0;
    SaveFontMode(0);
    view.font_picker = false;
    RelayoutChapter(Entry::Resume, true);
}

void StepTtfSize(int delta) {
    if (!UsingTtfFont()) return;
    const auto& prof = GetUiResourceProfile();
    const int cur = BookReaderPrefsFontSize();
    const int next = std::clamp(cur + delta, prof.reader_font_min, std::min(prof.reader_font_max, 60));
    if (next == cur) return;
    ClearReaderWidgets();
    if (PrepareBookFont(BookReaderPrefsFontFile(), next) && ReloadBookFont()) {
        view.owns_book_font = true;
        RelayoutChapter(Entry::Resume, true);
    } else {
        EnsureBookFont();
        view.owns_book_font = true;
        view.message = "字号切换失败";
        view.dirty = true;
    }
}

void Image(lv_obj_t* parent, const Publication& owner_ref, const RasterImage& raster,
           int cx, int cy, int w, int h, bool qr, EpdContentRole role = EpdContentRole::Cover) {
    // Navigation can keep the outgoing screen alive after the model has changed.
    auto* owner = new (std::nothrow) Publication(owner_ref);
    if (!owner) return;
    auto* image = lv_image_create(parent);
    lv_obj_add_event_cb(image, [](lv_event_t* e) {
        delete static_cast<Publication*>(lv_event_get_user_data(e));
    }, LV_EVENT_DELETE, owner);
    lv_image_set_src(image, &raster.dsc);
    lv_image_set_antialias(image, !qr);
    const int scale = std::min(w * 256 / std::max<int>(1, raster.width),
                               h * 256 / std::max<int>(1, raster.height));
    lv_image_set_scale(image, qr ? scale : std::min(scale, 256));
    lv_obj_set_pos(image, cx - raster.width / 2, cy - raster.height / 2);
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
        const auto caption = std::to_string(entry.chapters) + " / " + std::to_string(entry.total) + " 章" +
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
    const Picture* cover = nullptr;
    if (view.images) {
        for (const auto& p : view.images->covers) if (p.row == i) cover = &p;
    }
    if (cover) Image(row, view.images, cover->image, x / 2, h / 2, x - 2 * kGap, h - kGap, false, EpdContentRole::Cover);
    else Text(row, std::to_string(i + 1), 0, 0, x, UiFontRole::Large);
    Text(row, b.title, x, -h / 4, kWidth - x, UiFontRole::Emphasis, LV_TEXT_ALIGN_LEFT);
    Text(row, b.author, x, 0, kWidth - x, UiFontRole::Caption, LV_TEXT_ALIGN_LEFT);
    std::string detail = (b.chapters > 0 ? std::to_string(b.chapters) + " 章  ·  " : "") +
                               "已读 " + std::to_string(b.progress) + "%  ·  查看目录";
    if (i < view.positions.size() && view.positions[i].uid >= 0) {
        const auto& p = view.positions[i];
        detail = i == view.latest ? "最近阅读" : "本地进度";
        if (p.chapter) detail += "  ·  第 " + std::to_string(p.chapter) + " / " + std::to_string(p.chapters) + " 章";
        if (p.pages) detail += "  ·  " + std::to_string(p.page) + " / " + std::to_string(p.pages) + " 页";
        if (i == view.latest && view.save_failed) detail = "阅读进度未保存";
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

void DrawDownloadPanel() {
    if (!view.shelf || !view.catalog || view.book >= view.shelf->size()) return;
    const auto& book = view.shelf->at(view.book);
    const size_t total = view.catalog->size();
    const bool downloading = view.busy && view.action == Action::CacheChapters;
    const size_t cached = view.epub_ready ? total : downloading ? view.batch_cached : view.stored_uids.size();
    const char* fmt = book.format == WR_FORMAT_TXT ? "TXT" : book.format == WR_FORMAT_PDF ? "PDF" : "EPUB";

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
    PosText(body, "离线下载管理", 0, y, kWidth - back_w - kGap, kButton, UiFontRole::Emphasis, LV_TEXT_ALIGN_LEFT);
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
    PosText(card, std::string("格式: ") + fmt + "  ·  按章缓存: " + std::to_string(cached) + " / " +
                      std::to_string(total) + " 章",
            card_pad, cy, cw, UiSy(30), UiFontRole::Caption, LV_TEXT_ALIGN_LEFT);
    cy += UiSy(34);
    auto storage = std::string(view.epub_ready ? "含 EPUB  ·  " : "") + "本书 " + FormatBytes(view.cache_bytes);
    if (view.free_bytes != UINT64_MAX) storage += "  ·  剩余 " + FormatBytes(view.free_bytes);
    if (downloading) storage = "仅下载有权限的章节，暂停后可继续";
    PosText(card, storage, card_pad, cy, cw, UiSy(30), UiFontRole::Caption, LV_TEXT_ALIGN_LEFT);
    cy += UiSy(34);
    PosText(card, view.message.empty() ? (view.catalog_online ? "已联网，可缓存章节或生成完整 EPUB" : "当前离线")
                                       : view.message,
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

    if (view.catalog_online && book.format != WR_FORMAT_PDF) {
        if (cached < total) {
            const char* all = !view.download_limit && view.retry ? "重试全书未缓存章节" :
                              (cached || (!view.download_limit && view.paused)) ? "继续缓存全书" : "缓存全书";
            SheetButton(body, all, 0, y, kWidth, btn_h, true, [](lv_event_t*) { StartBatchCache(0); });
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
            PosText(sheet, "放 .ttf/.otf 到 SD 卡 fonts_ttf/ 可解决生僻字缺字", sheet_pad, y, inner_w, UiSy(32),
                    UiFontRole::Caption, LV_TEXT_ALIGN_CENTER);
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
        view.dirty = true;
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
        view.dirty = true;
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
        view.dirty = true;
    });
}

void DrawReader() {
    SetChrome(true, view.menu_open);
    lv_obj_clean(reader_root);
    EnsureReaderFont();
    const auto* font = ActiveReaderFont();
    int ml = 0, mr = 0, mt = 0, mb = 0;
    const auto cfg = BuildLayoutConfig(font, ml, mr, mt, mb);
    const bool justify = BookReaderPrefsTextAlign() == kBookReaderTextAlignJustify;

    auto* page_box = lv_obj_create(reader_root);
    lv_obj_remove_style_all(page_box);
    lv_obj_set_pos(page_box, ml, mt);
    lv_obj_set_size(page_box, cfg.width, cfg.height);
    lv_obj_clear_flag(page_box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(page_box, LV_OBJ_FLAG_CLICKABLE);
    EpdSetContentRole(page_box, BookReaderPrefsAntialias() ? EpdContentRole::UiAntialias : EpdContentRole::UiMonochrome);

    const size_t begin = view.layout.PageBegin(view.page);
    const size_t end = view.layout.PageEnd(view.page);
    for (size_t i = begin; i < end; ++i) {
        const auto& ln = view.layout.lines[i];
        if (ln.image_index >= 0 && size_t(ln.image_index) < view.chapter->images.size()) {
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
            auto* slot = lv_obj_create(page_box);
            lv_obj_remove_style_all(slot);
            lv_obj_set_pos(slot, ln.x, ln.y);
            lv_obj_set_size(slot, ln.draw_w, ln.draw_h);
            lv_obj_clear_flag(slot, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_clear_flag(slot, LV_OBJ_FLAG_CLICKABLE);
            if (pic && !pic->image.empty()) {
                Image(slot, view.chapter_images, pic->image, ln.draw_w / 2, ln.draw_h / 2,
                      ln.draw_w, ln.draw_h, false, EpdContentRole::Illustration);
            } else {
                lv_obj_set_style_border_width(slot, UiSx(1), 0);
                lv_obj_set_style_border_color(slot, UiColorForeground(), 0);
                const std::string caption = img_meta.alt.empty() ? "[插图]" : ("[插图] " + img_meta.alt);
                PosText(slot, caption, UiSx(8), 0, std::max<int>(20, ln.draw_w - UiSx(16)), ln.draw_h,
                        UiFontRole::Caption, LV_TEXT_ALIGN_CENTER);
            }
            continue;
        }
        const std::string line_text = view.chapter->text.substr(ln.offset, ln.length);
        const int copies = ln.heading ? 2 : 1;
        for (int dx = 0; dx < copies; ++dx) {
            auto* label = lv_label_create(page_box);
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

    const auto page_notes = view.layout.PageFootnotes(*view.chapter, view.page);
    if (!view.menu_open && !(view.reader_flags & kFooter) && (!view.message.empty() || view.save_failed)) {
        SheetButton(reader_root, view.save_failed ? "进度未保存" : view.message.c_str(),
                    kGap, LV_VER_RES - kReaderFooterH, LV_HOR_RES - 2 * kGap, kReaderFooterH, true,
                    [](lv_event_t*) { view.menu_open = view.dirty = true; });
    }
    if (!view.menu_open && (view.reader_flags & kFooter)) {
        const int footer_y = LV_VER_RES - kReaderFooterH;
        const auto& ch = view.catalog->at(view.current);
        const auto left_text = view.message.empty() ? ch.title : view.message;
        const auto right_text = std::to_string(view.page + 1) + " / " + std::to_string(view.layout.Pages()) +
                                "  ·  " + (view.save_failed ? "进度未保存" : view.source);
        int right_limit = ml + cfg.width;
        if (!page_notes.empty()) {
            const int note_w = UiSx(68);
            const int note_h = UiSy(30);
            right_limit -= note_w + kGap;
            const std::string nlbl = "注 " + std::to_string(page_notes.size());
            SheetButton(reader_root, nlbl.c_str(), right_limit + kGap, footer_y + (kReaderFooterH - note_h) / 2,
                        note_w, note_h, false, [](lv_event_t* e) {
                lv_event_stop_bubbling(e);
                view.menu_open = false;
                view.font_picker = false;
                view.footnote_open = true;
                view.dirty = true;
            });
        }
        const int avail_footer = std::max<int>(80, right_limit - ml);
        const int right_w = std::min<int>(avail_footer / 2, UiSx(260));
        PosText(reader_root, left_text, ml, footer_y, std::max<int>(40, avail_footer - right_w - kGap), kReaderFooterH,
                UiFontRole::Caption, LV_TEXT_ALIGN_LEFT);
        PosText(reader_root, right_text, right_limit - right_w, footer_y, right_w, kReaderFooterH,
                UiFontRole::Caption, LV_TEXT_ALIGN_RIGHT);
    }

    if (view.footnote_open) DrawFootnotePopup(page_notes);
    else if (view.menu_open) DrawReaderOverlay(page_notes);
}

void Draw() {
    if (view.standby_paused) return;
    view.dirty = false;
    if (view.chapter && view.layout.Pages()) {
        DrawReader();
        return;
    }
    SetChrome(false, false);
    lv_obj_clean(body);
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
            Image(body, view.images, *view.images->qr, kWidth / 2, height / 2 - kButton, edge, edge, true);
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
        Button("退出", available + kGap, 0, action_w, [](lv_event_t*) {
            view.confirm = view.dirty = true;
        });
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
    Text(body, view.message, 0, (kButton + kTop - height) / 2, kWidth, UiFontRole::Caption, LV_TEXT_ALIGN_LEFT);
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
    if (auto result = Take()) {
        if (view.action == Action::Prefetch && result->signed_in && result->account == view.account) {
            view.action = Action::Read;
            if (view.busy) {
                view.busy = false;
                if (result->chapter) ShowChapter(result);
                else ReadChapter(view.target, view.entry);
            } else if (result->chapter) {
                view.next = result;
                if (result->stored) MarkStored(view.catalog->at(view.current + 1).uid);
            }
        } else if (view.action == Action::Read && result->signed_in && result->account == view.account) {
            view.busy = false;
            view.dirty = true;
            if (result->chapter) ShowChapter(result);
            else view.message = result->message;
        } else if (view.action == Action::Covers) {
            if (result->account == view.account && !result->covers.empty()) {
                view.images = result;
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
                    if (result->done) view.retry = result->retry;
                }
                if (result->scanned) {
                    view.cache_bytes = result->cache_bytes;
                    view.cache_mount = result->mount;
                    view.free_bytes = result->free_bytes;
                    view.stored_uids = result->stored_uids;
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
                view.positions = result->positions;
                view.latest = SIZE_MAX;
                view.sequence = 0;
                for (size_t i = 0; i < view.positions.size(); ++i) {
                    const auto& p = view.positions[i];
                    if (p.uid >= 0 && (view.latest == SIZE_MAX || p.sequence > view.sequence)) {
                        view.latest = i;
                        view.sequence = p.sequence;
                    }
                }
            }
            if (result->catalog) {
                const bool first_catalog = !view.catalog;
                view.catalog = result->catalog;
                view.position = result->position;
                view.stored_uids = result->stored_uids;
                view.epub_ready = result->epub_ready;
                view.epub_path = result->epub_path;
                view.catalog_online = result->online;
                view.catalog_status = result->done ? result->message : "本地目录";
                if (first_catalog) {
                    const size_t resume = view.ResumeIndex();
                    if (resume != SIZE_MAX) view.catalog_page = resume / view.Rows();
                }
                const auto index = view.ResumeIndex();
                if (view.resume_latest && index != SIZE_MAX &&
                    (result->done || view.epub_ready ||
                     std::binary_search(view.stored_uids.begin(), view.stored_uids.end(), view.position.uid))) {
                    view.resume_latest = false;
                    ReadChapter(index, Entry::Resume);
                } else if (result->done && view.library_open) {
                    OpenDownloads();
                } else if (result->done && view.resume_latest) {
                    view.resume_latest = false;
                    view.message = "目录已更新，请选择章节";
                }
            }
            view.Page() = std::min(view.Page(), view.Pages() - 1);
            view.dirty = true;
            if (result->done) Begin(Action::Covers);
        }
    }
    if (view.save && view.save->load() != SaveState::Pending) {
        if (view.save->load() == SaveState::Failed) {
            view.save_failed = true;
            view.dirty = true;
        }
        view.save.reset();
    }
    MaybePreload();
    if (view.dirty) Draw();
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
        DropPreload();
        Cancel();
    } else if (event == UiPagePowerEvent::PauseViews) {
        view.standby_paused = true;
        // Release SD-backed reader fonts only after destroying labels that reference them.
        ClearReaderWidgets();
        if (body && lv_obj_is_valid(body)) lv_obj_clean(body);
        BookReaderPrefsSyncGlyphAa(0);
        DropReaderFont(false);
    } else if (event == UiPagePowerEvent::ResumeViews) {
        view.standby_paused = false;
        const bool interrupted = view.resume_interrupted;
        const Action resume_action = view.resume_action;
        view.resume_interrupted = false;
        if (view.chapter && view.catalog) {
            view.preload_pending = true;
            RelayoutChapter(Entry::Resume, false);
            Draw();
        } else if (interrupted && resume_action == Action::Read && view.catalog) {
            ReadChapter(view.target, view.entry);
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
            if (!view.images) Begin(Action::Covers);
        } else {
            Begin(Action::Open);
            Draw();
        }
    }
}

bool BootClick() {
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
    view.dirty = true;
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
            view.dirty = true;
            return;
        }
        if (view.menu_open) {
            view.menu_open = false;
            view.font_picker = false;
            view.dirty = true;
            return;
        }
        lv_point_t point{};
        lv_indev_get_point(lv_event_get_indev(e), &point);
        if (point.x < LV_HOR_RES / 3) Turn(-1);
        else if (point.x >= (LV_HOR_RES * 2) / 3) Turn(1);
        else {
            view.menu_open = true;
            view.font_picker = false;
            view.dirty = true;
        }
    }, LV_EVENT_CLICKED, nullptr);

    if (status_bar) lv_obj_move_foreground(status_bar);
    if (status_overlay) lv_obj_move_foreground(status_overlay);

    VkKeyScreenDesc keys;
    keys.factory = WeReadScreen::Create;
    keys.on_key = Key;
    keys.on_boot_click = BootClick;
    keys.volume_keys_turn_pages = [] { return true; };
    keys.on_page_key = [](const char* key, bool) { return Key(key); };
    VkKey_AttachScreen(scr, "WeRead", keys);
    lifecycle.Bind(scr, {Update, Power, [] {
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
    }, 150u});
    view = {};
    Begin(Action::Open);
    Draw();
    return scr;
}
