#include "ui/common/widgets/date_row.h"
#include "assets/lang_config.h"
#include "ui/common/drawing/rendering/home_icon_source.h"
#include "ui/common/drawing/ui_scale.h"
#include "ui/common/drawing/ui_theme.h"

static constexpr lv_coord_t kCalendarIconW = UiSx(62);
static constexpr lv_coord_t kCalendarIconH = UiSy(59);
static constexpr lv_coord_t kCalendarGap = UiSx(12);

const char* DateRow_WeekdayShortName(int wday) {
    switch (wday) {
        case 0:
            return LangString_HOME_WDAY_SUN;
        case 1:
            return LangString_HOME_WDAY_MON;
        case 2:
            return LangString_HOME_WDAY_TUE;
        case 3:
            return LangString_HOME_WDAY_WED;
        case 4:
            return LangString_HOME_WDAY_THU;
        case 5:
            return LangString_HOME_WDAY_FRI;
        case 6:
            return LangString_HOME_WDAY_SAT;
        default:
            return "";
    }
}

DateRowWidgets DateRow_Create(lv_obj_t* parent, const lv_font_t* font, const char* date_placeholder) {
    DateRowWidgets widgets;
    lv_obj_t* date_row = lv_obj_create(parent);
    lv_obj_remove_style_all(date_row);
    lv_obj_set_size(date_row, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(date_row, LV_OPA_TRANSP, 0);
    lv_obj_set_flex_flow(date_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(date_row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(date_row, kCalendarGap, 0);
    lv_obj_clear_flag(date_row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(date_row, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t* cal_icon = lv_image_create(date_row);
    lv_image_set_src(cal_icon, HomeIconSource("A:ic_s_standby_calendar.spng"));
    lv_obj_set_size(cal_icon, kCalendarIconW, kCalendarIconH);
    lv_image_set_inner_align(cal_icon, LV_IMAGE_ALIGN_CONTAIN);
    lv_obj_clear_flag(cal_icon, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t* date_col = lv_obj_create(date_row);
    lv_obj_remove_style_all(date_col);
    lv_obj_set_size(date_col, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(date_col, LV_OPA_TRANSP, 0);
    lv_obj_set_flex_flow(date_col, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(date_col, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_row(date_col, 4, 0);
    lv_obj_clear_flag(date_col, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(date_col, LV_OBJ_FLAG_CLICKABLE);

    widgets.date_lbl = lv_label_create(date_col);
    lv_label_set_text(widgets.date_lbl, date_placeholder);
    lv_obj_set_style_text_font(widgets.date_lbl, font, 0);
    lv_obj_set_style_text_color(widgets.date_lbl, UiColorForeground(), 0);
    lv_obj_set_style_text_align(widgets.date_lbl, LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_clear_flag(widgets.date_lbl, LV_OBJ_FLAG_CLICKABLE);

    widgets.weekday_lbl = lv_label_create(date_col);
    lv_label_set_text(widgets.weekday_lbl, "");
    lv_obj_set_style_text_font(widgets.weekday_lbl, font, 0);
    lv_obj_set_style_text_color(widgets.weekday_lbl, UiColorForeground(), 0);
    lv_obj_set_style_text_align(widgets.weekday_lbl, LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_clear_flag(widgets.weekday_lbl, LV_OBJ_FLAG_CLICKABLE);

    widgets.row = date_row;
    return widgets;
}
