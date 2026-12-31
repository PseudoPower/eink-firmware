#pragma once

#include <driver/gpio.h>
#include <driver/spi_master.h>

/* Pure hardware pin constants for Metalio E-Ink4 Lite (ESP32-S3, 3.97" SPI EPD). */

#define BSP_PIN_BOOT_BTN              GPIO_NUM_0
#define BSP_PIN_TOUCH_INT             GPIO_NUM_1
#define BSP_PIN_POWER_BTN             GPIO_NUM_3
#define BSP_PIN_CHARGE_STAT           GPIO_NUM_10
#define BSP_PIN_POWER_OFF             GPIO_NUM_15
#define BSP_PIN_I2C_SDA               GPIO_NUM_41
#define BSP_PIN_I2C_SCL               GPIO_NUM_42
#define BSP_PIN_CHARGE_DONE           GPIO_NUM_44

/* SPI EPD (GDEM0397T81 / SSD1677) */
#define BSP_EPD_SPI_HOST              SPI3_HOST
#define BSP_EPD_SPI_CLK_HZ            10000000
#define BSP_PIN_EPD_MOSI              GPIO_NUM_8
#define BSP_PIN_EPD_BUSY              GPIO_NUM_9
#define BSP_PIN_EPD_DC                GPIO_NUM_13
#define BSP_PIN_EPD_SCLK              GPIO_NUM_14
#define BSP_PIN_EPD_RST               GPIO_NUM_18
#define BSP_PIN_EPD_CS                GPIO_NUM_45

/* Capacitive touch (CST816S, native portrait 480x800) & cover virtual keys */
#define BSP_TOUCH_WIDTH               480
#define BSP_TOUCH_HEIGHT              800
#define BSP_TOUCH_VK_HOME_X           80
#define BSP_TOUCH_VK_HOME_Y           900
#define BSP_TOUCH_VK_NEXT_X           240
#define BSP_TOUCH_VK_NEXT_Y           900
#define BSP_TOUCH_VK_PREV_X           400
#define BSP_TOUCH_VK_PREV_Y           900

/* SDMMC 1-bit pins */
#define BSP_PIN_SDMMC_CLK             GPIO_NUM_38
#define BSP_PIN_SDMMC_D0              GPIO_NUM_39
#define BSP_PIN_SDMMC_CMD             GPIO_NUM_40
#define BSP_PIN_SDMMC_DAT3            GPIO_NUM_46

#define BSP_CHARGE_USB_ABSENT_MAX_MV  400
