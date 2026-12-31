#pragma once

#include <cstddef>
#include <cstdint>
#include <lvgl.h>
#include "ui/common/drawing/display.h"
#include "ui/common/runtime/input/screen_gesture.h"
#include "ui/common/widgets/screen_common.h"

/**
 * @brief Backend-neutral LVGL display adapter interface implemented by both
 *        LvAdapterSsd1677 (SPI) and LvAdapterEpdiy (parallel).
 */
class LVAdapterDisplay : public Display {
public:
    /** @brief 获取当前活跃显示适配器实例。 */
    static LVAdapterDisplay* Instance();

    /** @brief 显示适配器是否可接受 UI 消息。 */
    virtual bool IsReady() const = 0;

    /** @brief 标记板级初始化完成并允许打开首屏。 */
    virtual void SetSystemReady() = 0;

    /** @brief 获取 UI 递归锁。 */
    bool LockUi(int timeout_ms) {
        return Lock(timeout_ms);
    }

    /** @brief 释放 UI 递归锁。 */
    void UnlockUi() {
        Unlock();
    }

    /** @brief 请求当前画面完整刷新。 */
    virtual void FullRefresh() = 0;

    /** @brief 切换流式绘制模式。 */
    virtual void SetStreamPaintMode(bool on) = 0;

    /** @brief 设置状态栏标题前缀；空指针或空串清除前缀。 */
    virtual void SetStatusTitlePrefix(const char* prefix) = 0;

    /** @brief 从 resources mmap 取资源指针。 */
    virtual bool TryGetResource(const char* name, const uint8_t** mem, size_t* size) const = 0;

    /** @brief 在后台显示低电量关机提示并等待物理完成。 */
    virtual bool ShowLowBatteryShutdownNotice(bool low_voltage) = 0;

    /** @brief 绑定状态栏控件。 */
    virtual void BindStatusBar(lv_obj_t* status, lv_obj_t* notification, lv_obj_t* network, lv_obj_t* battery,
                               lv_obj_t* battery_pct, lv_obj_t* mute) = 0;

    /** @brief 获取当前绑定的状态栏控件快照。 */
    virtual EpdStatusBar GetBoundStatusBar() const = 0;

    /** @brief 兼容旧参数顺序绑定状态栏控件。 */
    virtual void BindStatusWidgets(lv_obj_t* network, lv_obj_t* mute, lv_obj_t* battery, lv_obj_t* status,
                                   lv_obj_t* notification, lv_obj_t* low_battery_popup,
                                   lv_obj_t* battery_pct = nullptr) = 0;

    /** @brief 状态栏尚未绑定时排队通知（可选能力，默认 no-op）。 */
    virtual void QueueStatusNotification(const char* notification, int duration_ms = 60000) {
        (void)notification;
        (void)duration_ms;
    }

    /** @brief 标记下一次提交使用完整刷新。 */
    virtual void RequestFullOnNextCommit() = 0;

    /** @brief 请求下一帧完整刷新。 */
    virtual void RequestNextFullRefresh() = 0;

    /** @brief 进入待机前暂停物理提交并准备待机画面。 */
    virtual void BeginStandbyEnterPaint() = 0;

    /** @brief 准备待机/关机叠图底图。 */
    virtual void PrepareWallpaperOverlay() = 0;

    /** @brief 提交待机画面并冻结后续刷新。 */
    virtual bool ParkEpdForStandby() = 0;

    /** @brief 退出待机并解冻刷新。 */
    virtual void WakeEpdFromStandby() = 0;

    /** @brief 下一帧物理落墨后恢复前光。 */
    virtual void RequestRestoreFrontlightAfterCommit() = 0;

    /** @brief 待机期间暂停触摸等后台输入采集。 */
    virtual void PauseStandbyBackgroundWork() = 0;

    /** @brief 退出待机后恢复触摸等后台输入采集。 */
    virtual void ResumeStandbyBackgroundWork() = 0;

    /** @brief 显示关机画面并等待物理刷新完成。 */
    virtual bool ShowPoweredOffScreen() = 0;

    /** @brief 关机失败后恢复界面输入与刷新。 */
    virtual void CancelPowerOff() = 0;

    /** @brief 关机前令面板进入深度睡眠（不支持时 no-op）。 */
    virtual void SleepEpdForPowerOff() {}

    /** @brief 触摸唤醒后踢一次输入采样（无触摸或不支持时 no-op）。 */
    virtual void KickTouchInput() {}

    /** @brief 下一帧强制双平面局刷（仅支持双平面 SPI 后端覆写）。 */
    virtual void RequestDualPlanePartial() {}
};

/** @brief 查询屏内触点是否按下（无触摸或不支持时返回 false）。 */
bool TouchUiFingerIsDown();

/** @brief 查询尚未交付给 LVGL 的触摸边沿（无触摸或不支持时返回 false）。 */
bool TouchUiHasPendingEdges();

/** @brief 由活跃显示后端为通用 BSP 板创建显示实例。 */
Display* DisplaySetup_CreateForBsp(bool cellular_hardware);
