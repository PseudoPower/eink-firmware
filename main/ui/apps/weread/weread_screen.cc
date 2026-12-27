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

struct View {
    Action action = Action::Open;
    bool busy = false, dirty = true, confirm = false, in_catalog = false;
    std::string message, shelf_status, account, name;
    std::shared_ptr<const Shelf> shelf;
    std::shared_ptr<const Catalog> catalog;
    Publication images;
    size_t book = 0, shelf_page = 0, catalog_page = 0;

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

void Back(lv_event_t*) {
    if (view.confirm) {
        view.confirm = false;
        view.dirty = true;
    } else if (view.in_catalog) {
        Cancel();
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
        int x = UiSx(4 + 12 * (std::clamp(ch.level, 1, 4) - 1));
        Text(row, std::to_string(i + 1) + "  " + ch.title, x, 0, kWidth - x - UiSx(ch.paid ? 64 : 4),
             UiFontRole::Body, LV_TEXT_ALIGN_LEFT);
        if (ch.paid) Text(row, "付费", kWidth - UiSx(60), 0, UiSx(60), UiFontRole::Caption);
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

void Draw() {
    lv_obj_clean(body);
    view.dirty = false;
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
        if (view.action == Action::Covers) {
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
            if (result->catalog) view.catalog = result->catalog;
            view.Page() = std::min(view.Page(), view.Pages() - 1);
            view.dirty = true;
            if (result->done) Begin(Action::Covers);
        }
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
