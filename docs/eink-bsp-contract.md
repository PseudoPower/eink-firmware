# `eink_bsp` 硬件抽象层与最小接口契约（v1.0 正式版）

> **状态**：正式版 v1.0（2026-12-30 经 `eink-firmware` 代码库实审定稿）  
> **演进节奏**：先在 `eink-firmware` 仓内 `components/eink_bsp/` 落地组件级硬隔离；满足 [TODO.md](../TODO.md) §3 第二步触发条件后，通过 `git subtree split -P components/eink_bsp` 独立抽为 `eink-bsp` 仓库，业务层代码零改动。  
> **关联文档**：[五仓与固件总实现计划](implementation-plan.md) · [eink-firmware 演进 TODO](../TODO.md) · [依赖边界检查](../tools/checks/README_zn.md)

---

## 1. 分层边界与四条硬红线

`components/eink_bsp/` 只负责**硬件机制（Mechanism）**：描述板卡物理事实、封装芯片与外设驱动、管理板级供电/引脚停放与芯片级睡眠适配、向上层提供统一且可查询能力的硬件接口。  
`main/` 只负责**固件策略与产品（Policy & Product）**：FreeRTOS 任务编排、锁与事务仲裁（`SdAccessTransaction`、`FlashAccessGuard`、`nvs_access`）、休眠超时与保网策略、配置持久化（NVS）、网络/OTA、手势与 BLE 翻页器路由、`ibreader` PAL 桥接与系统 UI。

```text
eink-firmware/
├── components/
│   └── eink_bsp/                     # 独立 ESP-IDF 组件（准独立 Repo）
│       ├── CMakeLists.txt            # 支持 ESP-IDF 两阶段展开；按所选板卡 board.cmake 组合驱动
│       ├── Kconfig                   # 板卡选择与硬件驱动开关（严禁出现产品/UI 开关）
│       ├── include/                  # 纯 C11 公开契约头（支持 ESP-IDF 与 Host 无 IDF 编译）
│       │   ├── bsp_types.h           # 契约版本宏、平台中立 bsp_err_t 与 esp_err_t 映射
│       │   ├── bsp_profile.h         # BoardProfile 纯硬件事实、能力位图与 Flash 总线门闩
│       │   ├── bsp_display.h         # DisplayDriver 抽象、能力描述符与缓冲生命周期契约
│       │   ├── bsp_input.h           # 物理按键、触摸与盖板虚拟键归一化
│       │   ├── bsp_power.h           # 供电轨、浅/深睡、电量/充电、关机与唤醒原因
│       │   ├── bsp_frontlight.h      # 可选扩展：纯硬件冷暖前光输出
│       │   ├── bsp_audio.h           # 可选扩展：喇叭，固定采样率，中断取数
│       │   └── bsp_storage.h         # 可选扩展：SDMMC/SDSPI 块设备挂载、停放与 USB MSC
│       ├── soc/
│       │   └── esp32s31/             # 芯片级睡眠/PMU 适配（如 s31_sleep_sdk.cmake）
│       ├── boards/
│       │   ├── metalio_eink4/        # board.cmake + board_profile.c + sdkconfig.defaults
│       │   ├── metalio_eink4_plus/   # board.cmake + board_profile.c + sdkconfig.defaults
│       │   └── <future_board>/       # 新增板卡仅需增目录，不改 main/ 业务代码
│       └── drivers/
│           ├── bus/                  # shared_i2c_bus / peripheral_i2c_bus / i2c_critical.lf
│           ├── display/              # ssd1677 / uc8179 / epdiy(可选, LGPL-3.0) / esp_lcd_epd
│           ├── touch/                # cst816s / ft6336u / gt911 / ...
│           ├── power/                # bq27220 / cx2271 / cx25601n / adc_battery / axp2101 / ...
│           ├── io_expander/          # tca9555 / pca9555
│           ├── frontlight/           # ledc_pwm / i2c_backlight
│           └── storage/              # sdmmc / sdspi / tinyusb_msc
├── main/                             # 产品固件层（单向依赖 eink_bsp + external/*）
│   ├── sysmgmt/                      # 电源策略、Flash/SD/NVS 事务仲裁、Wi-Fi、OTA、手势路由
│   ├── infra/inkbook/                # ibreader PAL 硬件绑定（消费 bsp_* 契约）
│   └── ui/                           # 系统 UI（零板型宏、零屏控宏）
└── external/                         # inkbook / ibreader / libweread / weread-app
```

### 四条硬红线（由 CI / 构建门禁强制校验）

1. **严格单向依赖**：`components/eink_bsp/` **仅允许**依赖 ESP-IDF 原生硬件组件（`driver`、`esp_driver_*`、`esp_lcd`、`esp_pm`、`esp_hw_support`、`esp_timer`、`sdmmc`、`fatfs`、`freertos`、`log` 及可选 `esp_tinyusb`）与板卡显式选中的屏驱子模块。**严禁** `#include` 任何 `main/`、`lvgl`、`external/*`、`nvs*`、`esp_wifi*`、`esp_http*`、`esp_bt*` 头文件，严禁读取 NVS 用户偏好，严禁引用产品宏（`CONFIG_METALIO_*`、`CONFIG_PRODUCT_*`）。
2. **只认能力，不认板型**：`main/` 中的业务逻辑、PAL 与 UI 不再新增任何 `#if CONFIG_BOARD_TYPE_*` 或 `#if CONFIG_DISPLAY_BACKEND_*`，全部通过 `bsp_board_get_profile()`、`bsp_has_cap()` 与 `bsp_display_get()->ops->get_caps()` 运行时查询分支；存量宏按 §6 迁移白名单单调清零。
3. **纯 C11 且宿主可编译**：`components/eink_bsp/include/*.h` 均为标准 C11（兼容 C++20，`extern "C"`），仅暴露 POD 结构体与 ops 函数指针表，无 C++ 异常/RTTI、无隐式堆分配。所有公开头通过 `bsp_types.h` 隔离 `<esp_err.h>`，可在无 ESP-IDF 的 Host 环境以 `-std=c11 -Wall -Wextra -Werror -Wpedantic` 直接编译与单测。
4. **许可与专有资产隔离**：`drivers/display/epdiy/` 明确标识 `LGPL-3.0`，仅当所选板卡 `board.cmake` 引入时编译（便于单独关闭跨边界 LTO 或整体替换为 Apache-2.0 `esp_lcd` 驱动）；`components/eink_bsp/` 默认**禁止**内嵌供应商闭源固件二进制（如 `ft6336u_v04_app.bin` 默认不启用、不随开源 BSP 分发）。

---

## 2. 核心最小契约（必选 C11 头文件）

### 2.0 `bsp_types.h` — 版本号与平台中立错误码

```c
#ifndef EINK_BSP_TYPES_H
#define EINK_BSP_TYPES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef ESP_PLATFORM
#include <esp_err.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define EINK_BSP_CONTRACT_MAJOR 1u
#define EINK_BSP_CONTRACT_MINOR 0u

typedef enum {
    BSP_OK                = 0,
    BSP_ERR_FAIL          = -1,
    BSP_ERR_INVALID_ARG   = -2,
    BSP_ERR_INVALID_STATE = -3,
    BSP_ERR_NOT_SUPPORTED = -4,
    BSP_ERR_NOT_FOUND     = -5,
    BSP_ERR_NO_MEM        = -6,
    BSP_ERR_TIMEOUT       = -7,
    BSP_ERR_BUSY          = -8,
    BSP_ERR_IO            = -9,
    BSP_ERR_ABORTED       = -10
} bsp_err_t;

#ifdef ESP_PLATFORM
static inline bsp_err_t bsp_err_from_esp(esp_err_t err) {
    switch (err) {
        case ESP_OK:                return BSP_OK;
        case ESP_ERR_INVALID_ARG:   return BSP_ERR_INVALID_ARG;
        case ESP_ERR_INVALID_STATE: return BSP_ERR_INVALID_STATE;
        case ESP_ERR_NOT_SUPPORTED: return BSP_ERR_NOT_SUPPORTED;
        case ESP_ERR_NOT_FOUND:     return BSP_ERR_NOT_FOUND;
        case ESP_ERR_NO_MEM:        return BSP_ERR_NO_MEM;
        case ESP_ERR_TIMEOUT:       return BSP_ERR_TIMEOUT;
        default:                    return BSP_ERR_FAIL;
    }
}
#endif

#ifdef __cplusplus
}
#endif

#endif /* EINK_BSP_TYPES_H */
```

---

### 2.1 `bsp_profile.h` — 板卡硬件档案与 Flash 总线门闩

**职责**：声明板卡的纯硬件事实与能力位图，并提供供 `main/` `FlashAccessGuard` 调用的向下总线排空门闩（维持 `Flash -> I2C -> NVS` 锁序而不产生反向依赖）。  
**不负责**：阅读字号、页边距、默认语言、热点前缀、USB 厂商名、无操作休眠超时等产品级默认值（全部留在 `main/`）。

```c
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
```

---

### 2.2 `bsp_display.h` — 显示驱动抽象（`DisplayDriver`）

**职责**：抹平 SPI 屏控（SSD1677 / UC8179 / SSD2677）与并行直驱（EPDiy / 自研 `esp_lcd`）差异，对外暴露统一帧缓冲格式、刷新语义、能力描述符、异步等待与可选温度/VCOM 硬件接口。  
**不负责**：周期全刷计数策略、LVGL 适配、翻页动画编排、用户刷新档位与 VCOM 校准值的 NVS 持久化。

```c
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
```

---

### 2.3 `bsp_input.h` — 物理输入归一化（`Input`）

**职责**：将 GPIO 按键、IO 扩展器按键（TCA9555/PCA9555）、ADC 电阻梯按键、电容触摸（CST816S / FT6336U / GT911）与盖板屏外虚拟键统一归一化为标准物理边沿事件。  
**坐标系与盖板键硬契约**：
- `touch.x / touch.y` 必须已校正到与 `bsp_display` 一致的完整默认竖屏坐标系（`0 .. panel.width - 1`、`0 .. panel.height - 1`），不含 UI 边距内缩；
- 触控盖板屏外虚拟键（如 397 `y=900`、470 `y=1600±30`）必须在 BSP 触摸驱动内部映射为 `BSP_INPUT_EVENT_KEY`（`BSP_KEY_COVER_HOME / PREV / NEXT`），**严禁**同时作为越界 `BSP_INPUT_EVENT_TOUCH` 透出；
- 回调 `bsp_input_event_cb_t` **恒在普通任务上下文调用（非 ISR）**，调用方只做入队/唤醒，不得在回调内执行长 I/O。

**不负责**：长按/双击/滑动手势识别、按画面旋转重映射按键、BLE 翻页器与用户自定义键位。

```c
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
```

---

### 2.4 `bsp_power.h` — 供电、休眠、电量与关机（`Power`）

**职责**：封装芯片级唤醒差异（`SOC_PM_SUPPORT_EXT1_WAKEUP` / `SOC_GPIO_SUPPORT_DEEPSLEEP_WAKEUP` 与 S31 PMU 睡眠适配）、板级供电轨控制、硬件关机准备与关机脉冲、电池电量/充电芯片读取与 CPU 定频。  
**不负责**：无操作超时计时、Wi-Fi 保网宽限、待机画面渲染、业务休眠投票与网络启停（保留在 `main/sysmgmt/power/`）。

```c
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
```

---

## 3. 可选扩展契约（按硬件能力挂载）

不具备对应硬件的板卡，`bsp_<subsys>_get()` 返回 `NULL` 且 `bsp_board_profile_t::caps` 对应位为 `0`。

### 3.1 `bsp_frontlight.h` — 纯硬件前光输出

仅负责 PWM / I2C 占空比与硬件安全上限（`frontlight_max_duty_pct`）；亮度渐变定时器、档位映射与 NVS 持久化保留在 `main/`。

```c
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
```

### 3.2 `bsp_storage.h` — SD 块设备挂载、停放与 USB MSC

**与 `main/` `SdAccessTransaction` 的硬边界**：
- **`eink_bsp` 负责**：SDMMC/SDSPI 主机初始化、卡槽检测、FAT VFS 挂载/卸载、浅睡引脚停放与供电恢复、TinyUSB MSC 块设备挂载/解除；**不感知** `.ikb`/`.ikc`/WeRead/日志目录布局。
- **`main/` 负责**：`SdAccessTransaction` / `SdAccessTransition`（以及链接器 `--wrap=f_open...` 准入拦截）、打开句柄计数、挂载代次递增与 `ibreader` PAL 的 `detach_all / reattach_all`。
- **调用前置硬条件**：`main/` 在调用 `unmount`、`park_for_sleep` 或 `usb_msc_enable` 之前，**必须**先完成事务排空并保证打开文件/目录句柄数为 `0`（`SdAccessIsIdle() == true`）。

```c
#ifndef EINK_BSP_STORAGE_H
#define EINK_BSP_STORAGE_H

#include "bsp_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const char *mount_point;      /* 如 "/sdcard" */
    uint8_t     max_open_files;   /* 0 表示采用驱动默认（建议 >= 8） */
    bool        format_if_failed; /* 默认 false，严禁静默格式化用户卡 */
} bsp_storage_mount_cfg_t;

typedef struct bsp_storage_ops {
    bsp_err_t (*mount)(void *ctx, const bsp_storage_mount_cfg_t *cfg);
    bsp_err_t (*unmount)(void *ctx);
    bool      (*is_mounted)(void *ctx);
    bool      (*is_card_present)(void *ctx);

    /** 浅睡卸卡与引脚停放（幂等；调用前须保证零打开句柄）。 */
    bsp_err_t (*park_for_sleep)(void *ctx);
    /** 唤醒后恢复 SD 总线与重新挂载（失败返回具体错误码，供上层 Fail-Closed 保护）。 */
    bsp_err_t (*restore_from_sleep)(void *ctx);

    /* ---- 可选 USB MSC 钩子（无 BSP_CAP_USB_MSC 时置 NULL） ---- */
    /** 将 SD 块设备交出给 USB 主机（调用前须已卸载本地 VFS）。 */
    bsp_err_t (*usb_msc_enable)(void *ctx);
    /** 退出 USB 虚拟 U 盘并收回块设备（调用后由上层重新 mount()）。 */
    bsp_err_t (*usb_msc_disable)(void *ctx);
    bool      (*is_usb_msc_active)(void *ctx);
} bsp_storage_ops_t;

typedef struct {
    const bsp_storage_ops_t *ops;
    void                    *ctx;
} bsp_storage_t;

/** 无 SD 卡槽板卡返回 NULL。 */
bsp_storage_t *bsp_storage_get(void);

#ifdef __cplusplus
}
#endif

#endif /* EINK_BSP_STORAGE_H */
```

### 3.3 其他低频可选硬件扩展（保留演进位）

若具体板卡需要震动马达（`BSP_CAP_HAPTIC`）、外部 RTC（`BSP_CAP_RTC`）或加速度计（`BSP_CAP_IMU`），遵循相同极简风格新增独立头文件，不支持的板卡返回 `NULL`：
- `bsp_haptics.h`：`pulse_ms(ctx, uint16_t ms)` / `stop(ctx)`；
- `bsp_rtc.h`：`get_unix_time(ctx, int64_t *out_sec)` / `set_unix_time(ctx, int64_t sec)`；
- `bsp_imu.h`：`read_accel_mg(ctx, int16_t *x, int16_t *y, int16_t *z)` / `set_wake_on_motion(ctx, bool enable)`。

### 3.3 `bsp_audio.h` — 喇叭

只负责 I2S 与功放开关。采样率转换、音量、何时开关由上层决定；470 的音频芯片要先经串口切到本地喇叭模式，串口与校准值存取共用，也由上层负责。

```c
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
```

---

## 4. 生命周期时序与线程安全契约

### 4.1 冷启动与待机/唤醒标准调用序

```mermaid
sequenceDiagram
    participant Main as main/ (sysmgmt + PAL)
    participant Pwr as bsp_power
    participant Brd as bsp_board / bus
    participant Sto as bsp_storage
    participant Dsp as bsp_display
    participant Inp as bsp_input
    participant FL  as bsp_frontlight

    Note over Main,FL: 1. 冷启动初始化序
    Main->>Pwr: boot_prepare()
    Main->>Brd: bsp_board_init()
    Main->>Dsp: init()
    Main->>Inp: init(cb, ctx)
    Main->>FL: init() (if present)
    Main->>Sto: mount(cfg) (if present)

    Note over Main,FL: 2. 进入浅睡（Standby）
    Main->>Main: PauseViews -> ibr_shell_suspend -> SdAccessQuiesce (0 open handles)
    Main->>Sto: park_for_sleep()
    Main->>FL: force_off()
    Main->>Inp: sleep()
    Main->>Dsp: sleep()
    Main->>Pwr: prepare_light_sleep()
    Main->>Pwr: enter_light_sleep(max_us, sleep_cancelled_cb, ctx)

    Note over Main,FL: 3. 唤醒恢复（Fail-Closed）
    Main->>Pwr: resume_from_sleep()
    Main->>Dsp: wake()
    Main->>Inp: wake() + take_wake_key_mask()
    Main->>Sto: restore_from_sleep()
    alt 挂载成功
        Main->>Main: SdAccessSetMounted(true) -> SdAccessResume -> ibr_shell_resume()
    else 挂载失败
        Main->>Main: 保持挂起 & pending_fs_reattach=true（零读卡）
    end
```

### 4.2 并发与锁序硬约定

1. **锁序红线**：全局固定为 `FlashCacheGuard -> bsp_bus_quiesce_for_flash(true) -> NVS / Flash`，严禁在持有 `eink_bsp` 内部总线锁时回调进入 `main/` 执行 NVS/Flash 或长时间阻塞操作。
2. **主线程与后台任务并发**：
   - `bsp_display` 的 `submit / wait / sleep / wake` 由 `main/` 显示任务/渲染线程串行化，或由驱动内部互斥锁保护；
   - `bsp_power->read_battery()` 允许从监控任务与 UI 线程安全调用（内部通过共享 I2C 锁序列化）；
   - `bsp_input` 回调不得在 ISR 中触发，且 `set_sampling_paused(true/false)` 支持嵌套计数。

---

## 5. ESP-IDF 两阶段构建机制与新增非 Metalio 板卡流程

### 5.1 两阶段组件展开规则（适配 `CMAKE_BUILD_EARLY_EXPANSION`）

ESP-IDF 配置期会运行 `CMakeLists.txt` 两遍，因此 `components/eink_bsp/CMakeLists.txt` 必须遵循两阶段契约：

1. 每块板卡在 `components/eink_bsp/boards/<board>/board.cmake` 中纯声明式定义以下变量：
   - `BSP_BOARD_TARGET`（如 `esp32s3`、`esp32s31`）
   - `BSP_BOARD_SRCS`（仅含本板实际使用的 `board_profile.c` 与驱动文件，做到未选中的驱动**零编译**）
   - `BSP_BOARD_REQUIRES`（本板所需的 ESP-IDF 硬件组件）
   - `BSP_BOARD_LDFRAGMENTS`（可选，如 S31 共享 I2C IRAM 段 `drivers/bus/i2c_critical.lf`）
   - `BSP_BOARD_SOC_HOOKS`（可选，如 `soc/esp32s31/s31_sleep_sdk.cmake`）
2. **Pass 1（`CMAKE_BUILD_EARLY_EXPANSION = TRUE`）**：此时 Kconfig 尚未展开；若构建命令显式传入 `-DBSP_BOARD=<board>`，仅加载该板 `BSP_BOARD_REQUIRES`，否则汇总 `BSP_BOARD_TARGET == IDF_TARGET` 对应板卡的 `BSP_BOARD_REQUIRES` 集合注册给 IDF 组件扫描器。
3. **Pass 2（正常配置期）**：按 Kconfig 选中的 `CONFIG_BSP_BOARD_*` 加载对应 `board.cmake`，仅编译该板的 `BSP_BOARD_SRCS`，校验 `IDF_TARGET == BSP_BOARD_TARGET`，并挂载其 `LDFRAGMENTS` 与 `SOC_HOOKS`。
4. **`tools/firmware/build_board.py`**：从 `components/eink_bsp/boards/<board>/sdkconfig.defaults` 自动发现板卡并透传 `-DBSP_BOARD=<board>`，消除新增板卡时对根 `CMakeLists.txt` 和 `build_board.py` 的硬编码修改。

### 5.2 新增一块非 Metalio 板卡的标准 4 步（不改 `main/` 业务代码）

适配一块新墨水屏板卡（例如 Waveshare 3.97 / Seeed Sticky / X4 Pro / 通用 ESP32-S3 SPI 墨水屏）仅需 4 步：

1. 在 `components/eink_bsp/Kconfig` 新增一个 `BSP_BOARD_<NAME>` 选项（绑定 `depends on IDF_TARGET_*`）；
2. 在 `components/eink_bsp/boards/<name>/` 新增 `board.cmake`、`sdkconfig.defaults` 与 `board_profile.c`（声明引脚、几何、`caps` 与复用 `drivers/display/ssd1677` 等已有驱动）；
3. 若带有尚未收录的外设芯片（如 GT911 触摸或 AXP2101 PMIC），在 `components/eink_bsp/drivers/` 下补一个独立驱动并在该板 `board.cmake` 按需引入；
4. 直接运行 `python3 tools/firmware/build_board.py <name>` 完成编译烧录——无前光、无触摸、无 VCOM、无 USB MSC 的界面与策略由 `bsp_has_cap()` 与 `bsp_display_caps_t` 自动收敛，**`main/` 业务代码零改动**。

---

## 6. 渐进迁移映射与 CI 自动化门禁

### 6.1 存量 `main/boards/` 模块去向表（零破坏分步切换）

| 现有路径（`main/boards/`） | 目标归属 | 说明 |
|---|---|---|
| `boards/metalio-e-ink*/config.h`（硬件引脚/几何/电气常量） | `components/eink_bsp/boards/<board>/` | 拆离为纯硬件事实；阅读字号/边距/语言/SSID/USB 文案迁回 `main/` |
| `boards/common/bus/i2c/*`、`i2c_critical.lf` | `components/eink_bsp/drivers/bus/` | 暴露 `bsp_bus_quiesce_for_flash()` 给 `main/` `FlashAccessGuard` |
| `boards/common/power/s31_sleep/*` | `components/eink_bsp/soc/esp32s31/` | 芯片级 PMU PSRAM 时钟交接与睡眠包装 |
| `boards/common/display/{ssd1677,epdiy}/` | `components/eink_bsp/drivers/display/` | 实现 `bsp_display_ops_t`；`epdiy` 标注 `LGPL-3.0` 按需编译 |
| `boards/common/display/frontlight.cc`（硬件 PWM 部分） | `components/eink_bsp/drivers/frontlight/` | 渐变定时器与 NVS 偏好拆留 `main/sysmgmt/` |
| `boards/common/input/{buttons,touch}/`、`io/{tca95xx,pca9555}` | `components/eink_bsp/drivers/{touch,io_expander}/` | 盖板虚拟键归一化到 `BSP_KEY_COVER_*`；移除默认内嵌 `ft6336u_v04_app.bin` |
| `boards/common/power/{power_hw,topology,battery_gauge,cx25601n}` | `components/eink_bsp/drivers/power/` | 剥离功放/蜂窝/蓝牙/网络回调后实现 `bsp_power_ops_t` |
| `boards/common/storage/{sdmmc,SdCardManager,usb_virtual_disk}`（块设备/VFS 部分） | `components/eink_bsp/drivers/storage/` | `sd_access.cc`、`nvs_access.cc`、`flash_access.cc`、`sd_log_writer.cc`、`wifi_config_storage.cc` 留在 `main/infra` 或 `main/sysmgmt` |
| `boards/common/board/{board,wifi_board,dual_network_board}` | 逐步迁入 `main/sysmgmt/` 并瘦身 | 剥离音频/摄像头/蜂窝虚接口；保留网络与系统管理 |
| `boards/common/{audio,camera,bluetooth/bt_*,board/nt26_board,board/uart_eth_modem}` | **Track C 删除** | 随 Metalio 原厂业务清理一并退役（`ble_page_turner` 若保留则迁 `main/sysmgmt/input/`） |

### 6.2 CI 与构建硬门禁（扩展 `tools/checks/check_dependencies.py`）

1. **`eink_bsp` 零逆向依赖**：扫描 `components/eink_bsp/**/*.{c,cc,h,hpp}`，对 `main/*`、`lvgl*`、`external/*`、`nvs*`、`esp_wifi*`、`esp_http*`、`esp_bt*` 以及 `CONFIG_METALIO_*` / `CONFIG_PRODUCT_*` 实行 **0 白名单**硬拦截；
2. **`main/` 板型/屏控宏清零追踪**：检测 `main/` 中所有 `CONFIG_BOARD_TYPE_*` 与 `CONFIG_DISPLAY_BACKEND_*`，迁移期间用显式收敛清单锁定上限，禁止新增，直至归零；
3. **纯 C11 与 C++20 宿主头文件自检**：在 Host（无 ESP-IDF）执行 `cc -std=c11 -Wall -Wextra -Werror -Wpedantic -fsyntax-only` 与 `c++ -std=c++20 -Wall -Wextra -Werror -fsyntax-only` 检验全部 `components/eink_bsp/include/*.h`；
4. **多目标构建不回退**：每次迁移提交均须通过 `check_dependencies.py`、`test_eink_pal_integration.py` 以及 `470` / `470-reader` / `470-reader-single` / `397-reader`（及验证板）完整构建。
