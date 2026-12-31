#ifndef EINK_BSP_POWER_H
#define EINK_BSP_POWER_H

#include "bsp_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    BSP_WAKE_COLD_BOOT = 0,
    BSP_WAKE_POWER_KEY,
    BSP_WAKE_OTHER_KEY,
    BSP_WAKE_TOUCH,
    BSP_WAKE_TIMER,
    BSP_WAKE_USB,
    BSP_WAKE_RESET
} bsp_wake_reason_t;

typedef enum {
    BSP_RAIL_SCREEN  = 0, /* 墨水屏供电域 */
    BSP_RAIL_SD_CARD = 1, /* SD 卡供电域 */
    BSP_RAIL_TOUCH   = 2, /* 触摸芯片供电域 */
    BSP_RAIL_PERIPH  = 3  /* 其他可选外设供电域 */
} bsp_power_rail_t;

typedef enum {
    BSP_CHARGE_UNKNOWN     = 0,
    BSP_CHARGE_DISCHARGING = 1,
    BSP_CHARGE_CHARGING    = 2,
    BSP_CHARGE_FULL        = 3
} bsp_charge_state_t;

typedef struct {
    bool               valid;        /* false 表示读取失败或无电池检测电路 */
    uint8_t            percent;      /* 0..100 */
    uint16_t           voltage_mv;   /* 毫伏，未知为 0 */
    int16_t            current_ma;   /* 正=充电、负=放电，未知为 0 */
    int16_t            temp_deci_c;  /* 0.1 °C，不支持时为 INT16_MIN */
    bsp_charge_state_t charge_state;
    bool               usb_present;  /* 检测到外部 USB / VBUS 供电 */
} bsp_battery_info_t;

/** 入睡前最后时刻的业务取消检查回调（如业务尚未归还资源或已有唤醒请求）。 */
typedef bool (*bsp_sleep_cancel_fn_t)(void *ctx);

typedef struct bsp_power_ops {
    /** 启动最早调用：释放深睡 GPIO hold、锁存主电源脚、采样复位/唤醒原因。 */
    bsp_err_t (*boot_prepare)(void *ctx);

    bsp_wake_reason_t (*get_wake_reason)(void *ctx);

    /** 读取电池状态（内部屏蔽 ADC / BQ27220 / CX2271 / CW2017 / AXP2101 / CX25601N 差异）。 */
    bsp_err_t (*read_battery)(void *ctx, bsp_battery_info_t *out_info);

    /** 控制指定供电轨；板卡无独立开关时返回 BSP_OK（no-op）。 */
    bsp_err_t (*set_rail)(void *ctx, bsp_power_rail_t rail, bool on);

    /**
     * 浅睡三段式机制：
     * 1) prepare_light_sleep：停放板级外设电源与引脚（可重试）；
     * 2) enter_light_sleep  ：若 cancel_cb != NULL 且返回 true 则不入睡并返回 BSP_ERR_ABORTED；
     *                         max_sleep_us == 0 表示仅等待硬件输入唤醒；
     * 3) resume_from_sleep  ：恢复外设供电、共享 I2C 与显示/串口总线（幂等）。
     */
    bsp_err_t (*prepare_light_sleep)(void *ctx);
    bsp_err_t (*enter_light_sleep)(void *ctx, uint64_t max_sleep_us,
                                   bsp_sleep_cancel_fn_t cancel_cb, void *cancel_ctx);
    bsp_err_t (*resume_from_sleep)(void *ctx);

    /** 恢复关机画面绘制所需的最小显示供电轨（无独立屏轨的板卡为 BSP_OK no-op）。 */
    bsp_err_t (*prepare_power_off)(void *ctx);

    /**
     * 执行板级硬件彻底断电（如 TCA9555 关机脉冲）。
     * - 无硬件断电电路返回 BSP_ERR_NOT_SUPPORTED；
     * - 因外部 USB 供电无法断电返回 BSP_ERR_BUSY；
     * 上层据此决定重试或回退调用 enter_deep_sleep()。
     */
    bsp_err_t (*power_off)(void *ctx);

    /** 进入深睡（按 SoC 能力配置唤醒源并停放引脚），成功不返回。 */
    bsp_err_t (*enter_deep_sleep)(void *ctx);

    /* ---- 可选钩子：不支持时置 NULL ---- */
    bsp_err_t (*set_charge_current_ma)(void *ctx, uint16_t ma);
    bsp_err_t (*set_cpu_freq_mhz)(void *ctx, uint16_t mhz);
    uint16_t  (*get_cpu_freq_mhz)(void *ctx);
} bsp_power_ops_t;

typedef struct {
    const bsp_power_ops_t *ops;
    void                  *ctx;
} bsp_power_t;

bsp_power_t *bsp_power_get(void);

#ifdef __cplusplus
}
#endif

#endif /* EINK_BSP_POWER_H */
