#include <driver/gpio.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include "bsp_input.h"
#include "boards/generic_s3_spi_epd/board_pins.h"
#include "drivers/touch/bsp_input_common.h"

namespace {

struct GpioKeyEntry {
    bsp_key_t  key;
    gpio_num_t gpio;
};

constexpr GpioKeyEntry kBoardKeys[] = {
    {BSP_KEY_BOOT,      BSP_PIN_BTN_BOOT},
    {BSP_KEY_PAGE_PREV, BSP_PIN_BTN_PAGE_PREV},
    {BSP_KEY_PAGE_NEXT, BSP_PIN_BTN_PAGE_NEXT},
    {BSP_KEY_BACK,      BSP_PIN_BTN_BACK},
    {BSP_KEY_CONFIRM,   BSP_PIN_BTN_CONFIRM},
};

constexpr size_t kBoardKeyCount = sizeof(kBoardKeys) / sizeof(kBoardKeys[0]);
constexpr uint32_t kPollPeriodMs = 20u;
constexpr uint8_t kDebounceTicks = 2u;

bsp_input_event_cb_t s_cb = nullptr;
void *s_cb_ctx = nullptr;
TaskHandle_t s_poll_task = nullptr;
volatile bool s_poll_run = false;
bool s_gpio_configured = false;

void configure_key_gpios(void) {
    if (s_gpio_configured) {
        return;
    }
    uint64_t mask = 0;
    for (size_t i = 0; i < kBoardKeyCount; ++i) {
        mask |= (1ULL << static_cast<unsigned>(kBoardKeys[i].gpio));
    }
    gpio_config_t cfg = {};
    cfg.pin_bit_mask = mask;
    cfg.mode         = GPIO_MODE_INPUT;
    cfg.pull_up_en   = GPIO_PULLUP_ENABLE;
    cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
    cfg.intr_type    = GPIO_INTR_DISABLE;
    (void)gpio_config(&cfg);
    s_gpio_configured = true;
}

bool read_key_raw(bsp_key_t key) {
    for (size_t i = 0; i < kBoardKeyCount; ++i) {
        if (kBoardKeys[i].key == key) {
            return gpio_get_level(kBoardKeys[i].gpio) == 0;
        }
    }
    return false;
}

void generic_key_poll_task(void *arg) {
    (void)arg;
    bool stable[kBoardKeyCount] = {};
    bool last_raw[kBoardKeyCount] = {};
    uint8_t same_count[kBoardKeyCount] = {};

    for (size_t i = 0; i < kBoardKeyCount; ++i) {
        const bool pressed = gpio_get_level(kBoardKeys[i].gpio) == 0;
        stable[i] = pressed;
        last_raw[i] = pressed;
    }

    while (s_poll_run) {
        if (!bsp_input_common_is_sampling_paused()) {
            for (size_t i = 0; i < kBoardKeyCount; ++i) {
                const bool raw = gpio_get_level(kBoardKeys[i].gpio) == 0;
                if (raw == last_raw[i]) {
                    if (same_count[i] < kDebounceTicks) {
                        ++same_count[i];
                    }
                } else {
                    last_raw[i] = raw;
                    same_count[i] = 1u;
                }
                if (same_count[i] >= kDebounceTicks && raw != stable[i]) {
                    stable[i] = raw;
                    if (s_cb != nullptr) {
                        bsp_input_event_t ev = {};
                        ev.type         = BSP_INPUT_EVENT_KEY;
                        ev.timestamp_us = esp_timer_get_time();
                        ev.u.key.key    = kBoardKeys[i].key;
                        ev.u.key.pressed = raw;
                        s_cb(&ev, s_cb_ctx);
                    }
                }
            }
        }
        vTaskDelay(pdMS_TO_TICKS(kPollPeriodMs));
    }

    s_poll_task = nullptr;
    vTaskDelete(nullptr);
}

bsp_err_t generic_input_init(void *ctx, bsp_input_event_cb_t cb, void *user_ctx) {
    (void)ctx;
    configure_key_gpios();
    s_cb = cb;
    s_cb_ctx = user_ctx;
    if (cb != nullptr && s_poll_task == nullptr) {
        s_poll_run = true;
        if (xTaskCreate(generic_key_poll_task, "bsp_keys_gen", 3072, nullptr, 5, &s_poll_task) != pdPASS) {
            s_poll_run = false;
            return BSP_ERR_NO_MEM;
        }
    }
    return BSP_OK;
}

bsp_err_t generic_input_deinit(void *ctx) {
    (void)ctx;
    if (s_poll_task != nullptr) {
        s_poll_run = false;
        for (int i = 0; i < 50 && s_poll_task != nullptr; ++i) {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }
    s_cb = nullptr;
    s_cb_ctx = nullptr;
    return BSP_OK;
}

bool generic_input_is_key_pressed(void *ctx, bsp_key_t key) {
    (void)ctx;
    configure_key_gpios();
    return read_key_raw(key);
}

bsp_err_t generic_input_set_sampling_paused(void *ctx, bool paused) {
    (void)ctx;
    return bsp_input_common_set_sampling_paused(paused);
}

bsp_err_t generic_input_sleep(void *ctx) {
    (void)ctx;
    return BSP_OK;
}

bsp_err_t generic_input_wake(void *ctx) {
    (void)ctx;
    return BSP_OK;
}

uint32_t generic_input_take_wake_key_mask(void *ctx) {
    (void)ctx;
    return bsp_input_common_take_wake_key_mask();
}

bool generic_input_take_standby_press_us(void *ctx, bsp_key_t key, int64_t *out_held_us) {
    (void)ctx;
    return bsp_input_common_take_standby_press_us(key, out_held_us);
}

const bsp_input_ops_t s_generic_input_ops = {
    .init                  = generic_input_init,
    .deinit                = generic_input_deinit,
    .is_key_pressed        = generic_input_is_key_pressed,
    .set_sampling_paused   = generic_input_set_sampling_paused,
    .sleep                 = generic_input_sleep,
    .wake                  = generic_input_wake,
    .take_wake_key_mask    = generic_input_take_wake_key_mask,
    .take_standby_press_us = generic_input_take_standby_press_us,
};

bsp_input_t s_generic_input = {
    .ops = &s_generic_input_ops,
    .ctx = nullptr,
};

}  // namespace

extern "C" bsp_input_t *bsp_input_get(void) {
    return &s_generic_input;
}
