#pragma once

#include <driver/gpio.h>

/* Pure hardware pin constants for Metalio E-Ink4 (ESP32-S3, 3.97" SPI EPD, TCA9555). */

#define BSP_PIN_BOOT_BTN              GPIO_NUM_0
#define BSP_PIN_IOEXP_INT             GPIO_NUM_2
#define BSP_PIN_POWER_BTN             GPIO_NUM_3
#define BSP_PIN_EPD_RST               GPIO_NUM_18
#define BSP_PIN_I2C_SDA               GPIO_NUM_41
#define BSP_PIN_I2C_SCL               GPIO_NUM_42

#define BSP_TCA9555_I2C_ADDR          0x20
#define BSP_TCA_PIN_SCREEN_SOCKET_PWR 5
#define BSP_TCA_PIN_MAIN_PWR          6
#define BSP_TCA_PIN_VOLUME_DOWN       7
#define BSP_TCA_PIN_VOLUME_UP         8
#define BSP_TCA_PIN_TOUCH_RST         9
#define BSP_TCA_PIN_PWR_KEY_PULSE     11
