#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <zlib.h>

#define STBI_NO_STDIO
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#define STB_IMAGE_IMPLEMENTATION
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-function"
#include "stb_image.h"
#pragma clang diagnostic pop

#include <esp_heap_caps.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include "boards/common/storage/sd_access.h"
#include "font_builtin.h"
#include "ibr_pal/ibr_pal.h"
#include "ibr_ui/ibr_local_provider.h"
#include "ibr_ui/ibr_shell.h"
#include "ikb/ikb_book.h"
#include "ikb/ikb_chapter.h"
#include "ikb/ikb_codec.h"
#include "infra/image/image_decode.h"
#include "infra/inkbook/ibr_pal_fs_esp32.h"
#include "infra/inkbook/ibr_pal_image_esp32.h"
#include "infra/inkbook/ibr_pal_mem_esp32.h"
#include "infra/inkbook/ibr_pal_task_esp32.h"
#include "infra/tasks/task_create.h"
#include "weread/weread.h"
#include "weread/weread_ikb.h"
#include "weread_app/rd_source_weread.h"
#include "weread_app/weread_provider.h"

namespace fs = std::filesystem;

/* ============================================================================
 * 1. Host Simulation of ESP-IDF heap_caps, FreeRTOS, FirmwareCreateTask & SdAccess
 * ========================================================================== */
namespace {

struct SimHeapState {
    std::mutex mu;
    size_t     internal_free = 160u * 1024u;
    size_t     psram_capacity = 16u * 1024u * 1024u;
    size_t     psram_used = 0u;
    size_t     psram_min_free = 16u * 1024u * 1024u;
};

SimHeapState g_sim_heap;

struct SimAllocHdr {
    size_t   bytes;
    uint32_t caps;
    uint32_t magic;
    alignas(std::max_align_t) uint8_t payload[];
};

constexpr uint32_t kSimAllocMagic = 0x53484550u;

struct WorkerExitException {};

thread_local void    *tl_task_token = nullptr;
thread_local uint32_t tl_stack_bytes = 32768u;
thread_local uint32_t tl_stack_caps = 0u;

struct TaskContractAudit {
    std::atomic<uint32_t> io_creates{0u};
    std::atomic<uint32_t> pre_creates{0u};
    std::atomic<uint32_t> internal_deletes{0u};
    std::atomic<uint32_t> caps_deletes{0u};
};

TaskContractAudit g_task_audit;

struct SimSemaphore {
    std::mutex              mu;
    std::condition_variable cv;
    bool                    is_mutex = false;
    unsigned                count = 0u;
};

struct SimSdState {
    std::mutex              mu;
    bool                    mounted = true;
    bool                    quiescing = false;
    unsigned                mount_gen = 1u;
    unsigned                active_transactions = 0u;
    unsigned                active_permits = 0u;
    StorageError            unavailable{StorageErrorCode::NotReady, StorageStage::Access, ENODEV};
    ibr_pal_fs_esp32_t     *bound_fs = nullptr;
};

SimSdState g_sim_sd;

void SimulatedSdUnmount() {
    /* Strict hardware contract: SD card unmount MUST only occur after quiescing,
     * with ZERO active transactions/permits and ZERO open FILE* handles! */
    assert(SdAccessIsQuiescing());
    assert(SdAccessIsIdle());
    if (g_sim_sd.bound_fs != nullptr) {
        assert(ibr_pal_fs_esp32_open_handle_count(g_sim_sd.bound_fs) == 0u);
    }
    SdAccessSetMounted(false);
}

void SimulatedSdRemount() {
    SdAccessSetMounted(true);
    SdAccessResume();
}

}  // namespace

extern "C" {

void *heap_caps_malloc(size_t size, uint32_t caps) {
    const size_t eff = (size == 0u) ? 1u : size;
    if ((caps & MALLOC_CAP_SPIRAM) != 0u) {
        std::lock_guard<std::mutex> guard(g_sim_heap.mu);
        if (g_sim_heap.psram_used + eff > g_sim_heap.psram_capacity) {
            return nullptr;
        }
        g_sim_heap.psram_used += eff;
        const size_t rem = g_sim_heap.psram_capacity - g_sim_heap.psram_used;
        if (rem < g_sim_heap.psram_min_free) {
            g_sim_heap.psram_min_free = rem;
        }
    }
    auto *hdr = static_cast<SimAllocHdr *>(std::malloc(sizeof(SimAllocHdr) + eff));
    if (hdr == nullptr) {
        if ((caps & MALLOC_CAP_SPIRAM) != 0u) {
            std::lock_guard<std::mutex> guard(g_sim_heap.mu);
            g_sim_heap.psram_used -= eff;
        }
        return nullptr;
    }
    hdr->bytes = eff;
    hdr->caps  = caps;
    hdr->magic = kSimAllocMagic;
    return hdr->payload;
}

void heap_caps_free(void *ptr) {
    if (ptr == nullptr) {
        return;
    }
    auto *hdr = reinterpret_cast<SimAllocHdr *>(
        static_cast<uint8_t *>(ptr) - offsetof(SimAllocHdr, payload));
    assert(hdr->magic == kSimAllocMagic);
    hdr->magic = 0u;
    if ((hdr->caps & MALLOC_CAP_SPIRAM) != 0u) {
        std::lock_guard<std::mutex> guard(g_sim_heap.mu);
        g_sim_heap.psram_used = (g_sim_heap.psram_used >= hdr->bytes)
                              ? (g_sim_heap.psram_used - hdr->bytes)
                              : 0u;
    }
    std::free(hdr);
}

size_t heap_caps_get_free_size(uint32_t caps) {
    std::lock_guard<std::mutex> guard(g_sim_heap.mu);
    if ((caps & MALLOC_CAP_SPIRAM) != 0u) {
        return (g_sim_heap.psram_capacity > g_sim_heap.psram_used)
             ? (g_sim_heap.psram_capacity - g_sim_heap.psram_used)
             : 0u;
    }
    return g_sim_heap.internal_free;
}

size_t heap_caps_get_largest_free_block(uint32_t caps) {
    return heap_caps_get_free_size(caps);
}

size_t heap_caps_get_minimum_free_size(uint32_t caps) {
    std::lock_guard<std::mutex> guard(g_sim_heap.mu);
    if ((caps & MALLOC_CAP_SPIRAM) != 0u) {
        return g_sim_heap.psram_min_free;
    }
    return g_sim_heap.internal_free;
}

int64_t esp_timer_get_time(void) {
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::microseconds>(now).count();
}

TaskHandle_t xTaskGetCurrentTaskHandle(void) {
    if (tl_task_token == nullptr) {
        static thread_local int anchor = 0;
        tl_task_token = &anchor;
    }
    return tl_task_token;
}

UBaseType_t uxTaskGetStackHighWaterMark(TaskHandle_t /*task*/) {
    return (tl_stack_bytes > 2048u) ? (tl_stack_bytes - 2048u) : 1024u;
}

void vTaskDelete(TaskHandle_t task) {
    assert(task == nullptr);
    /* Internal-stack tasks (stack_caps == 0) MUST exit via vTaskDelete. */
    assert(tl_stack_caps == 0u);
    g_task_audit.internal_deletes.fetch_add(1u, std::memory_order_relaxed);
    throw WorkerExitException{};
}

void vTaskDeleteWithCaps(TaskHandle_t task) {
    assert(task == nullptr);
    /* WithCaps tasks (stack_caps != 0) MUST exit via vTaskDeleteWithCaps. */
    assert(tl_stack_caps != 0u);
    g_task_audit.caps_deletes.fetch_add(1u, std::memory_order_relaxed);
    throw WorkerExitException{};
}

BaseType_t FirmwareCreateTask(TaskFunction_t entry, const char *name, uint32_t stack_bytes,
                              void *argument, UBaseType_t /*priority*/, TaskHandle_t *handle,
                              BaseType_t /*core*/, uint32_t stack_caps) {
    assert(entry != nullptr);
    assert(name != nullptr);
    if (std::strcmp(name, "ibr_io") == 0) {
        /* NVS/Flash safety contract: ibr_io MUST use internal SRAM stack (stack_caps == 0). */
        assert(stack_caps == 0u);
        g_task_audit.io_creates.fetch_add(1u, std::memory_order_relaxed);
    } else if (std::strcmp(name, "ibr_pre") == 0) {
        /* Pure raster pre-render worker MUST use PSRAM stack. */
        assert((stack_caps & MALLOC_CAP_SPIRAM) != 0u);
        g_task_audit.pre_creates.fetch_add(1u, std::memory_order_relaxed);
    }
    auto *token = new int(1);
    if (handle != nullptr) {
        *handle = token;
    }
    std::thread([entry, argument, stack_bytes, stack_caps, token]() {
        tl_task_token  = token;
        tl_stack_bytes = stack_bytes;
        tl_stack_caps  = stack_caps;
        try {
            entry(argument);
        } catch (const WorkerExitException &) {
        }
        delete token;
    }).detach();
    return pdPASS;
}

SemaphoreHandle_t xSemaphoreCreateMutex(void) {
    auto *s = new SimSemaphore();
    s->is_mutex = true;
    s->count    = 1u;
    return s;
}

SemaphoreHandle_t xSemaphoreCreateBinary(void) {
    auto *s = new SimSemaphore();
    s->is_mutex = false;
    s->count    = 0u;
    return s;
}

BaseType_t xSemaphoreTake(SemaphoreHandle_t raw, TickType_t ticks) {
    auto *s = static_cast<SimSemaphore *>(raw);
    assert(s != nullptr);
    std::unique_lock<std::mutex> lk(s->mu);
    if (ticks == portMAX_DELAY) {
        s->cv.wait(lk, [s]() { return s->count > 0u; });
    } else if (!s->cv.wait_for(lk, std::chrono::milliseconds(ticks), [s]() { return s->count > 0u; })) {
        return pdFALSE;
    }
    s->count--;
    return pdTRUE;
}

BaseType_t xSemaphoreGive(SemaphoreHandle_t raw) {
    auto *s = static_cast<SimSemaphore *>(raw);
    assert(s != nullptr);
    {
        std::lock_guard<std::mutex> lk(s->mu);
        s->count = 1u;
    }
    s->cv.notify_one();
    return pdTRUE;
}

void vSemaphoreDelete(SemaphoreHandle_t raw) {
    delete static_cast<SimSemaphore *>(raw);
}

}  // extern "C"

/* Simulated SdAccess implementation */
void SdAccessConfigureCacheRelease(void (* /*release*/)()) {}

void SdAccessQuiesce() {
    std::lock_guard<std::mutex> lk(g_sim_sd.mu);
    g_sim_sd.quiescing = true;
}

void SdAccessResume() {
    std::lock_guard<std::mutex> lk(g_sim_sd.mu);
    g_sim_sd.quiescing = false;
}

bool SdAccessIsQuiescing() {
    std::lock_guard<std::mutex> lk(g_sim_sd.mu);
    return g_sim_sd.quiescing;
}

bool SdAccessIsIdle() {
    size_t open_files = 0u;
    ibr_pal_fs_esp32_t *fs_ptr = nullptr;
    unsigned active_tx = 0u;
    unsigned active_perm = 0u;
    {
        std::lock_guard<std::mutex> lk(g_sim_sd.mu);
        active_tx   = g_sim_sd.active_transactions;
        active_perm = g_sim_sd.active_permits;
        fs_ptr      = g_sim_sd.bound_fs;
    }
    if (fs_ptr != nullptr) {
        open_files = ibr_pal_fs_esp32_open_handle_count(fs_ptr);
    }
    return active_tx == 0u && active_perm == 0u && open_files == 0u;
}

void SdAccessSetMounted(bool mounted, StorageError unavailable) {
    std::lock_guard<std::mutex> lk(g_sim_sd.mu);
    g_sim_sd.mounted = mounted;
    if (unavailable) {
        g_sim_sd.unavailable = unavailable;
    } else {
        g_sim_sd.unavailable = {StorageErrorCode::NotReady, StorageStage::Access, ENODEV};
    }
    g_sim_sd.mount_gen++;
}

StorageError SdAccessStatus() {
    std::lock_guard<std::mutex> lk(g_sim_sd.mu);
    if (!g_sim_sd.mounted) {
        return g_sim_sd.unavailable;
    }
    if (g_sim_sd.quiescing) {
        return {StorageErrorCode::Busy, StorageStage::Access, EBUSY};
    }
    return {};
}

unsigned SdAccessMountGeneration() {
    std::lock_guard<std::mutex> lk(g_sim_sd.mu);
    return g_sim_sd.mount_gen;
}

SdAccessPermit::SdAccessPermit() {
    std::lock_guard<std::mutex> lk(g_sim_sd.mu);
    if (g_sim_sd.mounted) {
        g_sim_sd.active_permits++;
        acquired_ = true;
    }
}

SdAccessPermit::~SdAccessPermit() {
    if (acquired_) {
        std::lock_guard<std::mutex> lk(g_sim_sd.mu);
        assert(g_sim_sd.active_permits > 0u);
        g_sim_sd.active_permits--;
    }
}

SdAccessTransaction::SdAccessTransaction() : admitted_(false) {
    std::lock_guard<std::mutex> lk(g_sim_sd.mu);
    if (g_sim_sd.mounted && !g_sim_sd.quiescing) {
        g_sim_sd.active_transactions++;
        admitted_ = true;
    } else if (!g_sim_sd.mounted) {
        error_ = g_sim_sd.unavailable;
    } else {
        error_ = {StorageErrorCode::Busy, StorageStage::Access, EBUSY};
    }
}

SdAccessTransaction::~SdAccessTransaction() {
    if (admitted_) {
        std::lock_guard<std::mutex> lk(g_sim_sd.mu);
        assert(g_sim_sd.active_transactions > 0u);
        g_sim_sd.active_transactions--;
    }
}

/* Host DecodeImageToL8 mock backed by stb_image for ibr_pal_image_esp32.cc */
bool DecodeImageToL8(const uint8_t *data, size_t len, int /*max_w*/, int /*max_h*/,
                     RasterImage &out, ImageDecodeCancelled /*cancelled*/,
                     void * /*context*/, ImageDecodeError *error) {
    out.Reset();
    if (error != nullptr) {
        *error = ImageDecodeError::kNone;
    }
    if (data == nullptr || len == 0u || len > static_cast<size_t>(INT32_MAX)) {
        if (error != nullptr) {
            *error = ImageDecodeError::kInvalidArgument;
        }
        return false;
    }
    int w = 0;
    int h = 0;
    int comp = 0;
    stbi_uc *raw = stbi_load_from_memory(data, static_cast<int>(len), &w, &h, &comp, 1);
    if (raw == nullptr || w <= 0 || h <= 0) {
        if (raw != nullptr) {
            stbi_image_free(raw);
        }
        if (error != nullptr) {
            *error = ImageDecodeError::kInvalidData;
        }
        return false;
    }
    const size_t total = static_cast<size_t>(w) * static_cast<size_t>(h);
    out.pixels.assign(raw, raw + total);
    stbi_image_free(raw);
    out.width     = static_cast<uint16_t>(w);
    out.height    = static_cast<uint16_t>(h);
    out.stride    = static_cast<uint16_t>(w);
    out.binary_i1 = false;
    return true;
}

/* ============================================================================
 * 2. Test Helpers: Valid PNG Generator, IKC1/IKB1 Builders & PAL Harness
 * ========================================================================== */
namespace {

/* Generates a valid grayscale PNG of arbitrary width x height */
std::vector<uint8_t> MakeTestGrayPng(uint16_t w, uint16_t h, uint8_t seed) {
    std::vector<uint8_t> raw_scanlines;
    raw_scanlines.reserve(static_cast<size_t>(h) * (1u + w));
    for (uint16_t y = 0u; y < h; ++y) {
        raw_scanlines.push_back(0u); /* PNG filter None */
        for (uint16_t x = 0u; x < w; ++x) {
            raw_scanlines.push_back(static_cast<uint8_t>((x * 13u + y * 29u + seed * 47u) & 0xFFu));
        }
    }
    uLongf zcap = compressBound(static_cast<uLong>(raw_scanlines.size()));
    std::vector<uint8_t> zdat(zcap);
    assert(compress2(zdat.data(), &zcap, raw_scanlines.data(),
                     static_cast<uLong>(raw_scanlines.size()), Z_BEST_SPEED) == Z_OK);
    zdat.resize(zcap);

    std::vector<uint8_t> png = {0x89u, 0x50u, 0x4Eu, 0x47u, 0x0Du, 0x0Au, 0x1Au, 0x0Au};
    auto append_chunk = [&](const char type[4], const uint8_t *payload, size_t plen) {
        auto push_be32 = [&](uint32_t v) {
            png.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
            png.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
            png.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
            png.push_back(static_cast<uint8_t>(v & 0xFFu));
        };
        push_be32(static_cast<uint32_t>(plen));
        const size_t type_off = png.size();
        png.insert(png.end(), type, type + 4);
        if (plen > 0u && payload != nullptr) {
            png.insert(png.end(), payload, payload + plen);
        }
        const uint32_t crc = static_cast<uint32_t>(
            crc32(0L, png.data() + type_off, static_cast<uInt>(4u + plen)));
        push_be32(crc);
    };

    uint8_t ihdr[13] = {
        static_cast<uint8_t>(w >> 8), static_cast<uint8_t>(w & 0xFFu),
        static_cast<uint8_t>(h >> 8), static_cast<uint8_t>(h & 0xFFu),
        8u, 0u, 0u, 0u, 0u
    };
    append_chunk("IHDR", ihdr, sizeof(ihdr));
    append_chunk("IDAT", zdat.data(), zdat.size());
    append_chunk("IEND", nullptr, 0u);
    return png;
}

struct BufIoCtx {
    std::vector<uint8_t> buf;
};

ikb_err_t VecReadAt(void *raw, uint64_t offset, void *dst, size_t n) {
    auto *c = static_cast<BufIoCtx *>(raw);
    if (offset > c->buf.size() || n > c->buf.size() - static_cast<size_t>(offset)) {
        return IKB_ERR_FORMAT;
    }
    if (n > 0u) {
        std::memcpy(dst, c->buf.data() + static_cast<size_t>(offset), n);
    }
    return IKB_OK;
}

ikb_err_t VecWriteAt(void *raw, uint64_t offset, const void *src, size_t n) {
    auto *c = static_cast<BufIoCtx *>(raw);
    const size_t end = static_cast<size_t>(offset) + n;
    if (end > c->buf.size()) {
        c->buf.resize(end, 0u);
    }
    if (n > 0u) {
        std::memcpy(c->buf.data() + static_cast<size_t>(offset), src, n);
    }
    return IKB_OK;
}

ikb_err_t VecGetSize(void *raw, uint64_t *out) {
    *out = static_cast<BufIoCtx *>(raw)->buf.size();
    return IKB_OK;
}

ikb_err_t VecSync(void * /*raw*/) {
    return IKB_OK;
}

void *StdAlloc(void * /*ctx*/, size_t sz) {
    return std::malloc(sz == 0u ? 1u : sz);
}

void StdFree(void * /*ctx*/, void *p) {
    std::free(p);
}

const ikb_alloc_t kStdIkbAlloc = {StdAlloc, StdFree, nullptr};

ikb_err_t EmitPngImageBlob(uint16_t image_index, ikb_sink_fn write_fn, void *sink, void *ctx) {
    const auto *png_images = static_cast<const std::vector<std::vector<uint8_t>> *>(ctx);
    if (!png_images || image_index >= png_images->size()) {
        return IKB_ERR_INVALID_ARG;
    }
    const auto &blob = (*png_images)[image_index];
    return write_fn(sink, blob.data(), blob.size());
}

std::vector<uint8_t> BuildValidIkcBytes(uint32_t chapter_uid,
                                        const std::string &body_text,
                                        const std::vector<std::vector<uint8_t>> &png_images,
                                        uint16_t img_w = 160u,
                                        uint16_t img_h = 100u) {
    std::string full_text;
    std::vector<uint32_t> img_offsets;
    full_text.reserve(body_text.size() + png_images.size() * 16u);

    const std::string heading = "第" + std::to_string(chapter_uid) + "章 墨水屏架构压测\n";
    full_text += heading;
    const uint32_t heading_len = static_cast<uint32_t>(heading.size() - 1u);

    size_t chunk_step = png_images.empty() ? body_text.size()
                                           : std::max<size_t>(1u, body_text.size() / (png_images.size() + 1u));
    size_t cursor = 0u;
    for (size_t i = 0u; i < png_images.size(); ++i) {
        size_t next_pos = std::min(body_text.size(), cursor + chunk_step);
        while (next_pos < body_text.size() && (static_cast<uint8_t>(body_text[next_pos]) & 0xC0u) == 0x80u) {
            ++next_pos;
        }
        full_text.append(body_text, cursor, next_pos - cursor);
        cursor = next_pos;
        if (!full_text.empty() && full_text.back() != '\n') {
            full_text.push_back('\n');
        }
        img_offsets.push_back(static_cast<uint32_t>(full_text.size()));
        full_text += "\xEF\xBF\xBC\n"; /* U+FFFC object replacement */
    }
    full_text.append(body_text, cursor, body_text.size() - cursor);
    while (!full_text.empty() && full_text.back() == '\n') {
        full_text.pop_back();
    }

    ikb_span_t heading_span{};
    heading_span.text_offset = 0u;
    heading_span.length      = heading_len;
    heading_span.kind        = static_cast<uint8_t>(IKB_SPAN_HEADING);
    heading_span.arg         = 1u;
    heading_span.flags       = 0u;

    const char *kAltText = "测试插图";
    const uint16_t kAltLen = static_cast<uint16_t>(std::strlen(kAltText));
    std::vector<ikc_image_input_t> imgs(png_images.size());
    for (size_t i = 0u; i < png_images.size(); ++i) {
        imgs[i].text_offset = img_offsets[i];
        imgs[i].orig_w      = img_w;
        imgs[i].orig_h      = img_h;
        imgs[i].enc_w       = img_w;
        imgs[i].enc_h       = img_h;
        imgs[i].stride      = 0u;
        imgs[i].pixel_fmt   = static_cast<uint8_t>(IKB_PIX_PNG);
        imgs[i].codec       = static_cast<uint8_t>(IKB_CODEC_RAW);
        imgs[i].flags       = 0u;
        imgs[i].alt         = kAltText;
        imgs[i].alt_len     = kAltLen;
        imgs[i].raw_size    = static_cast<uint32_t>(png_images[i].size());
    }

    const char *kFnText = "架构脚注：零浮点排版与按需单图解码验证。";
    ikc_footnote_input_t fn{};
    fn.text_offset = heading_len;
    fn.text        = kFnText;
    fn.text_len    = static_cast<uint16_t>(std::strlen(kFnText));
    fn.flags       = 0u;

    ikc_build_meta_t in{};
    in.chapter_uid    = chapter_uid;
    in.flags          = IKC_FLAG_TEXT_VERBATIM;
    in.text_codec     = static_cast<uint8_t>(IKB_CODEC_RAW);
    in.compute_utf16  = true;
    in.text           = full_text.data();
    in.text_size      = static_cast<uint32_t>(full_text.size());
    in.spans          = &heading_span;
    in.span_count     = 1u;
    in.footnotes      = &fn;
    in.footnote_count = 1u;
    in.images         = imgs.empty() ? nullptr : imgs.data();
    in.image_count    = static_cast<uint16_t>(imgs.size());

    BufIoCtx out_buf;
    ikb_io_t io{};
    io.read_at  = VecReadAt;
    io.write_at = VecWriteAt;
    io.get_size = VecGetSize;
    io.sync     = VecSync;
    io.ctx      = &out_buf;

    ikc_header_t hdr{};
    assert(ikc_write(&io, &in, EmitPngImageBlob,
                     const_cast<void *>(static_cast<const void *>(&png_images)),
                     &kStdIkbAlloc, &hdr) == IKB_OK);
    return out_buf.buf;
}

std::vector<uint8_t> BuildValidIkbBytes(const std::string &title,
                                        const std::vector<std::pair<uint32_t, std::vector<uint8_t>>> &chapters) {
    BufIoCtx out_buf;
    ikb_io_t io{};
    io.read_at  = VecReadAt;
    io.write_at = VecWriteAt;
    io.get_size = VecGetSize;
    io.sync     = VecSync;
    io.ctx      = &out_buf;

    uint8_t meta_raw[512];
    size_t meta_len = 0u;
    assert(ikb_meta_append_str(meta_raw, sizeof(meta_raw), &meta_len,
                               IKB_META_TITLE, title.c_str(), title.size()) == IKB_OK);
    assert(ikb_meta_append_str(meta_raw, sizeof(meta_raw), &meta_len,
                               IKB_META_AUTHOR, "PseudoPower", 11u) == IKB_OK);
    ikb_book_meta_buf_t meta_buf{};
    meta_buf.data       = meta_raw;
    meta_buf.size       = static_cast<uint32_t>(meta_len);
    meta_buf.book_flags = 0u;

    std::vector<ikb_toc_input_t> toc(chapters.size());
    std::vector<std::string> toc_titles(chapters.size());
    for (size_t i = 0u; i < chapters.size(); ++i) {
        toc_titles[i]         = "第 " + std::to_string(i + 1u) + " 章";
        toc[i].chapter_index  = static_cast<uint32_t>(i);
        toc[i].text_offset    = 0u;
        toc[i].title          = toc_titles[i].c_str();
        toc[i].title_len      = static_cast<uint16_t>(toc_titles[i].size());
        toc[i].level          = 0u;
        toc[i].flags          = 0u;
    }

    ikb_merger_t merger{};
    assert(ikb_merge_begin(&merger, &io, &meta_buf, nullptr,
                           toc.data(), static_cast<uint32_t>(toc.size()),
                           static_cast<uint32_t>(chapters.size()),
                           &kStdIkbAlloc) == IKB_OK);
    for (const auto &ch : chapters) {
        BufIoCtx ch_ctx{ch.second};
        ikb_io_t ch_io{};
        ch_io.read_at  = VecReadAt;
        ch_io.get_size = VecGetSize;
        ch_io.ctx      = &ch_ctx;
        assert(ikb_merge_add_ikc(&merger, &ch_io, true) == IKB_OK);
    }
    assert(ikb_merge_finish(&merger) == IKB_OK);
    return out_buf.buf;
}

void WriteBytesFile(const fs::path &p, const void *data, size_t len) {
    fs::create_directories(p.parent_path());
    FILE *fp = std::fopen(p.c_str(), "wb");
    assert(fp != nullptr);
    if (len > 0u) {
        assert(std::fwrite(data, 1u, len, fp) == len);
    }
    assert(std::fclose(fp) == 0);
}

std::vector<uint8_t> ReadBytesFile(const fs::path &p) {
    FILE *fp = std::fopen(p.c_str(), "rb");
    assert(fp != nullptr);
    assert(std::fseek(fp, 0, SEEK_END) == 0);
    const long sz = std::ftell(fp);
    assert(sz >= 0);
    assert(std::fseek(fp, 0, SEEK_SET) == 0);
    std::vector<uint8_t> out(static_cast<size_t>(sz));
    if (sz > 0) {
        assert(std::fread(out.data(), 1u, out.size(), fp) == out.size());
    }
    std::fclose(fp);
    return out;
}

struct Esp32PalHarness {
    ibr_display_caps_t     caps{};
    uint32_t               present_count = 0u;
    uint32_t               wave_counts[3]{};
    std::atomic<uint32_t>  wake_count{0u};
    bool                   net_online = false;

    ibr_pal_mem_esp32_t   *mem = nullptr;
    ibr_pal_fs_esp32_t    *fs = nullptr;
    ibr_pal_task_esp32_t  *task = nullptr;
    ibr_pal_image_esp32_t *img = nullptr;
    rd_builtin_font_t      ui_builtin{};
    rd_builtin_font_t      book_builtin{};
    ibr_pal_t              pal{};

    static void GetCapsCb(void *raw, ibr_display_caps_t *out) {
        *out = static_cast<Esp32PalHarness *>(raw)->caps;
    }

    static ikb_err_t PresentCb(void *raw, const rd_fb_t *fb, ibr_waveform_t wave) {
        auto *h = static_cast<Esp32PalHarness *>(raw);
        assert(fb != nullptr && fb->pixels != nullptr);
        assert(fb->width == h->caps.width && fb->height == h->caps.height);
        h->present_count++;
        if (static_cast<uint32_t>(wave) < 3u) {
            h->wave_counts[static_cast<uint32_t>(wave)]++;
        }
        return IKB_OK;
    }

    static bool PollEvtCb(void * /*raw*/, int32_t /*timeout_ms*/, ibr_event_t * /*out*/) {
        return false;
    }

    static void WakeUiCb(void *raw) {
        static_cast<Esp32PalHarness *>(raw)->wake_count.fetch_add(1u, std::memory_order_relaxed);
    }

    static int8_t BatteryCb(void * /*raw*/) { return 88; }
    static bool OnlineCb(void *raw) { return static_cast<Esp32PalHarness *>(raw)->net_online; }
    static void OpenNetCb(void * /*raw*/) {}

    void Init(uint16_t w, uint16_t h, uint8_t gray_levels, ikb_pixel_fmt_t fmt,
              const ibr_pal_mem_esp32_cfg_t *mem_cfg = nullptr,
              bool manual_io = false) {
        caps.width          = w;
        caps.height         = h;
        caps.gray_levels    = gray_levels;
        caps.native_fmt     = fmt;
        caps.has_touch      = true;
        caps.has_frontlight = (gray_levels > 2u);

        assert(ibr_pal_mem_esp32_create(&mem, mem_cfg) == IKB_OK);
        assert(ibr_pal_fs_esp32_create(&fs) == IKB_OK);
        {
            std::lock_guard<std::mutex> lk(g_sim_sd.mu);
            g_sim_sd.bound_fs = fs;
        }
        ibr_pal_task_esp32_cfg_t tcfg{};
        ibr_pal_task_esp32_cfg_default(&tcfg);
        tcfg.manual_io_mode = manual_io;
        assert(ibr_pal_task_esp32_create(&task, &tcfg) == IKB_OK);

        ibr_pal_mem_esp32_bind(mem, &pal);
        ibr_pal_fs_esp32_bind(fs, &pal);
        ibr_pal_task_esp32_bind(task, &pal);

        assert(ibr_pal_image_esp32_create(&img, &pal.large_alloc) == IKB_OK);
        ibr_pal_image_esp32_bind(img, &pal);

        rd_builtin_font_init(&ui_builtin, &pal.ui_font);
        rd_builtin_font_init(&book_builtin, &pal.book_font);

        pal.display = {GetCapsCb, PresentCb, this};
        pal.input   = {PollEvtCb, WakeUiCb, this};
        pal.sys     = {BatteryCb, OnlineCb, OpenNetCb, this};
    }

    void DestroyAndAssertClean() {
        ibr_pal_mem_esp32_stats_t mstats{};
        ibr_pal_mem_esp32_get_stats(mem, &mstats);
        assert(mstats.fast_live_bytes == 0u && mstats.fast_live_blocks == 0u);
        assert(mstats.large_live_bytes == 0u && mstats.large_live_blocks == 0u);
        assert(ibr_pal_fs_esp32_open_handle_count(fs) == 0u);
        assert(ibr_pal_fs_esp32_registered_handle_count(fs) == 0u);

        ibr_pal_image_esp32_destroy(img);
        ibr_pal_task_esp32_destroy(task);
        {
            std::lock_guard<std::mutex> lk(g_sim_sd.mu);
            g_sim_sd.bound_fs = nullptr;
        }
        ibr_pal_fs_esp32_destroy(fs);
        ibr_pal_mem_esp32_destroy(mem);
        img  = nullptr;
        task = nullptr;
        fs   = nullptr;
        mem  = nullptr;
    }
};

void SendKey(ibr_shell_t *sh, ibr_key_t key) {
    ibr_event_t ev{};
    ev.type = IBR_EVT_KEY;
    ev.key  = key;
    bool quit = false;
    assert(ibr_shell_handle_event(sh, &ev, &quit) == IKB_OK);
}

/* ============================================================================
 * Test 1: Standby SD Unmount & Pre-Sleep Late Notification Isolation
 * ========================================================================== */
void TestStandbySdUnmountAndEpochIsolation(const fs::path &root) {
    const fs::path cache_dir = root / "standby_weread";
    const fs::path books_dir = root / "standby_books";
    fs::create_directories(cache_dir);
    fs::create_directories(books_dir);

    /* Seed offline WeRead account (vid=91) with Book B0 (3 chapters):
     * - Chapter 101: ready .ikc (multi-page)
     * - Chapter 102: pending .wrc (triggers background WRA_JOB_MATERIALIZE!)
     * - Chapter 103: ready .ikc */
    {
        wr_hal_t seed_hal{};
        seed_hal.http_request = [](void *, const wr_http_req_t *, wr_http_on_header_cb,
                                   wr_http_on_body_cb, void *, wr_http_resp_t *) -> wr_err_t {
            return WR_ERR_HTTP;
        };
        seed_hal.now_ms       = [](void *) -> int64_t { return 1735600000000LL; };
        seed_hal.random_bytes = [](void *, uint8_t *p, size_t n) { std::memset(p, 0x42, n); };
        wr_client_t *sc = wr_client_create(&seed_hal, nullptr);
        assert(sc != nullptr);
        assert(wr_client_set_cache_dir(sc, cache_dir.c_str()) == WR_OK);
        wr_session_t sess{};
        std::strcpy(sess.vid, "91");
        std::strcpy(sess.access_token, "offline_tok");
        std::strcpy(sess.user_name, "测试读者");
        assert(wr_client_set_session(sc, &sess) == WR_OK);

        char acc_dir[620]{};
        assert(wr_store_account_dir(sc, acc_dir, sizeof(acc_dir)) == WR_OK);
        fs::create_directories(acc_dir);
        const std::string vid_marker = "91\n";
        WriteBytesFile(fs::path(acc_dir) / ".vid", vid_marker.data(), vid_marker.size());

        wr_book_t b0{};
        std::strcpy(b0.book_id, "B0");
        std::strcpy(b0.title, "休眠卸卡测试书");
        std::strcpy(b0.author, "墨水屏实验室");
        b0.version      = 3;
        b0.format       = WR_FORMAT_EPUB;
        b0.chapter_size = 3;
        assert(wr_store_migrate_v2(sc) == WR_OK);
        assert(wr_store_save_book_meta(sc, &b0) == WR_OK);
        assert(wr_store_save_shelf(sc, &b0, 1u) == WR_OK);

        wr_chapter_t chs[3]{};
        chs[0].chapter_uid = 101; chs[0].chapter_idx = 1; std::strcpy(chs[0].title, "第一章");
        chs[1].chapter_uid = 102; chs[1].chapter_idx = 2; std::strcpy(chs[1].title, "第二章");
        chs[2].chapter_uid = 103; chs[2].chapter_idx = 3; std::strcpy(chs[2].title, "第三章");
        assert(wr_store_save_catalog(sc, &b0, chs, 3u) == WR_OK);

        std::string long_para;
        for (int i = 0; i < 160; ++i) {
            long_para += "浅睡卸卡与唤醒续读测试段落，确保阅读锚点精确恢复且迟到通知被隔离。\n";
        }
        const auto ikc101 = BuildValidIkcBytes(101u, long_para, {});
        const auto ikc103 = BuildValidIkcBytes(103u, long_para, {});

        char p101[620]{}, p103[620]{}, pwrc102[620]{};
        assert(wr_ikc_chapter_path(sc, &b0, 101, p101, sizeof(p101)) == WR_OK);
        assert(wr_ikc_chapter_path(sc, &b0, 103, p103, sizeof(p103)) == WR_OK);
        assert(wr_offline_path(sc, &b0, 102, pwrc102, sizeof(pwrc102)) == WR_OK);
        WriteBytesFile(p101, ikc101.data(), ikc101.size());
        WriteBytesFile(p103, ikc103.data(), ikc103.size());

        /* Build minimal valid ZIP32 STORE .wrc for Chapter 102 so background materializer unpacks it */
        const std::string xhtml = "<html><body><h1>第二章</h1><p>后台迁移生成的章节正文内容。</p></body></html>";
        std::vector<uint8_t> zip_out, zip_cd;
        auto p16 = [](std::vector<uint8_t> &v, uint16_t x) {
            v.push_back(static_cast<uint8_t>(x)); v.push_back(static_cast<uint8_t>(x >> 8));
        };
        auto p32 = [&](std::vector<uint8_t> &v, uint32_t x) {
            p16(v, static_cast<uint16_t>(x)); p16(v, static_cast<uint16_t>(x >> 16));
        };
        const std::string ename = "OEBPS/c102.xhtml";
        const uint32_t ecrc = static_cast<uint32_t>(
            crc32(0L, reinterpret_cast<const Bytef *>(xhtml.data()), static_cast<uInt>(xhtml.size())));
        p32(zip_out, 0x04034B50u); p16(zip_out, 20u); p16(zip_out, 0u); p16(zip_out, 0u);
        p16(zip_out, 0u); p16(zip_out, 33u); p32(zip_out, ecrc);
        p32(zip_out, static_cast<uint32_t>(xhtml.size()));
        p32(zip_out, static_cast<uint32_t>(xhtml.size()));
        p16(zip_out, static_cast<uint16_t>(ename.size())); p16(zip_out, 0u);
        zip_out.insert(zip_out.end(), ename.begin(), ename.end());
        zip_out.insert(zip_out.end(), xhtml.begin(), xhtml.end());
        p32(zip_cd, 0x02014B50u); p16(zip_cd, 20u); p16(zip_cd, 20u); p16(zip_cd, 0u);
        p16(zip_cd, 0u); p16(zip_cd, 0u); p16(zip_cd, 33u); p32(zip_cd, ecrc);
        p32(zip_cd, static_cast<uint32_t>(xhtml.size()));
        p32(zip_cd, static_cast<uint32_t>(xhtml.size()));
        p16(zip_cd, static_cast<uint16_t>(ename.size()));
        p16(zip_cd, 0u); p16(zip_cd, 0u); p16(zip_cd, 0u); p16(zip_cd, 0u);
        p32(zip_cd, 0u); p32(zip_cd, 0u);
        zip_cd.insert(zip_cd.end(), ename.begin(), ename.end());
        const uint32_t cd_off = static_cast<uint32_t>(zip_out.size());
        zip_out.insert(zip_out.end(), zip_cd.begin(), zip_cd.end());
        p32(zip_out, 0x06054B50u); p16(zip_out, 0u); p16(zip_out, 0u);
        p16(zip_out, 1u); p16(zip_out, 1u);
        p32(zip_out, static_cast<uint32_t>(zip_cd.size())); p32(zip_out, cd_off); p16(zip_out, 0u);
        WriteBytesFile(pwrc102, zip_out.data(), zip_out.size());

        /* Also seed a local .ikb in books_dir and a stray .ikc fragment + nested cache .ikb
         * to verify local_provider ignores .ikc and skips cache_dir! */
        const auto local_ikb = BuildValidIkbBytes("本地测试书", {{101u, ikc101}});
        WriteBytesFile(books_dir / "local_sample.ikb", local_ikb.data(), local_ikb.size());
        WriteBytesFile(books_dir / "ignored_fragment.ikc", ikc101.data(), ikc101.size());
        WriteBytesFile(cache_dir / "91/books/B0/v3/book.ikb", local_ikb.data(), local_ikb.size());
        /* Remove merged book.ikb in B0 so Chapter 102 stays pending .wrc for B0! */
        fs::remove(cache_dir / "91/books/B0/v3/book.ikb");
        /* Instead place a decoy .ikb under books_dir/sub_cache and test is_subpath */
        WriteBytesFile(cache_dir / "decoy_in_cache.ikb", local_ikb.data(), local_ikb.size());

        wr_client_destroy(sc);
    }

    Esp32PalHarness h;
    h.Init(684u, 1216u, 16u, IKB_PIX_I4, nullptr, /*manual_io=*/true);

    ibr_shell_cfg_t sh_cfg{};
    ibr_shell_cfg_default(&sh_cfg);
    sh_cfg.pal             = &h.pal;
    sh_cfg.books_dir       = books_dir.c_str();
    sh_cfg.cache_dir       = cache_dir.c_str();
    sh_cfg.enable_prerender = true;

    ibr_shell_t *shell = nullptr;
    assert(ibr_shell_create(&shell, &sh_cfg) == IKB_OK);
    void *wra_ctx = nullptr;
    void *loc_ctx = nullptr;
    assert(ibr_shell_add_provider(shell, weread_provider_get(), &wra_ctx) == IKB_OK);
    assert(ibr_shell_add_provider(shell, ibr_local_provider_get(), &loc_ctx) == IKB_OK);
    assert(ibr_local_provider_book_count(loc_ctx) == 1u);
    assert(std::string(ibr_local_provider_book_title(loc_ctx, 0u)) == "本地测试书");
    assert(!h.pal.fs.is_subpath(h.pal.fs.ctx, books_dir.c_str(), cache_dir.c_str()));
    assert(h.pal.fs.is_subpath(h.pal.fs.ctx, (cache_dir / "91/books").c_str(), cache_dir.c_str()));

    assert(ibr_shell_force_present(shell) == IKB_OK);

    /* Open Book B0 -> lands on Chapter 101, page 0 */
    SendKey(shell, IBR_KEY_SELECT);
    const rd_session_t *sess = ibr_shell_reader_session(shell);
    assert(sess != nullptr && sess->active && sess->cur.valid && !sess->cur.missing);
    assert(sess->cur.chapter_uid == 101u && sess->cur.layout.page_count >= 3u);
    assert(ibr_pal_fs_esp32_open_handle_count(h.fs) >= 1u);
    assert(!SdAccessIsIdle()); /* Open FILE* prevents SD unmount! */

    /* Turn forward to the penultimate page of Chapter 101 -> triggers background
     * prefetch/materialize job for Chapter 102 (held in manual_io queue with pre-sleep epoch!) */
    while (sess->cur_page + 1u < sess->cur.layout.page_count) {
        SendKey(shell, IBR_KEY_NEXT);
    }
    const uint32_t saved_page_before_sleep = sess->cur_page;
    rd_position_t pos_before_sleep{};
    assert(rd_session_get_position(sess, &pos_before_sleep) == IKB_OK);
    assert(pos_before_sleep.chapter_uid == 101u && pos_before_sleep.text_offset > 0u);

    wra_provider_stats_t pst_before{};
    weread_provider_get_stats(wra_ctx, &pst_before);
    assert(pst_before.jobs_submitted >= 1u && pst_before.inflight_jobs >= 1u);

    /* Enter Standby (PauseApplications -> ibr_shell_suspend -> SdAccessQuiesce):
     * 1) Stops new jobs & bumps suspend_epoch;
     * 2) Waits for tasks to drain;
     * 3) Calls detach_all -> closes EVERY underlying FILE* handle! */
    ibr_shell_suspend(shell);
    SdAccessQuiesce();

    assert(ibr_pal_fs_esp32_open_handle_count(h.fs) == 0u);
    assert(ibr_pal_fs_esp32_registered_handle_count(h.fs) >= 1u);
    assert(SdAccessIsIdle());

    /* Verify new job submissions while suspended are rejected */
    (void)weread_provider_get()->on_action(wra_ctx, WRA_ACT_SYNC_CLOUD);
    wra_provider_stats_t pst_susp{};
    weread_provider_get_stats(wra_ctx, &pst_susp);
    assert(pst_susp.jobs_submitted == pst_before.jobs_submitted);

    /* Simulate physical SD card unmount while open_handle_count == 0 */
    SimulatedSdUnmount();

    /* While unmounted/detached, opening a new read handle MUST fail */
    ikb_io_t probe_io{};
    assert(h.pal.fs.open_read(h.pal.fs.ctx,
                              (books_dir / "local_sample.ikb").c_str(),
                              &probe_io) == IKB_ERR_IO);

    /* Simulate transient slow SD remount: Resume arrives BEFORE SD card finishes mounting!
     * ibr_shell_resume MUST fail with IKB_ERR_IO leaving handles detached, and a subsequent
     * deferred reattach_all() after SD remount MUST restore open handles and exact page! */
    assert(ibr_shell_resume(shell) == IKB_ERR_IO);
    assert(ibr_pal_fs_esp32_open_handle_count(h.fs) == 0u);

    /* Now finish SD remount and execute the pre-sleep queued IO job across the wake boundary:
     * its pre-sleep suspend_epoch MUST still prevent it from emitting a completion! */
    SimulatedSdRemount();
    assert(ibr_pal_task_esp32_run_one_io(h.task));

    /* Deferred retry succeeds once SD is mounted */
    assert(h.pal.fs.reattach_all(h.pal.fs.ctx) == IKB_OK);
    assert(ibr_pal_fs_esp32_open_handle_count(h.fs) >= 1u);
    assert(ibr_shell_force_present(shell) == IKB_OK);

    sess = ibr_shell_reader_session(shell);
    assert(sess != nullptr && sess->active && sess->cur.valid);
    rd_position_t pos_after_wake{};
    assert(rd_session_get_position(sess, &pos_after_wake) == IKB_OK);
    assert(pos_after_wake.chapter_uid == pos_before_sleep.chapter_uid);
    assert(pos_after_wake.text_offset == pos_before_sleep.text_offset);
    assert(sess->cur_page == saved_page_before_sleep);

    /* Poll providers and inject an explicit stale doc_generation notification to
     * verify BOTH provider-epoch and shell-generation guards protect the active page! */
    const uint32_t reloads_before = [&]() {
        ibr_shell_stats_t st{};
        ibr_shell_get_stats(shell, &st);
        return st.chapter_reloads_ok;
    }();
    assert(ibr_shell_poll_providers(shell) == IKB_OK);
    const ibr_host_t *host = ibr_shell_host(shell);
    assert(host != nullptr && host->notify_chapter_ready != nullptr);
    const uint64_t live_gen = host->active_doc_generation(host->host_ctx);
    assert(live_gen > 0ull);
    host->notify_chapter_ready(host->host_ctx, live_gen + 999ull, 101u);

    ibr_shell_stats_t st_after{};
    ibr_shell_get_stats(shell, &st_after);
    assert(st_after.chapter_reloads_ok == reloads_before);
    assert(st_after.stale_notifications_dropped >= 1u);
    assert(sess->cur_page == saved_page_before_sleep);

    /* Re-enable normal async IO and turn pages across pages & chapters after wake */
    ibr_pal_task_esp32_set_manual_io(h.task, false);
    SendKey(shell, IBR_KEY_PREV);
    assert(sess->cur_page + 1u == saved_page_before_sleep);
    SendKey(shell, IBR_KEY_NEXT);
    assert(sess->cur_page == saved_page_before_sleep);

    /* Step into Chapter 102: triggers background .wrc -> .ikc materialization & live reload */
    SendKey(shell, IBR_KEY_NEXT);
    for (int wait_i = 0; wait_i < 100 && sess->cur.missing; ++wait_i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        (void)ibr_shell_poll_providers(shell);
    }
    assert(!sess->cur.missing && sess->cur.chapter_uid == 102u);
    SendKey(shell, IBR_KEY_NEXT);
    assert(!sess->cur.missing && sess->cur.chapter_uid == 103u);

    ibr_shell_destroy(shell);
    h.DestroyAndAssertClean();
    std::puts("PASS  Test 1: Standby SD unmount (0 open handles), remount resume, and pre-sleep epoch isolation");
}

/* ============================================================================
 * Test 2: Power-Loss Atomic .tmp / .bak Fault Injection & Scoped Recovery
 * ========================================================================== */
void TestPowerLossAtomicRecovery(const fs::path &root) {
    const fs::path rec_root = root / "crash_recovery";
    const fs::path sub_ch   = rec_root / "91/books/B0/v1/chapters/0";
    const fs::path sub_bk   = rec_root / "91/books/B0/v1";
    const fs::path sub_prog = rec_root / "91/progress";
    fs::create_directories(sub_ch);
    fs::create_directories(sub_bk);
    fs::create_directories(sub_prog);

    const auto png = MakeTestGrayPng(48u, 32u, 7u);
    const auto ikc_v1 = BuildValidIkcBytes(1u, "旧版完整章节正文。", {png}, 48u, 32u);
    const auto ikc_v2 = BuildValidIkcBytes(1u, "新版完整章节正文（断电前已写完 .tmp）。", {png}, 48u, 32u);
    const auto ikb_v1 = BuildValidIkbBytes("旧版合并整书", {{1u, ikc_v1}});
    const auto ikb_v2 = BuildValidIkbBytes("新版合并整书", {{1u, ikc_v2}});
    const std::vector<uint8_t> corrupt_bytes = {'B', 'A', 'D', 0x00, 0xFF, 0x13, 0x37};

    /* Case A: corrupt base .ikc + valid .ikc.tmp -> publish .tmp */
    WriteBytesFile(sub_ch / "1.ikc", corrupt_bytes.data(), corrupt_bytes.size());
    WriteBytesFile(sub_ch / "1.ikc.tmp", ikc_v2.data(), ikc_v2.size());

    /* Case B: corrupt base .ikc + truncated/corrupt .ikc.tmp + valid .ikc.bak -> rollback .bak */
    WriteBytesFile(sub_ch / "2.ikc", corrupt_bytes.data(), corrupt_bytes.size());
    WriteBytesFile(sub_ch / "2.ikc.tmp", ikc_v2.data(), ikc_v2.size() / 2u);
    WriteBytesFile(sub_ch / "2.ikc.bak", ikc_v1.data(), ikc_v1.size());

    /* Case C: valid base .ikc + stale .ikc.bak + half-written .ikc.tmp -> keep base, clean both */
    WriteBytesFile(sub_ch / "3.ikc", ikc_v2.data(), ikc_v2.size());
    WriteBytesFile(sub_ch / "3.ikc.tmp", corrupt_bytes.data(), corrupt_bytes.size());
    WriteBytesFile(sub_ch / "3.ikc.bak", ikc_v1.data(), ikc_v1.size());

    /* Case D: corrupt book.ikb + valid book.ikb.tmp -> publish .tmp */
    WriteBytesFile(sub_bk / "book.ikb", corrupt_bytes.data(), corrupt_bytes.size());
    WriteBytesFile(sub_bk / "book.ikb.tmp", ikb_v2.data(), ikb_v2.size());

    /* Case E: corrupt book2.ikb + corrupt book2.ikb.tmp + valid book2.ikb.bak -> rollback .bak */
    WriteBytesFile(sub_bk / "book2.ikb", corrupt_bytes.data(), corrupt_bytes.size());
    WriteBytesFile(sub_bk / "book2.ikb.tmp", ikb_v2.data(), 64u);
    WriteBytesFile(sub_bk / "book2.ikb.bak", ikb_v1.data(), ikb_v1.size());

    /* Non-InkBook .bak files that MUST remain 100% untouched byte-for-byte */
    const std::pair<fs::path, std::string> preserved_baks[] = {
        {sub_prog / "B0-v1.wrp.bak", "WRP3_BACKUP_PAYLOAD_BYTES_01"},
        {sub_prog / "B0-v1.wrq.bak", "WRQ1_BACKUP_PAYLOAD_BYTES_02"},
        {sub_ch / "9.wrt.bak",       "WRT1_LEGACY_TEXT_BACKUP_03"},
        {rec_root / "local.pos.bak", "IKBPOS1_LOCAL_ANCHOR_BAK_04"},
        {rec_root / "91/shelf.jsonl.bak", "{\"bookId\":\"B0\"}\n"},
    };
    for (const auto &[path, content] : preserved_baks) {
        WriteBytesFile(path, content.data(), content.size());
    }

    Esp32PalHarness h;
    h.Init(480u, 800u, 2u, IKB_PIX_I1);

    assert(h.pal.fs.recover_dir(h.pal.fs.ctx, rec_root.c_str()) == IKB_OK);

    /* Verify InkBook files recovered and zero .ikc/.ikb .tmp/.bak remain */
    assert(ReadBytesFile(sub_ch / "1.ikc") == ikc_v2);
    assert(!fs::exists(sub_ch / "1.ikc.tmp") && !fs::exists(sub_ch / "1.ikc.bak"));

    assert(ReadBytesFile(sub_ch / "2.ikc") == ikc_v1);
    assert(!fs::exists(sub_ch / "2.ikc.tmp") && !fs::exists(sub_ch / "2.ikc.bak"));

    assert(ReadBytesFile(sub_ch / "3.ikc") == ikc_v2);
    assert(!fs::exists(sub_ch / "3.ikc.tmp") && !fs::exists(sub_ch / "3.ikc.bak"));

    assert(ReadBytesFile(sub_bk / "book.ikb") == ikb_v2);
    assert(!fs::exists(sub_bk / "book.ikb.tmp") && !fs::exists(sub_bk / "book.ikb.bak"));

    assert(ReadBytesFile(sub_bk / "book2.ikb") == ikb_v1);
    assert(!fs::exists(sub_bk / "book2.ikb.tmp") && !fs::exists(sub_bk / "book2.ikb.bak"));

    /* Verify non-InkBook .bak files are byte-for-byte untouched */
    for (const auto &[path, content] : preserved_baks) {
        assert(fs::exists(path));
        const auto actual = ReadBytesFile(path);
        assert(actual.size() == content.size());
        assert(std::memcmp(actual.data(), content.data(), content.size()) == 0);
    }

    /* Also verify atomic_write overwrite path (two-step / POSIX replace) */
    const fs::path pos_file = rec_root / "atomic_anchor.pos";
    const std::string v_first = "IKBPOS1 1 0\n";
    const std::string v_second = "IKBPOS1 2 512\n";
    assert(h.pal.fs.atomic_write(h.pal.fs.ctx, pos_file.c_str(), v_first.data(), v_first.size()) == IKB_OK);
    assert(h.pal.fs.atomic_write(h.pal.fs.ctx, pos_file.c_str(), v_second.data(), v_second.size()) == IKB_OK);
    const auto pos_read = ReadBytesFile(pos_file);
    assert(std::string(pos_read.begin(), pos_read.end()) == v_second);
    assert(!fs::exists(fs::path(pos_file.string() + ".tmp")));

    h.DestroyAndAssertClean();
    std::puts("PASS  Test 2: Power-loss .ikc/.ikb (.tmp/.bak) recovery and non-InkBook .bak preservation");
}

/* ============================================================================
 * Test 3: 220+ Page Illustrated Soak (S31 684x1216 I4 + S3 480x800 I1) & PSRAM Reserve Guard
 * ========================================================================== */
void RunSoakOnProfile(const fs::path &books_dir, uint16_t w, uint16_t h_px,
                      uint8_t gray_levels, ikb_pixel_fmt_t fmt,
                      bool tight_psram) {
    /* Clear persisted .pos sidecars so each profile soak starts cleanly at Chapter 1 Page 0 */
    for (const auto &entry : fs::directory_iterator(books_dir)) {
        if (entry.path().extension() == ".pos") {
            fs::remove(entry.path());
        }
    }

    ibr_pal_mem_esp32_cfg_t mcfg{};
    ibr_pal_mem_esp32_cfg_default(&mcfg);

    size_t saved_psram_cap = 0u;
    {
        std::lock_guard<std::mutex> lk(g_sim_heap.mu);
        saved_psram_cap = g_sim_heap.psram_capacity;
        if (tight_psram) {
            /* Tight PSRAM: enough for work_fb (~416 KiB) + chapter text/layout + 1 decoded image +
             * 512 KiB safety reserve, leaving insufficient headroom for -1/+1/+2 pre-render buffers! */
            const size_t fb_bytes = static_cast<size_t>((w * ikb_pixel_bpp(fmt) + 7u) / 8u) * h_px;
            g_sim_heap.psram_capacity = g_sim_heap.psram_used + fb_bytes + mcfg.psram_reserve_bytes + 320u * 1024u;
        }
    }

    Esp32PalHarness h;
    h.Init(w, h_px, gray_levels, fmt, &mcfg, /*manual_io=*/false);

    ibr_shell_cfg_t sh_cfg{};
    ibr_shell_cfg_default(&sh_cfg);
    sh_cfg.pal                   = &h.pal;
    sh_cfg.books_dir             = books_dir.c_str();
    sh_cfg.default_font_size_px  = (w >= 600u) ? 34u : 24u;
    sh_cfg.full_refresh_interval = 15u;
    sh_cfg.enable_prerender      = true;

    ibr_shell_t *shell = nullptr;
    assert(ibr_shell_create(&shell, &sh_cfg) == IKB_OK);
    void *loc_ctx = nullptr;
    assert(ibr_shell_add_provider(shell, ibr_local_provider_get(), &loc_ctx) == IKB_OK);
    assert(ibr_local_provider_book_count(loc_ctx) == 1u);
    assert(ibr_shell_force_present(shell) == IKB_OK);

    /* Open the 12-chapter, 14-illustration >200-page book */
    SendKey(shell, IBR_KEY_SELECT);
    const rd_session_t *sess = ibr_shell_reader_session(shell);
    assert(sess != nullptr && sess->active && sess->cur.valid);
    assert(sess->chapter_count == 12u);
    assert(sess->cur.chapter_index == 0u && sess->cur_page == 0u);

    /* Turn forward >= 205 pages and across >= 10 chapters & illustrations */
    uint32_t forward_turns = 0u;
    uint32_t chapters_visited = 1u;
    uint32_t last_ch = sess->cur.chapter_index;
    for (uint32_t step = 0u; step < 360u; ++step) {
        if (forward_turns >= 205u && chapters_visited >= 11u) {
            break;
        }
        const uint32_t prev_ch = sess->cur.chapter_index;
        const uint32_t prev_p  = sess->cur_page;
        SendKey(shell, IBR_KEY_NEXT);
        if ((step & 7u) == 0u) {
            /* Let background -1/+1/+2 prerender worker complete hits asynchronously */
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        if (sess->cur.chapter_index == prev_ch && sess->cur_page == prev_p) {
            break; /* Reached end of book */
        }
        forward_turns++;
        if (sess->cur.chapter_index != last_ch) {
            chapters_visited++;
            last_ch = sess->cur.chapter_index;
        }
    }

    /* Turn backward 30 pages across chapter boundaries */
    uint32_t backward_turns = 0u;
    for (uint32_t step = 0u; step < 30u; ++step) {
        const uint32_t prev_ch = sess->cur.chapter_index;
        const uint32_t prev_p  = sess->cur_page;
        SendKey(shell, IBR_KEY_PREV);
        assert(sess->cur.chapter_index != prev_ch || sess->cur_page != prev_p);
        backward_turns++;
    }

    assert(forward_turns + backward_turns >= 225u);
    assert(chapters_visited >= 10u);

    ibr_shell_stats_t sh_stats{};
    ibr_shell_get_stats(shell, &sh_stats);
    if (!tight_psram) {
        assert(sh_stats.prerender_jobs_done > 0u);
    } else {
        /* Under tight PSRAM watermark, pre-render pool MUST throttle so foreground never OOMs! */
        assert(sh_stats.prerender_jobs_done == 0u);
    }

    if (gray_levels > 2u) {
        assert(h.wave_counts[IBR_WAVE_FAST_MONO] > 0u);
        assert(h.wave_counts[IBR_WAVE_GRAY_GC16] > 0u);
        assert(h.wave_counts[IBR_WAVE_FULL_CLEAN] > 0u);
    }

    /* Also exercise direct large_alloc OOM reserve guard under tight PSRAM */
    if (tight_psram) {
        void *huge = h.pal.large_alloc.alloc(h.pal.large_alloc.ctx, 4u * 1024u * 1024u);
        assert(huge == nullptr);
        ibr_pal_mem_esp32_stats_t mst{};
        ibr_pal_mem_esp32_get_stats(h.mem, &mst);
        assert(mst.reserve_throttled_count >= 1u);
    }

    ibr_shell_destroy(shell);
    h.DestroyAndAssertClean();

    {
        std::lock_guard<std::mutex> lk(g_sim_heap.mu);
        g_sim_heap.psram_capacity = saved_psram_cap;
    }
}

void Test200PageSoakAndPsramWatermark(const fs::path &root) {
    const fs::path books_dir = root / "soak_books";
    fs::create_directories(books_dir);

    /* Build a 12-chapter illustrated .ikb book with 14 PNG illustrations (> 240 pages on 684x1216) */
    std::vector<std::vector<uint8_t>> illustrations;
    for (uint8_t i = 0u; i < 14u; ++i) {
        illustrations.push_back(MakeTestGrayPng(240u, 160u, static_cast<uint8_t>(i + 1u)));
    }

    std::string chapter_body;
    for (int p = 0; p < 72; ++p) {
        chapter_body +=
            "这是一段用于两百页连续翻页浸泡压测的中英文混排正文（Cross-Platform E-Ink Layout & "
            "Software Rasterizer Soak Test），覆盖标点避头尾、两端对齐、跨章回退与插图按需解码。\n\n";
    }

    std::vector<std::pair<uint32_t, std::vector<uint8_t>>> chapters;
    for (uint32_t ch = 1u; ch <= 12u; ++ch) {
        std::vector<std::vector<uint8_t>> ch_imgs;
        ch_imgs.push_back(illustrations[(ch - 1u) % illustrations.size()]);
        if (ch <= 2u) {
            ch_imgs.push_back(illustrations[(ch + 5u) % illustrations.size()]);
        }
        chapters.emplace_back(ch, BuildValidIkcBytes(ch, chapter_body, ch_imgs, 240u, 160u));
    }

    const auto soak_ikb = BuildValidIkbBytes("两百页图文压测全集", chapters);
    WriteBytesFile(books_dir / "soak_illustrated.ikb", soak_ikb.data(), soak_ikb.size());

    /* 1) S31 470 profile: 684x1216 IKB_PIX_I4 16-level grayscale + active -1/+1/+2 pre-render */
    RunSoakOnProfile(books_dir, 684u, 1216u, 16u, IKB_PIX_I4, /*tight_psram=*/false);

    /* 2) S3 397 profile: 480x800 IKB_PIX_I1 1-bit monochrome + active -1/+1/+2 pre-render */
    RunSoakOnProfile(books_dir, 480u, 800u, 2u, IKB_PIX_I1, /*tight_psram=*/false);

    /* 3) S31 470 under tight PSRAM watermark: verifies 512 KiB reserve & prerender throttling */
    RunSoakOnProfile(books_dir, 684u, 1216u, 16u, IKB_PIX_I4, /*tight_psram=*/true);

    std::puts("PASS  Test 3: 225+ page illustrated soak (684x1216 I4 + 480x800 I1), 0 leaks, and PSRAM watermark guard");
}

}  // namespace

int main() {
    const fs::path work_root = fs::current_path() / "pal_integ_work";
    fs::remove_all(work_root);
    fs::create_directories(work_root);

    TestStandbySdUnmountAndEpochIsolation(work_root);
    TestPowerLossAtomicRecovery(work_root);
    Test200PageSoakAndPsramWatermark(work_root);

    fs::remove_all(work_root);
    assert(g_sim_heap.psram_used == 0u);
    assert(g_task_audit.io_creates.load() >= 4u);
    assert(g_task_audit.pre_creates.load() >= 4u);
    assert(g_task_audit.internal_deletes.load() == g_task_audit.io_creates.load());
    assert(g_task_audit.caps_deletes.load() == g_task_audit.pre_creates.load());
    std::puts("ALL EINK-FIRMWARE ESP32 PAL INTEGRATION TESTS PASSED");
    return 0;
}
