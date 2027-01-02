#pragma once

#include "bsp_display.h"
#include "bsp_input.h"

/** @brief 按板型初始化外设、面板、存储卡与电源策略；显示不可用时返回 nullptr。 */
const bsp_display_t* BoardStart(bsp_input_event_cb_t on_input);

/** @brief 取出已读到、尚未应用的面板 VCOM 毫伏值，没有时返回零。 */
int BoardTakePanelVcom();

/** @brief 触摸芯片休眠与唤醒，板型不支持时返回 false。 */
bool BoardTouchSleep();
bool BoardTouchWake();

/** @brief USB 插口接到 U 盘还是串口；芯片自己切换的板子上无操作。 */
void BoardRouteUsb(bool to_disk);
