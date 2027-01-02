#pragma once

// 仅供联调（CONFIG_EINK_CARTOS_REMOTE）：从 USB 串口模拟点按与按键、取回画面，并记录从输入到落墨的时间。
//   t X Y        点一下      w X Y X2 Y2  滑动
//   h X Y X2 Y2  按住一秒再拖动
//   k u|d|b      音量加、音量减、BOOT      s  取回画面：@SHOT 宽 高 行字节 格式，随后是像素
//   z MS         等一会儿再执行后面的命令，用于 U 盘占用插口期间
//   p            待机，串口随之断开，须按电源键唤醒
#include <sdkconfig.h>
#include "bsp_input.h"

#if CONFIG_EINK_CARTOS_REMOTE
void RemoteStart(bsp_input_event_cb_t touch);
void RemoteNoteInput();
void RemoteNoteRefresh(bool begin);
#else
inline void RemoteStart(bsp_input_event_cb_t) {}
inline void RemoteNoteInput() {}
inline void RemoteNoteRefresh(bool) {}
#endif
