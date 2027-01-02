/**
 * @file app_main.cc
 * @brief 无名电子书上的 CartOS：主任务运行 CartOS、画面与按键，其余各有任务。
 */
#include <algorithm>
#include <esp_app_desc.h>
#include <esp_event.h>
#include <esp_log.h>
#include <esp_ota_ops.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <nvs_flash.h>
#include "board.h"
#include "boards/common/display/frontlight.h"
#include "boards/common/haptics/vibration.h"
#include "boards/common/input/input.h"
#include "boards/common/power/battery_gauge/battery_gauge.h"
#include "boards/common/power/power_hw.h"
#include "boot_slot.h"
#include "bsp_profile.h"
#include "card_lending.h"
#include "cart_settings_v1.h"
#include "host.h"
#include "infra/network/time/ntp_server.h"
#include "infra/storage/sd_paths.h"
#include "infra/storage/settings.h"
#include "remote.h"
#include "runtime.h"
#include "sysmgmt/power/policy/power_policy.h"
#include "sysmgmt/power/power_lifecycle.h"
#include "sysmgmt/storage/rom_font.h"
#include "sysmgmt/system_control.h"

static constexpr const char* TAG = "Main";
static constexpr int64_t kReportUs = 60 * 1000000LL;

// 触摸任务中调用。待机时只有实体按键有效，由电源策略处理。
static void OnInput(const bsp_input_event_t* event, void*) {
    if (PowerLifecycleIsStandby()) {
        return;
    }
    auto& policy = PowerPolicy::GetInstance();
    if (event->type == BSP_INPUT_EVENT_TOUCH) {
        policy.NotifyTouchPressed(event->u.touch.pressed);
    }
    policy.NotifyUserActivity();
    RemoteNoteInput();
    host_input(event);
}

// 电源键不在这里：它的短按与长按由下面两个请求给出。
static void PassKey(const InputEvent& event) {
    const bsp_key_t key = event.key == InputKeyBoot         ? BSP_KEY_BOOT
                          : event.key == InputKeyVolumeUp   ? BSP_KEY_VOL_UP
                          : event.key == InputKeyVolumeDown ? BSP_KEY_VOL_DOWN
                                                            : BSP_KEY_MAX;
    if (key == BSP_KEY_MAX) {
        return;
    }
    RemoteNoteInput();
    switch (event.action) {
        case InputPressDown: host_key(key, HOST_KEY_DOWN); break;
        case InputPressUp:   host_key(key, HOST_KEY_UP); break;
        case InputLongPress: host_key(key, HOST_KEY_LONG); break;
        case InputCancel:    host_keys_cancel(); break;
        default:             break;  // 单击与双击由 CartOS 从按下和松开中识别
    }
}

static void ReadButtons() {
    // 待机时与刚唤醒时排着的按键都不算数，唤醒本身由电源一侧处理。
    static bool was_standby = false;
    const bool standby = PowerLifecycleIsStandby();
    const bool drop = standby || was_standby;
    was_standby = standby;
    InputEvent event;
    if (InputTakeOverflow() || drop) {
        while (InputTakeEvent(&event)) {
        }
        host_keys_cancel();
    }
    while (InputTakeEvent(&event)) {
        PassKey(event);
    }
    if (standby) {
        return;
    }
    if (InputTakeShutdownRequest()) {
        PowerPolicy::GetInstance().RequestPowerOff();
    } else if (InputTakePowerClick()) {
        RuntimeEnterStandby();
    }
}

static bool BeginRefresh(void* held) {
    RemoteNoteRefresh(true);
    bool& acquired = *static_cast<bool*>(held);
    const esp_err_t err = PowerPolicy::GetInstance().AcquireCpuWork(PowerCpuState::Special, acquired);
    if (err == ESP_OK) {
        return true;
    }
    if (acquired) {
        PowerPolicy::GetInstance().ReleaseCpuWork(PowerCpuState::Special);
    }
    acquired = false;
    return false;
}

static void EndRefresh(void* held) {
    bool& acquired = *static_cast<bool*>(held);
    if (acquired) {
        PowerPolicy::GetInstance().ReleaseCpuWork(PowerCpuState::Special);
    }
    acquired = false;
    RemoteNoteRefresh(false);
}

// 解码与 I2S 需要稳定的时钟，播放期间不降频。
static bool BeginPlaying(void*) {
    PowerPolicy::GetInstance().Acquire(PowerNeed::LocalPlayback);
    ESP_LOGI(TAG, "speaker on");
    return true;
}

static void EndPlaying(void*) {
    PowerPolicy::GetInstance().Release(PowerNeed::LocalPlayback);
    ESP_LOGI(TAG, "speaker off");
}

static void ReadSupply(void*, cart_power_state_t* out) {
    int level = 0;
    bool charging = false, discharging = false;
    if (!BatteryGauge::GetInstance().GetCachedBatteryLevel(level, charging, discharging)) {
        return;
    }
    out->percent = static_cast<uint32_t>(std::clamp(level, 0, 100));
    out->flags = CART_POWER_TELLS;
    if (charging) {
        out->flags |= CART_POWER_EXTERNAL | CART_POWER_CHARGING;
    } else if (!discharging) {
        out->flags |= CART_POWER_EXTERNAL;
    }
}

static std::string SettingKey(uint32_t id) { return "s" + std::to_string(id); }

static bool IsLight(uint32_t id) { return id == CART_SETTING_LIGHT || id == CART_SETTING_WARMTH; }

// 前光由 Frontlight 自己保存，待机唤醒时也由它恢复。
static bool LoadSetting(void*, uint32_t id, uint32_t* out) {
    if (IsLight(id)) {
        const auto& light = Frontlight::GetInstance();
        *out = id == CART_SETTING_WARMTH ? light.warmth()
                                         : light.cct() == FrontlightCct::kOff ? 0 : light.target_brightness();
        return true;
    }
    Settings settings("cartos", false);
    const int32_t value = settings.GetInt(SettingKey(id), -1);
    *out = static_cast<uint32_t>(value);
    return value >= 0;
}

static void Buzz(void*, uint8_t strength, uint16_t ms) {
    if (ms == 0) {
        Vibration_Set(false);
    } else {
        Vibration_PulseAt(strength, ms);
    }
}

static void ApplySetting(void*, uint32_t id, uint32_t value) {
    if (!IsLight(id)) {
        return;  // 休眠时间在用到时才读取
    }
    auto& light = Frontlight::GetInstance();
    if (id == CART_SETTING_WARMTH) {
        light.SetWarmth(static_cast<uint8_t>(value));
    } else {
        light.SetBrightness(static_cast<uint8_t>(value));
    }
}

static void SaveSetting(void*, uint32_t id, uint32_t value) {
    if (IsLight(id)) {
        Frontlight::GetInstance().SavePreferences();
        return;
    }
    Settings settings("cartos", true);
    if (!settings.SetInt(SettingKey(id), static_cast<int32_t>(value)) || !settings.Commit()) {
        ESP_LOGE(TAG, "setting %u not kept", unsigned(id));
    }
}

// NVS 的键最长 15 个字符，应用 ID 可以更长，所以用它的 FNV-1a 值。
static std::string FullKey(const char* app_id) {
    uint32_t hash = 2166136261u;
    for (; *app_id != '\0'; ++app_id) {
        hash = (hash ^ static_cast<uint8_t>(*app_id)) * 16777619u;
    }
    return "f" + std::to_string(hash);
}

static bool LoadFull(void*, const char* app_id, bool* on) {
    Settings settings("cartos", false);
    const int32_t value = settings.GetInt(FullKey(app_id), -1);
    *on = value == 1;
    return value >= 0;
}

static void SaveFull(void*, const char* app_id, bool on) {
    Settings settings("cartos", true);
    if (!settings.SetInt(FullKey(app_id), on ? 1 : 0) || !settings.Commit()) {
        ESP_LOGE(TAG, "full screen of %s not kept", app_id);
    }
}

// 用户改过的按键，十六进制。内容由 CartOS 校验，损坏时用默认的按键。
static size_t LoadKeys(void*, uint8_t* buf, size_t cap) {
    Settings settings("cartos", false);
    const std::string text = settings.GetString("keys");
    const size_t size = text.size() / 2;
    if (text.size() % 2 != 0 || size > cap) return 0;
    for (size_t i = 0; i < size; ++i) buf[i] = static_cast<uint8_t>(strtoul(text.substr(2 * i, 2).c_str(), nullptr, 16));
    return size;
}

static void SaveKeys(void*, const uint8_t* buf, size_t size) {
    std::string text;
    text.reserve(2 * size);
    for (size_t i = 0; i < size; ++i) {
        text += "0123456789abcdef"[buf[i] >> 4];
        text += "0123456789abcdef"[buf[i] & 15];
    }
    Settings settings("cartos", true);
    if (!settings.SetString("keys", text) || !settings.Commit()) {
        ESP_LOGE(TAG, "keys not kept");
    }
}

// 阅读进度里的设备标识，为以后多台设备同步预留。第一次启动时随机生成。
static const uint8_t* DeviceId() {
    static uint8_t id[16];
    Settings settings("cartos", true);
    std::string text = settings.GetString("device_id");
    if (text.size() != 2 * sizeof(id)) {
        if (settings.ReadFailed()) return nullptr;
        esp_fill_random(id, sizeof(id));
        text.clear();
        char hex[3];
        for (const uint8_t byte : id) {
            snprintf(hex, sizeof(hex), "%02x", byte);
            text += hex;
        }
        if (!settings.SetString("device_id", text) || !settings.Commit()) {
            ESP_LOGE(TAG, "device id not kept");
            return nullptr;
        }
        return id;
    }
    for (size_t i = 0; i < sizeof(id); ++i) id[i] = static_cast<uint8_t>(strtoul(text.substr(2 * i, 2).c_str(), nullptr, 16));
    return id;
}

static void InitNvs() {
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
}

// 计算出校准电压后，趁没有刷新时换上，并整屏重画一次。
static void ApplyPanelVcom(const bsp_display_t* display) {
    static int pending = 0;
    if (const int mv = BoardTakePanelVcom(); mv != 0) {
        pending = mv;
    }
    if (pending == 0 || !host_panel_ready()) {
        return;
    }
    const auto err = display->ops->set_vcom_mv ? display->ops->set_vcom_mv(display->ctx, static_cast<int16_t>(pending))
                                               : BSP_ERR_NOT_SUPPORTED;
    ESP_LOGI(TAG, "panel VCOM -%d mV: %d", pending, int(err));
    pending = 0;
    host_redraw();
}

extern "C" void app_main(void) {
    BootSlotWatchKey();
    esp_log_level_set("pm", ESP_LOG_WARN);
    RuntimeBindMainTask();
    PowerLifecycleInit(CartosRuntimeHooks());
    power_hw_boot_prepare();
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    InitNvs();
    BootSlotBegin();
    SystemControlInitialize([] {});
    NtpServer::GetInstance().Initialize();  // 恢复 RTC 之前须有时区

    const esp_app_desc_t* app = esp_app_get_description();
    ESP_LOGI(TAG, "%s %s built %s %s, slot %s", app->project_name, app->version, app->date, app->time,
             esp_ota_get_running_partition()->label);
    ESP_ERROR_CHECK(bsp_board_init() == BSP_OK ? ESP_OK : ESP_FAIL);
    const bsp_display_t* display = BoardStart(OnInput);
    ESP_ERROR_CHECK(display ? ESP_OK : ESP_FAIL);

    // 用户烧录的 ROM 字体。写入时先校验整个文件再提交头部，这里只核对头部。
    static const auto rom_font = RomFontAcquire();
    static bool refreshing = false;
    const host_cfg_t cfg = {
        .board = bsp_board_get_profile(),
        .display = display,
        .font = rom_font ? rom_font->data : nullptr,
        .font_size = rom_font ? rom_font->size : 0,
        .refreshing = {BeginRefresh, EndRefresh, &refreshing},
        .playing = {BeginPlaying, EndPlaying, nullptr},
        .read_supply = ReadSupply,
        .load = LoadSetting,
        .save = SaveSetting,
        .apply = ApplySetting,
        .device_id = DeviceId(),
        .load_full = LoadFull,
        .save_full = SaveFull,
        .load_keys = LoadKeys,
        .save_keys = SaveKeys,
        .buzz = Buzz,
        .card_root = SD_MOUNT_POINT,
        .lend_card = CardLend,
        .take_back_card = CardTakeBack,
        .look_for_card = RuntimeLookForCard,
        .sleep = RuntimeEnterStandby,
    };
    host_start(&cfg);
    RuntimeLookForCard();
    RemoteStart(OnInput);

    static const TaskHandle_t main_task = xTaskGetCurrentTaskHandle();
    InputSetQueuedCallback([] { xTaskNotifyGive(main_task); });

    bool confirmed = false;
    int64_t report_at = 0;
    for (;;) {
        RuntimeRunPosted();
        ReadButtons();
        uint32_t wait = host_step();
        const int64_t now = esp_timer_get_time();
        if (!PowerLifecycleIsStandby()) {
            ApplyPanelVcom(display);
            if (now >= report_at) {
                report_at = now + kReportUs;
                host_report();
            }
        }
        if (!confirmed && host_running() && host_frames().shown != 0 && host_settled()) {
            confirmed = true;
            BootSlotConfirm();
            CartosRuntime::MarkReady();
            host_report();
            ESP_LOGI(TAG, "desktop shown after %lld ms", now / 1000);
        }
        // 电源键的请求不会唤醒主任务，需要轮询。
        wait = std::min<uint32_t>(wait, PowerLifecycleIsStandby() ? 200 : 30);
        ulTaskNotifyTake(pdTRUE, std::max<TickType_t>(1, pdMS_TO_TICKS(wait)));
    }
}
