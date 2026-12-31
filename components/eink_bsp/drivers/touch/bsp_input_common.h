#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "bsp_input.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bsp_key_t key;
    int16_t   x;
    int16_t   y;
    int16_t   tol_x;
    int16_t   tol_y;
} bsp_cover_key_zone_t;

typedef void (*bsp_input_pause_cb_t)(bool paused, void *user_ctx);

/**
 * @brief Match a raw touch coordinate against off-screen cover virtual keys.
 * @return true if hit (writes *out_key), false otherwise.
 */
bool bsp_input_hit_cover_key(const bsp_cover_key_zone_t *zones,
                             size_t count,
                             int raw_x,
                             int raw_y,
                             bsp_key_t *out_key);

/**
 * @brief Register an optional callback notified whenever refcounted pause state changes
 *        between 0 and >0 (or on every nested change if driver manages its own depth).
 */
void bsp_input_common_set_pause_cb(bsp_input_pause_cb_t cb, void *user_ctx);

/** @brief Nested refcounted sampling pause shared across BSP input & Flash quiesce. */
bsp_err_t bsp_input_common_set_sampling_paused(bool paused);
bool bsp_input_common_is_sampling_paused(void);

/** @brief Latch / take wake key mask in bsp_key_t bit order (1u << BSP_KEY_*). */
void bsp_input_common_record_wake_key_mask(uint32_t mask);
uint32_t bsp_input_common_take_wake_key_mask(void);

/** @brief Record / query / take standby physical key press durations (microseconds). */
void bsp_input_common_clear_standby_presses(void);
void bsp_input_common_record_standby_edge(bsp_key_t key, bool pressed, int64_t timestamp_us);
bool bsp_input_common_has_standby_press(void);
bool bsp_input_common_take_standby_press_us(bsp_key_t key, int64_t *out_held_us);

/**
 * @brief Optional downward hooks for boards whose keys/touch-wake live on an external
 *        transport (e.g. Lite Bluetooth UART GPIO expander).
 */
typedef struct {
    bool      (*is_key_pressed)(bsp_key_t key, void *ctx);
    bsp_err_t (*touch_sleep)(void *ctx);
    bsp_err_t (*touch_wake)(void *ctx);
    void      (*after_touch_wake)(void *ctx);
    void      *ctx;
} bsp_input_board_hooks_t;

void bsp_input_common_register_board_hooks(const bsp_input_board_hooks_t *hooks);
const bsp_input_board_hooks_t *bsp_input_common_get_board_hooks(void);

#ifdef __cplusplus
}
#endif
