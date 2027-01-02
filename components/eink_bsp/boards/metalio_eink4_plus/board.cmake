# Pure-hardware board manifest for Metalio E-Ink4-Plus (ESP32-S31, 4.7" parallel EPD)

set(BSP_BOARD_TARGET "esp32s31")
set(BSP_BOARD_DISPLAY_DRIVER "epdiy")

set(BSP_BOARD_SRCS
    "boards/metalio_eink4_plus/board_profile.c"
    "boards/metalio_eink4_plus/board_audio.c"
    "boards/metalio_eink4_plus/board_power.cc"
    "boards/metalio_eink4_plus/board_display.cc"
    "boards/metalio_eink4_plus/board_input.cc"
    "boards/metalio_eink4_plus/board_frontlight.c"
    "boards/metalio_eink4_plus/board_storage.cc"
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
    "drivers/display/epdiy/builtin_waveforms.c"
    "drivers/display/epdiy/displays.c"
    "drivers/display/epdiy/epd_panel.c"
    "drivers/display/epdiy/epdiy.c"
    "drivers/display/epdiy/epdiy_riscv_ve_stub.c"
    "drivers/display/epdiy/font.c"
    "drivers/display/epdiy/highlevel.c"
    "drivers/display/epdiy/render.c"
    "drivers/display/epdiy/output_common/line_queue.c"
    "drivers/display/epdiy/output_common/lut.c"
    "drivers/display/epdiy/output_common/render_context.c"
    "drivers/display/epdiy/output_common/render_method.c"
    "drivers/display/epdiy/output_lcd/lcd_driver.c"
    "drivers/display/epdiy/output_lcd/render_lcd.c"
    "drivers/display/epdiy/panel/board_specific.c"
    "drivers/display/epdiy/panel/epd_board.c"
    "drivers/display/epdiy/panel/epd_board_common.c"
    "drivers/display/epdiy/panel/epd_board_adapter.c"
    "drivers/display/epdiy/tps65185/tps65185.c"
    "drivers/display/epdiy/sy7636a/sy7636a.c"
    "drivers/display/epdiy/waveforms/my_waveform.c"
    "drivers/display/epdiy/waveforms/my_waveform_trim.c"
    "drivers/touch/bsp_input_common.c"
    "drivers/touch/ft6336u/touch_input.c"
    "drivers/frontlight/ledc_pwm.c"
    "drivers/storage/sdmmc_driver.cc"
)

set(BSP_BOARD_REQUIRES
    esp_adc
    esp_common
    esp_driver_dma
    esp_driver_gpio
    esp_driver_i2c
    esp_driver_i2s
    esp_driver_ledc
    esp_driver_rmt
    esp_driver_sdmmc
    esp_hal_i2s
    esp_hal_lcd
    esp_hal_rmt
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

set(BSP_BOARD_LDFRAGMENTS
    "drivers/bus/i2c_critical.lf"
)

set(BSP_BOARD_SOC_HOOKS
    "soc/esp32s31/s31_sleep_sdk.cmake"
)
