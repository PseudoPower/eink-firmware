#ifndef EINK_BSP_DISPLAY_H
#define EINK_BSP_DISPLAY_H

#include "bsp_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * 像素格式硬约定（调用方恒按此约定供数，任何面板反色或扫描旋转在驱动内消化）：
 * - BSP_PIXFMT_I1：1bpp，MSB 在左，0=黑 1=白，stride >= (width + 7) / 8（对齐 IKB_PIX_I1）
 * - BSP_PIXFMT_I4：4bpp，高半字节在左，0=黑 15=白，stride >= (width + 1) / 2（对齐 IKB_PIX_I4）
 * - BSP_PIXFMT_L8：8bpp，0=黑 255=白，stride >= width，由驱动内部量化/抖动
 */
typedef enum {
    BSP_PIXFMT_I1 = (1u << 0),
    BSP_PIXFMT_I4 = (1u << 1),
    BSP_PIXFMT_L8 = (1u << 2)
} bsp_pixel_format_t;

typedef enum {
    BSP_REFRESH_FAST     = 0, /* 极速局刷（DU / 差分快刷，用于打字、翻页、菜单高亮） */
    BSP_REFRESH_BALANCED = 1, /* 均衡刷新（GL16 / 4 灰覆盖，用于抗锯齿文字与图文） */
    BSP_REFRESH_CLEAR    = 2, /* 清晰刷新（GC16，用于切页、插图、封面） */
    BSP_REFRESH_FULL     = 3  /* 完整清屏刷新（驱动内含 DC 平衡/黑平衡去残影） */
} bsp_refresh_mode_t;

typedef struct {
    int16_t x;
    int16_t y;
    int16_t width;
    int16_t height;
} bsp_rect_t;

typedef struct {
    uint8_t           *pixels;
    uint16_t           width;
    uint16_t           height;
    uint16_t           stride_bytes;
    bsp_pixel_format_t format;
} bsp_framebuffer_t;

typedef struct {
    const uint8_t     *pixels;
    uint16_t           width;
    uint16_t           height;
    uint16_t           stride_bytes;
    bsp_pixel_format_t format;
} bsp_frame_view_t;

/** 显示能力描述符：替代 main/ 中所有 #if CONFIG_DISPLAY_BACKEND_* 分支。 */
typedef struct {
    const char        *controller_name;       /* 如 "SSD1677"、"UC8179"、"EPDiy" */
    bsp_pixel_format_t native_format;
    uint32_t           supported_formats;     /* bsp_pixel_format_t 位图 */
    uint8_t            gray_levels;           /* 物理灰阶数：2 / 4 / 16 */
    uint16_t           gamma_x100;            /* 输出灰阶 gamma×100（100=线性，200=2.0） */
    uint32_t           refresh_mode_mask;     /* bit(mode) 原生支持；不支持的模式由驱动降级 */
    bool               supports_partial_rect; /* 是否支持窗口局刷 */
    bool               supports_async_submit; /* submit() 是否非阻塞返回 */
    bool               supports_hw_invert;    /* 是否支持驱动输出级反色 */
    bool               supports_page_wipe;    /* 是否支持推白翻页 */
    bool               supports_temp_sensor;  /* 是否具备可读环境温度传感器 */
    bool               supports_vcom;         /* 是否支持设置/读取 VCOM */
    int16_t            default_vcom_mv;       /* 默认 VCOM 绝对值（mV），不支持时为 0 */
    int16_t            min_vcom_mv;
    int16_t            max_vcom_mv;
} bsp_display_caps_t;

typedef struct bsp_display_ops {
    bsp_err_t (*init)(void *ctx);
    bsp_err_t (*deinit)(void *ctx);
    void      (*get_caps)(void *ctx, bsp_display_caps_t *out_caps);

    /** 可选：借出驱动常驻主帧缓冲（零拷贝直绘）；无常驻缓冲返回 BSP_ERR_NOT_SUPPORTED。 */
    bsp_err_t (*get_framebuffer)(void *ctx, bsp_framebuffer_t *out_fb);

    /**
     * 提交一帧进行物理刷新。
     * 缓冲生命周期硬契约：
     * - frame != NULL：驱动须在 submit() 返回前完成像素拷贝或同步发送，调用方返回后可立即复用 frame->pixels；
     * - frame == NULL：提交 get_framebuffer() 借出的内部缓冲；若 supports_async_submit 为 true，
     *   调用方须在下一次写入内部缓冲前调用 wait(ctx, seq, timeout_ms)。
     * - dirty == NULL 表示全屏；非 NULL 时驱动可按硬件粒距向上对齐或扩为全屏。
     */
    bsp_err_t (*submit)(void *ctx,
                        const bsp_frame_view_t *frame,
                        const bsp_rect_t *dirty,
                        bsp_refresh_mode_t mode,
                        uint32_t *out_seq);

    /** 等待序号为 seq 的刷新物理完成；同步驱动立即返回 BSP_OK。 */
    bsp_err_t (*wait)(void *ctx, uint32_t seq, uint32_t timeout_ms);

    /** 进入/退出待机休眠（关屏高压与总线，保持玻璃当前画面）。 */
    bsp_err_t (*sleep)(void *ctx);
    bsp_err_t (*wake)(void *ctx);

    /* ---- 可选钩子：驱动不支持时置 NULL ---- */
    bsp_err_t (*abort_pending)(void *ctx);                 /* 取消尚未起波的排队帧 */
    bsp_err_t (*set_inverted)(void *ctx, bool invert);     /* 驱动级反色 */
    bsp_err_t (*set_vcom_mv)(void *ctx, int16_t mv);       /* 设置 VCOM（正值 mV） */
    bsp_err_t (*get_vcom_mv)(void *ctx, int16_t *out_mv);
    bsp_err_t (*get_temperature_c)(void *ctx, int8_t *out_temp_c);
} bsp_display_ops_t;

typedef struct {
    const bsp_display_ops_t *ops;
    void                    *ctx;
} bsp_display_t;

/** 获取当前板卡唯一的显示驱动实例。 */
bsp_display_t *bsp_display_get(void);

#ifdef __cplusplus
}
#endif

#endif /* EINK_BSP_DISPLAY_H */
