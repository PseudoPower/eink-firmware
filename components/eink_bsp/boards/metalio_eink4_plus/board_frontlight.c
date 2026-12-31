#include "bsp_frontlight.h"
#include "boards/metalio_eink4_plus/board_pins.h"
#include "drivers/frontlight/ledc_pwm.h"

static bsp_ledc_frontlight_ctx_t s_plus_fl_ctx = {
    .cfg = {
        .cool_pin              = BSP_PIN_FL_COOL,
        .warm_pin              = BSP_PIN_FL_WARM,
        .freq_hz               = BSP_FL_PWM_FREQ_HZ,
        .max_duty_pct_fallback = 10u,
        .speed_mode            = LEDC_LOW_SPEED_MODE,
        .timer_num             = LEDC_TIMER_0,
        .cool_channel          = LEDC_CHANNEL_0,
        .warm_channel          = LEDC_CHANNEL_1,
        .duty_res              = LEDC_TIMER_10_BIT,
    },
    .initialized = false,
};

static bsp_frontlight_t s_plus_fl = {
    .ops = &k_bsp_ledc_frontlight_ops,
    .ctx = &s_plus_fl_ctx,
};

bsp_frontlight_t *bsp_frontlight_get(void) {
    return &s_plus_fl;
}
