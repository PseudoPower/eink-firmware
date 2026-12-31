#include <atomic>
#include <new>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <wifi_station.h>
#include "network_settings.h"
#include "wifi_setup.h"
#include "business/transfer/ap_transfer.h"
#include "infra/storage/settings.h"
#include "sysmgmt/power/policy/power_policy.h"
#include "sysmgmt/tasks/task_executor.h"

static constexpr const char* TAG = "NetworkSettings";
static std::atomic<NetworkSwitchState> s_wifi_state{NetworkSwitchState::kIdle};

static bool BeginNetworkSwitch(std::atomic<NetworkSwitchState>& state, bool enabled) {
    auto current = state.load();
    const auto target = enabled ? NetworkSwitchState::kEnabling : NetworkSwitchState::kDisabling;
    return !NetworkSwitchBusy(current) && state.compare_exchange_strong(current, target);
}

NetworkType NetworkSettingsCurrentType() {
    return NetworkType::WIFI;
}

bool NetworkSettingsSupportsSim() {
    return false;
}

bool NetworkSettingsSupportsCellular() {
    return false;
}

std::shared_ptr<const NetworkSignalResult> NetworkSettingsSampleSignal(bool cellular_only) try {
    auto result = std::make_shared<NetworkSignalResult>();
    if (!TaskExecutor::Schedule([result, cellular_only] {
        try {
            if (!cellular_only) {
                auto& wifi = WifiStation::GetInstance();
                if (!wifi.IsConnected()) {
                    result->kind = NetworkSignalKind::WifiDisconnected;
                } else {
                    wifi_ap_record_t ap{};
                    if (wifi.TryGetApInfo(ap)) {
                        result->kind = NetworkSignalKind::WifiSignal;
                        result->strength = ap.rssi;
                    } else {
                        result->kind = NetworkSignalKind::WifiReadFailed;
                    }
                }
            }
        } catch (const std::bad_alloc&) {
            ESP_LOGW(TAG, "operation=sample_signal result=no_memory");
        }
        result->completed.store(true, std::memory_order_release);
    }, TaskDomain::Network)) {
        return {};
    }
    return result;
} catch (const std::bad_alloc&) {
    ESP_LOGW(TAG, "operation=sample_signal stage=submit result=no_memory");
    return {};
}

NetworkSwitchState NetworkWifiGetSwitchState() {
    return s_wifi_state.load(std::memory_order_acquire);
}

void NetworkWifiToggle() try {
    const bool enabled = !WifiStation::GetInstance().IsUserEnabled();
    if (!BeginNetworkSwitch(s_wifi_state, enabled)) {
        return;
    }
    if (TaskExecutor::Schedule([enabled] {
        esp_err_t error = ESP_FAIL;
        {
            PowerNeedHold hold(PowerNeed::OtaDownload);
            try {
                WifiSetupCloseCurrent(false);
                const auto deadline = esp_timer_get_time() + 30000000;
                while (!WifiSetupIsClosed() && esp_timer_get_time() < deadline) {
                    vTaskDelay(pdMS_TO_TICKS(20));
                }
                error = WifiSetupIsClosed() ? WifiStation::GetInstance().SetUserEnabled(enabled) : ESP_ERR_TIMEOUT;
                if (WifiStation::GetInstance().IsUserEnabled() == enabled) {
                    SettingsNotifyCommitted("wifi", "user_enabled");
                }
                if (error == ESP_OK && !enabled) {
                    ApTransferStop(false);
                }
                PowerPolicy::GetInstance().NotifyUserActivity();
                PowerPolicy::GetInstance().RequestReevaluate();
            } catch (const std::bad_alloc&) {
                error = ESP_ERR_NO_MEM;
            }
        }
        s_wifi_state.store(error == ESP_OK ? NetworkSwitchState::kIdle : NetworkSwitchState::kFailed,
                           std::memory_order_release);
        if (error != ESP_OK) {
            ESP_LOGW(TAG, "operation=wifi_switch result=failed error=%d", int(error));
        }
    }, TaskDomain::Network)) {
        return;
    }
    s_wifi_state.store(NetworkSwitchState::kFailed, std::memory_order_release);
} catch (const std::bad_alloc&) {
    s_wifi_state.store(NetworkSwitchState::kFailed, std::memory_order_release);
    ESP_LOGE(TAG, "operation=wifi_switch stage=submit result=no_memory");
}
