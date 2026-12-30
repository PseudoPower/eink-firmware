#pragma once

#include <stddef.h>
#include <stdint.h>

#include "ibr_pal/ibr_pal.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ibr_pal_image_esp32_s ibr_pal_image_esp32_t;

ikb_err_t ibr_pal_image_esp32_create(ibr_pal_image_esp32_t **out_img,
                                     const ikb_alloc_t *pixel_alloc);
void      ibr_pal_image_esp32_destroy(ibr_pal_image_esp32_t *img);
void      ibr_pal_image_esp32_bind(ibr_pal_image_esp32_t *img, ibr_pal_t *inout_pal);

#ifdef __cplusplus
}
#endif
