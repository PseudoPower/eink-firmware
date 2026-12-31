#pragma once

#include <driver/gpio.h>

/* Pure hardware pin & electrical constants for Metalio E-Ink4-Plus (ESP32-S31). */

#define BSP_PIN_I2C_SDA          GPIO_NUM_0
#define BSP_PIN_I2C_SCL          GPIO_NUM_1
#define BSP_PIN_IOEXP_INT        GPIO_NUM_2
#define BSP_PIN_CELL_SRDY        GPIO_NUM_3
#define BSP_PIN_TOUCH_INT        GPIO_NUM_5
#define BSP_PIN_FL_COOL          GPIO_NUM_6
#define BSP_PIN_FL_WARM          GPIO_NUM_7
#define BSP_PIN_BOOT_BTN         GPIO_NUM_61

#define BSP_PIN_EPD_D0           GPIO_NUM_8
#define BSP_PIN_EPD_D1           GPIO_NUM_9
#define BSP_PIN_EPD_D2           GPIO_NUM_10
#define BSP_PIN_EPD_D3           GPIO_NUM_11
#define BSP_PIN_EPD_D4           GPIO_NUM_12
#define BSP_PIN_EPD_D5           GPIO_NUM_13
#define BSP_PIN_EPD_D6           GPIO_NUM_14
#define BSP_PIN_EPD_D7           GPIO_NUM_15
#define BSP_PIN_EPD_XCL          GPIO_NUM_16
#define BSP_PIN_EPD_XLE          GPIO_NUM_17
#define BSP_PIN_EPD_XOE          GPIO_NUM_18
#define BSP_PIN_EPD_MODE         GPIO_NUM_19
#define BSP_PIN_EPD_XSTL         GPIO_NUM_4
#define BSP_PIN_EPD_SPV          GPIO_NUM_35
#define BSP_PIN_EPD_BORDER       GPIO_NUM_37
#define BSP_PIN_EPD_CKV          GPIO_NUM_40

#define BSP_PIN_SDMMC_D0         GPIO_NUM_20
#define BSP_PIN_SDMMC_D1         GPIO_NUM_21
#define BSP_PIN_SDMMC_D2         GPIO_NUM_22
#define BSP_PIN_SDMMC_D3         GPIO_NUM_23
#define BSP_PIN_SDMMC_CLK        GPIO_NUM_24
#define BSP_PIN_SDMMC_CMD        GPIO_NUM_25

#define BSP_IOEXP_PWR_PULSE_BIT  (1u << 3) /* Port 1, P13 */
#define BSP_PWR_PULSE_INTERVAL_MS 100
#define BSP_PWR_PULSE_COUNT       15
#define BSP_CX2271_SENSE_MOHM     10
