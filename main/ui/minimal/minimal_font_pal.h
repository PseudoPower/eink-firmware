#pragma once

#include "ibr_pal/ibr_pal.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct minimal_font_pal_s minimal_font_pal_t;

ikb_err_t minimal_font_pal_create(minimal_font_pal_t **out_fonts);
void      minimal_font_pal_destroy(minimal_font_pal_t *fonts);
void      minimal_font_pal_bind(minimal_font_pal_t *fonts, ibr_pal_t *inout_pal);

/* Update active book font selection ("" = Flash fontpack, "@rom.ttf" = 10 MiB ROM,
 * or an SD filename under SD_PATH_FONT_SRC / SD_PATH_FONTS). */
void minimal_font_pal_set_book_font(minimal_font_pal_t *fonts, const char *filename);

/* Release all SD-backed font handles before standby SD unmount / USB MSC. */
void minimal_font_pal_suspend_sd(minimal_font_pal_t *fonts);
void minimal_font_pal_resume_sd(minimal_font_pal_t *fonts);

/* Release ROM XIP font faces before flashing/clearing user_font partition. */
void minimal_font_pal_release_rom(minimal_font_pal_t *fonts);

#ifdef __cplusplus
}
#endif
