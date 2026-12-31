#include "ui/minimal/minimal_shell_app.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <mutex>
#include <new>
#include <string>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>

#include <esp_app_desc.h>
#include <esp_event.h>
#include <esp_heap_caps.h>
#include <esp_http_server.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <esp_ota_ops.h>
#include <esp_sntp.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <nvs.h>
#include <nvs_flash.h>

#include "bsp_display.h"
#include "bsp_frontlight.h"
#include "bsp_input.h"
#include "bsp_power.h"
#include "bsp_profile.h"
#include "bsp_storage.h"
#include "boards/common/storage/sd_access.h"
#include "ibr_pal/ibr_pal.h"
#include "ibr_ui/ibr_local_provider.h"
#include "ibr_ui/ibr_shell.h"
#include "infra/inkbook/ibr_pal_fs_esp32.h"
#include "infra/inkbook/ibr_pal_image_esp32.h"
#include "infra/inkbook/ibr_pal_mem_esp32.h"
#include "infra/inkbook/ibr_pal_task_esp32.h"
#include "infra/storage/sd_paths.h"
#include "infra/tasks/task_create.h"
#include "ui/common/drawing/font/rom_font.h"
#include "ui/minimal/minimal_font_pal.h"
#include "ui/minimal/minimal_system_provider.h"
#include "weread/weread.h"
#include "weread_app/weread_provider.h"
#include "wr_hal_esp32.h"

namespace {

constexpr const char *kTag = "MinimalShell";
constexpr const char *kNvsNs = "minimal_ui";
constexpr const char *kBooksRootDir = SD_MOUNT_POINT "/books";
constexpr uint32_t kShellTaskStackBytes = 16u * 1024u;
constexpr int64_t kLongPressUs = 600000;
constexpr int16_t kSwipeThresholdPx = 48;

enum class MinimalQueueKind : uint8_t {
    IbrEvent = 0,
    RequestStandby,
    RequestPowerOff,
    OpenWifiSettings,
    ForceFullClean,
};

struct MinimalQueueMsg {
    MinimalQueueKind kind = MinimalQueueKind::IbrEvent;
    ibr_event_t      ibr{};
};

/* -------------------------------------------------------------------------
 * Shared ESP32 HTTPS Transport for WeRead Provider (socket abort on sleep)
 * ------------------------------------------------------------------------- */
struct MinimalHttpTransport {
    std::mutex        sock_mu;
    int               active_fd = -1;
    std::atomic<bool> cancelled{false};
    wr_hal_esp32_t   *hal_esp = nullptr;
    wr_hal_t          wr_hal{};

    static bool IsCancelledCb(void *raw) {
        auto *self = static_cast<MinimalHttpTransport *>(raw);
        return self != nullptr && self->cancelled.load(std::memory_order_acquire);
    }

    static void OnSocketChangedCb(void *raw, int fd) {
        auto *self = static_cast<MinimalHttpTransport *>(raw);
        if (self == nullptr) {
            return;
        }
        std::lock_guard<std::mutex> guard(self->sock_mu);
        self->active_fd = fd;
        if (fd >= 0 && self->cancelled.load(std::memory_order_acquire)) {
            (void)::shutdown(fd, SHUT_RDWR);
        }
    }

    void SetCancelled(bool cancel) {
        cancelled.store(cancel, std::memory_order_release);
        if (cancel) {
            std::lock_guard<std::mutex> guard(sock_mu);
            if (active_fd >= 0) {
                (void)::shutdown(active_fd, SHUT_RDWR);
            }
        }
    }

    bool Init() {
        wr_hal_esp32_cfg_t cfg{};
        cfg.nvs_namespace  = "weread";
        cfg.use_psram      = true;
        cfg.request_ctx    = this;
        cfg.cancelled      = IsCancelledCb;
        cfg.socket_changed = OnSocketChangedCb;
        hal_esp = wr_hal_esp32_create(&cfg);
        if (hal_esp == nullptr) {
            return false;
        }
        wr_hal_esp32_fill(hal_esp, &wr_hal);
        return true;
    }

    void Destroy() {
        SetCancelled(true);
        if (hal_esp != nullptr) {
            wr_hal_esp32_destroy(hal_esp);
            hal_esp = nullptr;
        }
        std::memset(&wr_hal, 0, sizeof(wr_hal));
    }
};

struct MinimalShellRuntime {
    const bsp_board_profile_t *profile = nullptr;
    bsp_display_t             *bsp_disp = nullptr;
    bsp_input_t               *bsp_inp = nullptr;
    bsp_power_t               *bsp_pwr = nullptr;
    bsp_frontlight_t          *bsp_fl = nullptr;
    bsp_storage_t             *bsp_sto = nullptr;
    bsp_display_caps_t         disp_caps{};

    QueueHandle_t              evt_queue = nullptr;
    std::atomic<bool>          wake_queued{false};
    std::atomic<bool>          sleep_cancel_req{false};
    std::atomic<int64_t>       last_activity_us{0};

    /* Input gesture/press state (only touched in BSP input task callback) */
    bool                       touch_down = false;
    int16_t                    touch_down_x = 0;
    int16_t                    touch_down_y = 0;
    int16_t                    touch_last_x = 0;
    int16_t                    touch_last_y = 0;
    int64_t                    power_down_us = 0;
    int64_t                    boot_down_us = 0;

    /* Wi-Fi & HTTP upload state */
    std::mutex                 net_mu;
    bool                       wifi_inited = false;
    std::atomic<bool>          wifi_connected{false};
    char                       wifi_ssid[MINIMAL_SYS_SSID_MAX]{};
    char                       wifi_ip[20]{};
    httpd_handle_t             httpd = nullptr;

    /* System state persisted in NVS */
    std::mutex                 state_mu;
    minimal_sys_state_t        sys_state{};
    char                       selected_font[MINIMAL_SYS_NAME_MAX]{};

    /* Standby / Fail-closed SD resume state */
    bool                       suspended = false;
    bool                       pending_fs_reattach = false;

    /* PAL + Shell + 3 ABI V2 Providers */
    MinimalHttpTransport       http_transport;
    wr_client_t               *wr_client = nullptr;
    ibr_pal_mem_esp32_t       *mem_pal = nullptr;
    ibr_pal_fs_esp32_t        *fs_pal = nullptr;
    ibr_pal_task_esp32_t      *task_pal = nullptr;
    ibr_pal_image_esp32_t     *img_pal = nullptr;
    minimal_font_pal_t        *font_pal = nullptr;
    ibr_pal_t                  pal{};
    ibr_shell_t               *shell = nullptr;
    void                      *local_prov_ctx = nullptr;
    void                      *wra_prov_ctx = nullptr;
    void                      *sys_prov_ctx = nullptr;
};

MinimalShellRuntime *g_rt = nullptr;

/* -------------------------------------------------------------------------
 * NVS Persistence Helpers
 * ------------------------------------------------------------------------- */
void LoadSettingsFromNvs(MinimalShellRuntime *rt) {
    rt->sys_state.brightness_pct    = bsp_has_cap(BSP_CAP_FRONTLIGHT) ? 30u : 0u;
    rt->sys_state.warmth_pct        = 50u;
    rt->sys_state.refresh_profile   = static_cast<uint8_t>(MINIMAL_REFRESH_BALANCED);
    rt->sys_state.vcom_mv           = rt->disp_caps.default_vcom_mv;
    rt->sys_state.wallpaper_index   = 0u;
    rt->sys_state.sleep_timeout_sec = 180u;
    rt->sys_state.keymap_mode       = static_cast<uint8_t>(MINIMAL_KEYMAP_NORMAL);

    nvs_handle_t h = 0;
    if (nvs_open(kNvsNs, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    uint8_t u8 = 0;
    uint16_t u16 = 0;
    int16_t i16 = 0;
    if (nvs_get_u8(h, "fl_b", &u8) == ESP_OK && u8 <= 100u) rt->sys_state.brightness_pct = u8;
    if (nvs_get_u8(h, "fl_w", &u8) == ESP_OK && u8 <= 100u) rt->sys_state.warmth_pct = u8;
    if (nvs_get_u8(h, "refr", &u8) == ESP_OK && u8 <= 2u)   rt->sys_state.refresh_profile = u8;
    if (nvs_get_i16(h, "vcom", &i16) == ESP_OK && i16 > 0)  rt->sys_state.vcom_mv = i16;
    if (nvs_get_u8(h, "wall", &u8) == ESP_OK && u8 <= 2u)   rt->sys_state.wallpaper_index = u8;
    if (nvs_get_u16(h, "sleep", &u16) == ESP_OK)            rt->sys_state.sleep_timeout_sec = u16;
    if (nvs_get_u8(h, "kmap", &u8) == ESP_OK && u8 <= 1u)   rt->sys_state.keymap_mode = u8;
    size_t flen = sizeof(rt->selected_font);
    if (nvs_get_str(h, "font", rt->selected_font, &flen) != ESP_OK) {
        rt->selected_font[0] = '\0';
    }
    nvs_close(h);
}

void SaveU8Nvs(const char *key, uint8_t val) {
    nvs_handle_t h = 0;
    if (nvs_open(kNvsNs, NVS_READWRITE, &h) == ESP_OK) {
        (void)nvs_set_u8(h, key, val);
        (void)nvs_commit(h);
        nvs_close(h);
    }
}

void SaveU16Nvs(const char *key, uint16_t val) {
    nvs_handle_t h = 0;
    if (nvs_open(kNvsNs, NVS_READWRITE, &h) == ESP_OK) {
        (void)nvs_set_u16(h, key, val);
        (void)nvs_commit(h);
        nvs_close(h);
    }
}

void SaveI16Nvs(const char *key, int16_t val) {
    nvs_handle_t h = 0;
    if (nvs_open(kNvsNs, NVS_READWRITE, &h) == ESP_OK) {
        (void)nvs_set_i16(h, key, val);
        (void)nvs_commit(h);
        nvs_close(h);
    }
}

void SaveStrNvs(const char *key, const char *val) {
    nvs_handle_t h = 0;
    if (nvs_open(kNvsNs, NVS_READWRITE, &h) == ESP_OK) {
        (void)nvs_set_str(h, key, val ? val : "");
        (void)nvs_commit(h);
        nvs_close(h);
    }
}

void QueueMsg(MinimalShellRuntime *rt, const MinimalQueueMsg &msg) {
    if (rt != nullptr && rt->evt_queue != nullptr) {
        (void)xQueueSend(rt->evt_queue, &msg, 0);
    }
}

void QueueIbrKey(MinimalShellRuntime *rt, ibr_key_t key) {
    MinimalQueueMsg msg{};
    msg.kind     = MinimalQueueKind::IbrEvent;
    msg.ibr.type = IBR_EVT_KEY;
    msg.ibr.key  = key;
    QueueMsg(rt, msg);
}

/* -------------------------------------------------------------------------
 * Direct ESP Wi-Fi STA Driver (zero esp-wifi-connect / LVGL)
 * ------------------------------------------------------------------------- */
void OnWifiOrIpEvent(void *arg, esp_event_base_t base, int32_t id, void *data) {
    auto *rt = static_cast<MinimalShellRuntime *>(arg);
    if (rt == nullptr) {
        return;
    }
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        rt->wifi_connected.store(false, std::memory_order_release);
        std::lock_guard<std::mutex> guard(rt->net_mu);
        rt->wifi_ip[0] = '\0';
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        auto *ev = static_cast<ip_event_got_ip_t *>(data);
        {
            std::lock_guard<std::mutex> guard(rt->net_mu);
            std::snprintf(rt->wifi_ip, sizeof(rt->wifi_ip), IPSTR, IP2STR(&ev->ip_info.ip));
        }
        rt->wifi_connected.store(true, std::memory_order_release);
        if (rt->pal.input.wake_ui != nullptr) {
            rt->pal.input.wake_ui(rt->pal.input.ctx);
        }
    }
}

bool EnsureWifiInitialized(MinimalShellRuntime *rt) {
    std::lock_guard<std::mutex> guard(rt->net_mu);
    if (rt->wifi_inited) {
        return true;
    }
    if (esp_netif_init() != ESP_OK) {
        return false;
    }
    (void)esp_netif_create_default_wifi_sta();
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    if (esp_wifi_init(&cfg) != ESP_OK) {
        return false;
    }
    (void)esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &OnWifiOrIpEvent, rt);
    (void)esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &OnWifiOrIpEvent, rt);
    if (esp_wifi_set_mode(WIFI_MODE_STA) != ESP_OK || esp_wifi_start() != ESP_OK) {
        return false;
    }
    if (rt->profile != nullptr && rt->profile->hints.wifi_max_tx_power > 0u) {
        (void)esp_wifi_set_max_tx_power(static_cast<int8_t>(rt->profile->hints.wifi_max_tx_power));
    }
    rt->wifi_inited = true;

    /* Auto-reconnect saved SSID/pass from NVS if present */
    nvs_handle_t h = 0;
    if (nvs_open(kNvsNs, NVS_READONLY, &h) == ESP_OK) {
        char ssid[MINIMAL_SYS_SSID_MAX]{};
        char pass[MINIMAL_SYS_PASS_MAX]{};
        size_t slen = sizeof(ssid);
        size_t plen = sizeof(pass);
        if (nvs_get_str(h, "wifi_ssid", ssid, &slen) == ESP_OK && ssid[0] != '\0') {
            (void)nvs_get_str(h, "wifi_pass", pass, &plen);
            wifi_config_t wc{};
            std::strncpy(reinterpret_cast<char *>(wc.sta.ssid), ssid, sizeof(wc.sta.ssid) - 1u);
            std::strncpy(reinterpret_cast<char *>(wc.sta.password), pass, sizeof(wc.sta.password) - 1u);
            std::strncpy(rt->wifi_ssid, ssid, sizeof(rt->wifi_ssid) - 1u);
            (void)esp_wifi_set_config(WIFI_IF_STA, &wc);
            (void)esp_wifi_connect();
        }
        nvs_close(h);
    }
    return true;
}

/* -------------------------------------------------------------------------
 * Lightweight HTTP Upload Server (.ikb -> /sdcard/books, .ttf/.ef -> fonts)
 * ------------------------------------------------------------------------- */
esp_err_t HttpIndexGetHandler(httpd_req_t *req) {
    static constexpr const char kHtml[] =
        "<!doctype html><html><head><meta charset='utf-8'><title>InkBook Transfer</title></head>"
        "<body><h2>InkBook Wi-Fi Transfer</h2>"
        "<p>Upload .ikb books or .ttf/.otf/.ef fonts via POST /upload?name=filename</p>"
        "<input id='f' type='file'><button onclick='go()'>Upload</button><pre id='s'></pre>"
        "<script>async function go(){const f=document.getElementById('f').files[0];if(!f)return;"
        "document.getElementById('s').textContent='Uploading...';"
        "const r=await fetch('/upload?name='+encodeURIComponent(f.name),{method:'POST',body:f});"
        "document.getElementById('s').textContent=await r.text();}</script></body></html>";
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, kHtml, HTTPD_RESP_USE_STRLEN);
}

esp_err_t HttpUploadPostHandler(httpd_req_t *req) {
    char query[160]{};
    char raw_name[MINIMAL_SYS_NAME_MAX]{};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
        httpd_query_key_value(query, "name", raw_name, sizeof(raw_name)) != ESP_OK ||
        !SdIsValidFileName(raw_name)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid ?name=");
        return ESP_FAIL;
    }

    const char *ext = std::strrchr(raw_name, '.');
    const bool is_font = (ext != nullptr) &&
                         (::strcasecmp(ext, ".ttf") == 0 || ::strcasecmp(ext, ".otf") == 0 ||
                          ::strcasecmp(ext, ".ef") == 0);
    const char *target_dir = is_font ? SD_PATH_FONT_SRC : kBooksRootDir;

    SdAccessTransaction tx;
    if (!tx || SdAccessIsQuiescing()) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "SD unavailable");
        return ESP_FAIL;
    }
    (void)SdEnsureDir(SD_VENDOR_ROOT);
    (void)SdEnsureDir(SD_APP_ROOT);
    (void)SdEnsureDir(target_dir);

    char final_path[SD_FILE_PATH_CAPACITY]{};
    char tmp_path[SD_FILE_PATH_CAPACITY]{};
    std::snprintf(final_path, sizeof(final_path), "%s/%s", target_dir, raw_name);
    std::snprintf(tmp_path, sizeof(tmp_path), "%s/%s.tmp", target_dir, raw_name);

    FILE *fp = std::fopen(tmp_path, "wb");
    if (fp == nullptr) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Open failed");
        return ESP_FAIL;
    }

    auto *buf = static_cast<char *>(heap_caps_malloc(4096u, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (buf == nullptr) {
        buf = static_cast<char *>(heap_caps_malloc(4096u, MALLOC_CAP_8BIT));
    }
    if (buf == nullptr) {
        std::fclose(fp);
        std::remove(tmp_path);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM");
        return ESP_FAIL;
    }

    int remaining = static_cast<int>(req->content_len);
    bool ok = true;
    while (remaining > 0) {
        const int want = std::min<int>(remaining, 4096);
        const int got = httpd_req_recv(req, buf, want);
        if (got <= 0) {
            if (got == HTTPD_SOCK_ERR_TIMEOUT) {
                continue;
            }
            ok = false;
            break;
        }
        if (std::fwrite(buf, 1u, static_cast<size_t>(got), fp) != static_cast<size_t>(got)) {
            ok = false;
            break;
        }
        remaining -= got;
    }
    heap_caps_free(buf);
    if (std::fclose(fp) != 0) {
        ok = false;
    }
    if (!ok) {
        std::remove(tmp_path);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Write failed");
        return ESP_FAIL;
    }
    std::remove(final_path);
    if (std::rename(tmp_path, final_path) != 0) {
        std::remove(tmp_path);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Commit failed");
        return ESP_FAIL;
    }

    httpd_resp_sendstr(req, "OK");
    return ESP_OK;
}

void StopHttpUploadLocked(MinimalShellRuntime *rt) {
    if (rt->httpd != nullptr) {
        httpd_stop(rt->httpd);
        rt->httpd = nullptr;
    }
}

/* -------------------------------------------------------------------------
 * WeRead HTTP Backend & Storage Transaction Hooks
 * ------------------------------------------------------------------------- */
void *WraBackendCreateCtx() {
    return (g_rt != nullptr) ? &g_rt->http_transport : nullptr;
}

wr_err_t WraBackendHttpRequest(void *backend_ctx,
                               const wr_http_req_t *req,
                               wr_http_on_header_cb on_header,
                               wr_http_on_body_cb on_body,
                               void *cb_ctx,
                               wr_http_resp_t *resp) {
    auto *tr = static_cast<MinimalHttpTransport *>(
        backend_ctx ? backend_ctx : (g_rt ? &g_rt->http_transport : nullptr));
    if (tr == nullptr || tr->wr_hal.http_request == nullptr) {
        return WR_ERR_HTTP;
    }
    if (g_rt == nullptr || !g_rt->wifi_connected.load(std::memory_order_acquire)) {
        return WR_ERR_HTTP;
    }
    return tr->wr_hal.http_request(tr->wr_hal.ctx, req, on_header, on_body, cb_ctx, resp);
}

void WraBackendSetCancelled(void *backend_ctx, bool cancelled) {
    auto *tr = static_cast<MinimalHttpTransport *>(
        backend_ctx ? backend_ctx : (g_rt ? &g_rt->http_transport : nullptr));
    if (tr != nullptr) {
        tr->SetCancelled(cancelled);
    }
}

void WraBackendDestroyCtx(void * /*backend_ctx*/) {}

const wra_http_backend_t kMinimalWraHttpBackend = {
    WraBackendCreateCtx,
    WraBackendHttpRequest,
    WraBackendSetCancelled,
    WraBackendDestroyCtx,
};

bool WraStorageBegin(void * /*ctx*/, void **out_token) {
    if (out_token == nullptr) {
        return false;
    }
    *out_token = nullptr;
    if (SdAccessIsQuiescing() || SdAccessStatus().code != StorageErrorCode::None) {
        return false;
    }
    auto *tx = new (std::nothrow) SdAccessTransaction();
    if (tx == nullptr || !(*tx) || SdAccessIsQuiescing()) {
        delete tx;
        return false;
    }
    *out_token = tx;
    return true;
}

void WraStorageEnd(void * /*ctx*/, void *token) {
    delete static_cast<SdAccessTransaction *>(token);
}

const wra_platform_hooks_t kMinimalWraPlatformHooks = {
    nullptr,
    WraStorageBegin,
    WraStorageEnd,
};

/* -------------------------------------------------------------------------
 * Direct eink_bsp -> ibreader PAL Display, Input & System Callbacks
 * ------------------------------------------------------------------------- */
void PalDisplayGetCaps(void *raw_ctx, ibr_display_caps_t *out_caps) {
    auto *rt = static_cast<MinimalShellRuntime *>(raw_ctx);
    if (rt == nullptr || out_caps == nullptr || rt->profile == nullptr) {
        return;
    }
    std::memset(out_caps, 0, sizeof(*out_caps));
    out_caps->width          = rt->profile->panel.width;
    out_caps->height         = rt->profile->panel.height;
    out_caps->has_touch      = bsp_has_cap(BSP_CAP_TOUCH);
    out_caps->has_frontlight = bsp_has_cap(BSP_CAP_FRONTLIGHT);
    out_caps->gray_levels    = rt->disp_caps.gray_levels > 0u ? rt->disp_caps.gray_levels : 2u;
    if (rt->disp_caps.native_format == BSP_PIXFMT_I4) {
        out_caps->native_fmt = IKB_PIX_I4;
    } else if (rt->disp_caps.native_format == BSP_PIXFMT_L8) {
        out_caps->native_fmt = IKB_PIX_L8;
    } else {
        out_caps->native_fmt = IKB_PIX_I1;
    }
}

ikb_err_t PalDisplayPresent(void *raw_ctx, const rd_fb_t *fb, ibr_waveform_t wave) {
    auto *rt = static_cast<MinimalShellRuntime *>(raw_ctx);
    if (rt == nullptr || fb == nullptr || fb->pixels == nullptr ||
        rt->bsp_disp == nullptr || rt->bsp_disp->ops == nullptr ||
        rt->bsp_disp->ops->submit == nullptr) {
        return IKB_ERR_INVALID_ARG;
    }

    bsp_frame_view_t view{};
    view.pixels       = fb->pixels;
    view.width        = fb->width;
    view.height       = fb->height;
    view.stride_bytes = fb->stride;
    if (fb->fmt == IKB_PIX_I4) {
        view.format = BSP_PIXFMT_I4;
    } else if (fb->fmt == IKB_PIX_L8) {
        view.format = BSP_PIXFMT_L8;
    } else {
        view.format = BSP_PIXFMT_I1;
    }

    uint8_t prof = static_cast<uint8_t>(MINIMAL_REFRESH_BALANCED);
    {
        std::lock_guard<std::mutex> guard(rt->state_mu);
        prof = rt->sys_state.refresh_profile;
    }

    bsp_refresh_mode_t mode = BSP_REFRESH_FAST;
    if (wave == IBR_WAVE_FULL_CLEAN) {
        mode = BSP_REFRESH_FULL;
    } else if (wave == IBR_WAVE_GRAY_GC16) {
        mode = (prof == static_cast<uint8_t>(MINIMAL_REFRESH_CLEAR))
             ? BSP_REFRESH_CLEAR : BSP_REFRESH_BALANCED;
    } else {
        mode = (prof == static_cast<uint8_t>(MINIMAL_REFRESH_CLEAR))
             ? BSP_REFRESH_BALANCED : BSP_REFRESH_FAST;
    }

    uint32_t seq = 0u;
    const bsp_err_t err = rt->bsp_disp->ops->submit(rt->bsp_disp->ctx, &view, nullptr, mode, &seq);
    if (err != BSP_OK) {
        ESP_LOGW(kTag, "bsp_display submit failed err=%d", static_cast<int>(err));
        return IKB_ERR_IO;
    }
    if (rt->bsp_disp->ops->wait != nullptr) {
        (void)rt->bsp_disp->ops->wait(rt->bsp_disp->ctx, seq, 5000u);
    }
    return IKB_OK;
}

void OnBspInputEvent(const bsp_input_event_t *ev, void *user_ctx) {
    auto *rt = static_cast<MinimalShellRuntime *>(user_ctx);
    if (rt == nullptr || ev == nullptr) {
        return;
    }
    rt->last_activity_us.store(esp_timer_get_time(), std::memory_order_release);
    rt->sleep_cancel_req.store(true, std::memory_order_release);

    if (ev->type == BSP_INPUT_EVENT_KEY) {
        const bsp_key_t k = ev->u.key.key;
        const bool pressed = ev->u.key.pressed;

        if (k == BSP_KEY_POWER) {
            if (pressed) {
                rt->power_down_us = ev->timestamp_us;
            } else if (rt->power_down_us > 0) {
                const int64_t held_ms = (ev->timestamp_us - rt->power_down_us) / 1000;
                rt->power_down_us = 0;
                const int64_t hold_thresh = (rt->profile != nullptr && rt->profile->hints.power_off_hold_ms > 0u)
                                          ? static_cast<int64_t>(rt->profile->hints.power_off_hold_ms)
                                          : 3000;
                MinimalQueueMsg msg{};
                msg.kind = (held_ms >= hold_thresh)
                         ? MinimalQueueKind::RequestPowerOff
                         : MinimalQueueKind::RequestStandby;
                QueueMsg(rt, msg);
            }
            return;
        }

        if (k == BSP_KEY_BOOT) {
            if (pressed) {
                rt->boot_down_us = ev->timestamp_us;
            } else if (rt->boot_down_us > 0) {
                const int64_t held_us = ev->timestamp_us - rt->boot_down_us;
                rt->boot_down_us = 0;
                QueueIbrKey(rt, (held_us >= kLongPressUs) ? IBR_KEY_MENU : IBR_KEY_SELECT);
            }
            return;
        }

        if (!pressed) {
            return;
        }

        bool inverted = false;
        {
            std::lock_guard<std::mutex> guard(rt->state_mu);
            inverted = (rt->sys_state.keymap_mode == static_cast<uint8_t>(MINIMAL_KEYMAP_INVERTED));
        }

        switch (k) {
            case BSP_KEY_VOL_UP:
            case BSP_KEY_PAGE_PREV:
            case BSP_KEY_COVER_PREV:
                QueueIbrKey(rt, inverted ? IBR_KEY_NEXT : IBR_KEY_PREV);
                break;
            case BSP_KEY_VOL_DOWN:
            case BSP_KEY_PAGE_NEXT:
            case BSP_KEY_COVER_NEXT:
                QueueIbrKey(rt, inverted ? IBR_KEY_PREV : IBR_KEY_NEXT);
                break;
            case BSP_KEY_BACK:
                QueueIbrKey(rt, IBR_KEY_BACK);
                break;
            case BSP_KEY_CONFIRM:
                QueueIbrKey(rt, IBR_KEY_SELECT);
                break;
            case BSP_KEY_HOME:
            case BSP_KEY_COVER_HOME:
                QueueIbrKey(rt, IBR_KEY_HOME);
                break;
            default:
                break;
        }
        return;
    }

    if (ev->type == BSP_INPUT_EVENT_TOUCH) {
        if (ev->u.touch.pressed) {
            if (!rt->touch_down) {
                rt->touch_down   = true;
                rt->touch_down_x = ev->u.touch.x;
                rt->touch_down_y = ev->u.touch.y;
            }
            rt->touch_last_x = ev->u.touch.x;
            rt->touch_last_y = ev->u.touch.y;
        } else if (rt->touch_down) {
            rt->touch_down = false;
            const int16_t dx = static_cast<int16_t>(rt->touch_last_x - rt->touch_down_x);
            const int16_t dy = static_cast<int16_t>(rt->touch_last_y - rt->touch_down_y);
            const int16_t adx = dx < 0 ? static_cast<int16_t>(-dx) : dx;
            const int16_t ady = dy < 0 ? static_cast<int16_t>(-dy) : dy;
            if (adx >= kSwipeThresholdPx && adx >= ady) {
                QueueIbrKey(rt, (dx < 0) ? IBR_KEY_NEXT : IBR_KEY_PREV);
            } else {
                MinimalQueueMsg msg{};
                msg.kind     = MinimalQueueKind::IbrEvent;
                msg.ibr.type = IBR_EVT_TAP;
                msg.ibr.x    = rt->touch_last_x;
                msg.ibr.y    = rt->touch_last_y;
                QueueMsg(rt, msg);
            }
        }
    }
}

bool PalInputPollEvent(void * /*ctx*/, int32_t /*timeout_ms*/, ibr_event_t * /*out_evt*/) {
    return false;
}

void PalInputWakeUi(void *raw_ctx) {
    auto *rt = static_cast<MinimalShellRuntime *>(raw_ctx);
    if (rt == nullptr) {
        return;
    }
    if (rt->wake_queued.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    MinimalQueueMsg msg{};
    msg.kind     = MinimalQueueKind::IbrEvent;
    msg.ibr.type = IBR_EVT_WAKE;
    if (rt->evt_queue == nullptr || xQueueSend(rt->evt_queue, &msg, 0) != pdTRUE) {
        rt->wake_queued.store(false, std::memory_order_release);
    }
}

int8_t PalSysBatteryPercent(void *raw_ctx) {
    auto *rt = static_cast<MinimalShellRuntime *>(raw_ctx);
    if (rt == nullptr || rt->bsp_pwr == nullptr || rt->bsp_pwr->ops == nullptr ||
        rt->bsp_pwr->ops->read_battery == nullptr) {
        return -1;
    }
    bsp_battery_info_t info{};
    if (rt->bsp_pwr->ops->read_battery(rt->bsp_pwr->ctx, &info) == BSP_OK && info.valid) {
        return static_cast<int8_t>(std::min<uint8_t>(info.percent, 100u));
    }
    return -1;
}

bool PalSysNetworkOnline(void *raw_ctx) {
    auto *rt = static_cast<MinimalShellRuntime *>(raw_ctx);
    return rt != nullptr && rt->wifi_connected.load(std::memory_order_acquire);
}

void PalSysOpenNetworkSettings(void *raw_ctx) {
    auto *rt = static_cast<MinimalShellRuntime *>(raw_ctx);
    MinimalQueueMsg msg{};
    msg.kind = MinimalQueueKind::OpenWifiSettings;
    QueueMsg(rt, msg);
}

/* -------------------------------------------------------------------------
 * minimal_sys_ops_t Hardware & System Implementations
 * ------------------------------------------------------------------------- */
bool OpsGetRecentBook(void *raw, char *out_title, size_t cap) {
    auto *rt = static_cast<MinimalShellRuntime *>(raw);
    if (rt == nullptr || rt->local_prov_ctx == nullptr || out_title == nullptr || cap == 0u) {
        return false;
    }
    if (ibr_local_provider_book_count(rt->local_prov_ctx) == 0u) {
        return false;
    }
    const char *title = ibr_local_provider_book_title(rt->local_prov_ctx, 0u);
    if (title == nullptr || title[0] == '\0') {
        return false;
    }
    std::strncpy(out_title, title, cap - 1u);
    out_title[cap - 1u] = '\0';
    return true;
}

ikb_err_t OpsOpenRecentBook(void *raw) {
    auto *rt = static_cast<MinimalShellRuntime *>(raw);
    if (rt == nullptr || rt->shell == nullptr || rt->local_prov_ctx == nullptr) {
        return IKB_ERR_INVALID_ARG;
    }
    if (ibr_local_provider_book_count(rt->local_prov_ctx) == 0u) {
        return IKB_ERR_NOT_FOUND;
    }
    const ikb_err_t sw = ibr_shell_switch_provider(rt->shell, 0u);
    if (sw != IKB_OK) {
        return sw;
    }
    QueueIbrKey(rt, IBR_KEY_SELECT);
    return IKB_OK;
}

void OpsWifiGetStatus(void *raw, minimal_wifi_status_t *out) {
    auto *rt = static_cast<MinimalShellRuntime *>(raw);
    std::memset(out, 0, sizeof(*out));
    if (rt == nullptr) {
        return;
    }
    out->connected = rt->wifi_connected.load(std::memory_order_acquire);
    std::lock_guard<std::mutex> guard(rt->net_mu);
    std::strncpy(out->ssid, rt->wifi_ssid, sizeof(out->ssid) - 1u);
    std::strncpy(out->ip, rt->wifi_ip, sizeof(out->ip) - 1u);
}

ikb_err_t OpsWifiScan(void *raw, minimal_wifi_ap_t *out_aps,
                      uint32_t max_aps, uint32_t *out_count) {
    auto *rt = static_cast<MinimalShellRuntime *>(raw);
    if (out_count != nullptr) {
        *out_count = 0u;
    }
    if (rt == nullptr || out_aps == nullptr || max_aps == 0u || !EnsureWifiInitialized(rt)) {
        return IKB_ERR_IO;
    }
    wifi_scan_config_t scfg{};
    scfg.show_hidden = false;
    if (esp_wifi_scan_start(&scfg, true) != ESP_OK) {
        return IKB_ERR_IO;
    }
    uint16_t rec_cnt = static_cast<uint16_t>(std::min<uint32_t>(max_aps, MINIMAL_SYS_MAX_APS));
    auto *recs = static_cast<wifi_ap_record_t *>(
        heap_caps_calloc(rec_cnt, sizeof(wifi_ap_record_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (recs == nullptr) {
        recs = static_cast<wifi_ap_record_t *>(
            heap_caps_calloc(rec_cnt, sizeof(wifi_ap_record_t), MALLOC_CAP_8BIT));
    }
    if (recs == nullptr) {
        return IKB_ERR_NOMEM;
    }
    if (esp_wifi_scan_get_ap_records(&rec_cnt, recs) != ESP_OK) {
        heap_caps_free(recs);
        return IKB_ERR_IO;
    }
    uint32_t out_n = 0u;
    for (uint16_t i = 0u; i < rec_cnt && out_n < max_aps; ++i) {
        const char *ssid = reinterpret_cast<const char *>(recs[i].ssid);
        if (ssid[0] == '\0') {
            continue;
        }
        std::memset(&out_aps[out_n], 0, sizeof(out_aps[out_n]));
        std::strncpy(out_aps[out_n].ssid, ssid, sizeof(out_aps[out_n].ssid) - 1u);
        out_aps[out_n].rssi = recs[i].rssi;
        out_aps[out_n].open = (recs[i].authmode == WIFI_AUTH_OPEN);
        ++out_n;
    }
    heap_caps_free(recs);
    if (out_count != nullptr) {
        *out_count = out_n;
    }
    return IKB_OK;
}

ikb_err_t OpsWifiConnect(void *raw, const char *ssid, const char *password) {
    auto *rt = static_cast<MinimalShellRuntime *>(raw);
    if (rt == nullptr || ssid == nullptr || ssid[0] == '\0' || !EnsureWifiInitialized(rt)) {
        return IKB_ERR_INVALID_ARG;
    }
    wifi_config_t wc{};
    std::strncpy(reinterpret_cast<char *>(wc.sta.ssid), ssid, sizeof(wc.sta.ssid) - 1u);
    if (password != nullptr) {
        std::strncpy(reinterpret_cast<char *>(wc.sta.password), password, sizeof(wc.sta.password) - 1u);
    }
    {
        std::lock_guard<std::mutex> guard(rt->net_mu);
        std::memset(rt->wifi_ssid, 0, sizeof(rt->wifi_ssid));
        std::strncpy(rt->wifi_ssid, ssid, sizeof(rt->wifi_ssid) - 1u);
    }
    (void)esp_wifi_disconnect();
    if (esp_wifi_set_config(WIFI_IF_STA, &wc) != ESP_OK || esp_wifi_connect() != ESP_OK) {
        return IKB_ERR_IO;
    }
    SaveStrNvs("wifi_ssid", ssid);
    SaveStrNvs("wifi_pass", password ? password : "");
    return IKB_OK;
}

ikb_err_t OpsWifiDisconnect(void *raw) {
    auto *rt = static_cast<MinimalShellRuntime *>(raw);
    if (rt == nullptr || !rt->wifi_inited) {
        return IKB_OK;
    }
    (void)esp_wifi_disconnect();
    rt->wifi_connected.store(false, std::memory_order_release);
    std::lock_guard<std::mutex> guard(rt->net_mu);
    rt->wifi_ip[0] = '\0';
    return IKB_OK;
}

bool OpsUsbMscIsActive(void *raw) {
    auto *rt = static_cast<MinimalShellRuntime *>(raw);
    if (rt == nullptr || rt->bsp_sto == nullptr || rt->bsp_sto->ops == nullptr ||
        rt->bsp_sto->ops->is_usb_msc_active == nullptr) {
        return false;
    }
    return rt->bsp_sto->ops->is_usb_msc_active(rt->bsp_sto->ctx);
}

ikb_err_t OpsUsbMscSetEnabled(void *raw, bool enable) {
    auto *rt = static_cast<MinimalShellRuntime *>(raw);
    if (rt == nullptr || !bsp_has_cap(BSP_CAP_USB_MSC) ||
        rt->bsp_sto == nullptr || rt->bsp_sto->ops == nullptr) {
        return IKB_ERR_UNSUPPORTED;
    }
    if (enable) {
        if (rt->bsp_sto->ops->usb_msc_enable == nullptr) {
            return IKB_ERR_UNSUPPORTED;
        }
        if (rt->shell != nullptr) {
            ibr_shell_suspend(rt->shell);
        }
        minimal_font_pal_suspend_sd(rt->font_pal);
        SdAccessQuiesce();
        for (int i = 0; i < 100 && !SdAccessIsIdle(); ++i) {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        if (!SdAccessIsIdle()) {
            SdAccessResume();
            minimal_font_pal_resume_sd(rt->font_pal);
            if (rt->shell != nullptr) {
                (void)ibr_shell_resume(rt->shell);
            }
            return IKB_ERR_IO;
        }
        const bsp_err_t err = rt->bsp_sto->ops->usb_msc_enable(rt->bsp_sto->ctx);
        if (err != BSP_OK) {
            SdAccessResume();
            minimal_font_pal_resume_sd(rt->font_pal);
            if (rt->shell != nullptr) {
                (void)ibr_shell_resume(rt->shell);
            }
            return (err == BSP_ERR_NOT_SUPPORTED) ? IKB_ERR_UNSUPPORTED : IKB_ERR_IO;
        }
        SdAccessSetMounted(false, {StorageErrorCode::UsbOwned, StorageStage::Access, EBUSY});
        return IKB_OK;
    }

    if (rt->bsp_sto->ops->usb_msc_disable == nullptr) {
        return IKB_ERR_UNSUPPORTED;
    }
    const bsp_err_t dis_err = rt->bsp_sto->ops->usb_msc_disable(rt->bsp_sto->ctx);
    bsp_storage_mount_cfg_t mcfg{SD_MOUNT_POINT, 12u, false};
    if (rt->bsp_sto->ops->mount != nullptr &&
        rt->bsp_sto->ops->mount(rt->bsp_sto->ctx, &mcfg) == BSP_OK) {
        SdAccessSetMounted(true);
        SdAccessResume();
        minimal_font_pal_resume_sd(rt->font_pal);
        if (rt->shell != nullptr) {
            (void)ibr_shell_resume(rt->shell);
        }
    }
    return (dis_err == BSP_OK) ? IKB_OK : IKB_ERR_IO;
}

bool OpsHttpUploadIsActive(void *raw, char *out_url, size_t url_cap) {
    auto *rt = static_cast<MinimalShellRuntime *>(raw);
    if (rt == nullptr) {
        return false;
    }
    std::lock_guard<std::mutex> guard(rt->net_mu);
    const bool active = (rt->httpd != nullptr);
    if (active && out_url != nullptr && url_cap > 0u) {
        std::snprintf(out_url, url_cap, "http://%s/",
                      rt->wifi_ip[0] != '\0' ? rt->wifi_ip : "0.0.0.0");
    }
    return active;
}

ikb_err_t OpsHttpUploadSetEnabled(void *raw, bool enable) {
    auto *rt = static_cast<MinimalShellRuntime *>(raw);
    if (rt == nullptr) {
        return IKB_ERR_INVALID_ARG;
    }
    std::lock_guard<std::mutex> guard(rt->net_mu);
    if (!enable) {
        StopHttpUploadLocked(rt);
        return IKB_OK;
    }
    if (rt->httpd != nullptr) {
        return IKB_OK;
    }
    if (!rt->wifi_connected.load(std::memory_order_acquire)) {
        return IKB_ERR_IO;
    }
    httpd_config_t hcfg = HTTPD_DEFAULT_CONFIG();
    hcfg.stack_size = 8192;
    if (httpd_start(&rt->httpd, &hcfg) != ESP_OK) {
        rt->httpd = nullptr;
        return IKB_ERR_IO;
    }
    static constexpr httpd_uri_t kIdxUri = {"/", HTTP_GET, HttpIndexGetHandler, nullptr};
    static constexpr httpd_uri_t kUpUri  = {"/upload", HTTP_POST, HttpUploadPostHandler, nullptr};
    (void)httpd_register_uri_handler(rt->httpd, &kIdxUri);
    (void)httpd_register_uri_handler(rt->httpd, &kUpUri);
    return IKB_OK;
}

void OpsGetState(void *raw, minimal_sys_state_t *out) {
    auto *rt = static_cast<MinimalShellRuntime *>(raw);
    if (rt == nullptr || out == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> guard(rt->state_mu);
    *out = rt->sys_state;
    std::time_t now = std::time(nullptr);
    struct tm tm_now{};
    localtime_r(&now, &tm_now);
    if (tm_now.tm_year + 1900 >= 2024) {
        out->time_synced = true;
        std::snprintf(out->time_str, sizeof(out->time_str), "%04d-%02d-%02d %02d:%02d",
                      tm_now.tm_year + 1900, tm_now.tm_mon + 1, tm_now.tm_mday,
                      tm_now.tm_hour, tm_now.tm_min);
    } else {
        out->time_synced = false;
        std::strncpy(out->time_str, "--:--", sizeof(out->time_str) - 1u);
    }
}

ikb_err_t OpsSetFrontlight(void *raw, uint8_t b_pct, uint8_t w_pct) {
    auto *rt = static_cast<MinimalShellRuntime *>(raw);
    if (rt == nullptr || !bsp_has_cap(BSP_CAP_FRONTLIGHT) ||
        rt->bsp_fl == nullptr || rt->bsp_fl->ops == nullptr ||
        rt->bsp_fl->ops->set_output == nullptr) {
        return IKB_ERR_UNSUPPORTED;
    }
    {
        std::lock_guard<std::mutex> guard(rt->state_mu);
        rt->sys_state.brightness_pct = b_pct;
        rt->sys_state.warmth_pct     = w_pct;
    }
    SaveU8Nvs("fl_b", b_pct);
    SaveU8Nvs("fl_w", w_pct);
    return (rt->bsp_fl->ops->set_output(rt->bsp_fl->ctx, b_pct, w_pct) == BSP_OK)
         ? IKB_OK : IKB_ERR_IO;
}

ikb_err_t OpsSetRefreshProfile(void *raw, minimal_refresh_profile_t prof) {
    auto *rt = static_cast<MinimalShellRuntime *>(raw);
    if (rt == nullptr) {
        return IKB_ERR_INVALID_ARG;
    }
    {
        std::lock_guard<std::mutex> guard(rt->state_mu);
        rt->sys_state.refresh_profile = static_cast<uint8_t>(prof);
    }
    SaveU8Nvs("refr", static_cast<uint8_t>(prof));
    return IKB_OK;
}

ikb_err_t OpsSetVcomMv(void *raw, int16_t mv) {
    auto *rt = static_cast<MinimalShellRuntime *>(raw);
    if (rt == nullptr || !bsp_has_cap(BSP_CAP_VCOM_CALIB) ||
        rt->bsp_disp == nullptr || rt->bsp_disp->ops == nullptr ||
        rt->bsp_disp->ops->set_vcom_mv == nullptr) {
        return IKB_ERR_UNSUPPORTED;
    }
    if (rt->bsp_disp->ops->set_vcom_mv(rt->bsp_disp->ctx, mv) != BSP_OK) {
        return IKB_ERR_IO;
    }
    {
        std::lock_guard<std::mutex> guard(rt->state_mu);
        rt->sys_state.vcom_mv = mv;
    }
    SaveI16Nvs("vcom", mv);
    return IKB_OK;
}

ikb_err_t OpsSetWallpaperIndex(void *raw, uint8_t idx) {
    auto *rt = static_cast<MinimalShellRuntime *>(raw);
    if (rt == nullptr) {
        return IKB_ERR_INVALID_ARG;
    }
    {
        std::lock_guard<std::mutex> guard(rt->state_mu);
        rt->sys_state.wallpaper_index = idx % 3u;
    }
    SaveU8Nvs("wall", static_cast<uint8_t>(idx % 3u));
    return IKB_OK;
}

ikb_err_t OpsRequestFullClean(void *raw) {
    auto *rt = static_cast<MinimalShellRuntime *>(raw);
    MinimalQueueMsg msg{};
    msg.kind = MinimalQueueKind::ForceFullClean;
    QueueMsg(rt, msg);
    return IKB_OK;
}

void ScanFontsDir(const char *dir_path, bool want_ttf,
                  const char *active_font, const RomFontInfo &rom,
                  minimal_font_entry_t *out, uint32_t max_fonts, uint32_t *io_cnt) {
    DIR *d = ::opendir(dir_path);
    if (d == nullptr) {
        return;
    }
    while (*io_cnt < max_fonts) {
        struct dirent *de = ::readdir(d);
        if (de == nullptr) {
            break;
        }
        const char *name = de->d_name;
        if (name[0] == '.' || !SdIsValidFileName(name)) {
            continue;
        }
        const char *ext = std::strrchr(name, '.');
        if (ext == nullptr) {
            continue;
        }
        const bool is_ttf = (::strcasecmp(ext, ".ttf") == 0 || ::strcasecmp(ext, ".otf") == 0);
        const bool is_ef  = (::strcasecmp(ext, ".ef") == 0);
        if ((want_ttf && !is_ttf) || (!want_ttf && !is_ef)) {
            continue;
        }
        char full[SD_FILE_PATH_CAPACITY]{};
        std::snprintf(full, sizeof(full), "%s/%s", dir_path, name);
        struct stat st{};
        if (::stat(full, &st) != 0 || !S_ISREG(st.st_mode)) {
            continue;
        }
        auto &ent = out[(*io_cnt)++];
        std::memset(&ent, 0, sizeof(ent));
        std::strncpy(ent.filename, name, sizeof(ent.filename) - 1u);
        ent.size_bytes = static_cast<uint32_t>(st.st_size);
        ent.is_ttf     = is_ttf;
        ent.active     = (active_font != nullptr && std::strcmp(active_font, name) == 0);
        ent.in_rom     = rom.installed && (rom.filename == name);
    }
    ::closedir(d);
}

ikb_err_t OpsFontList(void *raw, minimal_font_entry_t *out,
                      uint32_t max_fonts, uint32_t *out_count) {
    auto *rt = static_cast<MinimalShellRuntime *>(raw);
    if (out_count != nullptr) {
        *out_count = 0u;
    }
    if (rt == nullptr || out == nullptr || max_fonts == 0u) {
        return IKB_ERR_INVALID_ARG;
    }
    SdAccessTransaction tx;
    if (!tx || SdAccessIsQuiescing()) {
        return IKB_ERR_IO;
    }
    const RomFontInfo rom = RomFontQuery();
    char active_copy[MINIMAL_SYS_NAME_MAX]{};
    {
        std::lock_guard<std::mutex> guard(rt->state_mu);
        std::strncpy(active_copy, rt->selected_font, sizeof(active_copy) - 1u);
    }
    uint32_t cnt = 0u;
    ScanFontsDir(SD_PATH_FONT_SRC, true, active_copy, rom, out, max_fonts, &cnt);
    ScanFontsDir(SD_PATH_FONTS, false, active_copy, rom, out, max_fonts, &cnt);
    if (out_count != nullptr) {
        *out_count = cnt;
    }
    return IKB_OK;
}

void OpsFontGetRomStatus(void * /*raw*/, minimal_rom_font_status_t *out) {
    std::memset(out, 0, sizeof(*out));
    const RomFontInfo info = RomFontQuery();
    out->supported      = info.supported;
    out->installed      = info.installed;
    out->size_bytes     = info.size_bytes;
    out->capacity_bytes = info.capacity_bytes;
    if (!info.filename.empty()) {
        std::strncpy(out->filename, info.filename.c_str(), sizeof(out->filename) - 1u);
    }
}

ikb_err_t OpsFontSelect(void *raw, const char *filename) {
    auto *rt = static_cast<MinimalShellRuntime *>(raw);
    if (rt == nullptr) {
        return IKB_ERR_INVALID_ARG;
    }
    {
        std::lock_guard<std::mutex> guard(rt->state_mu);
        std::memset(rt->selected_font, 0, sizeof(rt->selected_font));
        if (filename != nullptr) {
            std::strncpy(rt->selected_font, filename, sizeof(rt->selected_font) - 1u);
        }
    }
    SaveStrNvs("font", filename ? filename : "");
    minimal_font_pal_set_book_font(rt->font_pal, filename);
    return IKB_OK;
}

struct RomFlashJob {
    char              sd_path[SD_FILE_PATH_CAPACITY]{};
    char              filename[MINIMAL_SYS_NAME_MAX]{};
    bool              clear_only = false;
    RomFontStatus     status = RomFontStatus::kFlashError;
    SemaphoreHandle_t done = nullptr;
};

void RomFlashWorkerTask(void *arg) {
    auto *job = static_cast<RomFlashJob *>(arg);
    if (job->clear_only) {
        job->status = RomFontClear();
    } else {
        job->status = RomFontInstallFromFile(job->sd_path, job->filename);
    }
    xSemaphoreGive(job->done);
    vTaskDelete(nullptr);
}

ikb_err_t RunRomFlashOnDramStack(RomFlashJob *job) {
    job->done = xSemaphoreCreateBinary();
    if (job->done == nullptr) {
        return IKB_ERR_NOMEM;
    }
    if (FirmwareCreateTask(RomFlashWorkerTask, "min_rom_flash", 8192, job,
                           tskIDLE_PRIORITY + 3, nullptr, tskNO_AFFINITY, 0) != pdPASS) {
        vSemaphoreDelete(job->done);
        return IKB_ERR_NOMEM;
    }
    (void)xSemaphoreTake(job->done, portMAX_DELAY);
    vSemaphoreDelete(job->done);
    return (job->status == RomFontStatus::kOk) ? IKB_OK : IKB_ERR_IO;
}

ikb_err_t OpsFontInstallRom(void *raw, const char *filename) {
    auto *rt = static_cast<MinimalShellRuntime *>(raw);
    if (rt == nullptr || filename == nullptr || filename[0] == '\0' || !RomFontSupported()) {
        return IKB_ERR_UNSUPPORTED;
    }
    minimal_font_pal_release_rom(rt->font_pal);
    auto *job = new (std::nothrow) RomFlashJob();
    if (job == nullptr) {
        return IKB_ERR_NOMEM;
    }
    std::snprintf(job->sd_path, sizeof(job->sd_path), "%s/%s", SD_PATH_FONT_SRC, filename);
    std::strncpy(job->filename, filename, sizeof(job->filename) - 1u);
    job->clear_only = false;
    const ikb_err_t err = RunRomFlashOnDramStack(job);
    delete job;
    if (err == IKB_OK) {
        (void)OpsFontSelect(rt, kRomFontFile);
    }
    return err;
}

ikb_err_t OpsFontClearRom(void *raw) {
    auto *rt = static_cast<MinimalShellRuntime *>(raw);
    if (rt == nullptr || !RomFontSupported()) {
        return IKB_ERR_UNSUPPORTED;
    }
    minimal_font_pal_release_rom(rt->font_pal);
    auto *job = new (std::nothrow) RomFlashJob();
    if (job == nullptr) {
        return IKB_ERR_NOMEM;
    }
    job->clear_only = true;
    const ikb_err_t err = RunRomFlashOnDramStack(job);
    delete job;
    return err;
}

ikb_err_t OpsSetSleepTimeout(void *raw, uint16_t sec) {
    auto *rt = static_cast<MinimalShellRuntime *>(raw);
    if (rt == nullptr) {
        return IKB_ERR_INVALID_ARG;
    }
    {
        std::lock_guard<std::mutex> guard(rt->state_mu);
        rt->sys_state.sleep_timeout_sec = sec;
    }
    SaveU16Nvs("sleep", sec);
    return IKB_OK;
}

ikb_err_t OpsSetKeymapMode(void *raw, minimal_keymap_mode_t mode) {
    auto *rt = static_cast<MinimalShellRuntime *>(raw);
    if (rt == nullptr) {
        return IKB_ERR_INVALID_ARG;
    }
    {
        std::lock_guard<std::mutex> guard(rt->state_mu);
        rt->sys_state.keymap_mode = static_cast<uint8_t>(mode);
    }
    SaveU8Nvs("kmap", static_cast<uint8_t>(mode));
    return IKB_OK;
}

ikb_err_t OpsSyncTime(void *raw) {
    auto *rt = static_cast<MinimalShellRuntime *>(raw);
    if (rt == nullptr || !rt->wifi_connected.load(std::memory_order_acquire)) {
        return IKB_ERR_IO;
    }
    setenv("TZ", "CST-8", 1);
    tzset();
    if (!esp_sntp_enabled()) {
        esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
        esp_sntp_setservername(0, "ntp.aliyun.com");
        esp_sntp_setservername(1, "pool.ntp.org");
        esp_sntp_init();
    } else {
        (void)esp_sntp_restart();
    }
    return IKB_OK;
}

ikb_err_t OpsEnterStandby(void *raw) {
    auto *rt = static_cast<MinimalShellRuntime *>(raw);
    MinimalQueueMsg msg{};
    msg.kind = MinimalQueueKind::RequestStandby;
    QueueMsg(rt, msg);
    return IKB_OK;
}

ikb_err_t OpsOtaCheckSd(void * /*raw*/, minimal_ota_info_t *out) {
    std::memset(out, 0, sizeof(*out));
    SdAccessTransaction tx;
    if (!tx || SdAccessIsQuiescing()) {
        return IKB_ERR_IO;
    }
    static constexpr const char *kCandidates[] = {
        SD_MOUNT_POINT "/firmware.bin",
        SD_MOUNT_POINT "/update.bin",
        SD_PATH_OTA_FIRMWARE,
    };
    for (const char *path : kCandidates) {
        struct stat st{};
        if (::stat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 65536) {
            continue;
        }
        FILE *fp = std::fopen(path, "rb");
        if (fp == nullptr) {
            continue;
        }
        uint8_t magic = 0u;
        const size_t got = std::fread(&magic, 1u, 1u, fp);
        std::fclose(fp);
        if (got == 1u && magic == 0xE9u) {
            out->available  = true;
            out->size_bytes = static_cast<uint32_t>(st.st_size);
            const char *base = std::strrchr(path, '/');
            std::strncpy(out->filename, base ? (base + 1) : path, sizeof(out->filename) - 1u);
            return IKB_OK;
        }
    }
    return IKB_OK;
}

ikb_err_t OpsOtaApplySd(void *raw, const char *filename) {
    auto *rt = static_cast<MinimalShellRuntime *>(raw);
    if (rt == nullptr || filename == nullptr || !SdIsValidFileName(filename)) {
        return IKB_ERR_INVALID_ARG;
    }
    const esp_partition_t *update_part = esp_ota_get_next_update_partition(nullptr);
    if (update_part == nullptr) {
        return IKB_ERR_UNSUPPORTED;
    }

    char path[SD_FILE_PATH_CAPACITY]{};
    std::snprintf(path, sizeof(path), "%s/%s", SD_MOUNT_POINT, filename);

    SdAccessTransaction tx;
    if (!tx || SdAccessIsQuiescing()) {
        return IKB_ERR_IO;
    }
    FILE *fp = std::fopen(path, "rb");
    if (fp == nullptr) {
        return IKB_ERR_NOT_FOUND;
    }

    esp_ota_handle_t ota_h = 0;
    if (esp_ota_begin(update_part, OTA_SIZE_UNKNOWN, &ota_h) != ESP_OK) {
        std::fclose(fp);
        return IKB_ERR_IO;
    }

    auto *buf = static_cast<uint8_t *>(heap_caps_malloc(4096u, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    if (buf == nullptr) {
        (void)esp_ota_abort(ota_h);
        std::fclose(fp);
        return IKB_ERR_NOMEM;
    }

    bool ok = true;
    for (;;) {
        const size_t n = std::fread(buf, 1u, 4096u, fp);
        if (n > 0u && esp_ota_write(ota_h, buf, n) != ESP_OK) {
            ok = false;
            break;
        }
        if (n < 4096u) {
            if (std::ferror(fp)) {
                ok = false;
            }
            break;
        }
        vTaskDelay(1);
    }
    heap_caps_free(buf);
    std::fclose(fp);

    if (!ok || esp_ota_end(ota_h) != ESP_OK ||
        esp_ota_set_boot_partition(update_part) != ESP_OK) {
        if (!ok) {
            (void)esp_ota_abort(ota_h);
        }
        return IKB_ERR_IO;
    }

    ESP_LOGI(kTag, "SD OTA applied (%s); rebooting...", filename);
    vTaskDelay(pdMS_TO_TICKS(200));
    esp_restart();
    return IKB_OK;
}

/* -------------------------------------------------------------------------
 * Standby Light-Sleep Sequence (strictly follows docs/eink-bsp-contract.md §4.1)
 * ------------------------------------------------------------------------- */
bool SleepCancelCb(void *ctx) {
    auto *rt = static_cast<MinimalShellRuntime *>(ctx);
    return rt != nullptr && rt->sleep_cancel_req.load(std::memory_order_acquire);
}

void PerformStandbyCycle(MinimalShellRuntime *rt) {
    if (rt == nullptr || rt->suspended) {
        return;
    }
    ESP_LOGI(kTag, "entering standby light sleep");
    rt->suspended = true;
    rt->sleep_cancel_req.store(false, std::memory_order_release);

    /* 1. Cancel HTTP transport & stop HTTP upload server */
    rt->http_transport.SetCancelled(true);
    {
        std::lock_guard<std::mutex> guard(rt->net_mu);
        StopHttpUploadLocked(rt);
    }

    /* 2. Suspend ibreader shell -> drain tasks -> detach_all (0 open handles) */
    if (rt->shell != nullptr) {
        ibr_shell_suspend(rt->shell);
    }
    minimal_font_pal_suspend_sd(rt->font_pal);
    SdAccessQuiesce();
    for (int i = 0; i < 100 && !SdAccessIsIdle(); ++i) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    /* 3. Park SD -> frontlight off -> input sleep -> display sleep */
    if (rt->bsp_sto != nullptr && rt->bsp_sto->ops != nullptr &&
        rt->bsp_sto->ops->park_for_sleep != nullptr) {
        (void)rt->bsp_sto->ops->park_for_sleep(rt->bsp_sto->ctx);
        SdAccessSetMounted(false);
    }
    if (rt->bsp_fl != nullptr && rt->bsp_fl->ops != nullptr &&
        rt->bsp_fl->ops->force_off != nullptr) {
        (void)rt->bsp_fl->ops->force_off(rt->bsp_fl->ctx);
    }
    if (rt->bsp_inp != nullptr && rt->bsp_inp->ops != nullptr &&
        rt->bsp_inp->ops->sleep != nullptr) {
        (void)rt->bsp_inp->ops->sleep(rt->bsp_inp->ctx);
    }
    if (rt->bsp_disp != nullptr && rt->bsp_disp->ops != nullptr &&
        rt->bsp_disp->ops->sleep != nullptr) {
        (void)rt->bsp_disp->ops->sleep(rt->bsp_disp->ctx);
    }

    /* 4. Enter SoC light sleep */
    if (rt->bsp_pwr != nullptr && rt->bsp_pwr->ops != nullptr) {
        if (rt->bsp_pwr->ops->prepare_light_sleep != nullptr) {
            (void)rt->bsp_pwr->ops->prepare_light_sleep(rt->bsp_pwr->ctx);
        }
        if (rt->bsp_pwr->ops->enter_light_sleep != nullptr) {
            (void)rt->bsp_pwr->ops->enter_light_sleep(rt->bsp_pwr->ctx, 0u, SleepCancelCb, rt);
        }
        /* 5. Resume power -> display -> input -> frontlight */
        if (rt->bsp_pwr->ops->resume_from_sleep != nullptr) {
            (void)rt->bsp_pwr->ops->resume_from_sleep(rt->bsp_pwr->ctx);
        }
    }
    if (rt->bsp_disp != nullptr && rt->bsp_disp->ops != nullptr &&
        rt->bsp_disp->ops->wake != nullptr) {
        (void)rt->bsp_disp->ops->wake(rt->bsp_disp->ctx);
    }
    if (rt->bsp_inp != nullptr && rt->bsp_inp->ops != nullptr) {
        if (rt->bsp_inp->ops->wake != nullptr) {
            (void)rt->bsp_inp->ops->wake(rt->bsp_inp->ctx);
        }
        if (rt->bsp_inp->ops->take_wake_key_mask != nullptr) {
            (void)rt->bsp_inp->ops->take_wake_key_mask(rt->bsp_inp->ctx);
        }
    }
    if (rt->bsp_fl != nullptr && rt->bsp_fl->ops != nullptr &&
        rt->bsp_fl->ops->set_output != nullptr && bsp_has_cap(BSP_CAP_FRONTLIGHT)) {
        uint8_t b = 0u, w = 50u;
        {
            std::lock_guard<std::mutex> guard(rt->state_mu);
            b = rt->sys_state.brightness_pct;
            w = rt->sys_state.warmth_pct;
        }
        (void)rt->bsp_fl->ops->set_output(rt->bsp_fl->ctx, b, w);
    }

    /* 6. Fail-closed SD restore & shell resume */
    bool storage_ok = true;
    if (rt->bsp_sto != nullptr && rt->bsp_sto->ops != nullptr &&
        rt->bsp_sto->ops->restore_from_sleep != nullptr && bsp_has_cap(BSP_CAP_SD_CARD)) {
        storage_ok = (rt->bsp_sto->ops->restore_from_sleep(rt->bsp_sto->ctx) == BSP_OK);
    }
    if (storage_ok) {
        if (bsp_has_cap(BSP_CAP_SD_CARD)) {
            SdAccessSetMounted(true);
        }
        SdAccessResume();
        minimal_font_pal_resume_sd(rt->font_pal);
        rt->http_transport.SetCancelled(false);
        const ikb_err_t res_err = (rt->shell != nullptr) ? ibr_shell_resume(rt->shell) : IKB_OK;
        rt->pending_fs_reattach = (res_err != IKB_OK);
        if (rt->pending_fs_reattach) {
            minimal_font_pal_suspend_sd(rt->font_pal);
            ESP_LOGW(kTag, "fail-closed standby resume deferred (err=%d)", static_cast<int>(res_err));
        }
    } else {
        SdAccessSetMounted(false);
        rt->pending_fs_reattach = true;
        ESP_LOGW(kTag, "SD restore_from_sleep failed; keeping shell suspended (fail-closed)");
    }

    rt->suspended = false;
    rt->last_activity_us.store(esp_timer_get_time(), std::memory_order_release);
}

void PerformPowerOff(MinimalShellRuntime *rt) {
    if (rt == nullptr) {
        return;
    }
    ESP_LOGI(kTag, "powering off");
    rt->http_transport.SetCancelled(true);
    if (rt->shell != nullptr) {
        ibr_shell_suspend(rt->shell);
    }
    minimal_font_pal_suspend_sd(rt->font_pal);
    SdAccessQuiesce();
    if (rt->bsp_sto != nullptr && rt->bsp_sto->ops != nullptr &&
        rt->bsp_sto->ops->park_for_sleep != nullptr) {
        (void)rt->bsp_sto->ops->park_for_sleep(rt->bsp_sto->ctx);
    }
    if (rt->bsp_fl != nullptr && rt->bsp_fl->ops != nullptr &&
        rt->bsp_fl->ops->force_off != nullptr) {
        (void)rt->bsp_fl->ops->force_off(rt->bsp_fl->ctx);
    }
    if (rt->bsp_pwr != nullptr && rt->bsp_pwr->ops != nullptr) {
        if (rt->bsp_pwr->ops->prepare_power_off != nullptr) {
            (void)rt->bsp_pwr->ops->prepare_power_off(rt->bsp_pwr->ctx);
        }
        if (bsp_has_cap(BSP_CAP_HW_POWER_OFF) && rt->bsp_pwr->ops->power_off != nullptr) {
            if (rt->bsp_pwr->ops->power_off(rt->bsp_pwr->ctx) == BSP_OK) {
                vTaskDelay(pdMS_TO_TICKS(500));
            }
        }
        if (rt->bsp_pwr->ops->enter_deep_sleep != nullptr) {
            (void)rt->bsp_pwr->ops->enter_deep_sleep(rt->bsp_pwr->ctx);
        }
    }
}

/* -------------------------------------------------------------------------
 * Minimal Shell Main Loop Task
 * ------------------------------------------------------------------------- */
void MinimalShellTask(void *arg) {
    auto *rt = static_cast<MinimalShellRuntime *>(arg);

    /* 1. Direct eink_bsp hardware bring-up (docs/eink-bsp-contract.md §4.1) */
    (void)bsp_board_init();
    rt->profile  = bsp_board_get_profile();
    rt->bsp_disp = bsp_display_get();
    rt->bsp_inp  = bsp_input_get();
    rt->bsp_pwr  = bsp_power_get();
    rt->bsp_fl   = bsp_frontlight_get();
    rt->bsp_sto  = bsp_storage_get();

    if (rt->bsp_disp != nullptr && rt->bsp_disp->ops != nullptr) {
        if (rt->bsp_disp->ops->init != nullptr) {
            (void)rt->bsp_disp->ops->init(rt->bsp_disp->ctx);
        }
        if (rt->bsp_disp->ops->get_caps != nullptr) {
            rt->bsp_disp->ops->get_caps(rt->bsp_disp->ctx, &rt->disp_caps);
        }
    }

    LoadSettingsFromNvs(rt);

    if (rt->bsp_disp != nullptr && rt->bsp_disp->ops != nullptr &&
        rt->bsp_disp->ops->set_vcom_mv != nullptr &&
        bsp_has_cap(BSP_CAP_VCOM_CALIB) && rt->disp_caps.supports_vcom &&
        rt->sys_state.vcom_mv > 0) {
        (void)rt->bsp_disp->ops->set_vcom_mv(rt->bsp_disp->ctx, rt->sys_state.vcom_mv);
    }

    if (rt->bsp_inp != nullptr && rt->bsp_inp->ops != nullptr &&
        rt->bsp_inp->ops->init != nullptr) {
        (void)rt->bsp_inp->ops->init(rt->bsp_inp->ctx, OnBspInputEvent, rt);
    }

    if (rt->bsp_fl != nullptr && rt->bsp_fl->ops != nullptr &&
        bsp_has_cap(BSP_CAP_FRONTLIGHT)) {
        if (rt->bsp_fl->ops->init != nullptr) {
            (void)rt->bsp_fl->ops->init(rt->bsp_fl->ctx);
        }
        if (rt->bsp_fl->ops->set_output != nullptr) {
            (void)rt->bsp_fl->ops->set_output(rt->bsp_fl->ctx,
                                              rt->sys_state.brightness_pct,
                                              rt->sys_state.warmth_pct);
        }
    }

    if (rt->bsp_sto != nullptr && rt->bsp_sto->ops != nullptr &&
        rt->bsp_sto->ops->mount != nullptr && bsp_has_cap(BSP_CAP_SD_CARD)) {
        bsp_storage_mount_cfg_t mcfg{SD_MOUNT_POINT, 12u, false};
        if (rt->bsp_sto->ops->mount(rt->bsp_sto->ctx, &mcfg) == BSP_OK) {
            SdAccessSetMounted(true);
            SdAccessTransaction tx;
            if (tx) {
                (void)SdEnsureDir(kBooksRootDir);
                (void)SdEnsureDir(SD_PATH_WEREAD);
            }
        }
    }

    /* 2. Build Zero-LVGL ibreader PAL */
    ibr_pal_mem_esp32_cfg_t mcfg{};
    ibr_pal_mem_esp32_cfg_default(&mcfg);
    ibr_pal_task_esp32_cfg_t tcfg{};
    ibr_pal_task_esp32_cfg_default(&tcfg);

    if (ibr_pal_mem_esp32_create(&rt->mem_pal, &mcfg) == IKB_OK) {
        ibr_pal_mem_esp32_bind(rt->mem_pal, &rt->pal);
    }
    if (ibr_pal_fs_esp32_create(&rt->fs_pal) == IKB_OK) {
        ibr_pal_fs_esp32_bind(rt->fs_pal, &rt->pal);
    }
    if (ibr_pal_task_esp32_create(&rt->task_pal, &tcfg) == IKB_OK) {
        ibr_pal_task_esp32_bind(rt->task_pal, &rt->pal);
    }
    if (ibr_pal_image_esp32_create(&rt->img_pal, &rt->pal.large_alloc) == IKB_OK) {
        ibr_pal_image_esp32_bind(rt->img_pal, &rt->pal);
    }
    if (minimal_font_pal_create(&rt->font_pal) == IKB_OK) {
        minimal_font_pal_bind(rt->font_pal, &rt->pal);
        minimal_font_pal_set_book_font(rt->font_pal, rt->selected_font);
    }

    rt->pal.display.get_caps          = PalDisplayGetCaps;
    rt->pal.display.present           = PalDisplayPresent;
    rt->pal.display.ctx               = rt;
    rt->pal.input.poll_event          = PalInputPollEvent;
    rt->pal.input.wake_ui             = PalInputWakeUi;
    rt->pal.input.ctx                 = rt;
    rt->pal.sys.battery_percent       = PalSysBatteryPercent;
    rt->pal.sys.network_online        = PalSysNetworkOnline;
    rt->pal.sys.open_network_settings = PalSysOpenNetworkSettings;
    rt->pal.sys.ctx                   = rt;

    if (rt->pal.fs.recover_dir != nullptr && SdAccessStatus().code == StorageErrorCode::None) {
        (void)rt->pal.fs.recover_dir(rt->pal.fs.ctx, kBooksRootDir);
    }

    /* 3. Create ibreader ABI V2 Shell and mount all 3 providers */
    ibr_shell_cfg_t scfg{};
    ibr_shell_cfg_default(&scfg);
    scfg.pal              = &rt->pal;
    scfg.books_dir        = kBooksRootDir;
    scfg.cache_dir        = SD_PATH_WEREAD;
    scfg.enable_prerender = true;

    if (ibr_shell_create(&rt->shell, &scfg) != IKB_OK) {
        ESP_LOGE(kTag, "ibr_shell_create failed");
        vTaskDelete(nullptr);
        return;
    }

    /* Provider 0: Local .ikb Bookshelf */
    (void)ibr_shell_add_provider(rt->shell, ibr_local_provider_get(), &rt->local_prov_ctx);

    /* Provider 1: WeRead (weread-app) */
    if (rt->http_transport.Init()) {
        weread_provider_set_http_backend(&kMinimalWraHttpBackend);
        weread_provider_set_platform_hooks(&kMinimalWraPlatformHooks);
        if (ibr_shell_add_provider(rt->shell, weread_provider_get(), &rt->wra_prov_ctx) == IKB_OK) {
            rt->wr_client = wr_client_create(&rt->http_transport.wr_hal, nullptr);
            if (rt->wr_client != nullptr) {
                (void)wr_client_device_id(rt->wr_client);
                SdAccessTransaction tx;
                if (tx && !SdAccessIsQuiescing()) {
                    (void)wr_client_set_cache_dir(rt->wr_client, SD_PATH_WEREAD);
                }
                (void)weread_provider_attach_client(rt->wra_prov_ctx, rt->wr_client, false);
            }
        }
    }

    /* Provider 2: Minimalist System Center (pure C11, capability-driven) */
    minimal_sys_cfg_t syscfg{};
    syscfg.profile                         = rt->profile;
    syscfg.disp_caps                       = rt->disp_caps;
    syscfg.fw_version                      = esp_app_get_description()->version;
    syscfg.ops.ctx                         = rt;
    syscfg.ops.get_recent_book             = OpsGetRecentBook;
    syscfg.ops.open_recent_book            = OpsOpenRecentBook;
    syscfg.ops.wifi_get_status             = OpsWifiGetStatus;
    syscfg.ops.wifi_scan                   = OpsWifiScan;
    syscfg.ops.wifi_connect                = OpsWifiConnect;
    syscfg.ops.wifi_disconnect             = OpsWifiDisconnect;
    syscfg.ops.usb_msc_is_active           = OpsUsbMscIsActive;
    syscfg.ops.usb_msc_set_enabled         = OpsUsbMscSetEnabled;
    syscfg.ops.http_upload_is_active       = OpsHttpUploadIsActive;
    syscfg.ops.http_upload_set_enabled     = OpsHttpUploadSetEnabled;
    syscfg.ops.get_state                   = OpsGetState;
    syscfg.ops.set_frontlight              = OpsSetFrontlight;
    syscfg.ops.set_refresh_profile         = OpsSetRefreshProfile;
    syscfg.ops.set_vcom_mv                 = OpsSetVcomMv;
    syscfg.ops.set_wallpaper_index         = OpsSetWallpaperIndex;
    syscfg.ops.request_full_clean          = OpsRequestFullClean;
    syscfg.ops.font_list                   = OpsFontList;
    syscfg.ops.font_get_rom_status         = OpsFontGetRomStatus;
    syscfg.ops.font_select                 = OpsFontSelect;
    syscfg.ops.font_install_rom            = OpsFontInstallRom;
    syscfg.ops.font_clear_rom              = OpsFontClearRom;
    syscfg.ops.set_sleep_timeout           = OpsSetSleepTimeout;
    syscfg.ops.set_keymap_mode             = OpsSetKeymapMode;
    syscfg.ops.sync_time                   = OpsSyncTime;
    syscfg.ops.enter_standby               = OpsEnterStandby;
    syscfg.ops.ota_check_sd                = OpsOtaCheckSd;
    syscfg.ops.ota_apply_sd                = OpsOtaApplySd;
    minimal_system_provider_set_config(&syscfg);
    (void)ibr_shell_add_provider(rt->shell, minimal_system_provider_get(), &rt->sys_prov_ctx);

    /* Bring up Wi-Fi in STA mode if credentials are saved */
    (void)EnsureWifiInitialized(rt);

    ESP_LOGI(kTag, "Zero-LVGL Minimal Shell ready: board=%s panel=%ux%u providers=%lu",
             (rt->profile && rt->profile->board_id) ? rt->profile->board_id : "unknown",
             rt->profile ? rt->profile->panel.width : 0u,
             rt->profile ? rt->profile->panel.height : 0u,
             static_cast<unsigned long>(ibr_shell_provider_count(rt->shell)));

    rt->last_activity_us.store(esp_timer_get_time(), std::memory_order_release);
    (void)ibr_shell_force_present(rt->shell);

    /* 4. Main Event Loop */
    for (;;) {
        MinimalQueueMsg msg{};
        const BaseType_t got = xQueueReceive(rt->evt_queue, &msg, pdMS_TO_TICKS(250));
        if (got == pdTRUE) {
            if (msg.kind == MinimalQueueKind::RequestStandby) {
                PerformStandbyCycle(rt);
                continue;
            }
            if (msg.kind == MinimalQueueKind::RequestPowerOff) {
                PerformPowerOff(rt);
                continue;
            }
            if (msg.kind == MinimalQueueKind::OpenWifiSettings) {
                const uint32_t cnt = ibr_shell_provider_count(rt->shell);
                if (cnt > 0u) {
                    (void)ibr_shell_switch_provider(rt->shell, cnt - 1u);
                }
                (void)minimal_system_provider_open_wifi(rt->sys_prov_ctx);
                (void)ibr_shell_present_if_needed(rt->shell);
                continue;
            }
            if (msg.kind == MinimalQueueKind::ForceFullClean) {
                (void)ibr_shell_force_present(rt->shell);
                continue;
            }
            if (msg.ibr.type == IBR_EVT_WAKE) {
                rt->wake_queued.store(false, std::memory_order_release);
            }
            if (rt->pending_fs_reattach && !SdAccessIsQuiescing() &&
                SdAccessStatus().code == StorageErrorCode::None) {
                minimal_font_pal_resume_sd(rt->font_pal);
                if (ibr_shell_resume(rt->shell) == IKB_OK) {
                    rt->pending_fs_reattach = false;
                } else {
                    minimal_font_pal_suspend_sd(rt->font_pal);
                }
            }
            bool quit = false;
            (void)ibr_shell_handle_event(rt->shell, &msg.ibr, &quit);
            (void)ibr_shell_present_if_needed(rt->shell);
        } else {
            (void)ibr_shell_poll_providers(rt->shell);
            uint16_t sleep_sec = 0u;
            {
                std::lock_guard<std::mutex> guard(rt->state_mu);
                sleep_sec = rt->sys_state.sleep_timeout_sec;
            }
            const bool busy_transfer = OpsUsbMscIsActive(rt) || OpsHttpUploadIsActive(rt, nullptr, 0u);
            if (sleep_sec > 0u && !busy_transfer) {
                const int64_t idle_us = esp_timer_get_time() - rt->last_activity_us.load(std::memory_order_acquire);
                if (idle_us >= static_cast<int64_t>(sleep_sec) * 1000000LL) {
                    PerformStandbyCycle(rt);
                }
            }
        }
    }
}

}  // namespace

extern "C" void MinimalShellApp_Run(void) {
    void *raw = heap_caps_malloc(sizeof(MinimalShellRuntime), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (raw == nullptr) {
        raw = heap_caps_malloc(sizeof(MinimalShellRuntime), MALLOC_CAP_8BIT);
    }
    if (raw == nullptr) {
        ESP_LOGE(kTag, "out of memory allocating MinimalShellRuntime");
        return;
    }
    auto *rt = new (raw) MinimalShellRuntime();
    rt->evt_queue = xQueueCreate(32u, sizeof(MinimalQueueMsg));
    if (rt->evt_queue == nullptr) {
        ESP_LOGE(kTag, "failed to create event queue");
        rt->~MinimalShellRuntime();
        heap_caps_free(rt);
        return;
    }
    g_rt = rt;

    /* Run on internal DRAM stack because Flash/NVS/ROM mmap operations execute cleanly on DRAM stack. */
    if (FirmwareCreateTask(MinimalShellTask, "minimal_shell", kShellTaskStackBytes, rt,
                           tskIDLE_PRIORITY + 4, nullptr, tskNO_AFFINITY, 0) != pdPASS) {
        ESP_LOGE(kTag, "failed to create minimal_shell task");
    }
}
