#ifndef EINK_BSP_AUDIO_H
#define EINK_BSP_AUDIO_H

#include "bsp_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * 中断中调用：一个缓冲刚播完，填入随后要播的 frames 帧单声道声音，不足的部分须填 0。
 * 不得阻塞或分配内存；可以访问 PSRAM（写 Flash 期间中断被推迟）。
 */
typedef void (*bsp_audio_fill_cb_t)(void *user, int16_t *mono, size_t frames);

typedef struct bsp_audio_ops {
    /**
     * 开始输出并打开功放，此前没有声音。开头播放的是静音。
     * 等到第一个缓冲播完才返回，约 20 ms；没有时钟时在 200 ms 内返回 BSP_ERR_TIMEOUT，且保持停止。
     */
    bsp_err_t (*start)(void *ctx, bsp_audio_fill_cb_t fill, void *user);
    /** 先关功放再停止，释放全部资源；允许幂等调用。返回后不再调用 fill。 */
    bsp_err_t (*stop)(void *ctx);
} bsp_audio_ops_t;

/** 喇叭。start 与 stop 由调用方串行化。 */
typedef struct {
    const bsp_audio_ops_t *ops;
    void                  *ctx;
    uint32_t               rate;    /* 硬件固定的采样率（Hz） */
    uint8_t                buffers; /* 轮流播放的缓冲数：填入的声音在 buffers 次回调后播完 */
} bsp_audio_t;

/** 无喇叭板卡返回 NULL。 */
bsp_audio_t *bsp_audio_get(void);

#ifdef __cplusplus
}
#endif

#endif /* EINK_BSP_AUDIO_H */
