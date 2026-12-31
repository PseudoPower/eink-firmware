# Pure-hardware board manifest for Generic ESP32-S3 SPI E-Ink validation board.
# Zero I2C bus, zero IO expander, zero charger IC, zero fuel gauge, zero RTC,
# zero IMU, zero touch controller, zero frontlight, zero EPDiy.

set(BSP_BOARD_TARGET "esp32s3")
set(BSP_BOARD_DISPLAY_DRIVER "ssd1677")

set(BSP_BOARD_SRCS
    "boards/generic_s3_spi_epd/board_profile.c"
    "boards/generic_s3_spi_epd/board_display.cc"
    "boards/generic_s3_spi_epd/board_input.cc"
    "boards/generic_s3_spi_epd/board_power.cc"
    "boards/generic_s3_spi_epd/board_storage.cc"
    "drivers/bus/bsp_bus_quiesce.c"
    "drivers/power/bsp_power_common.c"
    "drivers/display/ssd1677/esp_lcd_panel_ssd1677.c"
    "drivers/display/ssd1677/epd_panel.cc"
    "drivers/display/ssd1677/epd_gray_aa.cc"
    "drivers/display/ssd1677/ssd1677_bsp_display.cc"
    "drivers/touch/bsp_input_common.c"
    "drivers/storage/sdmmc_driver.cc"
)

set(BSP_BOARD_REQUIRES
    esp_common
    esp_driver_gpio
    esp_driver_sdmmc
    esp_driver_spi
    esp_hw_support
    esp_lcd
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
