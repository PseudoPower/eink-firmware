#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <driver/gpio.h>
#include <driver/ledc.h>
#include "bsp_frontlight.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    gpio_num_t       cool_pin;
    gpio_num_t       warm_pin;
    uint32_t         freq_hz;
    uint8_t          max_duty_pct_fallback; /* used only if profile hint is 0 */
    ledc_mode_t      speed_mode;
    ledc_timer_t     timer_num;
    ledc_channel_t   cool_channel;
    ledc_channel_t   warm_channel;
    ledc_timer_bit_t duty_res;
} bsp_ledc_frontlight_cfg_t;

typedef struct {
    bsp_ledc_frontlight_cfg_t cfg;
    bool                      initialized;
} bsp_ledc_frontlight_ctx_t;

extern const bsp_frontlight_ops_t k_bsp_ledc_frontlight_ops;

/**
 * @brief Optionally adjust PWM pins/frequency before init() (e.g. factory test or custom config).
 */
bsp_err_t bsp_ledc_frontlight_set_config(bsp_ledc_frontlight_ctx_t *ctx,
                                         gpio_num_t cool_pin,
                                         gpio_num_t warm_pin,
                                         uint32_t freq_hz);

#ifdef __cplusplus
}
#endif
