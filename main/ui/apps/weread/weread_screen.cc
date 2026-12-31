#include "ui/apps/weread/weread_screen.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <new>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>

#include <esp_app_desc.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <lvgl.h>
#include <ssid_manager.h>
#include <wifi_station.h>

#include "bsp_display.h"
#include "bsp_profile.h"
#include "build_version.h"
#include "boards/common/board/board.h"
#include "boards/common/storage/sd_access.h"
#include "business/reader/book_reader_prefs.h"
#include "business/reader/book_tap_zones.h"
#include "config.h"
#include "ibr_core/ibr_core.h"
#include "ibr_pal/ibr_pal.h"
#include "ibr_ui_lvgl/ibr_ui_lvgl.h"
#include "infra/image/raster_image.h"
#include "infra/inkbook/ibr_pal_fs_esp32.h"
#include "infra/inkbook/ibr_pal_image_esp32.h"
#include "infra/inkbook/ibr_pal_mem_esp32.h"
#include "infra/inkbook/ibr_pal_task_esp32.h"
#include "infra/storage/sd_paths.h"
#include "sysmgmt/power/policy/power_policy.h"
#include "sysmgmt/product_defaults.h"
#include "ui/apps/book/book_font_runtime.h"
#include "ui/apps/settings/network/network_screen.h"
#include "ui/apps/weread/ibr_pal_font_esp32.h"
#include "ui/common/drawing/adapter/epd_refresh.h"
#include "ui/common/drawing/font/rom_font.h"
#include "ui/common/drawing/font/ui_fonts.h"
#include "ui/common/drawing/rendering/epd_content_policy.h"
#include "ui/common/drawing/rendering/epd_reader_aa.h"
#include "ui/common/drawing/ui_theme.h"
#include "ui/common/runtime/haptic_feedback.h"
#include "ui/common/runtime/input/vk_key_handler.h"
#include "ui/common/runtime/lvgl/ui_dispatch.h"
#include "ui/common/runtime/page_lifecycle.h"
#include "ui/common/runtime/screen_common_nav.h"
#include "ui/common/widgets/screen_common.h"
#include "ui/common/widgets/screen_layout.h"
#include "weread/weread.h"
#include "weread_app/weread_provider.h"
#include "wr_hal_esp32.h"

namespace {

constexpr const char *kTag     = "WeReadScreen";
constexpr const char *kPerfTag = "WeReadPerf";

#if CONFIG_METALIO_LINKUI
constexpr const char *kBooksRootDir = SD_PATH_BOOKS;
#else
constexpr const char *kBooksRootDir = SD_MOUNT_POINT "/books";
#endif

UiPageLifecycle s_lifecycle;

void KickDisplayRefresh() {
    if (auto *disp = lv_display_get_default()) {
        if (auto *refr = lv_display_get_refr_timer(disp)) {
            lv_timer_ready(refr);
        }
    }
}

bool HasVectorFontExt(const char *name) {
    if (name == nullptr) {
        return false;
    }
    const char *ext = std::strrchr(name, '.');
    return ext != nullptr && (::strcasecmp(ext, ".ttf") == 0 || ::strcasecmp(ext, ".otf") == 0);
}

bool s_migrated_once = false;
unsigned s_migrated_mount_gen = 0u;
bool s_dirs_ensured_once = false;
unsigned s_dirs_ensured_mount_gen = 0u;
bool s_recovered_once = false;
unsigned s_recovered_mount_gen = 0u;

void MigrateLegacyWeReadDirIfNeeded() {
    if (std::strcmp(SD_PATH_WEREAD_LEGACY, SD_PATH_WEREAD) == 0) {
        return;
    }
    const unsigned mgen = SdAccessMountGeneration();
    if (s_migrated_once && s_migrated_mount_gen == mgen) {
        return;
    }
    SdAccessTransaction tx;
    if (!tx || SdAccessIsQuiescing()) {
        return;
    }
    s_migrated_once      = true;
    s_migrated_mount_gen = mgen;
    struct stat st{};
    if (::stat(SD_PATH_WEREAD_LEGACY, &st) != 0 || !S_ISDIR(st.st_mode)) {
        return;
    }
    if (::stat(SD_PATH_WEREAD, &st) != 0) {
        if (std::rename(SD_PATH_WEREAD_LEGACY, SD_PATH_WEREAD) == 0) {
            ESP_LOGI(kTag, "migrated legacy WeRead cache -> %s", SD_PATH_WEREAD);
        }
    }
}

void EnsureStorageDirectories() {
    const unsigned mgen = SdAccessMountGeneration();
    if (s_dirs_ensured_once && s_dirs_ensured_mount_gen == mgen) {
        return;
    }
    SdAccessTransaction tx;
    if (tx && !SdAccessIsQuiescing()) {
        (void)SdEnsureDir(SD_PATH_WEREAD);
        (void)SdEnsureDir(SD_PATH_IBREADER);
        (void)SdEnsureDir(kBooksRootDir);
        s_dirs_ensured_once      = true;
        s_dirs_ensured_mount_gen = mgen;
    }
}

/* -------------------------------------------------------------------------
 * Shared ESP32 HTTPS Transport Bridge (supports socket-level abort on sleep)
 * ------------------------------------------------------------------------- */
struct Esp32HttpTransport {
    std::mutex        sock_mu;
    int               active_fd = -1;
    std::atomic<bool> cancelled{false};
    wr_hal_esp32_t   *hal_esp = nullptr;
    wr_hal_t          wr_hal{};

    static bool IsCancelledCb(void *raw) {
        auto *self = static_cast<Esp32HttpTransport *>(raw);
        return self != nullptr && self->cancelled.load(std::memory_order_acquire);
    }

    static void OnSocketChangedCb(void *raw, int fd) {
        auto *self = static_cast<Esp32HttpTransport *>(raw);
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

Esp32HttpTransport *g_active_transport = nullptr;
std::atomic<int64_t> g_net_wake_backoff_until_us{0};

constexpr int64_t kNetWakeTimeoutUs = 8LL * 1000LL * 1000LL;
constexpr int64_t kNetWakeBackoffUs = 15LL * 1000LL * 1000LL;

/* Field diagnostics: one line per HTTPS request (path only, query stripped so no
 * tokens/vids are logged). grep "WeReadNet".
 * Both on_header and on_body share cb_ctx in wr_hal_t::http_request, so wrapping
 * cb_ctx MUST forward BOTH callbacks with the original inner_ctx (otherwise
 * header callbacks like on_dl_header / resource_header corrupt this struct!). */
struct NetRequestCounter {
    wr_http_on_header_cb inner_header = nullptr;
    wr_http_on_body_cb   inner_body = nullptr;
    void                *inner_ctx = nullptr;
    size_t               bytes = 0u;
};

void ForwardNetHeader(const char *name, const char *value, void *raw) {
    auto *nc = static_cast<NetRequestCounter *>(raw);
    if (nc != nullptr && nc->inner_header != nullptr) {
        nc->inner_header(name, value, nc->inner_ctx);
    }
}

bool CountNetBody(const uint8_t *chunk, size_t len, void *raw) {
    auto *nc = static_cast<NetRequestCounter *>(raw);
    nc->bytes += len;
    return nc->inner_body != nullptr ? nc->inner_body(chunk, len, nc->inner_ctx) : true;
}

void NetPathForLog(const char *url, char *out, size_t cap) {
    out[0] = '\0';
    if (url == nullptr || cap == 0u) {
        return;
    }
    const char *p = std::strstr(url, "://");
    p = (p != nullptr) ? std::strchr(p + 3, '/') : url;
    if (p == nullptr) {
        p = "/";
    }
    size_t n = std::strcspn(p, "?#");
    n = std::min(n, cap - 1u);
    std::memcpy(out, p, n);
    out[n] = '\0';
}

void *WraBackendCreateCtx() {
    return g_active_transport;
}

wr_err_t WraBackendHttpRequest(void *backend_ctx,
                               const wr_http_req_t *req,
                               wr_http_on_header_cb on_header,
                               wr_http_on_body_cb on_body,
                               void *cb_ctx,
                               wr_http_resp_t *resp) {
    auto *tr = static_cast<Esp32HttpTransport *>(backend_ctx ? backend_ctx : g_active_transport);
    if (tr == nullptr || tr->wr_hal.http_request == nullptr) {
        return WR_ERR_HTTP;
    }
    if (tr->cancelled.load(std::memory_order_acquire)) {
        return WR_ERR_ABORTED;
    }
    char path[96];
    NetPathForLog(req != nullptr ? req->url : nullptr, path, sizeof(path));
    const char *method = (req != nullptr && req->method == WR_HTTP_POST) ? "POST" : "GET";
    const int64_t t_net0 = esp_timer_get_time();

    PowerNeedHold net_hold(PowerNeed::ForegroundNetwork);
    auto &board = Board::GetInstance();
    if (!board.IsNetworkReady()) {
        const bool is_foreground_path =
            std::strncmp(path, "/book/chapterdownload", 21) == 0 ||
            std::strncmp(path, "/book/chapterInfos", 18) == 0 ||
            std::strncmp(path, "/login", 6) == 0 ||
            std::strncmp(path, "/wxticket", 9) == 0 ||
            std::strncmp(path, "/connect/", 9) == 0;
        const int64_t backoff_until = g_net_wake_backoff_until_us.load(std::memory_order_acquire);
        if (board.IsWifiConfigMode() || !WifiStation::GetInstance().IsUserEnabled() ||
            (!is_foreground_path && t_net0 < backoff_until)) {
            ESP_LOGW("WeReadNet", "%s %s offline skip wait_ms=0", method, path);
            return WR_ERR_HTTP;
        }
        const int64_t deadline = t_net0 + kNetWakeTimeoutUs;
        while (!board.IsNetworkReady() && !tr->cancelled.load(std::memory_order_acquire)) {
            const int64_t rem_ms = (deadline - esp_timer_get_time()) / 1000;
            if (rem_ms <= 0) {
                break;
            }
            const int slice_ms = static_cast<int>(std::min<int64_t>(rem_ms, 500));
            if (board.EnsureNetworkReady(slice_ms)) {
                break;
            }
            if (!WifiStation::GetInstance().IsUserEnabled() || board.IsWifiConfigMode()) {
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(20));
        }
        if (tr->cancelled.load(std::memory_order_acquire)) {
            if (!board.IsNetworkReady()) {
                board.PauseNetworkIfNotReady();
            }
            return WR_ERR_ABORTED;
        }
        if (!board.IsNetworkReady()) {
            board.PauseNetworkIfNotReady();
            g_net_wake_backoff_until_us.store(esp_timer_get_time() + kNetWakeBackoffUs,
                                              std::memory_order_release);
            ESP_LOGW("WeReadNet", "%s %s offline wait_ms=%lld", method, path,
                     static_cast<long long>((esp_timer_get_time() - t_net0) / 1000));
            return WR_ERR_HTTP;
        }
    }
    g_net_wake_backoff_until_us.store(0, std::memory_order_release);
    const int64_t t_req0 = esp_timer_get_time();
    NetRequestCounter counter{on_header, on_body, cb_ctx, 0u};
    const wr_err_t err = tr->wr_hal.http_request(
        tr->wr_hal.ctx, req,
        on_header != nullptr ? ForwardNetHeader : nullptr,
        CountNetBody, &counter, resp);
    const int64_t t_req1 = esp_timer_get_time();
    ESP_LOGI("WeReadNet", "%s %s err=%d status=%d bytes=%u net_wait_ms=%lld req_ms=%lld",
             method, path, static_cast<int>(err), resp != nullptr ? resp->status_code : -1,
             static_cast<unsigned>(counter.bytes),
             static_cast<long long>((t_req0 - t_net0) / 1000),
             static_cast<long long>((t_req1 - t_req0) / 1000));
    return err;
}

void WraBackendSetCancelled(void *backend_ctx, bool cancelled) {
    auto *tr = static_cast<Esp32HttpTransport *>(backend_ctx ? backend_ctx : g_active_transport);
    if (tr != nullptr) {
        tr->SetCancelled(cancelled);
    }
}

void WraBackendDestroyCtx(void * /*backend_ctx*/) {}

const wra_http_backend_t kEsp32WraHttpBackend = {
    WraBackendCreateCtx,
    WraBackendHttpRequest,
    WraBackendSetCancelled,
    WraBackendDestroyCtx,
};

bool WraPlatformStorageBegin(void * /*ctx*/, void **out_token) {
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

void WraPlatformStorageEnd(void * /*ctx*/, void *token) {
    delete static_cast<SdAccessTransaction *>(token);
}

const wra_platform_hooks_t kEsp32WraPlatformHooks = {
    nullptr,
    WraPlatformStorageBegin,
    WraPlatformStorageEnd,
};

/* -------------------------------------------------------------------------
 * Active WeReadScreen Instance State (allocated in PSRAM)
 * ------------------------------------------------------------------------- */
struct WeReadScreenRuntime {
    lv_obj_t              *scr = nullptr;
    lv_obj_t              *status_bar = nullptr;
    lv_obj_t              *status_overlay = nullptr;
    lv_obj_t              *page_header = nullptr;
    lv_obj_t              *body = nullptr;
    lv_obj_t              *reader_root = nullptr;
    uint16_t               disp_w = 0u;
    uint16_t               disp_h = 0u;
    uint16_t               status_height = 0u;

    bsp_display_caps_t     disp_caps{};
    bool                   chrome_fullscreen = false;
    bool                   chrome_status_bar = true;

    uint32_t               last_perf_ch = UINT32_MAX;
    uint32_t               last_perf_page = UINT32_MAX;
    uint64_t               last_perf_doc_gen = 0ull;
    uint32_t               last_logged_ch_fail_count = 0u;

    std::atomic<bool>      wake_queued{false};
    bool                   suspended = false;
    bool                   pending_fs_reattach = false;
    uint8_t                reattach_mounted_retries = 0u;
    uint8_t                reattach_backoff_ticks = 0u;

    Esp32HttpTransport     http_transport;
    wr_client_t           *wr_client = nullptr;
    ibr_pal_mem_esp32_t   *mem_pal = nullptr;
    ibr_pal_fs_esp32_t    *fs_pal = nullptr;
    ibr_pal_task_esp32_t  *task_pal = nullptr;
    ibr_pal_image_esp32_t *img_pal = nullptr;
    ibr_pal_font_esp32_t  *font_pal = nullptr;
    ibr_pal_t              pal{};
    ikb_err_t (*orig_recover_dir)(void *ctx, const char *dir_path) = nullptr;
    ibr_core_t            *core = nullptr;
    ibr_lvgl_shell_t      *shell = nullptr;
    void                  *wra_prov_ctx = nullptr;
};

WeReadScreenRuntime *g_rt = nullptr;

/* -------------------------------------------------------------------------
 * Field Perf Diagnostics (grep "WeReadPerf")
 *   frame  : one LVGL render pass (CPU time) + time since the last touch/key
 *   epd    : physical refresh completed (prep + drive) + time since last input
 *   ui op  : UI-thread call into ibr_lvgl_shell that took >= kSlowUiOpMs
 * ------------------------------------------------------------------------- */
constexpr int64_t kSlowUiOpMs = 60;

struct DisplayPerf {
    lv_display_t *disp = nullptr;
    int64_t       t_start = 0;
    int64_t       t_phase = 0;
    int64_t       lvgl_us = 0;
    int64_t       flush_us = 0;
    unsigned      stripes = 0u;
    bool          in_render = false;
    uint32_t      epd_updates = 0u;
} s_dperf;

void OnDisplayPerfEvent(lv_event_t *e) {
    const lv_event_code_t code = lv_event_get_code(e);
    const int64_t now = esp_timer_get_time();
    if (code == LV_EVENT_RENDER_START) {
        s_dperf.t_start = s_dperf.t_phase = now;
        s_dperf.lvgl_us = s_dperf.flush_us = 0;
        s_dperf.stripes = 0u;
        s_dperf.in_render = true;
    } else if (code == LV_EVENT_FLUSH_START && s_dperf.in_render) {
        s_dperf.lvgl_us += now - s_dperf.t_phase;
        s_dperf.t_phase = now;
        ++s_dperf.stripes;
    } else if (code == LV_EVENT_FLUSH_FINISH && s_dperf.in_render) {
        s_dperf.flush_us += now - s_dperf.t_phase;
        s_dperf.t_phase = now;
    } else if (code == LV_EVENT_RENDER_READY && s_dperf.in_render) {
        s_dperf.lvgl_us += now - s_dperf.t_phase;
        s_dperf.in_render = false;
        const int64_t total_ms = (now - s_dperf.t_start) / 1000;
        if (total_ms >= 3) {  // skip 1 Hz status-bar ticks
            ESP_LOGI(kPerfTag, "frame lvgl=%lldms flush=%lldms stripes=%u cf=%d since_input=%ums",
                     static_cast<long long>(s_dperf.lvgl_us / 1000),
                     static_cast<long long>(s_dperf.flush_us / 1000), s_dperf.stripes,
                     s_dperf.disp ? static_cast<int>(lv_display_get_color_format(s_dperf.disp)) : -1,
                     s_dperf.disp ? static_cast<unsigned>(lv_display_get_inactive_time(s_dperf.disp)) : 0u);
        }
    }
}

void AttachDisplayPerf(lv_display_t *disp) {
    if (disp == nullptr || s_dperf.disp == disp) {
        return;
    }
    s_dperf = DisplayPerf{};
    s_dperf.disp = disp;
    s_dperf.epd_updates = EpdGetStats().updates;
    lv_display_add_event_cb(disp, OnDisplayPerfEvent, LV_EVENT_ALL, nullptr);
}

void DetachDisplayPerf() {
    if (s_dperf.disp != nullptr) {
        lv_display_remove_event_cb_with_user_data(s_dperf.disp, OnDisplayPerfEvent, nullptr);
    }
    s_dperf = DisplayPerf{};
}

void LogEpdDoneIfNeeded() {
    if (s_dperf.disp == nullptr) {
        return;
    }
    const EpdRefreshStats st = EpdGetStats();
    if (st.updates == s_dperf.epd_updates) {  // physical refreshes only
        return;
    }
    s_dperf.epd_updates = st.updates;
    const int64_t ago_ms = st.last_done_us > 0 ? (esp_timer_get_time() - st.last_done_us) / 1000 : 0;
    const int64_t since_input = static_cast<int64_t>(lv_display_get_inactive_time(s_dperf.disp)) - ago_ms;
    if (since_input > 10000) {  // idle status-bar ticks are not user-visible latency
        return;
    }
    ESP_LOGI(kPerfTag, "epd done mode=%d prep=%ums drive=%ums since_input=%lldms",
             st.mode, static_cast<unsigned>(st.last_prep_ms), static_cast<unsigned>(st.last_ms),
             static_cast<long long>(std::max<int64_t>(0, since_input)));
}

class ScopedUiOp {
public:
    explicit ScopedUiOp(const char *name) : name_(name), t0_(esp_timer_get_time()) {}
    ~ScopedUiOp() {
        const int64_t ms = (esp_timer_get_time() - t0_) / 1000;
        if (ms >= kSlowUiOpMs) {
            ESP_LOGI(kPerfTag, "ui op=%s ms=%lld", name_, static_cast<long long>(ms));
        }
    }
    ScopedUiOp(const ScopedUiOp &) = delete;
    ScopedUiOp &operator=(const ScopedUiOp &) = delete;

private:
    const char *name_;
    int64_t     t0_;
};

void LogReaderPerfIfNeeded(WeReadScreenRuntime *rt);

/* -------------------------------------------------------------------------
 * Standalone ibreader.conf Defaults & Runtime Prefs Binding
 * (Stored at /sdcard/ibreader/ibreader.conf, independent of legacy BookReaderPrefs)
 * ------------------------------------------------------------------------- */
void BuildInitialReaderPrefs(ibr_reader_prefs_t *out) {
    ibr_reader_prefs_default(out);
    BookReaderPrefsEnsureLoaded();
    const char *pref_file = BookReaderPrefsFontFile();
    const bool has_rom_vec = RomFontSupported() && RomFontQuery().installed;
    const bool has_sd_vec  = (pref_file != nullptr && HasVectorFontExt(pref_file));
    const int base_sz      = (has_rom_vec || has_sd_vec) ? BOARD_READER_FONT_SIZE : 30;
    out->font_size_px      = static_cast<uint16_t>(
        std::clamp<int>(base_sz, IBR_CORE_MIN_FONT_PX, IBR_CORE_MAX_FONT_PX));
    out->aa_strength       = 1u;
    out->antialias         = false;
    out->show_footer       = false;
    out->prefetch_next     = true;
}

void ApplyReaderPrefsToRuntime(WeReadScreenRuntime *rt, const ibr_reader_prefs_t *prefs) {
    if (rt == nullptr || prefs == nullptr) {
        return;
    }
    ibr_pal_font_esp32_apply_prefs(rt->font_pal, prefs->antialias, prefs->aa_strength,
                                   prefs->font_file, prefs->font_size_px);
    EpdSetReaderAaEnabled(rt->chrome_fullscreen && prefs->antialias);
}

void OnReaderPrefsChanged(void *raw_ctx, const ibr_reader_prefs_t *prefs) {
    ApplyReaderPrefsToRuntime(static_cast<WeReadScreenRuntime *>(raw_ctx), prefs);
}

/* -------------------------------------------------------------------------
 * Standby Resume Helper (Fail-Closed SD Mount Guard)
 * ------------------------------------------------------------------------- */
bool TryResumeShellFromStandby(WeReadScreenRuntime *rt, bool user_initiated) {
    if (rt == nullptr || rt->shell == nullptr) {
        return false;
    }
    if (!user_initiated && rt->reattach_mounted_retries >= 5u) {
        if (++rt->reattach_backoff_ticks < 25u) {
            return false;
        }
        rt->reattach_backoff_ticks = 0u;
    }
    if (SdAccessIsQuiescing() || SdAccessStatus().code != StorageErrorCode::None) {
        rt->pending_fs_reattach = true;
        return false;
    }
    rt->http_transport.SetCancelled(false);
    ibr_pal_font_esp32_resume_sd(rt->font_pal);
    const ikb_err_t resume_err = ibr_lvgl_shell_resume(rt->shell);
    if (resume_err == IKB_OK) {
        rt->pending_fs_reattach      = false;
        rt->reattach_mounted_retries = 0u;
        rt->reattach_backoff_ticks   = 0u;
        LogReaderPerfIfNeeded(rt);
        ESP_LOGI(kTag, "standby resume complete: open_handles=%u",
                 static_cast<unsigned>(ibr_pal_fs_esp32_open_handle_count(rt->fs_pal)));
        return true;
    }
    rt->pending_fs_reattach    = true;
    rt->reattach_backoff_ticks = 0u;
    ibr_pal_font_esp32_suspend_sd(rt->font_pal);
    if (rt->reattach_mounted_retries < 5u) {
        ++rt->reattach_mounted_retries;
        ESP_LOGW(kTag, "standby resume deferred (err=%d, sd=%d, retry=%u)",
                 static_cast<int>(resume_err),
                 static_cast<int>(SdAccessStatus().code),
                 static_cast<unsigned>(rt->reattach_mounted_retries));
    }
    return false;
}

void LogReaderPerfIfNeeded(WeReadScreenRuntime *rt) {
    if (rt == nullptr || rt->core == nullptr || rt->suspended) {
        return;
    }
    if (rt->wra_prov_ctx != nullptr) {
        wra_provider_stats_t wra_st{};
        weread_provider_get_stats(rt->wra_prov_ctx, &wra_st);
        if (wra_st.chapter_fail_count != rt->last_logged_ch_fail_count) {
            rt->last_logged_ch_fail_count = wra_st.chapter_fail_count;
            ESP_LOGW(kTag, "chapter materialize failed: uid=%u wr_err=%d (%s) total_fails=%u",
                     static_cast<unsigned>(wra_st.last_chapter_fail_uid),
                     static_cast<int>(wra_st.last_chapter_fail_wr_err),
                     wr_err_str(static_cast<wr_err_t>(wra_st.last_chapter_fail_wr_err)),
                     static_cast<unsigned>(wra_st.chapter_fail_count));
        }
    }
    ibr_core_stats_t st{};
    ibr_core_get_stats(rt->core, &st);
    const rd_session_t *sess = ibr_core_reader_session(rt->core);
    if (!st.in_reader || sess == nullptr || !sess->active || !sess->cur.valid) {
        rt->last_perf_ch      = UINT32_MAX;
        rt->last_perf_page    = UINT32_MAX;
        rt->last_perf_doc_gen = 0ull;
        return;
    }
    if (st.active_doc_generation == rt->last_perf_doc_gen &&
        sess->cur.chapter_index == rt->last_perf_ch &&
        sess->cur_page == rt->last_perf_page) {
        return;
    }
    rt->last_perf_doc_gen = st.active_doc_generation;
    rt->last_perf_ch      = sess->cur.chapter_index;
    rt->last_perf_page    = sess->cur_page;

    [[maybe_unused]] const uint32_t pcnt =
        sess->cur.missing ? 1u : std::max<uint32_t>(1u, sess->cur.layout.page_count);
    ESP_LOGI(kPerfTag,
             "ch=%u page=%u/%u open_us=%u read_us=%u layout_us=%u img_us=%u raster_us=%u "
             "pre_hits=%u pre_jobs=%u stack_free=%u internal_free=%u psram_largest=%u",
             static_cast<unsigned>(sess->cur.chapter_index + 1u),
             static_cast<unsigned>(sess->cur_page + 1u),
             static_cast<unsigned>(pcnt),
             static_cast<unsigned>(sess->last_timings.open_us),
             static_cast<unsigned>(sess->last_timings.read_us),
             static_cast<unsigned>(sess->last_timings.layout_us),
             static_cast<unsigned>(sess->last_timings.image_us),
             static_cast<unsigned>(sess->last_timings.raster_us),
             static_cast<unsigned>(st.prerender_hits),
             static_cast<unsigned>(st.prerender_jobs_done),
             static_cast<unsigned>(ibr_pal_task_esp32_min_stack_free(rt->task_pal)),
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
             static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)));
}

/* -------------------------------------------------------------------------
 * PAL Display Caps, Input Wake, and System Callbacks
 * ------------------------------------------------------------------------- */
void PalDisplayGetCaps(void *raw_ctx, ibr_display_caps_t *out_caps) {
    auto *rt = static_cast<WeReadScreenRuntime *>(raw_ctx);
    if (rt == nullptr || out_caps == nullptr) {
        return;
    }
    std::memset(out_caps, 0, sizeof(*out_caps));
    out_caps->width          = rt->disp_w;
    out_caps->height         = rt->disp_h;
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

ikb_err_t PalDisplayPresentNoop(void * /*ctx*/, const rd_fb_t * /*fb*/, ibr_waveform_t /*wave*/) {
    /* LVGL shell renders directly into LVGL display widgets; no SW framebuffer blit needed. */
    return IKB_OK;
}

bool PalInputPollEvent(void * /*ctx*/, int32_t /*timeout_ms*/, ibr_event_t * /*out_evt*/) {
    return false;
}

void PalInputWakeUi(void *raw_ctx) {
    auto *rt = static_cast<WeReadScreenRuntime *>(raw_ctx);
    if (rt == nullptr) {
        return;
    }
    if (rt->wake_queued.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    const uint32_t gen = s_lifecycle.Generation();
    if (!ScreenLvAsync(
            [](void *arg) {
                const auto target_gen = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(arg));
                if (g_rt != nullptr) {
                    g_rt->wake_queued.store(false, std::memory_order_release);
                }
                if (!s_lifecycle.IsCurrent(target_gen) || g_rt == nullptr ||
                    g_rt->suspended || g_rt->shell == nullptr) {
                    return;
                }
                if (g_rt->pending_fs_reattach && !TryResumeShellFromStandby(g_rt, false)) {
                    return;
                }
                {
                    PowerCpuWorkHold cpu_work;
                    ScopedUiOp op("wake_poll");
                    (void)ibr_lvgl_shell_poll(g_rt->shell);
                }
                LogReaderPerfIfNeeded(g_rt);
            },
            reinterpret_cast<void *>(static_cast<uintptr_t>(gen)),
            false)) {
        rt->wake_queued.store(false, std::memory_order_release);
    }
}

int8_t PalSysBatteryPercent(void * /*ctx*/) {
    int level = -1;
    bool charging = false;
    bool discharging = false;
    if (Board::GetInstance().GetBatteryLevel(level, charging, discharging) &&
        level >= 0 && level <= 100) {
        return static_cast<int8_t>(level);
    }
    return -1;
}

bool PalSysNetworkOnline(void * /*ctx*/) {
    auto &board = Board::GetInstance();
    if (board.IsWifiConfigMode()) {
        return false;
    }
    if (board.IsNetworkReady()) {
        return true;
    }
    /* In AppIdle, PowerPolicy pauses STA radio (IsLpPaused() == true) while
     * keeping credentials/netif intact; WraBackendHttpRequest() wakes Wi-Fi on
     * demand via PowerNeed::ForegroundNetwork + EnsureNetworkReady(). Report
     * online whenever Wi-Fi is user-enabled with saved credentials so uncached
     * chapter loads and sync jobs actually reach WraBackendHttpRequest(). */
    if (!WifiStation::GetInstance().IsUserEnabled()) {
        return false;
    }
    return !SsidManager::GetInstance().GetSsidList().empty();
}

void PalSysOpenNetworkSettings(void * /*ctx*/) {
    ScreenNavigateTo(NetworkScreen::Create, WeReadScreen::Create);
}

/* -------------------------------------------------------------------------
 * ibr_ui_lvgl Host Callbacks (Native System Chrome, EPD Policy, Tap Zones)
 * ------------------------------------------------------------------------- */
void OnChromeVisibility(void *raw_ctx, bool fullscreen_reader, bool show_status_bar) {
    auto *rt = static_cast<WeReadScreenRuntime *>(raw_ctx);
    if (rt == nullptr) {
        return;
    }
    const bool closing_menu = rt->chrome_fullscreen && rt->chrome_status_bar &&
                              fullscreen_reader && !show_status_bar;
    rt->chrome_fullscreen = fullscreen_reader;
    rt->chrome_status_bar = show_status_bar;

    bool aa_on = false;
    if (fullscreen_reader && rt->core != nullptr) {
        ibr_reader_prefs_t prefs{};
        ibr_core_get_reader_prefs(rt->core, &prefs);
        aa_on = prefs.antialias;
    }
    EpdSetReaderAaEnabled(aa_on);

    if (rt->body != nullptr && lv_obj_is_valid(rt->body)) {
        if (fullscreen_reader) lv_obj_add_flag(rt->body, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_clear_flag(rt->body, LV_OBJ_FLAG_HIDDEN);
    }
    if (rt->page_header != nullptr && lv_obj_is_valid(rt->page_header)) {
        if (fullscreen_reader) lv_obj_add_flag(rt->page_header, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_clear_flag(rt->page_header, LV_OBJ_FLAG_HIDDEN);
    }
    if (rt->reader_root != nullptr && lv_obj_is_valid(rt->reader_root)) {
        if (fullscreen_reader) lv_obj_clear_flag(rt->reader_root, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(rt->reader_root, LV_OBJ_FLAG_HIDDEN);
    }
    if (rt->status_bar != nullptr && lv_obj_is_valid(rt->status_bar)) {
        if (show_status_bar) {
            lv_obj_set_style_bg_color(rt->status_bar, UiColorBackground(), 0);
            lv_obj_set_style_bg_opa(rt->status_bar, LV_OPA_COVER, 0);
            lv_obj_clear_flag(rt->status_bar, LV_OBJ_FLAG_HIDDEN);
            lv_obj_move_foreground(rt->status_bar);
        } else {
            lv_obj_add_flag(rt->status_bar, LV_OBJ_FLAG_HIDDEN);
            lv_obj_set_style_bg_opa(rt->status_bar, LV_OPA_TRANSP, 0);
        }
    }
    if (rt->status_overlay != nullptr && lv_obj_is_valid(rt->status_overlay)) {
        if (show_status_bar) {
            lv_obj_set_style_bg_opa(rt->status_overlay, LV_OPA_TRANSP, 0);
            lv_obj_clear_flag(rt->status_overlay, LV_OBJ_FLAG_HIDDEN);
            lv_obj_move_foreground(rt->status_overlay);
        } else {
            lv_obj_add_flag(rt->status_overlay, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (closing_menu) {
        EpdRequestContentChange();
        EpdRequestBlackEqualization();
    }
}

void OnRequestRefresh(void *raw_ctx, ibr_waveform_t wave) {
    auto *rt = static_cast<WeReadScreenRuntime *>(raw_ctx);
    if (wave == IBR_WAVE_FULL_CLEAN) {
        EpdRequestContentChange();
        EpdRequestBlackEqualization();
        if (rt != nullptr && rt->disp_caps.gray_levels <= 2u) {
            EpdRequestScreenChange(true);
        }
    }
    KickDisplayRefresh();
}

void OnSetContentRole(void * /*ctx*/, lv_obj_t *obj, ibr_lvgl_content_role_t role) {
    if (obj == nullptr || !lv_obj_is_valid(obj)) {
        return;
    }
    switch (role) {
    case IBR_LVGL_ROLE_COVER:
        EpdSetContentRole(obj, EpdContentRole::Cover);
        break;
    case IBR_LVGL_ROLE_UI_AA:
        EpdSetContentRole(obj, EpdContentRole::ReaderAntialias);
        break;
    case IBR_LVGL_ROLE_ILLUSTRATION:
        EpdSetContentRole(obj, EpdContentRole::Illustration);
        break;
    case IBR_LVGL_ROLE_FAST_MONO:
        EpdSetContentRole(obj, EpdContentRole::FastMonochrome);
        break;
    case IBR_LVGL_ROLE_QR:
    case IBR_LVGL_ROLE_UI_MONO:
    default:
        EpdSetContentRole(obj, EpdContentRole::Monochrome);
        break;
    }
}

void OnExitRequested(void * /*ctx*/) {
    ScreenGoHome();
}

bool OnReaderTap(void *raw_ctx, int16_t x, int16_t y, uint16_t w, uint16_t h) {
    auto *rt = static_cast<WeReadScreenRuntime *>(raw_ctx);
    if (rt == nullptr || rt->shell == nullptr || rt->core == nullptr || rt->suspended) {
        return true;
    }
    if (rt->pending_fs_reattach && !TryResumeShellFromStandby(rt, true)) {
        return true;
    }
    BookTapZonesEnsureLoaded();
    const int cell = BookTapZonesHit(x, y, w, h);
    if (cell < 0) {
        return false;
    }
    const BookTapZoneAction act = BookTapZonesActionAt(cell);
    switch (act) {
    case BookTapZoneAction::kNone:
        return true;
    case BookTapZoneAction::kPrev: {
        PowerCpuWorkHold cpu_work;
        ScopedUiOp op("tap_prev");
        (void)ibr_lvgl_shell_handle_key(rt->shell, IBR_KEY_PREV);
        LogReaderPerfIfNeeded(rt);
        return true;
    }
    case BookTapZoneAction::kNext: {
        PowerCpuWorkHold cpu_work;
        ScopedUiOp op("tap_next");
        (void)ibr_lvgl_shell_handle_key(rt->shell, IBR_KEY_NEXT);
        LogReaderPerfIfNeeded(rt);
        return true;
    }
    case BookTapZoneAction::kMenu:
    case BookTapZoneAction::kSettings:
    case BookTapZoneAction::kFontSettings:
        ibr_lvgl_shell_toggle_menu(rt->shell);
        return true;
    case BookTapZoneAction::kBack:
        if (!ibr_lvgl_shell_handle_back(rt->shell)) {
            ScreenGoHome();
        }
        return true;
    case BookTapZoneAction::kToc: {
        const ibr_view_desc_t *v = ibr_core_current_view(rt->core);
        if (v != nullptr && v->kind == IBR_VIEW_READER &&
            v->reader.menu_actions != nullptr && v->reader.menu_action_count > 0u) {
            (void)ibr_core_trigger_action(rt->core, v->reader.menu_actions[0].action_id);
            (void)ibr_lvgl_shell_sync(rt->shell, false);
        } else {
            ibr_lvgl_shell_toggle_menu(rt->shell);
        }
        return true;
    }
    case BookTapZoneAction::kFullRefresh:
        EpdRequestContentChange();
        EpdRequestBlackEqualization();
        (void)ibr_lvgl_shell_sync(rt->shell, true);
        return true;
    case BookTapZoneAction::kBookmarks:
    default:
        ibr_lvgl_shell_toggle_menu(rt->shell);
        return true;
    }
}

/* -------------------------------------------------------------------------
 * Header Back Button, Hardware Keys, Periodic Poll, and Standby Lifecycle
 * ------------------------------------------------------------------------- */
void OnHeaderBackClicked(lv_event_t * /*e*/) {
    if (g_rt == nullptr || g_rt->shell == nullptr || g_rt->suspended) {
        ScreenGoHome();
        return;
    }
    if (g_rt->pending_fs_reattach && !TryResumeShellFromStandby(g_rt, true)) {
        ScreenGoHome();
        return;
    }
    {
        ScopedUiOp op("header_back");
        if (!ibr_lvgl_shell_handle_back(g_rt->shell)) {
            ScreenGoHome();
        }
    }
    LogReaderPerfIfNeeded(g_rt);
}

bool OnVkKey(const char *key) {
    if (key == nullptr || g_rt == nullptr || g_rt->shell == nullptr || g_rt->suspended) {
        return false;
    }
    if (std::strcmp(key, "vk_prev") == 0) {
        if (g_rt->pending_fs_reattach && !TryResumeShellFromStandby(g_rt, true)) {
            return true;
        }
        {
            PowerCpuWorkHold cpu_work;
            ScopedUiOp op("key_prev");
            (void)ibr_lvgl_shell_handle_key(g_rt->shell, IBR_KEY_PREV);
        }
        LogReaderPerfIfNeeded(g_rt);
        return true;
    }
    if (std::strcmp(key, "vk_next") == 0) {
        if (g_rt->pending_fs_reattach && !TryResumeShellFromStandby(g_rt, true)) {
            return true;
        }
        {
            PowerCpuWorkHold cpu_work;
            ScopedUiOp op("key_next");
            (void)ibr_lvgl_shell_handle_key(g_rt->shell, IBR_KEY_NEXT);
        }
        LogReaderPerfIfNeeded(g_rt);
        return true;
    }
    if (std::strcmp(key, "vk_home") == 0) {
        if (g_rt->pending_fs_reattach && !TryResumeShellFromStandby(g_rt, true)) {
            ScreenGoHome();
            return true;
        }
        if (!ibr_lvgl_shell_handle_back(g_rt->shell)) {
            ScreenGoHome();
        }
        LogReaderPerfIfNeeded(g_rt);
        return true;
    }
    return false;
}

bool OnBootClick() {
    if (g_rt == nullptr || g_rt->shell == nullptr || g_rt->suspended) {
        return false;
    }
    if (g_rt->pending_fs_reattach && !TryResumeShellFromStandby(g_rt, true)) {
        return true;
    }
    PowerCpuWorkHold cpu_work;
    ScopedUiOp op("boot_click");
    if (ibr_core_in_reader(g_rt->core)) {
        ibr_lvgl_shell_toggle_menu(g_rt->shell);
    } else {
        (void)ibr_lvgl_shell_handle_key(g_rt->shell, IBR_KEY_SELECT);
    }
    LogReaderPerfIfNeeded(g_rt);
    return true;
}

bool OnBootLongPress() {
    if (g_rt == nullptr || g_rt->shell == nullptr || g_rt->suspended) {
        return false;
    }
    if (g_rt->pending_fs_reattach && !TryResumeShellFromStandby(g_rt, true)) {
        return true;
    }
    if (!ibr_lvgl_shell_handle_back(g_rt->shell)) {
        ScreenGoHome();
    }
    LogReaderPerfIfNeeded(g_rt);
    return true;
}

void OnPeriodicUpdate() {
    if (g_rt == nullptr || g_rt->shell == nullptr || g_rt->suspended) {
        return;
    }
    if (g_rt->pending_fs_reattach && !TryResumeShellFromStandby(g_rt, false)) {
        return;
    }
    {
        ScopedUiOp op("poll");
        (void)ibr_lvgl_shell_poll(g_rt->shell);
    }
    LogReaderPerfIfNeeded(g_rt);
    LogEpdDoneIfNeeded();
}

void OnPowerEvent(UiPagePowerEvent event) {
    if (g_rt == nullptr || g_rt->shell == nullptr) {
        return;
    }
    if (event == UiPagePowerEvent::StopTransfers ||
        event == UiPagePowerEvent::PauseApplications ||
        event == UiPagePowerEvent::PauseViews) {
        if (!g_rt->suspended) {
            g_rt->http_transport.SetCancelled(true);
            ibr_lvgl_shell_suspend(g_rt->shell);
            if (g_rt->pal.fs.detach_all != nullptr) {
                g_rt->pal.fs.detach_all(g_rt->pal.fs.ctx);
            }
            ibr_pal_font_esp32_suspend_sd(g_rt->font_pal);
            g_rt->suspended                = true;
            g_rt->pending_fs_reattach      = false;
            g_rt->reattach_mounted_retries = 0u;
            g_rt->reattach_backoff_ticks   = 0u;
            ESP_LOGI(kTag, "standby suspend complete: open_handles=%u sd_idle=%d",
                     static_cast<unsigned>(ibr_pal_fs_esp32_open_handle_count(g_rt->fs_pal)),
                     SdAccessIsIdle() ? 1 : 0);
        }
    } else if (event == UiPagePowerEvent::ResumeViews) {
        if (g_rt->suspended) {
            g_rt->suspended                = false;
            g_rt->pending_fs_reattach      = false;
            g_rt->reattach_mounted_retries = 0u;
            g_rt->reattach_backoff_ticks   = 0u;
            (void)TryResumeShellFromStandby(g_rt, false);
        }
    }
}

void DestroyRuntime() {
    WeReadScreenRuntime *rt = g_rt;
    g_rt = nullptr;
    if (rt == nullptr) {
        return;
    }
    rt->suspended = true;
    rt->http_transport.SetCancelled(true);
    EpdSetReaderAaEnabled(false);
    DetachDisplayPerf();

    if (rt->shell != nullptr) {
        /* owns_core = true -> tears down LVGL widgets, frees PSRAM buffers,
         * runs P0-1 5-phase provider teardown, and destroys rt->core. */
        ibr_lvgl_shell_destroy(rt->shell);
        rt->shell = nullptr;
        rt->core  = nullptr;
    } else if (rt->core != nullptr) {
        ibr_core_destroy(rt->core);
        rt->core = nullptr;
    }
    weread_provider_set_initial_client(nullptr, false);
    weread_provider_set_http_backend(nullptr);
    weread_provider_set_platform_hooks(nullptr);

    if (rt->wr_client != nullptr) {
        wr_client_destroy(rt->wr_client);
        rt->wr_client = nullptr;
    }
    if (g_active_transport == &rt->http_transport) {
        g_active_transport = nullptr;
    }
    rt->http_transport.Destroy();

    ibr_pal_font_esp32_destroy(rt->font_pal);
    ibr_pal_image_esp32_destroy(rt->img_pal);
    ibr_pal_task_esp32_destroy(rt->task_pal);
    ibr_pal_fs_esp32_destroy(rt->fs_pal);
    ibr_pal_mem_esp32_destroy(rt->mem_pal);

    rt->~WeReadScreenRuntime();
    heap_caps_free(rt);
}

void OnLeaveScreen() {
    DestroyRuntime();
}

}  // namespace

lv_obj_t *WeReadScreen::Create() {
    PowerCpuWorkHold cpu_work;
    const int64_t t_create_start = esp_timer_get_time();
    g_net_wake_backoff_until_us.store(0, std::memory_order_release);
    s_lifecycle.Unbind();
    DestroyRuntime();
    ScreenSetIsHome(false);

    lv_display_t *disp = lv_display_get_default();
    const uint16_t disp_w = (disp != nullptr && lv_display_get_horizontal_resolution(disp) > 0)
                          ? static_cast<uint16_t>(lv_display_get_horizontal_resolution(disp))
                          : static_cast<uint16_t>(DISPLAY_CONTENT_W);
    const uint16_t disp_h = (disp != nullptr && lv_display_get_vertical_resolution(disp) > 0)
                          ? static_cast<uint16_t>(lv_display_get_vertical_resolution(disp))
                          : static_cast<uint16_t>(DISPLAY_CONTENT_H);

    lv_obj_t *scr = lv_obj_create(nullptr);
    lv_obj_clear_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(scr, UiColorBackground(), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_set_style_text_font(scr, UiFont(), 0);
    lv_obj_set_style_text_color(scr, UiColorForeground(), 0);

    auto status = ScreenCreateStatusBar(scr);
    lv_obj_t *page_header = ScreenCreatePageHeader(scr, status.height);
    lv_obj_t *back_btn = ScreenCreateBackButton(page_header, OnHeaderBackClicked);
    lv_obj_set_ext_click_area(back_btn, UiSx(18));
    lv_obj_align(back_btn, LV_ALIGN_LEFT_MID, kScreenListSideInset, 0);
    ScreenCreatePageTitle(page_header, "微信读书", kScreenTitleSide);
    {
        const esp_app_desc_t *app_desc = esp_app_get_description();
        const char *ver_str = (app_desc != nullptr && app_desc->version[0] != '\0')
                            ? app_desc->version
                            : FW_PROJECT_VER;
        const char *dash = std::strchr(ver_str, '-');
        char ver_badge[32];
        if (dash != nullptr) {
            const size_t base_len = std::min<size_t>(static_cast<size_t>(dash - ver_str), 20u);
            std::snprintf(ver_badge, sizeof(ver_badge), "v%.*s+", static_cast<int>(base_len), ver_str);
        } else {
            std::snprintf(ver_badge, sizeof(ver_badge), "v%s", ver_str);
        }
        const lv_font_t *cap_font = UiFont(UiFontRole::Caption);
        lv_obj_t *ver_lbl = lv_label_create(page_header);
        lv_obj_remove_style_all(ver_lbl);
        lv_label_set_text(ver_lbl, ver_badge);
        lv_label_set_long_mode(ver_lbl, LV_LABEL_LONG_MODE_DOTS);
        lv_obj_set_size(ver_lbl, UiSx(190),
                        (cap_font != nullptr && cap_font->line_height > 0) ? cap_font->line_height : UiSy(30));
        lv_obj_set_style_text_font(ver_lbl, cap_font, 0);
        lv_obj_set_style_text_color(ver_lbl, UiColorForeground(), 0);
        lv_obj_set_style_text_align(ver_lbl, LV_TEXT_ALIGN_RIGHT, 0);
        lv_obj_clear_flag(ver_lbl, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_align(ver_lbl, LV_ALIGN_RIGHT_MID, -kScreenListSideInset, 0);
    }

    const int32_t top   = static_cast<int32_t>(status.height) + kScreenListContentTop;
    const int32_t body_h = std::max<int32_t>(120, static_cast<int32_t>(disp_h) - top);
    lv_obj_t *body = lv_obj_create(scr);
    lv_obj_remove_style_all(body);
    lv_obj_clear_flag(body, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(body, disp_w, body_h);
    lv_obj_set_pos(body, 0, top);

    lv_obj_t *reader_root = lv_obj_create(scr);
    lv_obj_remove_style_all(reader_root);
    lv_obj_clear_flag(reader_root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(reader_root, disp_w, disp_h);
    lv_obj_set_pos(reader_root, 0, 0);
    lv_obj_set_style_bg_color(reader_root, UiColorBackground(), 0);
    lv_obj_set_style_bg_opa(reader_root, LV_OPA_COVER, 0);
    lv_obj_add_flag(reader_root, LV_OBJ_FLAG_HIDDEN);

    if (status.bar != nullptr) lv_obj_move_foreground(status.bar);
    if (status.overlay != nullptr) lv_obj_move_foreground(status.overlay);

    void *raw_rt = heap_caps_malloc(sizeof(WeReadScreenRuntime), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (raw_rt == nullptr) {
        raw_rt = heap_caps_malloc(sizeof(WeReadScreenRuntime), MALLOC_CAP_8BIT);
    }
    if (raw_rt == nullptr) {
        ESP_LOGE(kTag, "OOM allocating WeReadScreenRuntime");
        return scr;
    }
    auto *rt = new (raw_rt) WeReadScreenRuntime();
    g_rt               = rt;
    rt->scr            = scr;
    rt->status_bar     = status.bar;
    rt->status_overlay = status.overlay;
    rt->page_header    = page_header;
    rt->body           = body;
    rt->reader_root    = reader_root;
    rt->disp_w         = disp_w;
    rt->disp_h         = disp_h;
    rt->status_height  = static_cast<uint16_t>(std::max<lv_coord_t>(0, status.height));

    if (bsp_display_t *bsp_disp = bsp_display_get();
        bsp_disp != nullptr && bsp_disp->ops != nullptr && bsp_disp->ops->get_caps != nullptr) {
        bsp_disp->ops->get_caps(bsp_disp->ctx, &rt->disp_caps);
    } else {
        rt->disp_caps.gray_levels   = 2u;
        rt->disp_caps.native_format = BSP_PIXFMT_I1;
    }

    if (!rt->http_transport.Init() ||
        ibr_pal_mem_esp32_create(&rt->mem_pal, nullptr) != IKB_OK ||
        ibr_pal_fs_esp32_create(&rt->fs_pal) != IKB_OK ||
        ibr_pal_task_esp32_create(&rt->task_pal, nullptr) != IKB_OK) {
        ESP_LOGE(kTag, "PAL core initialization failed");
        DestroyRuntime();
        return scr;
    }

    ibr_pal_mem_esp32_bind(rt->mem_pal, &rt->pal);
    ibr_pal_fs_esp32_bind(rt->fs_pal, &rt->pal);
    rt->orig_recover_dir = rt->pal.fs.recover_dir;
    if (rt->orig_recover_dir != nullptr) {
        rt->pal.fs.recover_dir = [](void *fs_ctx, const char *dir_path) -> ikb_err_t {
            if (g_rt == nullptr || g_rt->orig_recover_dir == nullptr) {
                return IKB_OK;
            }
            const bool is_weread_root = (dir_path != nullptr && std::strcmp(dir_path, SD_PATH_WEREAD) == 0);
            const unsigned mgen = SdAccessMountGeneration();
            if (is_weread_root && s_recovered_once && s_recovered_mount_gen == mgen) {
                return IKB_OK;
            }
            const ikb_err_t rc = g_rt->orig_recover_dir(fs_ctx, dir_path);
            if (is_weread_root && rc == IKB_OK) {
                s_recovered_once      = true;
                s_recovered_mount_gen = mgen;
            }
            return rc;
        };
    }
    ibr_pal_task_esp32_bind(rt->task_pal, &rt->pal);

    if (ibr_pal_image_esp32_create(&rt->img_pal, &rt->pal.large_alloc) != IKB_OK ||
        ibr_pal_font_esp32_create(&rt->font_pal) != IKB_OK) {
        ESP_LOGE(kTag, "PAL image/font initialization failed");
        DestroyRuntime();
        return scr;
    }
    ibr_pal_image_esp32_bind(rt->img_pal, &rt->pal);
    ibr_pal_font_esp32_bind(rt->font_pal, &rt->pal);

    rt->pal.display.get_caps          = PalDisplayGetCaps;
    rt->pal.display.present           = PalDisplayPresentNoop;
    rt->pal.display.ctx               = rt;
    rt->pal.input.poll_event          = PalInputPollEvent;
    rt->pal.input.wake_ui             = PalInputWakeUi;
    rt->pal.input.ctx                 = rt;
    rt->pal.sys.battery_percent       = PalSysBatteryPercent;
    rt->pal.sys.network_online        = PalSysNetworkOnline;
    rt->pal.sys.open_network_settings = PalSysOpenNetworkSettings;
    rt->pal.sys.ctx                   = rt;

    g_active_transport = &rt->http_transport;
    MigrateLegacyWeReadDirIfNeeded();
    EnsureStorageDirectories();

    rt->wr_client = wr_client_create(&rt->http_transport.wr_hal, nullptr);
    if (rt->wr_client != nullptr) {
        (void)wr_client_device_id(rt->wr_client);
        SdAccessTransaction tx;
        if (tx && !SdAccessIsQuiescing()) {
            (void)wr_client_set_cache_dir(rt->wr_client, SD_PATH_WEREAD);
        }
    }

    weread_provider_set_http_backend(&kEsp32WraHttpBackend);
    weread_provider_set_platform_hooks(&kEsp32WraPlatformHooks);
    weread_provider_set_initial_client(rt->wr_client, false);

    ibr_core_cfg_t core_cfg{};
    ibr_core_cfg_default(&core_cfg);
    core_cfg.pal                   = &rt->pal;
    core_cfg.books_dir             = kBooksRootDir;
    core_cfg.cache_dir             = SD_PATH_WEREAD;
    core_cfg.config_path           = SD_PATH_IBREADER_CONFIG;
    core_cfg.full_refresh_interval = BOARD_DISPLAY_PARTIALS_PER_FULL;
    core_cfg.enable_prerender      = true;
    BuildInitialReaderPrefs(&core_cfg.initial_prefs);
    core_cfg.on_prefs_changed      = OnReaderPrefsChanged;
    core_cfg.prefs_ctx             = rt;

    if (rt->wr_client == nullptr ||
        ibr_core_create(&rt->core, &core_cfg) != IKB_OK ||
        ibr_core_add_provider(rt->core, weread_provider_get(), &rt->wra_prov_ctx) != IKB_OK) {
        ESP_LOGE(kTag, "ibr_core / weread provider mount failed");
        DestroyRuntime();
        return scr;
    }
    {
        ibr_reader_prefs_t active_prefs{};
        ibr_core_get_reader_prefs(rt->core, &active_prefs);
        ApplyReaderPrefsToRuntime(rt, &active_prefs);
    }

    const lv_font_t *f_body = UiFont(UiFontRole::Body);
    const lv_font_t *f_emph = UiFont(UiFontRole::TitleEmphasis);
    if (f_emph == nullptr) f_emph = UiFont(UiFontRole::Emphasis);
    const lv_font_t *f_cap  = UiFont(UiFontRole::Caption);

    ibr_lvgl_cfg_t lv_cfg{};
    ibr_lvgl_cfg_default(&lv_cfg);
    lv_cfg.core                 = rt->core;
    lv_cfg.owns_core            = true;
    lv_cfg.parent               = rt->body;
    lv_cfg.reader_parent        = rt->reader_root;
    lv_cfg.disp_w               = disp_w;
    lv_cfg.disp_h               = disp_h;
    lv_cfg.status_bar_h         = rt->status_height;
    lv_cfg.show_own_header      = false;
    lv_cfg.theme.font_body      = f_body;
    lv_cfg.theme.font_emphasis  = (f_emph != nullptr) ? f_emph : f_body;
    lv_cfg.theme.font_caption   = (f_cap != nullptr) ? f_cap : f_body;
    lv_cfg.theme.dark_mode      = UiThemeIsDark();
    lv_cfg.theme.use_direct_i1  = (rt->disp_caps.native_format != BSP_PIXFMT_I1);
    lv_cfg.theme.direct_i1_flag = kRasterImageDirectI1Flag;
    lv_cfg.on_chrome_visibility = OnChromeVisibility;
    lv_cfg.on_request_refresh   = OnRequestRefresh;
    lv_cfg.on_set_content_role  = OnSetContentRole;
    lv_cfg.on_exit_requested    = OnExitRequested;
    lv_cfg.on_reader_tap        = OnReaderTap;
    lv_cfg.on_attach_haptic     = [](void * /*ctx*/, lv_obj_t *obj) { HapticAttachClick(obj); };
    lv_cfg.host_ctx             = rt;

    if (ibr_lvgl_shell_create(&rt->shell, &lv_cfg) != IKB_OK) {
        ESP_LOGE(kTag, "ibr_lvgl_shell_create failed");
        DestroyRuntime();
        return scr;
    }

    VkKeyScreenDesc keys{};
    keys.factory                = WeReadScreen::Create;
    keys.on_key                 = OnVkKey;
    keys.on_boot_click          = OnBootClick;
    keys.on_boot_long_press     = OnBootLongPress;
    keys.volume_keys_turn_pages = [] { return true; };
    keys.on_page_key            = [](const char *key, bool /*long_press*/) { return OnVkKey(key); };
    VkKey_AttachScreen(scr, "WeRead", keys);

    s_lifecycle.Bind(scr, {OnPeriodicUpdate, OnPowerEvent, OnLeaveScreen, 100u});

    AttachDisplayPerf(disp);
    const int64_t t_before_sync = esp_timer_get_time();
    (void)ibr_lvgl_shell_sync(rt->shell, true);
    const int64_t t_done = esp_timer_get_time();
    const esp_app_desc_t *app_desc = esp_app_get_description();
    ESP_LOGI(kPerfTag, "screen_open ver=v%s fw=%s %s init_us=%lld sync_us=%lld total_us=%lld",
             (app_desc != nullptr && app_desc->version[0] != '\0') ? app_desc->version : FW_PROJECT_VER,
             FW_GIT_SHA,
             FW_SUBMODULES_LOG,
             static_cast<long long>(t_before_sync - t_create_start),
             static_cast<long long>(t_done - t_before_sync),
             static_cast<long long>(t_done - t_create_start));
    LogReaderPerfIfNeeded(rt);
    return scr;
}
