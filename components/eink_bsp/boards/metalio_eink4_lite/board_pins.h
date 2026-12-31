#pragma once

#include <driver/gpio.h>

/* Pure hardware pin constants for Metalio E-Ink4 Lite (ESP32-S3, 3.97" SPI EPD). */

#define BSP_PIN_BOOT_BTN              GPIO_NUM_0
#define BSP_PIN_POWER_BTN             GPIO_NUM_3
#define BSP_PIN_CHARGE_STAT           GPIO_NUM_10
#define BSP_PIN_POWER_OFF             GPIO_NUM_15
#define BSP_PIN_EPD_RST               GPIO_NUM_18
#define BSP_PIN_I2C_SDA               GPIO_NUM_41
#define BSP_PIN_I2C_SCL               GPIO_NUM_42
#define BSP_PIN_CHARGE_DONE           GPIO_NUM_44

#define BSP_CHARGE_USB_ABSENT_MAX_MV  400
