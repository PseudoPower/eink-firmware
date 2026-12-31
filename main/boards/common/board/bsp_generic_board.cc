/**
 * @file bsp_generic_board.cc
 * @brief Capability-driven generic Board implementation backed solely by
 *        components/eink_bsp/ (bsp_board_get_profile, bsp_display_get,
 *        bsp_input_get, bsp_power_get, bsp_frontlight_get, bsp_storage_get).
 */

#include <atomic>
#include <cstdint>
#include <esp_log.h>
#include <esp_timer.h>
#include "bsp_display.h"
#include "bsp_frontlight.h"
#include "bsp_input.h"
#include "bsp_power.h"
#include "bsp_profile.h"
#include "bsp_storage.h"
#include "boards/common/board/board.h"
#include "boards/common/board/wifi_board.h"
#include "boards/common/camera/camera_capture.h"
#include "boards/common/input/input.h"
#include "boards/common/monitor/system_monitor.h"
#include "boards/common/storage/SdCardManager.hpp"
#include "boards/common/storage/usb_virtual_disk.h"
#include "infra/ota/resources_upgrade.h"
#include "infra/storage/sd_paths.h"

static constexpr const char* TAG = "BspGenericBoard";

namespace {

std::atomic<bool> s_power_click{false};
std::atomic<bool> s_shutdown{false};

struct GenericKeyState {
    bool down = false;
    bool standby_gesture = false;
    int64_t down_us = 0;
};

GenericKeyState s_key_states[BSP_KEY_MAX]{};

bool MapBspKeyToInputKey(bsp_key_t bsp_key, InputKey& out_key) {
    switch (bsp_key) {
        case BSP_KEY_POWER:
            out_key = InputKeyPower;
            return true;
        case BSP_KEY_BOOT:
        case BSP_KEY_CONFIRM:
        case BSP_KEY_HOME:
            out_key = InputKeyBoot;
            return true;
        case BSP_KEY_PAGE_PREV:
        case BSP_KEY_VOL_UP:
        case BSP_KEY_BACK:
            out_key = InputKeyVolumeUp;
            return true;
        case BSP_KEY_PAGE_NEXT:
        case BSP_KEY_VOL_DOWN:
            out_key = InputKeyVolumeDown;
            return true;
        default:
            return false;
    }
}

void OnBspInputEvent(const bsp_input_event_t* event, void* /*user_ctx*/) {
    if (event == nullptr || event->type != BSP_INPUT_EVENT_KEY) {
        return;
    }
    const bsp_key_t bsp_key = event->u.key.key;
    if (static_cast<unsigned>(bsp_key) >= static_cast<unsigned>(BSP_KEY_MAX)) {
        return;
    }
    InputKey input_key = InputKeyBoot;
    if (!MapBspKeyToInputKey(bsp_key, input_key)) {
        return;
    }

    GenericKeyState& st = s_key_states[bsp_key];
    const int64_t now_us = event->timestamp_us != 0 ? event->timestamp_us : esp_timer_get_time();

    if (event->u.key.pressed) {
        st.down = true;
        st.down_us = now_us;
        st.standby_gesture = InputIsStandby();
        InputPostEvent(input_key, InputPressDown);
        return;
    }

    if (!st.down) {
        return;
    }
    st.down = false;
    const int64_t held_ms = (now_us >= st.down_us) ? ((now_us - st.down_us) / 1000) : 0;
    const bool was_standby = st.standby_gesture;
    st.standby_gesture = false;
    InputPostEvent(input_key, InputPressUp);
    if (was_standby) {
        return;
    }

    if (input_key == InputKeyPower) {
        if (held_ms >= static_cast<int64_t>(kPowerLongPressMs)) {
            s_shutdown.store(true, std::memory_order_release);
        } else {
            s_power_click.store(true, std::memory_order_release);
        }
        return;
    }

    if (held_ms >= static_cast<int64_t>(kBootLongPressMs)) {
        InputPostEvent(input_key, InputLongPress);
    } else {
        InputPostEvent(input_key, InputClick);
    }
}

}  // namespace

bool InputTakePowerClick(void) {
    return s_power_click.exchange(false, std::memory_order_acq_rel);
}

bool InputTakeShutdownRequest(void) {
    return s_shutdown.exchange(false, std::memory_order_acq_rel);
}

bool InputKeyIsDown(InputKey key) {
    bsp_input_t* inp = bsp_input_get();
    if (inp == nullptr || inp->ops == nullptr || inp->ops->is_key_pressed == nullptr) {
        return false;
    }
    switch (key) {
        case InputKeyBoot:
            return inp->ops->is_key_pressed(inp->ctx, BSP_KEY_BOOT) ||
                   inp->ops->is_key_pressed(inp->ctx, BSP_KEY_CONFIRM);
        case InputKeyPower:
            return inp->ops->is_key_pressed(inp->ctx, BSP_KEY_POWER);
        case InputKeyVolumeUp:
            return inp->ops->is_key_pressed(inp->ctx, BSP_KEY_VOL_UP) ||
                   inp->ops->is_key_pressed(inp->ctx, BSP_KEY_PAGE_PREV) ||
                   inp->ops->is_key_pressed(inp->ctx, BSP_KEY_BACK);
        case InputKeyVolumeDown:
            return inp->ops->is_key_pressed(inp->ctx, BSP_KEY_VOL_DOWN) ||
                   inp->ops->is_key_pressed(inp->ctx, BSP_KEY_PAGE_NEXT);
        default:
            return false;
    }
}

/* Generic BSP boards do not carry a hardcoded Metalio UVC/DVP camera pipeline. */
esp_err_t CameraDetect(const CameraCaptureRequest& /*request*/) {
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t CameraCapturePreview(RasterImage& /*image*/, const CameraCaptureRequest& /*request*/) {
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t CameraStreamPreview(const CameraCaptureRequest& /*request*/, CameraPreviewFrameHandler /*handler*/,
                              void* /*context*/) {
    return ESP_ERR_NOT_SUPPORTED;
}

class BspGenericBoard : public WifiBoard {
public:
    BspGenericBoard() : WifiBoard() {
        const bsp_err_t board_err = bsp_board_init();
        if (board_err != BSP_OK) {
            ESP_LOGW(TAG, "bsp_board_init returned %d", static_cast<int>(board_err));
        }

        const bsp_board_profile_t* profile = bsp_board_get_profile();
        ESP_LOGI(TAG, "Initializing generic BSP board id=%s caps=0x%08lx key_mask=0x%08lx",
                 (profile && profile->board_id) ? profile->board_id : "unknown",
                 static_cast<unsigned long>(profile ? profile->caps : 0u),
                 static_cast<unsigned long>(profile ? profile->key_mask : 0u));

        if (bsp_has_cap(BSP_CAP_SD_CARD) && bsp_storage_get() != nullptr) {
            SdCardManager::GetInstance().PrepareBootPins();
            if (!SdCardManager::GetInstance().Mount()) {
                ESP_LOGW(TAG, "SD card not mounted at boot (card may be absent)");
            } else {
                SdEnsureUploadReadme();
            }
        }
        if (bsp_has_cap(BSP_CAP_USB_MSC)) {
            UsbVirtualDisk::GetInstance().Init();
        }

        LoadPreferences();

        if (bsp_has_cap(BSP_CAP_FRONTLIGHT)) {
            if (bsp_frontlight_t* fl = bsp_frontlight_get();
                fl != nullptr && fl->ops != nullptr && fl->ops->init != nullptr) {
                (void)fl->ops->init(fl->ctx);
            }
        }

        ResourcesUpgradeApply();

        const BoardGenericHooks& hooks = BoardGetGenericHooks();
        if (hooks.create_display != nullptr) {
            display_ = hooks.create_display(false);
        }

        if (bsp_input_t* inp = bsp_input_get();
            inp != nullptr && inp->ops != nullptr && inp->ops->init != nullptr) {
            const bsp_err_t inp_err = inp->ops->init(inp->ctx, OnBspInputEvent, this);
            if (inp_err != BSP_OK) {
                ESP_LOGW(TAG, "bsp_input init failed code=%d", static_cast<int>(inp_err));
            }
        }

        SystemMonitor_Start();
        if (hooks.init_power_policy != nullptr) {
            hooks.init_power_policy(this);
        }
        if (hooks.set_display_ready != nullptr) {
            hooks.set_display_ready();
        }
    }

    std::string GetBoardType() override {
        const bsp_board_profile_t* profile = bsp_board_get_profile();
        return (profile != nullptr && profile->board_id != nullptr) ? std::string(profile->board_id)
                                                                    : std::string(BOARD_TYPE);
    }

    Display* GetDisplay() override {
        return display_ != nullptr ? display_ : WifiBoard::GetDisplay();
    }

    bool GetBatteryLevel(int& level, bool& charging, bool& discharging) override {
        bsp_power_t* pwr = bsp_power_get();
        if (pwr == nullptr || pwr->ops == nullptr || pwr->ops->read_battery == nullptr) {
            return false;
        }
        bsp_battery_info_t info{};
        if (pwr->ops->read_battery(pwr->ctx, &info) != BSP_OK || !info.valid) {
            return false;
        }
        level = static_cast<int>(info.percent);
        charging = (info.charge_state == BSP_CHARGE_CHARGING);
        discharging = (info.charge_state == BSP_CHARGE_DISCHARGING);
        return true;
    }

    esp_err_t TouchEnterSleep() override {
        if (!bsp_has_cap(BSP_CAP_TOUCH)) {
            return ESP_ERR_NOT_SUPPORTED;
        }
        bsp_input_t* inp = bsp_input_get();
        if (inp == nullptr || inp->ops == nullptr || inp->ops->sleep == nullptr) {
            return ESP_ERR_NOT_SUPPORTED;
        }
        return inp->ops->sleep(inp->ctx) == BSP_OK ? ESP_OK : ESP_FAIL;
    }

    esp_err_t TouchWakeByReset() override {
        if (!bsp_has_cap(BSP_CAP_TOUCH)) {
            return ESP_ERR_NOT_SUPPORTED;
        }
        bsp_input_t* inp = bsp_input_get();
        if (inp == nullptr || inp->ops == nullptr || inp->ops->wake == nullptr) {
            return ESP_ERR_NOT_SUPPORTED;
        }
        return inp->ops->wake(inp->ctx) == BSP_OK ? ESP_OK : ESP_FAIL;
    }

private:
    Display* display_ = nullptr;
};

DECLARE_BOARD(BspGenericBoard);
