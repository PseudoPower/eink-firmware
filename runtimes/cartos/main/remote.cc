#include "remote.h"
#include "runtime.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <atomic>
#include <driver/usb_serial_jtag.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include "boards/common/input/input.h"
#include "bsp_display.h"
#include "sysmgmt/runtime_hooks.h"

static constexpr const char* TAG = "Remote";
static std::atomic<int64_t> s_input_us{0};
static std::atomic<int64_t> s_begin_us{0};
static bsp_input_event_cb_t s_touch;

void RemoteNoteInput() {
    int64_t none = 0;
    s_input_us.compare_exchange_strong(none, esp_timer_get_time());  // 一串输入从第一个算起
}

void RemoteNoteRefresh(bool begin) {
    const int64_t now = esp_timer_get_time();
    if (begin) {
        s_begin_us.store(now);
        return;
    }
    const int64_t from = s_input_us.exchange(0), start = s_begin_us.load();
    ESP_LOGI(TAG, "refresh %lld ms; input to start %lld ms, to ink %lld ms", (now - start) / 1000,
             from ? (start - from) / 1000 : -1, from ? (now - from) / 1000 : -1);
}

static void Send(const void* data, size_t size) {
    const auto* p = static_cast<const uint8_t*>(data);
    while (size != 0) {
        const int n = usb_serial_jtag_write_bytes(p, std::min<size_t>(size, 1024), pdMS_TO_TICKS(1000));
        if (n <= 0) {
            return;
        }
        p += n;
        size -= size_t(n);
    }
}

static void SendPicture() {
    bsp_display_t* display = bsp_display_get();
    bsp_framebuffer_t fb{};
    if (!display->ops->get_framebuffer || display->ops->get_framebuffer(display->ctx, &fb) != BSP_OK) {
        return;
    }
    flockfile(stdout);
    char head[64];
    const int n = snprintf(head, sizeof(head), "\n@SHOT %u %u %u %u\n", fb.width, fb.height, fb.stride_bytes, fb.format);
    Send(head, size_t(n));
    Send(fb.pixels, size_t(fb.stride_bytes) * fb.height);
    funlockfile(stdout);
}

static void Touch(int x, int y, bool down) {
    bsp_input_event_t event{};
    event.type = BSP_INPUT_EVENT_TOUCH;
    event.u.touch.x = int16_t(x);
    event.u.touch.y = int16_t(y);
    event.u.touch.pressed = down;
    s_touch(&event, nullptr);
}

static void Run(const char* line) {
    int x = 0, y = 0, x2 = 0, y2 = 0;
    char key = 0;
    if (sscanf(line, "t %d %d", &x, &y) == 2) {
        Touch(x, y, true);
        vTaskDelay(pdMS_TO_TICKS(60));
        Touch(x, y, false);
    } else if (sscanf(line, "w %d %d %d %d", &x, &y, &x2, &y2) == 4) {
        for (int i = 0; i <= 6; ++i) {
            Touch(x + (x2 - x) * i / 6, y + (y2 - y) * i / 6, true);
            vTaskDelay(pdMS_TO_TICKS(20));
        }
        Touch(x2, y2, false);
    } else if (sscanf(line, "h %d %d %d %d", &x, &y, &x2, &y2) == 4) {
        Touch(x, y, true);
        vTaskDelay(pdMS_TO_TICKS(1000));
        for (int i = 1; i <= 10; ++i) {
            Touch(x + (x2 - x) * i / 10, y + (y2 - y) * i / 10, true);
            vTaskDelay(pdMS_TO_TICKS(40));
        }
        vTaskDelay(pdMS_TO_TICKS(300));
        Touch(x2, y2, false);
    } else if (sscanf(line, "k %c", &key) == 1) {
        const InputKey id = key == 'u' ? InputKeyVolumeUp : key == 'd' ? InputKeyVolumeDown : InputKeyBoot;
        InputPostEvent(id, InputPressDown);
        vTaskDelay(pdMS_TO_TICKS(60));
        InputPostEvent(id, InputPressUp);
        InputPostEvent(id, InputClick);
    } else if (sscanf(line, "z %d", &x) == 1) {
        vTaskDelay(pdMS_TO_TICKS(x));  // 串口被 U 盘占用前先排好后面的操作
    } else if (line[0] == 'p') {
        CartosRuntimeHooks().post_to_ui([](void*) { RuntimeEnterStandby(); }, nullptr, true);
    } else if (line[0] == 's') {
        SendPicture();
    }
}

static void Listen(void*) {
    char line[64];
    size_t used = 0;
    for (;;) {
        char c;
        if (usb_serial_jtag_read_bytes(&c, 1, portMAX_DELAY) != 1) {
            continue;
        }
        if (c != '\n') {
            used = used + 1 < sizeof(line) ? used + 1 : used;
            line[used - 1] = c;
            continue;
        }
        line[used] = '\0';
        used = 0;
        Run(line);
    }
}

void RemoteStart(bsp_input_event_cb_t touch) {
    s_touch = touch;
    usb_serial_jtag_driver_config_t cfg = {.tx_buffer_size = 4096, .rx_buffer_size = 256};
    if (usb_serial_jtag_driver_install(&cfg) != ESP_OK ||
        xTaskCreate(Listen, "remote", 4096, nullptr, 4, nullptr) != pdPASS) {
        ESP_LOGE(TAG, "not available");
        return;
    }
    ESP_LOGW(TAG, "USB test input is on");
}
