#include <new>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <ssid_manager.h>
#include "application.h"
#include "assets/lang_config.h"
#include "assets/lang_screen.h"
#include "boards/common/board/board.h"
#include "boards/common/storage/SdCardManager.hpp"
#include "boards/common/storage/sd_log_writer.h"
#include "business/diagnostics/aging_test.h"
#include "business/reader/book_reader_prefs.h"
#include "business/reader/book_tap_zones.h"
#include "config.h"
#include "infra/diagnostics/firmware_memory.h"
#include "infra/network/background_polling.h"
#include "infra/network/endpoints/api_endpoints.h"
#include "infra/network/time/ntp_server.h"
#include "infra/platform/system_info.h"
#include "infra/tasks/task_create.h"
#include "sdkconfig.h"
#include "ui/common/runtime/standby_presentation.h"
#include "sysmgmt/storage/user_config.h"
#include "sysmgmt/system_control.h"
#include "ui/common/drawing/rendering/system_notice.h"
#include "sysmgmt/system_state.h"
#include "sysmgmt/tasks/task_executor.h"
#include "sysmgmt/time/network_time.h"
#include "sysmgmt/update/firmware_update.h"
#include "ui/application_ui.h"
#include "ui/common/drawing/display.h"
#include "ui/common/drawing/font/fontpack_lvgl.h"
#include "ui/common/drawing/font/ui_fonts.h"
#include "ui/common/runtime/lvgl/ui_dispatch.h"
#include "ui/common/widgets/screen_common.h"

static constexpr const char* TAG = "Application";
static constexpr EventBits_t kClock = 1;

bool Application::InitializeRuntime() {
    event_group_ = xEventGroupCreate();
    if (event_group_ == nullptr) {
        ESP_LOGE(TAG, "operation=start stage=event_group result=no_memory");
        return false;
    }
    const esp_timer_create_args_t args = {
        .callback =
            [](void* context) {
                auto* app = static_cast<Application*>(context);
                xEventGroupSetBits(app->event_group_, kClock);
            },
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "system_tick",
        .skip_unhandled_events = true,
    };
    const auto result = esp_timer_create(&args, &clock_timer_handle_);
    if (result != ESP_OK) {
        ESP_LOGE(TAG, "operation=start stage=clock_create code=%d", static_cast<int>(result));
        vEventGroupDelete(event_group_);
        event_group_ = nullptr;
        return false;
    }
    SystemControlInitialize([] {});
    FirmwareUpdate::GetInstance().Initialize([] { return false; }, nullptr);
    return true;
}

bool Application::StartDispatcher() {
    if (FirmwareCreateTask([](void* context) { static_cast<Application*>(context)->MainEventLoop(); }, "main_event_loop", 3072,
                    this, 3, &dispatcher_, tskNO_AFFINITY, 0) != pdPASS) {
        ESP_LOGE(TAG, "operation=start stage=dispatcher result=no_memory");
        return false;
    }
    const auto result = esp_timer_start_periodic(clock_timer_handle_, 1000000);
    if (result != ESP_OK) {
        ESP_LOGE(TAG, "operation=start stage=clock_start code=%d", static_cast<int>(result));
        vTaskDelete(dispatcher_);
        dispatcher_ = nullptr;
        return false;
    }
    return true;
}

void Application::FinishStartup(bool completed) {
    SystemState::GetInstance().SetStartupBusy(false);
    if (!completed) {
        SystemState::GetInstance().FailStartup();
    }
}

void Application::MainEventLoop() {
    for (;;) {
        const auto bits = xEventGroupWaitBits(event_group_, kClock, pdTRUE, pdFALSE, portMAX_DELAY);
        if (bits & kClock) {
            DispatchClockTick();
        }
        SystemControlPoll();
    }
}

void Application::BootStandbyCheckpoint() {
    SystemState::GetInstance().SetStartupBusy(true);
    if (StandbyPresentation::IsActive() || SystemState::GetInstance().Phase() == SystemPhase::Updating ||
        SystemState::GetInstance().Phase() == SystemPhase::Restarting) {
        SystemState::GetInstance().SetStartupBusy(false);
        ESP_LOGI(TAG, "boot paused for standby (SD/network initialization deferred)");
        while (StandbyPresentation::IsActive() || SystemState::GetInstance().Phase() == SystemPhase::Updating ||
               SystemState::GetInstance().Phase() == SystemPhase::Restarting) {
            vTaskDelay(pdMS_TO_TICKS(20));
        }
        SystemState::GetInstance().SetStartupBusy(true);
    }
}

bool Application::Start() try {
    UiInitializeApplications();
    bool expected = false;
    if (!started_.compare_exchange_strong(expected, true)) {
        ESP_LOGE(TAG, "operation=start result=already_started");
        return false;
    }
    struct StartupGuard {
        Application& owner;
        bool completed = false;
        ~StartupGuard() {
            owner.FinishStartup(completed);
        }
    } startup{*this};
    if (!InitializeRuntime()) {
        return false;
    }
    BootStandbyCheckpoint();
    BoardConfigurePreferences([] {
        UserConfigInitialize();
        LangInitFromNvs();
        NtpServer::GetInstance().Initialize();
        UiLoadApplicationPreferences();
    });
    auto& board = Board::GetInstance();
    SdLogWriter_Start();

    SystemState::GetInstance().PublishDevice(kDeviceStateStarting);

    auto display = board.GetDisplay();
    if (display == nullptr) {
        ESP_LOGE(TAG, "operation=start stage=display result=unavailable");
        return false;
    }

    // 在内部 DRAM 栈初始化字库映射并预热系统界面字体角色。
    fontpack_lv_ensure_ready();
    UiFont();

    if (!StartDispatcher()) {
        display->SetStatus(LangString_ERROR);
        return false;
    }
    FirmwareUpdate::GetInstance().PrepareBoot();
    BootStandbyCheckpoint();
    FirmwareUpdate::GetInstance().TrySdCard();
    BootStandbyCheckpoint();

    /* 有已存 WiFi：等保网时长；失败不 SoftAP。无 SSID 跳过联网，到设置→网络机上配网 */
    board.StartNetwork();
    BootStandbyCheckpoint();

    display->UpdateStatusBar(true);

    BootStandbyCheckpoint();

    auto& firmware = FirmwareUpdate::GetInstance();
    firmware.CheckVersion();
    BootStandbyCheckpoint();
    if (firmware.VersionChecked()) {
        TimeServiceSyncNetwork();
    }
    BootStandbyCheckpoint();

    SystemState::GetInstance().PublishDevice(kDeviceStateIdle);
    UiRestoreIdleStatus();
    SystemState::GetInstance().MarkReady();
    ESP_LOGI(TAG, "Reader core ready");
    FirmwareMemoryCheckpoint("boot-complete");

    startup.completed = true;
    return true;
} catch (const std::bad_alloc&) {
    ESP_LOGE(TAG, "operation=start result=no_memory");
    return false;
}

void Application::DispatchClockTick() {
    AgingTestPoll();
    const int tick = clock_ticks_.fetch_add(1) + 1;
    if (!status_work_queued_.exchange(true)) {
        if (!ScreenLvAsync(
                [](void* context) {
                    auto* app = static_cast<Application*>(context);
                    static bool sd_error_notified = false;
                    if (!sd_error_notified && SdCardManager::GetInstance().HasIoError() && !StandbyPresentation::IsActive()) {
                        ScreenShowToast(LangString_STORAGE_IO_ERROR);
                        sd_error_notified = true;
                    }
                    if (auto* display = Board::GetInstance().GetDisplay()) {
                        display->UpdateStatusBar();
                    }
                    app->status_work_queued_.store(false, std::memory_order_release);
                },
                this, false)) {
            status_work_queued_.store(false);
        }
    }
    if (SystemState::GetInstance().IsReady() && tick % 30 == 0 && !StandbyPresentation::IsActive() &&
        !storage_retry_queued_.exchange(true)) {
        if (!TaskExecutor::Schedule(
                [this]() {
                    struct Completion {
                        std::atomic<bool>& queued;
                        ~Completion() {
                            queued.store(false, std::memory_order_release);
                        }
                    } completion{storage_retry_queued_};
                    SsidManager::GetInstance().RetryStorage();
                    UserConfigRetry();
                },
                TaskDomain::Storage)) {
            storage_retry_queued_.store(false);
        }
    }
    // 定期触发补校与失败重试，校时服务统一判断开关、网络及重试间隔。
    if (SystemState::GetInstance().IsReady() && tick % 10 == 0 && !StandbyPresentation::IsActive()) {
        TimeServiceSyncNetwork();
    }
    if (SystemState::GetInstance().Phase() == SystemPhase::Running && !StandbyPresentation::IsActive()) {
        UiTryStartBootReadingSync();
    }
    auto& firmware = FirmwareUpdate::GetInstance();
    auto& polling = BackgroundPolling::GetInstance();
    const bool due = tick % 10 == 0 || polling.HasCheckRequest();
    if (SystemState::GetInstance().IsReady() && !firmware.VersionChecked() && due && !StandbyPresentation::IsActive() &&
        !polling.IsPaused() && !firmware.IsBusy() && !activation_work_queued_.exchange(true)) {
        if (!TaskExecutor::Schedule(
                [this] {
                    struct Completion {
                        std::atomic<bool>& queued;
                        ~Completion() {
                            queued.store(false, std::memory_order_release);
                        }
                    } completion{activation_work_queued_};
                    try {
                        auto& board = Board::GetInstance();
                        auto& polling = BackgroundPolling::GetInstance();
                        auto& firmware = FirmwareUpdate::GetInstance();
                        if (StandbyPresentation::IsActive() || polling.IsPaused() || firmware.IsBusy() ||
                            !board.IsNetworkReady() || board.IsWifiConfigMode()) {
                            return;
                        }
                        polling.TakeCheckRequest();
                        if (!firmware.VersionChecked() && !firmware.CheckVersion()) {
                            polling.RequestCheck();
                            return;
                        }
                    } catch (const std::bad_alloc&) {
                        ESP_LOGE(TAG, "operation=cloud_refresh result=no_memory");
                    }
                },
                TaskDomain::Network)) {
            activation_work_queued_.store(false, std::memory_order_release);
        }
    }
}
