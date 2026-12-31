#include <driver/gpio.h>
#include <driver/i2c_master.h>
#include "bsp_input.h"
#include "boards/metalio_eink4_plus/board_pins.h"
#include "drivers/display/epdiy/panel/epd_board_adapter.h"
#include "drivers/touch/bsp_input_common.h"
#include "drivers/touch/ft6336u/touch_input.h"

static const bsp_cover_key_zone_t kPlusCoverKeys[] = {
    {BSP_KEY_COVER_HOME, BSP_TOUCH_VK_HOME_X, BSP_TOUCH_VK_Y, BSP_TOUCH_VK_TOL, BSP_TOUCH_VK_TOL},
    {BSP_KEY_COVER_PREV, BSP_TOUCH_VK_PREV_X, BSP_TOUCH_VK_Y, BSP_TOUCH_VK_TOL, BSP_TOUCH_VK_TOL},
    {BSP_KEY_COVER_NEXT, BSP_TOUCH_VK_NEXT_X, BSP_TOUCH_VK_Y, BSP_TOUCH_VK_TOL, BSP_TOUCH_VK_TOL},
};

static ft6336u_touch_cfg_t make_ft6336u_cfg(void) {
    ft6336u_touch_cfg_t cfg = {};
    cfg.i2c_port        = I2C_NUM_1;
    cfg.i2c_addr        = BSP_TOUCH_I2C_ADDR;
    cfg.int_gpio        = BSP_PIN_TOUCH_INT;
    cfg.panel_width     = BSP_EPD_WIDTH;
    cfg.panel_height    = BSP_EPD_HEIGHT;
    cfg.cover_keys      = kPlusCoverKeys;
    cfg.cover_key_count = sizeof(kPlusCoverKeys) / sizeof(kPlusCoverKeys[0]);
    return cfg;
}

extern "C" bool touch_input_init(void) {
    const ft6336u_touch_cfg_t cfg = make_ft6336u_cfg();
    return ft6336u_touch_init(&cfg);
}

static bool s_sleep_paused = false;

static bsp_err_t plus_input_init(void *ctx, bsp_input_event_cb_t cb, void *user_ctx) {
    (void)ctx;
    ft6336u_set_bsp_event_cb(cb, user_ctx);
    return touch_input_init() ? BSP_OK : BSP_ERR_IO;
}

static bsp_err_t plus_input_deinit(void *ctx) {
    (void)ctx;
    ft6336u_set_bsp_event_cb(nullptr, nullptr);
    ft6336u_touch_deinit();
    return BSP_OK;
}

static bool plus_input_is_key_pressed(void *ctx, bsp_key_t key) {
    (void)ctx;
    if (key == BSP_KEY_BOOT) {
        return gpio_get_level(BSP_PIN_BOOT_BTN) == 0;
    }
    int io = -1;
    switch (key) {
        case BSP_KEY_POWER:    io = BSP_EPD_IO_POWER; break;
        case BSP_KEY_VOL_UP:   io = BSP_EPD_IO_VOL_UP; break;
        case BSP_KEY_VOL_DOWN: io = BSP_EPD_IO_VOL_DOWN; break;
        default:               return false;
    }
    uint8_t port1 = 0xFFu;
    if (!epd_board_adapter_ioexp_read_port(1, &port1)) {
        return false;
    }
    return (port1 & (1u << (io & 7))) == 0u;
}

static bsp_err_t plus_input_set_sampling_paused(void *ctx, bool paused) {
    (void)ctx;
    touch_input_set_feed_paused(paused);
    return bsp_input_common_set_sampling_paused(paused);
}

static bsp_err_t plus_input_sleep(void *ctx) {
    (void)ctx;
    if (!s_sleep_paused) {
        touch_input_set_feed_paused(true);
        s_sleep_paused = true;
    }
    return BSP_OK;
}

static bsp_err_t plus_input_wake(void *ctx) {
    (void)ctx;
    if (s_sleep_paused) {
        touch_input_set_feed_paused(false);
        s_sleep_paused = false;
    }
    return BSP_OK;
}

static uint32_t plus_input_take_wake_key_mask(void *ctx) {
    (void)ctx;
    return bsp_input_common_take_wake_key_mask();
}

static bool plus_input_take_standby_press_us(void *ctx, bsp_key_t key, int64_t *out_held_us) {
    (void)ctx;
    return bsp_input_common_take_standby_press_us(key, out_held_us);
}

static const bsp_input_ops_t s_plus_input_ops = {
    .init                  = plus_input_init,
    .deinit                = plus_input_deinit,
    .is_key_pressed        = plus_input_is_key_pressed,
    .set_sampling_paused   = plus_input_set_sampling_paused,
    .sleep                 = plus_input_sleep,
    .wake                  = plus_input_wake,
    .take_wake_key_mask    = plus_input_take_wake_key_mask,
    .take_standby_press_us = plus_input_take_standby_press_us,
};

static bsp_input_t s_plus_input = {
    .ops = &s_plus_input_ops,
    .ctx = nullptr,
};

extern "C" bsp_input_t *bsp_input_get(void) {
    return &s_plus_input;
}
