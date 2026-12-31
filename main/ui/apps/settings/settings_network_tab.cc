#include <atomic>
#include <optional>
#include <esp_log.h>
#include <wifi_station.h>
#include "assets/lang_config.h"
#include "assets/lang_network.h"
#include "assets/lang_screen.h"
#include "boards/common/board/board.h"
#include "business/network/network_settings.h"
#include "sysmgmt/power/policy/power_policy.h"
#include "sysmgmt/tasks/task_executor.h"
#include "ui/apps/settings/settings_common.h"
#include "ui/apps/settings/settings_network_tab.h"
#include "ui/common/runtime/page_lifecycle.h"
#include "ui/common/widgets/screen_common.h"

struct SettingsNetworkTabUi {
    lv_obj_t* power_btn = nullptr;
    int power_state = -1;
};

static SettingsNetworkTabUi s_ui;
static UiPageLifecycle s_page;
static uint32_t s_power_update_ms = 0;

static UiPageLifecycle s_connection_page;
static std::optional<PowerNeedHold> s_connection_hold;
static std::atomic<bool> s_connection_active{false};
static std::atomic<bool> s_retry_queued{false};

static bool NeedsReconnect() {
    auto& board = Board::GetInstance();
    if (board.IsNetworkReady() || board.IsWifiConfigMode()) {
        return false;
    }
    auto& wifi = WifiStation::GetInstance();
    return wifi.IsUserEnabled() && !NetworkSwitchBusy(NetworkWifiGetSwitchState()) && !wifi.IsLinkInProgress();
}

static void RetryConnection() {
    if (!NeedsReconnect() || s_retry_queued.exchange(true)) {
        return;
    }
    const auto generation = s_connection_page.Generation();
    if (!TaskExecutor::Schedule([generation] {
            s_retry_queued = false;
            if (!s_connection_active || !s_connection_page.IsCurrent(generation) || !NeedsReconnect()) {
                return;
            }
            Board::GetInstance().EnsureNetworkReady(500);
        }, TaskDomain::Network)) {
        s_retry_queued = false;
        ESP_LOGW("SettingsNetwork", "Reconnect scheduling failed");
    }
}

static void ReleaseConnection() {
    s_connection_active = false;
    s_connection_hold.reset();
}

static void KeepConnection() {
    if (!s_connection_hold) {
        s_connection_hold.emplace(PowerNeed::ForegroundNetwork);
    }
    s_connection_active = true;
    RetryConnection();
}

static void OnConnectionPower(UiPagePowerEvent event) {
    if (event == UiPagePowerEvent::PauseViews) {
        ReleaseConnection();
    } else if (event == UiPagePowerEvent::ResumeViews) {
        KeepConnection();
    }
}

static void RefreshNetworkPower() {
    if (!s_ui.power_btn) {
        return;
    }
    const auto phase = NetworkWifiGetSwitchState();
    const bool enabled = WifiStation::GetInstance().IsUserEnabled();
    const bool busy = NetworkSwitchBusy(phase);
    const int state = static_cast<int>(phase) * 4 + enabled * 2 + busy;
    if (state == s_ui.power_state) {
        return;
    }
    s_ui.power_state = state;
    lv_obj_set_state(s_ui.power_btn, LV_STATE_CHECKED, enabled);
    lv_obj_set_state(s_ui.power_btn, LV_STATE_DISABLED, busy);
    if (phase == NetworkSwitchState::kFailed) {
        ScreenShowToast(LangString_QUICK_FAILED);
    }
}

static void OnNetworkPowerClicked(lv_event_t*) {
    s_ui.power_state = -1;
    NetworkWifiToggle();
    RefreshNetworkPower();
}

static void PollNetworkSettings() {
    const auto now = lv_tick_get();
    if (now - s_power_update_ms >= 500) {
        s_power_update_ms = now;
        RefreshNetworkPower();
    }
}

void SettingsNetworkTab_BuildWifi(lv_obj_t* page) {
    s_ui = {};
    s_page.Bind(page, {PollNetworkSettings, nullptr, SettingsNetworkTab_Reset, 100}, true);
    s_ui.power_btn = SettingsCreateToggle(page, LangString_COMMON_WIFI, OnNetworkPowerClicked);
    RefreshNetworkPower();
}

void SettingsNetworkTab_Reset() {
    s_page.Unbind();
    s_ui = {};
}

std::string SettingsNetworkTab_Status(bool /*cellular*/) {
    auto& wifi = WifiStation::GetInstance();
    auto ssid = wifi.IsConnected() ? wifi.GetSsid() : std::string{};
    if (ssid.empty()) {
        return LangString_SETTINGS_NOT_CONNECTED;
    }
    return ssid;
}

bool SettingsNetworkTab_IsCellular() {
    return false;
}

void SettingsNetworkTab_KeepConnected(lv_obj_t* owner) {
    s_connection_page.Bind(owner, {RetryConnection, OnConnectionPower, ReleaseConnection, 10000}, true);
    KeepConnection();
}
