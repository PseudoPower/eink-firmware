#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ibr_pal/ibr_pal.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ibr_pal_task_esp32_s ibr_pal_task_esp32_t;

typedef struct {
    uint32_t io_stack_bytes;        /* 0 -> default 16 KiB internal SRAM stack (NVS/Flash-safe) */
    uint32_t prerender_stack_bytes; /* 0 -> default 12 KiB PSRAM stack */
    uint8_t  io_priority;           /* 0 -> default tskIDLE_PRIORITY + 2 */
    uint8_t  prerender_priority;    /* 0 -> default tskIDLE_PRIORITY + 1 */
    bool     manual_io_mode;        /* true for deterministic test stepping */
} ibr_pal_task_esp32_cfg_t;

void      ibr_pal_task_esp32_cfg_default(ibr_pal_task_esp32_cfg_t *out_cfg);
ikb_err_t ibr_pal_task_esp32_create(ibr_pal_task_esp32_t **out_task,
                                    const ibr_pal_task_esp32_cfg_t *cfg);
void      ibr_pal_task_esp32_destroy(ibr_pal_task_esp32_t *task);
void      ibr_pal_task_esp32_bind(ibr_pal_task_esp32_t *task, ibr_pal_t *inout_pal);

/* Minimum FreeRTOS stack headroom (bytes) observed across IO & pre-render workers */
uint32_t  ibr_pal_task_esp32_min_stack_free(const ibr_pal_task_esp32_t *task);

/* Deterministic test control helpers */
void      ibr_pal_task_esp32_set_manual_io(ibr_pal_task_esp32_t *task, bool manual_mode);
bool      ibr_pal_task_esp32_run_one_io(ibr_pal_task_esp32_t *task);

#ifdef __cplusplus
}
#endif
