#include "ui/apps/weread/weread_screen.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <new>
#include <sys/socket.h>
#include <sys/stat.h>

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <lvgl.h>

#include "bsp_display.h"
#include "bsp_profile.h"
#include "boards/common/board/board.h"
#include "boards/common/storage/sd_access.h"
#include "config.h"
#include "ibr_pal/ibr_pal.h"
#include "ibr_ui/ibr_local_provider.h"
#include "ibr_ui/ibr_shell.h"
#include "infra/image/raster_image.h"
#include "infra/inkbook/ibr_pal_fs_esp32.h"
#include "infra/inkbook/ibr_pal_image_esp32.h"
#include "infra/inkbook/ibr_pal_mem_esp32.h"
#include "infra/inkbook/ibr_pal_task_esp32.h"
#include "infra/storage/sd_paths.h"
#include "sysmgmt/product_defaults.h"
#include "ui/apps/settings/network/network_screen.h"
#include "ui/apps/weread/ibr_pal_font_esp32.h"
#include "ui/common/drawing/adapter/epd_refresh.h"
#include "ui/common/drawing/rendering/epd_content_policy.h"
#include "ui/common/drawing/ui_theme.h"
#include "ui/common/runtime/input/vk_key_handler.h"
#include "ui/common/runtime/lvgl/ui_dispatch.h"
#include "ui/common/runtime/page_lifecycle.h"
#include "ui/common/runtime/screen_common_nav.h"
#include "weread/weread.h"
#include "weread_app/weread_provider.h"
#include "wr_hal_esp32.h"

namespace {

constexpr const char *kTag = "WeReadScreen";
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

void MigrateLegacyWeReadDirIfNeeded() {
    if (std::strcmp(SD_PATH_WEREAD_LEGACY, SD_PATH_WEREAD) == 0) {
        return;
    }
    SdAccessTransaction tx;
    if (!tx || SdAccessIsQuiescing()) {
        return;
    }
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

void EnsureStorageDirectories(const ibr_pal_t &pal) {
    bool admitted = false;
    {
        SdAccessTransaction tx;
        if (tx && !SdAccessIsQuiescing()) {
            admitted = true;
            (void)SdEnsureDir(SD_PATH_WEREAD);
            (void)SdEnsureDir(kBooksRootDir);
        }
    }
    if (admitted && pal.fs.recover_dir != nullptr) {
        /* PalFsRecoverDir manages its own SdAccessTransaction (zero nesting). */
        (void)pal.fs.recover_dir(pal.fs.ctx, kBooksRootDir);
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
    if (!Board::GetInstance().IsNetworkReady()) {
        if (!Board::GetInstance().IsWifiConfigMode()) {
            (void)Board::GetInstance().EnsureNetworkReady(8000);
        }
        if (!Board::GetInstance().IsNetworkReady()) {
            return WR_ERR_HTTP;
        }
    }
    return tr->wr_hal.http_request(tr->wr_hal.ctx, req, on_header, on_body, cb_ctx, resp);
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
 * Active WeReadScreen Instance State
 * ------------------------------------------------------------------------- */
struct WeReadScreenRuntime {
    lv_obj_t              *scr = nullptr;
    lv_obj_t              *canvas_img = nullptr;
    uint16_t               disp_w = 0u;
    uint16_t               disp_h = 0u;

    uint8_t               *i1_buf = nullptr;
    size_t                 i1_buf_bytes = 0u;
    uint16_t               i1_stride = 0u;
    lv_image_dsc_t         i1_dsc{};

    uint8_t               *l8_buf = nullptr;
    size_t                 l8_buf_bytes = 0u;
    lv_image_dsc_t         l8_dsc{};

    bsp_display_caps_t     disp_caps{};
    bool                   use_palette_i1 = false;

    uint32_t               present_seq = 0u;
    uint32_t               last_perf_ch = UINT32_MAX;
    uint32_t               last_perf_page = UINT32_MAX;
    uint64_t               last_perf_doc_gen = 0ull;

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
    ibr_shell_t           *shell = nullptr;
    void                  *wra_prov_ctx = nullptr;
    void                  *local_prov_ctx = nullptr;
};

WeReadScreenRuntime *g_rt = nullptr;

void LogReaderPerfIfNeeded(WeReadScreenRuntime *rt);

bool TryResumeShellFromStandby(WeReadScreenRuntime *rt, bool user_initiated) {
    if (rt == nullptr || rt->shell == nullptr) {
        return false;
    }
    if (!user_initiated && rt->reattach_mounted_retries >= 5u) {
        /* Back off periodic 200ms retries to every ~5s once mounted SD reattach
         * fails repeatedly, while keeping pending_fs_reattach armed so any user
         * input or later restoration immediately recovers without wedging UI. */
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
    const ikb_err_t resume_err = ibr_shell_resume(rt->shell);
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
    } else {
        ESP_LOGW(kTag, "standby resume still pending (err=%d, sd=%d)",
                 static_cast<int>(resume_err),
                 static_cast<int>(SdAccessStatus().code));
    }
    return false;
}

void LogReaderPerfIfNeeded(WeReadScreenRuntime *rt) {
    if (rt == nullptr || rt->shell == nullptr || rt->suspended) {
        return;
    }
    ibr_shell_stats_t st{};
    ibr_shell_get_stats(rt->shell, &st);
    const rd_session_t *sess = ibr_shell_reader_session(rt->shell);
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
             "stack_free=%u internal_free=%u psram_largest=%u",
             static_cast<unsigned>(sess->cur.chapter_index + 1u),
             static_cast<unsigned>(sess->cur_page + 1u),
             static_cast<unsigned>(pcnt),
             static_cast<unsigned>(sess->last_timings.open_us),
             static_cast<unsigned>(sess->last_timings.read_us),
             static_cast<unsigned>(sess->last_timings.layout_us),
             static_cast<unsigned>(sess->last_timings.image_us),
             static_cast<unsigned>(sess->last_timings.raster_us),
             static_cast<unsigned>(ibr_pal_task_esp32_min_stack_free(rt->task_pal)),
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
             static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)));
}

/* -------------------------------------------------------------------------
 * PAL Display, Input, and System Callbacks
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

ikb_err_t PalDisplayPresent(void *raw_ctx, const rd_fb_t *fb, ibr_waveform_t wave) {
    auto *rt = static_cast<WeReadScreenRuntime *>(raw_ctx);
    if (rt == nullptr || fb == nullptr || fb->pixels == nullptr ||
        rt->canvas_img == nullptr || !lv_obj_is_valid(rt->canvas_img)) {
        return IKB_ERR_INVALID_ARG;
    }
    if (fb->width != rt->disp_w || fb->height != rt->disp_h) {
        return IKB_ERR_INVALID_ARG;
    }

    if (rt->use_palette_i1) {
        if (fb->fmt != IKB_PIX_I1 || fb->stride < rt->i1_stride) {
            return IKB_ERR_INVALID_ARG;
        }
        uint8_t *dst_bits = rt->i1_buf + 8u;
        if (fb->stride == rt->i1_stride) {
            std::memcpy(dst_bits, fb->pixels, static_cast<size_t>(rt->i1_stride) * rt->disp_h);
        } else {
            for (uint16_t y = 0u; y < rt->disp_h; ++y) {
                std::memcpy(dst_bits + static_cast<size_t>(y) * rt->i1_stride,
                            fb->pixels + static_cast<size_t>(y) * fb->stride,
                            rt->i1_stride);
            }
        }
        if (wave == IBR_WAVE_FULL_CLEAN) {
            EpdRequestContentChange();
            EpdRequestBlackEqualization();
            EpdRequestScreenChange(true);
        }
        lv_image_set_src(rt->canvas_img, &rt->i1_dsc);
    } else if (wave == IBR_WAVE_FAST_MONO || rt->l8_buf == nullptr) {
        /* Fast 1-bit DU path: threshold I4/L8 -> Direct I1 without L8 gray scan */
        std::memset(rt->i1_buf, 0xFF, rt->i1_buf_bytes);
        for (uint16_t y = 0u; y < rt->disp_h; ++y) {
            const uint8_t *srow = fb->pixels + static_cast<size_t>(y) * fb->stride;
            uint8_t *drow = rt->i1_buf + static_cast<size_t>(y) * rt->i1_stride;
            if (fb->fmt == IKB_PIX_I4) {
                for (uint16_t x = 0u; x < rt->disp_w; ++x) {
                    const uint8_t b = srow[x >> 1];
                    const uint8_t q = ((x & 1u) == 0u) ? static_cast<uint8_t>(b >> 4)
                                                       : static_cast<uint8_t>(b & 0x0Fu);
                    if (q < 8u) {
                        drow[x >> 3] &= static_cast<uint8_t>(~(0x80u >> (x & 7u)));
                    }
                }
            } else if (fb->fmt == IKB_PIX_I1) {
                std::memcpy(drow, srow, rt->i1_stride);
            } else {
                for (uint16_t x = 0u; x < rt->disp_w; ++x) {
                    if (srow[x] < 128u) {
                        drow[x >> 3] &= static_cast<uint8_t>(~(0x80u >> (x & 7u)));
                    }
                }
            }
        }
        lv_image_set_src(rt->canvas_img, &rt->i1_dsc);
        EpdSetContentRole(rt->canvas_img, EpdContentRole::FastMonochrome);
    } else {
        /* 16-gray GC16 / Full Clean path: expand I4 -> L8 */
        bool has_mid_gray = false;
        for (uint16_t y = 0u; y < rt->disp_h; ++y) {
            const uint8_t *srow = fb->pixels + static_cast<size_t>(y) * fb->stride;
            uint8_t *drow = rt->l8_buf + static_cast<size_t>(y) * rt->disp_w;
            if (fb->fmt == IKB_PIX_I4) {
                uint16_t x = 0u;
                for (; x + 1u < rt->disp_w; x += 2u) {
                    const uint8_t b = srow[x >> 1];
                    const uint8_t hi = static_cast<uint8_t>(b >> 4);
                    const uint8_t lo = static_cast<uint8_t>(b & 0x0Fu);
                    drow[x]      = static_cast<uint8_t>((hi << 4) | hi);
                    drow[x + 1u] = static_cast<uint8_t>((lo << 4) | lo);
                    if ((hi > 0u && hi < 15u) || (lo > 0u && lo < 15u)) {
                        has_mid_gray = true;
                    }
                }
                if (x < rt->disp_w) {
                    const uint8_t hi = static_cast<uint8_t>(srow[x >> 1] >> 4);
                    drow[x] = static_cast<uint8_t>((hi << 4) | hi);
                    if (hi > 0u && hi < 15u) {
                        has_mid_gray = true;
                    }
                }
            } else if (fb->fmt == IKB_PIX_L8) {
                std::memcpy(drow, srow, rt->disp_w);
                for (uint16_t x = 0u; !has_mid_gray && x < rt->disp_w; ++x) {
                    if (drow[x] != 0u && drow[x] != 255u) {
                        has_mid_gray = true;
                    }
                }
            } else {
                for (uint16_t x = 0u; x < rt->disp_w; ++x) {
                    const uint8_t bit = static_cast<uint8_t>((srow[x >> 3] >> (7u - (x & 7u))) & 1u);
                    drow[x] = bit ? 255u : 0u;
                }
            }
        }
        lv_image_set_src(rt->canvas_img, &rt->l8_dsc);
        EpdSetContentRole(rt->canvas_img,
                          has_mid_gray ? EpdContentRole::Illustration : EpdContentRole::Monochrome);
        if (wave == IBR_WAVE_FULL_CLEAN) {
            EpdRequestContentChange();
            EpdRequestBlackEqualization();
        }
    }

    rt->present_seq++;
    lv_obj_invalidate(rt->canvas_img);
    KickDisplayRefresh();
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
                (void)ibr_shell_poll_providers(g_rt->shell);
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
    return !board.IsWifiConfigMode() && board.IsNetworkReady();
}

void PalSysOpenNetworkSettings(void * /*ctx*/) {
    ScreenNavigateTo(NetworkScreen::Create, WeReadScreen::Create);
}

/* -------------------------------------------------------------------------
 * Lifecycle, Standby SD Unmount, and Key / Touch Handlers
 * ------------------------------------------------------------------------- */
void DispatchKeyToShell(ibr_key_t key) {
    if (g_rt == nullptr || g_rt->shell == nullptr || g_rt->suspended) {
        return;
    }
    if (g_rt->pending_fs_reattach && !TryResumeShellFromStandby(g_rt, true)) {
        return;
    }
    ibr_event_t ev{};
    ev.type = IBR_EVT_KEY;
    ev.key  = key;
    bool quit = false;
    (void)ibr_shell_handle_event(g_rt->shell, &ev, &quit);
    LogReaderPerfIfNeeded(g_rt);
}

bool OnVkKey(const char *key) {
    if (key == nullptr || g_rt == nullptr || g_rt->shell == nullptr || g_rt->suspended) {
        return false;
    }
    if (std::strcmp(key, "vk_prev") == 0) {
        DispatchKeyToShell(IBR_KEY_PREV);
        return true;
    }
    if (std::strcmp(key, "vk_next") == 0) {
        DispatchKeyToShell(IBR_KEY_NEXT);
        return true;
    }
    if (std::strcmp(key, "vk_home") == 0) {
        if (g_rt->pending_fs_reattach && !TryResumeShellFromStandby(g_rt, true)) {
            ScreenGoHome();
            return true;
        }
        const uint32_t before_seq = g_rt->present_seq;
        ibr_shell_stats_t before_st{};
        ibr_shell_get_stats(g_rt->shell, &before_st);

        DispatchKeyToShell(IBR_KEY_BACK);

        ibr_shell_stats_t after_st{};
        ibr_shell_get_stats(g_rt->shell, &after_st);
        const bool handled = (g_rt->present_seq != before_seq) ||
                             (before_st.in_reader != after_st.in_reader) ||
                             (before_st.sheet_open != after_st.sheet_open);
        if (!handled) {
            ScreenGoHome();
        }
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
    ibr_shell_stats_t st{};
    ibr_shell_get_stats(g_rt->shell, &st);
    if (st.in_reader && !st.sheet_open) {
        DispatchKeyToShell(IBR_KEY_MENU);
    } else {
        DispatchKeyToShell(IBR_KEY_SELECT);
    }
    return true;
}

bool OnBootLongPress() {
    if (g_rt == nullptr || g_rt->shell == nullptr || g_rt->suspended) {
        return false;
    }
    if (g_rt->pending_fs_reattach && !TryResumeShellFromStandby(g_rt, true)) {
        return true;
    }
    const ibr_view_kind_t vk = ibr_shell_active_view_kind(g_rt->shell);
    if (vk == IBR_VIEW_LIST) {
        DispatchKeyToShell(IBR_KEY_MENU);
    } else {
        DispatchKeyToShell(IBR_KEY_HOME);
    }
    return true;
}

void OnPeriodicUpdate() {
    if (g_rt == nullptr || g_rt->shell == nullptr || g_rt->suspended) {
        return;
    }
    if (g_rt->pending_fs_reattach && !TryResumeShellFromStandby(g_rt, false)) {
        return;
    }
    (void)ibr_shell_poll_providers(g_rt->shell);
    LogReaderPerfIfNeeded(g_rt);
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
            ibr_shell_suspend(g_rt->shell);
            if (g_rt->pal.fs.detach_all != nullptr) {
                /* Defense-in-depth: guarantee 0 open handles even if shell was already suspended. */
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

    if (rt->shell != nullptr) {
        ibr_shell_destroy(rt->shell);
        rt->shell = nullptr;
    }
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

    heap_caps_free(rt->i1_buf);
    heap_caps_free(rt->l8_buf);

    ibr_pal_mem_esp32_destroy(rt->mem_pal);
    rt->~WeReadScreenRuntime();
    heap_caps_free(rt);
}

void OnLeaveScreen() {
    DestroyRuntime();
}

}  // namespace

lv_obj_t *WeReadScreen::Create() {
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
    lv_obj_remove_style_all(scr);
    lv_obj_clear_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(scr, disp_w, disp_h);
    lv_obj_set_pos(scr, 0, 0);
    lv_obj_set_style_bg_color(scr, UiColorBackground(), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_add_flag(scr, LV_OBJ_FLAG_CLICKABLE);

    void *raw_rt = heap_caps_malloc(sizeof(WeReadScreenRuntime), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (raw_rt == nullptr) {
        raw_rt = heap_caps_malloc(sizeof(WeReadScreenRuntime), MALLOC_CAP_8BIT);
    }
    if (raw_rt == nullptr) {
        return scr;
    }
    auto *rt = new (raw_rt) WeReadScreenRuntime();
    rt->scr    = scr;
    rt->disp_w = disp_w;
    rt->disp_h = disp_h;
    g_rt       = rt;

    rt->canvas_img = lv_image_create(scr);
    lv_obj_set_pos(rt->canvas_img, 0, 0);
    lv_obj_set_size(rt->canvas_img, disp_w, disp_h);
    lv_obj_clear_flag(rt->canvas_img, LV_OBJ_FLAG_CLICKABLE);

    if (bsp_display_t *bsp_disp = bsp_display_get();
        bsp_disp != nullptr && bsp_disp->ops != nullptr && bsp_disp->ops->get_caps != nullptr) {
        bsp_disp->ops->get_caps(bsp_disp->ctx, &rt->disp_caps);
    } else {
        rt->disp_caps.native_format = BSP_PIXFMT_I1;
        rt->disp_caps.gray_levels   = 2u;
    }
    const bool need_l8 = (rt->disp_caps.gray_levels > 2u);
    rt->use_palette_i1 = (rt->disp_caps.native_format == BSP_PIXFMT_I1 && !need_l8);

    rt->i1_stride = static_cast<uint16_t>((disp_w + 7u) >> 3);
    if (rt->use_palette_i1) {
        rt->i1_buf_bytes = 8u + static_cast<size_t>(rt->i1_stride) * disp_h;
        rt->i1_buf = static_cast<uint8_t *>(
            heap_caps_malloc(rt->i1_buf_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (rt->i1_buf != nullptr) {
            const uint8_t palette[8] = {0u, 0u, 0u, 255u, 255u, 255u, 255u, 255u};
            std::memcpy(rt->i1_buf, palette, sizeof(palette));
            std::memset(rt->i1_buf + 8u, 0xFF, rt->i1_buf_bytes - 8u);
            rt->i1_dsc.header.magic  = LV_IMAGE_HEADER_MAGIC;
            rt->i1_dsc.header.cf     = LV_COLOR_FORMAT_I1;
            rt->i1_dsc.header.flags  = 0u;
            rt->i1_dsc.header.w      = disp_w;
            rt->i1_dsc.header.h      = disp_h;
            rt->i1_dsc.header.stride = rt->i1_stride;
            rt->i1_dsc.data_size     = rt->i1_buf_bytes;
            rt->i1_dsc.data          = rt->i1_buf;
        }
    } else {
        rt->i1_buf_bytes = static_cast<size_t>(rt->i1_stride) * disp_h;
        rt->i1_buf = static_cast<uint8_t *>(
            heap_caps_malloc(rt->i1_buf_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (rt->i1_buf != nullptr) {
            std::memset(rt->i1_buf, 0xFF, rt->i1_buf_bytes);
            rt->i1_dsc.header.magic  = LV_IMAGE_HEADER_MAGIC;
            rt->i1_dsc.header.cf     = LV_COLOR_FORMAT_I1;
            rt->i1_dsc.header.flags  = kRasterImageDirectI1Flag;
            rt->i1_dsc.header.w      = disp_w;
            rt->i1_dsc.header.h      = disp_h;
            rt->i1_dsc.header.stride = rt->i1_stride;
            rt->i1_dsc.data_size     = rt->i1_buf_bytes;
            rt->i1_dsc.data          = rt->i1_buf;
        }
    }
    if (need_l8) {
        rt->l8_buf_bytes = static_cast<size_t>(disp_w) * disp_h;
        rt->l8_buf = static_cast<uint8_t *>(
            heap_caps_malloc(rt->l8_buf_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (rt->l8_buf != nullptr) {
            std::memset(rt->l8_buf, 0xFF, rt->l8_buf_bytes);
            rt->l8_dsc.header.magic  = LV_IMAGE_HEADER_MAGIC;
            rt->l8_dsc.header.cf     = LV_COLOR_FORMAT_L8;
            rt->l8_dsc.header.flags  = 0u;
            rt->l8_dsc.header.w      = disp_w;
            rt->l8_dsc.header.h      = disp_h;
            rt->l8_dsc.header.stride = disp_w;
            rt->l8_dsc.data_size     = rt->l8_buf_bytes;
            rt->l8_dsc.data          = rt->l8_buf;
        }
    }

    const bool buf_ok = (rt->i1_buf != nullptr) && (!need_l8 || rt->l8_buf != nullptr);

    if (!buf_ok ||
        !rt->http_transport.Init() ||
        ibr_pal_mem_esp32_create(&rt->mem_pal, nullptr) != IKB_OK ||
        ibr_pal_fs_esp32_create(&rt->fs_pal) != IKB_OK ||
        ibr_pal_task_esp32_create(&rt->task_pal, nullptr) != IKB_OK) {
        ESP_LOGE(kTag, "PAL core initialization failed");
        DestroyRuntime();
        return scr;
    }

    ibr_pal_mem_esp32_bind(rt->mem_pal, &rt->pal);
    ibr_pal_fs_esp32_bind(rt->fs_pal, &rt->pal);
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
    rt->pal.display.present           = PalDisplayPresent;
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
    EnsureStorageDirectories(rt->pal);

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

    ibr_shell_cfg_t sh_cfg{};
    ibr_shell_cfg_default(&sh_cfg);
    sh_cfg.pal                   = &rt->pal;
    sh_cfg.books_dir             = kBooksRootDir;
    sh_cfg.cache_dir             = SD_PATH_WEREAD;
    sh_cfg.default_font_size_px  = static_cast<uint16_t>(
        std::clamp<int>(BOARD_READER_FONT_SIZE, IBR_SHELL_MIN_FONT_PX, IBR_SHELL_MAX_FONT_PX));
    sh_cfg.full_refresh_interval = BOARD_DISPLAY_PARTIALS_PER_FULL;
    sh_cfg.enable_prerender      = true;

    if (rt->wr_client == nullptr ||
        ibr_shell_create(&rt->shell, &sh_cfg) != IKB_OK ||
        ibr_shell_add_provider(rt->shell, weread_provider_get(), &rt->wra_prov_ctx) != IKB_OK ||
        ibr_shell_add_provider(rt->shell, ibr_local_provider_get(), &rt->local_prov_ctx) != IKB_OK ||
        weread_provider_attach_client(rt->wra_prov_ctx, rt->wr_client, false) != IKB_OK) {
        ESP_LOGE(kTag, "ibr_shell / provider mount failed");
        DestroyRuntime();
        return scr;
    }

    lv_obj_add_event_cb(
        scr,
        [](lv_event_t *e) {
            if (g_rt == nullptr || g_rt->shell == nullptr || g_rt->suspended) {
                return;
            }
            if (g_rt->pending_fs_reattach && !TryResumeShellFromStandby(g_rt, true)) {
                return;
            }
            lv_indev_t *indev = lv_event_get_indev(e);
            if (indev == nullptr) {
                return;
            }
            lv_point_t pt{};
            lv_indev_get_point(indev, &pt);
            ibr_event_t ev{};
            ev.type = IBR_EVT_TAP;
            ev.x    = static_cast<int16_t>(
                std::clamp<int32_t>(pt.x, 0, static_cast<int32_t>(g_rt->disp_w) - 1));
            ev.y    = static_cast<int16_t>(
                std::clamp<int32_t>(pt.y, 0, static_cast<int32_t>(g_rt->disp_h) - 1));
            bool quit = false;
            (void)ibr_shell_handle_event(g_rt->shell, &ev, &quit);
            LogReaderPerfIfNeeded(g_rt);
        },
        LV_EVENT_CLICKED,
        nullptr);

    VkKeyScreenDesc keys{};
    keys.factory                = WeReadScreen::Create;
    keys.on_key                 = OnVkKey;
    keys.on_boot_click          = OnBootClick;
    keys.on_boot_long_press     = OnBootLongPress;
    keys.volume_keys_turn_pages = [] { return true; };
    keys.on_page_key            = [](const char *key, bool /*long_press*/) { return OnVkKey(key); };
    VkKey_AttachScreen(scr, "WeRead", keys);

    s_lifecycle.Bind(scr, {OnPeriodicUpdate, OnPowerEvent, OnLeaveScreen, 200u});

    (void)ibr_shell_force_present(rt->shell);
    LogReaderPerfIfNeeded(rt);
    return scr;
}
