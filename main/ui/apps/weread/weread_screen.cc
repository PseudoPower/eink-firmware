#include "weread_screen.h"
#include <algorithm>
#include <cstring>
#include <new>
#include <utility>
#include "business/weread/weread_service.h"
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
UiPageLifecycle lifecycle;
lv_obj_t* body;
int height;

enum class Entry { Resume, First, Last };
constexpr int kTextTop = kButton + kGap;
constexpr int kLineGap = UiSy(6);

struct View {
    Action action = Action::Open;
    bool busy = false, dirty = true, confirm = false, in_catalog = false;
    std::string message, shelf_status, account, name;
    std::shared_ptr<const Shelf> shelf;
    std::shared_ptr<const Catalog> catalog;
    Publication images;
    std::shared_ptr<const ChapterText> chapter;
    Pagination layout;
    Position position;
    std::vector<int> stored_uids;
    SaveTicket save;
    std::string catalog_status, source;
    Entry entry = Entry::Resume;
    size_t target = 0, current = 0, page = 0;
    bool save_failed = false;
    size_t book = 0, shelf_page = 0, catalog_page = 0;

    size_t ResumeIndex() const {
        if (catalog && position.uid >= 0) {
            for (size_t i = 0; i < catalog->size(); ++i)
                if (catalog->at(i).uid == position.uid) return i;
        }
        return SIZE_MAX;
    }
    size_t Count() const {
        if (in_catalog) return catalog ? catalog->size() : 0;
        return shelf ? shelf->size() : 0;
    }
    size_t& Page() { return in_catalog ? catalog_page : shelf_page; }
    size_t Rows() const { return in_catalog ? 10 : 5; }
    size_t Pages() const { return std::max<size_t>(1, (Count() + Rows() - 1) / Rows()); }
} view;

void Begin(Action action) {
    Request req;
    req.action = action;
    if (action == Action::Catalog || action == Action::Covers) req.account = view.account;
    if (action == Action::Catalog) req.book = view.shelf->at(view.book);
    if (action == Action::Covers) {
        if (!view.shelf || view.shelf->empty() || view.in_catalog || view.busy) return;
        req.shelf = view.shelf;
        req.first = view.shelf_page * view.Rows();
        req.count = view.Rows();
    } else {
        view.message = action == Action::Login ? "正在获取二维码" :
                       action == Action::Logout ? "正在退出登录" :
                       action == Action::Catalog ? "正在读取目录" : "正在读取书架";
        view.dirty = true;
    }
    view.action = action;
    view.images.reset();
    const bool started = Start(std::move(req));
    view.busy = started && action != Action::Covers;
    if (!started && action != Action::Covers) view.message = "任务繁忙，请重试";
}

void Remember() {
    view.position = {view.catalog->at(view.current).uid, view.layout.Start(view.page)};
    view.save = SavePosition(view.account, view.shelf->at(view.book), view.position);
    view.save_failed = !view.save;
}

void ReadChapter(size_t index, Entry entry) {
    if (!view.catalog || index >= view.catalog->size() || (view.action == Action::Read && view.busy)) return;
    Request req;
    req.action = Action::Read;
    req.account = view.account;
    req.book = view.shelf->at(view.book);
    req.uid = view.catalog->at(index).uid;
    view.target = index;
    view.entry = entry;
    view.action = Action::Read;
    view.busy = Start(std::move(req));
    view.message = view.busy ? "正在读取正文" : "任务繁忙，请重试";
    view.dirty = true;
}

int MeasureGlyph(uint32_t cp, const void* font) {
    return lv_font_get_glyph_width(static_cast<const lv_font_t*>(font), cp, 0);
}

void ShowChapter(const Result& result) try {
    const auto* font = UiFont();
    const int space = height - kButton - kGap - kTextTop;
    const int rows = (space + kLineGap) / (font->line_height + kLineGap);
    auto layout = Paginate(result.chapter->text, kWidth - 3, rows, MeasureGlyph, font);
    if (!layout.Pages()) {
        view.message = "本章没有文字";
        return;
    }
    const auto uid = view.catalog->at(view.target).uid;
    size_t page = 0;
    if (view.entry == Entry::Last) page = layout.Pages() - 1;
    if (view.entry == Entry::Resume && view.position.uid == uid &&
        view.position.offset < result.chapter->text.size()) page = layout.PageAt(view.position.offset);
    view.page = page;
    view.layout = std::move(layout);
    view.chapter = result.chapter;
    view.current = view.target;
    view.catalog_page = view.current / view.Rows();
    view.source = result.message;
    auto it = std::lower_bound(view.stored_uids.begin(), view.stored_uids.end(), uid);
    if (result.stored && (it == view.stored_uids.end() || *it != uid)) view.stored_uids.insert(it, uid);
    view.message.clear();
    Remember();
} catch (const std::bad_alloc&) {
    view.message = "本章过长，内存不足";
}

void Back(lv_event_t*) {
    if (view.confirm) {
        view.confirm = false;
        view.dirty = true;
    } else if (view.chapter || (view.action == Action::Read && view.busy)) {
        Cancel();
        view.busy = false;
        view.action = Action::Catalog;
        view.chapter.reset();
        view.layout = {};
        view.message = view.catalog_status;
        view.dirty = true;
    } else if (view.in_catalog) {
        Cancel();
        view.position = {};
        view.save.reset();
        view.catalog.reset();
        view.in_catalog = view.busy = false;
        view.dirty = true;
        view.message = view.shelf_status;
        Begin(Action::Covers);
    } else {
        ScreenNavigateBack();
    }
}

void Turn(int step) {
    if (view.confirm || view.account.empty()) return;
    if (view.busy && view.action == Action::Read) return;
    if (view.chapter) {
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

void Select(lv_event_t* e) {
    const size_t index = reinterpret_cast<uintptr_t>(lv_event_get_user_data(e));
    if (!view.shelf || index >= view.shelf->size() || view.in_catalog || view.confirm) return;
    view.shelf_status = view.busy ? "本地书架" : view.message;
    view.book = index;
    view.in_catalog = true;
    view.catalog_page = 0;
    view.position = {};
    view.stored_uids.clear();
    view.catalog_status.clear();
    Begin(Action::Catalog);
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

void Button(const char* title, int x, int y, int w, lv_event_cb_t cb) {
    auto* btn = ScreenCreateOutlineButton(body, title, w, kButton, cb);
    lv_obj_set_pos(btn, x, y);
}

void Image(lv_obj_t* parent, const RasterImage& raster, int cx, int cy, int w, int h, bool qr) {
    // Navigation can keep the outgoing screen alive after the model has changed.
    auto* owner = new (std::nothrow) Publication(view.images);
    if (!owner) return;
    auto* image = lv_image_create(parent);
    lv_obj_add_event_cb(image, [](lv_event_t* e) {
        delete static_cast<Publication*>(lv_event_get_user_data(e));
    }, LV_EVENT_DELETE, owner);
    lv_image_set_src(image, &raster.dsc);
    lv_image_set_antialias(image, !qr);
    int scale = std::min(w * 256 / raster.width, h * 256 / raster.height);
    lv_image_set_scale(image, qr ? scale : std::min(scale, 256));
    lv_obj_set_pos(image, cx - raster.width / 2, cy - raster.height / 2);
    lv_obj_clear_flag(image, LV_OBJ_FLAG_CLICKABLE);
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
    if (view.in_catalog) {
        const auto& ch = view.catalog->at(i);
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(row, [](lv_event_t* event) {
            ReadChapter(reinterpret_cast<uintptr_t>(lv_event_get_user_data(event)), Entry::Resume);
        }, LV_EVENT_CLICKED, reinterpret_cast<void*>(i));
        int x = UiSx(4 + 12 * (std::clamp(ch.level, 1, 4) - 1));
        const bool cached = std::binary_search(view.stored_uids.begin(), view.stored_uids.end(), ch.uid);
        const auto title = (view.position.uid == ch.uid ? "续  " : "") + std::to_string(i + 1) + "  " + ch.title;
        Text(row, title, x, 0, kWidth - x - UiSx(cached || ch.paid ? 64 : 4),
             UiFontRole::Body, LV_TEXT_ALIGN_LEFT);
        if (cached || ch.paid)
            Text(row, cached ? "已缓存" : "付费", kWidth - UiSx(60), 0, UiSx(60), UiFontRole::Caption);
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
    if (cover) Image(row, cover->image, x / 2, h / 2, x - 2 * kGap, h - kGap, false);
    else Text(row, std::to_string(i + 1), 0, 0, x, UiFontRole::Large);
    Text(row, b.title, x, -h / 4, kWidth - x, UiFontRole::Emphasis, LV_TEXT_ALIGN_LEFT);
    Text(row, b.author, x, 0, kWidth - x, UiFontRole::Caption, LV_TEXT_ALIGN_LEFT);
    const std::string detail = (b.chapters > 0 ? std::to_string(b.chapters) + " 章  ·  " : "") +
                               "已读 " + std::to_string(b.progress) + "%  ·  查看目录";
    Text(row, detail, x, h / 4, kWidth - x, UiFontRole::Caption, LV_TEXT_ALIGN_LEFT);
}

void DrawReader() {
    const int footer = height - kButton;
    constexpr int w = UiSx(96);
    const auto& chapter = view.catalog->at(view.current);
    const auto title = std::to_string(view.current + 1) + "  " + chapter.title;
    Text(body, view.message.empty() ? title : view.message, 0, (kButton - height) / 2,
         kWidth - w - kGap, UiFontRole::Emphasis, LV_TEXT_ALIGN_LEFT);
    Button("目录", kWidth - w, 0, w, Back);
    auto* text = lv_label_create(body);
    lv_obj_set_style_text_font(text, UiFont(), 0);
    lv_obj_set_style_text_letter_space(text, 0, 0);
    lv_obj_set_style_text_line_space(text, kLineGap, 0);
    lv_label_set_long_mode(text, LV_LABEL_LONG_CLIP);
    lv_obj_set_size(text, kWidth, footer - kGap - kTextTop);
    lv_obj_set_pos(text, 0, kTextTop);
    lv_label_set_text(text, view.layout.Page(view.chapter->text, view.page).c_str());
    lv_obj_add_flag(text, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(text, [](lv_event_t* e) {
        lv_point_t point{};
        lv_indev_get_point(lv_event_get_indev(e), &point);
        Turn(point.x < LV_HOR_RES / 2 ? -1 : 1);
    }, LV_EVENT_CLICKED, nullptr);

    if (view.page || view.current)
        Button(view.page ? "上一页" : "上一章", 0, footer, w, [](lv_event_t*) { Turn(-1); });
    const bool last = view.page + 1 == view.layout.Pages();
    if (!last || view.current + 1 < view.catalog->size())
        Button(last ? "下一章" : "下一页", kWidth - w, footer, w, [](lv_event_t*) { Turn(1); });
    else
        Button("读完", kWidth - w, footer, w, Back);
    const auto counter = std::to_string(view.page + 1) + " / " + std::to_string(view.layout.Pages());
    Text(body, counter + "  ·  " + (view.save_failed ? "进度未保存" : view.source), w, footer / 2,
         kWidth - 2 * w, UiFontRole::Caption);
}

void Draw() {
    lv_obj_clean(body);
    view.dirty = false;
    if (view.chapter) {
        DrawReader();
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
            Image(body, *view.images->qr, kWidth / 2, height / 2 - kButton, edge, edge, true);
        }
        Text(body, view.message, 0, height / 2 - 2 * kButton, kWidth);
        if (!view.busy)
            Button("微信扫码登录", (kWidth - half) / 2, height - kButton, half,
                   [](lv_event_t*) { Begin(Action::Login); });
        return;
    }
    constexpr int action_w = UiSx(84);
    const std::string heading = view.in_catalog ? view.shelf->at(view.book).title :
                                (view.name.empty() ? "我的书架" : view.name + " 的书架");
    int available = kWidth;
    if (!view.in_catalog) {
        available -= action_w + kGap;
        Button("退出", available + kGap, 0, action_w, [](lv_event_t*) {
            view.confirm = view.dirty = true;
        });
    }
    if (view.in_catalog && view.ResumeIndex() != SIZE_MAX && !view.busy) {
        available -= action_w + kGap;
        Button("续读", available + kGap, 0, action_w, [](lv_event_t*) {
            ReadChapter(view.ResumeIndex(), Entry::Resume);
        });
    }
    if (!view.busy) {
        available -= action_w + kGap;
        Button("刷新", available + kGap, 0, action_w, [](lv_event_t*) {
            Begin(view.in_catalog ? Action::Catalog : Action::Refresh);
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
        Text(body, view.in_catalog ? "暂无章节" : "书架为空", 0, 0, kWidth);
    constexpr int w = UiSx(105);
    if (view.Page()) Button("上一页", 0, footer, w, [](lv_event_t*) { Turn(-1); });
    if (view.Page() + 1 < view.Pages())
        Button("下一页", kWidth - w, footer, w, [](lv_event_t*) { Turn(1); });
    Text(body, std::to_string(view.Page() + 1) + " / " + std::to_string(view.Pages()),
         w, footer / 2, kWidth - 2 * w, UiFontRole::Caption);
}

void Update() {
    if (auto result = Take()) {
        if (view.action == Action::Read && result->signed_in && result->account == view.account) {
            view.busy = false;
            view.dirty = true;
            if (result->chapter) ShowChapter(*result);
            else view.message = result->message;
        } else if (view.action == Action::Covers) {
            if (result->account == view.account && !result->covers.empty()) {
                view.images = result;
                view.dirty = true;
            }
        } else {
            if (!result->signed_in || result->account != view.account) {
                const Action action = view.action;
                view = {};
                view.action = action;
            }
            view.busy = !result->done;
            view.account = result->account;
            view.name = result->name;
            view.message = result->message;
            view.images = result->qr ? result : nullptr;
            if (result->shelf) view.shelf = result->shelf;
            if (result->catalog) {
                view.catalog = result->catalog;
                view.position = result->position;
                view.stored_uids = result->stored_uids;
                view.catalog_status = result->done ? result->message : "本地目录";
            }
            view.Page() = std::min(view.Page(), view.Pages() - 1);
            view.dirty = true;
            if (result->done) Begin(Action::Covers);
        }
    }
    if (view.save && view.save->load() != SaveState::Pending) {
        if (view.save->load() == SaveState::Failed) {
            view.save_failed = true;
            if (view.chapter) view.dirty = true;
        }
        view.save.reset();
    }
    if (view.dirty) Draw();
}

void Power(UiPagePowerEvent event) {
    if (event == UiPagePowerEvent::StopTransfers || event == UiPagePowerEvent::PauseApplications) {
        Cancel();
    } else if (event == UiPagePowerEvent::ResumeViews) {
        view = {};
        Begin(Action::Open);
    }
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
    auto* header = ScreenCreatePageHeader(scr, status.height);
    lv_obj_align(ScreenCreateBackButton(header, Back), LV_ALIGN_LEFT_MID, kScreenListSideInset, 0);
    ScreenCreatePageTitle(header, "微信读书", kScreenTitleSide);
    const int top = status.height + kScreenListContentTop;
    height = LV_VER_RES - top - 2 * kGap;
    body = lv_obj_create(scr);
    lv_obj_remove_style_all(body);
    lv_obj_clear_flag(body, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(body, kWidth, height);
    lv_obj_align(body, LV_ALIGN_TOP_MID, 0, top);
    VkKeyScreenDesc keys;
    keys.factory = WeReadScreen::Create;
    keys.on_key = Key;
    keys.volume_keys_turn_pages = [] { return true; };
    keys.on_page_key = [](const char* key, bool) { return Key(key); };
    VkKey_AttachScreen(scr, "WeRead", keys);
    lifecycle.Bind(scr, {Update, Power, [] {
        Cancel();
        view = {};
        body = nullptr;
    }, 150u});
    view = {};
    Begin(Action::Open);
    Draw();
    return scr;
}
