#pragma once

#include <atomic>
#include <cstdint>
#include <memory>

enum class NetworkType {
    WIFI,
    CELLULAR,
};

enum class NetworkSwitchState { kIdle, kEnabling, kDisabling, kFailed };

inline bool NetworkSwitchBusy(NetworkSwitchState state) {
    return state == NetworkSwitchState::kEnabling || state == NetworkSwitchState::kDisabling;
}

enum class NetworkSignalKind {
    Unsupported,
    WifiDisconnected,
    WifiReadFailed,
    WifiSignal,
};

struct NetworkSignalResult {
    std::atomic<bool> completed{false};
    NetworkSignalKind kind = NetworkSignalKind::Unsupported;
    int strength = 0;  // Wi-Fi RSSI
};

/** @brief 查询当前板卡使用的网络类型（纯 Wi-Fi 固件固定返回 WIFI）。 */
NetworkType NetworkSettingsCurrentType();

/** @brief 查询当前网络是否具备 SIM 控制能力（纯 Wi-Fi 固件恒为 false）。 */
bool NetworkSettingsSupportsSim();

/** @brief 查询设备是否具备蜂窝硬件（纯 Wi-Fi 固件恒为 false）。 */
bool NetworkSettingsSupportsCellular();

/** @brief 在网络控制通道采样当前 Wi-Fi 信号，失败返回空。 */
std::shared_ptr<const NetworkSignalResult> NetworkSettingsSampleSignal(bool cellular_only = false);

/** @brief 查询设置页与快捷面板共用的 Wi-Fi 开关状态。 */
NetworkSwitchState NetworkWifiGetSwitchState();

/** @brief 异步切换并保存 Wi-Fi 开关，执行期间忽略重复点击。 */
void NetworkWifiToggle();
