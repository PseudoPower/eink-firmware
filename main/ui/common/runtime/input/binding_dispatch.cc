#include <algorithm>
#include <cstring>
#include <esp_log.h>
#include "assets/lang_config.h"
#include "boards/common/board/board.h"
#include "boards/common/display/frontlight.h"
#include "sysmgmt/power/policy/power_policy.h"
#include "ui/common/runtime/standby_presentation.h"
#include "ui/common/drawing/adapter/lv_adapter_display.h"
#include "ui/common/runtime/input/binding_dispatch.h"
#include "ui/common/runtime/input/boot_key_handler.h"
#include "ui/common/runtime/input/input_dispatch.h"
#include "ui/common/runtime/input/vk_key_handler.h"
#include "ui/common/runtime/input/vk_page_repeat.h"
#include "ui/common/runtime/lvgl/ui_dispatch.h"
#include "ui/common/runtime/modal.h"
#include "ui/common/runtime/screen_common_nav.h"

static uint32_t s_held = 0;
static uint32_t s_long = 0;
static uint32_t s_cancelled = 0;
static uint32_t s_down_dispatched = 0;  // 已在 PressDown 立即响应的纯翻页实体键，松手 Click 不重复执行
static BindingKey s_repeat_key = BindingKey::Count;

static bool Has(BindingMask mask, BindingAction action) {
    return (mask & BindingBit(action)) != 0;
}

static UiModalInput ModalInputFor(BindingMask mask) {
    if (Has(mask, BindingAction::Back)) {
        return UiModalInput::Back;
    }
    return mask == BindingBit(BindingAction::Home) ? UiModalInput::Home : UiModalInput::Other;
}

static void Release(BindingKey key) {
    const uint32_t bit = uint32_t{1} << static_cast<unsigned>(key);
    s_held &= ~bit;
    if (s_repeat_key == key) {
        VkPageRepeatStop();
        s_repeat_key = BindingKey::Count;
    }
}

static void Execute(BindingKey key, BindingMask mask, bool long_press) {
    for (unsigned action = 1; action < static_cast<unsigned>(BindingAction::Count); ++action) {
        if ((mask & (BindingMask{1} << action)) && !KeyBindingsActionSupported(static_cast<BindingAction>(action))) {
            return;
        }
    }
    if (Has(mask, BindingAction::ReaderSettings) && (std::strcmp(VkKey_ActiveScreen(), "book_read") == 0)) {
        if (auto click = VkKey_GetBootClick(VkKey_ActiveScreen())) {
            click();
        }
        return;
    }
    if (Has(mask, BindingAction::Back) && Has(mask, BindingAction::Previous)) {
        if (long_press && VkKey_OnLongPress("vk_prev")) {
            s_repeat_key = key;
            return;
        }
        VkKey_Dispatch("vk_prev");
        return;
    }
    if (Has(mask, BindingAction::Previous) || Has(mask, BindingAction::Next)) {
        if (VkKey_DispatchPage(Has(mask, BindingAction::Previous) ? "vk_prev" : "vk_next", long_press)) {
            if (long_press && VkPageRepeatIsActive()) {
                s_repeat_key = key;
            }
            return;
        }
    }
    if (Has(mask, BindingAction::Back)) {
        VkKey_Dispatch("vk_home");
        return;
    }
    if (Has(mask, BindingAction::Home)) {
        ScreenRequestHome();
        return;
    }
    if (Has(mask, BindingAction::Shutdown)) {
        PowerPolicy::GetInstance().RequestPowerOff();
        return;
    }
    if (Has(mask, BindingAction::Standby)) {
        PowerKey_OnClick();
        return;
    }
    if (Has(mask, BindingAction::FullRefresh)) {
        if (auto *display = LVAdapterDisplay::Instance()) {
            display->RequestFullOnNextCommit();
            lv_obj_invalidate(lv_screen_active());
        }
        return;
    }
    auto &light = Frontlight::GetInstance();
    if (Has(mask, BindingAction::Light)) {
        light.SetEnabled(light.cct() == FrontlightCct::kOff);
        light.SavePreferences();
        return;
    }
    if (Has(mask, BindingAction::LightUp) || Has(mask, BindingAction::LightDown)) {
        light.SetBrightness(
            std::clamp<int>(light.target_brightness() + (Has(mask, BindingAction::LightUp) ? 10 : -10), 0, 100));
        light.SavePreferences();
        return;
    }
}

void BindingDispatch(BindingKey key, InputAction action) {
    if (static_cast<unsigned>(key) >= static_cast<unsigned>(BindingKey::Count)) {
        return;
    }
    const uint32_t bit = uint32_t{1} << static_cast<unsigned>(key);
    if (action == InputCancel) {
        s_cancelled |= bit;
        s_down_dispatched &= ~bit;
        Release(key);
        return;
    }
    if (action == InputPressDown) {
        s_cancelled &= ~bit;
        s_held |= bit;
        s_long &= ~bit;
        s_down_dispatched &= ~bit;
        if (!UiInputNavigationBlocked()) {
            PowerPolicy::GetInstance().NotifyUserActivity();
            // 右侧实体翻页键未绑定独立长按动作时，按下即翻页（0ms 松手/双击等待）；长按连翻仍由 InputLongPress 接管。
            const bool phys_page_key = (key == BindingKey::VolumeUp || key == BindingKey::VolumeDown);
            if (phys_page_key && std::strcmp(VkKey_ActiveScreen(), "onboarding") != 0 &&
                KeyBindingsGet(key, true) == 0) {
                const BindingMask mask = KeyBindingsGet(key, false);
                if (mask == BindingBit(BindingAction::Previous) || mask == BindingBit(BindingAction::Next)) {
                    s_down_dispatched |= bit;
                    const int direction = Has(mask, BindingAction::Previous) ? -1 : 1;
                    if (!UiModal::HandleInput(ModalInputFor(mask), direction)) {
                        PowerCpuWorkHold cpu_work;
                        Execute(key, mask, false);
                    }
                }
            }
        }
        return;
    }
    if (action == InputPressUp) {
        Release(key);
        return;
    }
    if ((s_cancelled & bit) || UiInputNavigationBlocked()) {
        s_down_dispatched &= ~bit;
        return;
    }
    const bool long_press = action == InputLongPress;
    if (!long_press && action != InputClick && action != InputDoubleClick) {
        return;
    }
    if (!long_press && (s_down_dispatched & bit)) {
        s_down_dispatched &= ~bit;
        return;
    }
    if (!long_press && (s_long & bit)) {
        return;
    }
    if (long_press) {
        s_down_dispatched &= ~bit;
        s_long |= bit;
        constexpr uint32_t volume_keys = (uint32_t{1} << static_cast<unsigned>(BindingKey::VolumeUp)) |
                                         (uint32_t{1} << static_cast<unsigned>(BindingKey::VolumeDown));
        if ((bit & volume_keys) && (s_held & volume_keys) == volume_keys &&
            std::strcmp(VkKey_ActiveScreen(), "onboarding") == 0 && VkKey_OnLongPress("vk_volume_both")) {
            // 离页后仍可能收到另一键的长按或松手点击，直到下次按下才恢复分发。
            s_cancelled |= volume_keys;
            return;
        }
    }
    BindingMask mask = KeyBindingsGet(key, long_press);
    const bool reader_volume_key = VkKey_VolumeKeysTurnPages() &&
        ((key == BindingKey::VolumeUp && mask == BindingBit(BindingAction::Previous)) ||
         (key == BindingKey::VolumeDown && mask == BindingBit(BindingAction::Next)));
    int direction = 0;
    if (Has(mask, BindingAction::Previous)) {
        direction = -1;
    } else if (Has(mask, BindingAction::Next)) {
        direction = 1;
    }
    if (UiModal::HandleInput(ModalInputFor(mask), direction)) {
        return;
    }
    PowerPolicy::GetInstance().NotifyUserActivity();
    // 未配置长按时，只继承短按的翻页功能，不执行短按的全局回退。
    if (long_press && mask == 0) {
        mask = KeyBindingsGet(key, false) & (BindingBit(BindingAction::Previous) | BindingBit(BindingAction::Next));
    }
    PowerCpuWorkHold cpu_work;
    Execute(key, mask, long_press);
    if (reader_volume_key && action == InputDoubleClick) {
        Execute(key, mask, long_press);
    }
}

void BindingDispatchPoll() {}

void BindingDispatchCancelAll() {
    s_held = 0;
    s_long = 0;
    s_cancelled = UINT32_MAX;
    s_down_dispatched = 0;
    s_repeat_key = BindingKey::Count;
    VkPageRepeatStop();
}
