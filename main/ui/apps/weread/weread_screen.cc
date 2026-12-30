#include "ui/apps/weread/weread_screen.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <mutex>
#include <new>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <lvgl.h>

#include "boards/common/board/board.h"
#include "boards/common/storage/sd_access.h"
#include "config.h"
#include "ibr_pal/ibr_pal.h"
#include "ibr_ui/ibr_local_provider.h"
#include "ibr_ui/ibr_shell.h"
#include "infra/inkbook/ibr_pal_fs_esp32.h"
#include "infra/inkbook/ibr_pal_image_esp32.h"
#include "infra/inkbook/ibr_pal_mem_esp32.h"
#include "infra/inkbook/ibr_pal_task_esp32.h"
#include "infra/image/raster_image.h"
#include "infra/storage/sd_paths.h"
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
constexpr uint16_t kQrMaxDimPx = 280u;
constexpr size_t kShelfBatchSize = 20u;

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
    SdAccessTransaction tx;
    if (!tx || SdAccessIsQuiescing()) {
        return;
    }
    (void)SdEnsureDir(SD_PATH_WEREAD);
    (void)SdEnsureDir(kBooksRootDir);
    if (pal.fs.recover_dir != nullptr) {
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

/* -------------------------------------------------------------------------
 * ESP32 Online QR-Poll & Shelf/Cover Sync Decorator over `weread_provider`
 * (Reuses 100% of `weread_provider` + `rd_source_weread` without duplication)
 * ------------------------------------------------------------------------- */
enum class OnlineTaskKind : uint8_t {
    kNone      = 0,
    kQrLogin   = 1,
    kShelfSync = 2,
};

using ListGetItemFn = bool (*)(void *, uint32_t, ibr_list_item_t *);

struct Esp32WeReadProviderCtx {
    const ibr_provider_t *inner_prov = nullptr;
    void                 *inner_ctx = nullptr;
    ListGetItemFn         inner_list_get_item = nullptr;
    ibr_host_t            host{};
    std::string           cache_dir;
    Esp32HttpTransport   *transport = nullptr;
    wr_client_t          *client = nullptr;

    std::mutex            mu;
    uint64_t              epoch = 1ull;
    bool                  suspended = false;
    bool                  shutting_down = false;
    bool                  worker_busy = false;
    bool                  qr_modal_active = false;
    bool                  qr_text_dirty = false;
    bool                  need_inner_reattach = false;
    bool                  need_inner_refresh = false;
    bool                  pending_session_dirty = false;
    bool                  pending_logged_in = false;
    wr_session_t          pending_session{};
    char                  qr_body_pending[160]{};
    char                  qr_body_ui[160]{};
    rd_bitmap_t           qr_bmp{};
    uint8_t              *qr_raw_png = nullptr;
    size_t                qr_raw_len = 0u;
    bool                  qr_raw_dirty = false;
};

struct OnlineJobArg {
    Esp32WeReadProviderCtx *ctx = nullptr;
    OnlineTaskKind          kind = OnlineTaskKind::kNone;
    uint64_t                epoch = 0ull;
    bool                    seed_logged_in = false;
    wr_session_t            seed_session{};
};

void FreeQrBitmap(const ibr_host_t &host, rd_bitmap_t &bmp) {
    if (bmp.pixels != nullptr && host.pal != nullptr) {
        if (host.pal->image_decoder.release != nullptr) {
            host.pal->image_decoder.release(host.pal->image_decoder.ctx, &bmp);
        } else if (host.pal->large_alloc.free != nullptr) {
            host.pal->large_alloc.free(host.pal->large_alloc.ctx, bmp.pixels);
        }
    }
    std::memset(&bmp, 0, sizeof(bmp));
}

bool CountBytesCb(const uint8_t * /*chunk*/, size_t len, void *raw) {
    *static_cast<size_t *>(raw) += len;
    return true;
}

struct ShelfIdCollector {
    std::vector<std::string> ids;
};

bool OnShelfIdCb(const wr_shelf_id_t *item, void *raw) {
    if (item != nullptr && item->book_id[0] != '\0' && item->type == 0) {
        static_cast<ShelfIdCollector *>(raw)->ids.emplace_back(item->book_id);
    }
    return true;
}

bool OnShelfBookCb(const wr_book_t *book, void *raw) {
    if (book != nullptr && book->book_id[0] != '\0') {
        static_cast<std::vector<wr_book_t> *>(raw)->push_back(*book);
    }
    return true;
}

wr_err_t SyncOnlineShelfAndCovers(Esp32WeReadProviderCtx *ctx, wr_client_t *oc, uint64_t job_epoch) {
    auto aborted = [&]() {
        std::lock_guard<std::mutex> guard(ctx->mu);
        return ctx->suspended || ctx->shutting_down || ctx->epoch != job_epoch ||
               ctx->transport->cancelled.load(std::memory_order_acquire);
    };
    if (aborted() || oc == nullptr || !wr_client_is_logged_in(oc)) {
        return WR_ERR_ABORTED;
    }
    if (!Board::GetInstance().IsNetworkReady()) {
        if (Board::GetInstance().IsWifiConfigMode() || !Board::GetInstance().EnsureNetworkReady(10000)) {
            return WR_ERR_HTTP;
        }
    }
    if (aborted()) {
        return WR_ERR_ABORTED;
    }

    ShelfIdCollector id_col;
    int64_t synckey = 0;
    int32_t book_count = 0;
    wr_err_t rc = wr_shelf_sync_ids(oc, 0, OnShelfIdCb, &id_col, &synckey, &book_count);
    if (rc == WR_ERR_AUTH_EXPIRED && !aborted()) {
        if (wr_auth_refresh(oc, "/shelf/sync") == WR_OK) {
            id_col.ids.clear();
            rc = wr_shelf_sync_ids(oc, 0, OnShelfIdCb, &id_col, &synckey, &book_count);
        }
    }
    if (rc != WR_OK) {
        return rc;
    }

    std::vector<wr_book_t> books;
    books.reserve(id_col.ids.size());
    for (size_t off = 0u; off < id_col.ids.size(); off += kShelfBatchSize) {
        if (aborted()) {
            return WR_ERR_ABORTED;
        }
        const size_t take = std::min(kShelfBatchSize, id_col.ids.size() - off);
        const char *batch[kShelfBatchSize]{};
        for (size_t i = 0u; i < take; ++i) {
            batch[i] = id_col.ids[off + i].c_str();
        }
        rc = wr_shelf_fetch_books(oc, batch, take, OnShelfBookCb, &books);
        if (rc == WR_ERR_AUTH_EXPIRED && !aborted() && wr_auth_refresh(oc, "/shelf/syncbook") == WR_OK) {
            rc = wr_shelf_fetch_books(oc, batch, take, OnShelfBookCb, &books);
        }
        if (rc != WR_OK) {
            return rc;
        }
    }

    if (aborted()) {
        return WR_ERR_ABORTED;
    }

    /* Persist shelf snapshot & per-book metadata inside SdAccessTransaction */
    {
        SdAccessTransaction tx;
        if (!tx || SdAccessIsQuiescing()) {
            return WR_ERR_STORAGE;
        }
        (void)wr_store_migrate_v2(oc);
        for (const auto &b : books) {
            (void)wr_store_save_book_meta(oc, &b);
        }
        rc = wr_store_save_shelf(oc, books.empty() ? nullptr : books.data(), books.size());
        if (rc != WR_OK) {
            return rc;
        }
    }

    /* Warm first page of missing shelf covers (up to 10 books per sync) */
    const size_t max_covers = std::min<size_t>(books.size(), 10u);
    for (size_t i = 0u; i < max_covers && !aborted(); ++i) {
        if (books[i].cover[0] == '\0') {
            continue;
        }
        char key[WR_IMAGE_KEY_LEN]{};
        if (wr_book_cover_key(&books[i], key) && key[0] != '\0') {
            size_t cached_bytes = 0u;
            bool already_cached = false;
            {
                SdAccessTransaction tx;
                if (!tx || SdAccessIsQuiescing()) {
                    break;
                }
                already_cached = (wr_image_read(oc, key, CountBytesCb, &cached_bytes) == WR_OK &&
                                  cached_bytes > 16u);
            }
            if (already_cached) {
                continue;
            }
        }
        SdAccessTransaction tx;
        if (!tx || SdAccessIsQuiescing()) {
            break;
        }
        (void)wr_book_cover(oc, &books[i], key);
    }
    return WR_OK;
}

void RunOnlineQrLogin(Esp32WeReadProviderCtx *ctx, wr_client_t *oc, uint64_t job_epoch) {
    auto aborted = [&]() {
        std::lock_guard<std::mutex> guard(ctx->mu);
        return ctx->suspended || ctx->shutting_down || ctx->epoch != job_epoch ||
               !ctx->qr_modal_active || ctx->transport->cancelled.load(std::memory_order_acquire);
    };
    auto wake = [&]() {
        if (ctx->host.pal != nullptr && ctx->host.pal->input.wake_ui != nullptr) {
            ctx->host.pal->input.wake_ui(ctx->host.pal->input.ctx);
        }
    };

    if (!Board::GetInstance().IsNetworkReady()) {
        if (Board::GetInstance().IsWifiConfigMode() || !Board::GetInstance().EnsureNetworkReady(15000)) {
            std::lock_guard<std::mutex> guard(ctx->mu);
            if (ctx->epoch == job_epoch && ctx->qr_modal_active) {
                std::snprintf(ctx->qr_body_pending, sizeof(ctx->qr_body_pending), "%s",
                              "Wi-Fi 未连接，请点击「网络设置」连接后再扫码");
                ctx->qr_text_dirty = true;
            }
            wake();
            return;
        }
    }
    if (aborted() || oc == nullptr) {
        return;
    }

    wr_qr_session_t qr{};
    wr_err_t rc = wr_auth_start_qr(oc, &qr);
    if (rc != WR_OK || qr.qr_image == nullptr || qr.qr_image_len == 0u) {
        wr_qr_session_free(oc, &qr);
        std::lock_guard<std::mutex> guard(ctx->mu);
        if (ctx->epoch == job_epoch && ctx->qr_modal_active) {
            std::snprintf(ctx->qr_body_pending, sizeof(ctx->qr_body_pending),
                          "获取登录二维码失败 (%s)", wr_err_str(rc));
            ctx->qr_text_dirty = true;
        }
        wake();
        return;
    }

    {
        std::lock_guard<std::mutex> guard(ctx->mu);
        if (ctx->epoch == job_epoch && ctx->qr_modal_active) {
            if (ctx->qr_raw_png != nullptr) {
                heap_caps_free(ctx->qr_raw_png);
                ctx->qr_raw_png = nullptr;
                ctx->qr_raw_len = 0u;
            }
            ctx->qr_raw_png = static_cast<uint8_t *>(
                heap_caps_malloc(qr.qr_image_len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
            if (ctx->qr_raw_png != nullptr) {
                std::memcpy(ctx->qr_raw_png, qr.qr_image, qr.qr_image_len);
                ctx->qr_raw_len   = qr.qr_image_len;
                ctx->qr_raw_dirty = true;
            }
            std::snprintf(ctx->qr_body_pending, sizeof(ctx->qr_body_pending), "%s",
                          "请使用手机微信扫描二维码登录");
            ctx->qr_text_dirty = true;
        }
    }
    wake();

    for (int round = 0; round < 10 && !aborted(); ++round) {
        wr_qr_status_t status = WR_QR_WAITING;
        char wx_code[96]{};
        rc = wr_auth_poll_qr(oc, &qr, &status, wx_code, sizeof(wx_code));
        if (aborted()) {
            break;
        }
        if (rc != WR_OK) {
            std::lock_guard<std::mutex> guard(ctx->mu);
            if (ctx->epoch == job_epoch && ctx->qr_modal_active) {
                std::snprintf(ctx->qr_body_pending, sizeof(ctx->qr_body_pending),
                              "等待扫码超时或网络中断 (%s)", wr_err_str(rc));
                ctx->qr_text_dirty = true;
            }
            wake();
            break;
        }
        if (status == WR_QR_SCANNED) {
            constexpr const char *kScannedMsg = "已扫码，请在手机微信中点击确认登录...";
            bool changed = false;
            {
                std::lock_guard<std::mutex> guard(ctx->mu);
                if (ctx->epoch == job_epoch && ctx->qr_modal_active &&
                    std::strcmp(ctx->qr_body_pending, kScannedMsg) != 0) {
                    std::snprintf(ctx->qr_body_pending, sizeof(ctx->qr_body_pending), "%s", kScannedMsg);
                    ctx->qr_text_dirty = true;
                    changed = true;
                }
            }
            if (changed) {
                wake();
            }
            continue;
        }
        if (status == WR_QR_TIMEOUT || status == WR_QR_CANCELED || status == WR_QR_ERROR) {
            std::lock_guard<std::mutex> guard(ctx->mu);
            if (ctx->epoch == job_epoch && ctx->qr_modal_active) {
                std::snprintf(ctx->qr_body_pending, sizeof(ctx->qr_body_pending), "%s",
                              (status == WR_QR_CANCELED)
                                  ? "已取消扫码，请点击「扫码登录」重试"
                                  : "二维码已过期，请点击「扫码登录」重新获取");
                ctx->qr_text_dirty = true;
            }
            wake();
            break;
        }
        if (status == WR_QR_CONFIRMED && wx_code[0] != '\0') {
            rc = wr_auth_login(oc, wx_code);
            if (rc == WR_OK) {
                {
                    std::lock_guard<std::mutex> guard(ctx->mu);
                    if (ctx->epoch == job_epoch) {
                        std::snprintf(ctx->qr_body_pending, sizeof(ctx->qr_body_pending), "%s",
                                      "登录成功，正在同步微信读书书架...");
                        ctx->qr_text_dirty = true;
                    }
                }
                wake();
                (void)SyncOnlineShelfAndCovers(ctx, oc, job_epoch);
                {
                    std::lock_guard<std::mutex> guard(ctx->mu);
                    if (ctx->epoch == job_epoch) {
                        ctx->qr_modal_active     = false;
                        ctx->qr_text_dirty       = true;
                        ctx->need_inner_reattach = true;
                        ctx->need_inner_refresh  = true;
                    }
                }
            } else {
                std::lock_guard<std::mutex> guard(ctx->mu);
                if (ctx->epoch == job_epoch && ctx->qr_modal_active) {
                    std::snprintf(ctx->qr_body_pending, sizeof(ctx->qr_body_pending),
                                  "登录验证失败 (%s)", wr_err_str(rc));
                    ctx->qr_text_dirty = true;
                }
            }
            wake();
            break;
        }
    }

    wr_qr_session_free(oc, &qr);
}

void Esp32OnlineWorkerFn(void *raw_arg) {
    auto *job = static_cast<OnlineJobArg *>(raw_arg);
    if (job == nullptr || job->ctx == nullptr) {
        heap_caps_free(job);
        return;
    }
    Esp32WeReadProviderCtx *ctx = job->ctx;
    const OnlineTaskKind kind = job->kind;
    const uint64_t job_epoch = job->epoch;
    const bool seed_logged_in = job->seed_logged_in;
    const wr_session_t seed_session = job->seed_session;
    heap_caps_free(job);

    /* Use a dedicated worker-local wr_client_t so ibr_io NEVER mutates ctx->client
     * concurrently with the UI thread / weread_provider. Session changes are
     * marshaled back to ctx->client on the UI thread in Esp32WraOnPoll(). */
    wr_client_t *oc = (ctx->transport != nullptr)
                    ? wr_client_create(&ctx->transport->wr_hal, nullptr)
                    : nullptr;
    if (oc != nullptr) {
        (void)wr_client_device_id(oc);
        if (!ctx->cache_dir.empty()) {
            (void)wr_client_set_cache_dir(oc, ctx->cache_dir.c_str());
        }
        if (kind == OnlineTaskKind::kShelfSync && seed_logged_in && !wr_client_is_logged_in(oc)) {
            (void)wr_client_set_session(oc, &seed_session);
        }

        const bool before_logged = wr_client_is_logged_in(oc);
        wr_session_t before_sess{};
        if (before_logged) {
            wr_client_get_session(oc, &before_sess);
        }

        if (kind == OnlineTaskKind::kQrLogin) {
            RunOnlineQrLogin(ctx, oc, job_epoch);
        } else if (kind == OnlineTaskKind::kShelfSync) {
            if (SyncOnlineShelfAndCovers(ctx, oc, job_epoch) == WR_OK) {
                std::lock_guard<std::mutex> guard(ctx->mu);
                if (!ctx->suspended && !ctx->shutting_down && ctx->epoch == job_epoch) {
                    ctx->need_inner_refresh = true;
                }
            }
        }

        const bool after_logged = wr_client_is_logged_in(oc);
        wr_session_t after_sess{};
        if (after_logged) {
            wr_client_get_session(oc, &after_sess);
        }
        const bool sess_changed =
            (after_logged != before_logged) ||
            (after_logged && std::memcmp(&after_sess, &before_sess, sizeof(after_sess)) != 0);
        if (before_logged && !after_logged && !ctx->cache_dir.empty()) {
            /* Server revoked/kicked session: clear .vid markers immediately on SD so even
             * an abrupt reboot before UI poll cannot zombie-restore an offline session. */
            SdAccessTransaction tx;
            if (tx && !SdAccessIsQuiescing()) {
                (void)std::remove((ctx->cache_dir + "/session.json").c_str());
                (void)std::remove((ctx->cache_dir + "/session.kv").c_str());
                (void)std::remove((ctx->cache_dir + "/session.kv.tmp").c_str());
                if (DIR *d = ::opendir(ctx->cache_dir.c_str())) {
                    while (struct dirent *de = ::readdir(d)) {
                        if (de->d_name[0] == '.') {
                            continue;
                        }
                        std::string sub = ctx->cache_dir + "/" + de->d_name;
                        (void)std::remove((sub + "/.vid").c_str());
                        (void)std::remove((sub + "/session.json").c_str());
                    }
                    (void)::closedir(d);
                }
            }
        }
        if (sess_changed) {
            std::lock_guard<std::mutex> guard(ctx->mu);
            if (!ctx->suspended && !ctx->shutting_down && ctx->epoch == job_epoch) {
                ctx->pending_logged_in     = after_logged;
                ctx->pending_session       = after_sess;
                ctx->pending_session_dirty = true;
                ctx->need_inner_reattach   = true;
                ctx->need_inner_refresh    = true;
            }
        }
        wr_client_destroy(oc);
    }

    bool should_wake = false;
    {
        std::lock_guard<std::mutex> guard(ctx->mu);
        ctx->worker_busy = false;
        should_wake = !ctx->suspended && !ctx->shutting_down &&
                      (ctx->need_inner_reattach || ctx->need_inner_refresh ||
                       ctx->qr_raw_dirty || ctx->qr_text_dirty);
    }
    if (should_wake && ctx->host.pal != nullptr && ctx->host.pal->input.wake_ui != nullptr) {
        ctx->host.pal->input.wake_ui(ctx->host.pal->input.ctx);
    }
}

bool SubmitOnlineTask(Esp32WeReadProviderCtx *ctx, OnlineTaskKind kind,
                      bool seed_logged_in = false, const wr_session_t *seed_session = nullptr) {
    if (ctx == nullptr || ctx->host.pal == nullptr || ctx->host.pal->task.submit_io == nullptr) {
        return false;
    }
    uint64_t job_epoch = 0ull;
    {
        std::lock_guard<std::mutex> guard(ctx->mu);
        if (ctx->suspended || ctx->shutting_down || ctx->worker_busy) {
            return false;
        }
        ctx->transport->SetCancelled(false);
        ctx->worker_busy = true;
        job_epoch        = ++ctx->epoch;
        if (kind == OnlineTaskKind::kQrLogin) {
            ctx->qr_modal_active = true;
            ctx->qr_text_dirty   = false;
            std::snprintf(ctx->qr_body_pending, sizeof(ctx->qr_body_pending), "%s",
                          "正在连接微信获取登录二维码...");
            std::memcpy(ctx->qr_body_ui, ctx->qr_body_pending, sizeof(ctx->qr_body_ui));
        }
    }

    void *raw_arg = heap_caps_malloc(sizeof(OnlineJobArg), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (raw_arg == nullptr) {
        raw_arg = heap_caps_malloc(sizeof(OnlineJobArg), MALLOC_CAP_8BIT);
    }
    if (raw_arg == nullptr) {
        std::lock_guard<std::mutex> guard(ctx->mu);
        ctx->worker_busy = false;
        if (kind == OnlineTaskKind::kQrLogin) {
            ctx->qr_modal_active = false;
            ctx->qr_text_dirty   = false;
        }
        return false;
    }
    auto *arg = new (raw_arg) OnlineJobArg();
    arg->ctx            = ctx;
    arg->kind           = kind;
    arg->epoch          = job_epoch;
    arg->seed_logged_in = seed_logged_in;
    if (seed_logged_in && seed_session != nullptr) {
        arg->seed_session = *seed_session;
    }

    if (ctx->host.pal->task.submit_io(ctx->host.pal->task.ctx, Esp32OnlineWorkerFn, arg) != IKB_OK) {
        heap_caps_free(arg);
        std::lock_guard<std::mutex> guard(ctx->mu);
        ctx->worker_busy = false;
        if (kind == OnlineTaskKind::kQrLogin) {
            ctx->qr_modal_active = false;
            ctx->qr_text_dirty   = false;
        }
        return false;
    }
    if (ctx->host.request_redraw != nullptr) {
        ctx->host.request_redraw(ctx->host.host_ctx);
    }
    return true;
}

ikb_err_t Esp32WraInit(void **out_ctx, const ibr_host_t *host) {
    if (out_ctx == nullptr || host == nullptr || host->pal == nullptr) {
        return IKB_ERR_INVALID_ARG;
    }
    *out_ctx = nullptr;

    void *raw = host->pal->fast_alloc.alloc(host->pal->fast_alloc.ctx, sizeof(Esp32WeReadProviderCtx));
    if (raw == nullptr) {
        return IKB_ERR_NOMEM;
    }
    auto *ctx = new (raw) Esp32WeReadProviderCtx();
    ctx->inner_prov = weread_provider_get();
    ctx->host       = *host;
    if (host->cache_dir != nullptr && host->cache_dir[0] != '\0') {
        ctx->cache_dir = host->cache_dir;
    }
    ctx->transport  = g_active_transport;

    weread_provider_set_http_backend(&kEsp32WraHttpBackend);

    ikb_err_t err = ctx->inner_prov->init(&ctx->inner_ctx, host);
    if (err != IKB_OK) {
        ctx->~Esp32WeReadProviderCtx();
        host->pal->fast_alloc.free(host->pal->fast_alloc.ctx, ctx);
        return err;
    }

    if (ctx->transport != nullptr) {
        ctx->client = wr_client_create(&ctx->transport->wr_hal, nullptr);
        if (ctx->client != nullptr) {
            (void)wr_client_device_id(ctx->client);
            if (host->cache_dir != nullptr && host->cache_dir[0] != '\0') {
                (void)wr_client_set_cache_dir(ctx->client, host->cache_dir);
            }
            (void)weread_provider_attach_client(ctx->inner_ctx, ctx->client, false);
        }
    }

    *out_ctx = ctx;
    return IKB_OK;
}

void Esp32WraSuspend(void *raw_ctx) {
    auto *ctx = static_cast<Esp32WeReadProviderCtx *>(raw_ctx);
    if (ctx == nullptr) {
        return;
    }
    {
        std::lock_guard<std::mutex> guard(ctx->mu);
        ctx->suspended = true;
        ctx->epoch++;
        ctx->need_inner_reattach = false;
        ctx->need_inner_refresh  = false;
    }
    if (ctx->transport != nullptr) {
        ctx->transport->SetCancelled(true);
    }
    if (ctx->inner_prov->suspend != nullptr) {
        ctx->inner_prov->suspend(ctx->inner_ctx);
    }
}

void Esp32WraResume(void *raw_ctx) {
    auto *ctx = static_cast<Esp32WeReadProviderCtx *>(raw_ctx);
    if (ctx == nullptr) {
        return;
    }
    if (ctx->transport != nullptr) {
        ctx->transport->SetCancelled(false);
    }
    {
        std::lock_guard<std::mutex> guard(ctx->mu);
        ctx->suspended = false;
    }
    if (ctx->inner_prov->resume != nullptr) {
        ctx->inner_prov->resume(ctx->inner_ctx);
    }
}

void Esp32WraShutdown(void *raw_ctx) {
    auto *ctx = static_cast<Esp32WeReadProviderCtx *>(raw_ctx);
    if (ctx == nullptr) {
        return;
    }
    {
        std::lock_guard<std::mutex> guard(ctx->mu);
        ctx->shutting_down   = true;
        ctx->suspended       = true;
        ctx->qr_modal_active = false;
        ctx->epoch++;
    }
    if (ctx->transport != nullptr) {
        ctx->transport->SetCancelled(true);
    }
    if (ctx->host.pal != nullptr && ctx->host.pal->task.wait_idle != nullptr) {
        ctx->host.pal->task.wait_idle(ctx->host.pal->task.ctx);
    }
    if (ctx->inner_prov->shutdown != nullptr) {
        ctx->inner_prov->shutdown(ctx->inner_ctx);
        ctx->inner_ctx = nullptr;
    }
    if (ctx->qr_raw_png != nullptr) {
        heap_caps_free(ctx->qr_raw_png);
        ctx->qr_raw_png = nullptr;
    }
    FreeQrBitmap(ctx->host, ctx->qr_bmp);
    if (ctx->client != nullptr) {
        wr_client_destroy(ctx->client);
        ctx->client = nullptr;
    }
    const ibr_host_t host = ctx->host;
    ctx->~Esp32WeReadProviderCtx();
    host.pal->fast_alloc.free(host.pal->fast_alloc.ctx, ctx);
}

void CancelAndDrainOnlineJobs(Esp32WeReadProviderCtx *ctx) {
    if (ctx == nullptr) {
        return;
    }
    {
        std::lock_guard<std::mutex> guard(ctx->mu);
        ctx->epoch++;
        ctx->qr_modal_active       = false;
        ctx->qr_text_dirty         = false;
        ctx->need_inner_reattach   = false;
        ctx->need_inner_refresh    = false;
        ctx->pending_session_dirty = false;
        ctx->qr_raw_dirty          = false;
    }
    if (ctx->transport != nullptr) {
        ctx->transport->SetCancelled(true);
    }
    if (ctx->host.pal != nullptr && ctx->host.pal->task.wait_idle != nullptr) {
        ctx->host.pal->task.wait_idle(ctx->host.pal->task.ctx);
    }
    if (ctx->transport != nullptr) {
        ctx->transport->SetCancelled(false);
    }
    {
        std::lock_guard<std::mutex> guard(ctx->mu);
        if (ctx->qr_raw_png != nullptr) {
            heap_caps_free(ctx->qr_raw_png);
            ctx->qr_raw_png = nullptr;
            ctx->qr_raw_len = 0u;
        }
        ctx->qr_raw_dirty = false;
    }
    FreeQrBitmap(ctx->host, ctx->qr_bmp);
}

bool Esp32WraGetListItem(void *raw_ctx, uint32_t index, ibr_list_item_t *out_item) {
    auto *ctx = static_cast<Esp32WeReadProviderCtx *>(raw_ctx);
    if (ctx == nullptr || ctx->inner_list_get_item == nullptr) {
        return false;
    }
    return ctx->inner_list_get_item(ctx->inner_ctx, index, out_item);
}

const ibr_action_item_t kQrModalButtons[] = {
    { WRA_ACT_LOGIN_START,  "重新获取", false },
    { WRA_ACT_NET_SETUP,    "网络设置", false },
    { WRA_ACT_LOGIN_CANCEL, "返回",     false },
};

ikb_err_t Esp32WraDescribeView(void *raw_ctx, ibr_view_desc_t *out_view) {
    auto *ctx = static_cast<Esp32WeReadProviderCtx *>(raw_ctx);
    if (ctx == nullptr || out_view == nullptr) {
        return IKB_ERR_INVALID_ARG;
    }
    bool modal_active = false;
    {
        std::lock_guard<std::mutex> guard(ctx->mu);
        modal_active = ctx->qr_modal_active;
        if (modal_active && ctx->qr_text_dirty) {
            std::memcpy(ctx->qr_body_ui, ctx->qr_body_pending, sizeof(ctx->qr_body_ui));
            ctx->qr_text_dirty = false;
        }
    }
    if (modal_active) {
        ctx->inner_list_get_item          = nullptr;
        std::memset(out_view, 0, sizeof(*out_view));
        out_view->kind                    = IBR_VIEW_MODAL;
        out_view->modal.title             = "微信读书 · 扫码登录";
        out_view->modal.body              = ctx->qr_body_ui;
        out_view->modal.center_image      = (ctx->qr_bmp.pixels != nullptr) ? &ctx->qr_bmp : nullptr;
        out_view->modal.progress_permille = -1;
        out_view->modal.buttons           = kQrModalButtons;
        out_view->modal.button_count      = static_cast<uint8_t>(
            sizeof(kQrModalButtons) / sizeof(kQrModalButtons[0]));
        return IKB_OK;
    }
    ikb_err_t err = ctx->inner_prov->describe_view(ctx->inner_ctx, out_view);
    if (err == IKB_OK && out_view->kind == IBR_VIEW_LIST && out_view->list.get_item != nullptr) {
        ctx->inner_list_get_item = out_view->list.get_item;
        out_view->list.get_item  = Esp32WraGetListItem;
    } else {
        ctx->inner_list_get_item = nullptr;
    }
    return err;
}

ikb_err_t Esp32WraOnSelectItem(void *raw_ctx, uint32_t index) {
    auto *ctx = static_cast<Esp32WeReadProviderCtx *>(raw_ctx);
    return (ctx && ctx->inner_prov->on_select_item)
         ? ctx->inner_prov->on_select_item(ctx->inner_ctx, index)
         : IKB_ERR_INVALID_ARG;
}

ikb_err_t Esp32WraOnAction(void *raw_ctx, uint32_t action_id) {
    auto *ctx = static_cast<Esp32WeReadProviderCtx *>(raw_ctx);
    if (ctx == nullptr) {
        return IKB_ERR_INVALID_ARG;
    }

    if (action_id == WRA_ACT_LOGOUT ||
        action_id == WRA_ACT_LOGIN_CANCEL ||
        action_id == WRA_ACT_DELETE_CACHE ||
        action_id == WRA_ACT_MERGE_IKB ||
        action_id == WRA_ACT_EXPORT_IKB) {
        CancelAndDrainOnlineJobs(ctx);
        return ctx->inner_prov->on_action(ctx->inner_ctx, action_id);
    }

    if (action_id == WRA_ACT_LOGIN_START) {
        CancelAndDrainOnlineJobs(ctx);
        if (SubmitOnlineTask(ctx, OnlineTaskKind::kQrLogin)) {
            return IKB_OK;
        }
        return ctx->inner_prov->on_action(ctx->inner_ctx, action_id);
    }

    if (action_id == WRA_ACT_REFRESH) {
        bool busy = false;
        {
            std::lock_guard<std::mutex> guard(ctx->mu);
            ctx->qr_modal_active = false;
            busy                 = ctx->worker_busy;
        }
        ikb_err_t err = ctx->inner_prov->on_action(ctx->inner_ctx, action_id);
        wra_provider_stats_t pst{};
        weread_provider_get_stats(ctx->inner_ctx, &pst);
        if (!busy && ctx->client != nullptr && pst.inflight_jobs == 0u &&
            !Board::GetInstance().IsWifiConfigMode() && wr_client_is_logged_in(ctx->client)) {
            wr_session_t seed_sess{};
            wr_client_get_session(ctx->client, &seed_sess);
            (void)SubmitOnlineTask(ctx, OnlineTaskKind::kShelfSync, true, &seed_sess);
        }
        return err;
    }

    return ctx->inner_prov->on_action(ctx->inner_ctx, action_id);
}

bool Esp32WraOnBack(void *raw_ctx) {
    auto *ctx = static_cast<Esp32WeReadProviderCtx *>(raw_ctx);
    if (ctx == nullptr) {
        return false;
    }
    bool was_qr = false;
    {
        std::lock_guard<std::mutex> guard(ctx->mu);
        was_qr = ctx->qr_modal_active;
    }
    if (was_qr) {
        CancelAndDrainOnlineJobs(ctx);
        if (ctx->host.request_redraw != nullptr) {
            ctx->host.request_redraw(ctx->host.host_ctx);
        }
        return true;
    }
    return ctx->inner_prov->on_back ? ctx->inner_prov->on_back(ctx->inner_ctx) : false;
}

void Esp32WraOnPoll(void *raw_ctx) {
    auto *ctx = static_cast<Esp32WeReadProviderCtx *>(raw_ctx);
    if (ctx == nullptr) {
        return;
    }

    uint8_t *png_to_decode = nullptr;
    size_t png_len = 0u;
    bool text_changed = false;
    bool do_reattach = false;
    bool do_refresh = false;
    bool apply_session = false;
    bool new_logged_in = false;
    wr_session_t new_session{};
    {
        std::lock_guard<std::mutex> guard(ctx->mu);
        if (ctx->suspended || ctx->shutting_down) {
            return;
        }
        if (ctx->qr_text_dirty) {
            std::memcpy(ctx->qr_body_ui, ctx->qr_body_pending, sizeof(ctx->qr_body_ui));
            ctx->qr_text_dirty = false;
            text_changed       = true;
        }
        if (ctx->qr_raw_dirty && ctx->qr_raw_png != nullptr && ctx->qr_raw_len > 0u) {
            png_to_decode     = ctx->qr_raw_png;
            png_len           = ctx->qr_raw_len;
            ctx->qr_raw_png   = nullptr;
            ctx->qr_raw_len   = 0u;
            ctx->qr_raw_dirty = false;
        }
        if (!ctx->worker_busy) {
            do_reattach                = ctx->need_inner_reattach;
            do_refresh                 = ctx->need_inner_refresh;
            apply_session              = ctx->pending_session_dirty;
            new_logged_in              = ctx->pending_logged_in;
            new_session                = ctx->pending_session;
            ctx->need_inner_reattach   = false;
            ctx->need_inner_refresh    = false;
            ctx->pending_session_dirty = false;
        }
    }

    if (png_to_decode != nullptr) {
        FreeQrBitmap(ctx->host, ctx->qr_bmp);
        if (ctx->host.pal != nullptr && ctx->host.pal->image_decoder.decode != nullptr) {
            ikb_image_info_t info{};
            info.pixel_fmt = static_cast<uint8_t>(IKB_PIX_PNG);
            info.codec     = static_cast<uint8_t>(IKB_CODEC_RAW);
            info.data_size = static_cast<uint32_t>(png_len);
            (void)ctx->host.pal->image_decoder.decode(ctx->host.pal->image_decoder.ctx,
                                                      &info, png_to_decode, png_len,
                                                      kQrMaxDimPx, kQrMaxDimPx, &ctx->qr_bmp);
        }
        heap_caps_free(png_to_decode);
    }

    if (do_reattach && ctx->client != nullptr) {
        /* Drain any inner weread_provider background job before mutating ctx->client. */
        if (ctx->host.pal != nullptr && ctx->host.pal->task.wait_idle != nullptr) {
            ctx->host.pal->task.wait_idle(ctx->host.pal->task.ctx);
        }
        FreeQrBitmap(ctx->host, ctx->qr_bmp);
        if (apply_session && !new_logged_in) {
            /* Server kicked / revoked session: route through WRA_ACT_LOGOUT so
             * weread_provider deletes .vid markers, clears NVS, detaches docs,
             * clears shelf, and enters AUTH_MODAL without zombie offline re-login. */
            do_refresh = false;
            if (ctx->inner_prov->on_action != nullptr) {
                (void)ctx->inner_prov->on_action(ctx->inner_ctx, WRA_ACT_LOGOUT);
            }
        } else {
            if (apply_session && new_logged_in) {
                (void)wr_client_set_session(ctx->client, &new_session);
            }
            (void)weread_provider_attach_client(ctx->inner_ctx, ctx->client, false);
        }
    }
    if (do_refresh && ctx->inner_prov->on_action != nullptr) {
        (void)ctx->inner_prov->on_action(ctx->inner_ctx, WRA_ACT_REFRESH);
    }
    if (ctx->inner_prov->on_poll != nullptr) {
        ctx->inner_prov->on_poll(ctx->inner_ctx);
    }
    if ((text_changed || png_to_decode != nullptr || do_reattach || do_refresh) &&
        ctx->host.request_redraw != nullptr) {
        ctx->host.request_redraw(ctx->host.host_ctx);
    }
}

const ibr_provider_t kEsp32WeReadProvider = {
    "weread",
    "微信读书",
    IBR_PROVIDER_API_V1,
    Esp32WraInit,
    Esp32WraSuspend,
    Esp32WraResume,
    Esp32WraShutdown,
    Esp32WraDescribeView,
    Esp32WraOnSelectItem,
    Esp32WraOnAction,
    Esp32WraOnBack,
    Esp32WraOnPoll,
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

#if !CONFIG_DISPLAY_BACKEND_SSD1677
    uint8_t               *l8_buf = nullptr;
    size_t                 l8_buf_bytes = 0u;
    lv_image_dsc_t         l8_dsc{};
#endif

    uint32_t               present_seq = 0u;
    uint32_t               last_perf_ch = UINT32_MAX;
    uint32_t               last_perf_page = UINT32_MAX;
    uint64_t               last_perf_doc_gen = 0ull;

    std::atomic<bool>      wake_queued{false};
    bool                   suspended = false;
    bool                   pending_fs_reattach = false;
    uint8_t                reattach_mounted_retries = 0u;

    Esp32HttpTransport     http_transport;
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

bool EnsureFsAttached(WeReadScreenRuntime *rt) {
    if (rt == nullptr || !rt->pending_fs_reattach) {
        return true;
    }
    if (SdAccessIsQuiescing() || SdAccessStatus().code != StorageErrorCode::None) {
        return false;
    }
    const ikb_err_t err = (rt->pal.fs.reattach_all != nullptr)
                        ? rt->pal.fs.reattach_all(rt->pal.fs.ctx)
                        : IKB_OK;
    if (err != IKB_OK) {
        if (++rt->reattach_mounted_retries < 5u) {
            return false;
        }
        ESP_LOGW(kTag, "deferred standby fs reattach exhausted retries (err=%d)",
                 static_cast<int>(err));
    }
    rt->pending_fs_reattach      = false;
    rt->reattach_mounted_retries = 0u;
    ibr_pal_font_esp32_resume_sd(rt->font_pal);
    if (rt->shell != nullptr) {
        (void)ibr_shell_force_present(rt->shell);
        LogReaderPerfIfNeeded(rt);
    }
    ESP_LOGI(kTag, "deferred standby fs reattach complete: open_handles=%u",
             static_cast<unsigned>(ibr_pal_fs_esp32_open_handle_count(rt->fs_pal)));
    return true;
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
    out_caps->has_touch      = true;
    out_caps->has_frontlight = (BOARD_HAS_FRONTLIGHT != 0);
#if CONFIG_DISPLAY_BACKEND_SSD1677
    out_caps->gray_levels    = 2u;
    out_caps->native_fmt     = IKB_PIX_I1;
#else
    out_caps->gray_levels    = 16u;
    out_caps->native_fmt     = IKB_PIX_I4;
#endif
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

#if CONFIG_DISPLAY_BACKEND_SSD1677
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
#else
    if (wave == IBR_WAVE_FAST_MONO) {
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
#endif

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
                if (!EnsureFsAttached(g_rt)) {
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
    if (!EnsureFsAttached(g_rt)) {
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
    if (!EnsureFsAttached(g_rt)) {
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
            ibr_pal_font_esp32_suspend_sd(g_rt->font_pal);
            g_rt->suspended                = true;
            g_rt->pending_fs_reattach      = false;
            g_rt->reattach_mounted_retries = 0u;
            ESP_LOGI(kTag, "standby suspend complete: open_handles=%u sd_idle=%d",
                     static_cast<unsigned>(ibr_pal_fs_esp32_open_handle_count(g_rt->fs_pal)),
                     SdAccessIsIdle() ? 1 : 0);
        }
    } else if (event == UiPagePowerEvent::ResumeViews) {
        if (g_rt->suspended) {
            g_rt->http_transport.SetCancelled(false);
            ibr_pal_font_esp32_resume_sd(g_rt->font_pal);
            g_rt->suspended                = false;
            g_rt->reattach_mounted_retries = 0u;
            const ikb_err_t resume_err = ibr_shell_resume(g_rt->shell);
            if (resume_err != IKB_OK) {
                g_rt->pending_fs_reattach = true;
                ESP_LOGW(kTag, "standby resume deferred fs reattach (err=%d, sd=%d)",
                         static_cast<int>(resume_err),
                         static_cast<int>(SdAccessStatus().code));
            } else {
                g_rt->pending_fs_reattach = false;
                LogReaderPerfIfNeeded(g_rt);
                ESP_LOGI(kTag, "standby resume complete: open_handles=%u",
                         static_cast<unsigned>(ibr_pal_fs_esp32_open_handle_count(g_rt->fs_pal)));
            }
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
    if (g_active_transport == &rt->http_transport) {
        g_active_transport = nullptr;
    }
    rt->http_transport.Destroy();

    ibr_pal_font_esp32_destroy(rt->font_pal);
    ibr_pal_image_esp32_destroy(rt->img_pal);
    ibr_pal_task_esp32_destroy(rt->task_pal);
    ibr_pal_fs_esp32_destroy(rt->fs_pal);

    heap_caps_free(rt->i1_buf);
#if !CONFIG_DISPLAY_BACKEND_SSD1677
    heap_caps_free(rt->l8_buf);
#endif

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

    rt->i1_stride = static_cast<uint16_t>((disp_w + 7u) >> 3);
#if CONFIG_DISPLAY_BACKEND_SSD1677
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
#else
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
#endif

    const bool buf_ok = (rt->i1_buf != nullptr)
#if !CONFIG_DISPLAY_BACKEND_SSD1677
                        && (rt->l8_buf != nullptr)
#endif
        ;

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

    ibr_shell_cfg_t sh_cfg{};
    ibr_shell_cfg_default(&sh_cfg);
    sh_cfg.pal                   = &rt->pal;
    sh_cfg.books_dir             = kBooksRootDir;
    sh_cfg.cache_dir             = SD_PATH_WEREAD;
    sh_cfg.default_font_size_px  = static_cast<uint16_t>(
        std::clamp<int>(BOARD_READER_FONT_SIZE, IBR_SHELL_MIN_FONT_PX, IBR_SHELL_MAX_FONT_PX));
    sh_cfg.full_refresh_interval = BOARD_DISPLAY_PARTIALS_PER_FULL;
    sh_cfg.enable_prerender      = true;

    if (ibr_shell_create(&rt->shell, &sh_cfg) != IKB_OK ||
        ibr_shell_add_provider(rt->shell, &kEsp32WeReadProvider, &rt->wra_prov_ctx) != IKB_OK ||
        ibr_shell_add_provider(rt->shell, ibr_local_provider_get(), &rt->local_prov_ctx) != IKB_OK) {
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
            if (!EnsureFsAttached(g_rt)) {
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
