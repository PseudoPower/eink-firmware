#include <cstdio>
#include <ctime>
#include "assets/lang_config.h"
#include "assets/lang_screen.h"
#include "boards/common/board/board.h"
#include "sysmgmt/system_state.h"
#include "ui/common/drawing/display.h"
#include "ui/common/runtime/standby_presentation.h"
#include "ui/common/drawing/rendering/system_notice.h"

void UiShowSystemAlert(const char* status, const char* message, const char* emotion) {
    auto display = Board::GetInstance().GetDisplay();
    display->SetStatus(status);
    display->SetEmotion(emotion);
    display->SetChatMessage("system", message);
}

void UiRestoreIdleStatus() {
    auto display = Board::GetInstance().GetDisplay();
    if (!display->AllowsIdleStatusClock()) {
        const char* text = display->GetIdleStatusFixedText();
        display->SetStatus((text != nullptr && text[0] != '\0') ? text : LangString_STANDBY);
        return;
    }

    time_t now = time(nullptr);
    struct tm tm_info = {};
    if (localtime_r(&now, &tm_info) != nullptr && tm_info.tm_year >= (2025 - 1900)) {
        char time_str[16];
        strftime(time_str, sizeof(time_str), "%H:%M", &tm_info);
        display->SetStatus(time_str);
    } else {
        display->SetStatus("--:--");
    }
}

void UiDismissSystemAlert() {
    if (SystemState::GetInstance().Device() == kDeviceStateIdle) {
        auto display = Board::GetInstance().GetDisplay();
        UiRestoreIdleStatus();
        display->SetEmotion("neutral");
        display->SetChatMessage("system", "");
    }
}

void UiRestoreProvisioningStatus() {
    const auto state = SystemState::GetInstance().Device();
    if (state != kDeviceStateWifiConfiguring && state != kDeviceStateActivating) {
        return;
    }
    auto* display = Board::GetInstance().GetDisplay();
    if (display == nullptr) {
        return;
    }
    if (state == kDeviceStateWifiConfiguring) {
        display->SetStatus(LangString_WIFI_CONFIG_MODE);
        display->SetEmotion("gear");
        display->SetChatMessage("system", LangString_NEED_WIFI_CFG);
        return;
    }
    display->SetStatus(LangString_CHECKING_NEW_VERSION);
    display->SetEmotion("neutral");
}
