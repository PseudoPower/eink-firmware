#include <driver/gpio.h>
#include <esp_check.h>
#include <esp_lcd_panel_io.h>
#include <esp_lcd_touch_cst816s.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include "drivers/touch/cst816s/touch_input.h"
#include "drivers/bus/i2c_device_adapters.h"

static const char *TAG = "TouchInput";

esp_err_t touch_input_hw_reset_power_on(touch_reset_fn_t set_reset) {
    ESP_RETURN_ON_FALSE(set_reset != NULL, ESP_ERR_INVALID_ARG, TAG, "reset callback missing");
    ESP_RETURN_ON_ERROR(set_reset(0), TAG, "RST L");
    vTaskDelay(pdMS_TO_TICKS(10));  // Tpr >= 5ms
    ESP_RETURN_ON_ERROR(set_reset(1), TAG, "RST H");
    vTaskDelay(pdMS_TO_TICKS(120));  // Tron >= 100ms
    return ESP_OK;
}

esp_err_t touch_input_hw_reset_pulse(touch_reset_fn_t set_reset) {
    ESP_RETURN_ON_FALSE(set_reset != NULL, ESP_ERR_INVALID_ARG, TAG, "reset callback missing");

    ESP_RETURN_ON_ERROR(set_reset(1), TAG, "RST H");
    vTaskDelay(pdMS_TO_TICKS(2 + portTICK_PERIOD_MS - 1));
    ESP_RETURN_ON_ERROR(set_reset(0), TAG, "RST L");
    vTaskDelay(pdMS_TO_TICKS(50));
    ESP_RETURN_ON_ERROR(set_reset(1), TAG, "RST H");
    vTaskDelay(pdMS_TO_TICKS(120));  // Tron
    ESP_LOGI(TAG, "TP_RST pulse done");
    return ESP_OK;
}

esp_err_t cst816s_touch_init(i2c_master_bus_handle_t i2c_bus,
                             const cst816s_touch_cfg_t *cfg,
                             esp_lcd_touch_handle_t *out_touch) {
    ESP_RETURN_ON_FALSE(i2c_bus != NULL && cfg != NULL && out_touch != NULL, ESP_ERR_INVALID_ARG, TAG, "bad arg");
    *out_touch = NULL;

    esp_err_t probe = I2cDeviceAdapters_Probe(ESP_LCD_TOUCH_IO_I2C_CST816S_ADDRESS, 200);
    if (probe != ESP_OK) {
        ESP_LOGW(TAG, "CST816S not found on I2C (0x%02X): %s", ESP_LCD_TOUCH_IO_I2C_CST816S_ADDRESS,
                 esp_err_to_name(probe));
        return probe;
    }

    esp_lcd_panel_io_handle_t tp_io = NULL;
    esp_err_t ret = I2cDeviceAdapters_NewTouch(ESP_LCD_TOUCH_IO_I2C_CST816S_ADDRESS, &tp_io);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "touch panel_io create failed: %s", esp_err_to_name(ret));
        return ret;
    }

    // CST816S 原生竖屏坐标（如 480x800），勿 swap_xy
    const esp_lcd_touch_config_t tp_cfg = {
        .x_max = cfg->x_max,
        .y_max = cfg->y_max,
        .rst_gpio_num = GPIO_NUM_NC,
        .int_gpio_num = cfg->int_gpio,
        .levels =
            {
                .reset = 0,
                .interrupt = 0,
            },
        .flags =
            {
                .swap_xy = 0,
                .mirror_x = 0,
                .mirror_y = 0,
            },
    };

    esp_lcd_touch_handle_t touch = NULL;
    ret = esp_lcd_touch_new_i2c_cst816s(tp_io, &tp_cfg, &touch);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "CST816S init failed: %s", esp_err_to_name(ret));
        esp_lcd_panel_io_del(tp_io);
        return ret;
    }

    if (cfg->int_gpio != GPIO_NUM_NC) {
        esp_err_t pull = gpio_set_pull_mode(cfg->int_gpio, GPIO_PULLUP_ONLY);
        if (pull != ESP_OK) {
            ESP_LOGW(TAG, "touch INT pull-up failed: %s", esp_err_to_name(pull));
        }
    }

    ESP_LOGI(TAG, "CST816S ready (SDA=%d SCL=%d INT=%d) native %ux%u IRQ", (int)cfg->sda_gpio, (int)cfg->scl_gpio,
             (int)cfg->int_gpio, (unsigned)cfg->x_max, (unsigned)cfg->y_max);
    *out_touch = touch;
    return ESP_OK;
}

esp_err_t touch_input_enter_sleep(esp_lcd_touch_handle_t touch) {
    if (touch == NULL || touch->io == NULL) {
        ESP_LOGW(TAG, "enter_sleep: no touch");
        return ESP_ERR_INVALID_STATE;
    }
    const uint8_t sleep_cmd = 0x03;
    esp_err_t err = esp_lcd_panel_io_tx_param(touch->io, 0xA5, &sleep_cmd, 1);
    ESP_LOGD(TAG, "touch sleep A5=03: %s", esp_err_to_name(err));
    return err;
}

esp_err_t touch_input_wake_by_reset(touch_reset_fn_t set_reset, touch_input_after_wake_cb_t after_wake_cb) {
    ESP_RETURN_ON_FALSE(set_reset != NULL, ESP_ERR_INVALID_ARG, TAG, "reset callback missing");

    esp_err_t err = touch_input_hw_reset_pulse(set_reset);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "touch wake RST failed: %s", esp_err_to_name(err));
        return err;
    }
    ESP_LOGD(TAG, "touch wake RST done");
    if (after_wake_cb != NULL) {
        after_wake_cb();
    }
    return ESP_OK;
}

void cst816s_dispatch_bsp_sample(cst816s_bsp_dispatch_state_t *state,
                                 const bsp_cover_key_zone_t *cover_keys,
                                 size_t cover_key_count,
                                 uint16_t panel_width,
                                 uint16_t panel_height,
                                 bool pressed,
                                 int raw_x,
                                 int raw_y,
                                 bsp_input_event_cb_t cb,
                                 void *user_ctx) {
    if (state == NULL || cb == NULL) {
        return;
    }
    const int64_t now = esp_timer_get_time();

    if (!pressed) {
        if (state->cover_active) {
            bsp_input_event_t ev = {
                .type = BSP_INPUT_EVENT_KEY,
                .timestamp_us = now,
                .u.key = {.key = state->cover_key, .pressed = false},
            };
            state->cover_active = false;
            cb(&ev, user_ctx);
        }
        if (state->touch_active) {
            bsp_input_event_t ev = {
                .type = BSP_INPUT_EVENT_TOUCH,
                .timestamp_us = now,
                .u.touch = {.contact_id = 0u, .pressed = false, .x = state->last_x, .y = state->last_y},
            };
            state->touch_active = false;
            cb(&ev, user_ctx);
        }
        return;
    }

    bsp_key_t hit_key = BSP_KEY_MAX;
    if (bsp_input_hit_cover_key(cover_keys, cover_key_count, raw_x, raw_y, &hit_key)) {
        /* 盖板虚拟键按下：若此前有屏内触点，先补抬起，绝不把越界坐标透成 TOUCH */
        if (state->touch_active) {
            bsp_input_event_t up = {
                .type = BSP_INPUT_EVENT_TOUCH,
                .timestamp_us = now,
                .u.touch = {.contact_id = 0u, .pressed = false, .x = state->last_x, .y = state->last_y},
            };
            state->touch_active = false;
            cb(&up, user_ctx);
        }
        if (state->cover_active && state->cover_key != hit_key) {
            bsp_input_event_t old_up = {
                .type = BSP_INPUT_EVENT_KEY,
                .timestamp_us = now,
                .u.key = {.key = state->cover_key, .pressed = false},
            };
            state->cover_active = false;
            cb(&old_up, user_ctx);
        }
        if (!state->cover_active) {
            state->cover_active = true;
            state->cover_key = hit_key;
            bsp_input_event_t down = {
                .type = BSP_INPUT_EVENT_KEY,
                .timestamp_us = now,
                .u.key = {.key = hit_key, .pressed = true},
            };
            cb(&down, user_ctx);
        }
        return;
    }

    /* 越界非盖板区坐标不得作为 BSP_INPUT_EVENT_TOUCH 透出 */
    if (raw_x < 0 || raw_x >= (int)panel_width || raw_y < 0 || raw_y >= (int)panel_height) {
        if (state->cover_active) {
            bsp_input_event_t key_up = {
                .type = BSP_INPUT_EVENT_KEY,
                .timestamp_us = now,
                .u.key = {.key = state->cover_key, .pressed = false},
            };
            state->cover_active = false;
            cb(&key_up, user_ctx);
        }
        return;
    }

    if (state->cover_active) {
        bsp_input_event_t key_up = {
            .type = BSP_INPUT_EVENT_KEY,
            .timestamp_us = now,
            .u.key = {.key = state->cover_key, .pressed = false},
        };
        state->cover_active = false;
        cb(&key_up, user_ctx);
    }

    state->touch_active = true;
    state->last_x = (int16_t)raw_x;
    state->last_y = (int16_t)raw_y;
    bsp_input_event_t ev = {
        .type = BSP_INPUT_EVENT_TOUCH,
        .timestamp_us = now,
        .u.touch = {.contact_id = 0u, .pressed = true, .x = state->last_x, .y = state->last_y},
    };
    cb(&ev, user_ctx);
}
