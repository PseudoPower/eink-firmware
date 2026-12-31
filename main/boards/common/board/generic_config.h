#ifndef EINK_BSP_GENERIC_CONFIG_H
#define EINK_BSP_GENERIC_CONFIG_H

/**
 * @file generic_config.h
 * @brief Hardware-neutral compile-time configuration defaults for non-Metalio
 *        eink_bsp boards. All actual pins, buses, and capabilities are owned
 *        by components/eink_bsp/boards/<board>/.
 */

#include <driver/gpio.h>
#include "sdkconfig.h"

#define BOARD_HAS_CELLULAR_VOICE 0
#define BOARD_CELLULAR_HAS_EXTERNAL_SIM 0
#define BOARD_CELLULAR_INTERNAL_SIM_SLOT 0

#define BOARD_BOOT_LONG_PRESS_MS 500
#define BOARD_POWER_LONG_PRESS_MS 3000

/* Panel logical/physical geometry matching 3.97" 480x800 SPI EPD (SSD1677). */
#define DISPLAY_WIDTH 800
#define DISPLAY_HEIGHT 480
#define DISPLAY_CONTENT_LEFT_INSET 0
#define DISPLAY_CONTENT_RIGHT_INSET 0
#define DISPLAY_CONTENT_TOP_INSET 0
#define DISPLAY_CONTENT_BOTTOM_INSET 0
#define DISPLAY_MIRROR_X false
#define DISPLAY_MIRROR_Y false
#define DISPLAY_CONTENT_W DISPLAY_HEIGHT
#define DISPLAY_CONTENT_H DISPLAY_WIDTH

/* Cover virtual key coordinates unused on touchless generic boards. */
#define TOUCH_VK_HOME_X 0
#define TOUCH_VK_HOME_Y 0
#define TOUCH_VK_PREV_X 0
#define TOUCH_VK_PREV_Y 0
#define TOUCH_VK_NEXT_X 0
#define TOUCH_VK_NEXT_Y 0

/* Hardware capability compile-time gates (runtime truth comes from bsp_has_cap). */
#define BOARD_HAS_FRONTLIGHT 0
#define BOARD_FRONTLIGHT_MAX_OUTPUT_PERCENT 0
#define BOARD_HAS_VCOM 0
#define BOARD_SUPPORTS_PAGE_WIPE 0
#define BOARD_SUPPORTS_READING_THEME 0
#define BOARD_DISPLAY_GRAY_LEVELS 2

#define BOARD_REFRESH_PROFILE_MASK 1
#define BOARD_REFRESH_PROFILE_DEFAULT 0

/* UI & reader resource sizing for 480x800 1bpp panels. */
#define BOARD_UI_FONT_SIZE 25
#define BOARD_UI_LARGE_FONT_SIZE 25
#define BOARD_UI_EMPHASIS_NATIVE_BPP 0
#define BOARD_UI_CAPTION_FONT_SIZE 25
#define BOARD_READER_FONT_SIZE 25
#define BOARD_READER_FONT_MIN 20
#define BOARD_READER_FONT_MAX 40
#define BOARD_READER_FONT_FILE "xiawuzhenkai_25_2.ef"

/* Safe ESP32-S3 CPU frequency rails and neutral battery/charger placeholders. */
#define BOARD_CPU_PERFORMANCE_MHZ {240, 240, 240}
#define BOARD_CPU_NORMAL_MHZ {240, 240, 80}
#define BOARD_CPU_SAVING_MHZ {240, 80, 80}

#define BOARD_BATTERY_USE_CHIP_SOC 0
#define BOARD_BATTERY_DESIGN_CAPACITY_MAH 0
#define BOARD_BATTERY_FULL_MV 4200
#define BOARD_BATTERY_FULL_EXIT_MV 4150
#define BOARD_BATTERY_STEP_PERCENT 1
#define BOARD_BATTERY_LINEAR 1

#define BOARD_CHARGE_CURRENT_OPTIONS_MA {500}
#define BOARD_CHARGE_CURRENT_DEFAULT_MA 500

#define BOARD_WIFI_MAX_TX_POWER 0

#endif  // EINK_BSP_GENERIC_CONFIG_H
