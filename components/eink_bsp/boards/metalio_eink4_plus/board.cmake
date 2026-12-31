# Pure-hardware board manifest for Metalio E-Ink4-Plus (ESP32-S31, 4.7" parallel EPD)

set(BSP_BOARD_TARGET "esp32s31")

set(BSP_BOARD_SRCS
    "boards/metalio_eink4_plus/board_profile.c"
    "boards/metalio_eink4_plus/board_power.cc"
    "drivers/bus/bsp_bus_quiesce.c"
    "drivers/bus/power_i2c.c"
    "drivers/bus/shared_i2c_bus.c"
    "drivers/io_expander/pca9555/pca9555.c"
    "drivers/rtc/pcf8563/pcf8563.cc"
    "drivers/sensor/sc7a20h/sc7a20h.cc"
    "drivers/power/bsp_power_common.c"
    "drivers/power/cx25601n/cx25601n.cc"
    "drivers/power/bq27220/bq27220_driver.cc"
    "drivers/power/cx2271/cx2271_driver.cc"
)

set(BSP_BOARD_REQUIRES
    esp_common
    esp_driver_gpio
    esp_driver_i2c
    esp_hw_support
    esp_pm
    esp_rom
    esp_system
    esp_timer
    freertos
    hal
    log
    soc
)

set(BSP_BOARD_LDFRAGMENTS
    "drivers/bus/i2c_critical.lf"
)

set(BSP_BOARD_SOC_HOOKS
    "soc/esp32s31/s31_sleep_sdk.cmake"
)
