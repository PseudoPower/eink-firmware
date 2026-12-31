#ifndef EINK_BSP_FRONTLIGHT_H
#define EINK_BSP_FRONTLIGHT_H

#include "bsp_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct bsp_frontlight_ops {
    bsp_err_t (*init)(void *ctx);
    bsp_err_t (*deinit)(void *ctx);
    /** brightness_pct: 0..100（0=关）；warmth_pct: 0(最冷)..100(最暖)，单色前光忽略 warmth_pct。 */
    bsp_err_t (*set_output)(void *ctx, uint8_t brightness_pct, uint8_t warmth_pct);
    /** 立即强制拉低全部前光引脚（待机/休眠/异常保护用，允许幂等调用）。 */
    bsp_err_t (*force_off)(void *ctx);
} bsp_frontlight_ops_t;

typedef struct {
    const bsp_frontlight_ops_t *ops;
    void                       *ctx;
} bsp_frontlight_t;

/** 无前光板卡返回 NULL。 */
bsp_frontlight_t *bsp_frontlight_get(void);

#ifdef __cplusplus
}
#endif

#endif /* EINK_BSP_FRONTLIGHT_H */
