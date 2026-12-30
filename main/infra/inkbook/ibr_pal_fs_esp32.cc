#include "infra/inkbook/ibr_pal_fs_esp32.h"

#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <new>
#include <string>
#include <vector>

#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include <esp_heap_caps.h>
#include <esp_log.h>

#include "boards/common/storage/sd_access.h"
#ifndef WR_WITH_IKB
#define WR_WITH_IKB 1
#endif
#include "weread/weread.h"
#include "weread/weread_ikb.h"

namespace {

constexpr const char *kTag = "IbrPalFs";

void *FsAlloc(size_t bytes) {
    void *p = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p == nullptr) {
        p = heap_caps_malloc(bytes, MALLOC_CAP_8BIT);
    }
    return p;
}

void FsFree(void *p) {
    heap_caps_free(p);
}

struct Esp32FileHandle {
    std::mutex           lock;
    ibr_pal_fs_esp32_t  *owner = nullptr;
    std::string          path;
    FILE                *fp = nullptr;
    uint64_t             cached_size = 0ull;
    bool                 detached = false;
    bool                 opened_in_reattach = false;
    Esp32FileHandle     *prev = nullptr;
    Esp32FileHandle     *next = nullptr;
};

bool QueryFileSize(FILE *fp, const char *path, uint64_t *out_size) {
    struct stat st{};
    if (fp != nullptr && fstat(fileno(fp), &st) == 0) {
        if (S_ISDIR(st.st_mode) || st.st_size < 0) {
            return false;
        }
        *out_size = static_cast<uint64_t>(st.st_size);
        return true;
    }
    if (path != nullptr && stat(path, &st) == 0) {
        if (S_ISDIR(st.st_mode) || st.st_size < 0) {
            return false;
        }
        *out_size = static_cast<uint64_t>(st.st_size);
        return true;
    }
    return false;
}

std::string NormalizeLexicalPath(const char *raw) {
    if (raw == nullptr || raw[0] == '\0') {
        return {};
    }
    const bool absolute = (raw[0] == '/');
    std::vector<std::string> parts;
    const char *p = raw;
    while (*p != '\0') {
        while (*p == '/') {
            ++p;
        }
        if (*p == '\0') {
            break;
        }
        const char *start = p;
        while (*p != '\0' && *p != '/') {
            ++p;
        }
        std::string seg(start, static_cast<size_t>(p - start));
        if (seg == ".") {
            continue;
        }
        if (seg == "..") {
            if (!parts.empty() && parts.back() != "..") {
                parts.pop_back();
            } else if (!absolute) {
                parts.push_back(std::move(seg));
            }
            continue;
        }
        parts.push_back(std::move(seg));
    }
    std::string out = absolute ? "/" : "";
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i > 0u) {
            out.push_back('/');
        }
        out += parts[i];
    }
    if (out.empty()) {
        out = ".";
    }
    return out;
}

#ifndef ESP_PLATFORM
std::string CanonicalizeHostPath(const char *raw) {
    if (raw == nullptr || raw[0] == '\0') {
        return {};
    }
    if (char *direct = realpath(raw, nullptr)) {
        std::string res(direct);
        std::free(direct);
        return NormalizeLexicalPath(res.c_str());
    }
    std::string norm = NormalizeLexicalPath(raw);
    std::vector<std::string> tail;
    std::string cur = norm;
    while (!cur.empty() && cur != "/" && cur != ".") {
        if (char *resolved = realpath(cur.c_str(), nullptr)) {
            std::string out(resolved);
            std::free(resolved);
            for (auto it = tail.rbegin(); it != tail.rend(); ++it) {
                if (out.size() > 1u && out.back() != '/') {
                    out.push_back('/');
                } else if (out == "/") {
                    /* already ends with '/' */
                } else {
                    out.push_back('/');
                }
                out += *it;
            }
            return NormalizeLexicalPath(out.c_str());
        }
        const auto slash = cur.rfind('/');
        if (slash == std::string::npos) {
            break;
        }
        tail.push_back(cur.substr(slash + 1u));
        cur = (slash == 0u) ? std::string("/") : cur.substr(0u, slash);
    }
    return norm;
}
#endif

}  // namespace

struct ibr_pal_fs_esp32_s {
    mutable std::mutex fs_lock;
    Esp32FileHandle   *head = nullptr;
    size_t             registered_count = 0u;
    size_t             open_count = 0u;
};

namespace {

ikb_err_t FileReadAt(void *ctx, uint64_t offset, void *buf, size_t n) {
    auto *f = static_cast<Esp32FileHandle *>(ctx);
    if (f == nullptr || (n > 0u && buf == nullptr)) {
        return IKB_ERR_INVALID_ARG;
    }

    std::lock_guard<std::mutex> guard(f->lock);
    if (f->detached || f->fp == nullptr) {
        return IKB_ERR_IO;
    }
    const StorageError st = SdAccessStatus();
    if (st.code == StorageErrorCode::NotReady || st.code == StorageErrorCode::UsbOwned) {
        return IKB_ERR_IO;
    }
    SdAccessPermit permit;
    if (n == 0u) {
        return IKB_OK;
    }
    if (offset > f->cached_size || static_cast<uint64_t>(n) > f->cached_size - offset ||
        offset > static_cast<uint64_t>(LONG_MAX)) {
        return IKB_ERR_FORMAT;
    }

    std::clearerr(f->fp);
    if (std::fseek(f->fp, static_cast<long>(offset), SEEK_SET) != 0) {
        return IKB_ERR_IO;
    }
    const size_t got = std::fread(buf, 1u, n, f->fp);
    if (got < n) {
        return std::feof(f->fp) ? IKB_ERR_FORMAT : IKB_ERR_IO;
    }
    return IKB_OK;
}

ikb_err_t FileGetSize(void *ctx, uint64_t *out_size) {
    auto *f = static_cast<Esp32FileHandle *>(ctx);
    if (f == nullptr || out_size == nullptr) {
        return IKB_ERR_INVALID_ARG;
    }
    std::lock_guard<std::mutex> guard(f->lock);
    if (f->detached || f->fp == nullptr) {
        return IKB_ERR_IO;
    }
    const StorageError st = SdAccessStatus();
    if (st.code == StorageErrorCode::NotReady || st.code == StorageErrorCode::UsbOwned) {
        return IKB_ERR_IO;
    }
    *out_size = f->cached_size;
    return IKB_OK;
}

ikb_err_t PalFsOpenRead(void *ctx, const char *path, ikb_io_t *out_io) {
    auto *fs = static_cast<ibr_pal_fs_esp32_t *>(ctx);
    if (fs == nullptr || path == nullptr || path[0] == '\0' || out_io == nullptr) {
        return IKB_ERR_INVALID_ARG;
    }
    std::memset(out_io, 0, sizeof(*out_io));

    SdAccessTransaction tx;
    if (!tx || SdAccessIsQuiescing()) {
        return IKB_ERR_IO;
    }

    FILE *fp = std::fopen(path, "rb");
    if (fp == nullptr) {
        return (errno == ENOENT) ? IKB_ERR_NOT_FOUND : IKB_ERR_IO;
    }
    uint64_t fsize = 0ull;
    if (!QueryFileSize(fp, path, &fsize)) {
        std::fclose(fp);
        return IKB_ERR_IO;
    }

    void *raw = FsAlloc(sizeof(Esp32FileHandle));
    if (raw == nullptr) {
        std::fclose(fp);
        return IKB_ERR_NOMEM;
    }
    Esp32FileHandle *h = nullptr;
    try {
        h = new (raw) Esp32FileHandle();
        h->owner       = fs;
        h->path        = path;
        h->fp          = fp;
        h->cached_size = fsize;
        h->detached    = false;
    } catch (...) {
        if (h != nullptr) {
            h->~Esp32FileHandle();
        }
        FsFree(raw);
        std::fclose(fp);
        return IKB_ERR_NOMEM;
    }

    {
        std::lock_guard<std::mutex> guard(fs->fs_lock);
        h->next = fs->head;
        if (fs->head != nullptr) {
            fs->head->prev = h;
        }
        fs->head = h;
        fs->registered_count++;
        fs->open_count++;
    }

    out_io->read_at  = FileReadAt;
    out_io->get_size = FileGetSize;
    out_io->ctx      = h;
    return IKB_OK;
}

void PalFsCloseIo(void *ctx, ikb_io_t *io) {
    auto *fs = static_cast<ibr_pal_fs_esp32_t *>(ctx);
    if (fs == nullptr || io == nullptr || io->ctx == nullptr) {
        return;
    }
    auto *h = static_cast<Esp32FileHandle *>(io->ctx);

    bool had_open_fp = false;
    {
        std::lock_guard<std::mutex> fs_guard(fs->fs_lock);
        if (h->prev != nullptr) {
            h->prev->next = h->next;
        } else if (fs->head == h) {
            fs->head = h->next;
        }
        if (h->next != nullptr) {
            h->next->prev = h->prev;
        }
        if (fs->registered_count > 0u) {
            fs->registered_count--;
        }

        std::lock_guard<std::mutex> file_guard(h->lock);
        if (h->fp != nullptr) {
            std::fclose(h->fp);
            h->fp = nullptr;
            had_open_fp = true;
        }
        h->detached = true;
        if (had_open_fp && fs->open_count > 0u) {
            fs->open_count--;
        }
    }

    h->~Esp32FileHandle();
    FsFree(h);
    std::memset(io, 0, sizeof(*io));
}

void PalFsDetachAll(void *ctx) {
    auto *fs = static_cast<ibr_pal_fs_esp32_t *>(ctx);
    if (fs == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> fs_guard(fs->fs_lock);
    for (Esp32FileHandle *h = fs->head; h != nullptr; h = h->next) {
        std::lock_guard<std::mutex> file_guard(h->lock);
        if (h->fp != nullptr) {
            std::fclose(h->fp);
            h->fp = nullptr;
            if (fs->open_count > 0u) {
                fs->open_count--;
            }
        }
        h->detached = true;
    }
}

ikb_err_t PalFsReattachAll(void *ctx) {
    auto *fs = static_cast<ibr_pal_fs_esp32_t *>(ctx);
    if (fs == nullptr) {
        return IKB_ERR_INVALID_ARG;
    }
    SdAccessTransaction tx;
    if (!tx || SdAccessIsQuiescing()) {
        return IKB_ERR_IO;
    }

    ikb_err_t first_err = IKB_OK;
    std::lock_guard<std::mutex> fs_guard(fs->fs_lock);
    for (Esp32FileHandle *h = fs->head; h != nullptr; h = h->next) {
        h->opened_in_reattach = false;
    }
    for (Esp32FileHandle *h = fs->head; h != nullptr; h = h->next) {
        std::lock_guard<std::mutex> file_guard(h->lock);
        if (h->detached && h->fp == nullptr) {
            FILE *fp = std::fopen(h->path.c_str(), "rb");
            uint64_t fsize = 0ull;
            if (fp != nullptr && QueryFileSize(fp, h->path.c_str(), &fsize)) {
                h->fp                 = fp;
                h->cached_size        = fsize;
                h->detached           = false;
                h->opened_in_reattach = true;
                fs->open_count++;
            } else {
                if (fp != nullptr) {
                    std::fclose(fp);
                }
                first_err = IKB_ERR_IO;
                break;
            }
        }
    }
    if (first_err != IKB_OK) {
        /* Atomic all-or-nothing rollback: never leak partially reopened handles
         * across a failed resume / subsequent standby SD unmount. */
        for (Esp32FileHandle *h = fs->head; h != nullptr; h = h->next) {
            std::lock_guard<std::mutex> file_guard(h->lock);
            if (h->opened_in_reattach) {
                if (h->fp != nullptr) {
                    std::fclose(h->fp);
                    h->fp = nullptr;
                    if (fs->open_count > 0u) {
                        fs->open_count--;
                    }
                }
                h->detached           = true;
                h->opened_in_reattach = false;
            }
        }
    } else {
        for (Esp32FileHandle *h = fs->head; h != nullptr; h = h->next) {
            h->opened_in_reattach = false;
        }
    }
    return first_err;
}

ikb_err_t PalFsAtomicWrite(void * /*ctx*/, const char *path,
                           const void *data, size_t len) {
    if (path == nullptr || path[0] == '\0' || (len > 0u && data == nullptr)) {
        return IKB_ERR_INVALID_ARG;
    }
    SdAccessTransaction tx;
    if (!tx) {
        return IKB_ERR_IO;
    }

    std::string target_path;
    std::string tmp_path;
    std::string bak_path;
    try {
        target_path = path;
        tmp_path    = target_path + ".tmp";
        bak_path    = target_path + ".bak";
    } catch (...) {
        return IKB_ERR_NOMEM;
    }

    FILE *fp = std::fopen(tmp_path.c_str(), "wb");
    if (fp == nullptr) {
        return IKB_ERR_IO;
    }
    bool write_ok = true;
    if (len > 0u && std::fwrite(data, 1u, len, fp) != len) {
        write_ok = false;
    }
    if (write_ok && std::fflush(fp) != 0) {
        write_ok = false;
    }
    if (write_ok && ::fsync(fileno(fp)) != 0) {
        write_ok = false;
    }
    if (std::fclose(fp) != 0) {
        write_ok = false;
    }
    if (!write_ok) {
        std::remove(tmp_path.c_str());
        return IKB_ERR_IO;
    }

    /* Fast single-syscall atomic rename (POSIX or new target on FatFS) */
    if (std::rename(tmp_path.c_str(), target_path.c_str()) == 0) {
        return IKB_OK;
    }

    /* FatFS two-step replacement via .bak when target already exists */
    struct stat st{};
    if (::stat(target_path.c_str(), &st) == 0) {
        std::remove(bak_path.c_str());
        if (std::rename(target_path.c_str(), bak_path.c_str()) == 0) {
            if (std::rename(tmp_path.c_str(), target_path.c_str()) == 0) {
                std::remove(bak_path.c_str());
                return IKB_OK;
            }
            (void)std::rename(bak_path.c_str(), target_path.c_str());
        }
    }
    std::remove(tmp_path.c_str());
    return IKB_ERR_IO;
}

ikb_err_t PalFsRecoverDir(void * /*ctx*/, const char *dir_path) {
    if (dir_path == nullptr || dir_path[0] == '\0') {
        return IKB_ERR_INVALID_ARG;
    }
    SdAccessTransaction tx;
    if (!tx) {
        return IKB_ERR_IO;
    }

    struct stat st{};
    if (::stat(dir_path, &st) != 0) {
        return (errno == ENOENT) ? IKB_ERR_NOT_FOUND : IKB_ERR_IO;
    }
    if (!S_ISDIR(st.st_mode)) {
        return IKB_ERR_IO;
    }

    wr_ikb_recover_stats_t stats{};
    const wr_err_t rc = wr_ikb_recover_atomic_files_ex(dir_path, &stats);
    if (rc != WR_OK) {
        return (rc == WR_ERR_NOMEM) ? IKB_ERR_NOMEM : IKB_ERR_IO;
    }
    if (stats.tmp_published > 0u || stats.tmp_removed > 0u ||
        stats.bak_rolled_back > 0u || stats.bak_cleaned > 0u) {
        ESP_LOGI(kTag, "recover_dir(%s): tmp_pub=%u tmp_rm=%u bak_rb=%u bak_rm=%u",
                 dir_path,
                 static_cast<unsigned>(stats.tmp_published),
                 static_cast<unsigned>(stats.tmp_removed),
                 static_cast<unsigned>(stats.bak_rolled_back),
                 static_cast<unsigned>(stats.bak_cleaned));
    }
    return IKB_OK;
}

ikb_err_t PalFsListDir(void * /*ctx*/, const char *dir_path,
                       ibr_fs_dir_cb cb, void *cb_ctx) {
    if (dir_path == nullptr || dir_path[0] == '\0' || cb == nullptr) {
        return IKB_ERR_INVALID_ARG;
    }
    SdAccessTransaction tx;
    if (!tx || SdAccessIsQuiescing()) {
        return IKB_ERR_IO;
    }

    DIR *dir = ::opendir(dir_path);
    if (dir == nullptr) {
        return (errno == ENOENT) ? IKB_ERR_NOT_FOUND : IKB_ERR_IO;
    }

    const std::string base(dir_path);
    const bool need_sep = (!base.empty() && base.back() != '/');
    while (!SdAccessIsQuiescing()) {
        struct dirent *de = ::readdir(dir);
        if (de == nullptr) {
            break;
        }
        const char *name = de->d_name;
        if (std::strcmp(name, ".") == 0 || std::strcmp(name, "..") == 0) {
            continue;
        }
        std::string full = base;
        if (need_sep) {
            full.push_back('/');
        }
        full += name;

        bool is_dir = false;
        struct stat st{};
#ifndef ESP_PLATFORM
        if (::lstat(full.c_str(), &st) == 0) {
            is_dir = !S_ISLNK(st.st_mode) && S_ISDIR(st.st_mode);
        }
#else
        if (::stat(full.c_str(), &st) == 0) {
            is_dir = S_ISDIR(st.st_mode);
        }
#endif
        if (!cb(name, is_dir, cb_ctx)) {
            break;
        }
    }
    ::closedir(dir);
    return IKB_OK;
}

bool PalFsIsSubpath(void * /*ctx*/, const char *candidate_path, const char *root_dir) {
    if (candidate_path == nullptr || root_dir == nullptr ||
        candidate_path[0] == '\0' || root_dir[0] == '\0') {
        return false;
    }
#ifndef ESP_PLATFORM
    const std::string cand = CanonicalizeHostPath(candidate_path);
    const std::string root = CanonicalizeHostPath(root_dir);
#else
    const std::string cand = NormalizeLexicalPath(candidate_path);
    const std::string root = NormalizeLexicalPath(root_dir);
#endif
    if (cand.empty() || root.empty() || cand.size() < root.size()) {
        return false;
    }
    if (std::memcmp(cand.data(), root.data(), root.size()) != 0) {
        return false;
    }
    if (cand.size() == root.size()) {
        return true;
    }
    return (root == "/") || (cand[root.size()] == '/');
}

}  // namespace

ikb_err_t ibr_pal_fs_esp32_create(ibr_pal_fs_esp32_t **out_fs) {
    if (out_fs == nullptr) {
        return IKB_ERR_INVALID_ARG;
    }
    *out_fs = nullptr;
    void *raw = FsAlloc(sizeof(ibr_pal_fs_esp32_t));
    if (raw == nullptr) {
        return IKB_ERR_NOMEM;
    }
    *out_fs = new (raw) ibr_pal_fs_esp32_t();
    return IKB_OK;
}

void ibr_pal_fs_esp32_destroy(ibr_pal_fs_esp32_t *fs) {
    if (fs == nullptr) {
        return;
    }
    Esp32FileHandle *cur = nullptr;
    {
        std::lock_guard<std::mutex> guard(fs->fs_lock);
        cur = fs->head;
        fs->head = nullptr;
        fs->registered_count = 0u;
        fs->open_count = 0u;
    }
    while (cur != nullptr) {
        Esp32FileHandle *next = cur->next;
        if (cur->fp != nullptr) {
            std::fclose(cur->fp);
            cur->fp = nullptr;
        }
        cur->~Esp32FileHandle();
        FsFree(cur);
        cur = next;
    }
    fs->~ibr_pal_fs_esp32_s();
    FsFree(fs);
}

void ibr_pal_fs_esp32_bind(ibr_pal_fs_esp32_t *fs, ibr_pal_t *inout_pal) {
    if (fs == nullptr || inout_pal == nullptr) {
        return;
    }
    inout_pal->fs.open_read    = PalFsOpenRead;
    inout_pal->fs.close_io     = PalFsCloseIo;
    inout_pal->fs.detach_all   = PalFsDetachAll;
    inout_pal->fs.reattach_all = PalFsReattachAll;
    inout_pal->fs.atomic_write = PalFsAtomicWrite;
    inout_pal->fs.recover_dir  = PalFsRecoverDir;
    inout_pal->fs.list_dir     = PalFsListDir;
    inout_pal->fs.is_subpath   = PalFsIsSubpath;
    inout_pal->fs.ctx          = fs;
}

size_t ibr_pal_fs_esp32_open_handle_count(const ibr_pal_fs_esp32_t *fs) {
    if (fs == nullptr) {
        return 0u;
    }
    std::lock_guard<std::mutex> guard(fs->fs_lock);
    return fs->open_count;
}

size_t ibr_pal_fs_esp32_registered_handle_count(const ibr_pal_fs_esp32_t *fs) {
    if (fs == nullptr) {
        return 0u;
    }
    std::lock_guard<std::mutex> guard(fs->fs_lock);
    return fs->registered_count;
}
