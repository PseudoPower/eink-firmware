#include <cstdio>
#include <cstring>
#include <ctime>
#include <esp_log.h>
#include <lvgl.h>
#include "ui/common/drawing/font/ui_fonts.h"
#include "assets/lang_config.h"
#include "ui/apps/standby/standby_classic_priv.h"
#include "ui/apps/standby/standby_classic_ui.h"
#include "ui/common/widgets/date_row.h"
#include "ui/common/runtime/haptic_feedback.h"
#include "ui/common/runtime/screen_common_nav.h"
#include "ui/common/drawing/ui_layout.h"
#include "ui/common/drawing/ui_theme.h"

bool StandbyClassic_alive = false;
bool StandbyClassic_as_overlay = false;

StandbyClassicUiState& StandbyClassic_State() {
    static StandbyClassicUiState s;
    return s;
}

const lv_font_t* StandbyClassic_DateFont() {
    return UiFont(UiFontRole::Large);
}

static void StandbyClassic_OnHomeBtnClicked(lv_event_t* /*e*/) {
    ScreenRequestHome();
}

void StandbyClassic_RefreshDateOnce() {
    if (StandbyClassic_State().date_lbl == nullptr) {
        return;
    }
    time_t now = time(nullptr);
    struct tm tm_info = {};
    if (localtime_r(&now, &tm_info) == nullptr || tm_info.tm_year < (2020 - 1900)) {
        lv_label_set_text(StandbyClassic_State().date_lbl, LangString_STANDBY_DATE_PLACEHOLDER);
        if (StandbyClassic_State().weekday_lbl != nullptr) {
            lv_label_set_text(StandbyClassic_State().weekday_lbl, "");
        }
        return;
    }
    char date_str[48];
    std::snprintf(date_str, sizeof(date_str), LangString_STANDBY_DATE_FMT, tm_info.tm_mon + 1, tm_info.tm_mday);
    lv_label_set_text(StandbyClassic_State().date_lbl, date_str);
    if (StandbyClassic_State().weekday_lbl != nullptr) {
        lv_label_set_text(StandbyClassic_State().weekday_lbl, DateRow_WeekdayShortName(tm_info.tm_wday));
    }
}

void StandbyClassic_BuildUi(lv_obj_t* root) {
    lv_obj_set_style_bg_color(root, UiColorBackground(), 0);
    lv_obj_set_style_bg_opa(root, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(root, 0, 0);
    lv_obj_set_style_border_width(root, 0, 0);
    lv_obj_clear_flag(root, LV_OBJ_FLAG_SCROLLABLE);

    const lv_coord_t content_w = LV_HOR_RES - 2 * kSidePad;
    const lv_coord_t content_h = LV_VER_RES - kTopPad;

    lv_obj_t* center = lv_obj_create(root);
    lv_obj_remove_style_all(center);
    lv_obj_set_size(center, content_w, content_h);
    lv_obj_align(center, LV_ALIGN_TOP_MID, 0, kTopPad);
    lv_obj_set_style_bg_opa(center, LV_OPA_TRANSP, 0);
    lv_obj_set_flex_flow(center, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(center, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(center, 0, 0);
    lv_obj_clear_flag(center, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(center, LV_OBJ_FLAG_CLICKABLE);
    // 猫图宽=可绘区，略宽于 center 侧边距；允许溢出绘制
    lv_obj_add_flag(center, LV_OBJ_FLAG_OVERFLOW_VISIBLE);

    lv_obj_t* spacer = lv_obj_create(center);
    lv_obj_remove_style_all(spacer);
    lv_obj_set_width(spacer, lv_pct(100));
    lv_obj_set_flex_grow(spacer, 1);
    lv_obj_set_style_bg_opa(spacer, LV_OPA_TRANSP, 0);
    lv_obj_clear_flag(spacer, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(spacer, LV_OBJ_FLAG_SCROLLABLE);

    const auto widgets = DateRow_Create(center, StandbyClassic_DateFont(), LangString_STANDBY_DATE_PLACEHOLDER);
    lv_obj_set_style_margin_bottom(widgets.row, kSectionGap, 0);
    StandbyClassic_State().date_lbl = widgets.date_lbl;
    StandbyClassic_State().weekday_lbl = widgets.weekday_lbl;

    StandbyClassic_State().home_btn = lv_obj_create(center);
    lv_obj_remove_style_all(StandbyClassic_State().home_btn);
    lv_obj_set_size(StandbyClassic_State().home_btn, content_w, kHomeBtnH);
    lv_obj_set_style_bg_color(StandbyClassic_State().home_btn, UiColorBackground(), 0);
    lv_obj_set_style_bg_opa(StandbyClassic_State().home_btn, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(StandbyClassic_State().home_btn, UiColorForeground(), 0);
    lv_obj_set_style_border_width(StandbyClassic_State().home_btn, kBorderW, 0);
    lv_obj_set_style_radius(StandbyClassic_State().home_btn, 8, 0);
    lv_obj_set_style_margin_bottom(StandbyClassic_State().home_btn, kHeroSectionGap, 0);
    lv_obj_clear_flag(StandbyClassic_State().home_btn, LV_OBJ_FLAG_SCROLLABLE);
    if (!StandbyClassic_as_overlay) {
        lv_obj_add_flag(StandbyClassic_State().home_btn, LV_OBJ_FLAG_CLICKABLE);
        HapticAttachClick(StandbyClassic_State().home_btn);
        lv_obj_add_event_cb(StandbyClassic_State().home_btn, StandbyClassic_OnHomeBtnClicked, LV_EVENT_CLICKED,
                            nullptr);
    } else {
        lv_obj_add_flag(StandbyClassic_State().home_btn, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(StandbyClassic_State().home_btn, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_margin_bottom(StandbyClassic_State().home_btn, 0, 0);
    }

    lv_obj_t* menu_icon = lv_image_create(StandbyClassic_State().home_btn);
    lv_image_set_src(menu_icon, "A:ic_s_standby_menu.spng");
    lv_obj_set_size(menu_icon, kMenuIcon, kMenuIcon);
    lv_obj_center(menu_icon);
    lv_obj_clear_flag(menu_icon, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t* hero = lv_obj_create(center);
    lv_obj_remove_style_all(hero);
    lv_obj_set_width(hero, content_w);
    lv_obj_set_height(hero, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(hero, LV_OPA_TRANSP, 0);
    lv_obj_set_flex_flow(hero, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(hero, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(hero, kHeroInnerGap, 0);
    lv_obj_clear_flag(hero, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(hero, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(hero, LV_OBJ_FLAG_OVERFLOW_VISIBLE);

    lv_obj_t* bubble = lv_image_create(hero);
    lv_image_set_src(bubble, "A:ic_s_standby_bubble.spng");
    lv_obj_set_size(bubble, kBubbleW, kBubbleH);
    lv_obj_clear_flag(bubble, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t* cat = lv_image_create(hero);
    lv_image_set_src(cat, "A:ic_s_standby_cat.spng");
    const auto cat_size = UiLayoutFitImage({content_w, content_h / 3}, {424, 202});
    lv_obj_set_size(cat, cat_size.width, cat_size.height);
    lv_image_set_inner_align(cat, LV_IMAGE_ALIGN_CONTAIN);
    lv_obj_clear_flag(cat, LV_OBJ_FLAG_CLICKABLE);
}

void StandbyClassic_StartOverlayRuntime() {
    StandbyClassic_RefreshDateOnce();
}

void StandbyClassic_Build(lv_obj_t* root, bool as_overlay) {
    if (root == nullptr) {
        return;
    }
    StandbyClassic_as_overlay = as_overlay;
    StandbyClassic_alive = true;
    StandbyClassic_State() = StandbyClassicUiState{};
    StandbyClassic_BuildUi(root);
}

void StandbyClassic_StartRuntime() {
    if (!StandbyClassic_alive) {
        return;
    }
    StandbyClassic_StartOverlayRuntime();
}

void StandbyClassic_StopRuntime() {}

void StandbyClassic_Teardown() {
    StandbyClassic_StopRuntime();
    StandbyClassic_alive = false;
    StandbyClassic_as_overlay = false;
    StandbyClassic_State() = StandbyClassicUiState{};
}
