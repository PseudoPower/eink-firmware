# Pure-hardware board manifest for Metalio E-Ink4 Lite (ESP32-S3, 3.97" SPI EPD, UART GPIO)

set(BSP_BOARD_TARGET "esp32s3")

set(BSP_BOARD_SRCS
    "boards/metalio_eink4_lite/board_profile.c"
)

set(BSP_BOARD_REQUIRES
    esp_common
    esp_hw_support
    esp_timer
    log
)

set(BSP_BOARD_LDFRAGMENTS "")
set(BSP_BOARD_SOC_HOOKS "")
