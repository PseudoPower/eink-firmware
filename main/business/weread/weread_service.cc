#include "weread_service.h"
#include <algorithm>
#include <cstring>
#include <charconv>
#include <dirent.h>
#include <mutex>
#include <new>
#include <type_traits>
#include <utility>
#include <unistd.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <lwip/sockets.h>
#include <psa/crypto.h>
#include <wr_hal_esp32.h>
#include <weread/weread_reader.h>
#include "boards/common/board/board.h"
#include "boards/common/storage/sd_access.h"
#include "infra/diagnostics/firmware_memory.h"
#include "infra/image/image_decode.h"
#include "infra/storage/sd_file_commit.h"
#include "infra/storage/sd_paths.h"
#include "sysmgmt/power/policy/power_policy.h"
#include "sysmgmt/tasks/task_executor.h"

namespace WeRead {
namespace {
constexpr char kTag[] = "WeRead";
using File = std::unique_ptr<FILE, decltype(&std::fclose)>;
using Client = std::unique_ptr<wr_client_t, decltype(&wr_client_destroy)>;
using Port = std::unique_ptr<wr_hal_esp32_t, decltype(&wr_hal_esp32_destroy)>;

std::string Key(const std::string& input) {
    uint8_t hash[32];
    size_t length = 0;
    if (input.empty() || psa_crypto_init() != PSA_SUCCESS ||
        psa_hash_compute(PSA_ALG_SHA_256, reinterpret_cast<const uint8_t*>(input.data()), input.size(),
                         hash, sizeof(hash), &length) != PSA_SUCCESS || length != sizeof(hash)) return {};
    constexpr char hex[] = "0123456789abcdef";
    std::string key;
    for (size_t i = 0; i < 16; ++i) {
        key += hex[hash[i] >> 4];
        key += hex[hash[i] & 15];
    }
    return key;
}

std::string BookKey(const Book& book) {
    return Key(book.id + "|" + std::to_string(book.version));
}

const char* Explain(wr_err_t rc) {
    switch (rc) {
        case WR_ERR_AUTH_EXPIRED:
        case WR_ERR_NOT_LOGGED_IN: return "登录已失效，请重新扫码";
        case WR_ERR_CAPTCHA_REQUIRED: return "账号需要验证，请先打开手机微信读书";
        case WR_ERR_NEED_PAY: return "此章节需购买或开通阅读权限";
        case WR_ERR_BOOK_VERSION: return "版本已更新，请刷新书架和目录";
        case WR_ERR_BOOK_SOLDOUT: return "此书已下架";
        case WR_ERR_ARCHIVE: return "未能读取本章文字，请尝试其他章节";
        case WR_ERR_NOMEM: return "可用内存不足，请稍后重试";
        case WR_ERR_STORAGE: return "保存失败，请检查设备存储空间";
        case WR_ERR_JSON: return "服务器返回的数据不完整";
        case WR_ERR_HTTP: return "连接失败，请检查 Wi-Fi 和系统时间";
        case WR_ERR_ABORTED: return "操作已取消";
        default: return "服务暂时不可用，请稍后重试";
    }
}

void* Allocate(void*, size_t bytes) {
    return FirmwareAllocatePsram(bytes);
}

void* Resize(void*, void* old, size_t bytes) {
    if (!old) return FirmwareAllocatePsram(bytes);
    if (!FirmwarePsramCanAllocate(bytes)) return nullptr;
    return heap_caps_realloc(old, bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

struct Job {
    Request request;
    std::atomic<bool> stop{false};
    std::mutex mutex;
    int socket = -1;
    std::shared_ptr<const Result> pending;
    std::shared_ptr<Result> failure = std::make_shared<Result>();
    std::string name, account;
    unsigned mount = 0;
    Position position;

    static bool Cancelled(void* ctx) { return static_cast<Job*>(ctx)->stop.load(); }
    static void SocketChanged(void* ctx, int fd) {
        auto& self = *static_cast<Job*>(ctx);
        std::lock_guard<std::mutex> lock(self.mutex);
        self.socket = fd;
    }

    void Interrupt() {
        // The HAL unregisters under the same lock before the owner closes the socket.
        std::lock_guard<std::mutex> lock(mutex);
        if (socket >= 0) shutdown(socket, SHUT_RDWR);
    }

    void Publish(std::shared_ptr<const Result> result) {
        std::lock_guard<std::mutex> lock(mutex);
        if (!stop.load()) pending = std::move(result);
    }

    std::shared_ptr<Result> Status(const char* message, bool done = true) const {
        auto result = std::make_shared<Result>();
        result->signed_in = !account.empty();
        result->account = account;
        result->name = name;
        result->message = message;
        result->position = position;
        result->done = done;
        return result;
    }

    bool Connected() {
        auto& board = Board::GetInstance();
        if (board.IsWifiConfigMode()) return false;
        for (int i = 0; i < 6 && !stop.load(); ++i) {
            if (board.IsNetworkReady() || board.EnsureNetworkReady(1000)) return !stop.load();
            vTaskDelay(pdMS_TO_TICKS(100));
        }
        return false;
    }

    bool MediaReady() const {
        return !stop.load() && !SdAccessIsQuiescing() && mount == SdAccessMountGeneration();
    }

    std::string Folder() const { return std::string(SD_PATH_WEREAD) + "/" + account; }

    bool EnsureFolder() const {
        return !account.empty() && MediaReady() && SdEnsureDirectory(SD_PATH_SYSTEM) == 1 &&
               SdEnsureDir(SD_PATH_WEREAD) && SdEnsureDir(Folder().c_str());
    }

    template <class Rows>
    bool Load(const std::string& path, Rows& rows) const {
        SdAccessTransaction access;
        if (!access || !MediaReady() || path.empty()) return false;
        for (const auto& candidate : {path, path + ".bak"}) {
            File file(std::fopen(candidate.c_str(), "rb"), std::fclose);
            if (file && ReadSnapshot(file.get(), rows)) return MediaReady();
        }
        return false;
    }

    template <class Rows>
    bool Store(const std::string& path, const Rows& rows) const {
        SdAccessTransaction access;
        if (!access || path.empty() || !EnsureFolder()) return false;
        const std::string tmp = path + ".tmp";
        File file(std::fopen(tmp.c_str(), "wb"), std::fclose);
        if (!file) return false;
        bool ok = WriteSnapshot(file.get(), rows) && !std::fflush(file.get()) && !fsync(fileno(file.get()));
        if (std::fclose(file.release())) ok = false;
        if (ok && MediaReady() && SdCommitFile(tmp, path, true, path + ".bak") == SdCommitResult::Ok) return true;
        unlink(tmp.c_str());
        return false;
    }

    bool Login(wr_client_t* client) {
        if (!Connected()) {
            Publish(Status("请先在设置中连接 Wi-Fi"));
            return false;
        }
        wr_qr_session_t qr{};
        struct ClearQr {
            wr_client_t* client;
            wr_qr_session_t* qr;
            ~ClearQr() { wr_qr_session_free(client, qr); }
        } cleanup{client, &qr};
        auto rc = wr_auth_start_qr(client, &qr);
        if (rc != WR_OK || stop.load()) {
            Publish(Status(Explain(rc)));
            return false;
        }
        auto image = std::make_shared<RasterImage>();
        if (!DecodeImageToL8(qr.qr_image, qr.qr_image_len, 480, 480, *image, Cancelled, this) || image->empty()) {
            Publish(Status("二维码加载失败，请重试"));
            return false;
        }
        auto show = [&](const char* text) {
            auto result = Status(text, false);
            result->qr = image;
            Publish(result);
        };
        show("用手机微信扫码登录");
        const int64_t deadline = esp_timer_get_time() + 180000000;
        bool scanned = false;
        while (!stop.load() && esp_timer_get_time() < deadline) {
            wr_qr_status_t status{};
            char code[512] = {};
            rc = wr_auth_poll_qr(client, &qr, &status, code, sizeof(code));
            if (stop.load()) return false;
            if (rc != WR_OK) break;
            if (status == WR_QR_CONFIRMED && *code) {
                rc = wr_auth_login(client, code);
                if (rc == WR_OK) return true;
                break;
            }
            if (status == WR_QR_SCANNED && !scanned) {
                scanned = true;
                show("已扫码，请在手机上确认");
            } else if (status != WR_QR_WAITING && status != WR_QR_SCANNED) {
                Publish(Status(status == WR_QR_CANCELED ? "已取消登录" : "二维码失效，请刷新"));
                return false;
            }
            vTaskDelay(pdMS_TO_TICKS(350));
        }
        Publish(Status(rc == WR_OK ? "二维码已过期" : Explain(rc)));
        return false;
    }

    template <class Rows>
    void Sync(wr_client_t* client, const std::string& path) {
        constexpr bool shelf = std::is_same_v<Rows, Shelf>;
        auto result = Status("", false);
        if constexpr (!shelf) result->stored_uids = StoredChapters();
        auto cached = std::make_shared<Rows>();
        const bool found = Load(path, *cached);
        if (found) {
            if constexpr (shelf) result->shelf = cached;
            else result->catalog = cached;
            result->message = "本地缓存 · 正在同步";
            Publish(result);
        }
        if (stop.load()) return;
        auto final = std::make_shared<Result>(*result);
        final->done = true;
        if (!Connected()) {
            final->message = found ? "离线 · 本地缓存" : "没有缓存，请连接 Wi-Fi 后刷新";
            Publish(final);
            return;
        }
        auto rows = std::make_shared<Rows>();
        wr_err_t rc;
        if constexpr (shelf) rc = FetchShelf(client, stop, *rows);
        else rc = FetchCatalog(client, stop, request.book, *rows);
        if (stop.load()) return;
        if (rc == WR_OK) {
            if constexpr (shelf) final->shelf = rows;
            else final->catalog = rows;
            final->message = Store(path, *rows) ? "已同步 · 已缓存" : "已同步 · 未能写入 SD 卡";
        } else if (!wr_client_is_logged_in(client) || rc == WR_ERR_AUTH_EXPIRED) {
            // A failed retry can leave the old access token in KV. Do not
            // reload that token when the user explicitly asks to scan again.
            if (rc == WR_ERR_AUTH_EXPIRED && wr_client_is_logged_in(client)) wr_client_logout_local(client);
            account.clear();
            name.clear();
            Publish(Status(Explain(rc)));
            return;
        } else {
            final->message = Explain(rc);
            if (found) final->message += " · 本地缓存";
        }
        Publish(final);
    }

    // Scan directory entries once per catalog, not a separate stat per row.
    // Validate actual length, CRC and UTF-8 lazily when opening the chapter.
    std::vector<int> StoredChapters() {
        std::vector<int> ids;
        SdAccessTransaction access;
        if (!access || !MediaReady()) return ids;
        const std::string prefix = "ch-" + BookKey(request.book) + "-";
        std::unique_ptr<DIR, decltype(&closedir)> dir(opendir(Folder().c_str()), closedir);
        if (!dir) return ids;
        while (MediaReady() && ids.size() < 16384) {
            auto* de = readdir(dir.get());
            if (!de) break;
            if (std::strncmp(de->d_name, prefix.c_str(), prefix.size())) continue;
            const char* first = de->d_name + prefix.size();
            const char* end = first + std::strlen(first);
            int uid = 0;
            auto parsed = std::from_chars(first, end, uid);
            if (parsed.ec == std::errc{} && uid >= 0 &&
                (!std::strcmp(parsed.ptr, ".wrt") || !std::strcmp(parsed.ptr, ".wrt.bak"))) ids.push_back(uid);
        }
        std::sort(ids.begin(), ids.end());
        return ids;
    }

    void Read(wr_client_t* client, const std::string& key) {
        if (request.uid < 0 || request.book.format == WR_FORMAT_PDF) {
            Publish(Status("暂不支持该章节格式"));
            return;
        }
        const auto path = Folder() + "/ch-" + key + "-" + std::to_string(request.uid) + ".wrt";
        auto chapter = std::make_shared<ChapterText>();
        const bool local = Load(path, *chapter);
        bool stored = local;
        if (!local) {
            if (stop.load()) return;
            if (!Connected()) {
                Publish(Status("本章未缓存，请联网后再试"));
                return;
            }
            auto rc = FetchText(client, stop, request.book, request.uid, *chapter);
            if (stop.load()) return;
            if (rc != WR_OK) {
                ESP_LOGW(kTag, "chapter result=%d", int(rc));
                if (rc == WR_ERR_AUTH_EXPIRED || rc == WR_ERR_NOT_LOGGED_IN) {
                    wr_client_logout_local(client);
                    account.clear();
                    name.clear();
                }
                Publish(Status(Explain(rc)));
                return;
            }
            stored = Store(path, *chapter);
        }
        auto result = Status(local ? "本地缓存" : stored ? "已缓存" : "未缓存");
        result->stored = stored;
        result->chapter = chapter;
        ESP_LOGI(kTag, "chapter source=%s", local ? "sd" : "online");
        Publish(result);
    }

    static bool Collect(const uint8_t* p, size_t n, void* ctx) noexcept {
        auto& data = *static_cast<std::vector<uint8_t>*>(ctx);
        if (n > 384 * 1024 - data.size()) return false;
        try {
            data.insert(data.end(), p, p + n);
            return true;
        } catch (const std::bad_alloc&) {
            return false;
        }
    }

    void Covers(wr_client_t* client) {
        auto result = Status("");
        if (!request.shelf) { Publish(result); return; }
        const auto& books = *request.shelf;
        const size_t end = std::min(books.size(), request.first + request.count);
        for (size_t i = request.first; i < end && MediaReady(); ++i) {
            const Book& book = books[i];
            if (book.cover_key.empty()) continue;
            std::vector<uint8_t> data;
            {
                // The library owns a temporary file during each individual cover transfer.
                SdAccessTransaction access;
                if (!access || !EnsureFolder() || wr_client_set_cache_dir(client, SD_PATH_WEREAD) != WR_OK) break;
                if (!book.cover_url.empty() && Board::GetInstance().IsNetworkReady()) {
                    wr_book_t input{};
                    std::snprintf(input.book_id, sizeof(input.book_id), "%s", book.id.c_str());
                    std::snprintf(input.cover, sizeof(input.cover), "%s", book.cover_url.c_str());
                    input.version = book.version;
                    char key[WR_IMAGE_KEY_LEN];
                    if (wr_book_cover(client, &input, key) != WR_OK) continue;
                }
                if (wr_image_read(client, book.cover_key.c_str(), Collect, &data) != WR_OK) continue;
            }
            Picture picture{i, {}};
            if (!data.empty() && DecodeImageToL8(data.data(), data.size(), 110, 144, picture.image, Cancelled, this) &&
                !picture.image.empty()) result->covers.emplace_back(std::move(picture));
        }
        Publish(result);
    }

    void Run() {
        mount = SdAccessMountGeneration();
        wr_hal_esp32_cfg_t cfg{};
        cfg.nvs_namespace = "weread";
        cfg.use_psram = true;
        cfg.request_ctx = this;
        cfg.cancelled = Cancelled;
        cfg.socket_changed = SocketChanged;
        Port port(wr_hal_esp32_create(&cfg), wr_hal_esp32_destroy);
        if (!port) throw std::bad_alloc();
        wr_hal_t hal{};
        wr_hal_esp32_fill(port.get(), &hal);
        hal.malloc_fn = Allocate;
        hal.realloc_fn = Resize;
        wr_config_t config{};
        config.timeout_ms = request.action == Action::Covers ? 6000 : 15000;
        Client client(wr_client_create(&hal, &config), wr_client_destroy);
        if (!client) throw std::bad_alloc();
        if (request.action == Action::Logout) {
            wr_client_logout_local(client.get());
            char buf[WR_MAX_TOKEN_LEN] = {};
            bool failed = false;
            for (const char* key : {"vid", "access_token", "refresh_token", "user_name"}) {
                if (hal.kv_get(hal.ctx, key, buf, sizeof(buf)) && *buf) failed = true;
            }
            Publish(Status(failed ? "清除会话失败，请重新进入后重试" : "已退出登录，SD 卡缓存保留"));
            return;
        }
        PowerNeedHold network(PowerNeed::ForegroundNetwork);
        FirmwareMemoryDemand demand(512 * 1024);
        if (!wr_client_is_logged_in(client.get())) {
            if (request.action != Action::Login) {
                Publish(Status("首次登录请使用微信扫码"));
                return;
            }
            // Do not associate a session with a device ID we cannot recover on reboot.
            const char* id = wr_client_device_id(client.get());
            char stored[WR_MAX_DEVICE_ID_LEN] = {};
            if (!*id || !hal.kv_get(hal.ctx, "device_id", stored, sizeof(stored)) || std::strcmp(id, stored)) {
                Publish(Status("无法保存设备标识，请检查 NVS"));
                return;
            }
            if (!Login(client.get()) || stop.load()) return;
        }
        wr_session_t session{};
        wr_client_get_session(client.get(), &session);
        account = Key(session.vid);
        name = session.user_name;
        if (account.empty() || (!request.account.empty() && account != request.account)) {
            account.clear();
            Publish(Status("账号已变化，请重新进入"));
            return;
        }
        failure->account = account;
        failure->signed_in = true;
        failure->name = name;
        if (request.action == Action::Covers) {
            Covers(client.get());
        } else if (request.action == Action::Catalog || request.action == Action::Read) {
            const auto key = BookKey(request.book);
            if (key.empty()) {
                Publish(Status("无法读取书籍标识"));
                return;
            }
            if (request.action == Action::Read) {
                Read(client.get(), key);
            } else {
                Load(Folder() + "/pos-" + key + ".wrp", position);
                Sync<Catalog>(client.get(), Folder() + "/toc-" + key + ".jsonl");
            }
        } else {
            if (request.action == Action::Login) Publish(Status("登录成功，正在同步书架", false));
            Sync<Shelf>(client.get(), Folder() + "/shelf.jsonl");
        }
    }
};

std::shared_ptr<Job> current;
}  // namespace

SaveTicket SavePosition(const std::string& account, const Book& book, Position position) try {
    if (account.size() != 32 || account.find_first_not_of("0123456789abcdef") != std::string::npos ||
        book.id.empty() || position.uid < 0) return {};
    auto ticket = std::make_shared<std::atomic<SaveState>>(SaveState::Pending);
    const auto mount = SdAccessMountGeneration();
    // Never attach this write to current. Back or a new chapter cancels only the read.
    if (!TaskExecutor::Schedule([ticket, account, book, mount, position] {
        bool ok = false;
        try {
            Job job;
            job.mount = mount;
            job.account = account;
            const auto key = BookKey(book);
            ok = !key.empty() && job.Store(job.Folder() + "/pos-" + key + ".wrp", position);
        } catch (const std::bad_alloc&) {}
        ticket->store(ok ? SaveState::Saved : SaveState::Failed);
        if (!ok) ESP_LOGW(kTag, "position save failed");
    }, TaskDomain::WeRead)) return {};
    return ticket;
} catch (const std::bad_alloc&) {
    return {};
}

void Cancel() {
    auto job = std::move(current);
    if (!job) return;
    job->stop = true;
    try {
        if (!TaskExecutor::Schedule([job] { job->Interrupt(); }, TaskDomain::Cleanup)) job->Interrupt();
    } catch (const std::bad_alloc&) {
        job->Interrupt();
    }
}

bool Start(Request request) try {
    Cancel();
    auto job = std::make_shared<Job>();
    job->request = std::move(request);
    job->failure->done = true;
    job->failure->message = Explain(WR_ERR_NOMEM);
    if (!TaskExecutor::Schedule([job] {
        // An accepted logout is a local write. Leaving the page only detaches its result.
        if (job->stop.load() && job->request.action != Action::Logout) return;
        try {
            job->Run();
        } catch (const std::bad_alloc&) {
            job->Publish(job->failure);
        }
        ESP_LOGI(kTag, "request=%d cancelled=%d stack_free=%u heap_internal=%u largest_psram=%u",
                 int(job->request.action), int(job->stop.load()), unsigned(uxTaskGetStackHighWaterMark(nullptr)),
                 unsigned(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
                 unsigned(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)));
    }, TaskDomain::WeRead)) return false;
    current = std::move(job);
    return true;
} catch (const std::bad_alloc&) {
    return false;
}

std::shared_ptr<const Result> Take() {
    auto job = current;
    if (!job) return {};
    std::lock_guard<std::mutex> lock(job->mutex);
    auto result = std::move(job->pending);
    if (result && result->done) current.reset();
    return result;
}
}  // namespace WeRead
