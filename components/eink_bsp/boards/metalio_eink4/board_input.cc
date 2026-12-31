#include <driver/gpio.h>
#include <driver/i2c_master.h>
#include <esp_lcd_touch.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include "bsp_input.h"
#include "boards/metalio_eink4/board_pins.h"
#include "drivers/bus/bsp_bus_quiesce.h"
#include "drivers/io_expander/tca95xx/tca95xx_driver.h"
#include "drivers/touch/bsp_input_common.h"
#include "drivers/touch/cst816s/touch_input.h"

static const bsp_cover_key_zone_t kEink4CoverKeys[] = {
    {BSP_KEY_COVER_HOME, BSP_TOUCH_VK_HOME_X, BSP_TOUCH_VK_HOME_Y, 0, 0},
    {BSP_KEY_COVER_NEXT, BSP_TOUCH_VK_NEXT_X, BSP_TOUCH_VK_NEXT_Y, 0, 0},
    {BSP_KEY_COVER_PREV, BSP_TOUCH_VK_PREV_X, BSP_TOUCH_VK_PREV_Y, 0, 0},
};

static esp_lcd_touch_handle_t s_touch = nullptr;
static bsp_input_event_cb_t s_bsp_cb = nullptr;
static void *s_bsp_cb_ctx = nullptr;
static TaskHandle_t s_poll_task = nullptr;
static volatile bool s_poll_run = false;
static bool s_quiesce_registered = false;

static void eink4_flash_quiesce_hook(bool enter, void *user_ctx) {
    (void)user_ctx;
    (void)bsp_input_common_set_sampling_paused(enter);
}

static esp_err_t eink4_set_touch_reset(int level) {
    if (!Tca95xx_IsReady()) {
        return ESP_ERR_INVALID_STATE;
    }
    return Tca95xx_SetPinLevel(BSP_TCA_PIN_TOUCH_RST, level != 0);
}

static void eink4_after_touch_wake(void) {
    const bsp_input_board_hooks_t *hooks = bsp_input_common_get_board_hooks();
    if (hooks != nullptr && hooks->after_touch_wake != nullptr) {
        hooks->after_touch_wake(hooks->ctx);
    }
}

extern "C" esp_err_t touch_input_init(i2c_master_bus_handle_t i2c_bus, esp_lcd_touch_handle_t *out_touch) {
    const cst816s_touch_cfg_t cfg = {
        .x_max    = BSP_TOUCH_WIDTH,
        .y_max    = BSP_TOUCH_HEIGHT,
        .int_gpio = BSP_PIN_TOUCH_INT,
        .sda_gpio = BSP_PIN_I2C_SDA,
        .scl_gpio = BSP_PIN_I2C_SCL,
    };
    const esp_err_t err = cst816s_touch_init(i2c_bus, &cfg, out_touch);
    if (err == ESP_OK && out_touch != nullptr) {
        s_touch = *out_touch;
    }
    if (!s_quiesce_registered && bsp_bus_register_quiesce_hook(eink4_flash_quiesce_hook, nullptr) == BSP_OK) {
        s_quiesce_registered = true;
    }
    return err;
}

static void eink4_poll_task(void *arg) {
    (void)arg;
    cst816s_bsp_dispatch_state_t disp_state = {};
    esp_lcd_touch_point_data_t pts[1] = {};
    while (s_poll_run) {
        if (s_touch != nullptr && s_bsp_cb != nullptr && !bsp_input_common_is_sampling_paused()) {
            uint8_t count = 0u;
            if (esp_lcd_touch_read_data(s_touch) == ESP_OK) {
                if (esp_lcd_touch_get_data(s_touch, pts, &count, 1u) != ESP_OK) {
                    count = 0u;
                }
            }
            cst816s_dispatch_bsp_sample(&disp_state,
                                        kEink4CoverKeys,
                                        sizeof(kEink4CoverKeys) / sizeof(kEink4CoverKeys[0]),
                                        BSP_TOUCH_WIDTH,
                                        BSP_TOUCH_HEIGHT,
                                        count > 0u,
                                        count > 0u ? static_cast<int>(pts[0].x) : 0,
                                        count > 0u ? static_cast<int>(pts[0].y) : 0,
                                        s_bsp_cb,
                                        s_bsp_cb_ctx);
        }
        vTaskDelay(pdMS_TO_TICKS(15));
    }
    s_poll_task = nullptr;
    vTaskDelete(nullptr);
}

static bsp_err_t eink4_input_init(void *ctx, bsp_input_event_cb_t cb, void *user_ctx) {
    (void)ctx;
    s_bsp_cb = cb;
    s_bsp_cb_ctx = user_ctx;
    if (!s_quiesce_registered && bsp_bus_register_quiesce_hook(eink4_flash_quiesce_hook, nullptr) == BSP_OK) {
        s_quiesce_registered = true;
    }
    if (cb != nullptr && s_poll_task == nullptr) {
        s_poll_run = true;
        if (xTaskCreate(eink4_poll_task, "bsp_input_397", 3072, nullptr, 5, &s_poll_task) != pdPASS) {
            s_poll_run = false;
            return BSP_ERR_NO_MEM;
        }
    }
    return BSP_OK;
}

static bsp_err_t eink4_input_deinit(void *ctx) {
    (void)ctx;
    if (s_poll_task != nullptr) {
        s_poll_run = false;
        for (int i = 0; i < 50 && s_poll_task != nullptr; ++i) {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }
    if (s_quiesce_registered) {
        bsp_bus_unregister_quiesce_hook(eink4_flash_quiesce_hook, nullptr);
        s_quiesce_registered = false;
    }
    s_bsp_cb = nullptr;
    s_bsp_cb_ctx = nullptr;
    return BSP_OK;
}

static bool eink4_input_is_key_pressed(void *ctx, bsp_key_t key) {
    (void)ctx;
    if (key == BSP_KEY_BOOT) {
        return gpio_get_level(BSP_PIN_BOOT_BTN) == 0;
    }
    if (key == BSP_KEY_POWER) {
        return gpio_get_level(BSP_PIN_POWER_BTN) == 0;
    }
    if (key == BSP_KEY_VOL_UP || key == BSP_KEY_VOL_DOWN) {
        const bsp_input_board_hooks_t *hooks = bsp_input_common_get_board_hooks();
        if (hooks != nullptr && hooks->is_key_pressed != nullptr) {
            return hooks->is_key_pressed(key, hooks->ctx);
        }
        uint8_t level = 1u;
        const int pin = (key == BSP_KEY_VOL_UP) ? BSP_TCA_PIN_VOLUME_UP : BSP_TCA_PIN_VOLUME_DOWN;
        return Tca95xx_IsReady() && Tca95xx_GetPinLevelCached(pin, &level) == ESP_OK && level == 0u;
    }
    return false;
}

static bsp_err_t eink4_input_set_sampling_paused(void *ctx, bool paused) {
    (void)ctx;
    return bsp_input_common_set_sampling_paused(paused);
}

static bsp_err_t eink4_input_sleep(void *ctx) {
    (void)ctx;
    const bsp_input_board_hooks_t *hooks = bsp_input_common_get_board_hooks();
    if (hooks != nullptr && hooks->touch_sleep != nullptr) {
        return hooks->touch_sleep(hooks->ctx);
    }
    if (s_touch == nullptr) {
        return BSP_OK;
    }
    return bsp_err_from_esp(touch_input_enter_sleep(s_touch));
}

static bsp_err_t eink4_input_wake(void *ctx) {
    (void)ctx;
    const bsp_input_board_hooks_t *hooks = bsp_input_common_get_board_hooks();
    if (hooks != nullptr && hooks->touch_wake != nullptr) {
        return hooks->touch_wake(hooks->ctx);
    }
    if (!Tca95xx_IsReady()) {
        return BSP_ERR_INVALID_STATE;
    }
    return bsp_err_from_esp(touch_input_wake_by_reset(eink4_set_touch_reset, eink4_after_touch_wake));
}

static uint32_t eink4_input_take_wake_key_mask(void *ctx) {
    (void)ctx;
    return bsp_input_common_take_wake_key_mask();
}

static bool eink4_input_take_standby_press_us(void *ctx, bsp_key_t key, int64_t *out_held_us) {
    (void)ctx;
    return bsp_input_common_take_standby_press_us(key, out_held_us);
}

static const bsp_input_ops_t s_eink4_input_ops = {
    .init                  = eink4_input_init,
    .deinit                = eink4_input_deinit,
    .is_key_pressed        = eink4_input_is_key_pressed,
    .set_sampling_paused   = eink4_input_set_sampling_paused,
    .sleep                 = eink4_input_sleep,
    .wake                  = eink4_input_wake,
    .take_wake_key_mask    = eink4_input_take_wake_key_mask,
    .take_standby_press_us = eink4_input_take_standby_press_us,
};

static bsp_input_t s_eink4_input = {
    .ops = &s_eink4_input_ops,
    .ctx = nullptr,
};

extern "C" bsp_input_t *bsp_input_get(void) {
    return &s_eink4_input;
}
