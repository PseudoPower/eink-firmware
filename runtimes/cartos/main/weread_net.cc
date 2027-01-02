#include "weread_net.h"

#include <atomic>
#include <mutex>

#include <esp_log.h>
#include <esp_timer.h>
#include <lwip/sockets.h>

#include "network.h"
#include "wr_hal_esp32.h"

static constexpr const char* TAG = "WeReadNet";

static struct {
    std::mutex mutex;
    int socket = -1;
    std::atomic<bool> cancelled{false}, held{false};
    wr_hal_t hal{};
} s;

static bool IsCancelled(void*) { return s.cancelled || s.held; }

// 请求所在的任务才能关闭连接，其他任务只让它停止收发。
static void Interrupt() {
    std::lock_guard<std::mutex> lock(s.mutex);
    if (s.socket >= 0) ::shutdown(s.socket, SHUT_RDWR);
}

static void SocketChanged(void*, int socket) {
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        s.socket = socket;
    }
    if (IsCancelled(nullptr)) Interrupt();
}

static wr_err_t Request(void* ctx, const wr_http_req_t* req, wr_http_on_header_cb on_header, wr_http_on_body_cb on_body,
                        void* cb_ctx, wr_http_resp_t* resp) {
    if (IsCancelled(nullptr)) return WR_ERR_ABORTED;
    const int64_t from = esp_timer_get_time();
    if (!NetworkWait(IsCancelled, nullptr)) return IsCancelled(nullptr) ? WR_ERR_ABORTED : WR_ERR_HTTP;
    const int64_t ready = esp_timer_get_time();
    const wr_err_t err = s.hal.http_request(ctx, req, on_header, on_body, cb_ctx, resp);
    NetworkUsed();
    // 地址里有账号信息，不写入日志。
    ESP_LOGI(TAG, "request: %d, status %d, connected after %d ms, took %d ms", int(err), resp ? resp->status_code : 0,
             int((ready - from) / 1000), int((esp_timer_get_time() - ready) / 1000));
    return err;
}

bool WereadNetCreate(wr_hal_t* out) {
    wr_hal_esp32_cfg_t cfg{};
    cfg.nvs_namespace = "weread";
    cfg.use_psram = true;
    cfg.keep_connection = true;
    cfg.cancelled = IsCancelled;
    cfg.socket_changed = SocketChanged;
    wr_hal_esp32_t* port = wr_hal_esp32_create(&cfg);
    if (port == nullptr) return false;
    wr_hal_esp32_fill(port, &s.hal);
    *out = s.hal;
    out->http_request = Request;
    return true;
}

void WereadNetCancel(void*, bool on) {
    s.cancelled = on;
    if (on) Interrupt();
}

void WereadNetHold(bool on) {
    s.held = on;
    if (on) Interrupt();
}
