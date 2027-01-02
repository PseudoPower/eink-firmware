#include <atomic>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <esp_log.h>
#include <esp_timer.h>
#include "bsp_input.h"
#include "drivers/touch/bsp_input_common.h"
#include "input.h"

static std::atomic<InputActivityCallback> s_activity_callback{nullptr};
static std::atomic<void (*)()> s_queued_callback{nullptr};
static std::atomic<bool> s_standby{false};

static bsp_key_t InputKeyToBspKey(InputKey key) {
    switch (key) {
        case InputKeyBoot:       return BSP_KEY_BOOT;
        case InputKeyPower:      return BSP_KEY_POWER;
        case InputKeyVolumeUp:   return BSP_KEY_VOL_UP;
        case InputKeyVolumeDown: return BSP_KEY_VOL_DOWN;
        default:                 return BSP_KEY_MAX;
    }
}

InputSamplingPause::InputSamplingPause() {
    if (bsp_input_t* inp = bsp_input_get();
        inp != nullptr && inp->ops != nullptr && inp->ops->set_sampling_paused != nullptr) {
        (void)inp->ops->set_sampling_paused(inp->ctx, true);
    } else {
        (void)bsp_input_common_set_sampling_paused(true);
    }
}

InputSamplingPause::~InputSamplingPause() {
    if (bsp_input_t* inp = bsp_input_get();
        inp != nullptr && inp->ops != nullptr && inp->ops->set_sampling_paused != nullptr) {
        (void)inp->ops->set_sampling_paused(inp->ctx, false);
    } else {
        (void)bsp_input_common_set_sampling_paused(false);
    }
}

bool InputSamplingPaused() {
    return bsp_input_common_is_sampling_paused();
}

static std::atomic<bool> s_overflow{false};  // 界面需取消遗失的松手手势
static QueueHandle_t InputQueue() {
    static StaticQueue_t control;
    static uint8_t storage[32 * sizeof(InputEvent)];
    static QueueHandle_t queue = xQueueCreateStatic(32, sizeof(InputEvent), storage, &control);
    return queue;
}

void InputSetActivityCallback(InputActivityCallback callback) {
    s_activity_callback.store(callback, std::memory_order_release);
}

void InputSetQueuedCallback(void (*callback)(void)) {
    s_queued_callback.store(callback, std::memory_order_release);
}

void InputSetStandby(bool standby) {
    if (standby) {
        bsp_input_common_clear_standby_presses();
    }
    s_standby.store(standby, std::memory_order_release);
}

bool InputIsStandby() {
    return s_standby.load(std::memory_order_acquire);
}

bool InputHasStandbyKey() {
    return bsp_input_common_has_standby_press();
}

bool InputTakeStandbyPress(InputKey key, int64_t* held_us) {
    if (static_cast<unsigned>(key) >= InputKeyCount || held_us == nullptr) {
        return false;
    }
    const bsp_key_t bsp_key = InputKeyToBspKey(key);
    if (bsp_input_t* inp = bsp_input_get();
        inp != nullptr && inp->ops != nullptr && inp->ops->take_standby_press_us != nullptr) {
        return inp->ops->take_standby_press_us(inp->ctx, bsp_key, held_us);
    }
    return bsp_input_common_take_standby_press_us(bsp_key, held_us);
}

bool InputPostEvent(InputKey key, InputAction action) {
    // 先记录边沿，待机收尾期间完成的按压也能按实际时长分发。
    if ((action == InputPressDown || action == InputPressUp) &&
        static_cast<unsigned>(key) < InputKeyCount && InputIsStandby()) {
        bsp_input_common_record_standby_edge(InputKeyToBspKey(key), action == InputPressDown,
                                             esp_timer_get_time());
    }
    if (auto callback = s_activity_callback.load(std::memory_order_acquire)) {
        callback(key, action);
    }
    const InputEvent event{key, action};
    if (xQueueSend(InputQueue(), &event, 0) == pdTRUE) {
        if (auto callback = s_queued_callback.load(std::memory_order_acquire)) {
            callback();
        }
        return true;
    }
    if (!s_overflow.exchange(true)) {
        ESP_LOGW("Input", "operation=enqueue result=full; gestures will be cancelled");
    }
    return false;
}

bool InputTakeEvent(InputEvent* event) {
    return event && xQueueReceive(InputQueue(), event, 0) == pdTRUE;
}

bool InputTakeOverflow() {
    return s_overflow.exchange(false);
}
