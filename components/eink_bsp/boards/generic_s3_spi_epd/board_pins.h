#pragma once

#include <driver/gpio.h>
#include <driver/spi_master.h>

/*
 * Pure hardware pinout for the Generic ESP32-S3 SPI E-Ink validation board.
 *
 * Pin choices avoid ESP32-S3 QIO Flash (GPIO26..32), Octal PSRAM (GPIO33..37),
 * and native USB-Serial/JTAG (GPIO19..20). All 5 user buttons sit on RTC-capable
 * GPIOs so any button can wake the SoC from light sleep (and BOOT from deep sleep).
 */

/* SPI E-Ink panel (3.97" GDEM0397T81 / SSD1677, 480x800 1bpp) */
#define BSP_EPD_SPI_HOST        SPI3_HOST
#define BSP_EPD_SPI_CLK_HZ      10000000
#define BSP_PIN_EPD_BUSY        GPIO_NUM_9
#define BSP_PIN_EPD_CS          GPIO_NUM_10
#define BSP_PIN_EPD_MOSI        GPIO_NUM_11
#define BSP_PIN_EPD_SCLK        GPIO_NUM_12
#define BSP_PIN_EPD_DC          GPIO_NUM_13
#define BSP_PIN_EPD_RST         GPIO_NUM_14

/* 1-bit SDMMC card slot */
#define BSP_PIN_SDMMC_CLK       GPIO_NUM_38
#define BSP_PIN_SDMMC_D0        GPIO_NUM_39
#define BSP_PIN_SDMMC_CMD       GPIO_NUM_40
#define BSP_PIN_SDMMC_DAT3      GPIO_NUM_41

/* 5 direct active-low GPIO buttons (internal pull-ups enabled) */
#define BSP_PIN_BTN_BOOT        GPIO_NUM_0
#define BSP_PIN_BTN_PAGE_PREV   GPIO_NUM_4
#define BSP_PIN_BTN_PAGE_NEXT   GPIO_NUM_5
#define BSP_PIN_BTN_BACK        GPIO_NUM_6
#define BSP_PIN_BTN_CONFIRM     GPIO_NUM_7
