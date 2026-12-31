/*
 * 低功耗硬件操作（PA / CPU / 供电 / 引脚保持 / 唤醒）。
 * 核心硬件机制委派 eink_bsp (bsp_power_get())，此处保留原厂 PA/蜂窝/蓝牙/网络协作适配层。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <esp_err.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    void (*prepare_network_power_off)(void);       // 共享供电切断前停止联网设备
    void (*network_power_restored)(bool recover);  // 恢复设备状态，可选异步联网
    void (*resume_network)(void);                  // 不改变供电状态，仅恢复联网
    bool (*sleep_cancelled)(void);                 // 业务尚未归还资源或存在唤醒请求
} PowerHardwareCallbacks;

/** @brief 启动时绑定系统协作回调并注册当前板型过渡钩子，须早于板级构造及后台任务启动。 */
void power_hw_configure(const PowerHardwareCallbacks* callbacks);

/** @brief 由所选板级拓扑实现：向 eink_bsp 登记 Wave 5.2 过渡钩子。 */
void power_hw_register_topology_hooks(void);

/** @brief 通知系统在共享电源仍有效时停止联网设备。 */
void power_hw_network_prepare_off(void);

/** @brief 通知系统共享供电已恢复。 */
void power_hw_network_restored(bool recover);

/** @brief 请求恢复联网，不重新登记硬件上电时间。 */
void power_hw_network_resume(void);

/** @brief 查询系统是否取消本次入睡，未配置时禁止入睡。 */
bool power_hw_sleep_cancelled(void);

/** @brief 恢复关机绘制所需的本板硬件供电（委派 bsp_power_get()->ops->prepare_power_off）。 */
esp_err_t power_hw_prepare_power_off(void);

/** @brief 执行一次本板关机脉冲（委派 bsp_power_get()->ops->power_off）。 */
esp_err_t power_hw_power_off_pulse(void);

/** @brief 初始化当前板型的浅睡依赖，启动时调用一次。 */
esp_err_t power_hw_sleep_init(void);

/** @brief 外设初始化前记录复位状态并恢复本板启动所需的引脚保持（委派 bsp_power_get()->ops->boot_prepare）。 */
void power_hw_boot_prepare(void);

/** @brief 在USB枚举后补发启动诊断，由策略节拍调用 */
void power_hw_report_sleep_reset(void);

/** @brief 开关功放 PA */
esp_err_t power_hw_pa_set(bool on);

/** @brief 切换功放输入通路 */
esp_err_t power_hw_cellular_voice_route_set(bool cellular);

/** @brief 请求板级蓝牙电源复位；共享电源无法安全复位时返回不支持 */
esp_err_t power_hw_bt_power_reset(void);

/** @brief 设置网络电源策略状态，由板级实现处理共享电源约束 */
esp_err_t power_hw_main_rail_set(bool on);

/** @brief MAIN_PWR 是否处于策略认定的上电态 */
bool power_hw_main_rail_is_on(void);

/** @brief 查询共享电源状态是否已由板级确认 */
bool power_hw_main_rail_is_known(void);

/** @brief CPU 定频（MHz）（委派 bsp_power_get()->ops->set_cpu_freq_mhz）。 */
esp_err_t power_hw_cpu_freq_set(int mhz);

/** @brief 读取当前硬件 CPU 频率，单位 MHz（委派 bsp_power_get()->ops->get_cpu_freq_mhz）。 */
int power_hw_cpu_freq_get(void);

/** @brief 使用当前板型的唤醒输入阻塞浅睡一次（委派 bsp_power_get()->ops->enter_light_sleep）。 */
esp_err_t power_hw_light_sleep_once(uint64_t max_sleep_us);

/** @brief SD访问排空后卸载并执行板级停放，重复调用无副作用 */
esp_err_t power_hw_sd_park(void);

/** @brief 恢复已休眠的 SD 和串口；日志在退出待机后恢复。 */
esp_err_t power_hw_sd_restore(void);

/** @brief 待机画面完成后停放板级外设与电源，可重试（委派 bsp_power_get()->ops->prepare_light_sleep）。 */
esp_err_t power_hw_standby_rails_park(void);

/** @brief 恢复待机关闭的外设电源并恢复屏总线（委派 bsp_power_get()->ops->resume_from_sleep）。 */
esp_err_t power_hw_standby_rails_restore(void);

/** @brief 领取实体按键唤醒锁存，位序与 InputKey 一致。 */
uint32_t power_hw_take_key_wake_latch(void);

#ifdef __cplusplus
}
#endif
