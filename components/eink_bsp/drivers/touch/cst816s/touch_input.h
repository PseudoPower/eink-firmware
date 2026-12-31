/*
 * CST816S 触摸适配：初始化 / 休眠 / 硬件 RST 唤醒 / 盖板虚拟键归一化
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <driver/gpio.h>
#include <driver/i2c_master.h>
#include <esp_err.h>
#include <esp_lcd_touch.h>
#include "bsp_input.h"
#include "drivers/touch/bsp_input_common.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef esp_err_t (*touch_reset_fn_t)(int level);

typedef struct {
    uint16_t   x_max;    /* 默认竖屏宽（如 480） */
    uint16_t   y_max;    /* 默认竖屏高（如 800） */
    gpio_num_t int_gpio; /* 触摸中断引脚 */
    gpio_num_t sda_gpio; /* 仅诊断日志使用 */
    gpio_num_t scl_gpio; /* 仅诊断日志使用 */
} cst816s_touch_cfg_t;

typedef struct {
    bool      cover_active;
    bsp_key_t cover_key;
    bool      touch_active;
    int16_t   last_x;
    int16_t   last_y;
} cst816s_bsp_dispatch_state_t;

/**
 * @brief 上电复位序列：RST 低 -> Tpr -> 高 -> Tron
 */
esp_err_t touch_input_hw_reset_power_on(touch_reset_fn_t set_reset);

/**
 * @brief 运行中复位脉冲：H -> L -> H（规格 Trst/Tpr/Tron）
 */
esp_err_t touch_input_hw_reset_pulse(touch_reset_fn_t set_reset);

/**
 * @brief 按显式配置探测并创建 CST816S
 */
esp_err_t cst816s_touch_init(i2c_master_bus_handle_t i2c_bus,
                             const cst816s_touch_cfg_t *cfg,
                             esp_lcd_touch_handle_t *out_touch);

/**
 * @brief 使用当前板卡默认配置初始化 CST816S（由板级 board_input.cc 实现）
 */
esp_err_t touch_input_init(i2c_master_bus_handle_t i2c_bus, esp_lcd_touch_handle_t *out_touch);

/**
 * @brief 写 0xA5=0x03 进入触摸深睡
 */
esp_err_t touch_input_enter_sleep(esp_lcd_touch_handle_t touch);

/**
 * @brief 硬件 RST 唤醒后可选回调
 */
typedef void (*touch_input_after_wake_cb_t)(void);

/**
 * @brief A5=03 深睡后仅硬件 RST 脉冲唤醒（不写触摸寄存器）
 */
esp_err_t touch_input_wake_by_reset(touch_reset_fn_t set_reset, touch_input_after_wake_cb_t after_wake_cb);

/**
 * @brief 将一次 CST816S 原始采样归一化为 BSP 输入事件：
 *        盖板虚拟键输出 BSP_INPUT_EVENT_KEY（BSP_KEY_COVER_*），严禁泄漏越界 TOUCH；
 *        屏内有效触点输出对齐默认竖屏坐标系的 BSP_INPUT_EVENT_TOUCH。
 */
void cst816s_dispatch_bsp_sample(cst816s_bsp_dispatch_state_t *state,
                                 const bsp_cover_key_zone_t *cover_keys,
                                 size_t cover_key_count,
                                 uint16_t panel_width,
                                 uint16_t panel_height,
                                 bool pressed,
                                 int raw_x,
                                 int raw_y,
                                 bsp_input_event_cb_t cb,
                                 void *user_ctx);

#ifdef __cplusplus
}
#endif
