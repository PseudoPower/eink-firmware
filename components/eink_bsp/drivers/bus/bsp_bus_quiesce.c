#include <stddef.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include "bsp_profile.h"
#include "drivers/bus/bsp_bus_quiesce.h"

#define BSP_MAX_QUIESCE_HOOKS 4

#if defined(__GNUC__) || defined(__clang__)
#define BSP_BUS_WEAK __attribute__((weak))
#else
#define BSP_BUS_WEAK
#endif

/* Weak no-op defaults for boards without a shared/peripheral I2C bus. */
BSP_BUS_WEAK esp_err_t bsp_bus_i2c_flash_acquire(void) {
    return ESP_OK;
}

BSP_BUS_WEAK void bsp_bus_i2c_flash_release(void) {}

BSP_BUS_WEAK bool bsp_bus_i2c_is_held_by_current_task(void) {
    return false;
}

typedef struct {
    bsp_bus_quiesce_hook_fn_t fn;
    void *ctx;
} bsp_quiesce_hook_slot_t;

static portMUX_TYPE s_quiesce_mux = portMUX_INITIALIZER_UNLOCKED;
static bsp_quiesce_hook_slot_t s_hooks[BSP_MAX_QUIESCE_HOOKS];
static TaskHandle_t s_quiesce_owner = NULL;
static uint32_t s_quiesce_depth = 0;

static size_t snapshot_hooks(bsp_quiesce_hook_slot_t out[BSP_MAX_QUIESCE_HOOKS]) {
    size_t count = 0;
    portENTER_CRITICAL(&s_quiesce_mux);
    for (size_t i = 0; i < BSP_MAX_QUIESCE_HOOKS; ++i) {
        if (s_hooks[i].fn != NULL) {
            out[count++] = s_hooks[i];
        }
    }
    portEXIT_CRITICAL(&s_quiesce_mux);
    return count;
}

static void invoke_hooks(bool enter) {
    bsp_quiesce_hook_slot_t hooks[BSP_MAX_QUIESCE_HOOKS];
    const size_t count = snapshot_hooks(hooks);
    if (enter) {
        for (size_t i = 0; i < count; ++i) {
            hooks[i].fn(true, hooks[i].ctx);
        }
    } else {
        for (size_t i = count; i > 0; --i) {
            hooks[i - 1].fn(false, hooks[i - 1].ctx);
        }
    }
}

bsp_err_t bsp_bus_register_quiesce_hook(bsp_bus_quiesce_hook_fn_t hook, void *user_ctx) {
    if (hook == NULL) {
        return BSP_ERR_INVALID_ARG;
    }
    int free_idx = -1;
    portENTER_CRITICAL(&s_quiesce_mux);
    for (int i = 0; i < BSP_MAX_QUIESCE_HOOKS; ++i) {
        if (s_hooks[i].fn == hook && s_hooks[i].ctx == user_ctx) {
            portEXIT_CRITICAL(&s_quiesce_mux);
            return BSP_OK;
        }
        if (s_hooks[i].fn == NULL && free_idx < 0) {
            free_idx = i;
        }
    }
    if (free_idx >= 0) {
        s_hooks[free_idx].fn = hook;
        s_hooks[free_idx].ctx = user_ctx;
    }
    portEXIT_CRITICAL(&s_quiesce_mux);
    return free_idx >= 0 ? BSP_OK : BSP_ERR_NO_MEM;
}

void bsp_bus_unregister_quiesce_hook(bsp_bus_quiesce_hook_fn_t hook, void *user_ctx) {
    if (hook == NULL) {
        return;
    }
    portENTER_CRITICAL(&s_quiesce_mux);
    for (int i = 0; i < BSP_MAX_QUIESCE_HOOKS; ++i) {
        if (s_hooks[i].fn == hook && s_hooks[i].ctx == user_ctx) {
            s_hooks[i].fn = NULL;
            s_hooks[i].ctx = NULL;
            break;
        }
    }
    portEXIT_CRITICAL(&s_quiesce_mux);
}

bsp_err_t bsp_bus_quiesce_for_flash(bool enter) {
    const TaskHandle_t self = xTaskGetCurrentTaskHandle();
    if (enter) {
        portENTER_CRITICAL(&s_quiesce_mux);
        if (s_quiesce_depth > 0 && s_quiesce_owner == self) {
            ++s_quiesce_depth;
            portEXIT_CRITICAL(&s_quiesce_mux);
            return BSP_OK;
        }
        portEXIT_CRITICAL(&s_quiesce_mux);

        if (bsp_bus_i2c_is_held_by_current_task()) {
            return BSP_ERR_INVALID_STATE;
        }

        invoke_hooks(true);
        const esp_err_t err = bsp_bus_i2c_flash_acquire();
        if (err != ESP_OK) {
            invoke_hooks(false);
            return bsp_err_from_esp(err);
        }

        portENTER_CRITICAL(&s_quiesce_mux);
        s_quiesce_owner = self;
        s_quiesce_depth = 1;
        portEXIT_CRITICAL(&s_quiesce_mux);
        return BSP_OK;
    }

    portENTER_CRITICAL(&s_quiesce_mux);
    if (s_quiesce_depth == 0 || s_quiesce_owner != self) {
        portEXIT_CRITICAL(&s_quiesce_mux);
        return BSP_ERR_INVALID_STATE;
    }
    if (--s_quiesce_depth > 0) {
        portEXIT_CRITICAL(&s_quiesce_mux);
        return BSP_OK;
    }
    s_quiesce_owner = NULL;
    portEXIT_CRITICAL(&s_quiesce_mux);

    bsp_bus_i2c_flash_release();
    invoke_hooks(false);
    return BSP_OK;
}
