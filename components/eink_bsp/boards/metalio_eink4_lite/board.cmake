# Pure-hardware board manifest for Metalio E-Ink4 Lite (ESP32-S3, 3.97" SPI EPD, UART GPIO)

set(BSP_BOARD_TARGET "esp32s3")
set(BSP_BOARD_DISPLAY_DRIVER "ssd1677")

set(BSP_BOARD_SRCS
    "boards/metalio_eink4_lite/board_profile.c"
    "boards/metalio_eink4_lite/board_power.cc"
    "boards/metalio_eink4_lite/board_display.cc"
    "boards/metalio_eink4_lite/board_input.cc"
    "boards/metalio_eink4_lite/board_storage.cc"
    "drivers/bus/bsp_bus_quiesce.c"
    "drivers/bus/power_i2c.c"
    "drivers/bus/peripheral_i2c_bus.c"
    "drivers/bus/i2c_device_adapters.c"
    "drivers/rtc/pcf8563/pcf8563.cc"
    "drivers/sensor/sc7a20h/sc7a20h.cc"
    "drivers/power/bsp_power_common.c"
    "drivers/power/adc_charge/adc_charge.cc"
    "drivers/display/ssd1677/esp_lcd_panel_ssd1677.c"
    "drivers/display/ssd1677/epd_panel.cc"
    "drivers/display/ssd1677/epd_gray_aa.cc"
    "drivers/display/ssd1677/ssd1677_bsp_display.cc"
    "drivers/touch/bsp_input_common.c"
    "drivers/touch/cst816s/touch_input.c"
    "drivers/storage/sdmmc_driver.cc"
)

set(BSP_BOARD_REQUIRES
    esp_adc
    esp_common
    esp_driver_gpio
    esp_driver_i2c
    esp_driver_sdmmc
    esp_driver_spi
    esp_driver_uart
    esp_hw_support
    esp_lcd
    esp_lcd_touch
    esp_lcd_touch_cst816s
    esp_mm
    esp_pm
    esp_rom
    esp_system
    esp_timer
    fatfs
    freertos
    hal
    log
    sdmmc
    soc
)

set(BSP_BOARD_LDFRAGMENTS "")
set(BSP_BOARD_SOC_HOOKS "")
