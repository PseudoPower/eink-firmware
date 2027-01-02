#pragma once

#include <driver/gpio.h>

/* Pure hardware pin & electrical constants for Metalio E-Ink4-Plus (ESP32-S31). */

#define BSP_PIN_I2C_SDA                 GPIO_NUM_0
#define BSP_PIN_I2C_SCL                 GPIO_NUM_1
#define BSP_PIN_IOEXP_INT               GPIO_NUM_2
#define BSP_PIN_CELL_SRDY               GPIO_NUM_3
#define BSP_PIN_TOUCH_INT               GPIO_NUM_5
#define BSP_PIN_FL_COOL                 GPIO_NUM_6
#define BSP_PIN_FL_WARM                 GPIO_NUM_7
#define BSP_PIN_ANA_SW                  GPIO_NUM_36
#define BSP_PIN_BOOT_BTN                GPIO_NUM_61

/* I2S to the Bluetooth audio chip, which drives the clocks */
#define BSP_PIN_I2S_BCLK                GPIO_NUM_42
#define BSP_PIN_I2S_WS                  GPIO_NUM_43
#define BSP_PIN_I2S_DOUT                GPIO_NUM_44

/* Parallel EPD bus pins (E0470A14-AF 8-bit) */
#define BSP_PIN_EPD_D0                  GPIO_NUM_8
#define BSP_PIN_EPD_D1                  GPIO_NUM_9
#define BSP_PIN_EPD_D2                  GPIO_NUM_10
#define BSP_PIN_EPD_D3                  GPIO_NUM_11
#define BSP_PIN_EPD_D4                  GPIO_NUM_12
#define BSP_PIN_EPD_D5                  GPIO_NUM_13
#define BSP_PIN_EPD_D6                  GPIO_NUM_14
#define BSP_PIN_EPD_D7                  GPIO_NUM_15
#define BSP_PIN_EPD_XCL                 GPIO_NUM_16
#define BSP_PIN_EPD_XLE                 GPIO_NUM_17
#define BSP_PIN_EPD_XOE                 GPIO_NUM_18
#define BSP_PIN_EPD_MODE                GPIO_NUM_19
#define BSP_PIN_EPD_XSTL                GPIO_NUM_4
#define BSP_PIN_EPD_SPV                 GPIO_NUM_35
#define BSP_PIN_EPD_BORDER              GPIO_NUM_37
#define BSP_PIN_EPD_CKV                 GPIO_NUM_40

/* Parallel EPD panel geometry, timing, and VCOM hardware constants */
#define BSP_EPD_WIDTH                   684
#define BSP_EPD_HEIGHT                  1216
#define BSP_EPD_WHITE_BORDER_PIXELS     0
#define BSP_EPD_LCD_BOUNCE_LINES        8
#define BSP_EPD_TPS_WAKEUP_DELAY_US     4000
#define BSP_EPD_SY_ENABLE_DELAY_MS      4
#define BSP_EPD_VCOM_DEFAULT_MV         1200
#define BSP_EPD_VCOM_MIN_MV             1000
#define BSP_EPD_VCOM_MAX_MV             3000

/* PCA9555 / TCA9555 IO expander channel assignments (Port 0: 0..7, Port 1: 8..15) */
#define BSP_EPD_TPS_IO_VCOM_CTRL        0
#define BSP_EPD_TPS_IO_PWRUP            1
#define BSP_EPD_SY_IO_ENABLE            BSP_EPD_TPS_IO_PWRUP
#define BSP_EPD_TPS_IO_WAKEUP           2
#define BSP_EPD_IO_MOTOR                3
#define BSP_EPD_IO_PA_EN                4
#define BSP_EPD_IO_CAM_SCR_EN           5
#define BSP_EPD_IO_AUDIO_SEL            6
#define BSP_EPD_TPS_IO_PWR_GOOD         7
#define BSP_EPD_IO_VOL_UP               8
#define BSP_EPD_IO_VOL_DOWN             9
#define BSP_EPD_IO_TP_RST               10
#define BSP_EPD_IO_PWR_PULSE            11
#define BSP_EPD_IO_BT_PA_PWR            12
#define BSP_EPD_IO_RTC_INT              14
#define BSP_EPD_IO_POWER                15
#define BSP_EPD_TPS_IO_INT              15

/* Power rail settle / discharge timing */
#define BSP_IOEXP_PWR_PULSE_BIT         (1u << 3) /* Port 1, P13 */
#define BSP_PWR_PULSE_INTERVAL_MS       100
#define BSP_PWR_PULSE_COUNT             15
#define BSP_POWER_DISCHARGE_MOTOR_MS    3000
#define BSP_POWER_BT_RESET_LOW_MS       3000
#define BSP_POWER_RAIL_SETTLE_MS        80
#define BSP_CX2271_SENSE_MOHM           10

/* Capacitive touch (FT6336U) & off-screen cover virtual keys */
#define BSP_TOUCH_I2C_ADDR              0x38
#define BSP_TOUCH_VK_Y                  1600
#define BSP_TOUCH_VK_TOL                30
#define BSP_TOUCH_VK_HOME_X             100
#define BSP_TOUCH_VK_PREV_X             200
#define BSP_TOUCH_VK_NEXT_X             300

/* Frontlight hardware PWM */
#define BSP_FL_PWM_FREQ_HZ              20000u

/* SDMMC 4-bit Slot 0 pins */
#define BSP_PIN_SDMMC_D0                GPIO_NUM_20
#define BSP_PIN_SDMMC_D1                GPIO_NUM_21
#define BSP_PIN_SDMMC_D2                GPIO_NUM_22
#define BSP_PIN_SDMMC_D3                GPIO_NUM_23
#define BSP_PIN_SDMMC_CLK               GPIO_NUM_24
#define BSP_PIN_SDMMC_CMD               GPIO_NUM_25
