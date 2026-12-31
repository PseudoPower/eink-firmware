# Pure-hardware board manifest for Metalio E-Ink4-Plus (ESP32-S31, 4.7" parallel EPD)

set(BSP_BOARD_TARGET "esp32s31")

set(BSP_BOARD_SRCS
    "boards/metalio_eink4_plus/board_profile.c"
)

set(BSP_BOARD_REQUIRES
    esp_common
    esp_hw_support
    esp_timer
    log
)

set(BSP_BOARD_LDFRAGMENTS "")
set(BSP_BOARD_SOC_HOOKS "")
