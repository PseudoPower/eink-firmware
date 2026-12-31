#include <stddef.h>
#include <string.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/portmacro.h>
#include "drivers/touch/bsp_input_common.h"

typedef struct {
    int64_t down_us;
    int64_t up_us;
} bsp_standby_press_t;

static portMUX_TYPE s_input_mux = portMUX_INITIALIZER_UNLOCKED;
static uint32_t s_pause_depth = 0u;
static bsp_input_pause_cb_t s_pause_cb = NULL;
static void *s_pause_cb_ctx = NULL;
static uint32_t s_wake_key_mask = 0u;
static bsp_standby_press_t s_standby_presses[BSP_KEY_MAX];
static bsp_input_board_hooks_t s_board_hooks;
static bool s_has_board_hooks = false;

bool bsp_input_hit_cover_key(const bsp_cover_key_zone_t *zones,
                             size_t count,
                             int raw_x,
                             int raw_y,
                             bsp_key_t *out_key) {
    if (zones == NULL || count == 0u) {
        return false;
    }
    for (size_t i = 0u; i < count; ++i) {
        const int dx = raw_x - (int)zones[i].x;
        const int dy = raw_y - (int)zones[i].y;
        if (dx >= -(int)zones[i].tol_x && dx <= (int)zones[i].tol_x &&
            dy >= -(int)zones[i].tol_y && dy <= (int)zones[i].tol_y) {
            if (out_key != NULL) {
                *out_key = zones[i].key;
            }
            return true;
        }
    }
    return false;
}

void bsp_input_common_set_pause_cb(bsp_input_pause_cb_t cb, void *user_ctx) {
    portENTER_CRITICAL(&s_input_mux);
    s_pause_cb = cb;
    s_pause_cb_ctx = user_ctx;
    portEXIT_CRITICAL(&s_input_mux);
}

bsp_err_t bsp_input_common_set_sampling_paused(bool paused) {
    bsp_input_pause_cb_t cb = NULL;
    void *cb_ctx = NULL;
    bool notify = false;

    portENTER_CRITICAL(&s_input_mux);
    if (paused) {
        if (s_pause_depth < 1000u) {
            ++s_pause_depth;
        }
        notify = (s_pause_depth == 1u);
    } else if (s_pause_depth > 0u) {
        --s_pause_depth;
        notify = (s_pause_depth == 0u);
    }
    cb = s_pause_cb;
    cb_ctx = s_pause_cb_ctx;
    portEXIT_CRITICAL(&s_input_mux);

    if (notify && cb != NULL) {
        cb(paused, cb_ctx);
    }
    return BSP_OK;
}

bool bsp_input_common_is_sampling_paused(void) {
    portENTER_CRITICAL(&s_input_mux);
    const bool paused = (s_pause_depth != 0u);
    portEXIT_CRITICAL(&s_input_mux);
    return paused;
}

void bsp_input_common_record_wake_key_mask(uint32_t mask) {
    portENTER_CRITICAL(&s_input_mux);
    s_wake_key_mask = mask;
    portEXIT_CRITICAL(&s_input_mux);
}

uint32_t bsp_input_common_take_wake_key_mask(void) {
    portENTER_CRITICAL(&s_input_mux);
    const uint32_t mask = s_wake_key_mask;
    s_wake_key_mask = 0u;
    portEXIT_CRITICAL(&s_input_mux);
    return mask;
}

void bsp_input_common_clear_standby_presses(void) {
    portENTER_CRITICAL(&s_input_mux);
    memset(s_standby_presses, 0, sizeof(s_standby_presses));
    portEXIT_CRITICAL(&s_input_mux);
}

void bsp_input_common_record_standby_edge(bsp_key_t key, bool pressed, int64_t timestamp_us) {
    if ((unsigned)key >= (unsigned)BSP_KEY_MAX) {
        return;
    }
    const int64_t now = timestamp_us != 0 ? timestamp_us : esp_timer_get_time();
    portENTER_CRITICAL(&s_input_mux);
    bsp_standby_press_t *slot = &s_standby_presses[key];
    if (pressed) {
        slot->down_us = now;
        slot->up_us = 0;
    } else if (slot->down_us != 0 && slot->up_us == 0) {
        slot->up_us = now;
    }
    portEXIT_CRITICAL(&s_input_mux);
}

bool bsp_input_common_has_standby_press(void) {
    bool pending = false;
    portENTER_CRITICAL(&s_input_mux);
    for (size_t i = 0u; i < (size_t)BSP_KEY_MAX; ++i) {
        if (s_standby_presses[i].down_us != 0) {
            pending = true;
            break;
        }
    }
    portEXIT_CRITICAL(&s_input_mux);
    return pending;
}

bool bsp_input_common_take_standby_press_us(bsp_key_t key, int64_t *out_held_us) {
    if ((unsigned)key >= (unsigned)BSP_KEY_MAX || out_held_us == NULL) {
        return false;
    }
    portENTER_CRITICAL(&s_input_mux);
    const bsp_standby_press_t slot = s_standby_presses[key];
    s_standby_presses[key].down_us = 0;
    s_standby_presses[key].up_us = 0;
    portEXIT_CRITICAL(&s_input_mux);

    if (slot.down_us == 0) {
        return false;
    }
    const int64_t end_us = slot.up_us != 0 ? slot.up_us : esp_timer_get_time();
    *out_held_us = end_us >= slot.down_us ? (end_us - slot.down_us) : 0;
    return true;
}

void bsp_input_common_register_board_hooks(const bsp_input_board_hooks_t *hooks) {
    portENTER_CRITICAL(&s_input_mux);
    if (hooks != NULL) {
        s_board_hooks = *hooks;
        s_has_board_hooks = true;
    } else {
        memset(&s_board_hooks, 0, sizeof(s_board_hooks));
        s_has_board_hooks = false;
    }
    portEXIT_CRITICAL(&s_input_mux);
}

const bsp_input_board_hooks_t *bsp_input_common_get_board_hooks(void) {
    return s_has_board_hooks ? &s_board_hooks : NULL;
}
