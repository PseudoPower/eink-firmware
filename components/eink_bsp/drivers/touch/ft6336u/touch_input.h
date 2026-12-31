#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <driver/gpio.h>
#include <driver/i2c_master.h>
#include "bsp_input.h"
#include "drivers/touch/bsp_input_common.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int      x;        // 逻辑竖屏 X
    int      y;        // 逻辑竖屏 Y
    int      raw_x;    // 芯片原始 X
    int      raw_y;    // 芯片原始 Y
    int      start_x;  // 本轮按下起点的逻辑竖屏 X
    int      start_y;  // 本轮按下起点的逻辑竖屏 Y
    uint32_t context;  // 与该次按压对应的早震状态
} touch_input_point_t;

typedef enum {
    TouchInputSampleReleased,   // 正常抬起
    TouchInputSamplePressed,    // 按下或移动，坐标有效
    TouchInputSampleCancelled,  // 读取异常，取消当前手势
} touch_input_sample_state_t;

/**
 * @brief 交付触摸按下、抬起或采样失败的取消事件
 * @return 与该次按压关联的反馈状态，抬起及取消时返回零
 * @note 在 touch_feed 任务调用，可做盖板键；勿长时间占 I2C/LVGL
 */
typedef uint32_t (*touch_input_sample_cb_t)(touch_input_sample_state_t state, int raw_x, int raw_y, int lx, int ly);

typedef struct {
    i2c_port_t                  i2c_port;
    uint8_t                     i2c_addr;
    gpio_num_t                  int_gpio;
    uint16_t                    panel_width;     /* 默认竖屏宽（如 684） */
    uint16_t                    panel_height;    /* 默认竖屏高（如 1216） */
    const bsp_cover_key_zone_t *cover_keys;      /* 可选盖板虚拟键定义表 */
    size_t                      cover_key_count;
} ft6336u_touch_cfg_t;

/**
 * @brief 按显式硬件配置初始化 FT6336U 中断与采样任务，并注册 Flash 总线排空钩子
 */
bool ft6336u_touch_init(const ft6336u_touch_cfg_t *cfg);

/**
 * @brief 停止 FT6336U 采样与注销 Flash 总线钩子
 */
void ft6336u_touch_deinit(void);

/**
 * @brief 注册 BSP 归一化输入回调（盖板键归一为 BSP_INPUT_EVENT_KEY，不泄漏越界 TOUCH）
 */
void ft6336u_set_bsp_event_cb(bsp_input_event_cb_t cb, void *user_ctx);

/**
 * @brief 使用当前板卡默认配置启动 FT6336U（由板级 board_input.cc 实现）
 */
bool touch_input_init(void);

/**
 * @brief 注册采样回调（可空）；盖板键 / 早震等挂这里
 */
void touch_input_set_sample_cb(touch_input_sample_cb_t cb);

/**
 * @brief 读屏内触点（无 I2C；由 feed 更新）
 */
bool touch_input_read(touch_input_point_t *out);

/**
 * @brief 是否还有未交付的触摸事件
 */
bool touch_input_has_pending_edges(void);

/** @brief 丢弃旧页面触摸事件，当前按住时等待物理抬起再接纳新手势 */
void touch_input_discard_pending(void);

/**
 * @brief 供 indev：标记盖板键占用，屏内点不喂 LVGL
 */
void touch_input_set_ui_suppress(bool suppress);

/**
 * @brief 暂停/恢复 touch_feed（支持嵌套引用计数）
 */
void touch_input_set_feed_paused(bool paused);

#ifdef __cplusplus
}
#endif
