#include "weread_service.h"
#include <algorithm>
#include <cstring>
#include <cerrno>
#include <esp_vfs_fat.h>
#include <dirent.h>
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
        return !account.empty() && MediaReady() && SdEnsureDirectory(SD_PATH_SYSTEM) == 1 &&
               SdEnsureDir(SD_PATH_WEREAD) && SdEnsureDir(Folder().c_str());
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
            if (!rich.empty() && match(rich + ".wrc")) exists = true;
            if (exists) r.stored_uids.push_back(ch.uid);
        }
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
            r->library.push_back({i, item.epub_ready ? chapters.size() : item.stored_uids.size(),
                                  chapters.size(), item.cache_bytes, item.epub_ready});
        }
        if (incomplete || !MediaReady()) r->message = "部分目录无法读取";
        Publish(r);
    }

    void LoadPositions(Result& r) const {
        r.positions.assign(r.shelf->size(), {});
        Files files;
        if (!ListFiles(files, true) || files.empty()) return;
        for (size_t i = 0; i < r.shelf->size() && MediaReady(); ++i) {
            const auto key = BookKey(r.shelf->at(i));
            const auto name = "pos-" + key + ".wrp";
            if (key.empty() || (!Has(files, name) && !Has(files, name + ".bak"))) continue;
            auto& pos = r.positions[i];
            if (!Load(Folder() + "/" + name, pos) || pos.chapter) continue;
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
            if constexpr (shelf) {
                final->shelf = rows;
                LoadPositions(*final);
            } else {
                final->catalog = rows;
                final->stored_uids.clear();
                final->scanned = final->epub_ready = false;
                final->epub_path.clear();
                final->cache_bytes = 0;
                Scan(*rows, *final);
            }
            final->message = Store(path, *rows) ? "已同步 · 已缓存" : "已同步 · 未能写入 SD 卡";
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
            Picture pic{i, {}};
            if (DecodeImageToL8(collector.data.data(), collector.data.size(), max_w, max_h,
                                pic.image, Cancelled, this) && !pic.image.empty()) {
                if (img.width <= 0 || img.height <= 0) {
                    img.width = pic.image.width;
                    img.height = pic.image.height;
                }
                total_pixels += size_t(pic.image.width) * size_t(pic.image.height);
                out.emplace_back(std::move(pic));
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
        auto& stored_uids = state->stored_uids;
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
        const std::string bkey = BookKey(request.book);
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
            if (!stop.load() && rc == WR_ERR_ARCHIVE) {
                // A missing illustration need not prevent offline text reading.
                ChapterText plain;
                rc = FetchText(client, stop, request.book, ch.uid, plain);
                if (rc == WR_OK && !Store(Folder() + "/ch-" + bkey + "-" + std::to_string(ch.uid) + ".wrt", plain))
                    return WR_ERR_STORAGE;
            }
            return rc;
        });
        if (stop.load()) return;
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
        const auto& books = *request.shelf;
        const size_t end = std::min(books.size(), request.first + request.count);
        for (size_t i = request.first; i < end && MediaReady(); ++i) {
            const Book& book = books[i];
            if (book.cover_key.empty()) continue;
            ByteCollector collector{{}, 384 * 1024};
            {
                SdAccessTransaction access;
                if (!access || !PrepareClientCache(client)) break;
                if (!book.cover_url.empty() && Board::GetInstance().IsNetworkReady()) {
                    wr_book_t input{};
                    std::snprintf(input.book_id, sizeof(input.book_id), "%s", book.id.c_str());
                    std::snprintf(input.cover, sizeof(input.cover), "%s", book.cover_url.c_str());
                    input.version = book.version;
                    char key[WR_IMAGE_KEY_LEN];
                    if (wr_book_cover(client, &input, key) != WR_OK) continue;
                }
                if (wr_image_read(client, book.cover_key.c_str(), ByteCollector::Append, &collector) != WR_OK) continue;
            }
            Picture picture{i, {}};
            if (!collector.data.empty() &&
                DecodeImageToL8(collector.data.data(), collector.data.size(), 110, 144,
                                picture.image, Cancelled, this) &&
                !picture.image.empty()) {
                result->covers.emplace_back(std::move(picture));
            }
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
            reader_flags = reader_settings.GetInt("wr_flags", kPrefetch) & (kPrefetch | kFooter);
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
        if (request.action == Action::Library) {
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
