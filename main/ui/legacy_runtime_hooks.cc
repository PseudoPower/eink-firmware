#include "legacy_runtime_hooks.h"
#include "assets/lang_config.h"
#include "assets/lang_screen.h"
#include "boards/common/board/board.h"
#include "business/diagnostics/log_upload.h"
#include "business/network/wifi_setup.h"
#include "sysmgmt/runtime_hooks.h"
#include "ui/common/runtime/standby_presentation.h"
#include "ui/common/runtime/update_presentation.h"
#include "ui/common/drawing/adapter/epd_refresh.h"
#include "ui/common/drawing/adapter/lv_adapter_display.h"
#include "ui/common/drawing/display.h"
#include "ui/common/drawing/font/ttf_convert.h"
#include "ui/common/drawing/rendering/system_notice.h"
#include "ui/common/runtime/lvgl/ui_dispatch.h"

static bool PostToUi(void (*fn)(void*), void* arg, bool urgent) {
    return urgent ? ScreenLvAsyncUrgent(fn, arg) : ScreenLvAsync(fn, arg);
}

static void RefreshStatusBar() {
    if (auto* display = Board::GetInstance().GetDisplay()) {
        display->UpdateStatusBar(true);
    }
}

static RuntimeFrameStats FrameStats() {
    const auto stats = EpdGetStats();
    return {stats.submitted, stats.completed, stats.errors, stats.last_error, stats.busy};
}

static RuntimeUpdateChoice ConfirmUpdate(const char* current, const char* next, RuntimeUpdateSource source) {
    const auto mode = source == RuntimeUpdateSource::SdCard ? OtaConfirmDialog::Mode::Sd : OtaConfirmDialog::Mode::Boot;
    switch (OtaConfirmDialog::ShowBlocking(current, next, mode)) {
        case OtaConfirmDialog::Choice::Upgrade:
            return RuntimeUpdateChoice::Upgrade;
        case OtaConfirmDialog::Choice::IgnorePersist:
            return RuntimeUpdateChoice::IgnorePersist;
        case OtaConfirmDialog::Choice::RemindLater:
            return RuntimeUpdateChoice::RemindLater;
        case OtaConfirmDialog::Choice::Failed:
            break;
    }
    return RuntimeUpdateChoice::Failed;
}

const RuntimeLifecycleHooks& LegacyRuntimeHooks() {
    static const RuntimeLifecycleHooks hooks = {
        .post_to_ui = PostToUi,

        .standby_show = StandbyPresentation::Show,
        .standby_is_shown = StandbyPresentation::IsActive,
        .standby_is_painted = StandbyPresentation::IsPaintReady,
        .standby_freeze = StandbyPresentation::EnterEpdSleep,
        .standby_request_wake = [] { StandbyPresentation::RequestWake(); },
        .standby_wake_requested = StandbyPresentation::HasWakeRequest,
        .standby_finish_wake = StandbyPresentation::FinishWake,

        .on_stop_transfers = UiStopTransferForStandby,
        .on_prepare_standby = UiPrepareStandbyOverlay,
        .on_pause_activities =
            [] {
                UiPauseWallpaperDecode(true);
                UiPauseStandbyApplications();
            },
        .on_storage_closed = UiPauseStandbyViews,
        .on_standby_dismissed = UiResumeStandbyCalibration,
        .on_resume_activities = UiResumeStandbyApplications,
        .on_resume_views =
            [] {
                if (auto* display = LVAdapterDisplay::Instance()) {
                    display->UpdateStatusBar(true);
                }
                UiResumeStandbyViews();
            },
        .on_resume_finished = UiFinishStandbyResume,

        .cancel_pending_work = [] { TtfConvertCancel(); },
        .has_pending_work = [] { return TtfConvertBusy(); },
        .on_paint_shutdown =
            [] {
                auto* display = LVAdapterDisplay::Instance();
                return display != nullptr && display->ShowPoweredOffScreen();
            },
        .on_paint_battery_shutdown =
            [](bool low_voltage) {
                auto* display = LVAdapterDisplay::Instance();
                return display != nullptr && display->ShowLowBatteryShutdownNotice(low_voltage);
            },
        .on_power_off_failed = UiRollbackPowerOff,

        .frame_stats = FrameStats,
        .on_network_changed = RefreshStatusBar,
        .on_provisioning_restored = UiRestoreProvisioningStatus,
        .cancel_log_upload = [] { LogUploadCancel(); },

        .network_is_ready = [] { return Board::GetInstance().IsNetworkReady(); },
        .network_ensure_ready = [] { return Board::GetInstance().EnsureNetworkReady(); },
        .network_is_configuring = [] { return Board::GetInstance().IsWifiConfigMode(); },
        .provisioning_is_open = [] { return !WifiSetupIsClosed(); },
        .provisioning_close = [] { WifiSetupCloseCurrent(false); },
        .on_network_time_synced = [] { Board::GetInstance().OnNetworkTimeSynced(); },

        .touch_sleep = [] { return Board::GetInstance().TouchEnterSleep() == ESP_OK; },
        .touch_wake = [] { return Board::GetInstance().TouchWakeByReset() == ESP_OK; },

        .show_alert = UiShowSystemAlert,
        .on_update_checking = [] { Board::GetInstance().GetDisplay()->SetStatus(LangString_CHECKING_NEW_VERSION); },
        .confirm_update = ConfirmUpdate,
        .update_begin = OtaUpgradeScreen::Show,
        .update_progress = OtaUpgradeScreen::SetProgress,
        .update_hint = OtaUpgradeScreen::SetHint,
        .update_end = OtaUpgradeScreen::Dismiss,
    };
    return hooks;
}
