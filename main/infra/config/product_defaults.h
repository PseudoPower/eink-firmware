#pragma once

/**
 * @file product_defaults.h
 * @brief Low-level product identity and locale defaults shared across layers.
 *
 * Kept in main/infra/config/ so lower layers (boards/, assets/, infra/) can read
 * product branding/locale defaults without depending on sysmgmt/.
 * Higher layers should prefer "sysmgmt/product_defaults.h" which includes this header.
 */

#include "sdkconfig.h"

#ifndef BOARD_USB_MANUFACTURER
#define BOARD_USB_MANUFACTURER "Metalio"  // USB 设备制造商标识
#endif

#ifndef BOARD_AP_SSID_PREFIX
#define BOARD_AP_SSID_PREFIX "Metalio"    // 文件传输热点名称前缀
#endif

#ifndef BOARD_DEFAULT_LANGUAGE
#if CONFIG_PRODUCT_GLOBAL
#define BOARD_DEFAULT_LANGUAGE "en-US"    // 未保存语言偏好时的默认语言
#else
#define BOARD_DEFAULT_LANGUAGE "zh-CN"    // 未保存语言偏好时的默认语言
#endif
#endif

#ifndef BOARD_CHAT_PROVIDER_DEFAULT
#if CONFIG_PRODUCT_GLOBAL
#define BOARD_CHAT_PROVIDER_DEFAULT 2     // 默认对话云服务：0百问、2网易
#else
#define BOARD_CHAT_PROVIDER_DEFAULT 0     // 默认对话云服务：0百问、2网易
#endif
#endif
