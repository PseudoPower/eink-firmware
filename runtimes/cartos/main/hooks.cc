#include <atomic>
#include <esp_log.h>
#include <esp_system.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>
#include <sys/stat.h>
#include "board.h"
#include "boards/common/display/frontlight.h"
#include "boards/common/storage/SdCardManager.hpp"
#include "host.h"
#include "infra/storage/sd_paths.h"
#include "runtime.h"
#include "sysmgmt/power/policy/power_policy.h"
#include "sysmgmt/power/power_lifecycle.h"
#include "sysmgmt/runtime_hooks.h"
#include "sysmgmt/system_state.h"

static constexpr const char* TAG = "Runtime";
static constexpr TickType_t kPaintWait = pdMS_TO_TICKS(8000);

/* ---- 投递到主任务 ---- */

struct Posted {
    void (*fn)(void*);
    void* arg;
};

static TaskHandle_t s_main = nullptr;
static QueueHandle_t s_urgent = nullptr;
static QueueHandle_t s_normal = nullptr;
static std::atomic<bool> s_wake_requested{false};
static std::atomic<bool> s_light_due{false};  // 唤醒首帧落墨后再开前光

void RuntimeBindMainTask() {
    s_main = xTaskGetCurrentTaskHandle();
    s_urgent = xQueueCreate(8, sizeof(Posted));
    s_normal = xQueueCreate(16, sizeof(Posted));
    configASSERT(s_urgent != nullptr && s_normal != nullptr);
}

static bool PostToMain(void (*fn)(void*), void* arg, bool urgent) {
    const Posted posted{fn, arg};
    if (xQueueSend(urgent ? s_urgent : s_normal, &posted, 0) != pdTRUE) {
        return false;
    }
    xTaskNotifyGive(s_main);
    return true;
}

bool RuntimeRunPosted() {
    bool any = false;
    Posted posted;
    while (xQueueReceive(s_urgent, &posted, 0) == pdTRUE || xQueueReceive(s_normal, &posted, 0) == pdTRUE) {
        posted.fn(posted.arg);
        any = true;
    }
    if (s_light_due.load() && !PowerLifecycleIsStandbyResuming()) {
        s_light_due.store(false);
        Frontlight::GetInstance().RestoreBrightness();
    }
    return any;
}

/* ---- 存储卡 ---- */

static const char* FirstDirectory(std::initializer_list<const char*> places) {
    for (const char* place : places) {
        struct stat st;
        if (stat(place, &st) == 0 && S_ISDIR(st.st_mode)) {
            return place;
        }
    }
    return SD_MOUNT_POINT;
}

void RuntimeLookForCard() {
    if (!SdCardManager::GetInstance().IsMounted()) {
        host_card(nullptr);
        return;
    }
    const host_card_t card = {
        .books = FirstDirectory({SD_PATH_BOOKS, SD_MOUNT_POINT "/books"}),
        .music = FirstDirectory({SD_MOUNT_POINT "/music", SD_MOUNT_POINT "/mp3"}),
        .apps = SD_MOUNT_POINT "/apps",
    };
    ESP_LOGI(TAG, "books in %s, music in %s", card.books, card.music);
    host_card(&card);
}

/* ---- 待机 ---- */

void RuntimeEnterStandby() {
    if (PowerLifecycleIsStandby() || PowerLifecycleIsPoweringOff()) {
        return;
    }
    s_wake_requested.store(false);
    s_light_due.store(false);
    PowerLifecycleSetStandbyResuming(false);
    PowerLifecyclePrepareStandbyOverlay();
    PowerLifecycleSetStandby(true);
    host_notice("已休眠", "按一下电源键继续。");
    PowerLifecyclePauseStandbyActivities();
}

static void FinishWake() {
    if (!PowerLifecycleIsStandby()) {
        return;
    }
    s_wake_requested.store(false);
    Frontlight::GetInstance().PrepareBrightnessRestore();
    PowerLifecycleSetStandbyResuming(true);
    PowerLifecycleResumeStandbyStorage();
    PowerLifecycleSetStandby(false);
    PowerLifecycleResumeStandbyActivities();
    host_notice(nullptr, nullptr);
    s_light_due.store(true);
    PowerLifecycleFinishStandbyResume();
}

// 电源任务：画面落墨、前光熄灭后才能浅睡。
static bool FreezePanel() {
    if (!host_settled() || !host_panel_ready()) {
        return false;
    }
    Frontlight::GetInstance().ForceAllLow();
    return true;
}

/* ---- 关机：由关机任务调用，画面由主任务画 ---- */

static std::atomic<bool> s_farewell{false};

static bool PaintFarewell(const char* text) {
    if (!s_farewell.exchange(true)) {
        const auto show = [](void* arg) {
            host_suspend();
            host_notice("已关机", static_cast<const char*>(arg));
        };
        if (!PostToMain(show, const_cast<char*>(text), true)) {
            s_farewell.store(false);
            return false;
        }
        // 等主任务接手，否则看到的是上一幅画面的结果。
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    for (TickType_t from = xTaskGetTickCount(); xTaskGetTickCount() - from < kPaintWait;) {
        if (uxQueueMessagesWaiting(s_urgent) == 0 && host_settled() && host_panel_ready()) {
            Frontlight::GetInstance().ForceAllLow();
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    return false;
}

static RuntimeFrameStats FrameStats() {
    const host_frames_t f = host_frames();
    return {f.shown + f.failed + (f.busy ? 1u : 0u), f.shown + f.failed, f.failed, 0, f.busy};
}

const RuntimeLifecycleHooks& CartosRuntimeHooks() {
    // 本版没有网络、配网与在线升级，相关入口不会被调用，仍须给出无害的结果。
    static const auto nothing = [] {};
    static const auto no = [] { return false; };
    static const RuntimeLifecycleHooks hooks = {
        .post_to_ui = PostToMain,

        .standby_show = RuntimeEnterStandby,
        .standby_is_shown = PowerLifecycleIsStandby,
        .standby_is_painted = [] { return host_settled() && host_panel_ready(); },
        .standby_freeze = FreezePanel,
        .standby_request_wake = [] { s_wake_requested.store(true); },
        .standby_wake_requested = [] { return s_wake_requested.load(); },
        .standby_finish_wake = FinishWake,

        .on_stop_transfers = nothing,
        .on_prepare_standby = nothing,
        .on_pause_activities = host_suspend,
        .on_storage_closed = nothing,
        .on_standby_dismissed = RuntimeLookForCard,
        .on_resume_activities = host_resume,
        .on_resume_views = nothing,
        .on_resume_finished = nothing,

        .cancel_pending_work = nothing,
        .has_pending_work = no,
        .on_paint_shutdown = [] { return PaintFarewell("按住电源键开机。"); },
        .on_paint_battery_shutdown =
            [](bool low_voltage) {
                return PaintFarewell(low_voltage ? "电量耗尽，请充电后再开机。" : "电池保护，请充电后再开机。");
            },
        .on_power_off_failed = [] { esp_restart(); },

        .frame_stats = FrameStats,
        .on_network_changed = nothing,
        .on_provisioning_restored = nothing,
        .cancel_log_upload = nothing,

        .network_is_ready = no,
        .network_ensure_ready = no,
        .network_is_configuring = no,
        .provisioning_is_open = no,
        .provisioning_close = nothing,
        .on_network_time_synced = nothing,

        .touch_sleep = BoardTouchSleep,
        .touch_wake = BoardTouchWake,

        .show_alert = [](const char* status, const char* message, const char*) {
            ESP_LOGW(TAG, "%s: %s", status, message);
        },
        .on_update_checking = nothing,
        .confirm_update = [](const char*, const char*, RuntimeUpdateSource) { return RuntimeUpdateChoice::Failed; },
        .update_begin = [](const char*, const char*) { return false; },
        .update_progress = [](int) {},
        .update_hint = [](const char*) {},
        .update_end = nothing,
    };
    return hooks;
}

void CartosRuntime::MarkReady() {
    auto& state = SystemState::GetInstance();
    state.MarkReady();
    state.SetStartupBusy(false);
    state.PublishDevice(kDeviceStateIdle);
}
