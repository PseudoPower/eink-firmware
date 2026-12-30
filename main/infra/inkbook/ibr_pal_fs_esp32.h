#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ibr_pal/ibr_pal.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ibr_pal_fs_esp32_s ibr_pal_fs_esp32_t;

ikb_err_t ibr_pal_fs_esp32_create(ibr_pal_fs_esp32_t **out_fs);
void      ibr_pal_fs_esp32_destroy(ibr_pal_fs_esp32_t *fs);
void      ibr_pal_fs_esp32_bind(ibr_pal_fs_esp32_t *fs, ibr_pal_t *inout_pal);

/* Live underlying FILE* handle count (0 after detach_all or when all handles closed) */
size_t    ibr_pal_fs_esp32_open_handle_count(const ibr_pal_fs_esp32_t *fs);
/* Registered logical ikb_io_t handle count (retained across detach_all/reattach_all) */
size_t    ibr_pal_fs_esp32_registered_handle_count(const ibr_pal_fs_esp32_t *fs);

#ifdef __cplusplus
}
#endif
