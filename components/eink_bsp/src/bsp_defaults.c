#include "bsp_audio.h"
#include "bsp_display.h"
#include "bsp_frontlight.h"
#include "bsp_input.h"
#include "bsp_power.h"
#include "bsp_profile.h"
#include "bsp_storage.h"

#if defined(__GNUC__) || defined(__clang__)
#define EINK_BSP_WEAK __attribute__((weak))
#else
#define EINK_BSP_WEAK
#endif

EINK_BSP_WEAK bsp_err_t bsp_board_init(void) {
    return BSP_OK;
}

EINK_BSP_WEAK bsp_err_t bsp_bus_quiesce_for_flash(bool enter) {
    (void)enter;
    return BSP_OK;
}

EINK_BSP_WEAK bsp_display_t *bsp_display_get(void) {
    return NULL;
}

EINK_BSP_WEAK bsp_input_t *bsp_input_get(void) {
    return NULL;
}

EINK_BSP_WEAK bsp_power_t *bsp_power_get(void) {
    return NULL;
}

EINK_BSP_WEAK bsp_frontlight_t *bsp_frontlight_get(void) {
    return NULL;
}

EINK_BSP_WEAK bsp_storage_t *bsp_storage_get(void) {
    return NULL;
}

EINK_BSP_WEAK bsp_audio_t *bsp_audio_get(void) {
    return NULL;
}
