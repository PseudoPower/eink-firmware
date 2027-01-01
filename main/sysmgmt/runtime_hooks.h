#pragma once

#include <cstdint>

// 系统管理层对运行时（界面、网络装配）的全部需求。sysmgmt/ 只经由本表调用上层，
// 不包含 ui/、boards/common/board/ 与 business/ 的头文件，LEGACY 与 CARTOS 各提供一份实现。

/** @brief 显示提交计数，用于判断唤醒首帧是否已经落墨。 */
struct RuntimeFrameStats {
    uint32_t submitted = 0;  // 已提交次数
    uint32_t completed = 0;  // 已完成次数
    uint32_t errors = 0;     // 失败次数
    int last_error = 0;      // 最近错误码
    bool busy = false;       // 正在刷新
};

enum class RuntimeUpdateSource {
    Online,  // 启动检查发现的在线版本
    SdCard,  // SD 卡上的固件包，没有新版本号
};

enum class RuntimeUpdateChoice {
    Failed,  // 界面未能创建或被关闭，不能当成用户选择
    Upgrade,
    IgnorePersist,
    RemindLater,
};

struct RuntimeLifecycleHooks {
    /* 投递到界面线程，队列满时返回 false。urgent 用于待机、唤醒与关机。 */
    bool (*post_to_ui)(void (*fn)(void*), void* arg, bool urgent);

    /* ---- 待机画面。标注“任意线程”以外的函数都在界面线程调用。 ---- */
    void (*standby_show)();
    bool (*standby_is_shown)();        // 任意线程
    bool (*standby_is_painted)();      // 任意线程：画面内容已就绪
    bool (*standby_freeze)();          // 电源任务：推白定格，成功后才能浅睡
    void (*standby_request_wake)();    // 任意线程：请求保留到硬件恢复完成
    bool (*standby_wake_requested)();  // 任意线程
    void (*standby_finish_wake)();     // 硬件与 SD 恢复后关闭待机画面

    /* ---- 待机前后的业务。都在界面线程，按此顺序调用。 ---- */
    void (*on_stop_transfers)();     // 显示待机画面之前
    void (*on_prepare_standby)();    // 准备待机底图
    void (*on_pause_activities)();   // SD 准入仍然开放，此时应停止读写
    void (*on_storage_closed)();     // SD 准入已经关闭
    void (*on_standby_dismissed)();  // SD 已恢复，待机画面已卸载
    void (*on_resume_activities)();
    void (*on_resume_views)();
    void (*on_resume_finished)();

    /* ---- 关机。由关机任务调用，不在界面线程。 ---- */
    void (*cancel_pending_work)();
    bool (*has_pending_work)();                    // 只读原子量
    bool (*on_paint_shutdown)();                   // 画面已落墨时返回 true，失败会重试
    bool (*on_paint_battery_shutdown)(bool low_voltage);
    void (*on_power_off_failed)();                 // 界面线程：恢复输入与首页

    /* ---- 显示与网络状态。任意线程。 ---- */
    RuntimeFrameStats (*frame_stats)();
    void (*on_network_changed)();
    void (*on_provisioning_restored)();  // 界面线程：恢复配网或激活提示
    void (*cancel_log_upload)();

    bool (*network_is_ready)();
    bool (*network_ensure_ready)();   // 阻塞等待连接
    bool (*network_is_configuring)(); // SoftAP 配网中，没有互联网
    bool (*provisioning_is_open)();   // 配网流程尚未完全退出
    void (*provisioning_close)();
    void (*on_network_time_synced)();

    /* ---- 触摸芯片。由电源策略调用，不支持时返回 false。 ---- */
    bool (*touch_sleep)();
    bool (*touch_wake)();

    /* ---- 固件升级。由升级任务调用。 ---- */
    void (*show_alert)(const char* status, const char* message, const char* icon);
    void (*on_update_checking)();
    RuntimeUpdateChoice (*confirm_update)(const char* current, const char* next, RuntimeUpdateSource source);  // 阻塞
    bool (*update_begin)(const char* current, const char* next);  // 首帧超时返回 false，输入仍保持锁定
    void (*update_progress)(int percent);
    void (*update_hint)(const char* hint);
    void (*update_end)();  // 失败时关闭升级页并解锁输入
};

/** @brief 绑定实现，启动时在其他系统管理接口之前调用一次。缺少任何一项都会中止启动。 */
void RuntimeHooksInstall(const RuntimeLifecycleHooks& hooks);

/** @brief 读取已绑定的实现。 */
const RuntimeLifecycleHooks& RuntimeHooks();
