#pragma once

#include <lvgl.h>

/** @brief 返回本地化星期短名，索引 0 为周日，越界返回空串。 */
const char* DateRow_WeekdayShortName(int wday);

struct DateRowWidgets {
    lv_obj_t* row = nullptr;
    lv_obj_t* date_lbl = nullptr;
    lv_obj_t* weekday_lbl = nullptr;
};

/** @brief 创建经典的日历图标 + 日期 + 星期组合控件，随父容器销毁。 */
DateRowWidgets DateRow_Create(lv_obj_t* parent, const lv_font_t* font, const char* date_placeholder);
