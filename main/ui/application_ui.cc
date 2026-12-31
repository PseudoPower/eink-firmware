#include <lvgl.h>
#include <esp_log.h>
#include "assets/lang_config.h"
#include "boards/common/board/board.h"
#include "bsp_profile.h"
#include "business/diagnostics/aging_test.h"
#include "business/haptics/haptic_preferences.h"
#include "business/reader/book_home_snapshot.h"
#include "business/reader/book_reader_prefs.h"
#include "business/reader/book_tap_zones.h"
#include "business/wallpaper/wallpaper_active.h"
#include "config.h"
#include "sdkconfig.h"
#include "sysmgmt/power/policy/power_policy.h"
#include "sysmgmt/power/standby_presentation.h"
#include "ui/application_ui.h"
#include "ui/apps/book/book_nav.h"
#include "ui/apps/book/book_screen.h"
#include "ui/apps/book/reader/book_reader_body.h"
#include "ui/apps/cloud/cloud_screen.h"
#include "ui/apps/files/files_screen.h"
#include "ui/apps/settings/network/network_screen.h"
#include "ui/apps/settings/settings_onboarding.h"
#include "ui/apps/settings/settings_screen.h"
#include "ui/apps/settings/settings_test/settings_test_screens.h"
#include "ui/apps/standby/standby_screen.h"
#include "ui/apps/wallpaper/wallpaper_screen.h"
#include "ui/apps/weread/weread_screen.h"
#include "ui/common/drawing/adapter/lv_adapter_display.h"
#include "ui/common/drawing/font/ui_fonts.h"
#include "ui/common/runtime/display_ui.h"
#include "ui/common/runtime/haptic_feedback.h"
#include "ui/common/runtime/input/input_dispatch.h"
#include "ui/common/runtime/lvgl/ui_dispatch.h"
#include "ui/common/runtime/page_lifecycle.h"
#include "ui/common/runtime/screen_common_nav.h"
#include "ui/common/widgets/touch_missing_screen.h"
#include "ui/home/home_screen.h"

static constexpr const char* TAG = "ApplicationUi";

struct UiApplicationEntry {
    UiAppId id;              // 内置应用标识
    const char* icon_path;   // 首页展示图标
    const char* const* name; // 语言资源槽
    lv_obj_t* (*create)();   // 创建应用首屏
};

static const char* const kWeReadName = "微信读书";
static const UiApplicationEntry kApplications[] = {
    {UiAppId::WeRead, "A:ic_px_book.spng", &kWeReadName, WeReadScreen::Create},
    {UiAppId::Book, "A:ic_app_home_book.spng", &LangString_HOME_APP_BOOK, BookScreen::Create},
    {UiAppId::Wallpaper, "A:ic_app_home_wallpaper.spng", &LangString_HOME_APP_WALLPAPER, WallpaperScreen::Create},
    {UiAppId::Cloud, "A:ic_app_home_cloud.spng", &LangString_HOME_APP_CLOUD, CloudScreen::Create},
    {UiAppId::Settings, "A:ic_app_home_setting.spng", &LangString_HOME_APP_SETTINGS, SettingsScreen::Create},
    {UiAppId::Files, "A:ic_app_home_files.spng", &LangString_HOME_APP_FILES, FilesScreen::Create},
};
static lv_obj_t* s_pending_origin = nullptr; // 请求来源，仅用于比较，不解引用
static UiAppId s_pending_app = UiAppId::None; // 等待待机硬件及唤醒首帧完成的应用请求

static const UiApplicationEntry* FindApplication(UiAppId id) {
    for (const auto& entry : kApplications) {
        if (entry.id == id) {
            return &entry;
        }
    }
    return nullptr;
}

static void OpenNetworkSettings() {
    if (ScreenIsHome() && Board::GetInstance().GetNetworkStatus().kind == NetworkKind::Wifi &&
        !Board::GetInstance().IsNetworkReady()) {
        ScreenNavigateTo(NetworkScreen::Create);
    }
}

UiAppInfo UiGetAppInfo(UiAppId id) {
    const auto* entry = FindApplication(id);
    if (entry == nullptr) {
        return {};
    }
    return {entry->icon_path, *entry->name};
}

bool UiOpenApp(UiAppId id) {
    const auto* entry = FindApplication(id);
    if (entry == nullptr) {
        ESP_LOGW(TAG, "operation=open_app result=unknown id=%u", static_cast<unsigned>(id));
        return false;
    }
    if (StandbyPresentation::IsActive() || StandbyPresentation::IsResuming()) {
        s_pending_app = id;
        s_pending_origin = lv_screen_active();
        if (StandbyPresentation::IsActive()) {
            StandbyPresentation::RequestWake();
        }
        return true;
    }
    s_pending_app = UiAppId::None;
    if (UiInputNavigationBlocked()) {
        return false;
    }
    ScreenNavigateTo(entry->create);
    return true;
}

static void PollApplicationNavigation() {
    if (s_pending_app != UiAppId::None) {
        if (s_pending_origin != lv_screen_active()) {
            s_pending_app = UiAppId::None;
        } else if (!StandbyPresentation::IsActive() && !StandbyPresentation::IsResuming()) {
            UiOpenApp(s_pending_app);
        }
    }
}

static lv_obj_t* CreateHomeOrGuide() {
    return OnboardingRequired() ? OnboardingScreen::CreateFromBoot() : HomeScreen::Create();
}

static lv_obj_t* CreateStartupPage(bool touch_ready, bool defer_restore, bool /*cellular_hardware*/,
                                   DisplayUiScreenFactory& pending) {
    pending = nullptr;
    if (bsp_has_cap(BSP_CAP_TOUCH) && !touch_ready) {
        return TouchMissingScreen::Create();
    }
    if (AgingTestLoadBootState()) {
        if (defer_restore) {
            pending = SettingsTestAgingScreen::CreateBootResume;
            return lv_obj_create(nullptr);
        }
        return SettingsTestAgingScreen::CreateBootResume();
    }
    if (OnboardingIsDone() && defer_restore && BookScreen::LoadBootResume()) {
        pending = BookScreen::CreateBootResume;
        return lv_obj_create(nullptr);
    }
    return CreateHomeOrGuide();
}

static bool IsPageWaveVisible() {
    return false;
}

static void PrepareApplicationNavigation() {
    ReleaseReaderForSystemHome();
}

void UiInitializeApplications() {
    BoardConfigureGenericHooks({
        .create_display = DisplaySetup_CreateForBsp,
        .set_display_ready =
            []() {
                if (auto* disp = LVAdapterDisplay::Instance()) {
                    disp->SetSystemReady();
                }
            },
        .init_power_policy = [](Board* board) { PowerPolicy::GetInstance().Init(board); },
    });
    BookInstallMissingFontHint();
    DisplayUiConfigure({CreateStartupPage, BookScreen::PreparePowerOff, IsPageWaveVisible});
    ScreenConfigureNavigation({CreateHomeOrGuide, PrepareApplicationNavigation, StandbyPresentation::IsActive,
                               OpenNetworkSettings, PollApplicationNavigation});
}

void UiLoadApplicationPreferences() {
    // 板级挂载与 JSON 导入已完成；须在显示和触摸线程创建前预读 Flash。
    HomeScreen::LoadCardStyle();
    OnboardingLoadFromNvs();
    UiFontRestore();
    BookReaderPrefsEnsureLoaded();
    BookTapZonesEnsureLoaded();
    HapticIsEnabled();
    Wallpaper_HydrateFromNvsNow();
    BookHomeSnapshotHydrateFromNvs();
}

void UiRollbackPowerOff() {
    if (StandbyPresentation::IsActive()) {
        StandbyPresentation::FinishWake();
    }
    if (auto* display = LVAdapterDisplay::Instance()) {
        display->CancelPowerOff();
    }
    ScreenLoadReplace(CreateHomeOrGuide());
}

void UiPrepareStandbyOverlay() {
    UiPageLifecycle::NotifyPower(UiPagePowerEvent::PrepareOverlay);
    if (auto* display = LVAdapterDisplay::Instance()) {
        display->PrepareWallpaperOverlay();
    }
}

void UiPauseStandbyApplications() {
    UiPageLifecycle::NotifyPower(UiPagePowerEvent::PauseApplications);
}

void UiPauseStandbyViews() {
    UiPageLifecycle::NotifyPower(UiPagePowerEvent::PauseViews);
    if (auto* display = LVAdapterDisplay::Instance()) {
        display->PauseStandbyBackgroundWork();
    }
}

void UiResumeStandbyCalibration() {
    UiPageLifecycle::NotifyPower(UiPagePowerEvent::ResumeCalibration);
}

void UiResumeStandbyApplications() {
    UiPageLifecycle::NotifyPower(UiPagePowerEvent::ResumeApplications);
}

void UiResumeStandbyViews() {
    UiPageLifecycle::NotifyPower(UiPagePowerEvent::ResumeViews);
    if (auto* display = LVAdapterDisplay::Instance()) {
        display->ResumeStandbyBackgroundWork();
    }
}

void UiPauseWallpaperDecode(bool paused) {
    UiPageLifecycle::NotifyPower(paused ? UiPagePowerEvent::PauseImages : UiPagePowerEvent::ResumeImages);
}

void UiFinishStandbyResume() {
    UiPageLifecycle::NotifyPower(UiPagePowerEvent::FinishResume);
}

void UiStopTransferForStandby() {
    UiPageLifecycle::NotifyPower(UiPagePowerEvent::StopTransfers);
}
