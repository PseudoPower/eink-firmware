#pragma once

/**
 * @file product_defaults.h
 * @brief Product-level UI, reader, refresh, and power-policy defaults.
 *
 * Hardware facts (pins, panel geometry, battery/charger electrical parameters,
 * CPU frequency rails, RF TX limits) remain in board configs and components/eink_bsp/.
 * Board-specific screen-size overrides (e.g. BOARD_READER_MARGIN_MAX on Lite) take
 * precedence because config.h is included before the #ifndef guards below.
 */

#include "sdkconfig.h"
#include "config.h"
#include "infra/config/product_defaults.h"

// 显示刷新与界面策略默认值
#ifndef BOARD_DISPLAY_FULL_REFRESH_OPTIONS
#define BOARD_DISPLAY_FULL_REFRESH_OPTIONS {10, 15, 20}  // 可选周期全刷局刷次数
#endif
#ifndef BOARD_DISPLAY_PARTIALS_PER_FULL
#define BOARD_DISPLAY_PARTIALS_PER_FULL 15               // 连续局刷达到此次数后允许周期全刷
#endif
#ifndef BOARD_UI_EMPHASIS_EXPAND_PX
#define BOARD_UI_EMPHASIS_EXPAND_PX 1                    // 无匹配强调资源时横向加粗宽度，0 关闭，支持 1、2px
#endif
#ifndef BOARD_THEME_DARK_DEFAULT
#define BOARD_THEME_DARK_DEFAULT 0                       // 默认深色模式开关
#endif
#ifndef BOARD_HOME_STYLE_DEFAULT
#define BOARD_HOME_STYLE_DEFAULT 2                       // 默认首页主题编号，见 HomeCardStyle
#endif

// 阅读排版与偏好默认值
#ifndef BOARD_READER_MARGIN_DEFAULT
#define BOARD_READER_MARGIN_DEFAULT {24, 24, 24, 16}     // 默认左、右、上、下边距，像素
#endif
#ifndef BOARD_READER_MARGIN_MIN
#define BOARD_READER_MARGIN_MIN 0                        // 阅读边距下限，像素
#endif
#ifndef BOARD_READER_MARGIN_MAX
#define BOARD_READER_MARGIN_MAX 128                      // 阅读边距上限，像素
#endif
#ifndef BOARD_READER_LINE_SPACING_PERCENT
#define BOARD_READER_LINE_SPACING_PERCENT 10             // 自动行距占字体行框的百分比
#endif
#ifndef BOARD_READER_LINE_GAP_MIN
#define BOARD_READER_LINE_GAP_MIN 0                      // 手动行距下限，像素
#endif
#ifndef BOARD_READER_LINE_GAP_MAX
#define BOARD_READER_LINE_GAP_MAX 48                     // 手动行距上限，像素
#endif
#ifndef BOARD_READER_PARA_GAP_DEFAULT
#define BOARD_READER_PARA_GAP_DEFAULT 56                 // 默认额外段距，像素
#endif
#ifndef BOARD_READER_PARA_GAP_MIN
#define BOARD_READER_PARA_GAP_MIN 0                      // 段距下限，像素
#endif
#ifndef BOARD_READER_PARA_GAP_MAX
#define BOARD_READER_PARA_GAP_MAX 104                    // 段距上限，像素
#endif
#ifndef BOARD_READER_AA_DEFAULT
#define BOARD_READER_AA_DEFAULT 0                        // 默认阅读抗锯齿开关
#endif
#ifndef BOARD_READER_AA_STRENGTH_DEFAULT
#define BOARD_READER_AA_STRENGTH_DEFAULT 1               // 默认抗锯齿强度：0低、1中、2高
#endif
#ifndef BOARD_READER_AUTO_TURN_SECONDS
#define BOARD_READER_AUTO_TURN_SECONDS 10                // 默认自动翻页间隔，秒
#endif
#ifndef BOARD_READER_AUTO_TURN_MIN_SECONDS
#define BOARD_READER_AUTO_TURN_MIN_SECONDS 5             // 自动翻页间隔下限，秒
#endif
#ifndef BOARD_READER_AUTO_TURN_MAX_SECONDS
#define BOARD_READER_AUTO_TURN_MAX_SECONDS 45            // 自动翻页间隔上限，秒
#endif
#ifndef BOARD_READER_PAGE_TURN_DEFAULT
#define BOARD_READER_PAGE_TURN_DEFAULT 0                 // 默认翻页方式：0滑动、2推白；须符合板卡能力
#endif
#ifndef BOARD_READER_FOOTER_MASK_DEFAULT
#define BOARD_READER_FOOTER_MASK_DEFAULT 3               // 默认底栏信息：bit0章节、bit1进度、bit2电量、bit3时间
#endif
#ifndef BOARD_READER_TOC_ROWS
#define BOARD_READER_TOC_ROWS 9                          // 目录每页目标行数，含存在时的正文入口；空间不足时减少
#endif

// CPU 与待机/保网超时策略默认值
#ifndef BOARD_CPU_MODE_DEFAULT
#define BOARD_CPU_MODE_DEFAULT 1                         // 默认正常模式；0性能、1正常、2省电
#endif
#ifndef BOARD_CPU_ACTIVE_HOLD_MS
#define BOARD_CPU_ACTIVE_HOLD_MS 1500                    // 最后一次活动结束后保持活跃的时长，毫秒
#endif
#ifndef BOARD_IDLE_TO_STANDBY_SECONDS
#define BOARD_IDLE_TO_STANDBY_SECONDS (5 * 60)           // 无操作进入浅睡待机的秒数
#endif
#ifndef BOARD_NET_GRACE_OPTIONS_SECONDS
#define BOARD_NET_GRACE_OPTIONS_SECONDS {30, 60, 120, 0} // 空闲保网档位，秒；0表示永不因空闲断网
#endif
#ifndef BOARD_NET_GRACE_SECONDS
#define BOARD_NET_GRACE_SECONDS 30                       // 默认空闲保网时长，秒；0表示永不自动断网
#endif
#ifndef BOARD_STANDBY_OFF_OPTIONS_SECONDS
#define BOARD_STANDBY_OFF_OPTIONS_SECONDS {1800, 3600, 10800, 86400}  // 待机累计自动关机档位，秒；各项须大于0
#endif
#ifndef BOARD_STANDBY_OFF_SECONDS
#define BOARD_STANDBY_OFF_SECONDS 1800                   // 默认待机累计自动关机时长，秒；须在档位内
#endif

// 产测老化策略默认值
#ifndef BOARD_AGING_RESTART_SECONDS
#define BOARD_AGING_RESTART_SECONDS 300                  // 老化测试定时重启间隔，秒
#endif
