#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ibr_pal/ibr_pal.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ibr_pal_mem_esp32_s ibr_pal_mem_esp32_t;

typedef struct {
    size_t internal_reserve_bytes; /* 0 -> default 48 KiB internal SRAM reserve */
    size_t psram_reserve_bytes;    /* 0 -> default 512 KiB PSRAM reserve */
    size_t fast_quota_bytes;       /* 0 -> unlimited (subject to heap availability) */
    size_t large_quota_bytes;      /* 0 -> unlimited (subject to PSRAM reserve) */
    bool   allow_internal_fast_fallback;
} ibr_pal_mem_esp32_cfg_t;

typedef struct {
    size_t fast_live_bytes;
    size_t fast_live_blocks;
    size_t fast_peak_bytes;
    size_t large_live_bytes;
    size_t large_live_blocks;
    size_t large_peak_bytes;
    size_t large_oom_count;
    size_t reserve_throttled_count;
} ibr_pal_mem_esp32_stats_t;

void      ibr_pal_mem_esp32_cfg_default(ibr_pal_mem_esp32_cfg_t *out_cfg);
ikb_err_t ibr_pal_mem_esp32_create(ibr_pal_mem_esp32_t **out_mem,
                                   const ibr_pal_mem_esp32_cfg_t *cfg);
void      ibr_pal_mem_esp32_destroy(ibr_pal_mem_esp32_t *mem);
void      ibr_pal_mem_esp32_bind(ibr_pal_mem_esp32_t *mem, ibr_pal_t *inout_pal);
size_t    ibr_pal_mem_esp32_large_free_bytes(void *mem_ctx);
void      ibr_pal_mem_esp32_get_stats(const ibr_pal_mem_esp32_t *mem,
                                      ibr_pal_mem_esp32_stats_t *out_stats);

#ifdef __cplusplus
}
#endif
