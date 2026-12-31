/**
 * @file touch_input.c
 * @brief FT6336U：GPIO INT 下降沿唤醒 feed；按下期间 10ms 续采；盖板键归一为 BSP_KEY_COVER_*
 */

#include <string.h>
#include <driver/gpio.h>
#include <driver/i2c_master.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include "drivers/bus/bsp_bus_quiesce.h"
#include "drivers/bus/shared_i2c_bus.h"
#include "drivers/touch/bsp_input_common.h"
#include "drivers/touch/ft6336u/touch_input.h"

#define TAG "touch_input"

#define FT_REG_TD_STATUS 0x02

#define FT_EVENT_DOWN 0
#define FT_EVENT_UP 1
#define FT_EVENT_CONTACT 2

#define I2C_LOCK_MS 50
#define TOUCH_FEED_MS 10
#define TOUCH_FEED_PRIO 5
#define TOUCH_FEED_STACK 4096

#define TOUCH_EVENT_CAPACITY 32  // 最多保存 16 组无移动点击，不动态分配
#define MAX_COVER_KEYS 8

typedef struct {
    touch_input_point_t point;  // 该事件坐标、起点和早震状态
    bool pressed;               // 按下或移动为 true，抬起为 false
    bool initial;               // 按下边沿不得与移动合并
} touch_input_event_t;

typedef enum {
    BSP_TOUCH_REGION_NONE = 0,
    BSP_TOUCH_REGION_UI,
    BSP_TOUCH_REGION_COVER,
    BSP_TOUCH_REGION_IGNORED,
} bsp_touch_region_t;

static ft6336u_touch_cfg_t s_cfg = {
    .i2c_port = I2C_NUM_1,
    .i2c_addr = 0x38,
    .int_gpio = GPIO_NUM_NC,
    .panel_width = 684,
    .panel_height = 1216,
    .cover_keys = NULL,
    .cover_key_count = 0,
};
static bsp_cover_key_zone_t s_cover_keys[MAX_COVER_KEYS];
static size_t s_cover_key_count = 0;

static bool s_ok = false;
static bool s_quiesce_hook_registered = false;
static SemaphoreHandle_t s_irq_sem = NULL;
static TaskHandle_t s_feed_task = NULL;
static volatile bool s_feed_run = false;
static touch_input_sample_cb_t s_sample_cb = NULL;
static bsp_input_event_cb_t s_bsp_cb = NULL;
static void *s_bsp_cb_ctx = NULL;

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static touch_input_point_t s_ui_pt = {};
static bool s_ui_pressed = false;  // 芯片侧：屏内仍按着
static touch_input_event_t s_events[TOUCH_EVENT_CAPACITY];
static unsigned s_event_head, s_event_count;
static touch_input_point_t s_read_point;
static bool s_read_pressed, s_drop_until_release;
static uint32_t s_event_overflows;
static int64_t s_overflow_log_us;
static bool s_ui_suppress = false;
static volatile int s_feed_pause_depth = 0;  // 待机、刷屏与 Flash 排空嵌套暂停
static bool s_finger_down = false;
static uint32_t s_read_errors;
static int64_t s_error_log_us;  // 读失败日志限频

/* BSP 归一化事件状态机（仅在 touch_feed 任务上下文访问） */
static bsp_touch_region_t s_bsp_region = BSP_TOUCH_REGION_NONE;
static bsp_key_t s_bsp_cover_key = BSP_KEY_MAX;
static bool s_bsp_touch_down = false;
static int16_t s_bsp_last_x = 0;
static int16_t s_bsp_last_y = 0;

static bool is_paused_locked_or_global(void) {
    return s_feed_pause_depth > 0 || bsp_input_common_is_sampling_paused();
}

static void ft_flash_quiesce_hook(bool enter, void *user_ctx) {
    (void)user_ctx;
    touch_input_set_feed_paused(enter);
}

static esp_err_t ft_read(uint8_t reg, uint8_t *buf, size_t n) {
    if (n == 0) {
        return ESP_OK;
    }
    if (!shared_i2c_bus_lock(I2C_LOCK_MS)) {
        return ESP_ERR_TIMEOUT;
    }
    // Recheck under the bus lock so it cannot start a read after Flash/OTA drains the bus.
    if (is_paused_locked_or_global()) {
        shared_i2c_bus_unlock();
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t ret = shared_i2c_bus_transmit_receive_locked(s_cfg.i2c_port, s_cfg.i2c_addr, &reg, 1, buf, n, 50);
    shared_i2c_bus_unlock();
    return ret;
}

static bool map_to_logical(int raw_x, int raw_y, int *lx, int *ly) {
    const int w = (int)s_cfg.panel_width;
    const int h = (int)s_cfg.panel_height;
    int x = raw_x;
    int y = raw_y;
    if (raw_y >= w && raw_x < w) {
        x = raw_x;
        y = raw_y;
    } else if (raw_x >= w) {
        x = w - 1 - raw_y;
        y = raw_x;
    }
    const bool in_bounds = (x >= 0 && x < w && y >= 0 && y < h);
    if (x < 0) {
        x = 0;
    } else if (x >= w) {
        x = w - 1;
    }
    if (y < 0) {
        y = 0;
    } else if (y >= h) {
        y = h - 1;
    }
    *lx = x;
    *ly = y;
    return in_bounds;
}

static void emit_bsp_event(const bsp_input_event_t *ev) {
    bsp_input_event_cb_t cb = NULL;
    void *ctx = NULL;
    portENTER_CRITICAL(&s_mux);
    cb = s_bsp_cb;
    ctx = s_bsp_cb_ctx;
    portEXIT_CRITICAL(&s_mux);
    if (cb != NULL) {
        cb(ev, ctx);
    }
}

static void bsp_dispatch_release(bool cancelled) {
    const int64_t now = esp_timer_get_time();
    if (s_bsp_region == BSP_TOUCH_REGION_COVER && s_bsp_cover_key < BSP_KEY_MAX) {
        bsp_input_event_t ev = {
            .type = BSP_INPUT_EVENT_KEY,
            .timestamp_us = now,
            .u.key = {.key = s_bsp_cover_key, .pressed = false},
        };
        emit_bsp_event(&ev);
    } else if (s_bsp_touch_down) {
        bsp_input_event_t ev = {
            .type = BSP_INPUT_EVENT_TOUCH,
            .timestamp_us = now,
            .u.touch = {.contact_id = 0u, .pressed = false, .x = s_bsp_last_x, .y = s_bsp_last_y},
        };
        emit_bsp_event(&ev);
    }
    s_bsp_cover_key = BSP_KEY_MAX;
    s_bsp_touch_down = false;
    s_bsp_region = cancelled ? BSP_TOUCH_REGION_IGNORED : BSP_TOUCH_REGION_NONE;
}

static bool bsp_dispatch_press(int raw_x, int raw_y, int lx, int ly, bool in_bounds) {
    const int64_t now = esp_timer_get_time();
    bsp_key_t hit_key = BSP_KEY_MAX;
    const bool is_cover = bsp_input_hit_cover_key(s_cover_keys, s_cover_key_count, raw_x, raw_y, &hit_key);

    if (s_bsp_region == BSP_TOUCH_REGION_NONE) {
        if (is_cover) {
            s_bsp_region = BSP_TOUCH_REGION_COVER;
            s_bsp_cover_key = hit_key;
            bsp_input_event_t ev = {
                .type = BSP_INPUT_EVENT_KEY,
                .timestamp_us = now,
                .u.key = {.key = hit_key, .pressed = true},
            };
            emit_bsp_event(&ev);
            return true;
        }
        if (!in_bounds) {
            /* 越界非盖板触点：静默吞掉，绝不泄漏为 BSP_INPUT_EVENT_TOUCH */
            s_bsp_region = BSP_TOUCH_REGION_IGNORED;
            return true;
        }
        s_bsp_region = BSP_TOUCH_REGION_UI;
    }

    if (s_bsp_region == BSP_TOUCH_REGION_COVER) {
        if (!is_cover || hit_key != s_bsp_cover_key) {
            bsp_input_event_t ev = {
                .type = BSP_INPUT_EVENT_KEY,
                .timestamp_us = now,
                .u.key = {.key = s_bsp_cover_key, .pressed = false},
            };
            emit_bsp_event(&ev);
            s_bsp_cover_key = BSP_KEY_MAX;
            s_bsp_region = BSP_TOUCH_REGION_IGNORED;
        }
        return true;
    }

    if (s_bsp_region == BSP_TOUCH_REGION_IGNORED) {
        return true;
    }

    /* 屏内触点：上报归一化竖屏坐标 */
    s_bsp_touch_down = true;
    s_bsp_last_x = (int16_t)lx;
    s_bsp_last_y = (int16_t)ly;
    bsp_input_event_t ev = {
        .type = BSP_INPUT_EVENT_TOUCH,
        .timestamp_us = now,
        .u.touch = {.contact_id = 0u, .pressed = true, .x = s_bsp_last_x, .y = s_bsp_last_y},
    };
    emit_bsp_event(&ev);
    return false;
}

static void IRAM_ATTR touch_isr(void *arg) {
    (void)arg;
    if (s_feed_pause_depth > 0) {
        return;
    }
    BaseType_t hp = pdFALSE;
    if (s_irq_sem != NULL) {
        xSemaphoreGiveFromISR(s_irq_sem, &hp);
    }
    if (hp == pdTRUE) {
        portYIELD_FROM_ISR();
    }
}

// 只清 UI 事件，保留触摸采样任务的物理按压状态。
static void clear_ui_press_locked(void) {
    s_event_head = 0;
    s_event_count = 0;
    s_ui_pressed = false;
    s_read_pressed = false;
    s_read_point.context = 0;
}

static void publish_ui(bool pressed, int lx, int ly, int raw_x, int raw_y, uint32_t context) {
    bool overflow = false, report = false;
    uint32_t overflow_count = 0;
    portENTER_CRITICAL(&s_mux);
    if (s_ui_suppress) {
        clear_ui_press_locked();
        if (!pressed) {
            s_drop_until_release = false;
        }
    } else if (s_drop_until_release) {
        s_ui_pressed = pressed;
        if (!pressed) {
            s_drop_until_release = false;
        }
    } else {
        const bool initial = pressed && !s_ui_pressed;
        const bool changed = pressed != s_ui_pressed;
        const bool moved = pressed && (lx != s_ui_pt.x || ly != s_ui_pt.y);
        if (pressed) {
            s_ui_pt.x = lx;
            s_ui_pt.y = ly;
            s_ui_pt.raw_x = raw_x;
            s_ui_pt.raw_y = raw_y;
            s_ui_pt.context = context;
            if (initial) {
                s_ui_pt.start_x = lx;
                s_ui_pt.start_y = ly;
            }
        }
        s_ui_pressed = pressed;
        if (changed || moved) {
            const unsigned tail = (s_event_head + s_event_count + TOUCH_EVENT_CAPACITY - 1) % TOUCH_EVENT_CAPACITY;
            if (pressed && !initial && s_event_count && s_events[tail].pressed && !s_events[tail].initial) {
                s_events[tail].point = s_ui_pt;
            } else if (s_event_count < TOUCH_EVENT_CAPACITY) {
                const unsigned index = (s_event_head + s_event_count++) % TOUCH_EVENT_CAPACITY;
                s_events[index] = (touch_input_event_t){s_ui_pt, pressed, initial};
            } else {
                clear_ui_press_locked();
                s_drop_until_release = pressed;
                overflow = true;
                overflow_count = ++s_event_overflows;
                const int64_t now = esp_timer_get_time();
                if (!s_overflow_log_us || now - s_overflow_log_us >= 2000000) {
                    s_overflow_log_us = now;
                    report = true;
                }
            }
        }
    }
    portEXIT_CRITICAL(&s_mux);
    if (overflow && s_sample_cb != NULL) {
        s_sample_cb(TouchInputSampleCancelled, 0, 0, 0, 0);
    }
    if (report) {
        ESP_LOGW(TAG, "operation=touch_queue result=overflow count=%lu; gesture cancelled",
                 (unsigned long)overflow_count);
    }
}

static void release_touch_sample(bool cancelled) {
    if (!s_finger_down) {
        if (!cancelled) {
            bsp_dispatch_release(false);
            portENTER_CRITICAL(&s_mux);
            const bool cancelled_gesture = s_drop_until_release;
            s_drop_until_release = false;
            s_ui_pressed = false;
            portEXIT_CRITICAL(&s_mux);
            if (cancelled_gesture && s_sample_cb != NULL) {
                s_sample_cb(TouchInputSampleReleased, 0, 0, 0, 0);
            }
        }
        return;
    }
    s_finger_down = false;
    bsp_dispatch_release(cancelled);
    if (cancelled) {
        portENTER_CRITICAL(&s_mux);
        clear_ui_press_locked();
        s_drop_until_release = true;
        portEXIT_CRITICAL(&s_mux);
    } else {
        publish_ui(false, 0, 0, 0, 0, 0);
    }
    if (s_sample_cb != NULL) {
        s_sample_cb(cancelled ? TouchInputSampleCancelled : TouchInputSampleReleased, 0, 0, 0, 0);
    }
}

static void feed_one_sample(void) {
    uint8_t buf[6] = {0};
    esp_err_t read_result = ft_read(FT_REG_TD_STATUS, buf, sizeof(buf));
    if (read_result == ESP_ERR_INVALID_STATE) {
        return;  // Paused intentionally, not a touch-chip read failure.
    }
    if (read_result != ESP_OK) {
        ++s_read_errors;
        const int64_t now = esp_timer_get_time();
        if (!s_error_log_us || now - s_error_log_us >= 2000000) {
            s_error_log_us = now;
            ESP_LOGW(TAG, "operation=sample stage=i2c result=cancelled code=%d count=%lu pressed=%d",
                     read_result, (unsigned long)s_read_errors, s_finger_down);
        }
        release_touch_sample(true);
        return;
    }
    const int n = buf[0] & 0x0F;
    if (n == 0 || n > 2) {
        release_touch_sample(n > 2);
        return;
    }

    const int ev = (buf[1] >> 6) & 0x03;
    if (ev != FT_EVENT_DOWN && ev != FT_EVENT_CONTACT) {
        release_touch_sample(ev != FT_EVENT_UP);
        return;
    }

    const int raw_x = ((buf[1] & 0x0F) << 8) | buf[2];
    const int raw_y = ((buf[3] & 0x0F) << 8) | buf[4];
    int lx = 0;
    int ly = 0;
    const bool in_bounds = map_to_logical(raw_x, raw_y, &lx, &ly);

    static int s_last_lx = -1;
    static int s_last_ly = -1;
    const bool edge = !s_finger_down;
    if (edge || lx != s_last_lx || ly != s_last_ly) {
        ESP_LOGD(TAG, "touch %s raw=(%d,%d) logical=(%d,%d)", edge ? "down" : "move", raw_x, raw_y, lx, ly);
        s_last_lx = lx;
        s_last_ly = ly;
    }
    s_finger_down = true;

    const bool suppress_touch = bsp_dispatch_press(raw_x, raw_y, lx, ly, in_bounds);
    uint32_t context = 0;
    if (s_sample_cb != NULL) {
        context = s_sample_cb(TouchInputSamplePressed, raw_x, raw_y, lx, ly);
    } else if (suppress_touch) {
        touch_input_set_ui_suppress(true);
    } else {
        touch_input_set_ui_suppress(false);
    }
    publish_ui(true, lx, ly, raw_x, raw_y, context);
}

static void touch_feed_task(void *arg) {
    (void)arg;
    ESP_LOGI(TAG, "touch_feed start prio=%d period=%dms (INT gpio%d)", TOUCH_FEED_PRIO, TOUCH_FEED_MS,
             (int)s_cfg.int_gpio);
    while (s_feed_run) {
        if (is_paused_locked_or_global()) {
            while (xSemaphoreTake(s_irq_sem, 0) == pdTRUE) {
            }
            vTaskDelay(pdMS_TO_TICKS(TOUCH_FEED_MS));
            continue;
        }
        // IRQ is a latency hint. Poll as fallback so a missed edge cannot disable input.
        const TickType_t wait = pdMS_TO_TICKS(s_finger_down ? TOUCH_FEED_MS : 20);
        xSemaphoreTake(s_irq_sem, wait);
        if (!s_feed_run || is_paused_locked_or_global()) {
            continue;
        }
        // 合并连抖边沿
        while (xSemaphoreTake(s_irq_sem, 0) == pdTRUE) {
        }
        feed_one_sample();
        // 未读到触点但 INT 仍低时补采；按住阶段沿用周期，避免连续重复占用总线。
        if (!s_finger_down && s_cfg.int_gpio != GPIO_NUM_NC && gpio_get_level(s_cfg.int_gpio) == 0) {
            feed_one_sample();
        }
    }
    s_feed_task = NULL;
    vTaskDelete(NULL);
}

bool ft6336u_touch_init(const ft6336u_touch_cfg_t *cfg) {
    if (cfg == NULL || cfg->int_gpio == GPIO_NUM_NC || cfg->panel_width == 0u || cfg->panel_height == 0u) {
        return false;
    }
    if (s_ok) {
        return true;
    }

    s_cfg = *cfg;
    s_cover_key_count = cfg->cover_key_count < MAX_COVER_KEYS ? cfg->cover_key_count : MAX_COVER_KEYS;
    if (s_cover_key_count > 0u && cfg->cover_keys != NULL) {
        memcpy(s_cover_keys, cfg->cover_keys, s_cover_key_count * sizeof(bsp_cover_key_zone_t));
    } else {
        s_cover_key_count = 0u;
    }
    s_cfg.cover_keys = s_cover_keys;
    s_cfg.cover_key_count = s_cover_key_count;

    s_ok = false;
    s_finger_down = false;
    s_bsp_region = BSP_TOUCH_REGION_NONE;
    s_bsp_cover_key = BSP_KEY_MAX;
    s_bsp_touch_down = false;
    clear_ui_press_locked();
    s_drop_until_release = false;
    s_event_overflows = 0;
    s_overflow_log_us = s_error_log_us = 0;
    s_ui_suppress = false;
    s_feed_pause_depth = 0;

    if (s_irq_sem == NULL) {
        s_irq_sem = xSemaphoreCreateBinary();
        if (s_irq_sem == NULL) {
            ESP_LOGE(TAG, "irq sem create fail");
            return false;
        }
    }

    gpio_config_t io = {
        .pin_bit_mask = (1ULL << (unsigned)s_cfg.int_gpio),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_NEGEDGE,
    };
    gpio_config(&io);

    esp_err_t isr = gpio_install_isr_service(0);
    if (isr != ESP_OK && isr != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "gpio_install_isr_service: %s", esp_err_to_name(isr));
    }
    gpio_isr_handler_remove(s_cfg.int_gpio);
    if (gpio_isr_handler_add(s_cfg.int_gpio, touch_isr, NULL) != ESP_OK) {
        ESP_LOGE(TAG, "isr_handler_add GPIO%d fail", (int)s_cfg.int_gpio);
        return false;
    }

    if (!s_quiesce_hook_registered) {
        if (bsp_bus_register_quiesce_hook(ft_flash_quiesce_hook, NULL) == BSP_OK) {
            s_quiesce_hook_registered = true;
        }
    }

    if (s_feed_task == NULL) {
        s_feed_run = true;
        if (xTaskCreate(touch_feed_task, "touch_feed", TOUCH_FEED_STACK, NULL, TOUCH_FEED_PRIO, &s_feed_task) !=
            pdPASS) {
            s_feed_run = false;
            ESP_LOGE(TAG, "touch_feed create fail");
            gpio_isr_handler_remove(s_cfg.int_gpio);
            return false;
        }
    }

    // 上电 INT 已低：踢一脚避免漏首点
    if (gpio_get_level(s_cfg.int_gpio) == 0) {
        xSemaphoreGive(s_irq_sem);
    }

    s_ok = true;
    ESP_LOGI(TAG, "INT=GPIO%d level=%d mode=irq+feed", (int)s_cfg.int_gpio, gpio_get_level(s_cfg.int_gpio));
    return true;
}

void ft6336u_touch_deinit(void) {
    if (s_quiesce_hook_registered) {
        bsp_bus_unregister_quiesce_hook(ft_flash_quiesce_hook, NULL);
        s_quiesce_hook_registered = false;
    }
    if (s_cfg.int_gpio != GPIO_NUM_NC) {
        gpio_isr_handler_remove(s_cfg.int_gpio);
    }
    if (s_feed_task != NULL) {
        s_feed_run = false;
        if (s_irq_sem != NULL) {
            xSemaphoreGive(s_irq_sem);
        }
        for (int i = 0; i < 50 && s_feed_task != NULL; ++i) {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }
    s_ok = false;
}

void ft6336u_set_bsp_event_cb(bsp_input_event_cb_t cb, void *user_ctx) {
    portENTER_CRITICAL(&s_mux);
    s_bsp_cb = cb;
    s_bsp_cb_ctx = user_ctx;
    portEXIT_CRITICAL(&s_mux);
}

void touch_input_set_sample_cb(touch_input_sample_cb_t cb) {
    s_sample_cb = cb;
}

void touch_input_set_ui_suppress(bool suppress) {
    portENTER_CRITICAL(&s_mux);
    s_ui_suppress = suppress;
    if (suppress) {
        clear_ui_press_locked();
    }
    portEXIT_CRITICAL(&s_mux);
}

void touch_input_set_feed_paused(bool paused) {
    bool now_paused = false;
    bool edge_resume = false;
    portENTER_CRITICAL(&s_mux);
    if (paused) {
        if (s_feed_pause_depth < 100) {
            s_feed_pause_depth += 1;
        }
        // Keep sampled press/release edges while the shared bus is briefly paused.
    } else if (s_feed_pause_depth > 0) {
        s_feed_pause_depth -= 1;
        edge_resume = (s_feed_pause_depth == 0);
    }
    now_paused = (s_feed_pause_depth > 0);
    portEXIT_CRITICAL(&s_mux);
    if (edge_resume && s_irq_sem != NULL && s_cfg.int_gpio != GPIO_NUM_NC && gpio_get_level(s_cfg.int_gpio) == 0) {
        xSemaphoreGive(s_irq_sem);
    }
    if ((paused && s_feed_pause_depth == 1) || edge_resume) {
        ESP_LOGD(TAG, "feed %s depth=%d", now_paused ? "paused" : "resumed", s_feed_pause_depth);
    }
}

bool touch_input_has_pending_edges(void) {
    if (!s_ok) {
        return false;
    }
    bool pending = false;
    portENTER_CRITICAL(&s_mux);
    pending = s_event_count != 0;
    portEXIT_CRITICAL(&s_mux);
    return pending;
}

bool touch_input_read(touch_input_point_t *out) {
    if (!s_ok) {
        return false;
    }
    portENTER_CRITICAL(&s_mux);
    if (s_event_count) {
        const touch_input_event_t *event = &s_events[s_event_head];
        s_read_point = event->point;
        s_read_pressed = event->pressed;
        s_event_head = (s_event_head + 1) % TOUCH_EVENT_CAPACITY;
        --s_event_count;
    }
    const touch_input_point_t point = s_read_point;
    const bool pressed = s_read_pressed;
    portEXIT_CRITICAL(&s_mux);
    if (out != NULL) {
        *out = point;
    }
    return pressed;
}

void touch_input_discard_pending(void) {
    portENTER_CRITICAL(&s_mux);
    const bool held = s_ui_pressed || s_drop_until_release;
    clear_ui_press_locked();
    s_drop_until_release = held;
    portEXIT_CRITICAL(&s_mux);
}
