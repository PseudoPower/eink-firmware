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
