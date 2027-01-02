#ifndef EINK_BSP_PROFILE_H
#define EINK_BSP_PROFILE_H

#include "bsp_types.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BSP_MAX_CHARGE_CURRENTS 4u

/** 硬件能力位图：上层据此裁剪功能与菜单，禁止按板卡名称分支。 */
typedef enum {
    BSP_CAP_NONE                   = 0u,
    BSP_CAP_TOUCH                  = (1u << 0),  /* 电容触摸屏 */
    BSP_CAP_TOUCH_MULTI            = (1u << 1),  /* 多指触控 */
    BSP_CAP_TOUCH_COVER_KEYS       = (1u << 2),  /* 触控盖板含屏外虚拟按键 */
    BSP_CAP_FRONTLIGHT             = (1u << 3),  /* 硬件前光 */
    BSP_CAP_FRONTLIGHT_WARM        = (1u << 4),  /* 冷暖双色温前光 */
    BSP_CAP_HAPTIC                 = (1u << 5),  /* 震动马达 */
    BSP_CAP_RTC                    = (1u << 6),  /* 外部硬件 RTC */
    BSP_CAP_IMU                    = (1u << 7),  /* 加速度计/陀螺仪 */
    BSP_CAP_SD_CARD                = (1u << 8),  /* SD 卡槽 */
    BSP_CAP_USB_MSC                = (1u << 9),  /* 支持 USB 虚拟 U 盘（TinyUSB MSC） */
    BSP_CAP_USB_MSC_SHARES_CONSOLE = (1u << 10), /* USB MSC 与 USB-Serial/JTAG 共用 PHY（如 S3） */
    BSP_CAP_BATTERY_GAUGE          = (1u << 11), /* 独立 I2C 电量计（如 BQ27220 / CX2271） */
    BSP_CAP_CHARGER_IC             = (1u << 12), /* 可编程充电芯片（如 CX25601N） */
    BSP_CAP_VCOM_CALIB             = (1u << 13), /* 支持面板 VCOM 读取与设置 */
    BSP_CAP_HW_POWER_OFF           = (1u << 14), /* 支持硬件彻底断电（否则关机退化为深睡） */
    BSP_CAP_DISPLAY_PAGE_WIPE      = (1u << 15), /* 支持推白翻页波形/模式 */
    BSP_CAP_SPEAKER                = (1u << 16)  /* 喇叭，见 bsp_audio.h */
} bsp_cap_flags_t;

typedef struct {
    uint16_t left;
    uint16_t right;
    uint16_t top;
    uint16_t bottom;
} bsp_insets_t;

/**
 * 面板几何事实：
 * width / height 恒为默认竖屏帧缓冲坐标系尺寸（与 bsp_display submit()
 * 以及 bsp_input touch x/y 完全一致；例如 397 为 480x800，470 为 684x1216）。
 * 物理扫描方向到默认竖屏的旋转/镜像由显示与触摸驱动内部消化。
 */
typedef struct {
    uint16_t     width;                /* 默认竖屏完整像素宽 */
    uint16_t     height;               /* 默认竖屏完整像素高 */
    uint16_t     default_rotation_deg; /* 物理面板到默认竖屏的旋转角：0/90/180/270 */
    bsp_insets_t insets;               /* 物理边框遮挡内缩像素（全屏壁纸/待机可忽略） */
    uint8_t      corner_radius_px;     /* 圆角安全避让半径（直角屏为 0） */
    uint16_t     dpi;                  /* 物理 PPI（0 表示未知，由上层采用默认） */
    uint16_t     ui_scale_pct;         /* 推荐 UI 缩放百分比（100=1.0x，150=1.5x） */
    bool         mirror_x;
    bool         mirror_y;
} bsp_panel_geometry_t;

/** 纯硬件物理边界与建议工作点（非用户偏好）。 */
typedef struct {
    uint16_t cpu_min_mhz;                                /* 芯片可降到的最低稳定频率（如 S31=53, S3=80） */
    uint16_t cpu_idle_mhz;                               /* 空闲档建议 CPU 频率 */
    uint16_t cpu_active_mhz;                             /* 活跃档建议 CPU 频率 */
    uint16_t cpu_max_mhz;                                /* 芯片峰值频率（如 S31=320, S3=240） */
    uint16_t power_off_hold_ms;                          /* 硬件电源键长按关机建议阈值（ms） */
    uint8_t  wifi_max_tx_power;                          /* 天线射频上限（0.25 dBm，0=芯片默认） */
    uint8_t  frontlight_max_duty_pct;                    /* 前光硬件 PWM 安全占空比上限（0..100） */
    uint16_t battery_design_mah;                         /* 电池标称容量（mAh，0=未知） */
    uint16_t battery_full_mv;                            /* 满电判定电压（mV，0=由电量计决定） */
    uint16_t battery_full_exit_mv;                       /* 退出满电电压（mV，须 < battery_full_mv） */
    uint8_t  battery_step_pct;                           /* 硬件电量显示量化步长（如 1 或 5） */
    uint8_t  charge_current_count;                       /* 充电芯片支持的合法电流档位数（0..4） */
    uint16_t charge_current_options_ma[BSP_MAX_CHARGE_CURRENTS];
    uint16_t charge_current_default_ma;                  /* 硬件默认充电电流（mA） */
} bsp_hw_hints_t;

typedef struct {
    uint16_t             contract_major; /* 须等于 EINK_BSP_CONTRACT_MAJOR */
    uint16_t             contract_minor;
    const char          *board_id;       /* 唯一稳定标识，如 "metalio-eink4-plus"、"waveshare-397" */
    const char          *display_name;   /* 人类可读硬件名（仅用于诊断） */
    uint32_t             caps;           /* bsp_cap_flags_t 位图 */
    uint32_t             key_mask;       /* 本板实际物理按键位图（位序同 bsp_key_t） */
    bsp_panel_geometry_t panel;
    bsp_hw_hints_t       hints;
} bsp_board_profile_t;

/**
 * 板级早期硬件初始化（共享 I2C、IO 扩展器、批次硬件探测、PMU 睡眠钩子）。
 * 须在 bsp_power->boot_prepare() 之后、display/input/storage 之前调用；幂等。
 */
bsp_err_t bsp_board_init(void);

/** 返回当前活跃板卡档案（调用前须已完成或可静态返回只读常量）。 */
const bsp_board_profile_t *bsp_board_get_profile(void);

/**
 * Flash 写擦前后的板级共享总线排空门闩（支持同任务/跨任务嵌套引用计数）：
 * - enter=true ：暂停触摸/扩展器轮询并获取共享 I2C 排他权，确保 SPI Flash 禁 Cache 时无总线冲突；
 * - enter=false：最外层退出时恢复总线与轮询。
 * 无共享总线冲突的板卡实现为 BSP_OK no-op。
 */
bsp_err_t bsp_bus_quiesce_for_flash(bool enter);

static inline bool bsp_has_cap(bsp_cap_flags_t cap) {
    const bsp_board_profile_t *p = bsp_board_get_profile();
    return p != NULL && ((p->caps & (uint32_t)cap) != 0u);
}

#ifdef __cplusplus
}
#endif

#endif /* EINK_BSP_PROFILE_H */
