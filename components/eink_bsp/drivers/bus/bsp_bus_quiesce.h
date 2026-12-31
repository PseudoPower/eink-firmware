#pragma once

#include <stdbool.h>
#include <esp_err.h>
#include "bsp_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Optional downward hook invoked around Flash bus quiesce transitions.
 *
 * Hooks must be fast and must never acquire the I2C bus lock or perform NVS/Flash I/O.
 * Callbacks may be invoked with nested enter=true/false pairs across contending tasks.
 */
typedef void (*bsp_bus_quiesce_hook_fn_t)(bool enter, void *user_ctx);

/** @brief Register a Flash bus quiesce hook (idempotent for identical hook+ctx). */
bsp_err_t bsp_bus_register_quiesce_hook(bsp_bus_quiesce_hook_fn_t hook, void *user_ctx);

/** @brief Unregister a previously registered Flash bus quiesce hook. */
void bsp_bus_unregister_quiesce_hook(bsp_bus_quiesce_hook_fn_t hook, void *user_ctx);

/* Active board I2C bus primitives (implemented by shared_i2c_bus.c or peripheral_i2c_bus.c). */
esp_err_t bsp_bus_i2c_flash_acquire(void);
void bsp_bus_i2c_flash_release(void);
bool bsp_bus_i2c_is_held_by_current_task(void);

#ifdef __cplusplus
}
#endif
