#include "weread_service.h"
#include <algorithm>
#include <cstring>
#include <cerrno>
#include <ctime>
#include <esp_vfs_fat.h>
#include <dirent.h>
#include <deque>
#include <mutex>
#include <new>
#include <optional>
#include <sys/stat.h>
#include <type_traits>
#include <utility>
#include <unistd.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <lwip/sockets.h>
#include <psa/crypto.h>
#include <wr_hal_esp32.h>
#include <weread/weread_epub.h>
#include <weread/weread_offline.h>
#include <weread/weread_reader.h>
#include <weread/weread_store.h>
#include "boards/common/board/board.h"
#include "boards/common/storage/sd_access.h"
#include "business/reader/book_library.h"
#include "infra/diagnostics/firmware_memory.h"
#include "infra/image/image_decode.h"
#include "infra/storage/sd_file_commit.h"
#include "infra/storage/sd_paths.h"
#include "infra/storage/settings.h"
#include "sysmgmt/power/policy/power_policy.h"
#include "sysmgmt/tasks/task_executor.h"

namespace WeRead {
namespace {
constexpr char kTag[] = "WeRead";
constexpr char kPerfTag[] = "WeReadPerf";
constexpr size_t kMaxChapterImageBytes = 512 * 1024;
constexpr size_t kMaxChapterImagePixels = 2 * 1024 * 1024;
constexpr size_t kMaxDecodedChapterImages = 32;
constexpr size_t kMaxCoverThumbBytes = 24 * 1024;
using File = std::unique_ptr<FILE, decltype(&std::fclose)>;
using Client = std::unique_ptr<wr_client_t, decltype(&wr_client_destroy)>;
using Port = std::unique_ptr<wr_hal_esp32_t, decltype(&wr_hal_esp32_destroy)>;

std::mutex upload_sock_mutex;
int upload_socket = -1;
std::mutex upload_notice_mutex;
std::deque<UploadNotice> upload_notices;
std::mutex position_mutex;  // never held across a network call
std::atomic<unsigned> upload_epoch{0};
std::atomic<bool> draining{false}, scan_needed{true};
std::mutex check_notice_mutex;
CloudCheckNotice pending_check_notice;
bool has_check_notice = false;
std::mutex migrate_mutex;
unsigned migrated_mount = 0;
std::mutex v2_migrate_mutex;
unsigned v2_migrated_mount = 0;
std::string v2_migrated_account;
std::atomic<void (*)()> wake_callback{nullptr};

struct CachedToc {
    std::string account;
    std::string book_key;
    unsigned mount = 0;
    std::shared_ptr<const Catalog> catalog;
};
std::mutex toc_cache_mutex;
std::deque<CachedToc> toc_cache;
constexpr size_t kMaxCachedTocs = 2;

void EnsureTocCacheReclaimer() {
    static FirmwareCacheReclaimer reclaimer([](void*) {
        std::unique_lock<std::mutex> lock(toc_cache_mutex, std::try_to_lock);
        if (lock.owns_lock()) toc_cache.clear();
    }, nullptr);
    (void)reclaimer;
}

std::shared_ptr<const Catalog> LookupTocCache(const std::string& account, const std::string& key, unsigned mount) {
    if (account.empty() || key.empty() || !mount) return {};
    std::lock_guard<std::mutex> lock(toc_cache_mutex);
    for (auto it = toc_cache.begin(); it != toc_cache.end(); ++it) {
        if (it->account == account && it->book_key == key && it->mount == mount) {
            auto entry = std::move(*it);
            toc_cache.erase(it);
            auto result = entry.catalog;
            toc_cache.push_front(std::move(entry));
            return result;
        }
    }
    return {};
}

void StoreTocCache(const std::string& account, const std::string& key, unsigned mount,
                   std::shared_ptr<const Catalog> catalog) {
    if (account.empty() || key.empty() || !mount || !catalog || catalog->empty()) return;
    EnsureTocCacheReclaimer();
    std::lock_guard<std::mutex> lock(toc_cache_mutex);
    for (auto it = toc_cache.begin(); it != toc_cache.end();) {
        if (it->mount != mount || (it->account == account && it->book_key == key)) it = toc_cache.erase(it);
        else ++it;
    }
    toc_cache.push_front({account, key, mount, std::move(catalog)});
    while (toc_cache.size() > kMaxCachedTocs) toc_cache.pop_back();
}

void ClearTocCache() {
    std::lock_guard<std::mutex> lock(toc_cache_mutex);
    toc_cache.clear();
}

void EnsureLegacyMigrated(unsigned mount) {
#if !CONFIG_METALIO_LINKUI
    if (!mount || SdAccessIsQuiescing()) return;
    std::lock_guard<std::mutex> lock(migrate_mutex);
    if (migrated_mount == mount) return;
    SdAccessTransaction access;
    if (!access || SdAccessIsQuiescing() || mount != SdAccessMountGeneration()) return;
    bool all_ok = true;
    bool attempted = false;
    for (const char* legacy : {SD_PATH_WEREAD_LEGACY, SD_APP_ROOT "/weread"}) {
        struct stat st{};
        if (stat(legacy, &st) != 0 || !S_ISDIR(st.st_mode)) continue;
        attempted = true;
        if (!MigrateWeReadDirectory(legacy, SD_PATH_WEREAD)) all_ok = false;
    }
    if (attempted) ESP_LOGI(kTag, "legacy weread dir migration ok=%d", int(all_ok));
    if (all_ok) migrated_mount = mount;
#else
    (void)mount;
#endif
}

std::string LocalTimeZoneOffset() {
    const time_t now = std::time(nullptr);
    if (now < 1700000000) return "+08:00";
    struct tm local_tm{}, utc_tm{};
    if (!localtime_r(&now, &local_tm) || !gmtime_r(&now, &utc_tm)) return "+08:00";
    utc_tm.tm_isdst = -1;
    const time_t local_as_utc = std::mktime(&local_tm);
    const time_t utc_as_local = std::mktime(&utc_tm);
    if (local_as_utc == time_t(-1) || utc_as_local == time_t(-1)) return "+08:00";
    int diff_min = static_cast<int>((local_as_utc - utc_as_local) / 60);
    if (diff_min < -12 * 60 || diff_min > 14 * 60) return "+08:00";
    const char sign = diff_min >= 0 ? '+' : '-';
    if (diff_min < 0) diff_min = -diff_min;
    char buf[8];
    std::snprintf(buf, sizeof(buf), "%c%02d:%02d", sign, diff_min / 60, diff_min % 60);
    return buf;
}

bool ValidHexKey(const std::string& key) {
    return key.size() == WR_IMAGE_KEY_LEN - 1 &&
           key.find_first_not_of("0123456789abcdef") == std::string::npos;
}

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

std::string BookDirName(const std::string& id) {
    char buf[72] = {};
    return wr_store_book_dir_name(id.c_str(), buf, sizeof(buf)) ? std::string(buf) : std::string{};
}

std::string BookTag(const Book& book) {
    const auto dir = BookDirName(book.id);
    return dir.empty() ? std::string{} : (dir + "-v" + std::to_string(book.version));
}

std::string SafeFileName(const std::string& title, const std::string& fallback_id) {
    std::string out;
    out.reserve(std::min<size_t>(title.size(), 96));
    for (unsigned char c : title) {
        if (out.size() >= 84) break;
        if (c < 0x20 || c == '/' || c == '\\' || c == ':' || c == '*' ||
            c == '?' || c == '"' || c == '<' || c == '>' || c == '|') {
            if (!out.empty() && out.back() != '_') out.push_back('_');
            continue;
        }
        out.push_back(static_cast<char>(c));
    }
    while (!out.empty() && (out.back() == ' ' || out.back() == '.' || out.back() == '_')) out.pop_back();
    size_t lead = 0;
    while (lead < out.size() && (out[lead] == ' ' || out[lead] == '.' || out[lead] == '_')) ++lead;
    if (lead) out.erase(0, lead);
    // Avoid truncating in the middle of a multi-byte UTF-8 sequence.
    while (!out.empty() && (static_cast<unsigned char>(out.back()) & 0xc0) == 0x80) out.pop_back();
    if (!out.empty() && (static_cast<unsigned char>(out.back()) & 0x80)) {
        const unsigned char lead_b = static_cast<unsigned char>(out.back());
        if (lead_b >= 0xc0) out.pop_back();
    }
    return out.empty() ? ("weread-" + fallback_id) : out;
}

const char* Explain(wr_err_t rc) {
    switch (rc) {
        case WR_ERR_AUTH_EXPIRED:
        case WR_ERR_NOT_LOGGED_IN: return "登录已失效，请重新扫码";
        case WR_ERR_CAPTCHA_REQUIRED: return "账号需要验证，请先打开手机微信读书";
        case WR_ERR_NEED_PAY: return "此章节需购买或开通阅读权限";
        case WR_ERR_BOOK_VERSION: return "版本已更新，请刷新书架和目录";
        case WR_ERR_BOOK_SOLDOUT: return "此书已下架";
        case WR_ERR_CRYPTO: return "内容校验失败，请重试";
        case WR_ERR_ARCHIVE: return "未能读取本章内容，请尝试其他章节";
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

struct ByteCollector {
    std::vector<uint8_t> data;
    size_t limit;
    static bool Append(const uint8_t* p, size_t n, void* ctx) noexcept {
        auto& self = *static_cast<ByteCollector*>(ctx);
        if (n > self.limit - self.data.size()) return false;
        try {
            self.data.insert(self.data.end(), p, p + n);
            return true;
        } catch (const std::bad_alloc&) {
            return false;
        }
    }
};

struct Job {
    bool migration_pending = false;
    Request request;
    std::atomic<bool> stop{false};
    std::mutex mutex;
    int socket = -1;
    std::shared_ptr<const Result> pending;
    std::shared_ptr<Result> failure = std::make_shared<Result>();
    std::string name, account;
    unsigned mount = 0;
    Position position;
    SyncRecord sync;
    int font_mode = -1, reader_flags = -1;
    int64_t t_worker_start_us = 0;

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

    void Publish(std::shared_ptr<Result> result) {
        bool published = false;
        if (result) {
            result->t_submit_us = request.t_submit_us;
            result->t_worker_start_us = t_worker_start_us;
            result->t_publish_us = esp_timer_get_time();
        }
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!stop.load()) {
                pending = std::move(result);
                published = true;
            }
        }
        if (published) {
            if (auto cb = wake_callback.load(std::memory_order_acquire)) cb();
        }
    }

    std::shared_ptr<Result> Status(const char* message, bool done = true) const {
        auto result = std::make_shared<Result>();
        result->signed_in = !account.empty();
        result->account = account;
        result->name = name;
        result->message = message;
        result->position = position;
        result->pending_sync = sync.pending;
        result->sync_conflict = sync.blocked;
        result->font_mode = font_mode;
        result->reader_flags = reader_flags;
        result->done = done;
        return result;
    }

    bool Connected() {
        auto& board = Board::GetInstance();
        if (board.IsNetworkReady()) return !stop.load();
        if (request.action == Action::Prefetch) return false;
        if (board.IsWifiConfigMode()) return false;
        for (int i = 0; i < 24 && !stop.load(); ++i) {
            if (board.IsNetworkReady() || board.EnsureNetworkReady(250)) return !stop.load();
            if (stop.load()) return false;
            vTaskDelay(pdMS_TO_TICKS(50));
        }
        return false;
    }

    bool MediaReady() const {
        return !stop.load() && !SdAccessIsQuiescing() && mount == SdAccessMountGeneration();
    }

    std::string Folder() const { return std::string(SD_PATH_WEREAD) + "/" + account; }
    std::string ShelfPath() const { return Folder() + "/shelf.jsonl"; }
    std::string ProgressDir() const { return Folder() + "/progress"; }
    std::string CoverThumbPath(const std::string& cover_key) const {
        return Folder() + "/covers/" + cover_key + ".a2l8";
    }
    std::string BookVersionDir(const Book& book) const {
        const auto dir = BookDirName(book.id);
        return dir.empty() ? std::string{} : (Folder() + "/books/" + dir + "/v" + std::to_string(book.version));
    }
    std::string TocPath(const Book& book) const {
        const auto vdir = BookVersionDir(book);
        return vdir.empty() ? std::string{} : (vdir + "/toc.jsonl");
    }
    std::string EpubFilePath(const Book& book) const {
        const auto vdir = BookVersionDir(book);
        return vdir.empty() ? std::string{} : (vdir + "/book.epub");
    }
    std::string WrcFilePath(const Book& book, int uid) const {
        const auto vdir = BookVersionDir(book);
        if (vdir.empty() || uid < 0) return {};
        const bool is_txt = (book.format == WR_FORMAT_TXT);
        return vdir + "/chapters/" + std::to_string(uid / 256) + "/" + std::to_string(uid) +
               (is_txt ? "t.wrc" : ".wrc");
    }
    std::string WrzFilePath(const Book& book, int uid) const {
        const auto vdir = BookVersionDir(book);
        if (vdir.empty() || uid < 0) return {};
        const bool is_txt = (book.format == WR_FORMAT_TXT);
        return vdir + "/chapters/" + std::to_string(uid / 256) + "/" + std::to_string(uid) +
               (is_txt ? "t.wrz" : ".wrz");
    }
    std::string WrtFilePath(const Book& book, int uid) const {
        const auto vdir = BookVersionDir(book);
        if (vdir.empty() || uid < 0) return {};
        return vdir + "/chapters/" + std::to_string(uid / 256) + "/" + std::to_string(uid) + ".wrt";
    }
    std::string MarkPath(const Book& book) const {
        const auto tag = BookTag(book);
        return tag.empty() ? std::string{} : (ProgressDir() + "/" + tag);
    }

    bool EnsureFolder() const {
        if (account.empty() || !MediaReady()) return false;
#if CONFIG_METALIO_LINKUI
        if (SdEnsureDirectory(SD_PATH_SYSTEM) != 1) return false;
#endif
        return SdEnsureDir(SD_PATH_WEREAD) && SdEnsureDir(Folder().c_str());
    }

    bool EnsureParentDir(const std::string& file_path) const {
        if (!EnsureFolder()) return false;
        const auto slash = file_path.rfind('/');
        if (slash == std::string::npos || slash == 0) return true;
        return wr_store_ensure_dir(file_path.substr(0, slash).c_str()) == WR_OK;
    }

    struct ClientCacheScope {
        wr_client_t* client = nullptr;
        bool active = false;
        ClientCacheScope(const Job& job, wr_client_t* c) : client(c) {
            if (client && job.EnsureFolder() && wr_client_set_cache_dir(client, SD_PATH_WEREAD) == WR_OK) {
                active = true;
            }
        }
        ~ClientCacheScope() {
            if (active) wr_client_set_cache_dir(client, nullptr);
        }
        explicit operator bool() const { return active; }
        ClientCacheScope(const ClientCacheScope&) = delete;
        ClientCacheScope& operator=(const ClientCacheScope&) = delete;
    };

    __attribute__((noinline)) void SaveBookMeta(wr_client_t* client, const Book& book) const {
        SdAccessTransaction access;
        ClientCacheScope cache(*this, client);
        if (!access || !cache) return;
        auto wb = std::make_unique<wr_book_t>();
        FillWrBook(book, *wb);
        if (!book.cover_key.empty() && !wb->cover[0]) {
            std::snprintf(wb->cover, sizeof(wb->cover), "%s", book.cover_key.c_str());
        }
        (void)wr_store_save_book_meta(client, wb.get());
    }

    __attribute__((noinline)) void EnsureLayoutV2(wr_client_t* client) {
        if (account.empty() || !MediaReady()) return;
        {
            std::lock_guard<std::mutex> lock(v2_migrate_mutex);
            if (v2_migrated_mount == mount && v2_migrated_account == account) return;
        }
        const std::string marker = Folder() + "/.layout_v2";
        {
            SdAccessTransaction access;
            struct stat st{};
            if (!access || !MediaReady()) return;
            if (stat(marker.c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
                std::lock_guard<std::mutex> lock(v2_migrate_mutex);
                v2_migrated_mount = mount;
                v2_migrated_account = account;
                return;
            }
        }
        if (request.action != Action::Prefetch) {
            Publish(Status("正在整理本地缓存目录...", false));
        }
        wr_err_t rc = WR_ERR_STORAGE;
        {
            std::lock_guard<std::mutex> lock(v2_migrate_mutex);
            if (v2_migrated_mount == mount && v2_migrated_account == account) return;
            SdAccessTransaction access;
            ClientCacheScope cache(*this, client);
            if (access && cache) {
                rc = wr_store_migrate_v2(client);
                if (rc == WR_OK) {
                    v2_migrated_mount = mount;
                    v2_migrated_account = account;
                }
            }
        }
        ESP_LOGI(kTag, "weread v2 layout migration rc=%d", int(rc));
        migration_pending = rc != WR_OK;
        if (!migration_pending) ClearTocCache();
    }

    template <class Rows>
    bool Load(const std::string& path, Rows& rows) const {
        SdAccessTransaction access;
        if (!access || !MediaReady() || path.empty()) return false;
        constexpr bool buffered = std::is_same_v<Rows, Shelf> || std::is_same_v<Rows, Catalog>;
        std::unique_ptr<char[]> io_buf;
        if constexpr (buffered) io_buf.reset(new (std::nothrow) char[8192]);
        for (const auto& candidate : {path, path + ".bak"}) {
            File file(std::fopen(candidate.c_str(), "rb"), std::fclose);
            if (!file) continue;
            if (io_buf) std::setvbuf(file.get(), io_buf.get(), _IOFBF, 8192);
            if (ReadSnapshot(file.get(), rows)) return MediaReady();
        }
        return false;
    }

    bool FileExists(const std::string& path) const {
        struct stat st{};
        return !path.empty() && stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0;
    }

    bool ChapterFileExists(const Book& book, int uid) const {
        if (uid < 0 || book.id.empty() || !MediaReady()) return false;
        if (FileExists(EpubFilePath(book))) return true;
        if (FileExists(WrcFilePath(book, uid))) return true;
        const auto wrt = WrtFilePath(book, uid);
        if (FileExists(wrt) || FileExists(wrt + ".bak")) return true;
        return FileExists(WrzFilePath(book, uid));
    }

    // Materialize a local .wrz raw package into .wrc (and verified .wrt fallback) offline,
    // then read it into chapter. Never sends any network request.
    __attribute__((noinline)) bool UnpackLocalWrz(wr_client_t* client, int uid, ChapterText& chapter,
                                                  const char*& source_label, const char*& perf_src) const {
        const auto wrz_file = WrzFilePath(request.book, uid);
        if (stop.load() || !FileExists(wrz_file)) return false;
        auto wb = std::make_unique<wr_book_t>();
        FillWrBook(request.book, *wb);
        {
            SdAccessTransaction access;
            ClientCacheScope cache(*this, client);
            if (!access || !cache || !MediaReady()) return false;
            if (wr_raw_chapter_unpack_to_wrc(client, wb.get(), uid) == WR_OK && !stop.load()) {
                if (ReadOfflineChapter(client, stop, request.book, uid, chapter) == WR_OK) {
                    const auto wrt_path = WrtFilePath(request.book, uid);
                    if (!chapter.text.empty() && !VerifiedWrt(wrt_path, uid)) {
                        if (Store(wrt_path, chapter)) (void)ConfirmWrt(wrt_path, uid, chapter);
                    }
                    source_label = "本地缓存";
                    perf_src = "wrz_wrc";
                    return true;
                }
            }
            if (stop.load() || !MediaReady()) return false;
            ChapterText plain;
            auto on_text = [](const uint8_t* data, size_t n, void* ctx) noexcept -> bool {
                auto* out = static_cast<std::string*>(ctx);
                if (n > kMaxTextBytes - out->size()) return false;
                try {
                    out->append(reinterpret_cast<const char*>(data), n);
                    return true;
                } catch (const std::bad_alloc&) {
                    return false;
                }
            };
            if (wr_raw_chapter_read_text(client, wb.get(), uid, on_text, &plain.text) == WR_OK && !stop.load()) {
                NormalizeText(plain.text);
                if (!plain.text.empty()) {
                    const auto wrt_path = WrtFilePath(request.book, uid);
                    if (Store(wrt_path, plain)) (void)ConfirmWrt(wrt_path, uid, plain);
                    chapter = std::move(plain);
                    source_label = "本地缓存";
                    perf_src = "wrz_wrt";
                    return true;
                }
            }
        }
        return false;
    }

    bool TryReadLocalChapter(wr_client_t* client, int uid,
                             ChapterText& chapter, const char*& source_label,
                             const char*& perf_src, bool& from_epub, std::string& epub_path) const {
        from_epub = false;
        epub_path.clear();
        {
            SdAccessTransaction access;
            ClientCacheScope cache(*this, client);
            if (access && cache) {
                const std::string epub_file = EpubFilePath(request.book);
                if (FileExists(epub_file) &&
                    ReadLocalEpubChapter(client, stop, request.book, uid, chapter) == WR_OK) {
                    source_label = "本地 EPUB";
                    perf_src = "epub";
                    from_epub = true;
                    epub_path = epub_file;
                    return true;
                }
                const std::string wrc_file = WrcFilePath(request.book, uid);
                if (!stop.load() && FileExists(wrc_file) &&
                    ReadOfflineChapter(client, stop, request.book, uid, chapter) == WR_OK) {
                    source_label = "本地缓存";
                    perf_src = "wrc";
                    return true;
                }
            }
        }
        const auto wrt_path = WrtFilePath(request.book, uid);
        // A legacy WRT may contain only the trial excerpt. Try the full
        // local package first unless this exact text has a completion record.
        bool prefer_raw = false;
        {
            SdAccessTransaction access;
            prefer_raw = access && MediaReady() && FileExists(WrzFilePath(request.book, uid)) &&
                         !VerifiedWrt(wrt_path, uid);
        }
        if (prefer_raw && UnpackLocalWrz(client, uid, chapter, source_label, perf_src)) return true;
        if (stop.load() || !Load(wrt_path, chapter)) return false;
        source_label = "本地缓存";
        perf_src = "wrt";
        return true;
    }

    template <class Rows>
    bool Store(const std::string& path, const Rows& rows) const {
        SdAccessTransaction access;
        if (!access || path.empty() || !EnsureParentDir(path)) return false;
        constexpr bool buffered = std::is_same_v<Rows, Shelf> || std::is_same_v<Rows, Catalog>;
        std::unique_ptr<char[]> io_buf;
        if constexpr (buffered) io_buf.reset(new (std::nothrow) char[8192]);
        const std::string tmp = path + ".tmp";
        File file(std::fopen(tmp.c_str(), "wb"), std::fclose);
        if (!file) return false;
        if (io_buf) std::setvbuf(file.get(), io_buf.get(), _IOFBF, 8192);
        bool ok = WriteSnapshot(file.get(), rows) && !std::fflush(file.get()) && !fsync(fileno(file.get()));
        if (std::fclose(file.release())) ok = false;
        io_buf.reset();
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

    // List only progress/ (typically 5-30 bookmark/queue files, never full book caches).
    using Files = std::vector<std::string>;
    bool ListProgressFiles(Files& files) const {
        SdAccessTransaction access;
        if (!access || !MediaReady()) return false;
        const auto dir_path = ProgressDir();
        std::unique_ptr<DIR, decltype(&closedir)> dir(opendir(dir_path.c_str()), closedir);
        if (!dir) return errno == ENOENT;
        while (MediaReady()) {
            errno = 0;
            auto* de = readdir(dir.get());
            if (!de) {
                if (errno) return false;
                std::sort(files.begin(), files.end());
                return true;
            }
            if (de->d_name[0] == '.' || de->d_type == DT_DIR) continue;
            if (files.size() >= 8192) return false;
            files.emplace_back(de->d_name);
        }
        return false;
    }

    static bool Has(const Files& files, const std::string& name) {
        return std::binary_search(files.begin(), files.end(), name);
    }

    void Capacity(Result& r) const {
        uint64_t total = 0, free = 0;
        if (MediaReady() && esp_vfs_fat_info(SD_MOUNT_POINT, &total, &free) == ESP_OK) r.free_bytes = free;
    }

    __attribute__((noinline)) bool Scan(wr_client_t* client, const Catalog& chapters, Result& r, bool measure = false,
                                        const std::vector<int>& declined = {}) const {
        r.scanned = r.epub_ready = false;
        r.health = {};
        r.epub_path.clear();
        r.stored_uids.clear();
        r.offline_uids.clear();
        r.wrt_uids.clear();
        r.repair_uids.clear();
        if (measure) Capacity(r);
        SdAccessTransaction access;
        ClientCacheScope cache(*this, client);
        if (!access || !MediaReady() || request.book.id.empty() || !cache) return false;
        auto wb = std::make_unique<wr_book_t>();
        FillWrBook(request.book, *wb);
        struct ScanCtx {
            const Job* job;
            std::vector<int> packages, texts, epub;
        } files{this, {}, {}, {}};
        auto collect = [](int32_t uid, bool package, uint32_t, void* p) noexcept -> bool {
            auto& s = *static_cast<ScanCtx*>(p);
            if (!s.job->MediaReady()) return false;
            try {
                (package ? s.packages : s.texts).push_back(uid);
                return true;
            } catch (const std::bad_alloc&) {
                return false;
            }
        };
        wr_store_book_stats_t stats{};
        if (wr_store_scan_book(client, wb.get(), &stats, collect, &files) != WR_OK || !MediaReady()) return false;
        r.cache_bytes = stats.total_bytes;
        auto sort_unique = [](std::vector<int>& ids) {
            std::sort(ids.begin(), ids.end());
            ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
        };
        sort_unique(files.packages);
        sort_unique(files.texts);
        std::vector<int> ids;
        ids.reserve(chapters.size());
        for (const auto& ch : chapters) ids.push_back(ch.uid);
        sort_unique(ids);
        if (stats.epub_ready) {
            auto add = [](int32_t uid, void* p) noexcept -> bool {
                auto& s = *static_cast<ScanCtx*>(p);
                if (!s.job->MediaReady()) return false;
                try {
                    s.epub.push_back(uid);
                    return true;
                } catch (const std::bad_alloc&) {
                    return false;
                }
            };
            const auto rc = wr_offline_verify_archive(client, wb.get(), -1, add, &files);
            if (rc != WR_OK && rc != WR_ERR_ARCHIVE) return false;
            sort_unique(files.epub);
            r.epub_ready = rc == WR_OK && !ids.empty() &&
                           std::includes(files.epub.begin(), files.epub.end(), ids.begin(), ids.end());
            if (r.epub_ready) r.epub_path = EpubFilePath(request.book);
            else r.health.bad_epub = true;
        }
        auto has = [](const std::vector<int>& items, int uid) {
            return std::binary_search(items.begin(), items.end(), uid);
        };
        for (int uid : ids) {
            if (!MediaReady()) return false;
            const bool package = has(files.packages, uid), text = has(files.texts, uid);
            // Catalog badges are hints. Never use those unverified hints to
            // skip a download, announce completion or plan repairs.
            if (!measure) {
                if (package || text) r.stored_uids.push_back(uid);
                continue;
            }
            bool rich = false, verified = false, preview = false;
            if (package) {
                if (FileExists(WrcFilePath(request.book, uid))) {
                    const auto rc = wr_offline_verify_archive(client, wb.get(), uid, nullptr, nullptr);
                    if (rc != WR_OK && rc != WR_ERR_ARCHIVE) return false;
                    rich = rc == WR_OK;
                }
                if (!rich && FileExists(WrzFilePath(request.book, uid))) {
                    uint32_t size = 0, crc = 0;
                    const auto rc = wr_raw_chapter_stat(client, wb.get(), uid, &size, &crc);
                    if (rc != WR_OK && rc != WR_ERR_ARCHIVE) return false;
                    rich = rc == WR_OK && size;
                }
                if (rich) r.offline_uids.push_back(uid);
            }
            if (text) {
                const auto path = WrtFilePath(request.book, uid);
                verified = VerifiedWrt(path, uid);
                if (verified) r.wrt_uids.push_back(uid);
                else {
                    ChapterText fallback;
                    preview = Load(path, fallback);
                }
            }
            if (rich || verified || preview) r.stored_uids.push_back(uid);
            const bool local = rich || r.epub_ready;
            if (verified || local) {
                ++r.health.complete;
                // Rebuild a torn/stale WRT locally. Don't generate an
                // additional copy for a healthy, package-only chapter.
                if (local && !verified && (text || HasWrtReceipt(WrtFilePath(request.book, uid), uid))) {
                    ++r.health.local;
                    r.repair_uids.push_back(uid);
                }
            } else if (has(declined, uid)) {
                ++r.health.restricted;
            } else {
                if (package || (text && !preview)) ++r.health.damaged;
                else ++r.health.missing;
                r.repair_uids.push_back(uid);
            }
        }
        r.scanned = MediaReady();
        r.mount = mount;
        if (measure && r.scanned)
            ESP_LOGI(kTag, "health complete=%u damaged=%u missing=%u restricted=%u local=%u packages=%u wrt=%u",
                     unsigned(r.health.complete), unsigned(r.health.damaged), unsigned(r.health.missing),
                     unsigned(r.health.restricted), unsigned(r.health.local),
                     unsigned(r.offline_uids.size()), unsigned(r.wrt_uids.size()));
        return r.scanned;
    }

    void Inspect(wr_client_t* client) {
        const bool remove = request.action == Action::Remove;
        auto result = Status("");
        if (!request.catalog || (remove && request.mount != mount)) {
            Publish(Status("存储卡已变化，请重新打开"));
            return;
        }
        if (remove) {
            bool ok = false;
            {
                SdAccessTransaction access;
                ClientCacheScope cache(*this, client);
                if (access && cache) {
                    auto wb = std::make_unique<wr_book_t>();
                    FillWrBook(request.book, *wb);
                    ok = wr_store_delete_book_cache(client, wb.get()) == WR_OK && MediaReady();
                }
            }
            result->message = ok ? "缓存已清除，阅读进度已保留" : "部分文件未清除，请重试";
        }
        if (!Scan(client, *request.catalog, *result, true)) result->message = "无法统计缓存，请检查 SD 卡";
        else if (!remove && result->health.bad_epub) result->message = "EPUB 损坏或缺章，请重新生成";
        else if (!remove && result->health.local)
            result->message = std::to_string(result->health.local) + " 章可从本地重建 WRT";
        Publish(result);
    }

    void Library(wr_client_t* client) {
        auto r = Status("");
        Capacity(*r);
        if (!request.shelf || !MediaReady()) {
            Publish(Status("无法读取缓存，请检查 SD 卡"));
            return;
        }
        bool incomplete = false;
        for (size_t i = 0; i < request.shelf->size() && MediaReady(); ++i) {
            const auto& book = request.shelf->at(i);
            const auto vdir = BookVersionDir(book);
            if (vdir.empty()) continue;
            {
                SdAccessTransaction access;
                struct stat st{};
                if (!access || !MediaReady()) {
                    incomplete = true;
                    break;
                }
                if (stat(vdir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) continue;
            }
            auto wb = std::make_unique<wr_book_t>();
            FillWrBook(book, *wb);
            wr_store_book_stats_t stats{};
            std::vector<int> readable;
            auto collect = [](int32_t uid, bool, uint32_t, void* p) noexcept {
                try {
                    static_cast<std::vector<int>*>(p)->push_back(uid);
                    return true;
                } catch (const std::bad_alloc&) {
                    return false;
                }
            };
            {
                SdAccessTransaction access;
                ClientCacheScope cache(*this, client);
                if (!access || !cache ||
                    wr_store_scan_book(client, wb.get(), &stats, collect, &readable) != WR_OK) {
                    incomplete = true;
                    continue;
                }
            }
            if (!stats.total_bytes) continue;
            size_t total = book.chapters > 0 ? size_t(book.chapters) : 0;
            if (!total) {
                Catalog chapters;
                if (Load(TocPath(book), chapters)) total = chapters.size();
            }
            std::sort(readable.begin(), readable.end());
            readable.erase(std::unique(readable.begin(), readable.end()), readable.end());
            const size_t cached = stats.epub_ready ? total :
                                  total ? std::min(readable.size(), total) : readable.size();
            r->cache_bytes += stats.total_bytes;
            r->library.push_back({i, cached, total, stats.total_bytes, stats.epub_ready});
        }
        if (incomplete || !MediaReady()) r->message = "部分目录无法读取";
        Publish(r);
    }

    // Caller holds position_mutex. A committed queue record can be one save
    // ahead of WRP after power loss. Repair the bookmark before sending it.
    bool LoadMark(const Book& book, Position& p, SyncRecord& record) const {
        const auto path = MarkPath(book);
        if (path.empty()) return false;
        bool found = Load(path + ".wrp", p);
        if (!Load(path + ".wrq", record)) return found;
        if (!found || record.local.sequence > p.sequence) {
            p = record.local;
            found = true;
            if (!Store(path + ".wrp", p)) record.blocked = record.pending;
        } else if (!SameAnchor(p, record.local)) {
            record = {};
        }
        return found;
    }

    bool SaveMark(const Book& book, SyncRecord next, SaveMode mode) const {
        std::lock_guard<std::mutex> lock(position_mutex);
        const auto path = MarkPath(book);
        if (path.empty()) return false;
        SyncRecord previous;
        const bool had = Load(path + ".wrq", previous);
        if (mode == SaveMode::Move || mode == SaveMode::Resume) {
            if (had && (previous.pending || !next.known)) {
                next.base = previous.base;
                next.known = previous.known;
            }
            if (had && previous.pending) {
                if (mode == SaveMode::Resume && (next.local.uid != previous.local.uid ||
                                                 next.local.offset != previous.local.offset)) return false;
                next.pending = true;
                next.blocked = previous.blocked;
                next.reading_time = std::max(previous.reading_time, next.reading_time);
            }
        }
        // Keep local reading usable even when conversion or a queue write fails.
        const bool queued = next.units >= 0 && Store(path + ".wrq", next);
        const bool saved = Store(path + ".wrp", next.local);
        if (queued && next.pending) scan_needed.store(true);
        return saved && queued;
    }

    bool MatchesCard(const Book& book, const SyncRecord& sent, bool automatic) const {
        std::lock_guard<std::mutex> lock(position_mutex);
        Position p;
        SyncRecord disk;
        const auto path = MarkPath(book);
        if (path.empty() || !MediaReady() || !Load(path + ".wrp", p) || !SameAnchor(p, sent.local)) return false;
        if (!automatic) return true;
        if (!Load(path + ".wrq", disk) || !disk.pending || disk.blocked ||
            !SameAnchor(disk.local, p) || disk.units != sent.units) return false;
        // Charge elapsed time at most once across a lost response or reset.
        if (!disk.reading_time) return true;
        disk.reading_time = 0;
        return Store(path + ".wrq", disk);
    }

    bool FinishSync(const Book& book, const SyncRecord& sent, SyncOutcome outcome,
                    const wr_progress_t& observed, bool automatic) const {
        std::lock_guard<std::mutex> lock(position_mutex);
        const auto path = MarkPath(book);
        if (path.empty()) return false;
        Position p;
        SyncRecord disk;
        if (!LoadMark(book, p, disk)) return false;
        const bool exact = SameAnchor(p, sent.local);
        if (!automatic) {
            if (!exact) return false;
            disk = sent;
        }
        if (!Reconcile(disk, sent, outcome, observed)) return false;
        if (!Store(path + ".wrq", disk)) return false;
        if (!exact && disk.pending) scan_needed.store(true);
        return exact;
    }

    void LoadPositions(Result& r) const {
        r.positions.assign(r.shelf->size(), {});
        Files files;
        if (!ListProgressFiles(files) || files.empty()) return;
        for (size_t i = 0; i < r.shelf->size() && MediaReady(); ++i) {
            const auto& book = r.shelf->at(i);
            const auto tag = BookTag(book);
            const auto name = tag + ".wrp";
            const auto queue = tag + ".wrq";
            if (tag.empty() || (!Has(files, name) && !Has(files, name + ".bak") &&
                                !Has(files, queue) && !Has(files, queue + ".bak"))) continue;
            auto& pos = r.positions[i];
            {
                std::lock_guard<std::mutex> lock(position_mutex);
                SyncRecord record;
                if (!LoadMark(book, pos, record)) continue;
                if (record.pending && !record.blocked) scan_needed.store(true);
                if (pos.chapter) continue;
            }
            // WRP1 has no display summary. Only read the TOC for these legacy bookmarks.
            Catalog toc;
            if (!Load(TocPath(book), toc)) continue;
            for (size_t j = 0; j < toc.size(); ++j) {
                if (toc[j].uid != pos.uid) continue;
                pos.chapter = j + 1;
                pos.chapters = toc.size();
                break;
            }
        }
    }

    wr_err_t LoadProgress(wr_client_t* client, Result& r) const {
        const auto rc = wr_book_get_progress(client, request.book.id.c_str(), &r.cloud);
        r.cloud_checked = rc == WR_OK;
        ESP_LOGI(kTag, "progress query=%d present=%d offset=%d", int(rc), int(r.cloud.present),
                 int(r.cloud.chapter_offset > 0));
        return rc;
    }

    void Progress(wr_client_t* client) {
        if (!Connected()) {
            Publish(Status("离线，保留本地进度"));
            return;
        }
        auto r = Status("");
        wr_err_t rc = WR_OK;
        if (request.action != Action::Handoff) {
            rc = LoadProgress(client, *r);
        } else {
            const bool valid_book = !BookTag(request.book).empty();
            SyncRecord sent{request.local, request.units, request.chapter_idx, request.chapter_progress,
                            request.book_progress, request.reading_time, true, false, true, request.expected};
            const auto tz = LocalTimeZoneOffset();
            const auto outcome = SyncOnce(client, request.book, sent, tz.c_str(), request.summary.c_str(),
                [&] { return !stop.load() && valid_book && MatchesCard(request.book, sent, false); }, r->cloud, rc);
            r->cloud_checked = rc == WR_OK;
            if (outcome == SyncOutcome::Confirmed) {
                r->handoff = FinishSync(request.book, sent, outcome, r->cloud, false);
                r->message = r->handoff ? "已同步到微信读书云端" : "云端已确认，请重新核对本地进度";
            } else if (outcome == SyncOutcome::Unverified) {
                r->message = "云端尚未确认，请稍后核对";
            } else if (outcome == SyncOutcome::Conflict) {
                r->message = "云端位置有变，请重新核对";
            } else if (outcome == SyncOutcome::Stale) {
                r->message = "本地进度已变化，请重新打开";
            }
        }
        if (rc != WR_OK) {
            if (rc == WR_ERR_AUTH_EXPIRED || rc == WR_ERR_NOT_LOGGED_IN) {
                wr_client_logout_local(client);
                account.clear();
                name.clear();
            }
            if (r->message.empty()) r->message = Explain(rc);
        }
        Publish(r);
    }

    bool LoadCoverThumb(const std::string& cover_key, RasterImage& out) const {
        if (!ValidHexKey(cover_key)) return false;
        SdAccessTransaction access;
        if (!access || !MediaReady()) return false;
        const std::string path = CoverThumbPath(cover_key);
        struct stat st{};
        if (stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode) ||
            st.st_size < 8 || static_cast<size_t>(st.st_size) > kMaxCoverThumbBytes) return false;
        File file(std::fopen(path.c_str(), "rb"), std::fclose);
        if (!file) return false;
        std::vector<uint8_t> buf(static_cast<size_t>(st.st_size));
        if (std::fread(buf.data(), 1, buf.size(), file.get()) != buf.size() || !MediaReady()) return false;
        if (!ValidateA2l8Bytes(buf.data(), buf.size())) return false;
        const uint16_t w = static_cast<uint16_t>(buf[4] | (buf[5] << 8));
        const uint16_t h = static_cast<uint16_t>(buf[6] | (buf[7] << 8));
        if (!w || !h || w > 110 || h > 144 || size_t(w) * h != buf.size() - 8) return false;
        out.Reset();
        out.width = w;
        out.height = h;
        out.pixels.assign(buf.begin() + 8, buf.end());
        out.BindDsc();
        return !out.empty();
    }

    void SaveCoverThumb(const std::string& cover_key, const RasterImage& img) const {
        if (!ValidHexKey(cover_key) || img.empty() || img.width > 110 || img.height > 144) return;
        std::vector<uint8_t> encoded;
        if (!EncodeL8ToA2l8(img, encoded) || encoded.size() > kMaxCoverThumbBytes) return;
        SdAccessTransaction access;
        const std::string path = CoverThumbPath(cover_key);
        if (!access || !EnsureParentDir(path)) return;
        const std::string tmp = path + ".tmp";
        File file(std::fopen(tmp.c_str(), "wb"), std::fclose);
        if (!file) return;
        bool ok = std::fwrite(encoded.data(), 1, encoded.size(), file.get()) == encoded.size() &&
                  !std::fflush(file.get()) && !fsync(fileno(file.get()));
        if (std::fclose(file.release())) ok = false;
        if (ok && MediaReady() && SdCommitFile(tmp, path, true, "") == SdCommitResult::Ok) return;
        unlink(tmp.c_str());
    }

    void LoadPageCovers(wr_client_t* client, const Shelf& books, size_t first, size_t count,
                        bool allow_network, std::vector<Picture>& out) {
        if (books.empty()) return;
        if (first >= books.size()) first = 0;
        const size_t limit = count ? count : 5;
        const size_t end = std::min(books.size(), first + limit);
        for (size_t i = first; i < end && MediaReady(); ++i) {
            const Book& book = books[i];
            if (book.cover_key.empty()) continue;
            auto image = std::make_shared<RasterImage>();
            if (LoadCoverThumb(book.cover_key, *image)) {
                out.push_back(Picture{i, book.cover_key, std::move(image)});
                continue;
            }
            ByteCollector collector{{}, 384 * 1024};
            {
                SdAccessTransaction access;
                ClientCacheScope cache(*this, client);
                if (!access || !cache) break;
                if (allow_network && !book.cover_url.empty() && Board::GetInstance().IsNetworkReady()) {
                    auto input = std::make_unique<wr_book_t>();
                    FillWrBook(book, *input);
                    char key[WR_IMAGE_KEY_LEN];
                    if (wr_book_cover(client, input.get(), key) != WR_OK) continue;
                }
                if (wr_image_read(client, book.cover_key.c_str(), ByteCollector::Append, &collector) != WR_OK) continue;
            }
            if (!collector.data.empty() &&
                DecodeImageToL8(collector.data.data(), collector.data.size(), 110, 144,
                                *image, Cancelled, this) &&
                !image->empty()) {
                SaveCoverThumb(book.cover_key, *image);
                out.push_back(Picture{i, book.cover_key, std::move(image)});
            }
        }
    }

    // Shared online chapter fetch: download and persist original .wrz raw package first
    // (works for both clear and encrypted chapters), then lazily unpack to .wrc/.wrt for fast re-reads.
    __attribute__((noinline)) wr_err_t FetchOnlineChapter(wr_client_t* client, const Chapter& ch,
                                                          ChapterText& chapter, bool& stored,
                                                          const char*& source_label, const char*& perf_src,
                                                          wr_err_t& wrc_rc) {
        const auto wrt_path = WrtFilePath(request.book, ch.uid);
        wr_err_t rc = WR_ERR_STORAGE;
        wrc_rc = WR_OK;
        {
            SdAccessTransaction access;
            ClientCacheScope cache(*this, client);
            if (access && cache) {
                auto wb = std::make_unique<wr_book_t>();
                auto wch = std::make_unique<wr_chapter_t>();
                FillWrBook(request.book, *wb);
                FillWrChapter(ch, *wch);
                rc = wr_raw_chapter_save(client, wb.get(), wch.get());
                wrc_rc = rc;
            }
        }
        if (rc == WR_OK && !stop.load()) {
            const char* unpack_src = "online_wrz";
            if (UnpackLocalWrz(client, ch.uid, chapter, source_label, unpack_src)) {
                stored = true;
                source_label = "已缓存";
                perf_src = (std::strcmp(unpack_src, "wrz_wrc") == 0) ? "online_wrz_wrc" : "online_wrz_wrt";
                return WR_OK;
            }
            rc = WR_ERR_ARCHIVE;
        }
        if (rc != WR_OK && !stop.load() &&
            rc != WR_ERR_AUTH_EXPIRED && rc != WR_ERR_NOT_LOGGED_IN &&
            rc != WR_ERR_NEED_PAY && rc != WR_ERR_CAPTCHA_REQUIRED &&
            rc != WR_ERR_BOOK_VERSION && rc != WR_ERR_BOOK_SOLDOUT) {
            bool cache_ok = false;
            {
                SdAccessTransaction access;
                cache_ok = access && EnsureFolder() && wr_client_set_cache_dir(client, SD_PATH_WEREAD) == WR_OK;
            }
            rc = FetchRichChapter(client, stop, request.book, ch, chapter);
            if (cache_ok) wr_client_set_cache_dir(client, nullptr);
            if (rc != WR_OK && !stop.load()) {
                rc = FetchText(client, stop, request.book, ch.uid, chapter);
            }
            if (rc == WR_OK) {
                stored = Store(wrt_path, chapter);
                source_label = stored ? "已缓存" : "未缓存";
                perf_src = stored ? "online_wrt" : "online";
            }
        }
        return rc;
    }

    // Fast one-shot open: load local TOC + target chapter (.epub/.wrc/.wrt, or direct online fetch)
    // in one job without scanning the whole SD directory or redownloading the entire catalog.
    __attribute__((noinline)) bool TryFastOpen(wr_client_t* client, const std::string& tag, int64_t init_us, int64_t mark_us,
                                               std::shared_ptr<const Catalog>& preloaded_toc, int64_t& toc_us) {
        const int64_t t_toc0 = esp_timer_get_time();
        std::shared_ptr<const Catalog> cached = LookupTocCache(account, tag, mount);
        if (!cached) {
            auto loaded = std::make_shared<Catalog>();
            const bool found = Load(TocPath(request.book), *loaded);
            if (!found) {
                toc_us = esp_timer_get_time() - t_toc0;
                return false;
            }
            cached = std::move(loaded);
            StoreTocCache(account, tag, mount, cached);
        }
        toc_us = esp_timer_get_time() - t_toc0;
        preloaded_toc = cached;
        if (cached->empty() || request.book.format == WR_FORMAT_PDF || stop.load()) return false;

        size_t local_idx = SIZE_MAX;
        if (position.uid >= 0) {
            for (size_t i = 0; i < cached->size(); ++i) {
                if (cached->at(i).uid == position.uid) {
                    local_idx = i;
                    break;
                }
            }
        }
        const bool auto_sync = !sync.pending && (request.reader_flags < 0 || (request.reader_flags & kNoAutoUpload) == 0);
        const wr_progress_t shelf_cloud = ShelfCloudHint(request.book);
        const bool online_now = Board::GetInstance().IsNetworkReady();
        const bool shelf_cloud_newer = auto_sync && CloudIsNewerThanLocal(shelf_cloud, position, -1);

        auto result = Status("", true);
        result->online = online_now;
        size_t target_idx = SIZE_MAX;
        bool use_cloud = false;
        int64_t net_us = 0;

        auto resolve_cloud = [&]() -> bool {
            PowerNeedHold network(PowerNeed::ForegroundNetwork);
            const int64_t t_net0 = esp_timer_get_time();
            const auto prc = LoadProgress(client, *result);
            net_us += esp_timer_get_time() - t_net0;
            if (stop.load()) return false;
            if (prc == WR_ERR_AUTH_EXPIRED || prc == WR_ERR_NOT_LOGGED_IN) {
                wr_client_logout_local(client);
                account.clear();
                name.clear();
                Publish(Status(Explain(prc)));
                return false;
            }
            return true;
        };

        if (local_idx != SIZE_MAX && (!shelf_cloud_newer || !online_now)) {
            target_idx = local_idx;
        } else if (local_idx == SIZE_MAX && (!shelf_cloud.present || !online_now)) {
            if (!sync.pending) target_idx = 0;
        } else if (online_now) {
            // Cloud may be ahead: fetch only the tiny /book/getProgress instead of full /book/chapterInfos.
            if (!resolve_cloud()) return true;
            if (result->cloud_checked) {
                const size_t remote = result->cloud.present ? CloudChapter(*cached, result->cloud) : SIZE_MAX;
                if (result->cloud.present && remote == SIZE_MAX && auto_sync) {
                    // Cloud points to a chapter not in cached TOC (e.g. serialized book updated) -> refresh catalog.
                    return false;
                }
                if (remote != SIZE_MAX && auto_sync && CloudIsNewerThanLocal(result->cloud, position, -1)) {
                    target_idx = remote;
                    use_cloud = true;
                } else if (local_idx != SIZE_MAX) {
                    target_idx = local_idx;
                } else if (remote != SIZE_MAX && !sync.pending) {
                    target_idx = remote;
                    use_cloud = true;
                } else if (!sync.pending) {
                    target_idx = 0;
                }
            } else {
                if (local_idx != SIZE_MAX) target_idx = local_idx;
                else if (!sync.pending) target_idx = 0;
            }
        }
        if (target_idx >= cached->size() || stop.load()) return false;

        int uid = cached->at(target_idx).uid;
        auto chapter = std::make_shared<ChapterText>();
        const char* source_label = "本地缓存";
        const char* perf_src = "none";
        bool from_epub = false;
        std::string epub_path;
        bool stored = false;
        bool local_hit = false;

        const int64_t t_read0 = esp_timer_get_time();
        if (TryReadLocalChapter(client, uid, *chapter, source_label, perf_src, from_epub, epub_path)) {
            stored = true;
            local_hit = true;
        } else {
            if (stop.load()) return true;
            // Local TOC is intact, chapter body just isn't cached yet: skip redundant full
            // /book/chapterInfos sync and download the target chapter directly.
            Publish(Status("正在读取正文", false));
            PowerNeedHold network(PowerNeed::ForegroundNetwork);
            if (!Connected()) {
                result->catalog = cached;
                result->online = false;
                result->fast_opened = true;
                result->message = "本章未缓存，请联网后再试";
                Scan(client, *cached, *result);
                Publish(result);
                return true;
            }
            result->online = true;
            if (!result->cloud_checked && (shelf_cloud_newer || (local_idx == SIZE_MAX && shelf_cloud.present))) {
                if (!resolve_cloud()) return true;
                if (result->cloud_checked) {
                    const size_t remote = result->cloud.present ? CloudChapter(*cached, result->cloud) : SIZE_MAX;
                    if (result->cloud.present && remote == SIZE_MAX && auto_sync) return false;
                    if (remote != SIZE_MAX &&
                        ((auto_sync && CloudIsNewerThanLocal(result->cloud, position, -1)) ||
                         (local_idx == SIZE_MAX && !sync.pending))) {
                        target_idx = remote;
                        use_cloud = true;
                        uid = cached->at(target_idx).uid;
                        if (TryReadLocalChapter(client, uid, *chapter, source_label, perf_src, from_epub, epub_path)) {
                            stored = true;
                            local_hit = true;
                        }
                    }
                }
            }
            if (!local_hit) {
                wr_err_t wrc_rc = WR_OK;
                const wr_err_t rc = FetchOnlineChapter(client, cached->at(target_idx), *chapter,
                                                       stored, source_label, perf_src, wrc_rc);
                if (stop.load()) return true;
                if (rc != WR_OK) {
                    ESP_LOGW(kTag, "fast_open online chapter result=%d", int(rc));
                    if (rc == WR_ERR_AUTH_EXPIRED || rc == WR_ERR_NOT_LOGGED_IN) {
                        wr_client_logout_local(client);
                        account.clear();
                        name.clear();
                        Publish(Status(Explain(rc)));
                        return true;
                    }
                    result->catalog = cached;
                    result->fast_opened = true;
                    result->message = Explain(rc);
                    Scan(client, *cached, *result);
                    Publish(result);
                    return true;
                }
            }
        }
        const int64_t read_us = esp_timer_get_time() - t_read0;
        if (stop.load()) return true;

        const int64_t t_img0 = esp_timer_get_time();
        if (request.show_images) DecodeChapterImages(client, uid, *chapter, result->chapter_images);
        const int64_t img_us = esp_timer_get_time() - t_img0;
        if (stop.load()) return true;

        result->catalog = cached;
        result->chapter = chapter;
        result->stored = stored;
        result->epub_ready = from_epub;
        result->epub_path = epub_path;
        result->scanned = false;
        result->fast_opened = true;
        result->fast_open_index = target_idx;
        result->fast_open_cloud = use_cloud;
        result->message = source_label;
        result->perf_src = perf_src;
        result->svc_init_us = init_us;
        result->svc_mark_us = mark_us;
        result->svc_toc_us = toc_us;
        result->svc_read_us = read_us;
        result->svc_img_us = img_us;
        if (stored) result->stored_uids.push_back(uid);
        if (target_idx + 1 < cached->size()) {
            const int next_uid = cached->at(target_idx + 1).uid;
            SdAccessTransaction access;
            if (access && ChapterFileExists(request.book, next_uid)) {
                result->stored_uids.push_back(next_uid);
                std::sort(result->stored_uids.begin(), result->stored_uids.end());
            }
        }
        const int64_t total_us = esp_timer_get_time() - t_worker_start_us;
        ESP_LOGI(kPerfTag,
                 "open_svc fast=1 hit=%d book=%s uid=%d src=%s total=%lldms init=%lldms mark=%lldms toc=%lldms read=%lldms img=%lldms net=%lldms chs=%u imgs=%u/%u bytes=%u stk=%u",
                 local_hit ? 1 : 0, request.book.id.c_str(), uid, perf_src,
                 static_cast<long long>(total_us / 1000), static_cast<long long>(init_us / 1000),
                 static_cast<long long>(mark_us / 1000), static_cast<long long>(toc_us / 1000),
                 static_cast<long long>(read_us / 1000), static_cast<long long>(img_us / 1000),
                 static_cast<long long>(net_us / 1000), unsigned(cached->size()),
                 unsigned(result->chapter_images.size()), unsigned(chapter->images.size()),
                 unsigned(chapter->text.size()), unsigned(uxTaskGetStackHighWaterMark(nullptr)));
        Publish(result);
        return true;
    }

    template <class Rows>
    __attribute__((noinline)) void Sync(wr_client_t* client, const std::string& path,
                                        std::shared_ptr<const Rows> preloaded = nullptr, int64_t pre_init_us = 0,
                                        int64_t pre_mark_us = 0, int64_t pre_toc_us = 0) {
        constexpr bool shelf = std::is_same_v<Rows, Shelf>;
        auto result = Status("", false);
        int64_t load_us = pre_toc_us;
        int64_t scan1_us = 0;
        std::shared_ptr<const Rows> cached_const;
        std::shared_ptr<Rows> cached_mut;
        bool found = false;
        if (preloaded) {
            cached_const = std::move(preloaded);
            found = true;
        } else {
            const int64_t t_load0 = esp_timer_get_time();
            if constexpr (!shelf) {
                cached_const = LookupTocCache(account, BookTag(request.book), mount);
                found = cached_const != nullptr;
            }
            if (!found) {
                cached_mut = std::make_shared<Rows>();
                found = Load(path, *cached_mut);
                if (found) {
                    cached_const = cached_mut;
                    if constexpr (!shelf) StoreTocCache(account, BookTag(request.book), mount, cached_const);
                }
            }
            load_us = esp_timer_get_time() - t_load0;
        }
        if constexpr (!shelf) {
            if (found) {
                const int64_t t_s0 = esp_timer_get_time();
                Scan(client, *cached_const, *result);
                scan1_us = esp_timer_get_time() - t_s0;
            }
        }
        if (found) {
            if constexpr (shelf) {
                result->shelf = cached_mut;
                LoadPositions(*result);
                if (reader_flags >= 0 && (reader_flags & kSortDefault) == 0) {
                    SortShelfByRecency(*cached_mut, result->positions);
                }
                LoadPageCovers(client, *cached_mut, request.first, request.count ? request.count : 5,
                               false, result->covers);
            } else {
                result->catalog = cached_const;
                result->online = Board::GetInstance().IsNetworkReady();
                result->svc_init_us = pre_init_us;
                result->svc_mark_us = pre_mark_us;
                result->svc_toc_us = load_us;
                ESP_LOGI(kPerfTag,
                         "open_svc fast=%d hit=0 stage=local book=%s found=1 total=%lldms init=%lldms mark=%lldms toc=%lldms scan=%lldms chs=%u stored=%u stk=%u",
                         request.fast_open ? 1 : 0, request.book.id.c_str(),
                         static_cast<long long>((esp_timer_get_time() - t_worker_start_us) / 1000),
                         static_cast<long long>(pre_init_us / 1000), static_cast<long long>(pre_mark_us / 1000),
                         static_cast<long long>(load_us / 1000), static_cast<long long>(scan1_us / 1000),
                         unsigned(cached_const->size()), unsigned(result->stored_uids.size()),
                         unsigned(uxTaskGetStackHighWaterMark(nullptr)));
            }
            result->message = "本地缓存 · 正在同步";
            Publish(result);
        }
        if (stop.load()) return;
        auto final = std::make_shared<Result>(*result);
        final->done = true;
        if (request.local_only) {
            final->online = false;
            final->message = found ? "本地目录" : "本地目录不可用";
            Publish(final);
            return;
        }
        PowerNeedHold network(PowerNeed::ForegroundNetwork);
        const int64_t t_net0 = esp_timer_get_time();
        if (!Connected()) {
            final->online = false;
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
            final->online = true;
            const bool saved_ok = Store(path, *rows);
            if constexpr (shelf) {
                final->shelf = rows;
                LoadPositions(*final);
                if (reader_flags >= 0 && (reader_flags & kSortDefault) == 0) {
                    SortShelfByRecency(*rows, final->positions);
                }
                final->covers.clear();
                LoadPageCovers(client, *rows, request.first, request.count ? request.count : 5,
                               false, final->covers);
                unsigned progress_count = 0;
                for (const auto& item : *rows) if (item.cloud_uid > 0) ++progress_count;
                ESP_LOGI(kTag, "shelf cloud positions=%u", progress_count);
            } else {
                if (saved_ok) SaveBookMeta(client, request.book);
                StoreTocCache(account, BookTag(request.book), mount, rows);
                final->catalog = rows;
                final->stored_uids.clear();
                final->offline_uids.clear();
                final->scanned = final->epub_ready = false;
                final->epub_path.clear();
                final->cache_bytes = 0;
                const int64_t t_s2 = esp_timer_get_time();
                Scan(client, *rows, *final);
                const int64_t scan2_us = esp_timer_get_time() - t_s2;
                if (!stop.load()) {
                    const auto progress_rc = LoadProgress(client, *final);
                    if (progress_rc == WR_ERR_AUTH_EXPIRED || progress_rc == WR_ERR_NOT_LOGGED_IN) {
                        account.clear();
                        name.clear();
                        Publish(Status(Explain(progress_rc)));
                        return;
                    }
                }
                const int64_t net_us = esp_timer_get_time() - t_net0 - scan2_us;
                ESP_LOGI(kPerfTag,
                         "open_svc fast=%d hit=0 stage=online book=%s total=%lldms toc=%lldms scan=%lldms net=%lldms chs=%u stored=%u stk=%u",
                         request.fast_open ? 1 : 0, request.book.id.c_str(),
                         static_cast<long long>((esp_timer_get_time() - t_worker_start_us) / 1000),
                         static_cast<long long>(load_us / 1000),
                         static_cast<long long>((scan1_us + scan2_us) / 1000),
                         static_cast<long long>(net_us / 1000),
                         unsigned(rows->size()), unsigned(final->stored_uids.size()),
                         unsigned(uxTaskGetStackHighWaterMark(nullptr)));
            }
            final->message = saved_ok ? "已同步 · 已缓存" : "已同步 · 未能写入 SD 卡";
            if constexpr (shelf) {
                if (migration_pending) final->message = "旧数据迁移未完成，已保留待重试";
            }
        } else if (!wr_client_is_logged_in(client) || rc == WR_ERR_AUTH_EXPIRED) {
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

    __attribute__((noinline)) void DecodeChapterImages(wr_client_t* client, int uid, ChapterText& chapter, std::vector<Picture>& out) {
        if (chapter.images.empty() || stop.load()) return;
        auto wb = std::make_unique<wr_book_t>();
        FillWrBook(request.book, *wb);
        size_t total_pixels = 0;
        const size_t limit = std::min(chapter.images.size(), kMaxDecodedChapterImages);
        for (size_t i = 0; i < limit && !stop.load(); ++i) {
            auto& img = chapter.images[i];
            if (img.key.empty() || img.origin == ImageOrigin::None) continue;
            ByteCollector collector{{}, kMaxChapterImageBytes};
            wr_err_t rc = WR_ERR_STORAGE;
            {
                SdAccessTransaction access;
                ClientCacheScope cache(*this, client);
                if (!access || !cache) break;
                if (img.origin == ImageOrigin::Epub) {
                    rc = wr_epub_read_image(client, wb.get(), img.key.c_str(), ByteCollector::Append, &collector);
                } else if (img.origin == ImageOrigin::Offline) {
                    rc = wr_offline_read_image(client, wb.get(), uid, img.key.c_str(), ByteCollector::Append, &collector);
                } else {
                    rc = wr_image_read(client, img.key.c_str(), ByteCollector::Append, &collector);
                }
            }
            if (rc != WR_OK || collector.data.empty() || stop.load()) continue;
            ParseImageDimensions(collector.data.data(), collector.data.size(), img.width, img.height);
            if (total_pixels >= kMaxChapterImagePixels) continue;
            const int max_w = img.is_inline ? 96 : 620;
            const int max_h = img.is_inline ? 72 : 560;
            auto decoded = std::make_shared<RasterImage>();
            if (DecodeImageToL8(collector.data.data(), collector.data.size(), max_w, max_h,
                                *decoded, Cancelled, this) && !decoded->empty()) {
                if (img.width <= 0 || img.height <= 0) {
                    img.width = decoded->width;
                    img.height = decoded->height;
                }
                total_pixels += size_t(decoded->width) * size_t(decoded->height);
                out.push_back(Picture{i, {}, std::move(decoded)});
            }
        }
    }

    void Read(wr_client_t* client, int64_t init_us) {
        if (request.action == Action::Prefetch &&
            heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) < 2 * 1024 * 1024) {
            Publish(Status("内存不足"));
            return;
        }
        const int uid = request.chapter.uid >= 0 ? request.chapter.uid : request.uid;
        if (uid < 0 || request.book.format == WR_FORMAT_PDF) {
            Publish(Status("暂不支持该章节格式"));
            return;
        }
        Chapter ch = request.chapter;
        ch.uid = uid;
        auto chapter = std::make_shared<ChapterText>();
        bool stored = false;
        const char* source_label = "本地缓存";
        const char* perf_src = "online";
        bool from_epub = false;
        std::string epub_path;

        // Prefer existing illustrations over WRT when both are available.
        const int64_t t_read0 = esp_timer_get_time();
        const bool local = TryReadLocalChapter(client, uid, *chapter, source_label, perf_src, from_epub, epub_path);
        if (local) stored = true;
        wr_err_t wrc_rc = WR_OK;
        if (!local) {
            if (stop.load()) return;
            // Speculation must not wake Wi-Fi or request a paid chapter on its own.
            if (request.action == Action::Prefetch &&
                (ch.paid || !Board::GetInstance().IsNetworkReady() || !EnsureFolder())) {
                Publish(Status("本章未预载"));
                return;
            }
            PowerNeedHold network(PowerNeed::ForegroundNetwork);
            if (!Connected()) {
                Publish(Status("本章未缓存，请联网后再试"));
                return;
            }
            const wr_err_t rc = FetchOnlineChapter(client, ch, *chapter, stored, source_label, perf_src, wrc_rc);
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
        }
        const int64_t read_us = esp_timer_get_time() - t_read0;
        auto result = Status(source_label);
        result->stored = stored;
        result->perf_src = perf_src;
        result->svc_init_us = init_us;
        result->svc_read_us = read_us;
        const int64_t t_img0 = esp_timer_get_time();
        if (request.show_images) DecodeChapterImages(client, uid, *chapter, result->chapter_images);
        const int64_t img_us = esp_timer_get_time() - t_img0;
        result->svc_img_us = img_us;
        if (stop.load()) return;
        result->chapter = chapter;
        ESP_LOGI(kTag, "chapter source=%s imgs=%u notes=%u", local ? "sd" : "online",
                 unsigned(result->chapter_images.size()), unsigned(chapter->footnotes.size()));
        if (request.action == Action::Read) {
            const int64_t total_us = esp_timer_get_time() - t_worker_start_us;
            ESP_LOGI(kPerfTag,
                     "read_svc book=%s uid=%d src=%s wrc_rc=%d total=%lldms init=%lldms read=%lldms img=%lldms imgs=%u/%u bytes=%u stk=%u",
                     request.book.id.c_str(), uid, perf_src, int(wrc_rc),
                     static_cast<long long>(total_us / 1000), static_cast<long long>(init_us / 1000),
                     static_cast<long long>(read_us / 1000), static_cast<long long>(img_us / 1000),
                     unsigned(result->chapter_images.size()), unsigned(chapter->images.size()),
                     unsigned(chapter->text.size()), unsigned(uxTaskGetStackHighWaterMark(nullptr)));
        }
        Publish(result);
    }

    // Only a local full chapter (.epub / .wrc / .wrz) or a successful offline
    // raw package download may produce verified text. Never promote previews.
    // Retry a failed transfer once on the same offline endpoint. Never
    // retry a permission, account, storage or cancellation error.
    wr_err_t SavePackage(wr_client_t* client, const wr_book_t& wb, const wr_chapter_t& chapter) {
        auto rc = wr_raw_chapter_save(client, &wb, &chapter);
        if ((rc == WR_ERR_HTTP || rc == WR_ERR_ARCHIVE) && MediaReady() && ProgressOnline()) {
            vTaskDelay(pdMS_TO_TICKS(350));
            if (!MediaReady()) return WR_ERR_ABORTED;
            rc = wr_raw_chapter_save(client, &wb, &chapter);
        }
        if (rc != WR_OK) ESP_LOGW(kTag, "offline package failed rc=%d", int(rc));
        return rc;
    }

    __attribute__((noinline)) wr_err_t CacheWrt(wr_client_t* client, const wr_book_t& wb,
                                               const Chapter& ch, bool epub_ready) {
        const auto path = WrtFilePath(request.book, ch.uid);
        const auto wrc = WrcFilePath(request.book, ch.uid);
        const auto wrz = WrzFilePath(request.book, ch.uid);
        if (path.empty() || wrc.empty() || wrz.empty()) return WR_ERR_INVALID_ARG;
        SdAccessTransaction access;
        ClientCacheScope cache(*this, client);
        if (!access || !cache || !MediaReady()) return WR_ERR_STORAGE;
        ChapterText text;
        wr_err_t rc = WR_ERR_ARCHIVE;
        if (epub_ready) rc = ReadLocalEpubChapter(client, stop, request.book, ch.uid, text);
        if (rc != WR_OK && FileExists(wrc) && MediaReady())
            rc = ReadOfflineChapter(client, stop, request.book, ch.uid, text);
        auto read_from_wrz = [&]() -> wr_err_t {
            auto on_text = [](const uint8_t* data, size_t n, void* ctx) noexcept -> bool {
                auto* out = static_cast<std::string*>(ctx);
                if (n > kMaxTextBytes - out->size()) return false;
                try {
                    out->append(reinterpret_cast<const char*>(data), n);
                    return true;
                } catch (const std::bad_alloc&) {
                    return false;
                }
            };
            text = {};
            wr_err_t trc = wr_raw_chapter_read_text(client, &wb, ch.uid, on_text, &text.text);
            if (trc == WR_OK) NormalizeText(text.text);
            return trc;
        };
        if (rc != WR_OK && FileExists(wrz) && MediaReady()) {
            rc = read_from_wrz();
        }
        if (rc != WR_OK && MediaReady() && !request.local_only) {
            if (!Board::GetInstance().IsNetworkReady()) return WR_ERR_HTTP;
            auto wch = std::make_unique<wr_chapter_t>();
            FillWrChapter(ch, *wch);
            rc = SavePackage(client, wb, *wch);
            if (rc == WR_OK && MediaReady()) rc = read_from_wrz();
        }
        if (rc != WR_OK) return rc;
        if (text.text.empty()) return WR_ERR_ARCHIVE;
        if (!Store(path, text) || !MediaReady() || !ConfirmWrt(path, ch.uid, text)) return WR_ERR_STORAGE;
        return WR_OK;
    }

    void CacheChapters(wr_client_t* client) {
        if (!request.catalog || request.catalog->empty() || request.book.format == WR_FORMAT_PDF) {
            Publish(Status("当前书籍不支持批量缓存"));
            return;
        }
        if (request.mount != mount) {
            Publish(Status("存储卡已变化，请重新打开"));
            return;
        }
        auto state = Status("");
        const auto& chapters = *request.catalog;
        if (!EnsureFolder() || !Scan(client, chapters, *state, true)) {
            Publish(Status("无法读取缓存，请检查 SD 卡"));
            return;
        }
        const bool wrt = request.cache_wrt;
        const auto& stored_uids = wrt ? state->wrt_uids : state->offline_uids;
        auto todo = MissingChapters(chapters, stored_uids, request.first, request.count);
        if (request.repair) {
            const auto& ids = state->repair_uids;
            todo.erase(std::remove_if(todo.begin(), todo.end(), [&](size_t i) {
                return !std::binary_search(ids.begin(), ids.end(), chapters[i].uid);
            }), todo.end());
        }
        size_t need_network = 0;
        if (wrt && request.local_only && !state->epub_ready) {
            const auto& sources = state->offline_uids;
            const size_t missing = todo.size();
            todo.erase(std::remove_if(todo.begin(), todo.end(), [&](size_t i) {
                return !std::binary_search(sources.begin(), sources.end(), chapters[i].uid);
            }), todo.end());
            need_network = missing - todo.size();
        }
        ESP_LOGI(kTag, "batch plan repair=%d local_only=%d todo=%u network_required=%u",
                 request.repair, request.local_only, unsigned(todo.size()), unsigned(need_network));
        if ((!wrt && state->epub_ready) || todo.empty()) {
            state->message = need_network ? "剩余章节需联网后继续" : "目标章节均已缓存";
            Publish(state);
            return;
        }
        if (state->free_bytes < 64 * 1024 || (!wrt && !Connected())) {
            state->message = state->free_bytes < 64 * 1024 ? "空间不足，请先清理缓存" : "网络不可用，请联网后重试";
            state->retry = true;
            Publish(state);
            return;
        }

        auto wb = std::make_unique<wr_book_t>();
        FillWrBook(request.book, *wb);
        std::vector<int> declined;
        const auto progress = RunBatch(chapters, todo, stop, [&](const Chapter& ch, const BatchProgress& p) {
            auto r = Status("", false);
            r->message = std::string(wrt ? "正在保存 WRT " : "正在缓存 ") + std::to_string(p.Done() + 1) +
                         " / " + std::to_string(todo.size()) + " · " + ch.title;
            r->progress_done = p.Done();
            r->progress_total = todo.size();
            r->stored_count = stored_uids.size() + p.saved;
            r->restriction_note = p.RestrictionNote();
            Publish(r);
            if (!MediaReady()) return WR_ERR_STORAGE;
            auto record = [&](wr_err_t rc) {
                if (rc == WR_ERR_NEED_PAY || rc == WR_ERR_CRYPTO) declined.push_back(ch.uid);
                return rc;
            };
            if (wrt) return record(CacheWrt(client, *wb, ch, state->epub_ready));
            auto wch = std::make_unique<wr_chapter_t>();
            FillWrChapter(ch, *wch);
            wr_err_t rc;
            {
                SdAccessTransaction access;
                ClientCacheScope cache(*this, client);
                if (!access || !cache) return WR_ERR_STORAGE;
                rc = SavePackage(client, *wb, *wch);
                // Save original server package (.wrz); lazily unpack into .wrc/.wrt on read.
                if (rc == WR_OK && !stop.load()) {
                    uint32_t bytes = 0, crc = 0;
                    rc = wr_raw_chapter_stat(client, wb.get(), ch.uid, &bytes, &crc);
                    if (rc == WR_OK && !bytes) rc = WR_ERR_STORAGE;
                }
            }
            return record(rc);
        });
        if (stop.load()) return;
        std::sort(declined.begin(), declined.end());
        ESP_LOGI(kTag, "batch saved=%u skipped=%u failed=%u error=%d format=%s restricted=%u first=%u",
                 unsigned(progress.saved), unsigned(progress.skipped), unsigned(progress.failed),
                 int(progress.error), wrt ? "wrt" : "wrz", unsigned(progress.restricted),
                 unsigned(progress.first_restricted));
        if (progress.error == WR_ERR_AUTH_EXPIRED || progress.error == WR_ERR_NOT_LOGGED_IN) {
            wr_client_logout_local(client);
            account.clear();
            name.clear();
            Publish(Status(Explain(progress.error)));
            return;
        }
        auto r = Status("");
        r->progress_done = progress.Done();
        r->progress_total = todo.size();
        r->retry = progress.failed || progress.error != WR_OK;
        r->restriction_note = progress.RestrictionNote();
        r->message = progress.error == WR_OK ? progress.Summary() : Explain(progress.error);
        if (!Scan(client, chapters, *r, true, declined)) {
            r->message = "请重新检查 SD 卡";
        } else if (wrt) {
            ESP_LOGI(kTag, "WRT verified=%u total=%u", unsigned(r->wrt_uids.size()), unsigned(chapters.size()));
            if (request.repair && r->repair_uids.empty() && !r->health.restricted && !r->health.bad_epub &&
                progress.error == WR_OK && !progress.failed && !progress.skipped) {
                r->message = "修复完成，已复检全书";
            } else if (r->wrt_uids.size() == chapters.size()) {
                r->message = "全书已保存为 WRT 纯文本";
            } else if (need_network && progress.error == WR_OK) {
                r->message += "，" + std::to_string(need_network) + " 章需联网";
            } else if (!progress.failed && !progress.skipped && progress.error == WR_OK) {
                r->message = "部分章节未通过校验，请重试";
                r->retry = true;
            }
        }
        Publish(r);
    }

    void BuildEpub(wr_client_t* client) {
        if (!request.catalog || request.catalog->empty() || request.book.format == WR_FORMAT_PDF) {
            Publish(Status("当前书籍不支持生成 EPUB"));
            return;
        }
        if (!Connected()) {
            Publish(Status("请先连接 Wi-Fi 后再生成 EPUB"));
            return;
        }
        const auto& chapters = *request.catalog;
        auto wb = std::make_unique<wr_book_t>();
        FillWrBook(request.book, *wb);

        wr_epub_writer_t* writer = nullptr;
        size_t restricted_chapter = 0;
        wr_err_t rc = WR_ERR_STORAGE;
        {
            SdAccessTransaction access;
            ClientCacheScope cache(*this, client);
            if (!access || !cache) {
                Publish(Status("未能写入 SD 卡"));
                return;
            }
            rc = wr_epub_begin(client, wb.get(), chapters.size(), &writer);
            if (rc == WR_OK) {
                auto wch = std::make_unique<wr_chapter_t>();
                for (size_t i = 0; i < chapters.size() && !stop.load() && MediaReady(); ++i) {
                    const auto& ch = chapters[i];
                    auto prog = Status(("正在打包 EPUB " + std::to_string(i + 1) + " / " +
                                        std::to_string(chapters.size()) + " · " + ch.title).c_str(), false);
                    prog->online = true;
                    prog->progress_done = i;
                    prog->progress_total = chapters.size();
                    Publish(prog);

                    FillWrChapter(ch, *wch);
                    rc = wr_epub_add(writer, wch.get());
                    if (rc == WR_ERR_CRYPTO) restricted_chapter = i + 1;
                    if (rc != WR_OK) break;
                }
                if (stop.load() || !MediaReady()) {
                    wr_epub_abort(writer);
                    writer = nullptr;
                    return;
                }
                if (rc == WR_OK) {
                    auto prog = Status("正在校验并写入 EPUB...", false);
                    prog->online = true;
                    prog->progress_done = chapters.size();
                    prog->progress_total = chapters.size();
                    Publish(prog);
                    rc = wr_epub_finish(writer);
                    writer = nullptr;
                } else {
                    wr_epub_abort(writer);
                    writer = nullptr;
                }
            }
        }
        if (stop.load()) return;
        if (rc == WR_ERR_AUTH_EXPIRED || rc == WR_ERR_NOT_LOGGED_IN) {
            wr_client_logout_local(client);
            account.clear();
            name.clear();
            Publish(Status(Explain(rc)));
            return;
        }
        auto result = Status(rc == WR_OK ? "完整 EPUB 已生成" : Explain(rc));
        if (restricted_chapter) {
            result->message = "目录第 " + std::to_string(restricted_chapter) + " 章受限，未生成完整 EPUB";
        }
        result->online = true;
        if (request.catalog) Scan(client, *request.catalog, *result, true);
        Publish(result);
    }

    void ExportEpub(wr_client_t* client) {
        std::string src_path;
        std::string dst_path;
        bool ok = false;
        {
            SdAccessTransaction access;
            ClientCacheScope cache(*this, client);
            if (!access || !cache) {
                Publish(Status("SD 卡不可用"));
                return;
            }
            auto wb = std::make_unique<wr_book_t>();
            FillWrBook(request.book, *wb);
            auto path_buf = std::make_unique<char[]>(640);
            if (wr_epub_path(client, wb.get(), path_buf.get(), 640) != WR_OK) {
                Publish(Status("请先生成完整 EPUB"));
                return;
            }
            src_path = path_buf.get();
            if (!SdEnsureDir(SD_PATH_BOOKS)) {
                Publish(Status("无法访问本机书库目录"));
                return;
            }
            dst_path = std::string(SD_PATH_BOOKS) + "/" + SafeFileName(request.book.title, request.book.id) + ".epub";
            const std::string tmp_path = dst_path + ".tmp";
            File in(std::fopen(src_path.c_str(), "rb"), std::fclose);
            File out(in ? std::fopen(tmp_path.c_str(), "wb") : nullptr, std::fclose);
            auto buf = std::make_unique<uint8_t[]>(8192);
            if (in && out && buf) {
                ok = true;
                size_t n = 0;
                while (!stop.load() && MediaReady() && (n = std::fread(buf.get(), 1, 8192, in.get())) > 0) {
                    if (std::fwrite(buf.get(), 1, n, out.get()) != n) {
                        ok = false;
                        break;
                    }
                }
                if (stop.load() || !MediaReady() || std::ferror(in.get()) || std::ferror(out.get()) ||
                    std::fflush(out.get()) || fsync(fileno(out.get()))) {
                    ok = false;
                }
                if (std::fclose(out.release())) ok = false;
                if (ok) ok = SdCommitFile(tmp_path, dst_path, true, "") == SdCommitResult::Ok;
                if (!ok) unlink(tmp_path.c_str());
            } else {
                out.reset();
                unlink(tmp_path.c_str());
            }
        }
        if (stop.load()) return;
        if (ok) InvalidateBookLibraryCache();
        auto result = Status(ok ? "已导出到本机书库" : "导出 EPUB 失败");
        result->online = Board::GetInstance().IsNetworkReady();
        if (request.catalog) Scan(client, *request.catalog, *result, true);
        if (ok) result->exported_path = dst_path;
        Publish(result);
    }

    void Covers(wr_client_t* client) {
        auto result = Status("");
        if (!request.shelf) { Publish(result); return; }
        LoadPageCovers(client, *request.shelf, request.first, request.count, true, result->covers);
        Publish(result);
    }

    void Run() {
        t_worker_start_us = esp_timer_get_time();
        std::optional<PowerCpuWorkHold> cpu_work;
        if (request.action != Action::Prefetch && request.action != Action::Login) cpu_work.emplace();
        mount = SdAccessMountGeneration();
        EnsureLegacyMigrated(mount);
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
            ++upload_epoch;
            ClearTocCache();
            wr_client_logout_local(client.get());
            char buf[WR_MAX_TOKEN_LEN] = {};
            bool failed = false;
            for (const char* key : {"vid", "access_token", "refresh_token", "user_name"}) {
                if (hal.kv_get(hal.ctx, key, buf, sizeof(buf)) && *buf) failed = true;
            }
            Publish(Status(failed ? "清除会话失败，请重新进入后重试" : "已退出登录，SD 卡缓存保留"));
            return;
        }
        const bool defer_network_hold =
            request.action == Action::Library || request.action == Action::Inspect ||
            request.action == Action::Remove || request.action == Action::ExportEpub ||
            request.action == Action::Read || request.action == Action::Prefetch ||
            request.action == Action::Catalog ||
            (request.action == Action::CacheChapters && request.local_only);
        std::optional<PowerNeedHold> network;
        if (!defer_network_hold) network.emplace(PowerNeed::ForegroundNetwork);
        FirmwareMemoryDemand demand(512 * 1024);
        if (!wr_client_is_logged_in(client.get())) {
            if (request.action != Action::Login) {
                Publish(Status("首次登录请使用微信扫码"));
                return;
            }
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
        if (request.action == Action::Open || request.action == Action::Login || request.action == Action::Refresh) {
            Settings reader_settings("reader", false);
            constexpr int kFlagsMask = kPrefetch | kFooter | kOpenCatalog | kSortDefault | kNoAutoUpload;
            reader_flags = reader_settings.GetInt("wr_flags", kPrefetch) & kFlagsMask;
            const int stored_mode = reader_settings.GetInt("wr_font_mode", 0);
            font_mode = (stored_mode == 25 || stored_mode == 30) ? stored_mode : 0;
        }
        if (account.empty() || (!request.account.empty() && account != request.account)) {
            account.clear();
            Publish(Status("账号已变化，请重新进入"));
            return;
        }
        failure->account = account;
        failure->signed_in = true;
        failure->name = name;
        EnsureLayoutV2(client.get());
        const int64_t init_us = esp_timer_get_time() - t_worker_start_us;
        if (request.action == Action::Progress || request.action == Action::Handoff) {
            Progress(client.get());
        } else if (request.action == Action::Library) {
            Library(client.get());
        } else if (request.action == Action::Inspect || request.action == Action::Remove) {
            Inspect(client.get());
        } else if (request.action == Action::Covers) {
            Covers(client.get());
        } else if (request.action == Action::CacheChapters) {
            CacheChapters(client.get());
        } else if (request.action == Action::BuildEpub) {
            BuildEpub(client.get());
        } else if (request.action == Action::ExportEpub) {
            ExportEpub(client.get());
        } else if (request.action == Action::Catalog || request.action == Action::Read ||
                   request.action == Action::Prefetch) {
            const auto tag = BookTag(request.book);
            if (tag.empty()) {
                Publish(Status("无法读取书籍标识"));
                return;
            }
            if (request.action == Action::Read || request.action == Action::Prefetch) {
                Read(client.get(), init_us);
            } else {
                const int64_t t_mark0 = esp_timer_get_time();
                {
                    std::lock_guard<std::mutex> lock(position_mutex);
                    LoadMark(request.book, position, sync);
                }
                const int64_t mark_us = esp_timer_get_time() - t_mark0;
                std::shared_ptr<const Catalog> preloaded;
                int64_t toc_us = 0;
                if (request.fast_open && !request.local_only &&
                    TryFastOpen(client.get(), tag, init_us, mark_us, preloaded, toc_us)) {
                    return;
                }
                Sync<Catalog>(client.get(), TocPath(request.book),
                              std::move(preloaded), init_us, mark_us, toc_us);
            }
        } else {
            if (request.action == Action::Login) Publish(Status("登录成功，正在同步书架", false));
            Sync<Shelf>(client.get(), ShelfPath());
        }
    }
};

std::shared_ptr<Job> current;
}  // namespace

SaveTicket SavePosition(const std::string& account, const Book& book, SyncRecord record, SaveMode mode) try {
    if (account.size() != 32 || account.find_first_not_of("0123456789abcdef") != std::string::npos ||
        book.id.empty() || record.local.uid < 0) return {};
    auto ticket = std::make_shared<std::atomic<SaveState>>(SaveState::Pending);
    const auto mount = SdAccessMountGeneration();
    // Never attach this write to current. Back or a new chapter cancels only the read.
    if (!TaskExecutor::Schedule([ticket, account, book, mount, record, mode] {
        bool ok = false;
        try {
            EnsureLegacyMigrated(mount);
            Job job;
            job.mount = mount;
            job.account = account;
            ok = !BookTag(book).empty() && job.SaveMark(book, record, mode);
        } catch (const std::bad_alloc&) {}
        ticket->store(ok ? SaveState::Saved : SaveState::Failed);
        if (!ok) ESP_LOGW(kTag, "position save failed");
    }, TaskDomain::Storage)) return {};
    return ticket;
} catch (const std::bad_alloc&) {
    return {};
}

void SaveFontMode(int mode) try {
    const int normalized = (mode == 25 || mode == 30) ? mode : 0;
    TaskExecutor::Schedule([normalized] {
        Settings reader_settings("reader", true);
        reader_settings.SetInt("wr_font_mode", normalized);
        reader_settings.Commit();
    }, TaskDomain::Storage);
} catch (const std::bad_alloc&) {}

void SaveReaderFlags(int flags) try {
    TaskExecutor::Schedule([flags] {
        Settings reader_settings("reader", true);
        reader_settings.SetInt("wr_flags", flags);
        reader_settings.Commit();
    }, TaskDomain::Storage);
} catch (const std::bad_alloc&) {}

void CancelUploads() {
    ++upload_epoch;
    {
        std::lock_guard<std::mutex> lock(upload_notice_mutex);
        upload_notices.clear();
    }
    {
        std::lock_guard<std::mutex> lock(check_notice_mutex);
        has_check_notice = false;
    }
    std::lock_guard<std::mutex> lock(upload_sock_mutex);
    if (upload_socket >= 0) shutdown(upload_socket, SHUT_RDWR);
}

bool TakeUploadNotice(UploadNotice& out) {
    std::lock_guard<std::mutex> lock(upload_notice_mutex);
    if (upload_notices.empty()) return false;
    out = std::move(upload_notices.front());
    upload_notices.pop_front();
    return true;
}

bool TakeCloudCheckNotice(CloudCheckNotice& out) {
    std::lock_guard<std::mutex> lock(check_notice_mutex);
    if (!has_check_notice) return false;
    out = std::move(pending_check_notice);
    pending_check_notice = {};
    has_check_notice = false;
    return true;
}

namespace {
template<class Work>
void WithSession(const std::string& account, unsigned epoch, Work work) {
    if (epoch != upload_epoch.load() || !ProgressOnline()) return;
    PowerNeedHold network(PowerNeed::ForegroundNetwork);
    FirmwareMemoryDemand demand(128 * 1024);
    wr_hal_esp32_cfg_t cfg{};
    cfg.nvs_namespace = "weread";
    cfg.use_psram = true;
    cfg.request_ctx = &epoch;
    cfg.cancelled = [](void* ctx) { return upload_epoch.load() != *static_cast<unsigned*>(ctx); };
    cfg.socket_changed = [](void*, int fd) {
        std::lock_guard<std::mutex> lock(upload_sock_mutex);
        upload_socket = fd;
    };
    Port port(wr_hal_esp32_create(&cfg), wr_hal_esp32_destroy);
    if (!port) return;
    wr_hal_t hal{};
    wr_hal_esp32_fill(port.get(), &hal);
    hal.malloc_fn = Allocate;
    hal.realloc_fn = Resize;
    wr_config_t config{};
    config.timeout_ms = 6000;
    Client client(wr_client_create(&hal, &config), wr_client_destroy);
    if (!client || !wr_client_is_logged_in(client.get())) return;
    wr_session_t session{};
    wr_client_get_session(client.get(), &session);
    if (Key(session.vid) != account) return;

    if (epoch == upload_epoch.load()) work(client.get());
}

void Drain(wr_client_t* client, const std::string& account, const Shelf& shelf, unsigned epoch, unsigned mount) {
    Job job;
    job.mount = mount;
    job.account = account;
    Job::Files files;
    scan_needed.store(false);
    if (!job.ListProgressFiles(files)) {
        scan_needed.store(true);
        return;
    }
    // Rotate the start point so an unavailable book cannot starve others.
    static size_t cursor = 0;
    for (size_t n = 0; n < shelf.size(); ++n) {
        const size_t index = (cursor + n) % shelf.size();
        const auto& book = shelf[index];
        const auto tag = BookTag(book);
        const auto name = tag + ".wrq";
        if (tag.empty() || (!Job::Has(files, name) && !Job::Has(files, name + ".bak"))) continue;
        SyncRecord sent;
        {
            std::lock_guard<std::mutex> lock(position_mutex);
            Position p;
            if (!job.LoadMark(book, p, sent) || !sent.pending || sent.blocked) continue;
        }
        auto active = [&] { return epoch == upload_epoch.load() && job.MediaReady() && ProgressOnline(); };
        scan_needed.store(true);
        if (!active()) return;
        wr_progress_t observed{};
        wr_err_t rc = WR_OK;
        const auto tz = LocalTimeZoneOffset();
        const auto outcome = SyncOnce(client, book, sent, tz.c_str(), "",
            [&] { return active() && job.MatchesCard(book, sent, true) && active(); }, observed, rc);
        cursor = index + 1;
        if (!active()) return;
        const bool committed = job.FinishSync(book, sent, outcome, observed, true);
        ESP_LOGI(kTag, "sync result=%d rc=%d seq=%u committed=%d", int(outcome), int(rc),
                 unsigned(sent.local.sequence), int(committed));
        if (committed || outcome == SyncOutcome::Unverified || outcome == SyncOutcome::Retry) {
            std::lock_guard<std::mutex> lock(upload_notice_mutex);
            if (upload_notices.size() >= 16) upload_notices.pop_front();
            upload_notices.push_back({account, book.id, book.version, sent.local, observed, outcome});
        }
        // One network operation per task, so foreground reads get a turn.
        return;
    }
}
}  // namespace

bool ProgressOnline() { return Board::GetInstance().IsNetworkReady(); }

void CheckProgressAsync(const std::string& account, const Book& book) try {
    if (!ValidHexKey(account) || book.id.empty() || !ProgressOnline()) return;
    TaskExecutor::Schedule([account, book, epoch = upload_epoch.load()] {
        try {
            WithSession(account, epoch, [&](wr_client_t* client) {
                wr_progress_t cur{};
                if (wr_book_get_progress(client, book.id.c_str(), &cur) != WR_OK ||
                    epoch != upload_epoch.load()) return;
                std::lock_guard<std::mutex> lock(check_notice_mutex);
                pending_check_notice = {account, book.id, book.version, cur};
                has_check_notice = true;
                ESP_LOGI(kTag, "cloud-check=0 present=%d", int(cur.present));
            });
        } catch (const std::bad_alloc&) {}
    }, TaskDomain::WeRead);
} catch (const std::bad_alloc&) {}

bool DrainProgressAsync(const std::string& account, std::shared_ptr<const Shelf> shelf) try {
    if (!scan_needed.load()) return true;
    if (!ValidHexKey(account) || !shelf || shelf->empty() || !ProgressOnline() || draining.exchange(true))
        return false;
    if (TaskExecutor::Schedule([account, shelf, epoch = upload_epoch.load(), mount = SdAccessMountGeneration()] {
        try {
            WithSession(account, epoch, [&](wr_client_t* client) { Drain(client, account, *shelf, epoch, mount); });
        } catch (const std::bad_alloc&) { scan_needed.store(true); }
        draining.store(false);
    }, TaskDomain::WeRead)) return true;
    draining.store(false);
    return false;
} catch (const std::bad_alloc&) {
    draining.store(false);
    return false;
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

void SetWakeCallback(void (*cb)()) {
    wake_callback.store(cb, std::memory_order_release);
}

bool Start(Request request) try {
    Cancel();
    if (!request.t_submit_us) request.t_submit_us = esp_timer_get_time();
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
