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

std::string BookKey(const Book& book) {
    return Key(book.id + "|" + std::to_string(book.version));
}

std::string WrcKey(const Book& book, int uid) {
    wr_book_t wb{};
    FillWrBook(book, wb);
    char key[WR_IMAGE_KEY_LEN] = {};
    return wr_offline_key(&wb, uid, key) ? std::string(key) : std::string{};
}

std::string EpubKey(const Book& book) {
    wr_book_t wb{};
    FillWrBook(book, wb);
    char key[WR_IMAGE_KEY_LEN] = {};
    return wr_epub_key(&wb, key) ? std::string(key) : std::string{};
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
        case WR_ERR_CRYPTO: return "此书不支持离线保存";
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
        result->pending_sync = sync.pending;
        result->sync_conflict = sync.blocked;
        result->font_mode = font_mode;
        result->reader_flags = reader_flags;
        result->done = done;
        return result;
    }

    bool Connected() {
        auto& board = Board::GetInstance();
        if (request.action == Action::Prefetch) return board.IsNetworkReady() && !stop.load();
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
        if (account.empty() || !MediaReady()) return false;
#if CONFIG_METALIO_LINKUI
        if (SdEnsureDirectory(SD_PATH_SYSTEM) != 1) return false;
#endif
        return SdEnsureDir(SD_PATH_WEREAD) && SdEnsureDir(Folder().c_str());
    }

    bool PrepareClientCache(wr_client_t* client) const {
        return EnsureFolder() && wr_client_set_cache_dir(client, SD_PATH_WEREAD) == WR_OK;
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

    // Scan directory entries once per catalog: finds .wrt chapters, .wrc chapters and whole-book .epub.
    // Index the account folder once. Match exact names derived from the current
    // book version and catalog, never user-provided paths or wildcard prefixes.
    using Files = std::vector<std::string>;
    bool ListFiles(Files& files, bool positions_only = false) const {
        SdAccessTransaction access;
        if (!access || !MediaReady()) return false;
        std::unique_ptr<DIR, decltype(&closedir)> dir(opendir(Folder().c_str()), closedir);
        if (!dir) return false;
        while (MediaReady()) {
            errno = 0;
            auto* de = readdir(dir.get());
            if (!de) {
                if (errno) return false;
                std::sort(files.begin(), files.end());
                return true;
            }
            if (de->d_type == DT_DIR) continue;
            if (positions_only && std::strncmp(de->d_name, "pos-", 4)) continue;
            if (files.size() >= 32768) return false;
            files.emplace_back(de->d_name);
        }
        return false;
    }

    static bool Has(const Files& files, const std::string& name) {
        return std::binary_search(files.begin(), files.end(), name);
    }

    bool BookFiles(const Files& files, const Book& book, const Catalog& chapters,
                   Result& r, bool measure, Files* removable = nullptr) const {
        SdAccessTransaction access;
        const auto key = BookKey(book);
        if (!access || !MediaReady() || key.empty() || book.id.empty()) return false;
        const std::string folder = Folder() + "/";
        bool ok = true;
        auto match = [&](const std::string& name, bool epub = false) {
            if (!Has(files, name) || !MediaReady()) return false;
            if (measure || epub) {
                struct stat st{};
                const auto path = folder + name;
                if (stat(path.c_str(), &st) || !S_ISREG(st.st_mode)) {
                    ok = false;
                    return false;
                }
                if (removable) removable->push_back(path);
                if (st.st_size <= 0) return false;
                r.cache_bytes += st.st_size;
                if (epub) {
                    r.epub_ready = true;
                    r.epub_path = path;
                }
            }
            return true;
        };
        const auto epub = EpubKey(book);
        if (!epub.empty()) match(epub + ".epub", true);
        const std::string prefix = "ch-" + key + "-";
        for (const auto& ch : chapters) {
            if (!MediaReady()) return false;
            const auto plain = prefix + std::to_string(ch.uid) + ".wrt";
            const auto rich = WrcKey(book, ch.uid);
            bool exists = match(plain);
            if (match(plain + ".bak")) exists = true;
            if (!rich.empty() && match(rich + ".wrc")) {
                exists = true;
                r.offline_uids.push_back(ch.uid);
            }
            if (exists) r.stored_uids.push_back(ch.uid);
        }
        auto& offline = r.offline_uids;
        std::sort(offline.begin(), offline.end());
        offline.erase(std::unique(offline.begin(), offline.end()), offline.end());
        auto& ids = r.stored_uids;
        std::sort(ids.begin(), ids.end());
        ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
        r.scanned = ok && MediaReady();
        r.mount = mount;
        return r.scanned;
    }

    void Capacity(Result& r) const {
        uint64_t total = 0, free = 0;
        if (MediaReady() && esp_vfs_fat_info(SD_MOUNT_POINT, &total, &free) == ESP_OK) r.free_bytes = free;
    }

    bool Scan(const Catalog& chapters, Result& r, bool measure = false) const {
        Files files;
        if (measure) Capacity(r);
        return ListFiles(files) && BookFiles(files, request.book, chapters, r, measure);
    }

    void Inspect() {
        const bool remove = request.action == Action::Remove;
        auto result = Status("");
        if (!request.catalog || (remove && request.mount != mount)) {
            Publish(Status("存储卡已变化，请重新打开"));
            return;
        }
        bool ok = true;
        if (remove) {
            Files files, targets;
            Result checked;
            if (!ListFiles(files) || !BookFiles(files, request.book, *request.catalog, checked, true, &targets)) {
                Publish(Status("无法核对缓存，请检查 SD 卡"));
                return;
            }
            SdAccessTransaction access;
            for (const auto& path : targets) {
                if (!access || !MediaReady() || unlink(path.c_str()) != 0) {
                    ok = false;
                    break;
                }
            }
            result->message = ok ? "缓存已清除，阅读进度已保留" : "部分文件未清除，请重试";
        }
        if (!Scan(*request.catalog, *result, true)) result->message = "无法统计缓存，请检查 SD 卡";
        Publish(result);
    }

    void Library() {
        Files files;
        auto r = Status("");
        Capacity(*r);
        if (!request.shelf || !ListFiles(files)) {
            Publish(Status("无法读取缓存，请检查 SD 卡"));
            return;
        }
        bool incomplete = false;
        for (size_t i = 0; i < request.shelf->size() && MediaReady(); ++i) {
            const auto& book = request.shelf->at(i);
            const auto toc = "toc-" + BookKey(book) + ".jsonl";
            if (!Has(files, toc) && !Has(files, toc + ".bak")) continue;
            Catalog chapters;
            Result item;
            if (!Load(Folder() + "/" + toc, chapters) || !BookFiles(files, book, chapters, item, true)) {
                incomplete = true;
                continue;
            }
            if (!item.cache_bytes) continue;
            r->cache_bytes += item.cache_bytes;
            r->library.push_back({i, item.epub_ready ? chapters.size() : item.offline_uids.size(),
                                  chapters.size(), item.cache_bytes, item.epub_ready});
        }
        if (incomplete || !MediaReady()) r->message = "部分目录无法读取";
        Publish(r);
    }

    std::string MarkPath(const std::string& key) const { return Folder() + "/pos-" + key; }

    // Caller holds position_mutex. A committed queue record can be one save
    // ahead of WRP after power loss. Repair the bookmark before sending it.
    bool LoadMark(const std::string& key, Position& p, SyncRecord& record) const {
        const auto path = MarkPath(key);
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

    bool SaveMark(const std::string& key, SyncRecord next, SaveMode mode) const {
        std::lock_guard<std::mutex> lock(position_mutex);
        const auto path = MarkPath(key);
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

    bool MatchesCard(const std::string& key, const SyncRecord& sent, bool automatic) const {
        std::lock_guard<std::mutex> lock(position_mutex);
        Position p;
        SyncRecord disk;
        const auto path = MarkPath(key);
        if (!MediaReady() || !Load(path + ".wrp", p) || !SameAnchor(p, sent.local)) return false;
        if (!automatic) return true;
        if (!Load(path + ".wrq", disk) || !disk.pending || disk.blocked ||
            !SameAnchor(disk.local, p) || disk.units != sent.units) return false;
        // Charge elapsed time at most once across a lost response or reset.
        if (!disk.reading_time) return true;
        disk.reading_time = 0;
        return Store(path + ".wrq", disk);
    }

    bool FinishSync(const std::string& key, const SyncRecord& sent, SyncOutcome outcome,
                    const wr_progress_t& observed, bool automatic) const {
        std::lock_guard<std::mutex> lock(position_mutex);
        const auto path = MarkPath(key);
        Position p;
        SyncRecord disk;
        if (!LoadMark(key, p, disk)) return false;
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
        if (!ListFiles(files, true) || files.empty()) return;
        for (size_t i = 0; i < r.shelf->size() && MediaReady(); ++i) {
            const auto key = BookKey(r.shelf->at(i));
            const auto name = "pos-" + key + ".wrp";
            const auto queue = "pos-" + key + ".wrq";
            if (key.empty() || (!Has(files, name) && !Has(files, name + ".bak") &&
                                !Has(files, queue) && !Has(files, queue + ".bak"))) continue;
            auto& pos = r.positions[i];
            {
                std::lock_guard<std::mutex> lock(position_mutex);
                SyncRecord record;
                if (!LoadMark(key, pos, record)) continue;
                if (record.pending && !record.blocked) scan_needed.store(true);
                if (pos.chapter) continue;
            }
            // WRP1 has no display summary. Only read the TOC for these legacy bookmarks.
            Catalog toc;
            if (!Load(Folder() + "/toc-" + key + ".jsonl", toc)) continue;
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
            const auto key = BookKey(request.book);
            SyncRecord sent{request.local, request.units, request.chapter_idx, request.chapter_progress,
                            request.book_progress, request.reading_time, true, false, true, request.expected};
            const auto tz = LocalTimeZoneOffset();
            const auto outcome = SyncOnce(client, request.book, sent, tz.c_str(), request.summary.c_str(),
                [&] { return !stop.load() && !key.empty() && MatchesCard(key, sent, false); }, r->cloud, rc);
            r->cloud_checked = rc == WR_OK;
            if (outcome == SyncOutcome::Confirmed) {
                r->handoff = FinishSync(key, sent, outcome, r->cloud, false);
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
        const std::string path = Folder() + "/cov-" + cover_key + ".a2l8";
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
        if (!access || !EnsureFolder()) return;
        const std::string path = Folder() + "/cov-" + cover_key + ".a2l8";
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
                if (!access || !PrepareClientCache(client)) break;
                if (allow_network && !book.cover_url.empty() && Board::GetInstance().IsNetworkReady()) {
                    wr_book_t input{};
                    FillWrBook(book, input);
                    char key[WR_IMAGE_KEY_LEN];
                    if (wr_book_cover(client, &input, key) != WR_OK) continue;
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

    template <class Rows>
    void Sync(wr_client_t* client, const std::string& path) {
        constexpr bool shelf = std::is_same_v<Rows, Shelf>;
        auto result = Status("", false);
        auto cached = std::make_shared<Rows>();
        const bool found = Load(path, *cached);
        if constexpr (!shelf) {
            if (found) Scan(*cached, *result);
        }
        if (found) {
            if constexpr (shelf) {
                result->shelf = cached;
                LoadPositions(*result);
                if (reader_flags >= 0 && (reader_flags & kSortDefault) == 0) {
                    SortShelfByRecency(*cached, result->positions);
                }
                LoadPageCovers(client, *cached, request.first, request.count ? request.count : 5,
                               false, result->covers);
            } else {
                result->catalog = cached;
                result->online = Board::GetInstance().IsNetworkReady();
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
                final->catalog = rows;
                final->stored_uids.clear();
                final->offline_uids.clear();
                final->scanned = final->epub_ready = false;
                final->epub_path.clear();
                final->cache_bytes = 0;
                Scan(*rows, *final);
                if (!stop.load()) {
                    const auto progress_rc = LoadProgress(client, *final);
                    if (progress_rc == WR_ERR_AUTH_EXPIRED || progress_rc == WR_ERR_NOT_LOGGED_IN) {
                        account.clear();
                        name.clear();
                        Publish(Status(Explain(progress_rc)));
                        return;
                    }
                }
            }
            final->message = saved_ok ? "已同步 · 已缓存" : "已同步 · 未能写入 SD 卡";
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

    void DecodeChapterImages(wr_client_t* client, int uid, ChapterText& chapter, std::vector<Picture>& out) {
        if (chapter.images.empty() || stop.load()) return;
        wr_book_t wb{};
        FillWrBook(request.book, wb);
        size_t total_pixels = 0;
        const size_t limit = std::min(chapter.images.size(), kMaxDecodedChapterImages);
        for (size_t i = 0; i < limit && !stop.load(); ++i) {
            auto& img = chapter.images[i];
            if (img.key.empty() || img.origin == ImageOrigin::None) continue;
            ByteCollector collector{{}, kMaxChapterImageBytes};
            wr_err_t rc = WR_ERR_STORAGE;
            {
                SdAccessTransaction access;
                if (!access || !PrepareClientCache(client)) break;
                if (img.origin == ImageOrigin::Epub) {
                    rc = wr_epub_read_image(client, &wb, img.key.c_str(), ByteCollector::Append, &collector);
                } else if (img.origin == ImageOrigin::Offline) {
                    rc = wr_offline_read_image(client, &wb, uid, img.key.c_str(), ByteCollector::Append, &collector);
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

    void Read(wr_client_t* client, const std::string& key) {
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
        const auto wrt_path = Folder() + "/ch-" + key + "-" + std::to_string(uid) + ".wrt";
        auto chapter = std::make_shared<ChapterText>();
        bool local = false;
        bool stored = false;
        const char* source_label = "本地缓存";

        // 1) Local EPUB -> 2) Local .wrc offline chapter -> 3) Legacy .wrt text cache
        {
            SdAccessTransaction access;
            if (access && PrepareClientCache(client)) {
                if (ReadLocalEpubChapter(client, stop, request.book, uid, *chapter) == WR_OK) {
                    local = stored = true;
                    source_label = "本地 EPUB";
                } else if (!stop.load() && ReadOfflineChapter(client, stop, request.book, uid, *chapter) == WR_OK) {
                    local = stored = true;
                    source_label = "本地缓存";
                }
            }
        }
        if (!local && !stop.load() && Load(wrt_path, *chapter)) {
            local = stored = true;
            source_label = "本地缓存";
        }
        if (!local) {
            if (stop.load()) return;
            // Speculation must not wake Wi-Fi or request a paid chapter on its own.
            if (request.action == Action::Prefetch &&
                (ch.paid || !Board::GetInstance().IsNetworkReady() || !EnsureFolder())) {
                Publish(Status("本章未预载"));
                return;
            }
            if (!Connected()) {
                Publish(Status("本章未缓存，请联网后再试"));
                return;
            }
            wr_err_t rc = WR_ERR_STORAGE;
            // Prefer saving full .wrc (text + headings + illustrations + footnotes) when SD is writable.
            {
                SdAccessTransaction access;
                if (access && PrepareClientCache(client)) {
                    wr_book_t wb{};
                    wr_chapter_t wch{};
                    FillWrBook(request.book, wb);
                    FillWrChapter(ch, wch);
                    rc = wr_offline_save(client, &wb, &wch);
                    if (rc == WR_OK && !stop.load()) {
                        rc = ReadOfflineChapter(client, stop, request.book, uid, *chapter);
                        if (rc == WR_OK) {
                            stored = true;
                            source_label = "已缓存";
                        }
                    }
                }
            }
            // Fallback to streaming rich elements or plain text if strict .wrc save failed (e.g. missing image / no SD).
            if (rc != WR_OK && !stop.load() &&
                rc != WR_ERR_AUTH_EXPIRED && rc != WR_ERR_NOT_LOGGED_IN &&
                rc != WR_ERR_NEED_PAY && rc != WR_ERR_CAPTCHA_REQUIRED &&
                rc != WR_ERR_BOOK_VERSION && rc != WR_ERR_BOOK_SOLDOUT) {
                {
                    SdAccessTransaction access;
                    if (access) PrepareClientCache(client);
                }
                rc = FetchRichChapter(client, stop, request.book, ch, *chapter);
                if (rc != WR_OK && !stop.load()) {
                    rc = FetchText(client, stop, request.book, uid, *chapter);
                }
                if (rc == WR_OK) {
                    stored = Store(wrt_path, *chapter);
                    source_label = stored ? "已缓存" : "未缓存";
                }
            }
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
        auto result = Status(source_label);
        result->stored = stored;
        DecodeChapterImages(client, uid, *chapter, result->chapter_images);
        if (stop.load()) return;
        result->chapter = chapter;
        ESP_LOGI(kTag, "chapter source=%s imgs=%u notes=%u", local ? "sd" : "online",
                 unsigned(result->chapter_images.size()), unsigned(chapter->footnotes.size()));
        Publish(result);
    }

    void CacheChapters(wr_client_t* client) {
        if (!request.catalog || request.catalog->empty() || request.book.format == WR_FORMAT_PDF) {
            Publish(Status("当前书籍不支持批量缓存"));
            return;
        }
        auto state = Status("");
        const auto& chapters = *request.catalog;
        if (!EnsureFolder() || !Scan(chapters, *state, true)) {
            Publish(Status("无法读取缓存，请检查 SD 卡"));
            return;
        }
        const auto& stored_uids = state->offline_uids;
        const auto todo = MissingChapters(chapters, stored_uids, request.first, request.count);
        if (state->epub_ready || todo.empty()) {
            state->message = "目标章节均已缓存";
            Publish(state);
            return;
        }
        if (state->free_bytes < 64 * 1024 || !Connected()) {
            state->message = state->free_bytes < 64 * 1024 ? "空间不足，请先清理缓存" : "网络不可用，请联网后重试";
            state->retry = true;
            Publish(state);
            return;
        }

        wr_book_t wb{};
        FillWrBook(request.book, wb);
        const auto progress = RunBatch(chapters, todo, stop, [&](const Chapter& ch, const BatchProgress& p) {
            auto r = Status("", false);
            r->message = "正在缓存 " + std::to_string(p.Done() + 1) + " / " + std::to_string(todo.size()) +
                         " · " + ch.title;
            r->progress_done = p.Done();
            r->progress_total = todo.size();
            r->stored_count = stored_uids.size() + p.saved;
            Publish(r);
            if (!MediaReady()) return WR_ERR_STORAGE;
            wr_chapter_t wch{};
            FillWrChapter(ch, wch);
            wr_err_t rc;
            {
                SdAccessTransaction access;
                if (!access || !PrepareClientCache(client)) return WR_ERR_STORAGE;
                rc = wr_offline_save(client, &wb, &wch);
            }
            // Offline downloads must use the offline entitlement. A preview
            // or a streaming response is never proof of a complete chapter.
            if (rc == WR_OK && !stop.load()) {
                uint32_t bytes = 0, crc = 0;
                rc = wr_offline_stat(client, &wb, ch.uid, &bytes, &crc);
                if (rc == WR_OK && !bytes) rc = WR_ERR_STORAGE;
            }
            return rc;
        });
        if (stop.load()) return;
        ESP_LOGI(kTag, "batch saved=%u skipped=%u failed=%u error=%d", unsigned(progress.saved),
                 unsigned(progress.skipped), unsigned(progress.failed), int(progress.error));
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
        r->retry = progress.error != WR_ERR_CRYPTO && (progress.failed || progress.error != WR_OK);
        if (progress.error != WR_OK) {
            r->message = Explain(progress.error);
        } else {
            r->message = "新增 " + std::to_string(progress.saved) + " 章";
            if (progress.skipped) r->message += "，跳过 " + std::to_string(progress.skipped) + " 付费章";
            if (progress.failed) r->message += "，" + std::to_string(progress.failed) + " 章失败";
        }
        if (!Scan(chapters, *r, true)) r->message = "请重新检查 SD 卡";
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
        wr_book_t wb{};
        FillWrBook(request.book, wb);

        wr_epub_writer_t* writer = nullptr;
        wr_err_t rc = WR_ERR_STORAGE;
        {
            SdAccessTransaction access;
            if (!access || !PrepareClientCache(client)) {
                Publish(Status("未能写入 SD 卡"));
                return;
            }
            rc = wr_epub_begin(client, &wb, chapters.size(), &writer);
            if (rc == WR_OK) {
                for (size_t i = 0; i < chapters.size() && !stop.load() && MediaReady(); ++i) {
                    const auto& ch = chapters[i];
                    auto prog = Status(("正在打包 EPUB " + std::to_string(i + 1) + " / " +
                                        std::to_string(chapters.size()) + " · " + ch.title).c_str(), false);
                    prog->online = true;
                    prog->progress_done = i;
                    prog->progress_total = chapters.size();
                    Publish(prog);

                    wr_chapter_t wch{};
                    FillWrChapter(ch, wch);
                    rc = wr_epub_add(writer, &wch);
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
        result->online = true;
        if (request.catalog) Scan(*request.catalog, *result, true);
        Publish(result);
    }

    void ExportEpub(wr_client_t* client) {
        std::string src_path;
        std::string dst_path;
        bool ok = false;
        {
            SdAccessTransaction access;
            if (!access || !PrepareClientCache(client)) {
                Publish(Status("SD 卡不可用"));
                return;
            }
            wr_book_t wb{};
            FillWrBook(request.book, wb);
            char path_buf[256] = {};
            if (wr_epub_path(client, &wb, path_buf, sizeof(path_buf)) != WR_OK) {
                Publish(Status("请先生成完整 EPUB"));
                return;
            }
            src_path = path_buf;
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
        if (request.catalog) Scan(*request.catalog, *result, true);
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
        if (request.action == Action::Progress || request.action == Action::Handoff) {
            Progress(client.get());
        } else if (request.action == Action::Library) {
            Library();
        } else if (request.action == Action::Inspect || request.action == Action::Remove) {
            Inspect();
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
            const auto key = BookKey(request.book);
            if (key.empty()) {
                Publish(Status("无法读取书籍标识"));
                return;
            }
            if (request.action == Action::Read || request.action == Action::Prefetch) {
                Read(client.get(), key);
            } else {
                {
                    std::lock_guard<std::mutex> lock(position_mutex);
                    LoadMark(key, position, sync);
                }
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
            const auto key = BookKey(book);
            ok = !key.empty() && job.SaveMark(key, record, mode);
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
    if (!job.ListFiles(files, true)) {
        scan_needed.store(true);
        return;
    }
    // Rotate the start point so an unavailable book cannot starve others.
    static size_t cursor = 0;
    for (size_t n = 0; n < shelf.size(); ++n) {
        const size_t index = (cursor + n) % shelf.size();
        const auto& book = shelf[index];
        const auto key = BookKey(book);
        const auto name = "pos-" + key + ".wrq";
        if (key.empty() || (!Job::Has(files, name) && !Job::Has(files, name + ".bak"))) continue;
        SyncRecord sent;
        {
            std::lock_guard<std::mutex> lock(position_mutex);
            Position p;
            if (!job.LoadMark(key, p, sent) || !sent.pending || sent.blocked) continue;
        }
        auto active = [&] { return epoch == upload_epoch.load() && job.MediaReady() && ProgressOnline(); };
        scan_needed.store(true);
        if (!active()) return;
        wr_progress_t observed{};
        wr_err_t rc = WR_OK;
        const auto tz = LocalTimeZoneOffset();
        const auto outcome = SyncOnce(client, book, sent, tz.c_str(), "",
            [&] { return active() && job.MatchesCard(key, sent, true) && active(); }, observed, rc);
        cursor = index + 1;
        if (!active()) return;
        const bool committed = job.FinishSync(key, sent, outcome, observed, true);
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
