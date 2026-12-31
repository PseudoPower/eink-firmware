#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ibr_pal/ibr_pal.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ibr_pal_font_esp32_s ibr_pal_font_esp32_t;

ikb_err_t ibr_pal_font_esp32_create(ibr_pal_font_esp32_t **out_fonts);
void      ibr_pal_font_esp32_destroy(ibr_pal_font_esp32_t *fonts);
void      ibr_pal_font_esp32_bind(ibr_pal_font_esp32_t *fonts, ibr_pal_t *inout_pal);

/* Apply ibreader-owned rendering/font preferences (independent of legacy BookReaderPrefs).
 * Must be called with no active background prerender worker touching book faces. */
void      ibr_pal_font_esp32_apply_prefs(ibr_pal_font_esp32_t *fonts,
                                         bool antialias,
                                         uint8_t aa_strength,
                                         const char *font_file,
                                         uint16_t font_size_px);

/* Close/reopen any SD-backed (.ttf / .ef) reader font across shallow-sleep SD unmount */
void      ibr_pal_font_esp32_suspend_sd(ibr_pal_font_esp32_t *fonts);
void      ibr_pal_font_esp32_resume_sd(ibr_pal_font_esp32_t *fonts);

#ifdef __cplusplus
}
#endif
