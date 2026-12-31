#ifndef EINK_BSP_INPUT_H
#define EINK_BSP_INPUT_H

#include "bsp_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 物理按键枚举：板卡通过 bsp_board_profile_t::key_mask 声明自身具备哪些键。 */
typedef enum {
    BSP_KEY_POWER      = 0,
    BSP_KEY_BOOT       = 1,
    BSP_KEY_VOL_UP     = 2,
    BSP_KEY_VOL_DOWN   = 3,
    BSP_KEY_PAGE_PREV  = 4,
    BSP_KEY_PAGE_NEXT  = 5,
    BSP_KEY_BACK       = 6,
    BSP_KEY_CONFIRM    = 7,
    BSP_KEY_HOME       = 8,
    BSP_KEY_COVER_HOME = 9,   /* 触控盖板屏外虚拟 HOME 键 */
    BSP_KEY_COVER_PREV = 10,  /* 触控盖板屏外虚拟上页键 */
    BSP_KEY_COVER_NEXT = 11,  /* 触控盖板屏外虚拟下页键 */
    BSP_KEY_MAX        = 12
} bsp_key_t;

typedef enum {
    BSP_INPUT_EVENT_KEY   = 0,
    BSP_INPUT_EVENT_TOUCH = 1
} bsp_input_event_type_t;

typedef struct {
    bsp_input_event_type_t type;
    int64_t                timestamp_us; /* 单调微秒戳（如 esp_timer_get_time()） */
    union {
        struct {
            bsp_key_t key;
            bool      pressed;    /* true=按下边沿，false=松开边沿（已去抖） */
        } key;
        struct {
            uint8_t contact_id;   /* 触点 ID（单点触摸恒为 0） */
            bool    pressed;      /* true=按下/移动，false=抬起 */
            int16_t x;            /* 对齐面板默认竖屏坐标系的 X (0 .. panel.width-1) */
            int16_t y;            /* 对齐面板默认竖屏坐标系的 Y (0 .. panel.height-1) */
        } touch;
    } u;
} bsp_input_event_t;

typedef void (*bsp_input_event_cb_t)(const bsp_input_event_t *event, void *user_ctx);

typedef struct bsp_input_ops {
    bsp_err_t (*init)(void *ctx, bsp_input_event_cb_t cb, void *user_ctx);
    bsp_err_t (*deinit)(void *ctx);

    /** 即时读取物理按键按下态（供开机判定或唤醒瞬间采样）。 */
    bool (*is_key_pressed)(void *ctx, bsp_key_t key);

    /** 暂停/恢复触摸与总线轮询（支持嵌套引用计数，供 Flash 写擦与休眠共用）。 */
    bsp_err_t (*set_sampling_paused)(void *ctx, bool paused);

    /** 触摸与输入芯片进入/退出低功耗休眠（无触摸板卡为 BSP_OK no-op）。 */
    bsp_err_t (*sleep)(void *ctx);
    bsp_err_t (*wake)(void *ctx);

    /** 领取并清零浅睡唤醒瞬间锁存的物理按键位图（位序同 bsp_key_t）。 */
    uint32_t (*take_wake_key_mask)(void *ctx);

    /* ---- 可选钩子，不支持时置 NULL ---- */
    /** 领取待机期间按压某键的持续微秒数（支持唤醒短按 vs 长按关机判定）。 */
    bool (*take_standby_press_us)(void *ctx, bsp_key_t key, int64_t *out_held_us);
} bsp_input_ops_t;

typedef struct {
    const bsp_input_ops_t *ops;
    void                  *ctx;
} bsp_input_t;

bsp_input_t *bsp_input_get(void);

#ifdef __cplusplus
}
#endif

#endif /* EINK_BSP_INPUT_H */
