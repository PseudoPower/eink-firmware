#pragma once

#include <driver/gpio.h>
#include <esp_err.h>
#include "bsp_power.h"
#include "drivers/power/bsp_power_common.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Initialize ADC charge-status + open-drain DONE GPIO sensing (idempotent). */
esp_err_t bsp_adc_charge_init(gpio_num_t stat_gpio, gpio_num_t done_gpio, int usb_absent_max_mv);

/** @brief Sample current charging state from DONE GPIO + ADC voltage divider. */
bsp_charge_state_t bsp_adc_charge_get_state(void);

const bsp_adc_charge_ops_t *bsp_adc_charge_get_driver_ops(gpio_num_t stat_gpio, gpio_num_t done_gpio,
                                                          int usb_absent_max_mv);

#ifdef __cplusplus
}
#endif
