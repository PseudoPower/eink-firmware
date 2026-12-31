#include <esp_log.h>
#include "bsp_profile.h"
#include "drivers/frontlight/ledc_pwm.h"

static const char *TAG = "BspFrontlight";

static uint8_t resolve_max_duty_pct(const bsp_ledc_frontlight_ctx_t *self) {
    const bsp_board_profile_t *profile = bsp_board_get_profile();
    if (profile != NULL && profile->hints.frontlight_max_duty_pct > 0u) {
        return profile->hints.frontlight_max_duty_pct <= 100u ? profile->hints.frontlight_max_duty_pct : 100u;
    }
    if (self != NULL && self->cfg.max_duty_pct_fallback > 0u) {
        return self->cfg.max_duty_pct_fallback <= 100u ? self->cfg.max_duty_pct_fallback : 100u;
    }
    return 100u;
}

bsp_err_t bsp_ledc_frontlight_set_config(bsp_ledc_frontlight_ctx_t *ctx,
                                         gpio_num_t cool_pin,
                                         gpio_num_t warm_pin,
                                         uint32_t freq_hz) {
    if (ctx == NULL || cool_pin == GPIO_NUM_NC || warm_pin == GPIO_NUM_NC || cool_pin == warm_pin || freq_hz == 0u) {
        return BSP_ERR_INVALID_ARG;
    }
    ctx->cfg.cool_pin = cool_pin;
    ctx->cfg.warm_pin = warm_pin;
    ctx->cfg.freq_hz = freq_hz;
    return BSP_OK;
}

static bsp_err_t ledc_fl_init(void *raw_ctx) {
    bsp_ledc_frontlight_ctx_t *self = (bsp_ledc_frontlight_ctx_t *)raw_ctx;
    if (self == NULL) {
        return BSP_ERR_INVALID_ARG;
    }
    if (self->initialized) {
        return BSP_OK;
    }
    if (self->cfg.cool_pin == GPIO_NUM_NC || self->cfg.warm_pin == GPIO_NUM_NC ||
        self->cfg.cool_pin == self->cfg.warm_pin || self->cfg.freq_hz == 0u) {
        ESP_LOGE(TAG, "invalid pins/freq cool=%d warm=%d freq=%u", (int)self->cfg.cool_pin,
                 (int)self->cfg.warm_pin, (unsigned)self->cfg.freq_hz);
        return BSP_ERR_INVALID_ARG;
    }

    const ledc_timer_config_t timer = {
        .speed_mode = self->cfg.speed_mode,
        .duty_resolution = self->cfg.duty_res,
        .timer_num = self->cfg.timer_num,
        .freq_hz = self->cfg.freq_hz,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    esp_err_t err = ledc_timer_config(&timer);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ledc_timer_config failed: %s", esp_err_to_name(err));
        return bsp_err_from_esp(err);
    }

    ledc_channel_config_t ch = {
        .gpio_num = self->cfg.cool_pin,
        .speed_mode = self->cfg.speed_mode,
        .channel = self->cfg.cool_channel,
        .intr_type = LEDC_INTR_DISABLE,
        .timer_sel = self->cfg.timer_num,
        .duty = 0,
        .hpoint = 0,
        .flags = {.output_invert = 0},
    };
    err = ledc_channel_config(&ch);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ledc cool channel failed: %s", esp_err_to_name(err));
        return bsp_err_from_esp(err);
    }

    ch.channel = self->cfg.warm_channel;
    ch.gpio_num = self->cfg.warm_pin;
    err = ledc_channel_config(&ch);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ledc warm channel failed: %s", esp_err_to_name(err));
        return bsp_err_from_esp(err);
    }

    self->initialized = true;
    return BSP_OK;
}

static bsp_err_t ledc_fl_deinit(void *raw_ctx) {
    bsp_ledc_frontlight_ctx_t *self = (bsp_ledc_frontlight_ctx_t *)raw_ctx;
    if (self == NULL) {
        return BSP_ERR_INVALID_ARG;
    }
    if (!self->initialized) {
        return BSP_OK;
    }
    (void)ledc_stop(self->cfg.speed_mode, self->cfg.cool_channel, 0);
    (void)ledc_stop(self->cfg.speed_mode, self->cfg.warm_channel, 0);
    if (self->cfg.cool_pin != GPIO_NUM_NC) {
        gpio_reset_pin(self->cfg.cool_pin);
    }
    if (self->cfg.warm_pin != GPIO_NUM_NC) {
        gpio_reset_pin(self->cfg.warm_pin);
    }
    self->initialized = false;
    return BSP_OK;
}

static bsp_err_t ledc_fl_set_output(void *raw_ctx, uint8_t brightness_pct, uint8_t warmth_pct) {
    bsp_ledc_frontlight_ctx_t *self = (bsp_ledc_frontlight_ctx_t *)raw_ctx;
    if (self == NULL) {
        return BSP_ERR_INVALID_ARG;
    }
    if (!self->initialized) {
        return BSP_ERR_INVALID_STATE;
    }
    if (brightness_pct > 100u) {
        brightness_pct = 100u;
    }
    if (warmth_pct > 100u) {
        warmth_pct = 100u;
    }

    const uint32_t duty_max = (1u << (unsigned)self->cfg.duty_res) - 1u;
    const uint32_t max_duty_pct = resolve_max_duty_pct(self);
    const uint32_t duty = (duty_max * (uint32_t)brightness_pct * max_duty_pct) / 10000u;

    const uint32_t cool_raw = 2u * (100u - (uint32_t)warmth_pct);
    const uint32_t warm_raw = 2u * (uint32_t)warmth_pct;
    const uint32_t cool_mix = cool_raw < 100u ? cool_raw : 100u;
    const uint32_t warm_mix = warm_raw < 100u ? warm_raw : 100u;

    const uint32_t cool_duty = (duty * cool_mix) / 100u;
    const uint32_t warm_duty = (duty * warm_mix) / 100u;

    esp_err_t err1 = ledc_set_duty(self->cfg.speed_mode, self->cfg.cool_channel, cool_duty);
    if (err1 == ESP_OK) {
        err1 = ledc_update_duty(self->cfg.speed_mode, self->cfg.cool_channel);
    }
    esp_err_t err2 = ledc_set_duty(self->cfg.speed_mode, self->cfg.warm_channel, warm_duty);
    if (err2 == ESP_OK) {
        err2 = ledc_update_duty(self->cfg.speed_mode, self->cfg.warm_channel);
    }
    return bsp_err_from_esp(err1 != ESP_OK ? err1 : err2);
}

static bsp_err_t ledc_fl_force_off(void *raw_ctx) {
    bsp_ledc_frontlight_ctx_t *self = (bsp_ledc_frontlight_ctx_t *)raw_ctx;
    if (self == NULL) {
        return BSP_ERR_INVALID_ARG;
    }
    if (!self->initialized) {
        if (self->cfg.cool_pin != GPIO_NUM_NC) {
            gpio_set_level(self->cfg.cool_pin, 0);
        }
        if (self->cfg.warm_pin != GPIO_NUM_NC) {
            gpio_set_level(self->cfg.warm_pin, 0);
        }
        return BSP_OK;
    }
    return ledc_fl_set_output(raw_ctx, 0u, 50u);
}

const bsp_frontlight_ops_t k_bsp_ledc_frontlight_ops = {
    .init       = ledc_fl_init,
    .deinit     = ledc_fl_deinit,
    .set_output = ledc_fl_set_output,
    .force_off  = ledc_fl_force_off,
};
