#pragma once

// 仅供联调（CONFIG_EINK_CARTOS_REMOTE）：从 USB 串口模拟点按与按键、取回画面，并记录从输入到落墨的时间。
//   t X Y        点一下      w X Y X2 Y2  滑动
//   h X Y X2 Y2  按住一秒再拖动
//   k u|d|b [MS]  音量加、音量减、BOOT，按住 MS 毫秒，默认 60
//   c l|m|r [MS]  屏幕下方的左、中、右键，同上
//   s            取回画面：@SHOT 宽 高 行字节 格式，随后是像素
//   z MS         等一会儿再执行后面的命令，用于 U 盘占用插口期间
//   p MS         待机，MS 毫秒后唤醒，浅睡最长一分钟一段，因此可能晚一分钟。
//                串口会断开，重新打开时芯片复位，期间的日志用 l 取回
//   l            取回上一次 p 之后的日志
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
