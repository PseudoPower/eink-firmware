#pragma once
#include <cstddef>
#include <cstdint>
#include <lvgl.h>
#include "ui/common/widgets/date_row.h"
#include "ui/apps/standby/standby_classic.h"
#include "ui/common/drawing/ui_scale.h"

constexpr const char* TAG = "StandbyClassic";
// 源值对齐 397 standby_classic；经 UiSx/UiSy 同比例到 470
constexpr lv_coord_t kSidePad = UiSx(28);
constexpr lv_coord_t kHomeBtnH = UiSy(60);
constexpr lv_coord_t kSectionGap = UiSy(48);
constexpr lv_coord_t kHeroSectionGap = UiSy(20);
constexpr lv_coord_t kHeroInnerGap = UiSy(4);
constexpr lv_coord_t kTopPad = UiSy(12);
constexpr lv_coord_t kBubbleW = UiSx(316);
constexpr lv_coord_t kBubbleH = UiSy(94);
constexpr lv_coord_t kMenuIcon = UiSx(30);
constexpr lv_coord_t kBorderW = UiSx(2);

struct StandbyClassicUiState {
    lv_obj_t* date_lbl = nullptr;
    lv_obj_t* weekday_lbl = nullptr;
    lv_obj_t* home_btn = nullptr;
};

/** @brief 取经典待机 UI 状态 */
StandbyClassicUiState& StandbyClassic_State();
extern bool StandbyClassic_alive;       // 经典待机是否存活
extern bool StandbyClassic_as_overlay;  // 是否 Overlay 模式

/** @brief 日期文案字体 */
const lv_font_t* StandbyClassic_DateFont();
