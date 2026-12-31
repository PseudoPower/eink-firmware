#include "rom_font.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <new>
#include <strings.h>
#include <sys/stat.h>

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_memory_utils.h>
#include <esp_rom_crc.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "boards/common/storage/sd_access.h"
#include "infra/storage/sd_paths.h"
#if !CONFIG_EINK_MINIMAL_UI
#include "sysmgmt/power/policy/power_policy.h"
#endif

namespace {

constexpr const char* TAG = "RomFont";
constexpr const char* kPartitionLabel = "user_font";
constexpr auto kPartitionSubtype = static_cast<esp_partition_subtype_t>(0x41);
constexpr size_t kSectorSize = 4096;
constexpr size_t kEraseChunk = 64 * 1024;
constexpr size_t kHeaderSize = kSectorSize;
constexpr char kMagic[8] = {'M', 'R', 'F', 'O', 'N', 'T', '1', '\0'};
constexpr uint32_t kFormatVersion = 1;
constexpr uint32_t kFontFormatTtf = 1;

struct RomFontHeader {
    char magic[8];
    uint32_t version;
    uint32_t header_crc32;
    uint32_t data_offset;
    uint32_t data_size;
    uint32_t data_crc32;
    uint32_t format;
    char filename[256];
    char display_name[128];
    uint8_t reserved[kHeaderSize - 8 - 24 - 256 - 128];
};
static_assert(sizeof(RomFontHeader) == kHeaderSize, "RomFontHeader must occupy exactly one 4 KiB sector");

std::mutex s_mutex;
bool s_probed = false;
bool s_writing = false;
uint32_t s_generation = 1;
RomFontInfo s_cached_info;
std::shared_ptr<RomFontMapping> s_pinned_mapping;
std::weak_ptr<RomFontMapping> s_active_mapping;

const esp_partition_t* FindPartition() {
#if CONFIG_METALIO_LINKUI
    return nullptr;
#else
    static const esp_partition_t* s_part =
        esp_partition_find_first(ESP_PARTITION_TYPE_DATA, kPartitionSubtype, kPartitionLabel);
    return s_part;
#endif
}

uint32_t ComputeHeaderCrc(const RomFontHeader& hdr) {
    const auto* bytes = reinterpret_cast<const uint8_t*>(&hdr);
    constexpr size_t kOffset = offsetof(RomFontHeader, data_offset);
    return esp_rom_crc32_le(0, bytes + kOffset, sizeof(RomFontHeader) - kOffset);
}

bool ValidateHeader(const RomFontHeader& hdr, size_t partition_size) {
    if (std::memcmp(hdr.magic, kMagic, sizeof(kMagic)) != 0) return false;
    if (hdr.version != kFormatVersion || hdr.format != kFontFormatTtf) return false;
    if (hdr.data_offset != kHeaderSize) return false;
    if (partition_size <= kHeaderSize || hdr.data_size < 128 || hdr.data_size > partition_size - kHeaderSize) {
        return false;
    }
    if (hdr.filename[0] == '\0' || hdr.filename[sizeof(hdr.filename) - 1] != '\0') return false;
    if (hdr.display_name[0] == '\0' || hdr.display_name[sizeof(hdr.display_name) - 1] != '\0') return false;
    return hdr.header_crc32 == ComputeHeaderCrc(hdr);
}

bool ValidSfntMagic(const uint8_t head[4]) {
    if (head[0] == 0x00 && head[1] == 0x01 && head[2] == 0x00 && head[3] == 0x00) return true;  // TrueType
    if (head[0] == 'O' && head[1] == 'T' && head[2] == 'T' && head[3] == 'O') return true;      // OpenType CFF
    if (head[0] == 't' && head[1] == 'r' && head[2] == 'u' && head[3] == 'e') return true;      // Apple TrueType
    return false;
}

bool ValidTtfExtension(const char* name) {
    if (!name || !SdIsValidFileName(name)) return false;
    const char* ext = std::strrchr(name, '.');
    return ext && (strcasecmp(ext, ".ttf") == 0 || strcasecmp(ext, ".otf") == 0);
}

std::string MakeDisplayStem(const char* filename) {
    std::string stem = filename ? filename : "";
    if (const auto dot = stem.rfind('.'); dot != std::string::npos && dot > 0) {
        stem.resize(dot);
    }
    if (stem.empty()) stem = "ROM字体";
    return stem;
}

void ProbeLocked() {
    s_cached_info = {};
    s_cached_info.generation = s_generation;
    const esp_partition_t* part = FindPartition();
    if (!part || part->size <= kHeaderSize) {
        s_probed = true;
        return;
    }
    s_cached_info.supported = true;
    s_cached_info.capacity_bytes = static_cast<uint32_t>(part->size - kHeaderSize);

    auto* hdr = static_cast<RomFontHeader*>(heap_caps_malloc(sizeof(RomFontHeader), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!hdr) {
        hdr = static_cast<RomFontHeader*>(heap_caps_malloc(sizeof(RomFontHeader), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    }
    if (!hdr) {
        s_probed = true;
        return;
    }
    if (esp_partition_read(part, 0, hdr, sizeof(RomFontHeader)) == ESP_OK && ValidateHeader(*hdr, part->size)) {
        s_cached_info.installed = true;
        s_cached_info.size_bytes = hdr->data_size;
        s_cached_info.filename = hdr->filename;
        s_cached_info.display_name = hdr->display_name;
    }
    heap_caps_free(hdr);
    s_probed = true;
}

}  // namespace

RomFontMapping::~RomFontMapping() {
    if (handle != 0) {
        esp_partition_munmap(handle);
        handle = 0;
    }
    data = nullptr;
    size = 0;
}

bool RomFontIsFile(const char* filename) {
    return filename && std::strcmp(filename, kRomFontFile) == 0;
}

bool RomFontIsPath(const char* path) {
    if (!path || !path[0]) return false;
    if (std::strcmp(path, kRomFontFile) == 0) return true;
    const size_t plen = std::strlen(path);
    const size_t tlen = std::strlen(kRomFontFile);
    return plen > tlen && path[plen - tlen - 1] == '/' && std::strcmp(path + plen - tlen, kRomFontFile) == 0;
}

bool RomFontSupported() {
    const esp_partition_t* part = FindPartition();
    return part != nullptr && part->size > kHeaderSize;
}

RomFontInfo RomFontQuery() {
    std::lock_guard<std::mutex> lock(s_mutex);
    if (!s_probed) {
        ProbeLocked();
    }
    return s_cached_info;
}

void RomFontReleaseCache() {
    std::lock_guard<std::mutex> lock(s_mutex);
    s_pinned_mapping.reset();
}

std::shared_ptr<const RomFontMapping> RomFontAcquire() {
    std::lock_guard<std::mutex> lock(s_mutex);
    if (s_writing) return {};
    if (s_pinned_mapping) return s_pinned_mapping;
    if (auto existing = s_active_mapping.lock()) {
        s_pinned_mapping = existing;
        return existing;
    }
    if (!s_probed) {
        ProbeLocked();
    }
    if (!s_cached_info.installed) return {};
    // esp_partition_mmap freezes Flash/PSRAM cache; never invoke it from a PSRAM-stacked task.
    volatile int stack_probe = 0;
    if (!esp_ptr_internal(const_cast<int*>(&stack_probe))) {
        ESP_LOGE(TAG, "RomFontAcquire requires pre-mapped ROM font when called from PSRAM stack");
        return {};
    }
    const esp_partition_t* part = FindPartition();
    if (!part || s_cached_info.size_bytes == 0 || s_cached_info.size_bytes > part->size - kHeaderSize) {
        return {};
    }

    const void* mapped = nullptr;
    esp_partition_mmap_handle_t handle = 0;
    const size_t map_bytes = kHeaderSize + s_cached_info.size_bytes;
    const esp_err_t err = esp_partition_mmap(part, 0, map_bytes, ESP_PARTITION_MMAP_DATA, &mapped, &handle);
    if (err != ESP_OK || !mapped) {
        ESP_LOGE(TAG, "esp_partition_mmap(user_font bytes=%u) failed: %s",
                 static_cast<unsigned>(map_bytes), esp_err_to_name(err));
        return {};
    }

    RomFontHeader hdr{};
    std::memcpy(&hdr, mapped, sizeof(hdr));
    if (!ValidateHeader(hdr, part->size)) {
        esp_partition_munmap(handle);
        s_probed = false;
        ProbeLocked();
        return {};
    }

    auto mapping = std::make_shared<RomFontMapping>();
    mapping->data = static_cast<const uint8_t*>(mapped) + kHeaderSize;
    mapping->size = hdr.data_size;
    mapping->generation = s_generation;
    mapping->handle = handle;
    s_pinned_mapping = mapping;
    s_active_mapping = mapping;
    ESP_LOGI(TAG, "mmap ready name=%s size=%u ptr=%p", hdr.display_name, static_cast<unsigned>(hdr.data_size),
             static_cast<const void*>(mapping->data));
    return mapping;
}

bool RomFontEnsureMapped() {
    return RomFontAcquire() != nullptr;
}

RomFontStatus RomFontInstallFromFile(const char* sd_path, const char* filename,
                                     const std::function<void(int pct, const char* stage)>& on_progress,
                                     const std::atomic<bool>* cancel) {
#if CONFIG_METALIO_LINKUI
    (void)sd_path;
    (void)filename;
    (void)on_progress;
    (void)cancel;
    return RomFontStatus::kUnsupported;
#else
    const esp_partition_t* part = FindPartition();
    if (!part || part->size <= kHeaderSize) return RomFontStatus::kUnsupported;
    if (!sd_path || !sd_path[0] || !ValidTtfExtension(filename)) return RomFontStatus::kInvalidFile;

    const size_t capacity = part->size - kHeaderSize;
    uint32_t file_size = 0;
    {
        SdAccessTransaction access;
        if (!access) return RomFontStatus::kIoError;
        struct stat st{};
        if (stat(sd_path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 128) {
            return RomFontStatus::kIoError;
        }
        if (static_cast<uint64_t>(st.st_size) > capacity) {
            return RomFontStatus::kTooLarge;
        }
        file_size = static_cast<uint32_t>(st.st_size);
        FILE* fp = std::fopen(sd_path, "rb");
        if (!fp) return RomFontStatus::kIoError;
        uint8_t head[4] = {};
        const size_t got = std::fread(head, 1, sizeof(head), fp);
        std::fclose(fp);
        if (got != sizeof(head) || !ValidSfntMagic(head)) {
            return RomFontStatus::kInvalidFile;
        }
    }

    // Ensure no FreeType face still references the existing XIP mmap before erasing Flash.
    {
        std::unique_lock<std::mutex> lock(s_mutex);
        if (s_writing) return RomFontStatus::kInUse;
        s_pinned_mapping.reset();
        for (int wait = 0; wait < 50 && !s_active_mapping.expired(); ++wait) {
            lock.unlock();
            vTaskDelay(pdMS_TO_TICKS(10));
            lock.lock();
        }
        if (!s_active_mapping.expired()) {
            ESP_LOGW(TAG, "cannot flash user_font while mmap is still in use");
            return RomFontStatus::kInUse;
        }
        s_writing = true;
    }

    struct WriteGuard {
        ~WriteGuard() {
            std::lock_guard<std::mutex> lock(s_mutex);
            ++s_generation;
            s_probed = false;
            ProbeLocked();
            s_writing = false;
        }
    } guard;

#if !CONFIG_EINK_MINIMAL_UI
    PowerNeedHold awake(PowerNeed::StandbyInhibit);
    PowerCpuWorkHold cpu_work;
#endif

    auto* buf = static_cast<uint8_t*>(heap_caps_malloc(kSectorSize, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    if (!buf) return RomFontStatus::kNoMemory;
    struct BufFree {
        uint8_t* ptr;
        ~BufFree() { heap_caps_free(ptr); }
    } buf_guard{buf};

    if (on_progress) on_progress(1, "正在准备 ROM 分区...");

    // Step 1: Erase header sector first so any power loss mid-write leaves the slot cleanly empty.
    if (esp_partition_erase_range(part, 0, kSectorSize) != ESP_OK) {
        ESP_LOGE(TAG, "erase header sector failed");
        return RomFontStatus::kFlashError;
    }
    vTaskDelay(pdMS_TO_TICKS(1));

    // Step 2: Stream from SD card, erasing & writing payload starting at 0x1000.
    uint32_t payload_crc = 0;
    {
        SdAccessTransaction access;
        if (!access) return RomFontStatus::kIoError;
        FILE* fp = std::fopen(sd_path, "rb");
        if (!fp) return RomFontStatus::kIoError;
        struct FileClose {
            FILE* f;
            ~FileClose() { if (f) std::fclose(f); }
        } file_guard{fp};

        const uint32_t total_erase = (file_size + kSectorSize - 1) / kSectorSize * kSectorSize;
        uint32_t erased_end = 0;
        uint32_t written = 0;
        int last_pct = 1;

        while (written < file_size) {
            if (cancel && cancel->load(std::memory_order_acquire)) {
                return RomFontStatus::kCancelled;
            }
            if (written >= erased_end) {
                const uint32_t remain = total_erase - erased_end;
                const uint32_t chunk = std::min<uint32_t>(remain, kEraseChunk);
                if (esp_partition_erase_range(part, kHeaderSize + erased_end, chunk) != ESP_OK) {
                    ESP_LOGE(TAG, "erase payload offset=0x%x size=%u failed",
                             static_cast<unsigned>(kHeaderSize + erased_end), static_cast<unsigned>(chunk));
                    return RomFontStatus::kFlashError;
                }
                erased_end += chunk;
                vTaskDelay(pdMS_TO_TICKS(1));
            }
            const size_t want = std::min<size_t>(kSectorSize, file_size - written);
            const size_t got = std::fread(buf, 1, want, fp);
            if (got != want) {
                ESP_LOGE(TAG, "SD read failed at offset=%u", static_cast<unsigned>(written));
                return RomFontStatus::kIoError;
            }
            payload_crc = esp_rom_crc32_le(payload_crc, buf, got);
            if (esp_partition_write(part, kHeaderSize + written, buf, got) != ESP_OK) {
                ESP_LOGE(TAG, "flash write failed at offset=0x%x", static_cast<unsigned>(kHeaderSize + written));
                return RomFontStatus::kFlashError;
            }
            written += static_cast<uint32_t>(got);
            const int pct = 2 + static_cast<int>((static_cast<uint64_t>(written) * 83) / file_size);
            if (pct != last_pct) {
                last_pct = pct;
                if (on_progress) on_progress(pct, "正在烧录字体到 ROM...");
                vTaskDelay(pdMS_TO_TICKS(1));
            }
        }
    }

    // Step 3: Read-back verify CRC32 across the entire written payload.
    if (on_progress) on_progress(86, "正在校验 ROM 字库...");
    uint32_t verify_crc = 0;
    uint32_t verified = 0;
    int last_vpct = 86;
    while (verified < file_size) {
        if (cancel && cancel->load(std::memory_order_acquire)) {
            return RomFontStatus::kCancelled;
        }
        const size_t want = std::min<size_t>(kSectorSize, file_size - verified);
        if (esp_partition_read(part, kHeaderSize + verified, buf, want) != ESP_OK) {
            return RomFontStatus::kFlashError;
        }
        verify_crc = esp_rom_crc32_le(verify_crc, buf, want);
        verified += static_cast<uint32_t>(want);
        const int pct = 86 + static_cast<int>((static_cast<uint64_t>(verified) * 12) / file_size);
        if (pct != last_vpct) {
            last_vpct = pct;
            if (on_progress) on_progress(pct, "正在校验 ROM 字库...");
            vTaskDelay(pdMS_TO_TICKS(1));
        }
    }
    if (verify_crc != payload_crc) {
        ESP_LOGE(TAG, "verify CRC mismatch expected=0x%08x actual=0x%08x",
                 static_cast<unsigned>(payload_crc), static_cast<unsigned>(verify_crc));
        return RomFontStatus::kVerifyFailed;
    }

    // Step 4: Commit header sector last.
    std::memset(buf, 0, kHeaderSize);
    auto* hdr = reinterpret_cast<RomFontHeader*>(buf);
    std::memcpy(hdr->magic, kMagic, sizeof(kMagic));
    hdr->version = kFormatVersion;
    hdr->data_offset = kHeaderSize;
    hdr->data_size = file_size;
    hdr->data_crc32 = payload_crc;
    hdr->format = kFontFormatTtf;
    std::snprintf(hdr->filename, sizeof(hdr->filename), "%s", filename);
    const std::string stem = MakeDisplayStem(filename);
    std::snprintf(hdr->display_name, sizeof(hdr->display_name), "%s", stem.c_str());
    hdr->header_crc32 = ComputeHeaderCrc(*hdr);

    if (esp_partition_write(part, 0, buf, kHeaderSize) != ESP_OK) {
        ESP_LOGE(TAG, "write header sector failed");
        return RomFontStatus::kFlashError;
    }

    // Confirm committed header reads back cleanly.
    std::memset(buf, 0, kHeaderSize);
    if (esp_partition_read(part, 0, buf, kHeaderSize) != ESP_OK ||
        !ValidateHeader(*reinterpret_cast<const RomFontHeader*>(buf), part->size)) {
        ESP_LOGE(TAG, "header readback verification failed");
        return RomFontStatus::kVerifyFailed;
    }

    if (on_progress) on_progress(100, "ROM 字体烧录完成");
    ESP_LOGI(TAG, "installed ROM font name=%s bytes=%u crc=0x%08x", stem.c_str(),
             static_cast<unsigned>(file_size), static_cast<unsigned>(payload_crc));
    return RomFontStatus::kOk;
#endif
}

RomFontStatus RomFontClear() {
#if CONFIG_METALIO_LINKUI
    return RomFontStatus::kUnsupported;
#else
    const esp_partition_t* part = FindPartition();
    if (!part || part->size <= kHeaderSize) return RomFontStatus::kUnsupported;

    {
        std::unique_lock<std::mutex> lock(s_mutex);
        if (s_writing) return RomFontStatus::kInUse;
        s_pinned_mapping.reset();
        for (int wait = 0; wait < 50 && !s_active_mapping.expired(); ++wait) {
            lock.unlock();
            vTaskDelay(pdMS_TO_TICKS(10));
            lock.lock();
        }
        if (!s_active_mapping.expired()) return RomFontStatus::kInUse;
        s_writing = true;
    }

    struct WriteGuard {
        ~WriteGuard() {
            std::lock_guard<std::mutex> lock(s_mutex);
            ++s_generation;
            s_probed = false;
            ProbeLocked();
            s_writing = false;
        }
    } guard;

#if !CONFIG_EINK_MINIMAL_UI
    PowerNeedHold awake(PowerNeed::StandbyInhibit);
    PowerCpuWorkHold cpu_work;
#endif
    if (esp_partition_erase_range(part, 0, kSectorSize) != ESP_OK) {
        return RomFontStatus::kFlashError;
    }
    ESP_LOGI(TAG, "cleared user_font partition");
    return RomFontStatus::kOk;
#endif
}

const char* RomFontStatusText(RomFontStatus status) {
    switch (status) {
        case RomFontStatus::kOk: return "烧录完成";
        case RomFontStatus::kUnsupported: return "当前分区不支持 ROM 字库";
        case RomFontStatus::kInvalidFile: return "字体文件格式无效（仅支持 TTF/OTF）";
        case RomFontStatus::kTooLarge: return "字体文件超过 10 MB ROM 上限";
        case RomFontStatus::kInUse: return "ROM 字体正在使用中，请稍后重试";
        case RomFontStatus::kIoError: return "读取 SD 卡字体失败";
        case RomFontStatus::kFlashError: return "写入 Flash 失败";
        case RomFontStatus::kVerifyFailed: return "ROM 校验失败，请重试";
        case RomFontStatus::kCancelled: return "已取消烧录";
        case RomFontStatus::kNoMemory: return "内存不足，请稍后重试";
    }
    return "烧录失败";
}
