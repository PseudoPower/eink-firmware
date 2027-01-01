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
        0u, 0u, static_cast<uint8_t>(w >> 8), static_cast<uint8_t>(w & 0xFFu),
        0u, 0u, static_cast<uint8_t>(h >> 8), static_cast<uint8_t>(h & 0xFFu),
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
     * ibr_shell_resume MUST fail-closed with IKB_ERR_IO leaving handles detached and shell
     * suspended, and a subsequent ibr_shell_resume() after SD remount MUST restore open
     * handles, trigger provider->resume(), and recover the exact reading page! */
    assert(ibr_shell_resume(shell) == IKB_ERR_IO);
    assert(ibr_pal_fs_esp32_open_handle_count(h.fs) == 0u);
    {
        ibr_shell_stats_t st_fail{};
        ibr_shell_get_stats(shell, &st_fail);
        assert(st_fail.suspended);
    }

    /* Now finish SD remount and execute the pre-sleep queued IO job across the wake boundary:
     * its pre-sleep suspend_epoch MUST still prevent it from emitting a completion! */
    SimulatedSdRemount();
    assert(ibr_pal_task_esp32_run_one_io(h.task));

    /* Deferred retry succeeds once SD is mounted */
    assert(ibr_shell_resume(shell) == IKB_OK);
    assert(ibr_pal_fs_esp32_open_handle_count(h.fs) >= 1u);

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

/* ============================================================================
 * Test 4: Generic `weread_provider` + ESP32 PAL + `SdAccessTransaction` Hooks
 *         P0 Online QR Login / Cancel / 2-Batch Shelf / Offline Reopen,
 *         P1 Slow-Network Non-Blocking Turns,
 *         P1 Late Materialization Navigation Guard,
 *         P2 Materialize-Before-Poll Sleep / Failed Mount / Remount Wake + 3 Cycles
 * ========================================================================== */
struct TestSdPlatformHooks {
    std::atomic<uint32_t> begin_calls{0u};
    std::atomic<uint32_t> admitted_calls{0u};
    std::atomic<uint32_t> denied_calls{0u};
    std::atomic<uint32_t> end_calls{0u};
    std::atomic<uint32_t> active_depth{0u};
    std::atomic<uint32_t> nested_violations{0u};
    std::atomic<uint32_t> ordinal_counter{0u};
    std::atomic<uint32_t> deny_ordinal{0u};

    void ArmSingleDenial(uint32_t ordinal) {
        ordinal_counter.store(0u, std::memory_order_release);
        denied_calls.store(0u, std::memory_order_release);
        deny_ordinal.store(ordinal, std::memory_order_release);
    }

    void ClearDenial() {
        deny_ordinal.store(0u, std::memory_order_release);
    }

    static bool BeginCb(void *raw, void **out_token) {
        auto *self = static_cast<TestSdPlatformHooks *>(raw);
        if (out_token == nullptr) {
            return false;
        }
        *out_token = nullptr;
        if (self != nullptr) {
            self->begin_calls.fetch_add(1u, std::memory_order_relaxed);
            const uint32_t ord = self->ordinal_counter.fetch_add(1u, std::memory_order_acq_rel) + 1u;
            const uint32_t target_deny = self->deny_ordinal.load(std::memory_order_acquire);
            if (target_deny > 0u && ord == target_deny) {
                self->denied_calls.fetch_add(1u, std::memory_order_relaxed);
                return false;
            }
        }
        if (SdAccessIsQuiescing() || SdAccessStatus().code != StorageErrorCode::None) {
            if (self != nullptr) {
                self->denied_calls.fetch_add(1u, std::memory_order_relaxed);
            }
            return false;
        }
        auto *tx = new (std::nothrow) SdAccessTransaction();
        if (tx == nullptr || !(*tx) || SdAccessIsQuiescing()) {
            delete tx;
            if (self != nullptr) {
                self->denied_calls.fetch_add(1u, std::memory_order_relaxed);
            }
            return false;
        }
        if (self != nullptr) {
            if (self->active_depth.fetch_add(1u, std::memory_order_acq_rel) != 0u) {
                self->nested_violations.fetch_add(1u, std::memory_order_relaxed);
            }
            self->admitted_calls.fetch_add(1u, std::memory_order_relaxed);
        }
        *out_token = tx;
        return true;
    }

    static void EndCb(void *raw, void *token) {
        auto *self = static_cast<TestSdPlatformHooks *>(raw);
        if (self != nullptr && token != nullptr) {
            self->end_calls.fetch_add(1u, std::memory_order_relaxed);
            self->active_depth.fetch_sub(1u, std::memory_order_acq_rel);
        }
        delete static_cast<SdAccessTransaction *>(token);
    }

    wra_platform_hooks_t Hooks() {
        return {this, BeginCb, EndCb};
    }
};

std::string Base64Encode(const std::vector<uint8_t> &in) {
    static constexpr char kTab[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((in.size() + 2u) / 3u) * 4u);
    for (size_t i = 0u; i < in.size(); i += 3u) {
        const uint32_t v = (static_cast<uint32_t>(in[i]) << 16)
                         | ((i + 1u < in.size()) ? (static_cast<uint32_t>(in[i + 1u]) << 8) : 0u)
                         | ((i + 2u < in.size()) ? static_cast<uint32_t>(in[i + 2u]) : 0u);
        out.push_back(kTab[(v >> 18) & 0x3Fu]);
        out.push_back(kTab[(v >> 12) & 0x3Fu]);
        out.push_back((i + 1u < in.size()) ? kTab[(v >> 6) & 0x3Fu] : '=');
        out.push_back((i + 2u < in.size()) ? kTab[v & 0x3Fu] : '=');
    }
    return out;
}

std::vector<uint8_t> MakeStoreZipWrc(const std::string &entry_name, const std::string &xhtml) {
    std::vector<uint8_t> zip_out;
    std::vector<uint8_t> zip_cd;
    auto p16 = [](std::vector<uint8_t> &v, uint16_t x) {
        v.push_back(static_cast<uint8_t>(x & 0xFFu));
        v.push_back(static_cast<uint8_t>((x >> 8) & 0xFFu));
    };
    auto p32 = [&](std::vector<uint8_t> &v, uint32_t x) {
        p16(v, static_cast<uint16_t>(x & 0xFFFFu));
        p16(v, static_cast<uint16_t>((x >> 16) & 0xFFFFu));
    };
    const uint32_t ecrc = static_cast<uint32_t>(
        crc32(0L, reinterpret_cast<const Bytef *>(xhtml.data()), static_cast<uInt>(xhtml.size())));
    p32(zip_out, 0x04034B50u);
    p16(zip_out, 20u); p16(zip_out, 0u); p16(zip_out, 0u);
    p16(zip_out, 0u);  p16(zip_out, 33u);
    p32(zip_out, ecrc);
    p32(zip_out, static_cast<uint32_t>(xhtml.size()));
    p32(zip_out, static_cast<uint32_t>(xhtml.size()));
    p16(zip_out, static_cast<uint16_t>(entry_name.size()));
    p16(zip_out, 0u);
    zip_out.insert(zip_out.end(), entry_name.begin(), entry_name.end());
    zip_out.insert(zip_out.end(), xhtml.begin(), xhtml.end());

    p32(zip_cd, 0x02014B50u);
    p16(zip_cd, 20u); p16(zip_cd, 20u); p16(zip_cd, 0u);
    p16(zip_cd, 0u);  p16(zip_cd, 0u);  p16(zip_cd, 33u);
    p32(zip_cd, ecrc);
    p32(zip_cd, static_cast<uint32_t>(xhtml.size()));
    p32(zip_cd, static_cast<uint32_t>(xhtml.size()));
    p16(zip_cd, static_cast<uint16_t>(entry_name.size()));
    p16(zip_cd, 0u); p16(zip_cd, 0u); p16(zip_cd, 0u); p16(zip_cd, 0u);
    p32(zip_cd, 0u); p32(zip_cd, 0u);
    zip_cd.insert(zip_cd.end(), entry_name.begin(), entry_name.end());

    const uint32_t cd_off = static_cast<uint32_t>(zip_out.size());
    zip_out.insert(zip_out.end(), zip_cd.begin(), zip_cd.end());
    p32(zip_out, 0x06054B50u);
    p16(zip_out, 0u); p16(zip_out, 0u);
    p16(zip_out, 1u); p16(zip_out, 1u);
    p32(zip_out, static_cast<uint32_t>(zip_cd.size()));
    p32(zip_out, cd_off);
    p16(zip_out, 0u);
    return zip_out;
}

bool ListContainsTitle(const ibr_provider_t *prov, void *pctx, const char *substr) {
    ibr_view_desc_t vd{};
    if (prov->describe_view(pctx, &vd) != IKB_OK || vd.kind != IBR_VIEW_LIST ||
        vd.list.get_item == nullptr) {
        return false;
    }
    for (uint32_t i = 0u; i < vd.list.item_count; ++i) {
        ibr_list_item_t it{};
        if (vd.list.get_item(pctx, i, &it) && it.title != nullptr &&
            std::strstr(it.title, substr) != nullptr) {
            return true;
        }
    }
    return false;
}

void SelectListItemByTitle(ibr_shell_t *shell, const ibr_provider_t *prov,
                           void *pctx, const char *substr) {
    ibr_view_desc_t vd{};
    assert(prov->describe_view(pctx, &vd) == IKB_OK && vd.kind == IBR_VIEW_LIST);
    uint32_t target = UINT32_MAX;
    for (uint32_t i = 0u; i < vd.list.item_count; ++i) {
        ibr_list_item_t it{};
        if (vd.list.get_item(pctx, i, &it) && it.title != nullptr &&
            std::strstr(it.title, substr) != nullptr) {
            target = i;
            break;
        }
    }
    assert(target != UINT32_MAX);
    for (uint32_t i = 0u; i < vd.list.item_count; ++i) {
        SendKey(shell, IBR_KEY_PREV);
    }
    for (uint32_t i = 0u; i < target; ++i) {
        SendKey(shell, IBR_KEY_NEXT);
    }
    SendKey(shell, IBR_KEY_SELECT);
}

bool ExtractJsonInt(const char *json, const char *key, int32_t *out_val) {
    if (json == nullptr || key == nullptr || out_val == nullptr) {
        return false;
    }
    const std::string needle = std::string("\"") + key + "\":";
    const char *p = std::strstr(json, needle.c_str());
    if (p == nullptr) {
        return false;
    }
    p += needle.size();
    while (*p == ' ' || *p == '\t') {
        ++p;
    }
    char *endp = nullptr;
    const long v = std::strtol(p, &endp, 10);
    if (endp == p) {
        return false;
    }
    *out_val = static_cast<int32_t>(v);
    return true;
}

wr_client_t *OpenTestInspectorClient(const fs::path &cache_dir, const char *vid, wr_hal_t *out_hal) {
    std::memset(out_hal, 0, sizeof(*out_hal));
    out_hal->http_request = [](void *, const wr_http_req_t *, wr_http_on_header_cb,
                               wr_http_on_body_cb, void *, wr_http_resp_t *) -> wr_err_t {
        return WR_ERR_HTTP;
    };
    out_hal->now_ms       = [](void *) -> int64_t { return 1735600000000LL; };
    out_hal->random_bytes = [](void *, uint8_t *p, size_t n) { std::memset(p, 0x5Au, n); };
    wr_client_t *c = wr_client_create(out_hal, nullptr);
    assert(c != nullptr);
    assert(wr_client_set_cache_dir(c, cache_dir.c_str()) == WR_OK);
    wr_session_t sess{};
    std::snprintf(sess.vid, sizeof(sess.vid), "%s", vid);
    std::snprintf(sess.access_token, sizeof(sess.access_token), "%s", "test_tok_v4");
    std::snprintf(sess.user_name, sizeof(sess.user_name), "%s", "TestReader");
    assert(wr_client_set_session(c, &sess) == WR_OK);
    return c;
}

void DeleteBookProgressFiles(wr_client_t *c, const char *book_id, int32_t ver) {
    static constexpr const char *kExts[4] = {"wrp", "wrp.bak", "wrq", "wrq.bak"};
    for (const char *ext : kExts) {
        char p[640]{};
        if (wr_store_progress_path(c, book_id, ver, ext, p, sizeof(p)) == WR_OK) {
            std::remove(p);
        }
    }
}

/* ---- Test 4A (P0): Online QR Login + Cancel + 2-Batch Shelf + Offline Reopen ---- */
struct P0MockHttp {
    enum class Batch2Fault {
        None = 0,
        EmptyArray,
        MissingOne,
        DupSubMissing,
        WrongIds,
    };
    std::mutex              mu;
    std::condition_variable cv;
    bool                    cancelled = false;
    bool                    cancelled_seen = false;
    bool                    ignore_cancel = false;
    bool                    pause_poll = false;
    bool                    poll_entered = false;
    bool                    release_poll = false;
    int                     poll_step = 0;
    int                     poll_calls = 0;
    int                     qr_start_calls = 0;
    int                     login_calls = 0;
    int                     shelf_ids_calls = 0;
    int                     syncbook_calls = 0;
    int                     shelf_round = 0;
    Batch2Fault             batch2_fault = Batch2Fault::None;
    std::vector<uint8_t>    qr_png;
    std::string             qr_b64;
    std::vector<uint8_t>    cover_png;
};

P0MockHttp *g_p0_http = nullptr;

void *P0HttpCreate() {
    return g_p0_http;
}

void P0HttpSetCancelled(void *raw, bool cancelled) {
    auto *st = static_cast<P0MockHttp *>(raw);
    if (st == nullptr) {
        return;
    }
    {
        std::lock_guard<std::mutex> lk(st->mu);
        st->cancelled = cancelled;
        if (cancelled) {
            st->cancelled_seen = true;
        }
    }
    if (cancelled) {
        st->cv.notify_all();
    }
}

void P0HttpDestroy(void * /*raw*/) {}

wr_err_t P0HttpRequest(void *raw,
                       const wr_http_req_t *req,
                       wr_http_on_header_cb /*on_header*/,
                       wr_http_on_body_cb on_body,
                       void *cb_ctx,
                       wr_http_resp_t *resp) {
    auto *st = static_cast<P0MockHttp *>(raw);
    if (st == nullptr || req == nullptr || req->url == nullptr || resp == nullptr) {
        return WR_ERR_HTTP;
    }
    resp->status_code = 200;

    std::unique_lock<std::mutex> lk(st->mu);
    if (st->cancelled && !st->ignore_cancel) {
        return WR_ERR_ABORTED;
    }

    if (std::strstr(req->url, "/wxticket") != nullptr) {
        lk.unlock();
        static constexpr char kBody[] = "{\"timeStamp\":\"1735600000\",\"signature\":\"sig_fw_p0\"}";
        (void)on_body(reinterpret_cast<const uint8_t *>(kBody), sizeof(kBody) - 1u, cb_ctx);
        return WR_OK;
    }

    if (std::strstr(req->url, "open.weixin.qq.com/connect/sdk/qrconnect") != nullptr) {
        const int qid = ++st->qr_start_calls;
        const std::string b64 = st->qr_b64;
        lk.unlock();
        const std::string body =
            "{\"errcode\":0,\"uuid\":\"uuid_fw_" + std::to_string(qid) +
            "\",\"qrcode\":{\"qrcodebase64\":\"" + b64 + "\"}}";
        (void)on_body(reinterpret_cast<const uint8_t *>(body.data()), body.size(), cb_ctx);
        return WR_OK;
    }

    if (std::strstr(req->url, "long.open.weixin.qq.com/connect/l/qrconnect") != nullptr) {
        st->poll_calls++;
        if (st->pause_poll) {
            st->poll_entered = true;
            st->cv.notify_all();
            st->cv.wait(lk, [st]() {
                return st->release_poll || (st->cancelled && !st->ignore_cancel);
            });
            if (st->cancelled && !st->ignore_cancel) {
                return WR_ERR_ABORTED;
            }
        }
        const int step = st->poll_step++;
        lk.unlock();
        const char *resp_json = "{\"wx_errcode\":408}";
        if (step == 1) {
            resp_json = "{\"wx_errcode\":404}";
        } else if (step >= 2) {
            resp_json = "{\"wx_errcode\":405,\"wx_code\":\"wx_code_fw_88001\"}";
        }
        (void)on_body(reinterpret_cast<const uint8_t *>(resp_json), std::strlen(resp_json), cb_ctx);
        return WR_OK;
    }

    if (std::strstr(req->url, "/login") != nullptr) {
        st->login_calls++;
        lk.unlock();
        static constexpr char kBody[] =
            "{\"vid\":\"88001\",\"accessToken\":\"tok_fw_p0\","
            "\"refreshToken\":\"ref_fw_p0\",\"name\":\"FwP0User\"}";
        (void)on_body(reinterpret_cast<const uint8_t *>(kBody), sizeof(kBody) - 1u, cb_ctx);
        return WR_OK;
    }

    if (std::strstr(req->url, "/shelf/sync?") != nullptr) {
        st->shelf_ids_calls++;
        const int round = st->shelf_round;
        lk.unlock();
        std::string body = "{\"synckey\":100,\"bookCount\":24,\"bookIds\":[";
        for (int i = 1; i <= 20; ++i) {
            char tok[16]{};
            std::snprintf(tok, sizeof(tok), "%s\"B%02d\"", (i > 1) ? "," : "", i);
            body += tok;
        }
        body += ",\"B02\""; /* duplicate ID to verify dedup */
        const int b2_start = (round == 0) ? 21 : 25;
        for (int i = 0; i < 4; ++i) {
            char tok[16]{};
            std::snprintf(tok, sizeof(tok), ",\"B%02d\"", b2_start + i);
            body += tok;
        }
        body += "]}";
        (void)on_body(reinterpret_cast<const uint8_t *>(body.data()), body.size(), cb_ctx);
        return WR_OK;
    }

    if (std::strstr(req->url, "/shelf/syncbook") != nullptr) {
        st->syncbook_calls++;
        const int round = st->shelf_round;
        const P0MockHttp::Batch2Fault b2_fault = st->batch2_fault;
        lk.unlock();
        const char *rbody = (req->body != nullptr) ? reinterpret_cast<const char *>(req->body) : "";
        const bool is_batch2 =
            (std::strstr(rbody, "\"B21\"") != nullptr || std::strstr(rbody, "\"B25\"") != nullptr);
        const int start_id = is_batch2 ? ((round == 0) ? 21 : 25) : 1;
        const int end_id   = is_batch2 ? (start_id + 3) : 20;

        std::vector<int> emit_ids;
        if (is_batch2 && b2_fault == P0MockHttp::Batch2Fault::EmptyArray) {
            /* emit empty books:[] */
        } else if (is_batch2 && b2_fault == P0MockHttp::Batch2Fault::MissingOne) {
            for (int id = start_id; id < end_id; ++id) {
                emit_ids.push_back(id);
            }
        } else if (is_batch2 && b2_fault == P0MockHttp::Batch2Fault::DupSubMissing) {
            for (int id = start_id; id < end_id; ++id) {
                emit_ids.push_back(id);
            }
            emit_ids.push_back(end_id - 1);
        } else if (is_batch2 && b2_fault == P0MockHttp::Batch2Fault::WrongIds) {
            for (int id = start_id; id < end_id; ++id) {
                emit_ids.push_back(id);
            }
            emit_ids.push_back(99);
        } else {
            for (int id = start_id; id <= end_id; ++id) {
                emit_ids.push_back(id);
            }
        }

        std::string body = "{\"books\":[";
        for (size_t idx = 0u; idx < emit_ids.size(); ++idx) {
            const int id = emit_ids[idx];
            const char *cov = "https://static.reader.qq.com/fw_cover_ok.png";
            if (id == 2) {
                cov = "https://static.reader.qq.com/fw_cover_fail.png";
            } else if (id > 3) {
                cov = "";
            }
            char item[384]{};
            std::snprintf(item, sizeof(item),
                          "%s{\"bookId\":\"B%02d\",\"title\":\"在线书%02d\",\"author\":\"作者%02d\","
                          "\"format\":\"epub\",\"version\":1,\"chapterSize\":2,"
                          "\"readUpdateTime\":%d,\"cover\":\"%s\"}",
                          (idx > 0u) ? "," : "",
                          id, id, id, 1735600000 + (30 - id), cov);
            body += item;
        }
        body += "],\"bookProgress\":[]}";
        (void)on_body(reinterpret_cast<const uint8_t *>(body.data()), body.size(), cb_ctx);
        return WR_OK;
    }

    if (std::strstr(req->url, "fw_cover_ok.png") != nullptr) {
        const auto png = st->cover_png;
        lk.unlock();
        (void)on_body(png.data(), png.size(), cb_ctx);
        return WR_OK;
    }

    if (std::strstr(req->url, "fw_cover_fail.png") != nullptr) {
        lk.unlock();
        resp->status_code = 500;
        return WR_OK;
    }

    if (std::strstr(req->url, "/book/chapterInfos") != nullptr) {
        lk.unlock();
        static constexpr char kBody[] =
            "{\"data\":[{\"bookId\":\"B02\",\"synckey\":1,\"updated\":["
            "{\"chapterUid\":101,\"chapterIdx\":1,\"level\":1,\"title\":\"第一章\"}]}]}";
        (void)on_body(reinterpret_cast<const uint8_t *>(kBody), sizeof(kBody) - 1u, cb_ctx);
        return WR_OK;
    }

    if (std::strstr(req->url, "/book/getProgress") != nullptr) {
        lk.unlock();
        static constexpr char kBody[] = "{\"book\":null}";
        (void)on_body(reinterpret_cast<const uint8_t *>(kBody), sizeof(kBody) - 1u, cb_ctx);
        return WR_OK;
    }

    lk.unlock();
    resp->status_code = 404;
    return WR_OK;
}

const wra_http_backend_t kP0MockHttpBackend = {
    P0HttpCreate,
    P0HttpRequest,
    P0HttpSetCancelled,
    P0HttpDestroy,
};

void Test4A_P0OnlineQrLoginBatchedShelfAndOfflineReopen(const fs::path &root) {
    const fs::path cache_dir = root / "test4a_p0_cache";
    fs::create_directories(cache_dir);

    P0MockHttp mock;
    mock.qr_png    = MakeTestGrayPng(48u, 48u, 3u);
    mock.qr_b64    = Base64Encode(mock.qr_png);
    mock.cover_png = MakeTestGrayPng(48u, 64u, 9u);
    g_p0_http      = &mock;

    TestSdPlatformHooks sd_hooks;
    const wra_platform_hooks_t phooks = sd_hooks.Hooks();

    Esp32PalHarness h;
    h.Init(684u, 1216u, 16u, IKB_PIX_I4, nullptr, /*manual_io=*/false);
    h.net_online = true;

    weread_provider_set_http_backend(&kP0MockHttpBackend);
    weread_provider_set_platform_hooks(&phooks);

    ibr_shell_cfg_t sh_cfg{};
    ibr_shell_cfg_default(&sh_cfg);
    sh_cfg.pal              = &h.pal;
    sh_cfg.cache_dir        = cache_dir.c_str();
    sh_cfg.enable_prerender = false;

    ibr_shell_t *shell = nullptr;
    assert(ibr_shell_create(&shell, &sh_cfg) == IKB_OK);
    void *wra_ctx = nullptr;
    assert(ibr_shell_add_provider(shell, weread_provider_get(), &wra_ctx) == IKB_OK);
    assert(ibr_shell_force_present(shell) == IKB_OK);
    assert(ibr_shell_active_view_kind(shell) == IBR_VIEW_MODAL);

    /* 1) Mid-poll Cancel on live ibr_io thread -> aborted cleanly, 0 login, stays on MODAL */
    {
        std::lock_guard<std::mutex> lk(mock.mu);
        mock.pause_poll   = true;
        mock.poll_entered = false;
        mock.release_poll = false;
        mock.poll_step    = 2; /* would confirm if not cancelled */
    }
    assert(weread_provider_get()->on_action(wra_ctx, WRA_ACT_LOGIN_START) == IKB_OK);
    {
        std::unique_lock<std::mutex> lk(mock.mu);
        mock.cv.wait(lk, [&]() { return mock.poll_entered; });
    }
    assert(weread_provider_get()->on_action(wra_ctx, WRA_ACT_LOGIN_CANCEL) == IKB_OK);
    assert(ibr_shell_poll_providers(shell) == IKB_OK);
    assert(mock.login_calls == 0);
    assert(ibr_shell_active_view_kind(shell) == IBR_VIEW_MODAL);

    /* 2) Re-login in manual_io mode -> QR ready -> WAITING -> SCANNED -> CONFIRMED -> 2-batch shelf */
    ibr_pal_task_esp32_set_manual_io(h.task, true);
    {
        std::lock_guard<std::mutex> lk(mock.mu);
        mock.pause_poll = false;
        mock.poll_step  = 0;
        mock.poll_calls = 0;
    }
    assert(weread_provider_get()->on_action(wra_ctx, WRA_ACT_LOGIN_START) == IKB_OK);

    /* Step QR_START -> decoded QR image shown */
    assert(ibr_pal_task_esp32_run_one_io(h.task));
    assert(ibr_shell_poll_providers(shell) == IKB_OK);
    ibr_view_desc_t vd{};
    assert(weread_provider_get()->describe_view(wra_ctx, &vd) == IKB_OK && vd.kind == IBR_VIEW_MODAL);
    assert(vd.modal.center_image != nullptr && vd.modal.center_image->pixels != nullptr);

    /* Step QR_POLL #1 (WAITING) -> #2 (SCANNED) -> #3 (CONFIRMED + /login) */
    assert(ibr_pal_task_esp32_run_one_io(h.task));
    assert(ibr_shell_poll_providers(shell) == IKB_OK);
    assert(ibr_shell_active_view_kind(shell) == IBR_VIEW_MODAL);

    assert(ibr_pal_task_esp32_run_one_io(h.task));
    assert(ibr_shell_poll_providers(shell) == IKB_OK);
    assert(weread_provider_get()->describe_view(wra_ctx, &vd) == IKB_OK && vd.kind == IBR_VIEW_MODAL);
    assert(vd.modal.body != nullptr && std::strstr(vd.modal.body, "已扫码") != nullptr);

    assert(ibr_pal_task_esp32_run_one_io(h.task));
    assert(ibr_shell_poll_providers(shell) == IKB_OK);
    assert(mock.login_calls == 1);
    assert(ibr_shell_active_view_kind(shell) == IBR_VIEW_LIST);

    /* Step SHELF_SYNC (2 batches: 20 + 4 = 24 deduped books + covers) */
    assert(ibr_pal_task_esp32_run_one_io(h.task));
    assert(ibr_shell_poll_providers(shell) == IKB_OK);
    assert(mock.syncbook_calls == 2);
    assert(weread_provider_get()->describe_view(wra_ctx, &vd) == IKB_OK && vd.kind == IBR_VIEW_LIST);
    assert(vd.list.item_count == 24u);
    assert(ListContainsTitle(weread_provider_get(), wra_ctx, "在线书01"));
    assert(ListContainsTitle(weread_provider_get(), wra_ctx, "在线书02"));
    assert(ListContainsTitle(weread_provider_get(), wra_ctx, "在线书24"));

    /* Refresh round 1 changes batch 2 to B25..B28 */
    mock.shelf_round = 1;
    assert(weread_provider_get()->on_action(wra_ctx, WRA_ACT_REFRESH) == IKB_OK);
    while (ibr_pal_task_esp32_run_one_io(h.task)) {
        assert(ibr_shell_poll_providers(shell) == IKB_OK);
    }
    assert(weread_provider_get()->describe_view(wra_ctx, &vd) == IKB_OK && vd.list.item_count == 24u);
    assert(!ListContainsTitle(weread_provider_get(), wra_ctx, "在线书21"));
    assert(ListContainsTitle(weread_provider_get(), wra_ctx, "在线书28"));

    ibr_shell_destroy(shell);
    weread_provider_set_http_backend(nullptr);
    weread_provider_set_platform_hooks(nullptr);
    h.DestroyAndAssertClean();
    assert(sd_hooks.begin_calls.load() > 0u);
    assert(sd_hooks.begin_calls.load() == sd_hooks.end_calls.load());

    /* 3) Completely offline reopen -> verifies 24-book saved shelf restored with 0 network */
    Esp32PalHarness h_off;
    h_off.Init(684u, 1216u, 16u, IKB_PIX_I4, nullptr, /*manual_io=*/true);
    h_off.net_online = false;
    weread_provider_set_http_backend(nullptr);
    weread_provider_set_platform_hooks(&phooks);

    ibr_shell_cfg_t off_cfg{};
    ibr_shell_cfg_default(&off_cfg);
    off_cfg.pal              = &h_off.pal;
    off_cfg.cache_dir        = cache_dir.c_str();
    off_cfg.enable_prerender = false;

    ibr_shell_t *off_shell = nullptr;
    assert(ibr_shell_create(&off_shell, &off_cfg) == IKB_OK);
    void *off_wra_ctx = nullptr;
    assert(ibr_shell_add_provider(off_shell, weread_provider_get(), &off_wra_ctx) == IKB_OK);
    assert(ibr_shell_force_present(off_shell) == IKB_OK);
    assert(ibr_shell_active_view_kind(off_shell) == IBR_VIEW_LIST);
    assert(weread_provider_get()->describe_view(off_wra_ctx, &vd) == IKB_OK && vd.list.item_count == 24u);
    assert(ListContainsTitle(weread_provider_get(), off_wra_ctx, "在线书01"));
    assert(ListContainsTitle(weread_provider_get(), off_wra_ctx, "在线书28"));

    ibr_shell_destroy(off_shell);
    weread_provider_set_platform_hooks(nullptr);
    h_off.DestroyAndAssertClean();
    g_p0_http = nullptr;
    std::puts("PASS  Test 4A (P0): Online QR login, mid-poll cancel, 2-batch shelf sync (24 books), and offline reopen via SdAccessTransaction hooks");
}

/* ---- Test 4B (P1): Slow-Network Non-Blocking Page Turn ---- */
struct P1SlowMockHttp {
    std::mutex              mu;
    std::condition_variable cv;
    bool                    cancelled = false;
    bool                    pause_get = false;
    bool                    get_started = false;
    bool                    release_get = false;
    int32_t                 server_uid = 101;
    int32_t                 server_offset = 0;
    int                     post_count = 0;
};

P1SlowMockHttp *g_p1_slow_http = nullptr;

void *P1SlowCreate() {
    if (g_p1_slow_http != nullptr) {
        std::lock_guard<std::mutex> lk(g_p1_slow_http->mu);
        g_p1_slow_http->cancelled = false;
    }
    return g_p1_slow_http;
}

void P1SlowSetCancelled(void *raw, bool cancelled) {
    auto *st = static_cast<P1SlowMockHttp *>(raw);
    if (st == nullptr) {
        return;
    }
    {
        std::lock_guard<std::mutex> lk(st->mu);
        st->cancelled = cancelled;
    }
    if (cancelled) {
        st->cv.notify_all();
    }
}

void P1SlowDestroy(void * /*raw*/) {}

wr_err_t P1SlowRequest(void *raw,
                       const wr_http_req_t *req,
                       wr_http_on_header_cb /*on_header*/,
                       wr_http_on_body_cb on_body,
                       void *cb_ctx,
                       wr_http_resp_t *resp) {
    auto *st = static_cast<P1SlowMockHttp *>(raw);
    resp->status_code = 200;
    std::unique_lock<std::mutex> lk(st->mu);
    if (st->cancelled) {
        return WR_ERR_ABORTED;
    }
    if (std::strstr(req->url, "/book/getProgress") != nullptr) {
        if (st->pause_get) {
            st->pause_get   = false;
            st->get_started = true;
            st->cv.notify_all();
            st->cv.wait(lk, [st]() { return st->release_get || st->cancelled; });
            if (st->cancelled) {
                return WR_ERR_ABORTED;
            }
        }
        const int32_t suid = st->server_uid;
        const int32_t soff = st->server_offset;
        lk.unlock();
        char body[256]{};
        std::snprintf(body, sizeof(body),
                      "{\"book\":{\"bookId\":\"BOOK_A\",\"chapterUid\":%d,\"chapterIdx\":1,"
                      "\"chapterOffset\":%d,\"progress\":10,\"updateTime\":1800000000}}",
                      static_cast<int>(suid), static_cast<int>(soff));
        (void)on_body(reinterpret_cast<const uint8_t *>(body), std::strlen(body), cb_ctx);
        return WR_OK;
    }
    if (std::strstr(req->url, "/feature") != nullptr) {
        lk.unlock();
        static constexpr char kBody[] = "{\"feature\":{\"guest_token\":\"tok_fw_slow\"}}";
        (void)on_body(reinterpret_cast<const uint8_t *>(kBody), sizeof(kBody) - 1u, cb_ctx);
        return WR_OK;
    }
    if (std::strstr(req->url, "/book/read") != nullptr) {
        const char *rb = (req->body != nullptr) ? reinterpret_cast<const char *>(req->body) : "";
        int32_t uid = 101;
        int32_t off = 0;
        (void)ExtractJsonInt(rb, "chapterUid", &uid);
        (void)ExtractJsonInt(rb, "chapterOffset", &off);
        st->server_uid    = uid;
        st->server_offset = off;
        st->post_count++;
        lk.unlock();
        static constexpr char kBody[] = "{\"succ\":1}";
        (void)on_body(reinterpret_cast<const uint8_t *>(kBody), sizeof(kBody) - 1u, cb_ctx);
        return WR_OK;
    }
    lk.unlock();
    resp->status_code = 404;
    return WR_OK;
}

const wra_http_backend_t kP1SlowHttpBackend = {
    P1SlowCreate,
    P1SlowRequest,
    P1SlowSetCancelled,
    P1SlowDestroy,
};

void WriteChapter102Wrc(wr_client_t *sc, const wr_book_t *ba) {
    char pwrc102[620]{};
    assert(wr_offline_path(sc, ba, 102, pwrc102, sizeof(pwrc102)) == WR_OK);
    std::string xhtml102 = "<html><body><h1>第二章 待展开章节</h1>";
    for (int i = 0; i < 200; ++i) {
        xhtml102 += "<p>第二章后台展开正文第" + std::to_string(i) +
                    "段，用于验证云端非零锚点定位与休眠唤醒占位页自动恢复，保留足够页数触发预取窗口。</p>";
    }
    xhtml102 += "</body></html>";
    const auto wrc102 = MakeStoreZipWrc("OEBPS/c102.xhtml", xhtml102);
    WriteBytesFile(pwrc102, wrc102.data(), wrc102.size());
}

void SeedThreeChapterBookFixture(const fs::path &cache_dir, bool unpack_102) {
    fs::create_directories(cache_dir);
    wr_hal_t hal{};
    wr_client_t *sc = OpenTestInspectorClient(cache_dir, "92", &hal);

    char acc_dir[620]{};
    assert(wr_store_account_dir(sc, acc_dir, sizeof(acc_dir)) == WR_OK);
    fs::create_directories(acc_dir);
    const std::string vid_marker = "92\n";
    WriteBytesFile(fs::path(acc_dir) / ".vid", vid_marker.data(), vid_marker.size());

    wr_book_t ba{};
    std::strcpy(ba.book_id, "BOOK_A");
    std::strcpy(ba.title, "慢网与补章测试书");
    std::strcpy(ba.author, "墨水屏测试");
    ba.version      = 1;
    ba.format       = WR_FORMAT_EPUB;
    ba.chapter_size = 3;
    assert(wr_store_migrate_v2(sc) == WR_OK);
    assert(wr_store_save_book_meta(sc, &ba) == WR_OK);
    assert(wr_store_save_shelf(sc, &ba, 1u) == WR_OK);

    wr_chapter_t chs[3]{};
    chs[0].chapter_uid = 101; chs[0].chapter_idx = 1; std::strcpy(chs[0].title, "第一章");
    chs[1].chapter_uid = 102; chs[1].chapter_idx = 2; std::strcpy(chs[1].title, "第二章");
    chs[2].chapter_uid = 103; chs[2].chapter_idx = 3; std::strcpy(chs[2].title, "第三章");
    assert(wr_store_save_catalog(sc, &ba, chs, 3u) == WR_OK);

    std::string body_101;
    std::string body_103;
    for (int i = 0; i < 160; ++i) {
        body_101 += "第一章慢网本地翻页测试正文段落，确保网络阻塞时翻页与本地落盘零等待。\n";
        body_103 += "第三章已缓存导航目标正文段落，验证补章迟到不会回跳覆盖用户翻章选择。\n";
    }
    const auto ikc101 = BuildValidIkcBytes(101u, body_101, {});
    const auto ikc103 = BuildValidIkcBytes(103u, body_103, {});
    char p101[620]{}, p103[620]{};
    assert(wr_ikc_chapter_path(sc, &ba, 101, p101, sizeof(p101)) == WR_OK);
    assert(wr_ikc_chapter_path(sc, &ba, 103, p103, sizeof(p103)) == WR_OK);
    WriteBytesFile(p101, ikc101.data(), ikc101.size());
    WriteBytesFile(p103, ikc103.data(), ikc103.size());
    WriteChapter102Wrc(sc, &ba);

    if (unpack_102) {
        wr_ikc_resolved_t res{};
        assert(wr_ikb_materialize_chapter(sc, &ba, 102, &res) == WR_OK);
        assert(wr_ikc_resolved_is_ready(&res));
    }

    wr_client_destroy(sc);
}

void Test4B_P1SlowNetworkNonBlockingPageTurn(const fs::path &root) {
    const fs::path cache_dir = root / "test4b_p1_slow";
    SeedThreeChapterBookFixture(cache_dir, /*unpack_102=*/true);

    wr_hal_t ihal{};
    wr_client_t *ic = OpenTestInspectorClient(cache_dir, "92", &ihal);

    /* Establish verified cloud baseline at (101, 0) */
    wr_progress_t base_p{};
    base_p.present        = true;
    base_p.chapter_uid    = 101;
    base_p.chapter_idx    = 1;
    base_p.chapter_offset = 0;
    base_p.percent        = 10;
    base_p.updated        = 1800000000LL;
    assert(wr_sync_adopt_cloud(ic, "BOOK_A", 1, nullptr, &base_p, nullptr) == WR_OK);

    P1SlowMockHttp mock;
    g_p1_slow_http = &mock;

    TestSdPlatformHooks sd_hooks;
    const wra_platform_hooks_t phooks = sd_hooks.Hooks();

    Esp32PalHarness h;
    h.Init(684u, 1216u, 16u, IKB_PIX_I4, nullptr, /*manual_io=*/false);
    h.net_online = true;

    weread_provider_set_http_backend(&kP1SlowHttpBackend);
    weread_provider_set_platform_hooks(&phooks);

    ibr_shell_cfg_t sh_cfg{};
    ibr_shell_cfg_default(&sh_cfg);
    sh_cfg.pal              = &h.pal;
    sh_cfg.cache_dir        = cache_dir.c_str();
    sh_cfg.enable_prerender = false;

    ibr_shell_t *shell = nullptr;
    assert(ibr_shell_create(&shell, &sh_cfg) == IKB_OK);
    void *wra_ctx = nullptr;
    assert(ibr_shell_add_provider(shell, weread_provider_get(), &wra_ctx) == IKB_OK);
    assert(ibr_shell_force_present(shell) == IKB_OK);

    /* Open BOOK_A -> wait initial cloud check -> advance to page 1 */
    SelectListItemByTitle(shell, weread_provider_get(), wra_ctx, "慢网");
    h.pal.task.wait_idle(h.pal.task.ctx);
    assert(ibr_shell_poll_providers(shell) == IKB_OK);
    SendKey(shell, IBR_KEY_NEXT);

    /* Pause mock HTTP inside WRA_JOB_PUSH_SYNC (/book/getProgress) */
    {
        std::lock_guard<std::mutex> lk(mock.mu);
        mock.pause_get   = true;
        mock.get_started = false;
        mock.release_get = false;
    }
    assert(weread_provider_get()->on_action(wra_ctx, WRA_ACT_SYNC_CLOUD) == IKB_OK);
    {
        std::unique_lock<std::mutex> lk(mock.mu);
        mock.cv.wait(lk, [&]() { return mock.get_started; });
    }

    const uint32_t present_before = h.present_count;
    /* Turn 2 cached pages WHILE WRA_JOB_PUSH_SYNC HTTP is paused! */
    SendKey(shell, IBR_KEY_NEXT);
    SendKey(shell, IBR_KEY_NEXT);

    assert(h.present_count >= present_before + 2u);
    const rd_session_t *sess = ibr_shell_reader_session(shell);
    assert(sess != nullptr && !sess->cur.missing && sess->cur_page == 3u);
    rd_position_t latest_pos{};
    assert(rd_session_get_position(sess, &latest_pos) == IKB_OK);
    assert(latest_pos.chapter_uid == 101u && latest_pos.text_offset > 0u);

    /* Confirm local .wrp & .wrq updated BEFORE releasing paused HTTP! */
    wr_position_t wrp_mid{};
    wr_sync_record_t wrq_mid{};
    assert(wr_sync_load_position(ic, "BOOK_A", 1, &wrp_mid) == WR_OK);
    assert(wr_sync_load_record(ic, "BOOK_A", 1, &wrq_mid) == WR_OK);
    assert(wrp_mid.offset == latest_pos.text_offset);
    assert(wrq_mid.local.offset == latest_pos.text_offset);

    {
        std::lock_guard<std::mutex> lk(mock.mu);
        assert(!mock.release_get);
        mock.release_get = true;
    }
    mock.cv.notify_all();

    h.pal.task.wait_idle(h.pal.task.ctx);
    assert(ibr_shell_poll_providers(shell) == IKB_OK);

    /* After old HTTP response returns, latest local position MUST remain preserved! */
    wr_position_t wrp_after{};
    wr_sync_record_t wrq_after{};
    assert(wr_sync_load_position(ic, "BOOK_A", 1, &wrp_after) == WR_OK);
    assert(wr_sync_load_record(ic, "BOOK_A", 1, &wrq_after) == WR_OK);
    assert(wrp_after.offset == latest_pos.text_offset);
    assert(wrq_after.local.offset == latest_pos.text_offset);
    assert(wrq_after.pending && !wrq_after.blocked);

    ibr_shell_destroy(shell);
    weread_provider_set_http_backend(nullptr);
    weread_provider_set_platform_hooks(nullptr);
    wr_client_destroy(ic);
    h.DestroyAndAssertClean();
    assert(sd_hooks.begin_calls.load() > 0u);
    assert(sd_hooks.begin_calls.load() == sd_hooks.end_calls.load());
    g_p1_slow_http = nullptr;
    std::puts("PASS  Test 4B (P1): Slow-network non-blocking page turn, present(), and .wrp/.wrq update before HTTP release");
}

/* ---- Test 4C (P1): Late Materialization Navigation Guard ---- */
void Test4C_P1LateMaterializationNavigationGuard(const fs::path &root) {
    const fs::path cache_dir = root / "test4c_p1_latemat";
    SeedThreeChapterBookFixture(cache_dir, /*unpack_102=*/true);

    wr_hal_t ihal{};
    wr_client_t *ic = OpenTestInspectorClient(cache_dir, "92", &ihal);

    wr_book_t ba{};
    std::strcpy(ba.book_id, "BOOK_A");
    std::strcpy(ba.title, "补章防回跳测试书");
    std::strcpy(ba.author, "墨水屏测试");
    ba.version      = 1;
    ba.format       = WR_FORMAT_EPUB;
    ba.chapter_size = 3;

    /* Compute valid non-zero cloud UTF-16 offset in 102 (deep enough to land past page 0
     * even with ibreader's tightened default E-Ink spacing/margin presets). */
    int32_t cloud_u16 = -1;
    uint32_t expected_u8 = 0u;
    for (uint32_t cand = 3600u; cand < 3630u; ++cand) {
        if (wr_ikb_chapter_utf8_to_utf16(ic, &ba, 102, cand, &cloud_u16) == WR_OK && cloud_u16 > 0) {
            expected_u8 = cand;
            break;
        }
    }
    assert(cloud_u16 > 0 && expected_u8 >= 3600u);

    ba.progress_chapter_uid    = 102;
    ba.progress_chapter_idx    = 2;
    ba.progress_chapter_offset = cloud_u16;
    ba.read_update_time        = 1735600000LL;
    assert(wr_store_save_shelf(ic, &ba, 1u) == WR_OK);

    char ikc102[620]{};
    assert(wr_ikc_chapter_path(ic, &ba, 102, ikc102, sizeof(ikc102)) == WR_OK);

    TestSdPlatformHooks sd_hooks;
    const wra_platform_hooks_t phooks = sd_hooks.Hooks();

    Esp32PalHarness h;
    h.Init(684u, 1216u, 16u, IKB_PIX_I4, nullptr, /*manual_io=*/true);
    h.net_online = false;

    weread_provider_set_http_backend(nullptr);
    weread_provider_set_platform_hooks(&phooks);

    ibr_shell_cfg_t sh_cfg{};
    ibr_shell_cfg_default(&sh_cfg);
    sh_cfg.pal              = &h.pal;
    sh_cfg.cache_dir        = cache_dir.c_str();
    sh_cfg.enable_prerender = false;

    ibr_shell_t *shell = nullptr;
    assert(ibr_shell_create(&shell, &sh_cfg) == IKB_OK);
    void *wra_ctx = nullptr;
    assert(ibr_shell_add_provider(shell, weread_provider_get(), &wra_ctx) == IKB_OK);
    assert(ibr_shell_force_present(shell) == IKB_OK);

    /* Capture direct-cache-hit baseline page for (102, cloud_u16) */
    SendKey(shell, IBR_KEY_SELECT);
    const rd_session_t *sess = ibr_shell_reader_session(shell);
    assert(sess != nullptr && !sess->cur.missing && sess->cur.chapter_uid == 102u);
    const uint32_t direct_page = sess->cur_page;
    assert(direct_page > 0u);
    SendKey(shell, IBR_KEY_BACK);

    /* Group A: Remove 102.ikc & restore pending 102.wrc -> open from non-zero cloud offset ->
     * flip to cached 103 -> let 102 finish -> assert stays on 103 (current page AND reopen position)! */
    assert(fs::remove(ikc102));
    WriteChapter102Wrc(ic, &ba);
    DeleteBookProgressFiles(ic, "BOOK_A", 1);

    SendKey(shell, IBR_KEY_SELECT);
    sess = ibr_shell_reader_session(shell);
    assert(sess != nullptr && sess->cur.missing && sess->cur.chapter_uid == 102u);

    /* Flip to cached 103 and advance 1 page inside 103 */
    SendKey(shell, IBR_KEY_NEXT);
    SendKey(shell, IBR_KEY_NEXT);
    sess = ibr_shell_reader_session(shell);
    assert(sess != nullptr && !sess->cur.missing && sess->cur.chapter_uid == 103u);
    const uint32_t page_103   = sess->cur_page;
    const uint32_t anchor_103 = sess->anchor_offset;
    assert(anchor_103 > 0u);

    /* Let 102 materialize on disk and poll UI */
    assert(ibr_pal_task_esp32_run_one_io(h.task));
    assert(fs::exists(ikc102));
    assert(ibr_shell_poll_providers(shell) == IKB_OK);

    /* MUST stay on 103! */
    sess = ibr_shell_reader_session(shell);
    assert(sess != nullptr && !sess->cur.missing && sess->cur.chapter_uid == 103u);
    assert(sess->cur_page == page_103 && sess->anchor_offset == anchor_103);

    /* Close and reopen -> MUST still reopen at 103 / anchor_103! */
    SendKey(shell, IBR_KEY_BACK);
    SendKey(shell, IBR_KEY_SELECT);
    sess = ibr_shell_reader_session(shell);
    assert(sess != nullptr && !sess->cur.missing && sess->cur.chapter_uid == 103u);
    assert(sess->cur_page == page_103 && sess->anchor_offset == anchor_103);
    SendKey(shell, IBR_KEY_BACK);

    /* Group B (Control): Stay on 102 waiting -> lands on exact cloud anchor matching direct hit! */
    assert(fs::remove(ikc102));
    WriteChapter102Wrc(ic, &ba);
    DeleteBookProgressFiles(ic, "BOOK_A", 1);

    SendKey(shell, IBR_KEY_SELECT);
    sess = ibr_shell_reader_session(shell);
    assert(sess != nullptr && sess->cur.missing && sess->cur.chapter_uid == 102u);

    assert(ibr_pal_task_esp32_run_one_io(h.task));
    assert(ibr_shell_poll_providers(shell) == IKB_OK);
    sess = ibr_shell_reader_session(shell);
    assert(sess != nullptr && !sess->cur.missing && sess->cur.chapter_uid == 102u);
    assert(sess->cur_page == direct_page);
    rd_page_info_t pinfo{};
    assert(rd_session_get_page_info(sess, &pinfo) == IKB_OK);
    assert(expected_u8 >= pinfo.text_offset && expected_u8 < pinfo.text_end_offset);

    ibr_shell_destroy(shell);
    weread_provider_set_platform_hooks(nullptr);
    wr_client_destroy(ic);
    h.DestroyAndAssertClean();
    assert(sd_hooks.begin_calls.load() > 0u);
    assert(sd_hooks.begin_calls.load() == sd_hooks.end_calls.load());
    std::puts("PASS  Test 4C (P1): Late materialization navigation guard (stays on 103; control lands on exact 102 cloud anchor)");
}

/* ---- Test 4D (P2): Materialize-Before-Poll + Sleep + Failed Mount + Remount Wake + 3 Cycles ---- */
void Test4D_P2WakePlaceholderRecoveryAndCycles(const fs::path &root) {
    const fs::path cache_dir = root / "test4d_p2_wake";
    SeedThreeChapterBookFixture(cache_dir, /*unpack_102=*/false);

    wr_hal_t ihal{};
    wr_client_t *ic = OpenTestInspectorClient(cache_dir, "92", &ihal);

    wr_book_t ba{};
    std::strcpy(ba.book_id, "BOOK_A");
    ba.version      = 1;
    ba.format       = WR_FORMAT_EPUB;
    ba.chapter_size = 3;

    char ikc102[620]{};
    assert(wr_ikc_chapter_path(ic, &ba, 102, ikc102, sizeof(ikc102)) == WR_OK);
    assert(!fs::exists(ikc102));

    /* Replace 103.ikc with pending 103.wrc before opening so step 6 can queue a
     * pre-sleep prefetch(103) job when turning to the end of chapter 102! */
    char ikc103[620]{};
    assert(wr_ikc_chapter_path(ic, &ba, 103, ikc103, sizeof(ikc103)) == WR_OK);
    assert(fs::remove(ikc103));
    char pwrc103[620]{};
    assert(wr_offline_path(ic, &ba, 103, pwrc103, sizeof(pwrc103)) == WR_OK);
    const auto wrc103 = MakeStoreZipWrc("OEBPS/c103.xhtml", "<html><body><p>第三章预取</p></body></html>");
    WriteBytesFile(pwrc103, wrc103.data(), wrc103.size());

    const uint32_t target_off = 1400u;
    wr_position_t pos102{};
    pos102.uid      = 102;
    pos102.offset   = target_off;
    pos102.chapter  = 2u;
    pos102.chapters = 3u;
    pos102.page     = 2u;
    pos102.pages    = 4u;
    pos102.sequence = 10u;
    pos102.updated  = 1735600100LL;
    assert(wr_sync_save_position(ic, "BOOK_A", 1, &pos102) == WR_OK);

    TestSdPlatformHooks sd_hooks;
    const wra_platform_hooks_t phooks = sd_hooks.Hooks();

    Esp32PalHarness h;
    h.Init(684u, 1216u, 16u, IKB_PIX_I4, nullptr, /*manual_io=*/true);
    h.net_online = false;

    weread_provider_set_http_backend(nullptr);
    weread_provider_set_platform_hooks(&phooks);

    ibr_shell_cfg_t sh_cfg{};
    ibr_shell_cfg_default(&sh_cfg);
    sh_cfg.pal              = &h.pal;
    sh_cfg.cache_dir        = cache_dir.c_str();
    sh_cfg.enable_prerender = false;

    ibr_shell_t *shell = nullptr;
    assert(ibr_shell_create(&shell, &sh_cfg) == IKB_OK);
    void *wra_ctx = nullptr;
    assert(ibr_shell_add_provider(shell, weread_provider_get(), &wra_ctx) == IKB_OK);
    assert(ibr_shell_force_present(shell) == IKB_OK);

    /* 1) Open BOOK_A -> lands on placeholder for 102, queues materialize job */
    SendKey(shell, IBR_KEY_SELECT);
    const rd_session_t *sess = ibr_shell_reader_session(shell);
    assert(sess != nullptr && sess->cur.missing && sess->cur.chapter_uid == 102u);

    /* 2) 102 finishes writing to disk BEFORE UI calls poll! */
    assert(ibr_pal_task_esp32_run_one_io(h.task));
    assert(fs::exists(ikc102));
    assert(sess->cur.missing);

    wra_provider_stats_t pst_before_sleep{};
    weread_provider_get_stats(wra_ctx, &pst_before_sleep);

    /* 3) Suspend + Quiesce -> assert 0 open handles -> Unmount SD */
    ibr_shell_suspend(shell);
    SdAccessQuiesce();
    assert(ibr_pal_fs_esp32_open_handle_count(h.fs) == 0u);
    assert(SdAccessIsIdle());
    SimulatedSdUnmount();

    /* 4) Failed mount first resume -> MUST fail with IKB_ERR_IO, 0 storage reads, stay suspended! */
    const uint32_t storage_before_fail = sd_hooks.begin_calls.load();
    const uint32_t present_before_fail = h.present_count;
    assert(ibr_shell_resume(shell) == IKB_ERR_IO);
    assert(sd_hooks.begin_calls.load() == storage_before_fail);
    assert(h.present_count == present_before_fail);
    assert(ibr_pal_fs_esp32_open_handle_count(h.fs) == 0u);
    {
        ibr_shell_stats_t st{};
        ibr_shell_get_stats(shell, &st);
        assert(st.suspended);
    }

    /* 5) Remount SD + second resume -> wra_resume detects 102 on disk -> renders real text
     *    immediately with 0 manual page turns and 0 re-downloads of 102 (only 1 immediate
     *    background prefetch queued for the unmaterialized next chapter 103)! */
    SimulatedSdRemount();
    assert(ibr_shell_resume(shell) == IKB_OK);
    assert(h.present_count > present_before_fail);
    sess = ibr_shell_reader_session(shell);
    assert(sess != nullptr && !sess->cur.missing && sess->cur.chapter_uid == 102u);
    assert(sess->cur_page > 0u);
    rd_page_info_t pinfo{};
    assert(rd_session_get_page_info(sess, &pinfo) == IKB_OK);
    assert(target_off >= pinfo.text_offset && target_off < pinfo.text_end_offset);

    wra_provider_stats_t pst_after_wake{};
    weread_provider_get_stats(wra_ctx, &pst_after_wake);
    assert(pst_after_wake.jobs_submitted == pst_before_sleep.jobs_submitted + 1u);
    assert(pst_after_wake.inflight_jobs == 1u);
    assert(!fs::exists(ikc103));

    /* 6) Inject a late pre-sleep task completion after wake -> current page/progress untouched! */
    assert(sess->cur.layout.page_count >= 4u);
    while (sess->cur_page + 1u < sess->cur.layout.page_count) {
        SendKey(shell, IBR_KEY_NEXT);
    }
    wra_provider_stats_t pst_pre_late{};
    weread_provider_get_stats(wra_ctx, &pst_pre_late);
    assert(pst_pre_late.inflight_jobs >= 1u);
    const uint32_t saved_page_late = sess->cur_page;
    rd_position_t saved_pos_late{};
    assert(rd_session_get_position(sess, &saved_pos_late) == IKB_OK);
    assert(saved_pos_late.chapter_uid == 102u);

    /* Suspend -> unmount -> remount -> resume -> THEN run pre-sleep job after wake! */
    ibr_shell_suspend(shell);
    SdAccessQuiesce();
    assert(ibr_pal_fs_esp32_open_handle_count(h.fs) == 0u && SdAccessIsIdle());
    SimulatedSdUnmount();
    SimulatedSdRemount();
    assert(ibr_shell_resume(shell) == IKB_OK);
    assert(ibr_pal_task_esp32_run_one_io(h.task));
    assert(ibr_shell_poll_providers(shell) == IKB_OK);
    assert(!fs::exists(ikc103)); /* pre-sleep epoch aborted before writing */

    sess = ibr_shell_reader_session(shell);
    assert(sess != nullptr && !sess->cur.missing && sess->cur.chapter_uid == 102u);
    assert(sess->cur_page == saved_page_late);
    rd_position_t check_pos_late{};
    assert(rd_session_get_position(sess, &check_pos_late) == IKB_OK);
    assert(check_pos_late.chapter_uid == saved_pos_late.chapter_uid);
    assert(check_pos_late.text_offset == saved_pos_late.text_offset);

    /* 7) 3 repeated suspend/resume cycles -> 0 handle/memory/task growth! */
    const size_t base_open_handles = ibr_pal_fs_esp32_open_handle_count(h.fs);
    const size_t base_reg_handles  = ibr_pal_fs_esp32_registered_handle_count(h.fs);
    ibr_pal_mem_esp32_stats_t base_mem{};
    ibr_pal_mem_esp32_get_stats(h.mem, &base_mem);
    const uint32_t base_io_tasks  = g_task_audit.io_creates.load();
    const uint32_t base_pre_tasks = g_task_audit.pre_creates.load();

    for (int cycle = 0; cycle < 3; ++cycle) {
        ibr_shell_suspend(shell);
        SdAccessQuiesce();
        assert(ibr_pal_fs_esp32_open_handle_count(h.fs) == 0u);
        assert(SdAccessIsIdle());
        SimulatedSdUnmount();
        assert(ibr_shell_resume(shell) == IKB_ERR_IO);
        SimulatedSdRemount();
        assert(ibr_shell_resume(shell) == IKB_OK);
        assert(ibr_shell_poll_providers(shell) == IKB_OK);
    }

    ibr_pal_mem_esp32_stats_t end_mem{};
    ibr_pal_mem_esp32_get_stats(h.mem, &end_mem);
    assert(ibr_pal_fs_esp32_open_handle_count(h.fs) == base_open_handles);
    assert(ibr_pal_fs_esp32_registered_handle_count(h.fs) == base_reg_handles);
    assert(end_mem.fast_live_bytes <= base_mem.fast_live_bytes);
    assert(end_mem.large_live_bytes <= base_mem.large_live_bytes);
    assert(g_task_audit.io_creates.load() == base_io_tasks);
    assert(g_task_audit.pre_creates.load() == base_pre_tasks);

    ibr_shell_destroy(shell);
    weread_provider_set_platform_hooks(nullptr);
    wr_client_destroy(ic);
    h.DestroyAndAssertClean();
    assert(sd_hooks.begin_calls.load() == sd_hooks.end_calls.load());
    std::puts("PASS  Test 4D (P2): Materialize-before-poll sleep, fail-closed mount (0 reads), remount auto-reload, late pre-sleep isolation, and 3-cycle stability");
}

/* ============================================================================
 * Test 5 (Round-2 Firmware Integration Acceptance):
 *   Static ABI V2 Check + Test 5A (P0-1) + Test 5B (P0-2) + Test 5C (P1-1)
 *   + Test 5D (P1-2) + Test 5E (P1-3) + Test 5F (P2-1)
 * ========================================================================== */

void WaitTaskExitsSettled() {
    for (int i = 0; i < 100; ++i) {
        if (g_task_audit.internal_deletes.load() == g_task_audit.io_creates.load() &&
            g_task_audit.caps_deletes.load() == g_task_audit.pre_creates.load()) {
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    assert(g_task_audit.internal_deletes.load() == g_task_audit.io_creates.load());
    assert(g_task_audit.caps_deletes.load() == g_task_audit.pre_creates.load());
}

void DrainManualIoAndPoll(ibr_pal_task_esp32_t *task, ibr_shell_t *shell, int max_rounds = 16) {
    for (int i = 0; i < max_rounds; ++i) {
        const bool ran = ibr_pal_task_esp32_run_one_io(task);
        assert(ibr_shell_poll_providers(shell) == IKB_OK);
        if (!ran) {
            break;
        }
    }
}

/* Mock NVS KV store mirroring ESP32 wr_hal_esp32 session persistence */
struct MockNvsKvStore {
    std::mutex mu;
    std::vector<std::pair<std::string, std::string>> entries;
    std::atomic<uint32_t> total_writes{0u};
    std::atomic<uint32_t> session_writes{0u};

    static bool GetCb(void *raw, const char *key, char *buf, size_t cap) {
        auto *kv = static_cast<MockNvsKvStore *>(raw);
        std::lock_guard<std::mutex> lk(kv->mu);
        for (const auto &e : kv->entries) {
            if (e.first == key) {
                std::snprintf(buf, cap, "%s", e.second.c_str());
                return true;
            }
        }
        return false;
    }

    static bool SetCb(void *raw, const char *key, const char *val) {
        auto *kv = static_cast<MockNvsKvStore *>(raw);
        std::lock_guard<std::mutex> lk(kv->mu);
        kv->total_writes.fetch_add(1u, std::memory_order_relaxed);
        if (std::strcmp(key, "vid") == 0 ||
            std::strcmp(key, "access_token") == 0 ||
            std::strcmp(key, "refresh_token") == 0 ||
            std::strcmp(key, "user_name") == 0) {
            kv->session_writes.fetch_add(1u, std::memory_order_relaxed);
        }
        for (auto &e : kv->entries) {
            if (e.first == key) {
                e.second = val;
                return true;
            }
        }
        kv->entries.emplace_back(key, val);
        return true;
    }

    static bool DelCb(void *raw, const char *key) {
        auto *kv = static_cast<MockNvsKvStore *>(raw);
        std::lock_guard<std::mutex> lk(kv->mu);
        kv->entries.erase(
            std::remove_if(kv->entries.begin(), kv->entries.end(),
                           [key](const auto &e) { return e.first == key; }),
            kv->entries.end());
        return true;
    }

    wr_hal_t MakeHal() {
        wr_hal_t hal{};
        hal.ctx          = this;
        hal.http_request = [](void *, const wr_http_req_t *, wr_http_on_header_cb,
                              wr_http_on_body_cb, void *, wr_http_resp_t *) -> wr_err_t {
            return WR_ERR_HTTP;
        };
        hal.kv_get       = GetCb;
        hal.kv_set       = SetCb;
        hal.kv_del       = DelCb;
        hal.now_ms       = [](void *) -> int64_t { return 1735600000000LL; };
        hal.random_bytes = [](void *, uint8_t *p, size_t n) { std::memset(p, 0x3Cu, n); };
        return hal;
    }
};

/* Helper: Write plain VERBATIM standalone .ikc directly for a chapter */
void WritePlainIkcForChapter(wr_client_t *ic, const wr_book_t *book, int32_t uid,
                             const std::string &text) {
    std::string clean = text;
    while (!clean.empty() && clean.back() == '\n') {
        clean.pop_back();
    }
    ikc_build_meta_t in{};
    in.chapter_uid   = static_cast<uint32_t>(uid);
    in.flags         = IKC_FLAG_TEXT_VERBATIM;
    in.text_codec    = static_cast<uint8_t>(IKB_CODEC_RAW);
    in.compute_utf16 = true;
    in.text          = clean.data();
    in.text_size     = static_cast<uint32_t>(clean.size());

    BufIoCtx out_buf;
    ikb_io_t io{};
    io.read_at  = VecReadAt;
    io.write_at = VecWriteAt;
    io.get_size = VecGetSize;
    io.sync     = VecSync;
    io.ctx      = &out_buf;

    ikc_header_t hdr{};
    assert(ikc_write(&io, &in, nullptr, nullptr, &kStdIkbAlloc, &hdr) == IKB_OK);

    char ikc_path[620]{};
    assert(wr_ikc_chapter_path(ic, book, uid, ikc_path, sizeof(ikc_path)) == WR_OK);
    WriteBytesFile(ikc_path, out_buf.buf.data(), out_buf.buf.size());
}

/* Helper: Build valid standalone .ikc with IKC_FLAG_HAS_MISSING_IMAGES */
std::vector<uint8_t> BuildMissingImageIkcBytes(uint32_t chapter_uid, const std::string &body_text) {
    std::string full_text = body_text;
    if (!full_text.empty() && full_text.back() != '\n') {
        full_text.push_back('\n');
    }
    const uint32_t img_off = static_cast<uint32_t>(full_text.size());
    full_text += "\xEF\xBF\xBC\n缺图占位后继续正文内容。";

    const char *kAlt = "待补齐插图";
    ikc_image_input_t img{};
    img.text_offset = img_off;
    img.orig_w      = 160u;
    img.orig_h      = 100u;
    img.enc_w       = 0u;
    img.enc_h       = 0u;
    img.stride      = 0u;
    img.pixel_fmt   = static_cast<uint8_t>(IKB_PIX_NONE);
    img.codec       = static_cast<uint8_t>(IKB_CODEC_RAW);
    img.flags       = IKB_IMG_FLAG_SOURCE_MISSING;
    img.alt         = kAlt;
    img.alt_len     = static_cast<uint16_t>(std::strlen(kAlt));
    img.raw_size    = 0u;

    ikc_build_meta_t in{};
    in.chapter_uid   = chapter_uid;
    in.flags         = IKC_FLAG_TEXT_VERBATIM;
    in.text_codec    = static_cast<uint8_t>(IKB_CODEC_RAW);
    in.compute_utf16 = true;
    in.text          = full_text.data();
    in.text_size     = static_cast<uint32_t>(full_text.size());
    in.images        = &img;
    in.image_count   = 1u;

    BufIoCtx out_buf;
    ikb_io_t io{};
    io.read_at  = VecReadAt;
    io.write_at = VecWriteAt;
    io.get_size = VecGetSize;
    io.sync     = VecSync;
    io.ctx      = &out_buf;

    ikc_header_t hdr{};
    assert(ikc_write(&io, &in, nullptr, nullptr, &kStdIkbAlloc, &hdr) == IKB_OK);
    assert((hdr.flags & IKC_FLAG_HAS_MISSING_IMAGES) != 0u);
    return out_buf.buf;
}

/* Helper: Build Chinese + ASCII XHTML for chapter 102 .wrz where UTF-16 offset 600 == UTF-8 byte 1187.
 * 293 x "汉" (3B, 1u16) + 1 x "·" (2B, 1u16) + >=306 ASCII (1B, 1u16) before any later non-ASCII:
 * => 293 + 1 + 306 = 600 UTF-16 code units; 879 + 2 + 306 = 1187 UTF-8 bytes! */
std::string BuildChinese1187Xhtml() {
    std::string xh = "<?xml version=\"1.0\" encoding=\"UTF-8\"?><html><body>";
    for (int p = 0; p < 9; ++p) {
        xh += "<p>";
        for (int i = 0; i < 30; ++i) {
            xh += "\xE6\xB1\x89";
        }
        xh.append(25u, 'a');
        xh += "</p>";
    }
    xh += "<p>";
    for (int i = 0; i < 23; ++i) {
        xh += "\xE6\xB1\x89";
    }
    xh += "\xC2\xB7";
    xh.append(80u, 'a');
    xh += "</p>";
    for (int p = 0; p < 90; ++p) {
        xh += "<p>中文对照续读段" + std::to_string(p) +
              "：验证云端偏移六百映射精确字节一千一百八十七与双屏文本区间一致性。</p>";
    }
    xh += "</body></html>";
    return xh;
}

/* Save a real .wrz file via wr_raw_chapter_save() using an in-memory mock HTTP zip response */
void SaveRawWrzChapter(const fs::path &cache_dir, const char *vid,
                       const wr_book_t *book, const wr_chapter_t *ch,
                       const std::string &xhtml) {
    struct WrzSeedCtx {
        std::vector<uint8_t> zip_bytes;
    };
    WrzSeedCtx seed{MakeStoreZipWrc("OEBPS/Text/ch.xhtml", xhtml)};

    wr_hal_t hal{};
    hal.ctx = &seed;
    hal.http_request = [](void *raw, const wr_http_req_t *req, wr_http_on_header_cb,
                          wr_http_on_body_cb on_body, void *cb_ctx,
                          wr_http_resp_t *resp) -> wr_err_t {
        auto *s = static_cast<WrzSeedCtx *>(raw);
        resp->status_code = 200;
        if (std::strstr(req->url, "/book/chapterdownload") != nullptr) {
            (void)on_body(s->zip_bytes.data(), s->zip_bytes.size(), cb_ctx);
            return WR_OK;
        }
        resp->status_code = 404;
        return WR_OK;
    };
    hal.now_ms       = [](void *) -> int64_t { return 1735600000000LL; };
    hal.random_bytes = [](void *, uint8_t *p, size_t n) { std::memset(p, 0x5Au, n); };

    wr_client_t *sc = wr_client_create(&hal, nullptr);
    assert(sc != nullptr);
    assert(wr_client_set_cache_dir(sc, cache_dir.c_str()) == WR_OK);
    wr_session_t sess{};
    std::snprintf(sess.vid, sizeof(sess.vid), "%s", vid);
    std::snprintf(sess.access_token, sizeof(sess.access_token), "%s", "seed_wrz_tok");
    assert(wr_client_set_session(sc, &sess) == WR_OK);
    assert(wr_raw_chapter_save(sc, book, ch) == WR_OK);
    wr_client_destroy(sc);
}

/* ---- Static ABI V2 Check ---- */
void Test5_StaticAbiCheck(const fs::path &root) {
    const fs::path cache_dir = root / "test5_abi_cache";
    const fs::path books_dir = root / "test5_abi_books";
    SeedThreeChapterBookFixture(cache_dir, /*unpack_102=*/true);
    fs::create_directories(books_dir);

    const ibr_provider_t *wra_prov = weread_provider_get();
    const ibr_provider_t *loc_prov = ibr_local_provider_get();
    assert(wra_prov != nullptr && loc_prov != nullptr);
    assert(wra_prov->api_version == IBR_PROVIDER_API_V2);
    assert(wra_prov->struct_size == sizeof(ibr_provider_t));
    assert(wra_prov->prepare_shutdown != nullptr);
    assert(ibr_provider_validate_abi(wra_prov) == IKB_OK);

    assert(loc_prov->api_version == IBR_PROVIDER_API_V2);
    assert(loc_prov->struct_size == sizeof(ibr_provider_t));
    assert(ibr_provider_validate_abi(loc_prov) == IKB_OK);

    Esp32PalHarness h;
    h.Init(684u, 1216u, 16u, IKB_PIX_I4, nullptr, /*manual_io=*/true);
    h.net_online = false;

    ibr_shell_cfg_t sh_cfg{};
    ibr_shell_cfg_default(&sh_cfg);
    sh_cfg.pal              = &h.pal;
    sh_cfg.books_dir        = books_dir.c_str();
    sh_cfg.cache_dir        = cache_dir.c_str();
    sh_cfg.enable_prerender = false;

    ibr_shell_t *shell = nullptr;
    assert(ibr_shell_create(&shell, &sh_cfg) == IKB_OK);

    const ibr_host_t *host = ibr_shell_host(shell);
    assert(host != nullptr);
    assert(host->api_version == IBR_PROVIDER_API_V2);
    assert(host->struct_size == sizeof(ibr_host_t));
    assert(host->notify_chapter_ready != nullptr);
    assert(host->notify_chapter_ready_at != nullptr);

    /* Confirm V2 host rejects synthetic V1 provider BEFORE calling init()! */
    static uint32_t v1_init_calls = 0u;
    ibr_provider_t legacy_v1{};
    legacy_v1.id           = "legacy_v1";
    legacy_v1.display_name = "Legacy V1";
    legacy_v1.api_version  = IBR_PROVIDER_API_V1;
    legacy_v1.init = [](void **, const ibr_host_t *) -> ikb_err_t {
        v1_init_calls++;
        return IKB_OK;
    };
    legacy_v1.describe_view = [](void *, ibr_view_desc_t *) -> ikb_err_t { return IKB_OK; };
    assert(ibr_shell_add_provider(shell, &legacy_v1, nullptr) == IKB_ERR_UNSUPPORTED);
    assert(v1_init_calls == 0u);

    void *wra_ctx = nullptr;
    void *loc_ctx = nullptr;
    assert(ibr_shell_add_provider(shell, wra_prov, &wra_ctx) == IKB_OK);
    assert(ibr_shell_add_provider(shell, loc_prov, &loc_ctx) == IKB_OK);
    assert(ibr_shell_force_present(shell) == IKB_OK);

    /* Open BOOK_A (chapter 101, page 0) then invoke notify_chapter_ready_at with non-zero offset */
    SendKey(shell, IBR_KEY_SELECT);
    const rd_session_t *sess = ibr_shell_reader_session(shell);
    assert(sess != nullptr && !sess->cur.missing && sess->cur.chapter_uid == 101u);
    assert(sess->cur_page == 0u && sess->cur.layout.page_count >= 3u);

    const uint64_t live_gen = host->active_doc_generation(host->host_ctx);
    assert(live_gen > 0ull);
    const uint32_t target_u8 = rd_layout_page_offset(&sess->cur.layout, 2u) + 30u;
    assert(target_u8 > 0u);

    /* Stale generation returns IKB_ERR_ABORTED */
    assert(host->notify_chapter_ready_at(host->host_ctx, live_gen + 77ull, 101u, target_u8) ==
           IKB_ERR_ABORTED);
    assert(sess->cur_page == 0u);

    /* Live generation non-zero notify_chapter_ready_at returns IKB_OK and lands on page >= 2! */
    assert(host->notify_chapter_ready_at(host->host_ctx, live_gen, 101u, target_u8) == IKB_OK);
    assert(sess->cur_page >= 2u);
    rd_page_info_t pinfo{};
    assert(rd_session_get_page_info(sess, &pinfo) == IKB_OK);
    assert(target_u8 >= pinfo.text_offset && target_u8 < pinfo.text_end_offset);

    ibr_shell_destroy(shell);
    h.DestroyAndAssertClean();
    std::printf(
        "PASS  Test 5 (Static ABI V2): wra/local/host api_v=%u prov_sz=%zu host_sz=%zu "
        "v1_rejected(init=%u) notify_at(%u)->IKB_OK page=%u [%u,%u) open_handles=0\n",
        static_cast<unsigned>(IBR_PROVIDER_API_V2), sizeof(ibr_provider_t), sizeof(ibr_host_t),
        static_cast<unsigned>(v1_init_calls), static_cast<unsigned>(target_u8),
        static_cast<unsigned>(pinfo.page_index), static_cast<unsigned>(pinfo.text_offset),
        static_cast<unsigned>(pinfo.text_end_offset));
}

/* ---- Test 5A (P0-1): Direct ibr_shell_destroy During Blocked QR Poll ---- */
void Test5A_P01DirectDestroyBlockedQrPoll(const fs::path &root) {
    const fs::path cache_dir = root / "test5a_p01_cache";
    const fs::path books_dir = root / "test5a_p01_books";
    fs::create_directories(cache_dir);
    fs::create_directories(books_dir);

    P0MockHttp mock;
    mock.qr_png    = MakeTestGrayPng(48u, 48u, 5u);
    mock.qr_b64    = Base64Encode(mock.qr_png);
    mock.cover_png = MakeTestGrayPng(48u, 64u, 11u);
    g_p0_http      = &mock;

    MockNvsKvStore nvs;
    TestSdPlatformHooks sd_hooks;
    const wra_platform_hooks_t phooks = sd_hooks.Hooks();

    /* 1) Blocked QR confirmation poll -> skip ibr_shell_suspend -> direct ibr_shell_destroy */
    Esp32PalHarness h1;
    h1.Init(684u, 1216u, 16u, IKB_PIX_I4, nullptr, /*manual_io=*/false);
    h1.net_online = true;

    wr_hal_t nvs_hal1 = nvs.MakeHal();
    wr_client_t *cli1 = wr_client_create(&nvs_hal1, nullptr);
    assert(cli1 != nullptr);
    assert(wr_client_set_cache_dir(cli1, cache_dir.c_str()) == WR_OK);

    weread_provider_set_http_backend(&kP0MockHttpBackend);
    weread_provider_set_platform_hooks(&phooks);

    ibr_shell_cfg_t sh_cfg{};
    ibr_shell_cfg_default(&sh_cfg);
    sh_cfg.pal              = &h1.pal;
    sh_cfg.books_dir        = books_dir.c_str();
    sh_cfg.cache_dir        = cache_dir.c_str();
    sh_cfg.enable_prerender = false;

    ibr_shell_t *shell1 = nullptr;
    assert(ibr_shell_create(&shell1, &sh_cfg) == IKB_OK);
    void *wra_ctx1 = nullptr;
    void *loc_ctx1 = nullptr;
    assert(ibr_shell_add_provider(shell1, weread_provider_get(), &wra_ctx1) == IKB_OK);
    assert(ibr_shell_add_provider(shell1, ibr_local_provider_get(), &loc_ctx1) == IKB_OK);
    assert(weread_provider_attach_client(wra_ctx1, cli1, false) == IKB_OK);
    assert(ibr_shell_force_present(shell1) == IKB_OK);
    assert(ibr_shell_active_view_kind(shell1) == IBR_VIEW_MODAL);

    {
        std::lock_guard<std::mutex> lk(mock.mu);
        mock.pause_poll      = true;
        mock.ignore_cancel   = false;
        mock.poll_entered    = false;
        mock.release_poll    = false;
        mock.cancelled_seen  = false;
        mock.poll_step       = 2; /* would return 405 CONFIRMED if not cancelled! */
        mock.login_calls     = 0;
        mock.shelf_ids_calls = 0;
        mock.syncbook_calls  = 0;
    }

    assert(weread_provider_get()->on_action(wra_ctx1, WRA_ACT_LOGIN_START) == IKB_OK);
    {
        std::unique_lock<std::mutex> lk(mock.mu);
        mock.cv.wait(lk, [&]() { return mock.poll_entered; });
    }

    /* Spawn 400 ms safety release thread (mirrors Round-2 P0-1 spec) */
    std::atomic<bool> stop_rel{false};
    std::thread rel_thread([&]() {
        std::unique_lock<std::mutex> lk(mock.mu);
        mock.cv.wait_for(lk, std::chrono::milliseconds(400),
                         [&]() { return stop_rel.load(std::memory_order_acquire); });
        if (!stop_rel.load(std::memory_order_acquire)) {
            mock.release_poll = true;
            mock.cv.notify_all();
        }
    });

    /* Directly call ibr_shell_destroy WITHOUT calling ibr_shell_suspend or manual SetCancelled! */
    const auto t0 = std::chrono::steady_clock::now();
    ibr_shell_destroy(shell1);
    const auto destroy_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - t0)
                                .count();

    stop_rel.store(true, std::memory_order_release);
    mock.cv.notify_all();
    rel_thread.join();

    const uint32_t wake_at_destroy = h1.wake_count.load(std::memory_order_relaxed);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    assert(h1.wake_count.load(std::memory_order_relaxed) == wake_at_destroy);

    wr_client_destroy(cli1);
    h1.DestroyAndAssertClean();
    WaitTaskExitsSettled();

    assert(mock.cancelled_seen);
    assert(destroy_ms < 250); /* Unblocked immediately BEFORE 400 ms safety release! */
    assert(mock.login_calls == 0);
    assert(mock.shelf_ids_calls == 0);
    assert(mock.syncbook_calls == 0);
    assert(nvs.session_writes.load() == 0u);
    assert(!fs::exists(cache_dir / "88001/.vid"));
    assert(mock.cancelled == true); /* backend stayed cancelled until next runtime re-init */

    /* 2) Re-create runtime & re-login -> 1 poll chain + 2 shelf batches for 24 books! */
    Esp32PalHarness h2;
    h2.Init(684u, 1216u, 16u, IKB_PIX_I4, nullptr, /*manual_io=*/true);
    h2.net_online = true;

    wr_hal_t nvs_hal2 = nvs.MakeHal();
    wr_client_t *cli2 = wr_client_create(&nvs_hal2, nullptr);
    assert(cli2 != nullptr);
    assert(wr_client_set_cache_dir(cli2, cache_dir.c_str()) == WR_OK);
    assert(!wr_client_is_logged_in(cli2)); /* 0 NVS session persisted from cancelled poll! */

    ibr_shell_cfg_t sh_cfg2{};
    ibr_shell_cfg_default(&sh_cfg2);
    sh_cfg2.pal              = &h2.pal;
    sh_cfg2.books_dir        = books_dir.c_str();
    sh_cfg2.cache_dir        = cache_dir.c_str();
    sh_cfg2.enable_prerender = false;

    ibr_shell_t *shell2 = nullptr;
    assert(ibr_shell_create(&shell2, &sh_cfg2) == IKB_OK);
    void *wra_ctx2 = nullptr;
    assert(ibr_shell_add_provider(shell2, weread_provider_get(), &wra_ctx2) == IKB_OK);
    assert(mock.cancelled == false); /* wra_init reset backend cancellation! */
    assert(weread_provider_attach_client(wra_ctx2, cli2, false) == IKB_OK);
    assert(ibr_shell_force_present(shell2) == IKB_OK);
    assert(ibr_shell_active_view_kind(shell2) == IBR_VIEW_MODAL);

    {
        std::lock_guard<std::mutex> lk(mock.mu);
        mock.pause_poll      = false;
        mock.poll_step       = 0;
        mock.poll_calls      = 0;
        mock.login_calls     = 0;
        mock.shelf_ids_calls = 0;
        mock.syncbook_calls  = 0;
        mock.shelf_round     = 0;
        mock.batch2_fault    = P0MockHttp::Batch2Fault::None;
    }

    assert(weread_provider_get()->on_action(wra_ctx2, WRA_ACT_LOGIN_START) == IKB_OK);
    /* Step 1: QR_START */
    assert(ibr_pal_task_esp32_run_one_io(h2.task));
    assert(ibr_shell_poll_providers(shell2) == IKB_OK);
    /* Step 2: QR_POLL #1 (408) -> #2 (404) -> #3 (405 + /login) */
    assert(ibr_pal_task_esp32_run_one_io(h2.task));
    assert(ibr_shell_poll_providers(shell2) == IKB_OK);
    assert(ibr_pal_task_esp32_run_one_io(h2.task));
    assert(ibr_shell_poll_providers(shell2) == IKB_OK);
    assert(ibr_pal_task_esp32_run_one_io(h2.task));
    assert(ibr_shell_poll_providers(shell2) == IKB_OK);
    assert(mock.login_calls == 1);
    assert(nvs.session_writes.load() > 0u);
    assert(ibr_shell_active_view_kind(shell2) == IBR_VIEW_LIST);
    /* Step 3: SHELF_SYNC (strictly 2 batches for 24 books) */
    assert(ibr_pal_task_esp32_run_one_io(h2.task));
    assert(ibr_shell_poll_providers(shell2) == IKB_OK);
    /* Confirm 0 extra/duplicate poll chain jobs left in queue! */
    assert(!ibr_pal_task_esp32_run_one_io(h2.task));

    ibr_view_desc_t vd{};
    assert(weread_provider_get()->describe_view(wra_ctx2, &vd) == IKB_OK && vd.kind == IBR_VIEW_LIST);
    assert(vd.list.item_count == 24u);
    assert(mock.poll_calls == 3);
    assert(mock.login_calls == 1);
    assert(mock.shelf_ids_calls == 1);
    assert(mock.syncbook_calls == 2);

    ibr_shell_destroy(shell2);
    weread_provider_set_http_backend(nullptr);
    weread_provider_set_platform_hooks(nullptr);
    wr_client_destroy(cli2);
    h2.DestroyAndAssertClean();
    WaitTaskExitsSettled();
    assert(sd_hooks.admitted_calls.load() == sd_hooks.end_calls.load());
    assert(sd_hooks.nested_violations.load() == 0u);
    g_p0_http = nullptr;

    std::printf(
        "PASS  Test 5A (P0-1): direct destroy_ms=%lld(<400) cancel_login=0 cancel_shelf=0 "
        "cancel_nvs=0 relogin(polls=%d,login=%d,shelf_ids=%d,batches=%d,books=%u) open_handles=0\n",
        static_cast<long long>(destroy_ms), mock.poll_calls, mock.login_calls,
        mock.shelf_ids_calls, mock.syncbook_calls, static_cast<unsigned>(vd.list.item_count));
}

/* ---- Test 5B (P0-2): Shelf Batch ID-Set Completeness & Actual SD Snapshot Verification ---- */
bool VerifyExact24ShelfBooks(const ibr_provider_t *prov, void *pctx, int b2_start) {
    ibr_view_desc_t vd{};
    if (prov->describe_view(pctx, &vd) != IKB_OK || vd.kind != IBR_VIEW_LIST ||
        vd.list.item_count != 24u || vd.list.get_item == nullptr) {
        return false;
    }
    bool seen[32]{};
    for (uint32_t i = 0u; i < vd.list.item_count; ++i) {
        ibr_list_item_t it{};
        if (!vd.list.get_item(pctx, i, &it) || it.title == nullptr) {
            return false;
        }
        int matched = -1;
        for (int id = 1; id <= 20; ++id) {
            char exp[32]{};
            std::snprintf(exp, sizeof(exp), "在线书%02d", id);
            if (std::strcmp(it.title, exp) == 0) {
                matched = id;
                break;
            }
        }
        if (matched < 0) {
            for (int k = 0; k < 4; ++k) {
                const int id = b2_start + k;
                char exp[32]{};
                std::snprintf(exp, sizeof(exp), "在线书%02d", id);
                if (std::strcmp(it.title, exp) == 0) {
                    matched = id;
                    break;
                }
            }
        }
        if (matched < 0 || seen[matched]) {
            return false;
        }
        seen[matched] = true;
    }
    for (int id = 1; id <= 20; ++id) {
        if (!seen[id]) return false;
    }
    for (int k = 0; k < 4; ++k) {
        if (!seen[b2_start + k]) return false;
    }
    return true;
}

void AssertSdShelfMatchesExact24(wr_client_t *ic, int b2_start) {
    struct CollectCtx {
        std::vector<std::pair<std::string, std::string>> rows;
    } col;
    assert(wr_store_load_shelf(
               ic,
               [](const wr_book_t *b, void *raw) -> bool {
                   auto *c = static_cast<CollectCtx *>(raw);
                   c->rows.emplace_back(b->book_id, b->title);
                   return true;
               },
               &col) == WR_OK);
    assert(col.rows.size() == 24u);
    auto has_book = [&](int id) {
        char bid[16]{}, ttl[32]{};
        std::snprintf(bid, sizeof(bid), "B%02d", id);
        std::snprintf(ttl, sizeof(ttl), "在线书%02d", id);
        for (const auto &r : col.rows) {
            if (r.first == bid && r.second == ttl) {
                return true;
            }
        }
        return false;
    };
    for (int id = 1; id <= 20; ++id) {
        assert(has_book(id));
    }
    for (int k = 0; k < 4; ++k) {
        assert(has_book(b2_start + k));
    }
}

void Test5B_P02ShelfBatchCompletenessAndSdFiles(const fs::path &root) {
    const fs::path cache_dir = root / "test5b_p02_cache";
    fs::create_directories(cache_dir);

    P0MockHttp mock;
    mock.qr_png    = MakeTestGrayPng(48u, 48u, 4u);
    mock.qr_b64    = Base64Encode(mock.qr_png);
    mock.cover_png = MakeTestGrayPng(48u, 64u, 12u);
    g_p0_http      = &mock;

    TestSdPlatformHooks sd_hooks;
    const wra_platform_hooks_t phooks = sd_hooks.Hooks();

    /* Step 1: Login & persist initial 24 books (B01..B20 + B21..B24) */
    Esp32PalHarness h;
    h.Init(684u, 1216u, 16u, IKB_PIX_I4, nullptr, /*manual_io=*/true);
    h.net_online = true;
    weread_provider_set_http_backend(&kP0MockHttpBackend);
    weread_provider_set_platform_hooks(&phooks);

    ibr_shell_cfg_t sh_cfg{};
    ibr_shell_cfg_default(&sh_cfg);
    sh_cfg.pal              = &h.pal;
    sh_cfg.cache_dir        = cache_dir.c_str();
    sh_cfg.enable_prerender = false;

    ibr_shell_t *shell = nullptr;
    assert(ibr_shell_create(&shell, &sh_cfg) == IKB_OK);
    void *wra_ctx = nullptr;
    assert(ibr_shell_add_provider(shell, weread_provider_get(), &wra_ctx) == IKB_OK);
    assert(ibr_shell_force_present(shell) == IKB_OK);

    mock.poll_step   = 2;
    mock.shelf_round = 0;
    assert(weread_provider_get()->on_action(wra_ctx, WRA_ACT_LOGIN_START) == IKB_OK);
    DrainManualIoAndPoll(h.task, shell, 12);
    assert(VerifyExact24ShelfBooks(weread_provider_get(), wra_ctx, 21));

    wr_hal_t ihal{};
    wr_client_t *ic = OpenTestInspectorClient(cache_dir, "88001", &ihal);
    AssertSdShelfMatchesExact24(ic, 21);

    /* Step 2: Refresh returning 24 IDs (batch 2 = B25..B28) with 4 fault modes */
    mock.shelf_round = 1;
    const P0MockHttp::Batch2Fault faults[4] = {
        P0MockHttp::Batch2Fault::EmptyArray,
        P0MockHttp::Batch2Fault::MissingOne,
        P0MockHttp::Batch2Fault::DupSubMissing,
        P0MockHttp::Batch2Fault::WrongIds,
    };

    int fault_runs = 0;
    for (P0MockHttp::Batch2Fault fault : faults) {
        mock.batch2_fault = fault;
        assert(weread_provider_get()->on_action(wra_ctx, WRA_ACT_REFRESH) == IKB_OK);
        DrainManualIoAndPoll(h.task, shell, 8);

        ibr_view_desc_t vd{};
        assert(weread_provider_get()->describe_view(wra_ctx, &vd) == IKB_OK &&
               vd.kind == IBR_VIEW_LIST);
        assert(vd.list.status_text != nullptr &&
               std::strstr(vd.list.status_text, "刷新失败") != nullptr);
        assert(VerifyExact24ShelfBooks(weread_provider_get(), wra_ctx, 21));

        /* Check ACTUAL SD files: B25 meta.json MUST NOT exist, shelf.jsonl still has old 24! */
        wr_book_t probe_b{};
        assert(wr_store_load_book_meta(ic, "B25", &probe_b, nullptr) != WR_OK);
        AssertSdShelfMatchesExact24(ic, 21);

        /* Offline restart in separate runtime MUST retain exact old 24 books & titles */
        assert(ibr_shell_remove_provider(shell, weread_provider_get()) == IKB_OK);
        h.net_online = false;
        wra_ctx = nullptr;
        assert(ibr_shell_add_provider(shell, weread_provider_get(), &wra_ctx) == IKB_OK);
        assert(ibr_shell_force_present(shell) == IKB_OK);
        assert(VerifyExact24ShelfBooks(weread_provider_get(), wra_ctx, 21));
        h.net_online = true;
        fault_runs++;
    }

    /* Step 3: Restore complete batch 2 -> retry -> updated 24 books persist cleanly,
     * and B02 (HTTP 500 cover failure) remains selectable! */
    const int batches_before_retry = mock.syncbook_calls;
    mock.batch2_fault = P0MockHttp::Batch2Fault::None;
    assert(weread_provider_get()->on_action(wra_ctx, WRA_ACT_REFRESH) == IKB_OK);
    DrainManualIoAndPoll(h.task, shell, 8);
    assert(mock.syncbook_calls == batches_before_retry + 2);
    assert(VerifyExact24ShelfBooks(weread_provider_get(), wra_ctx, 25));
    AssertSdShelfMatchesExact24(ic, 25);
    wr_book_t b25_meta{};
    assert(wr_store_load_book_meta(ic, "B25", &b25_meta, nullptr) == WR_OK);
    assert(std::strcmp(b25_meta.title, "在线书25") == 0);

    /* Single cover failure (B02 -> fw_cover_fail.png 500) MUST NOT block book selection! */
    SelectListItemByTitle(shell, weread_provider_get(), wra_ctx, "在线书02");
    assert(ibr_shell_active_view_kind(shell) == IBR_VIEW_READER);
    SendKey(shell, IBR_KEY_BACK);
    DrainManualIoAndPoll(h.task, shell, 8);

    /* Offline full runtime restart verifies updated 24 books persisted on SD */
    ibr_shell_destroy(shell);
    weread_provider_set_http_backend(nullptr);
    h.DestroyAndAssertClean();

    Esp32PalHarness h_off;
    h_off.Init(684u, 1216u, 16u, IKB_PIX_I4, nullptr, /*manual_io=*/true);
    h_off.net_online = false;
    ibr_shell_cfg_t off_cfg{};
    ibr_shell_cfg_default(&off_cfg);
    off_cfg.pal              = &h_off.pal;
    off_cfg.cache_dir        = cache_dir.c_str();
    off_cfg.enable_prerender = false;
    ibr_shell_t *off_shell = nullptr;
    assert(ibr_shell_create(&off_shell, &off_cfg) == IKB_OK);
    void *off_ctx = nullptr;
    assert(ibr_shell_add_provider(off_shell, weread_provider_get(), &off_ctx) == IKB_OK);
    assert(ibr_shell_force_present(off_shell) == IKB_OK);
    assert(VerifyExact24ShelfBooks(weread_provider_get(), off_ctx, 25));

    ibr_shell_destroy(off_shell);
    weread_provider_set_platform_hooks(nullptr);
    wr_client_destroy(ic);
    h_off.DestroyAndAssertClean();
    assert(sd_hooks.admitted_calls.load() == sd_hooks.end_calls.load());
    assert(sd_hooks.nested_violations.load() == 0u);
    g_p0_http = nullptr;

    std::printf(
        "PASS  Test 5B (P0-2): rejected_fault_modes=%d(empty,missing1,dup_sub,wrong_id) "
        "syncbook_calls=%d sd_old24_preserved=true retry_new24_persisted=true "
        "cover_fail_selectable=true open_handles=0\n",
        fault_runs, mock.syncbook_calls);
}

/* ---- Test 5C (P1-1): Cross-Book Conflict Isolation ---- */
struct P11ConflictMockHttp {
    std::mutex mu;
    bool       cancelled = false;
    int32_t    a_uid = 101;
    int32_t    a_offset = 600;
    int64_t    a_updated = 1800000000LL;
    int        a_posts = 0;
    int32_t    b_uid = -1;
    int32_t    b_offset = 0;
    int64_t    b_updated = 1800000000LL;
    int        b_posts = 0;
};

P11ConflictMockHttp *g_p11_http = nullptr;

void *P11HttpCreate() { return g_p11_http; }
void P11HttpDestroy(void *) {}
void P11HttpSetCancelled(void *raw, bool cancelled) {
    auto *st = static_cast<P11ConflictMockHttp *>(raw);
    if (st != nullptr) {
        std::lock_guard<std::mutex> lk(st->mu);
        st->cancelled = cancelled;
    }
}

wr_err_t P11HttpRequest(void *raw, const wr_http_req_t *req, wr_http_on_header_cb,
                        wr_http_on_body_cb on_body, void *cb_ctx, wr_http_resp_t *resp) {
    auto *st = static_cast<P11ConflictMockHttp *>(raw);
    resp->status_code = 200;
    std::unique_lock<std::mutex> lk(st->mu);
    if (st->cancelled) {
        return WR_ERR_ABORTED;
    }
    if (std::strstr(req->url, "/book/getProgress") != nullptr) {
        const bool is_b = (std::strstr(req->url, "bookId=BOOK_B") != nullptr);
        const int32_t uid = is_b ? st->b_uid : st->a_uid;
        const int32_t off = is_b ? st->b_offset : st->a_offset;
        const int64_t upd = is_b ? st->b_updated : st->a_updated;
        lk.unlock();
        char body[320]{};
        if (uid < 0) {
            std::snprintf(body, sizeof(body), "{\"book\":null}");
        } else {
            std::snprintf(body, sizeof(body),
                          "{\"book\":{\"bookId\":\"%s\",\"chapterUid\":%d,\"chapterIdx\":1,"
                          "\"chapterOffset\":%d,\"progress\":20,\"updateTime\":%lld}}",
                          is_b ? "BOOK_B" : "BOOK_A", static_cast<int>(uid),
                          static_cast<int>(off), static_cast<long long>(upd));
        }
        (void)on_body(reinterpret_cast<const uint8_t *>(body), std::strlen(body), cb_ctx);
        return WR_OK;
    }
    if (std::strstr(req->url, "/feature") != nullptr) {
        lk.unlock();
        static constexpr char kBody[] = "{\"feature\":{\"guest_token\":\"tok_fw_p11\"}}";
        (void)on_body(reinterpret_cast<const uint8_t *>(kBody), sizeof(kBody) - 1u, cb_ctx);
        return WR_OK;
    }
    if (std::strstr(req->url, "/book/read") != nullptr) {
        const char *rb = (req->body != nullptr) ? reinterpret_cast<const char *>(req->body) : "";
        const bool is_b = (std::strstr(rb, "\"BOOK_B\"") != nullptr);
        int32_t uid = 101;
        int32_t off = 0;
        (void)ExtractJsonInt(rb, "chapterUid", &uid);
        (void)ExtractJsonInt(rb, "chapterOffset", &off);
        if (is_b) {
            st->b_uid     = uid;
            st->b_offset  = off;
            st->b_updated += 10LL;
            st->b_posts++;
        } else {
            st->a_uid     = uid;
            st->a_offset  = off;
            st->a_updated += 10LL;
            st->a_posts++;
        }
        lk.unlock();
        static constexpr char kBody[] = "{\"succ\":1}";
        (void)on_body(reinterpret_cast<const uint8_t *>(kBody), sizeof(kBody) - 1u, cb_ctx);
        return WR_OK;
    }
    lk.unlock();
    resp->status_code = 404;
    return WR_OK;
}

const wra_http_backend_t kP11HttpBackend = {
    P11HttpCreate,
    P11HttpRequest,
    P11HttpSetCancelled,
    P11HttpDestroy,
};

/* Construct Book A chapter 101 so page 1 starts at EXACT byte/UTF-16 offset 610 on 684x1216 @ 28px */
void BuildTuned600To610Chapter(wr_client_t *ic, const wr_book_t *book, const ibr_pal_t *pal) {
    rd_layout_cfg_t lcfg{};
    rd_layout_cfg_default(&lcfg);
    lcfg.viewport_w    = 684u;
    lcfg.viewport_h    = 1216u;
    lcfg.base_size_px  = 28u;
    /* Match ibr_core default preset (line_gap=15%, para_gap=42%, margins=24/20, bottom>=44) */
    lcfg.line_gap      = static_cast<int16_t>((28u * 15u + 50u) / 100u);
    lcfg.para_gap      = static_cast<int16_t>((28u * 42u + 50u) / 100u);
    lcfg.margin_left   = 24u;
    lcfg.margin_right  = 24u;
    lcfg.margin_top    = 20u;
    lcfg.margin_bottom = 44u;
    lcfg.cjk_latin_gap = 0;

    std::string probe;
    for (int i = 0; i < 120; ++i) {
        probe += "0123456789\n";
    }
    probe.pop_back();
    WritePlainIkcForChapter(ic, book, 101, probe);

    wr_ikb_stdio_chapter_t sch{};
    assert(wr_ikb_open_stdio_chapter(ic, book, 101, nullptr, &sch) == WR_OK);
    void *owner = nullptr;
    ikc_chapter_view_t view{};
    assert(ikc_load_meta_and_text(&sch.reader, &pal->large_alloc, &pal->large_alloc,
                                  &owner, &view) == IKB_OK);
    wr_ikb_close_stdio_chapter(&sch);

    rd_layout_t lay{};
    assert(rd_layout_build(&lay, &view, &pal->book_font, &lcfg, &pal->large_alloc) == IKB_OK);
    assert(lay.page_count >= 2u);
    const uint32_t lines_p0 = rd_layout_page_offset(&lay, 1u) / 11u;
    rd_layout_free(&lay);
    pal->large_alloc.free(pal->large_alloc.ctx, owner);
    assert(lines_p0 >= 2u);

    const uint32_t base_per_line = 610u / lines_p0;
    const uint32_t rem           = 610u % lines_p0;
    std::string tuned;
    for (uint32_t li = 0u; li < lines_p0; ++li) {
        const uint32_t want = base_per_line + ((li < rem) ? 1u : 0u);
        for (uint32_t c = 0u; c + 1u < want; ++c) {
            tuned.push_back(static_cast<char>('a' + (c % 26u)));
        }
        tuned.push_back('\n');
    }
    for (int li = 0; li < 120; ++li) {
        tuned += "0123456789abcdef\n";
    }
    tuned.pop_back();
    WritePlainIkcForChapter(ic, book, 101, tuned);

    assert(wr_ikb_open_stdio_chapter(ic, book, 101, nullptr, &sch) == WR_OK);
    owner = nullptr;
    assert(ikc_load_meta_and_text(&sch.reader, &pal->large_alloc, &pal->large_alloc,
                                  &owner, &view) == IKB_OK);
    wr_ikb_close_stdio_chapter(&sch);
    std::memset(&lay, 0, sizeof(lay));
    assert(rd_layout_build(&lay, &view, &pal->book_font, &lcfg, &pal->large_alloc) == IKB_OK);
    assert(lay.page_count >= 2u);
    const uint32_t page1_start = rd_layout_page_offset(&lay, 1u);
    rd_layout_free(&lay);
    pal->large_alloc.free(pal->large_alloc.ctx, owner);
    assert(page1_start == 610u);
}

void Test5C_P11CrossBookConflictIsolation(const fs::path &root) {
    const fs::path cache_dir = root / "test5c_p11_cache";
    fs::create_directories(cache_dir);

    wr_hal_t ihal{};
    wr_client_t *ic = OpenTestInspectorClient(cache_dir, "95", &ihal);
    char acc_dir[620]{};
    assert(wr_store_account_dir(ic, acc_dir, sizeof(acc_dir)) == WR_OK);
    fs::create_directories(acc_dir);
    const std::string vid_marker = "95\n";
    WriteBytesFile(fs::path(acc_dir) / ".vid", vid_marker.data(), vid_marker.size());

    wr_book_t books[2]{};
    std::strcpy(books[0].book_id, "BOOK_A");
    std::strcpy(books[0].title, "甲书冲突测试");
    std::strcpy(books[0].author, "作者甲");
    books[0].version      = 1;
    books[0].format       = WR_FORMAT_EPUB;
    books[0].chapter_size = 2;
    books[0].read_update_time = 1735600010LL;

    std::strcpy(books[1].book_id, "BOOK_B");
    std::strcpy(books[1].title, "乙书同UID隔离");
    std::strcpy(books[1].author, "作者乙");
    books[1].version      = 1;
    books[1].format       = WR_FORMAT_EPUB;
    books[1].chapter_size = 2;
    books[1].read_update_time = 1735600005LL;

    assert(wr_store_migrate_v2(ic) == WR_OK);
    assert(wr_store_save_book_meta(ic, &books[0]) == WR_OK);
    assert(wr_store_save_book_meta(ic, &books[1]) == WR_OK);
    assert(wr_store_save_shelf(ic, books, 2u) == WR_OK);

    wr_chapter_t cat[2]{};
    cat[0].chapter_uid = 101; cat[0].chapter_idx = 1; std::strcpy(cat[0].title, "第一章 UID101");
    cat[1].chapter_uid = 102; cat[1].chapter_idx = 2; std::strcpy(cat[1].title, "第二章 UID102");
    assert(wr_store_save_catalog(ic, &books[0], cat, 2u) == WR_OK);
    assert(wr_store_save_catalog(ic, &books[1], cat, 2u) == WR_OK);

    std::string book_b_text;
    for (int i = 0; i < 160; ++i) {
        book_b_text += "BookB_Bravo 同UID独立正文段落 " + std::to_string(i) +
                       "，验证甲书迟到冲突绝不关闭或打断乙书阅读。\n";
    }
    WritePlainIkcForChapter(ic, &books[1], 101, book_b_text);
    WritePlainIkcForChapter(ic, &books[1], 102, book_b_text);
    WritePlainIkcForChapter(ic, &books[0], 102, "甲书第二章占位正文。\n");

    TestSdPlatformHooks sd_hooks;
    const wra_platform_hooks_t phooks = sd_hooks.Hooks();

    Esp32PalHarness h;
    h.Init(684u, 1216u, 16u, IKB_PIX_I4, nullptr, /*manual_io=*/true);
    h.net_online = true;

    BuildTuned600To610Chapter(ic, &books[0], &h.pal);
    DeleteBookProgressFiles(ic, "BOOK_A", 1);
    DeleteBookProgressFiles(ic, "BOOK_B", 1);

    P11ConflictMockHttp mock;
    g_p11_http = &mock;
    weread_provider_set_http_backend(&kP11HttpBackend);
    weread_provider_set_platform_hooks(&phooks);

    ibr_shell_cfg_t sh_cfg{};
    ibr_shell_cfg_default(&sh_cfg);
    sh_cfg.pal                  = &h.pal;
    sh_cfg.cache_dir            = cache_dir.c_str();
    sh_cfg.default_font_size_px = 28u;
    sh_cfg.enable_prerender     = false;

    ibr_shell_t *shell = nullptr;
    assert(ibr_shell_create(&shell, &sh_cfg) == IKB_OK);
    void *wra_ctx = nullptr;
    assert(ibr_shell_add_provider(shell, weread_provider_get(), &wra_ctx) == IKB_OK);
    assert(ibr_shell_force_present(shell) == IKB_OK);

    /* Part A: Book A 600 -> 610, remote -> 650, exit & hold sync -> open Book B (same UID 101) */
    SelectListItemByTitle(shell, weread_provider_get(), wra_ctx, "甲书");
    DrainManualIoAndPoll(h.task, shell, 8); /* adopts verified cloud 600 */
    SendKey(shell, IBR_KEY_NEXT);           /* advances local Book A to exact 610 */

    mock.a_offset  = 650;
    mock.a_updated = 1800000100LL;

    /* Exit Book A -> queues PUSH_SYNC(BOOK_A) held in manual_io queue */
    SendKey(shell, IBR_KEY_BACK);

    /* Open Book B (same UID 101) & turn 1 page */
    SelectListItemByTitle(shell, weread_provider_get(), wra_ctx, "乙书");
    SendKey(shell, IBR_KEY_NEXT);

    const rd_session_t *sess = ibr_shell_reader_session(shell);
    assert(sess != nullptr && !sess->cur.missing && sess->cur.chapter_uid == 101u);
    assert(std::strstr(sess->cur.view.text, "BookB_Bravo") != nullptr);

    ibr_shell_stats_t sb_before{};
    ibr_shell_get_stats(shell, &sb_before);
    const uint64_t b_gen    = sb_before.active_doc_generation;
    const uint32_t b_page   = sess->cur_page;
    const uint32_t b_anchor = sess->anchor_offset;
    assert(b_gen > 0ull && b_page > 0u && b_anchor > 0u);

    wr_position_t b_wrp_before{};
    assert(wr_sync_load_position(ic, "BOOK_B", 1, &b_wrp_before) == WR_OK);
    assert(b_wrp_before.uid == 101 && b_wrp_before.offset == b_anchor);

    /* Release Book A's held sync + Book B's cloud fetch & poll UI! */
    DrainManualIoAndPoll(h.task, shell, 8);

    /* Assert Book B is 100% undisturbed! */
    assert(ibr_shell_active_view_kind(shell) == IBR_VIEW_READER);
    ibr_shell_stats_t sb_after{};
    ibr_shell_get_stats(shell, &sb_after);
    assert(sb_after.active_doc_generation == b_gen);
    sess = ibr_shell_reader_session(shell);
    assert(sess != nullptr && !sess->cur.missing && sess->cur.chapter_uid == 101u);
    assert(std::strstr(sess->cur.view.text, "BookB_Bravo") != nullptr);
    assert(sess->cur_page == b_page && sess->anchor_offset == b_anchor);

    wr_position_t b_wrp_after{};
    assert(wr_sync_load_position(ic, "BOOK_B", 1, &b_wrp_after) == WR_OK);
    assert(b_wrp_after.uid == b_wrp_before.uid && b_wrp_after.offset == b_wrp_before.offset);

    /* Assert Book A had 0 auto-POST and stays pending=true, blocked=true @ 610 */
    wr_sync_record_t rec_a{};
    assert(wr_sync_load_record(ic, "BOOK_A", 1, &rec_a) == WR_OK);
    assert(rec_a.pending && rec_a.blocked && rec_a.units == 610);
    assert(mock.a_posts == 0);

    /* Exit Book B -> return to shelf -> select Book A -> conflict modal promotes! */
    SendKey(shell, IBR_KEY_BACK);
    DrainManualIoAndPoll(h.task, shell, 8);
    SelectListItemByTitle(shell, weread_provider_get(), wra_ctx, "甲书");
    assert(ibr_shell_active_view_kind(shell) == IBR_VIEW_MODAL);

    /* Verify hardware vk_home -> IBR_KEY_BACK dismisses conflict modal cleanly without leaving app */
    const uint32_t present_before_back = h.present_count;
    SendKey(shell, IBR_KEY_BACK);
    assert(h.present_count > present_before_back);
    assert(ibr_shell_active_view_kind(shell) == IBR_VIEW_READER);
    sess = ibr_shell_reader_session(shell);
    rd_page_info_t pi_610{};
    assert(sess != nullptr && rd_session_get_page_info(sess, &pi_610) == IKB_OK);
    assert(610u >= pi_610.text_offset && 610u < pi_610.text_end_offset);
    assert(wr_sync_load_record(ic, "BOOK_A", 1, &rec_a) == WR_OK);
    assert(rec_a.pending && rec_a.blocked && mock.a_posts == 0);

    /* Trigger sync -> modal returns -> resolve USE_CLOUD (650) */
    assert(weread_provider_get()->on_action(wra_ctx, WRA_ACT_SYNC_CLOUD) == IKB_OK);
    DrainManualIoAndPoll(h.task, shell, 8);
    assert(mock.a_posts == 0 && ibr_shell_active_view_kind(shell) == IBR_VIEW_MODAL);

    assert(weread_provider_get()->on_action(wra_ctx, WRA_ACT_CONFLICT_USE_CLOUD) == IKB_OK);
    assert(ibr_shell_present_if_needed(shell) == IKB_OK);
    assert(ibr_shell_active_view_kind(shell) == IBR_VIEW_READER);
    sess = ibr_shell_reader_session(shell);
    rd_page_info_t pi_650{};
    assert(sess != nullptr && rd_session_get_page_info(sess, &pi_650) == IKB_OK);
    assert(650u >= pi_650.text_offset && 650u < pi_650.text_end_offset);
    assert(wr_sync_load_record(ic, "BOOK_A", 1, &rec_a) == WR_OK);
    assert(!rec_a.pending && !rec_a.blocked && rec_a.base.chapter_offset == 650);

    /* Part B: Repeat cross-book deferred flow & resolve KEEP_LOCAL (610) */
    SendKey(shell, IBR_KEY_BACK);
    DrainManualIoAndPoll(h.task, shell, 8);
    DeleteBookProgressFiles(ic, "BOOK_A", 1);
    mock.a_offset  = 600;
    mock.a_updated = 1800000000LL;
    mock.a_posts   = 0;

    SelectListItemByTitle(shell, weread_provider_get(), wra_ctx, "甲书");
    DrainManualIoAndPoll(h.task, shell, 8);
    SendKey(shell, IBR_KEY_NEXT); /* 600 -> 610 */
    mock.a_offset  = 650;
    mock.a_updated = 1800000200LL;
    SendKey(shell, IBR_KEY_BACK); /* hold PUSH_SYNC */

    SelectListItemByTitle(shell, weread_provider_get(), wra_ctx, "乙书");
    DrainManualIoAndPoll(h.task, shell, 8); /* Book A conflict deferred! */
    assert(ibr_shell_active_view_kind(shell) == IBR_VIEW_READER);
    assert(std::strstr(ibr_shell_reader_session(shell)->cur.view.text, "BookB_Bravo") != nullptr);

    SendKey(shell, IBR_KEY_BACK);
    DrainManualIoAndPoll(h.task, shell, 8);
    SelectListItemByTitle(shell, weread_provider_get(), wra_ctx, "甲书");
    assert(ibr_shell_active_view_kind(shell) == IBR_VIEW_MODAL);

    assert(weread_provider_get()->on_action(wra_ctx, WRA_ACT_CONFLICT_KEEP_LOCAL) == IKB_OK);
    assert(ibr_shell_present_if_needed(shell) == IKB_OK);
    DrainManualIoAndPoll(h.task, shell, 8);
    assert(mock.a_posts == 1 && mock.a_offset == 610);
    assert(wr_sync_load_record(ic, "BOOK_A", 1, &rec_a) == WR_OK);
    assert(!rec_a.pending && !rec_a.blocked && rec_a.base.chapter_offset == 610);

    /* Confirm Book B disk position STILL unchanged across both resolutions */
    assert(wr_sync_load_position(ic, "BOOK_B", 1, &b_wrp_after) == WR_OK);
    assert(b_wrp_after.uid == b_wrp_before.uid && b_wrp_after.offset == b_wrp_before.offset);

    ibr_shell_destroy(shell);
    weread_provider_set_http_backend(nullptr);
    weread_provider_set_platform_hooks(nullptr);
    wr_client_destroy(ic);
    h.DestroyAndAssertClean();
    assert(sd_hooks.admitted_calls.load() == sd_hooks.end_calls.load());
    assert(sd_hooks.nested_violations.load() == 0u);
    g_p11_http = nullptr;

    std::printf(
        "PASS  Test 5C (P1-1): BookB_undisturbed(gen=%llu,page=%u,anchor=%u) "
        "BookA_deferred(auto_post=0,pending=1,blocked=1) use_cloud_650=[%u,%u) "
        "keep_local_610(posts=%d,server_off=%d) open_handles=0\n",
        static_cast<unsigned long long>(b_gen), static_cast<unsigned>(b_page),
        static_cast<unsigned>(b_anchor), static_cast<unsigned>(pi_650.text_offset),
        static_cast<unsigned>(pi_650.text_end_offset), mock.a_posts, static_cast<int>(mock.a_offset));
}

/* ---- Test 5D (P1-2): WRQ2 Chinese 600->1187 Reopen Across S31 (684x1216 I4) & S3 (480x800 I1) ---- */
struct P12CloudMockHttp {
    std::mutex mu;
    bool       cancelled = false;
    int32_t    chapter_uid = 102;
    int32_t    chapter_idx = 2;
    int32_t    chapter_offset = 600;
    int64_t    updated = 1800005000LL;
    int        get_calls = 0;
    int        post_calls = 0;
};

P12CloudMockHttp *g_p12_http = nullptr;

void *P12HttpCreate() { return g_p12_http; }
void P12HttpDestroy(void *) {}
void P12HttpSetCancelled(void *raw, bool cancelled) {
    auto *st = static_cast<P12CloudMockHttp *>(raw);
    if (st != nullptr) {
        std::lock_guard<std::mutex> lk(st->mu);
        st->cancelled = cancelled;
    }
}

wr_err_t P12HttpRequest(void *raw, const wr_http_req_t *req, wr_http_on_header_cb,
                        wr_http_on_body_cb on_body, void *cb_ctx, wr_http_resp_t *resp) {
    auto *st = static_cast<P12CloudMockHttp *>(raw);
    resp->status_code = 200;
    std::unique_lock<std::mutex> lk(st->mu);
    if (st->cancelled) {
        return WR_ERR_ABORTED;
    }
    if (std::strstr(req->url, "/book/getProgress") != nullptr) {
        st->get_calls++;
        const int32_t uid = st->chapter_uid;
        const int32_t idx = st->chapter_idx;
        const int32_t off = st->chapter_offset;
        const int64_t upd = st->updated;
        lk.unlock();
        char body[320]{};
        std::snprintf(body, sizeof(body),
                      "{\"book\":{\"bookId\":\"BOOK_ZH\",\"chapterUid\":%d,\"chapterIdx\":%d,"
                      "\"chapterOffset\":%d,\"progress\":45,\"updateTime\":%lld}}",
                      static_cast<int>(uid), static_cast<int>(idx),
                      static_cast<int>(off), static_cast<long long>(upd));
        (void)on_body(reinterpret_cast<const uint8_t *>(body), std::strlen(body), cb_ctx);
        return WR_OK;
    }
    if (std::strstr(req->url, "/feature") != nullptr) {
        lk.unlock();
        static constexpr char kBody[] = "{\"feature\":{\"guest_token\":\"tok_fw_p12\"}}";
        (void)on_body(reinterpret_cast<const uint8_t *>(kBody), sizeof(kBody) - 1u, cb_ctx);
        return WR_OK;
    }
    if (std::strstr(req->url, "/book/read") != nullptr) {
        const char *rb = (req->body != nullptr) ? reinterpret_cast<const char *>(req->body) : "";
        int32_t uid = 102;
        int32_t off = 0;
        (void)ExtractJsonInt(rb, "chapterUid", &uid);
        (void)ExtractJsonInt(rb, "chapterOffset", &off);
        st->chapter_uid    = uid;
        st->chapter_offset = off;
        st->post_calls++;
        lk.unlock();
        static constexpr char kBody[] = "{\"succ\":1}";
        (void)on_body(reinterpret_cast<const uint8_t *>(kBody), sizeof(kBody) - 1u, cb_ctx);
        return WR_OK;
    }
    lk.unlock();
    resp->status_code = 404;
    return WR_OK;
}

const wra_http_backend_t kP12HttpBackend = {
    P12HttpCreate,
    P12HttpRequest,
    P12HttpSetCancelled,
    P12HttpDestroy,
};

void SeedChinese1187Fixture(const fs::path &cache_dir, const char *vid, wr_book_t *out_book) {
    fs::create_directories(cache_dir);
    wr_hal_t ihal{};
    wr_client_t *sc = OpenTestInspectorClient(cache_dir, vid, &ihal);

    char acc_dir[620]{};
    assert(wr_store_account_dir(sc, acc_dir, sizeof(acc_dir)) == WR_OK);
    fs::create_directories(acc_dir);
    const std::string vid_marker = std::string(vid) + "\n";
    WriteBytesFile(fs::path(acc_dir) / ".vid", vid_marker.data(), vid_marker.size());

    wr_book_t bk{};
    std::strcpy(bk.book_id, "BOOK_ZH");
    std::strcpy(bk.title, "中文对照样本书");
    std::strcpy(bk.author, "墨水屏实验室");
    bk.version      = 1;
    bk.format       = WR_FORMAT_EPUB;
    bk.chapter_size = 3;
    assert(wr_store_migrate_v2(sc) == WR_OK);
    assert(wr_store_save_book_meta(sc, &bk) == WR_OK);
    assert(wr_store_save_shelf(sc, &bk, 1u) == WR_OK);

    wr_chapter_t chs[3]{};
    chs[0].chapter_uid = 101; chs[0].chapter_idx = 1; std::strcpy(chs[0].title, "第一章");
    chs[1].chapter_uid = 102; chs[1].chapter_idx = 2; std::strcpy(chs[1].title, "第二章 中文样本");
    chs[2].chapter_uid = 103; chs[2].chapter_idx = 3; std::strcpy(chs[2].title, "第三章");
    assert(wr_store_save_catalog(sc, &bk, chs, 3u) == WR_OK);

    std::string body_side;
    for (int i = 0; i < 80; ++i) {
        body_side += "辅助章节正文段落用于占位与翻页验证。\n";
    }
    WritePlainIkcForChapter(sc, &bk, 101, body_side);
    WritePlainIkcForChapter(sc, &bk, 103, body_side);
    wr_client_destroy(sc);

    /* Save real .wrz for chapter 102 whose unpacked plain text maps UTF-16 600 -> UTF-8 1187 */
    SaveRawWrzChapter(cache_dir, vid, &bk, &chs[1], BuildChinese1187Xhtml());
    *out_book = bk;
}

void RunP12OnScreenProfile(const fs::path &root, const char *label,
                           uint16_t w, uint16_t h_px, uint8_t gray_levels,
                           ikb_pixel_fmt_t fmt, uint16_t font_px) {
    const fs::path cache_dir = root / (std::string("test5d_p12_") + label);
    wr_book_t bk{};
    SeedChinese1187Fixture(cache_dir, "96", &bk);

    wr_hal_t ihal{};
    wr_client_t *ic = OpenTestInspectorClient(cache_dir, "96", &ihal);

    char ikc102[620]{};
    char wrz102[620]{};
    assert(wr_ikc_chapter_path(ic, &bk, 102, ikc102, sizeof(ikc102)) == WR_OK);
    assert(wr_raw_chapter_path(ic, &bk, 102, wrz102, sizeof(wrz102)) == WR_OK);
    assert(fs::exists(wrz102) && !fs::exists(ikc102));

    /* Pre-check: unpack once to verify exact UTF-16 600 -> UTF-8 1187 and capture direct cache hit! */
    assert(wr_raw_chapter_unpack_to_ikc(ic, &bk, 102) == WR_OK);
    uint32_t u8_check = 0u;
    assert(wr_ikb_chapter_utf16_to_utf8(ic, &bk, 102, 600, &u8_check) == WR_OK);
    assert(u8_check == 1187u);

    P12CloudMockHttp mock;
    g_p12_http = &mock;
    TestSdPlatformHooks sd_hooks;
    const wra_platform_hooks_t phooks = sd_hooks.Hooks();

    /* Direct cache hit control */
    rd_page_info_t direct_pinfo{};
    {
        Esp32PalHarness hc;
        hc.Init(w, h_px, gray_levels, fmt, nullptr, /*manual_io=*/true);
        hc.net_online = true;
        weread_provider_set_http_backend(&kP12HttpBackend);
        weread_provider_set_platform_hooks(&phooks);

        ibr_shell_cfg_t cfg{};
        ibr_shell_cfg_default(&cfg);
        cfg.pal                  = &hc.pal;
        cfg.cache_dir            = cache_dir.c_str();
        cfg.default_font_size_px = font_px;
        cfg.enable_prerender     = false;

        ibr_shell_t *sh = nullptr;
        assert(ibr_shell_create(&sh, &cfg) == IKB_OK);
        void *wctx = nullptr;
        assert(ibr_shell_add_provider(sh, weread_provider_get(), &wctx) == IKB_OK);
        assert(ibr_shell_force_present(sh) == IKB_OK);

        SelectListItemByTitle(sh, weread_provider_get(), wctx, "中文对照");
        DrainManualIoAndPoll(hc.task, sh, 8);
        const rd_session_t *sess = ibr_shell_reader_session(sh);
        assert(sess != nullptr && !sess->cur.missing && sess->cur.chapter_uid == 102u);
        assert(rd_session_get_page_info(sess, &direct_pinfo) == IKB_OK);
        assert(direct_pinfo.page_index > 0u);
        assert(1187u >= direct_pinfo.text_offset && 1187u < direct_pinfo.text_end_offset);

        ibr_shell_destroy(sh);
        weread_provider_set_http_backend(nullptr);
        weread_provider_set_platform_hooks(nullptr);
        hc.DestroyAndAssertClean();
    }

    /* Test BOTH offline (mode 0) and online (mode 1) reopen after destroy-before-poll! */
    rd_page_info_t off_pinfo{};
    rd_page_info_t on_pinfo{};
    uint32_t queued_u8_after_turn = 0u;
    int32_t queued_u16_after_turn = 0;

    for (int mode = 0; mode < 2; ++mode) {
        const bool reopen_online = (mode == 1);
        assert(fs::remove(ikc102));
        assert(fs::exists(wrz102) && !fs::exists(ikc102));
        DeleteBookProgressFiles(ic, "BOOK_ZH", 1);
        mock.chapter_uid    = 102;
        mock.chapter_offset = 600;
        mock.post_calls     = 0;

        /* Session 1: Open online -> FETCH_CLOUD writes WRQ2 -> MATERIALIZE lands 102.ikc ->
         * DESTROY RUNTIME BEFORE UI POLLS! */
        {
            Esp32PalHarness h1;
            h1.Init(w, h_px, gray_levels, fmt, nullptr, /*manual_io=*/true);
            h1.net_online = true;
            weread_provider_set_http_backend(&kP12HttpBackend);
            weread_provider_set_platform_hooks(&phooks);

            ibr_shell_cfg_t cfg{};
            ibr_shell_cfg_default(&cfg);
            cfg.pal                  = &h1.pal;
            cfg.cache_dir            = cache_dir.c_str();
            cfg.default_font_size_px = font_px;
            cfg.enable_prerender     = false;

            ibr_shell_t *sh = nullptr;
            assert(ibr_shell_create(&sh, &cfg) == IKB_OK);
            void *wctx = nullptr;
            assert(ibr_shell_add_provider(sh, weread_provider_get(), &wctx) == IKB_OK);
            assert(ibr_shell_force_present(sh) == IKB_OK);

            SelectListItemByTitle(sh, weread_provider_get(), wctx, "中文对照");
            /* Step 1: FETCH_CLOUD completes -> WRQ2 persisted, placeholder 102 opened */
            assert(ibr_pal_task_esp32_run_one_io(h1.task));
            assert(ibr_shell_poll_providers(sh) == IKB_OK);
            assert(ibr_shell_reader_session(sh)->cur.missing &&
                   ibr_shell_reader_session(sh)->cur.chapter_uid == 102u);

            wr_sync_record_t wrq_pre{};
            assert(wr_sync_load_record(ic, "BOOK_ZH", 1, &wrq_pre) == WR_OK);
            assert(wr_sync_record_has_pending_cloud_target(&wrq_pre));
            assert(wrq_pre.local_unresolved && wrq_pre.base.chapter_offset == 600);
            wr_position_t wrp_none{};
            assert(wr_sync_load_position(ic, "BOOK_ZH", 1, &wrp_none) != WR_OK);

            /* Step 2: Materialize 102.ikc on disk, DO NOT poll UI! Destroy runtime immediately! */
            assert(ibr_pal_task_esp32_run_one_io(h1.task));
            assert(fs::exists(ikc102));

            ibr_shell_destroy(sh);
            weread_provider_set_http_backend(nullptr);
            weread_provider_set_platform_hooks(nullptr);
            h1.DestroyAndAssertClean();
        }

        /* Session 2: Reopen (mode 0 = OFFLINE, mode 1 = ONLINE) */
        {
            Esp32PalHarness h2;
            h2.Init(w, h_px, gray_levels, fmt, nullptr, /*manual_io=*/true);
            h2.net_online = reopen_online;
            weread_provider_set_http_backend(reopen_online ? &kP12HttpBackend : nullptr);
            weread_provider_set_platform_hooks(&phooks);

            ibr_shell_cfg_t cfg{};
            ibr_shell_cfg_default(&cfg);
            cfg.pal                  = &h2.pal;
            cfg.cache_dir            = cache_dir.c_str();
            cfg.default_font_size_px = font_px;
            cfg.enable_prerender     = false;

            ibr_shell_t *sh = nullptr;
            assert(ibr_shell_create(&sh, &cfg) == IKB_OK);
            void *wctx = nullptr;
            assert(ibr_shell_add_provider(sh, weread_provider_get(), &wctx) == IKB_OK);
            assert(ibr_shell_force_present(sh) == IKB_OK);

            SelectListItemByTitle(sh, weread_provider_get(), wctx, "中文对照");
            DrainManualIoAndPoll(h2.task, sh, 8);

            const rd_session_t *sess = ibr_shell_reader_session(sh);
            assert(sess != nullptr && !sess->cur.missing && sess->cur.chapter_uid == 102u);
            rd_page_info_t pinfo{};
            assert(rd_session_get_page_info(sess, &pinfo) == IKB_OK);
            assert(1187u >= pinfo.text_offset && 1187u < pinfo.text_end_offset);
            assert(pinfo.page_index == direct_pinfo.page_index);
            assert(pinfo.text_offset == direct_pinfo.text_offset &&
                   pinfo.text_end_offset == direct_pinfo.text_end_offset);

            if (!reopen_online) {
                off_pinfo = pinfo;
            } else {
                on_pinfo = pinfo;
            }

            /* Cloud baseline stays 600 (known=true, pending=false, blocked=false), local=1187 */
            wr_position_t wrp_post{};
            wr_sync_record_t wrq_post{};
            assert(wr_sync_load_position(ic, "BOOK_ZH", 1, &wrp_post) == WR_OK);
            assert(wrp_post.uid == 102 && wrp_post.offset == 1187u);
            assert(wr_sync_load_record(ic, "BOOK_ZH", 1, &wrq_post) == WR_OK);
            assert(wrq_post.known && !wrq_post.pending && !wrq_post.blocked);
            assert(!wrq_post.local_unresolved && !wrq_post.cloud_target_pending);
            assert(wrq_post.base.chapter_offset == 600 && wrq_post.local.offset == 1187u);

            /* First page turn queues normally with base=600! */
            SendKey(sh, IBR_KEY_NEXT);
            assert(wr_sync_load_record(ic, "BOOK_ZH", 1, &wrq_post) == WR_OK);
            assert(wrq_post.pending && !wrq_post.blocked && wrq_post.known);
            assert(wrq_post.base.chapter_offset == 600 && wrq_post.units > 600 &&
                   wrq_post.local.offset > 1187u);
            queued_u8_after_turn  = wrq_post.local.offset;
            queued_u16_after_turn = wrq_post.units;

            if (reopen_online) {
                assert(weread_provider_get()->on_action(wctx, WRA_ACT_SYNC_CLOUD) == IKB_OK);
                DrainManualIoAndPoll(h2.task, sh, 8);
                assert(mock.post_calls == 1 && mock.chapter_offset > 600);
            }

            ibr_shell_destroy(sh);
            weread_provider_set_http_backend(nullptr);
            weread_provider_set_platform_hooks(nullptr);
            h2.DestroyAndAssertClean();
        }
    }

    wr_client_destroy(ic);
    assert(sd_hooks.admitted_calls.load() == sd_hooks.end_calls.load());
    assert(sd_hooks.nested_violations.load() == 0u);
    g_p12_http = nullptr;

    std::printf(
        "PASS  Test 5D (P1-2 %s %ux%u): u16(600)->u8(1187) direct=p%u[%u,%u) "
        "offline=p%u[%u,%u) online=p%u[%u,%u) base=600 first_turn(u8=%u,u16=%d) open_handles=0\n",
        label, static_cast<unsigned>(w), static_cast<unsigned>(h_px),
        static_cast<unsigned>(direct_pinfo.page_index), static_cast<unsigned>(direct_pinfo.text_offset),
        static_cast<unsigned>(direct_pinfo.text_end_offset),
        static_cast<unsigned>(off_pinfo.page_index), static_cast<unsigned>(off_pinfo.text_offset),
        static_cast<unsigned>(off_pinfo.text_end_offset),
        static_cast<unsigned>(on_pinfo.page_index), static_cast<unsigned>(on_pinfo.text_offset),
        static_cast<unsigned>(on_pinfo.text_end_offset),
        static_cast<unsigned>(queued_u8_after_turn), static_cast<int>(queued_u16_after_turn));
}

void Test5D_P12Wrq2Chinese1187DualScreenReopen(const fs::path &root) {
    /* Use 36px/30px so UTF-8 offset 1187 lands past page 0 under ibreader's tightened presets */
    RunP12OnScreenProfile(root, "S31_I4", 684u, 1216u, 16u, IKB_PIX_I4, 36u);
    RunP12OnScreenProfile(root, "S3_I1", 480u, 800u, 2u, IKB_PIX_I1, 30u);
}

/* ---- Test 5E (P1-3): Standby Wake + Single Storage Denial on UTF-16->UTF-8 Conversion + Retry + 3 Cycles ---- */
void Test5E_P13StandbyConversionDenialRetryAndCycles(const fs::path &root) {
    const fs::path cache_dir = root / "test5e_p13_cache";
    wr_book_t bk{};
    SeedChinese1187Fixture(cache_dir, "97", &bk);

    wr_hal_t ihal{};
    wr_client_t *ic = OpenTestInspectorClient(cache_dir, "97", &ihal);

    char ikc102[620]{};
    assert(wr_ikc_chapter_path(ic, &bk, 102, ikc102, sizeof(ikc102)) == WR_OK);
    assert(!fs::exists(ikc102));

    P12CloudMockHttp mock;
    mock.chapter_uid    = 102;
    mock.chapter_idx    = 2;
    mock.chapter_offset = 600;
    g_p12_http          = &mock;

    TestSdPlatformHooks sd_hooks;
    const wra_platform_hooks_t phooks = sd_hooks.Hooks();

    Esp32PalHarness h;
    h.Init(684u, 1216u, 16u, IKB_PIX_I4, nullptr, /*manual_io=*/true);
    h.net_online = true;

    weread_provider_set_http_backend(&kP12HttpBackend);
    weread_provider_set_platform_hooks(&phooks);

    ibr_shell_cfg_t sh_cfg{};
    ibr_shell_cfg_default(&sh_cfg);
    sh_cfg.pal                  = &h.pal;
    sh_cfg.cache_dir            = cache_dir.c_str();
    sh_cfg.default_font_size_px = 36u;
    sh_cfg.enable_prerender     = false;

    ibr_shell_t *shell = nullptr;
    assert(ibr_shell_create(&shell, &sh_cfg) == IKB_OK);
    void *wra_ctx = nullptr;
    assert(ibr_shell_add_provider(shell, weread_provider_get(), &wra_ctx) == IKB_OK);
    assert(ibr_shell_force_present(shell) == IKB_OK);

    /* 1) Open BOOK_ZH -> FETCH_CLOUD returns (102, 600) -> opens placeholder 102 */
    SelectListItemByTitle(shell, weread_provider_get(), wra_ctx, "中文对照");
    assert(ibr_pal_task_esp32_run_one_io(h.task)); /* FETCH_CLOUD */
    assert(ibr_shell_poll_providers(shell) == IKB_OK);
    const rd_session_t *sess = ibr_shell_reader_session(shell);
    assert(sess != nullptr && sess->cur.missing && sess->cur.chapter_uid == 102u);

    /* 2) Materialize 102.ikc on disk BEFORE UI polls (Test 4D standby window) */
    assert(ibr_pal_task_esp32_run_one_io(h.task)); /* MATERIALIZE */
    assert(fs::exists(ikc102));
    assert(sess->cur.missing);

    wra_provider_stats_t pst_before_sleep{};
    weread_provider_get_stats(wra_ctx, &pst_before_sleep);

    /* 3) Suspend -> Quiesce -> 0 open handles -> Unmount SD -> fail-closed mount (0 SD reads!) */
    ibr_shell_suspend(shell);
    SdAccessQuiesce();
    assert(ibr_pal_fs_esp32_open_handle_count(h.fs) == 0u);
    assert(SdAccessIsIdle());
    SimulatedSdUnmount();

    const uint32_t sd_before_unmounted = sd_hooks.begin_calls.load();
    assert(ibr_shell_resume(shell) == IKB_ERR_IO);
    const uint32_t sd_during_unmounted = sd_hooks.begin_calls.load() - sd_before_unmounted;
    assert(sd_during_unmounted == 0u);
    assert(ibr_pal_fs_esp32_open_handle_count(h.fs) == 0u);

    /* 4) Remount SD; let call #1 (wr_ikb_resolve_chapter readiness check) succeed,
     *    and deny ONLY call #2 (wr_ikb_chapter_utf16_to_utf8 conversion)! */
    SimulatedSdRemount();
    sd_hooks.ArmSingleDenial(2u);
    assert(ibr_shell_resume(shell) == IKB_OK);
    assert(sd_hooks.denied_calls.load() == 1u);

    /* Placeholder MUST remain intact (NO offset-0 fallback, NO duplicate download, NO reload loop!) */
    sess = ibr_shell_reader_session(shell);
    assert(sess != nullptr && sess->cur.missing && sess->cur.chapter_uid == 102u);
    assert(!ibr_pal_task_esp32_run_one_io(h.task));
    wra_provider_stats_t pst_after_deny{};
    weread_provider_get_stats(wra_ctx, &pst_after_deny);
    assert(pst_after_deny.jobs_submitted == pst_before_sleep.jobs_submitted);
    ibr_shell_stats_t sh_after_deny{};
    ibr_shell_get_stats(shell, &sh_after_deny);
    assert(sh_after_deny.chapter_reloads_ok == 0u);

    /* 5) Restore storage & trigger ONE WRA_ACT_RETRY_RELOAD -> lands on page containing byte 1187! */
    sd_hooks.ClearDenial();
    assert(weread_provider_get()->on_action(wra_ctx, WRA_ACT_RETRY_RELOAD) == IKB_OK);
    assert(ibr_shell_present_if_needed(shell) == IKB_OK);
    assert(!ibr_pal_task_esp32_run_one_io(h.task));

    sess = ibr_shell_reader_session(shell);
    assert(sess != nullptr && !sess->cur.missing && sess->cur.chapter_uid == 102u);
    rd_page_info_t pi_retry{};
    assert(rd_session_get_page_info(sess, &pi_retry) == IKB_OK);
    assert(pi_retry.page_index > 0u);
    assert(1187u >= pi_retry.text_offset && 1187u < pi_retry.text_end_offset);

    wra_provider_stats_t pst_after_retry{};
    weread_provider_get_stats(wra_ctx, &pst_after_retry);
    assert(pst_after_retry.jobs_submitted == pst_before_sleep.jobs_submitted); /* 0 dup downloads */
    ibr_shell_stats_t sh_after_retry{};
    ibr_shell_get_stats(shell, &sh_after_retry);
    assert(sh_after_retry.chapter_reloads_ok == 1u); /* single reload, 0 loops */

    wr_position_t disk_pos{};
    wr_sync_record_t disk_wrq{};
    assert(wr_sync_load_position(ic, "BOOK_ZH", 1, &disk_pos) == WR_OK);
    assert(disk_pos.uid == 102 && disk_pos.offset == 1187u);
    assert(wr_sync_load_record(ic, "BOOK_ZH", 1, &disk_wrq) == WR_OK);
    assert(disk_wrq.known && !disk_wrq.pending && !disk_wrq.blocked &&
           disk_wrq.base.chapter_offset == 600 && disk_wrq.local.offset == 1187u);

    /* 6) Close & reopen book -> STILL lands on byte 1187! */
    SendKey(shell, IBR_KEY_BACK);
    DrainManualIoAndPoll(h.task, shell, 8);
    SelectListItemByTitle(shell, weread_provider_get(), wra_ctx, "中文对照");
    DrainManualIoAndPoll(h.task, shell, 8);
    sess = ibr_shell_reader_session(shell);
    assert(sess != nullptr && !sess->cur.missing && sess->cur.chapter_uid == 102u);
    rd_page_info_t pi_reopen{};
    assert(rd_session_get_page_info(sess, &pi_reopen) == IKB_OK);
    assert(1187u >= pi_reopen.text_offset && 1187u < pi_reopen.text_end_offset);

    /* 7) 3 standby / fail-mount / reattach cycles -> 0 SD reads unmounted, 0 handle/task growth! */
    const size_t base_open = ibr_pal_fs_esp32_open_handle_count(h.fs);
    const size_t base_reg  = ibr_pal_fs_esp32_registered_handle_count(h.fs);
    ibr_pal_mem_esp32_stats_t base_mem{};
    ibr_pal_mem_esp32_get_stats(h.mem, &base_mem);
    const uint32_t base_io_tasks  = g_task_audit.io_creates.load();
    const uint32_t base_pre_tasks = g_task_audit.pre_creates.load();

    uint32_t cycle_unmounted_reads = 0u;
    for (int cyc = 0; cyc < 3; ++cyc) {
        ibr_shell_suspend(shell);
        SdAccessQuiesce();
        assert(ibr_pal_fs_esp32_open_handle_count(h.fs) == 0u && SdAccessIsIdle());
        SimulatedSdUnmount();
        const uint32_t sb = sd_hooks.begin_calls.load();
        assert(ibr_shell_resume(shell) == IKB_ERR_IO);
        cycle_unmounted_reads += (sd_hooks.begin_calls.load() - sb);
        SimulatedSdRemount();
        assert(ibr_shell_resume(shell) == IKB_OK);
        assert(ibr_shell_poll_providers(shell) == IKB_OK);
    }

    ibr_pal_mem_esp32_stats_t end_mem{};
    ibr_pal_mem_esp32_get_stats(h.mem, &end_mem);
    assert(cycle_unmounted_reads == 0u);
    assert(ibr_pal_fs_esp32_open_handle_count(h.fs) == base_open);
    assert(ibr_pal_fs_esp32_registered_handle_count(h.fs) == base_reg);
    assert(end_mem.fast_live_bytes <= base_mem.fast_live_bytes);
    assert(end_mem.large_live_bytes <= base_mem.large_live_bytes);
    assert(g_task_audit.io_creates.load() == base_io_tasks);
    assert(g_task_audit.pre_creates.load() == base_pre_tasks);

    ibr_shell_destroy(shell);
    weread_provider_set_http_backend(nullptr);
    weread_provider_set_platform_hooks(nullptr);
    wr_client_destroy(ic);
    h.DestroyAndAssertClean();
    assert(sd_hooks.admitted_calls.load() == sd_hooks.end_calls.load());
    assert(sd_hooks.nested_violations.load() == 0u);
    g_p12_http = nullptr;

    std::printf(
        "PASS  Test 5E (P1-3): unmounted_sd_reads=%u denied_conv=%u single_retry=p%u[%u,%u) "
        "reopen=p%u[%u,%u) dup_downloads=0 reloads=%u 3cycles_growth(handles=0,tasks=0)\n",
        static_cast<unsigned>(sd_during_unmounted + cycle_unmounted_reads),
        static_cast<unsigned>(sd_hooks.denied_calls.load()),
        static_cast<unsigned>(pi_retry.page_index), static_cast<unsigned>(pi_retry.text_offset),
        static_cast<unsigned>(pi_retry.text_end_offset),
        static_cast<unsigned>(pi_reopen.page_index), static_cast<unsigned>(pi_reopen.text_offset),
        static_cast<unsigned>(pi_reopen.text_end_offset),
        static_cast<unsigned>(sh_after_retry.chapter_reloads_ok));
}

/* ---- Test 5F (P2-1): Corrupt book.ikb Isolation + Atomic Replace + 1,000-Chapter Scan ---- */
void Test5F_P21CorruptBookIkbIsolationAnd1000ChapterScan(const fs::path &root) {
    const fs::path cache_dir = root / "test5f_p21_cache";
    fs::create_directories(cache_dir);

    wr_hal_t ihal{};
    wr_client_t *ic = OpenTestInspectorClient(cache_dir, "98", &ihal);

    char acc_dir[620]{};
    assert(wr_store_account_dir(ic, acc_dir, sizeof(acc_dir)) == WR_OK);
    fs::create_directories(acc_dir);
    const std::string vid_marker = "98\n";
    WriteBytesFile(fs::path(acc_dir) / ".vid", vid_marker.data(), vid_marker.size());

    /* Book 0: 7-chapter mixed sample */
    wr_book_t books[2]{};
    std::strcpy(books[0].book_id, "BOOK_P21");
    std::strcpy(books[0].title, "P2-1七章混合隔离书");
    std::strcpy(books[0].author, "墨水屏实验室");
    books[0].version          = 1;
    books[0].format           = WR_FORMAT_EPUB;
    books[0].chapter_size     = 7;
    books[0].read_update_time = 1735600020LL;

    /* Book 1: 1,000-chapter book.ikb-only normal scan sample */
    std::strcpy(books[1].book_id, "BOOK_1000");
    std::strcpy(books[1].title, "千章整书扫描测试");
    std::strcpy(books[1].author, "墨水屏实验室");
    books[1].version          = 1;
    books[1].format           = WR_FORMAT_EPUB;
    books[1].chapter_size     = 1000;
    books[1].read_update_time = 1735600010LL;

    assert(wr_store_migrate_v2(ic) == WR_OK);
    assert(wr_store_save_book_meta(ic, &books[0]) == WR_OK);
    assert(wr_store_save_book_meta(ic, &books[1]) == WR_OK);
    assert(wr_store_save_shelf(ic, books, 2u) == WR_OK);

    wr_chapter_t cat7[7]{};
    for (int i = 0; i < 7; ++i) {
        cat7[i].chapter_uid = 101 + i;
        cat7[i].chapter_idx = i + 1;
        cat7[i].level       = 1;
        std::snprintf(cat7[i].title, sizeof(cat7[i].title), "混合第 %d 章", i + 1);
    }
    cat7[5].paid = true; /* 106 = paid uncached */
    assert(wr_store_save_catalog(ic, &books[0], cat7, 7u) == WR_OK);

    /* Populate 7 chapters:
     *   101: standalone ready .ikc
     *   102: pending .wrz ONLY (added after book.ikb merge)
     *   103: standalone .ikc with IKC_FLAG_HAS_MISSING_IMAGES
     *   104: book.ikb slice ONLY (standalone 104.ikc deleted after merge)
     *   105: uncached
     *   106: paid uncached
     *   107: corrupt standalone .ikc */
    WritePlainIkcForChapter(ic, &books[0], 101, "P21_Ch101_Ready 独立就绪章节正文内容。\n");
    const auto ikc103 = BuildMissingImageIkcBytes(103u, "P21_Ch103_MissingImg 独立缺图章节正文。");
    char p103[620]{};
    assert(wr_ikc_chapter_path(ic, &books[0], 103, p103, sizeof(p103)) == WR_OK);
    WriteBytesFile(p103, ikc103.data(), ikc103.size());
    WritePlainIkcForChapter(ic, &books[0], 104, "P21_Ch104_InBookIkb 整书切片章节正文内容。\n");

    /* Merge 101, 103, 104 into valid book.ikb, then delete standalone 104.ikc, add 102.wrz & corrupt 107.ikc */
    assert(wr_book_merge_to_ikb(ic, &books[0], nullptr) == WR_OK);
    char p104[620]{}, p107[620]{}, ikb_path[620]{};
    assert(wr_ikc_chapter_path(ic, &books[0], 104, p104, sizeof(p104)) == WR_OK);
    assert(fs::remove(p104));
    SaveRawWrzChapter(cache_dir, "98", &books[0], &cat7[1],
                      "<html><body><p>第102章待展开内容</p></body></html>");
    assert(wr_ikc_chapter_path(ic, &books[0], 107, p107, sizeof(p107)) == WR_OK);
    static constexpr char kBad107[] = "BROKEN_IKC_107";
    WriteBytesFile(p107, kBad107, sizeof(kBad107) - 1u);

    /* Back up valid book.ikb, then corrupt ONLY book.ikb header bytes */
    assert(wr_ikb_book_path(ic, &books[0], ikb_path, sizeof(ikb_path)) == WR_OK);
    const std::vector<uint8_t> good_ikb = ReadBytesFile(ikb_path);
    assert(good_ikb.size() > 64u);
    std::vector<uint8_t> bad_ikb = good_ikb;
    bad_ikb[0] ^= 0xFFu;
    bad_ikb[1] ^= 0xFFu;
    WriteBytesFile(ikb_path, bad_ikb.data(), bad_ikb.size());

    /* Build 1,000-chapter book.ikb-only sample for BOOK_1000 */
    std::vector<wr_chapter_t> cat1000(1000u);
    std::vector<std::pair<uint32_t, std::vector<uint8_t>>> ch1000_blobs;
    ch1000_blobs.reserve(1000u);
    for (uint32_t i = 0u; i < 1000u; ++i) {
        cat1000[i].chapter_uid = static_cast<int32_t>(1001u + i);
        cat1000[i].chapter_idx = static_cast<int32_t>(i + 1u);
        cat1000[i].level       = 1;
        std::snprintf(cat1000[i].title, sizeof(cat1000[i].title), "第 %u 章",
                      static_cast<unsigned>(i + 1u));
        const std::string t = "千章测试 " + std::to_string(i + 1u);
        ikc_build_meta_t in{};
        in.chapter_uid   = 1001u + i;
        in.flags         = IKC_FLAG_TEXT_VERBATIM;
        in.text_codec    = static_cast<uint8_t>(IKB_CODEC_RAW);
        in.compute_utf16 = true;
        in.text          = t.data();
        in.text_size     = static_cast<uint32_t>(t.size());
        BufIoCtx bctx;
        ikb_io_t bio{VecReadAt, VecWriteAt, VecGetSize, VecSync, &bctx};
        ikc_header_t hdr{};
        assert(ikc_write(&bio, &in, nullptr, nullptr, &kStdIkbAlloc, &hdr) == IKB_OK);
        ch1000_blobs.emplace_back(1001u + i, std::move(bctx.buf));
    }
    assert(wr_store_save_catalog(ic, &books[1], cat1000.data(), cat1000.size()) == WR_OK);
    const auto ikb1000 = BuildValidIkbBytes("千章整书扫描测试", ch1000_blobs);
    char ikb1000_path[620]{};
    assert(wr_ikb_book_path(ic, &books[1], ikb1000_path, sizeof(ikb1000_path)) == WR_OK);
    WriteBytesFile(ikb1000_path, ikb1000.data(), ikb1000.size());

    TestSdPlatformHooks sd_hooks;
    const wra_platform_hooks_t phooks = sd_hooks.Hooks();

    Esp32PalHarness h;
    h.Init(684u, 1216u, 16u, IKB_PIX_I4, nullptr, /*manual_io=*/true);
    h.net_online = false;
    weread_provider_set_http_backend(nullptr);
    weread_provider_set_platform_hooks(&phooks);

    ibr_shell_cfg_t sh_cfg{};
    ibr_shell_cfg_default(&sh_cfg);
    sh_cfg.pal              = &h.pal;
    sh_cfg.cache_dir        = cache_dir.c_str();
    sh_cfg.enable_prerender = false;

    ibr_shell_t *shell = nullptr;
    assert(ibr_shell_create(&shell, &sh_cfg) == IKB_OK);
    void *wra_ctx = nullptr;
    assert(ibr_shell_add_provider(shell, weread_provider_get(), &wra_ctx) == IKB_OK);
    assert(ibr_shell_force_present(shell) == IKB_OK);

    /* 1) Open catalog of BOOK_P21 with corrupt book.ikb header -> 2/7 ready! */
    assert(weread_provider_get()->on_action(wra_ctx, WRA_ACT_CACHE_MGR) == IKB_OK);
    assert(ibr_shell_present_if_needed(shell) == IKB_OK);
    SelectListItemByTitle(shell, weread_provider_get(), wra_ctx, "七章混合");

    ibr_view_desc_t vd{};
    assert(weread_provider_get()->describe_view(wra_ctx, &vd) == IKB_OK && vd.kind == IBR_VIEW_LIST);
    assert(vd.list.item_count == 7u);
    assert(vd.list.status_text != nullptr &&
           std::strstr(vd.list.status_text, "就绪 2/7") != nullptr);

    ibr_list_item_t r0{}, r2{}, r3{}, r6{};
    assert(vd.list.get_item(wra_ctx, 0u, &r0) && r0.badge && std::strcmp(r0.badge, "已就绪") == 0);
    assert(vd.list.get_item(wra_ctx, 2u, &r2) && r2.badge && std::strcmp(r2.badge, "缺图") == 0);
    assert(vd.list.get_item(wra_ctx, 3u, &r3) && r3.badge && std::strcmp(r3.badge, "损坏") == 0);
    assert(vd.list.get_item(wra_ctx, 6u, &r6) && r6.badge && std::strcmp(r6.badge, "损坏") == 0);
    for (uint32_t i = 0u; i < 7u; ++i) {
        ibr_list_item_t row{};
        assert(vd.list.get_item(wra_ctx, i, &row) && row.badge != nullptr);
        assert(std::strcmp(row.badge, "未缓存") != 0);
    }

    /* Open 101 -> readable! */
    assert(weread_provider_get()->on_select_item(wra_ctx, 0u) == IKB_OK);
    assert(ibr_shell_present_if_needed(shell) == IKB_OK);
    const rd_session_t *sess = ibr_shell_reader_session(shell);
    assert(sess != nullptr && !sess->cur.missing && sess->cur.chapter_uid == 101u);
    assert(std::strstr(sess->cur.view.text, "P21_Ch101_Ready") != nullptr);

    /* Open 103 -> readable with missing-image flag! */
    assert(weread_provider_get()->on_action(wra_ctx, WRA_ACT_TOC) == IKB_OK);
    assert(weread_provider_get()->on_select_item(wra_ctx, 2u) == IKB_OK);
    assert(ibr_shell_present_if_needed(shell) == IKB_OK);
    sess = ibr_shell_reader_session(shell);
    assert(sess != nullptr && !sess->cur.missing && sess->cur.chapter_uid == 103u);
    assert((sess->cur.view.flags & IKC_FLAG_HAS_MISSING_IMAGES) != 0u);

    /* Open 104 -> fails cleanly with IKB_ERR_FORMAT, 0 background jobs queued! */
    assert(weread_provider_get()->on_action(wra_ctx, WRA_ACT_TOC) == IKB_OK);
    assert(weread_provider_get()->on_select_item(wra_ctx, 3u) == IKB_OK);
    assert(ibr_shell_present_if_needed(shell) == IKB_OK);
    {
        ibr_shell_stats_t sst{};
        ibr_shell_get_stats(shell, &sst);
        assert(ibr_shell_reader_session(shell) == nullptr && sst.last_reload_err == IKB_ERR_FORMAT);
    }
    assert(!ibr_pal_task_esp32_run_one_io(h.task));

    /* 2) Atomically replace corrupt book.ikb with valid backup & refresh -> restores 3/7! */
    const std::string ikb_tmp = std::string(ikb_path) + ".restore_tmp";
    WriteBytesFile(ikb_tmp, good_ikb.data(), good_ikb.size());
    assert(std::rename(ikb_tmp.c_str(), ikb_path) == 0);

    assert(weread_provider_get()->on_action(wra_ctx, WRA_ACT_CACHE_MGR) == IKB_OK);
    assert(ibr_shell_present_if_needed(shell) == IKB_OK);
    SelectListItemByTitle(shell, weread_provider_get(), wra_ctx, "七章混合");
    assert(weread_provider_get()->describe_view(wra_ctx, &vd) == IKB_OK && vd.list.item_count == 7u);
    assert(vd.list.status_text != nullptr &&
           std::strstr(vd.list.status_text, "就绪 3/7") != nullptr);
    assert(vd.list.get_item(wra_ctx, 3u, &r3) && r3.badge && std::strcmp(r3.badge, "已就绪") == 0);

    /* Open 104 now -> readable from restored book.ikb! */
    assert(weread_provider_get()->on_select_item(wra_ctx, 3u) == IKB_OK);
    assert(ibr_shell_present_if_needed(shell) == IKB_OK);
    sess = ibr_shell_reader_session(shell);
    assert(sess != nullptr && !sess->cur.missing && sess->cur.chapter_uid == 104u);
    assert(std::strstr(sess->cur.view.text, "P21_Ch104_InBookIkb") != nullptr);

    /* 3) 1,000-chapter book.ikb-only normal scan -> 1 open / 1 scan / 125 index reads! */
    assert(weread_provider_get()->on_action(wra_ctx, WRA_ACT_BACK_SHELF) == IKB_OK);
    assert(ibr_shell_present_if_needed(shell) == IKB_OK);
    assert(weread_provider_get()->on_action(wra_ctx, WRA_ACT_CACHE_MGR) == IKB_OK);
    assert(ibr_shell_present_if_needed(shell) == IKB_OK);
    SelectListItemByTitle(shell, weread_provider_get(), wra_ctx, "千章整书");
    assert(weread_provider_get()->describe_view(wra_ctx, &vd) == IKB_OK &&
           vd.list.item_count == 1000u);
    assert(vd.list.status_text != nullptr &&
           std::strstr(vd.list.status_text, "就绪 1000/1000") != nullptr);

    wra_provider_stats_t pst1000{};
    weread_provider_get_stats(wra_ctx, &pst1000);
    assert(pst1000.last_catalog_ikb_opens == 1u);
    assert(pst1000.last_catalog_ikb_index_scans == 1u);
    assert(pst1000.last_catalog_ikb_index_reads == 125u);

    DrainManualIoAndPoll(h.task, shell, 8);
    assert(!ibr_pal_task_esp32_run_one_io(h.task));
    ibr_shell_destroy(shell);
    weread_provider_set_platform_hooks(nullptr);
    wr_client_destroy(ic);
    h.DestroyAndAssertClean();
    assert(sd_hooks.admitted_calls.load() == sd_hooks.end_calls.load());
    assert(sd_hooks.nested_violations.load() == 0u);

    std::printf(
        "PASS  Test 5F (P2-1): corrupt_ikb(101=已就绪,103=缺图,104=损坏,ready=2/7) "
        "restored(104=已就绪,ready=3/7) 1000ch_scan(opens=%u,scans=%u,index_reads=%u) open_handles=0\n",
        static_cast<unsigned>(pst1000.last_catalog_ikb_opens),
        static_cast<unsigned>(pst1000.last_catalog_ikb_index_scans),
        static_cast<unsigned>(pst1000.last_catalog_ikb_index_reads));
}

struct Test5GLargeCatHttpState {
    std::string chapters_json;
    uint32_t    chapter_info_calls = 0u;
};

static Test5GLargeCatHttpState *g_t5g_http = nullptr;

static void *T5GHttpCreate() { return g_t5g_http; }
static void  T5GHttpSetCancelled(void *, bool) {}
static void  T5GHttpDestroy(void *) {}

static wr_err_t T5GHttpRequest(void *ctx, const wr_http_req_t *req,
                               wr_http_on_header_cb /*on_header*/,
                               wr_http_on_body_cb on_body,
                               void *cb_ctx, wr_http_resp_t *resp) {
    auto *st = static_cast<Test5GLargeCatHttpState *>(ctx);
    resp->status_code = 200;
    if (req != nullptr && req->url != nullptr && std::strstr(req->url, "/book/chapterInfos") != nullptr) {
        st->chapter_info_calls++;
        if (on_body != nullptr &&
            !on_body(reinterpret_cast<const uint8_t *>(st->chapters_json.data()),
                     st->chapters_json.size(), cb_ctx)) {
            return WR_ERR_ABORTED;
        }
        return WR_OK;
    }
    if (req != nullptr && req->url != nullptr &&
        (std::strstr(req->url, "/book/getProgress") != nullptr ||
         std::strstr(req->url, "/book/read") != nullptr)) {
        const char *b = "{\"book\":null}";
        if (on_body != nullptr) {
            (void)on_body(reinterpret_cast<const uint8_t *>(b), std::strlen(b), cb_ctx);
        }
        return WR_OK;
    }
    resp->status_code = 404;
    return WR_OK;
}

static const wra_http_backend_t kT5GHttpBackend = {
    T5GHttpCreate,
    T5GHttpRequest,
    T5GHttpSetCancelled,
    T5GHttpDestroy,
};

/* ---- Test 5G: 3,000-chapter large catalog under ESP32 PAL PSRAM reserve ---- */
void Test5G_Large3000ChapterCatalogUnderEsp32PsramBudget(const fs::path &root) {
    constexpr uint32_t kChapters = 3000u;
    const fs::path cache_dir = root / "test5g_large_cat_3000";
    fs::create_directories(cache_dir);

    wr_hal_t ihal{};
    wr_client_t *ic = OpenTestInspectorClient(cache_dir, "92", &ihal);

    char acc_dir[620]{};
    assert(wr_store_account_dir(ic, acc_dir, sizeof(acc_dir)) == WR_OK);
    fs::create_directories(acc_dir);
    const std::string vid_marker = "92\n";
    WriteBytesFile(fs::path(acc_dir) / ".vid", vid_marker.data(), vid_marker.size());

    wr_book_t big{};
    std::strcpy(big.book_id, "LARGE_3000");
    std::strcpy(big.title, "末日家园");
    std::strcpy(big.author, "测试作者");
    std::strcpy(big.format_str, "txt");
    big.format       = WR_FORMAT_TXT;
    big.version      = 4;
    big.chapter_size = static_cast<int32_t>(kChapters);
    assert(wr_store_migrate_v2(ic) == WR_OK);
    assert(wr_store_save_book_meta(ic, &big) == WR_OK);
    assert(wr_store_save_shelf(ic, &big, 1u) == WR_OK);

    Test5GLargeCatHttpState http_st;
    http_st.chapters_json.reserve(kChapters * 128u + 256u);
    http_st.chapters_json = "{\"data\":[{\"bookId\":\"LARGE_3000\",\"synckey\":1,\"updated\":[";
    for (uint32_t i = 0u; i < kChapters; ++i) {
        if (i > 0u) http_st.chapters_json.push_back(',');
        http_st.chapters_json += "{\"chapterUid\":" + std::to_string(i + 1u) +
                                 ",\"chapterIdx\":" + std::to_string(i + 1u) +
                                 ",\"level\":1,\"wordCount\":2600,\"paid\":" +
                                 (i >= 50u ? "true" : "false") +
                                 ",\"title\":\"第" + std::to_string(i + 1u) + "章 末日家园\"}";
    }
    http_st.chapters_json += "]}]}";
    g_t5g_http = &http_st;

    TestSdPlatformHooks sd_hooks;
    const wra_platform_hooks_t phooks = sd_hooks.Hooks();

    Esp32PalHarness h;
    /* Cap large_quota_bytes to 1.5 MiB on the real ESP32 PAL allocator:
     * the old 772 B/item + 3x copies path needed > 7.5 MiB and failed with IKB_ERR_NOMEM! */
    ibr_pal_mem_esp32_cfg_t mem_cfg{};
    ibr_pal_mem_esp32_cfg_default(&mem_cfg);
    mem_cfg.large_quota_bytes = 1536u * 1024u;
    h.Init(540u, 960u, 2u, IKB_PIX_I1, &mem_cfg, /*manual_io=*/true);
    h.net_online = true;

    weread_provider_set_http_backend(&kT5GHttpBackend);
    weread_provider_set_platform_hooks(&phooks);

    ibr_shell_cfg_t sh_cfg{};
    ibr_shell_cfg_default(&sh_cfg);
    sh_cfg.pal              = &h.pal;
    sh_cfg.cache_dir        = cache_dir.c_str();
    sh_cfg.enable_prerender = false;

    ibr_shell_t *shell = nullptr;
    assert(ibr_shell_create(&shell, &sh_cfg) == IKB_OK);
    void *wra_ctx = nullptr;
    assert(ibr_shell_add_provider(shell, weread_provider_get(), &wra_ctx) == IKB_OK);
    assert(ibr_shell_present_if_needed(shell) == IKB_OK);

    assert(weread_provider_get()->on_select_item(wra_ctx, 0u) == IKB_OK);
    assert(http_st.chapter_info_calls == 1u);

    char toc_path[620]{};
    assert(wr_store_toc_path(ic, &big, toc_path, sizeof(toc_path)) == WR_OK);
    assert(fs::exists(toc_path) && fs::file_size(toc_path) > 0u);

    ibr_pal_mem_esp32_stats_t mstats{};
    ibr_pal_mem_esp32_get_stats(h.mem, &mstats);
    assert(mstats.large_oom_count == 0u);
    assert(mstats.large_peak_bytes < 1200u * 1024u);

    /* Open catalog and verify all 3,000 items without re-fetching chapterInfos */
    assert(weread_provider_get()->on_action(wra_ctx, WRA_ACT_CACHE_MGR) == IKB_OK);
    assert(http_st.chapter_info_calls == 1u);
    ibr_view_desc_t vd{};
    assert(weread_provider_get()->describe_view(wra_ctx, &vd) == IKB_OK &&
           vd.kind == IBR_VIEW_LIST && vd.list.item_count == kChapters);
    ibr_list_item_t last{};
    assert(vd.list.get_item(wra_ctx, kChapters - 1u, &last) &&
           last.title != nullptr && std::strstr(last.title, "第3000章") != nullptr);

    DrainManualIoAndPoll(h.task, shell, 8);
    ibr_shell_destroy(shell);
    weread_provider_set_http_backend(nullptr);
    weread_provider_set_platform_hooks(nullptr);
    g_t5g_http = nullptr;
    wr_client_destroy(ic);
    h.DestroyAndAssertClean();

    std::printf(
        "PASS  Test 5G (Large3K): 3000ch opened & toc.jsonl saved under 1.5 MiB quota "
        "(large_peak=%u KiB, oom=%u, http_calls=%u)\n",
        static_cast<unsigned>(mstats.large_peak_bytes / 1024u),
        static_cast<unsigned>(mstats.large_oom_count),
        static_cast<unsigned>(http_st.chapter_info_calls));
}

/* ---- Test 5H: WeRead immediate on-open prefetch -> next_cache warm -> 0us cross-chapter + Page 0 prerender hit ---- */
void Test5H_WeReadImmediatePrefetchWarmNextAndPrerenderHit(const fs::path &root) {
    const fs::path cache_dir = root / "test5h_preload_warm";
    SeedThreeChapterBookFixture(cache_dir, /*unpack_102=*/false);

    wr_hal_t ihal{};
    wr_client_t *ic = OpenTestInspectorClient(cache_dir, "92", &ihal);

    wr_book_t ba{};
    std::strcpy(ba.book_id, "BOOK_A");
    ba.version      = 1;
    ba.format       = WR_FORMAT_EPUB;
    ba.chapter_size = 3;

    char ikc102[620]{};
    assert(wr_ikc_chapter_path(ic, &ba, 102, ikc102, sizeof(ikc102)) == WR_OK);
    assert(!fs::exists(ikc102));

    TestSdPlatformHooks sd_hooks;
    const wra_platform_hooks_t phooks = sd_hooks.Hooks();

    Esp32PalHarness h;
    h.Init(684u, 1216u, 16u, IKB_PIX_I4, nullptr, /*manual_io=*/true);
    h.net_online = false;

    weread_provider_set_http_backend(nullptr);
    weread_provider_set_platform_hooks(&phooks);

    ibr_shell_cfg_t sh_cfg{};
    ibr_shell_cfg_default(&sh_cfg);
    sh_cfg.pal              = &h.pal;
    sh_cfg.cache_dir        = cache_dir.c_str();
    sh_cfg.enable_prerender = true;

    ibr_shell_t *shell = nullptr;
    assert(ibr_shell_create(&shell, &sh_cfg) == IKB_OK);
    void *wra_ctx = nullptr;
    assert(ibr_shell_add_provider(shell, weread_provider_get(), &wra_ctx) == IKB_OK);
    assert(ibr_shell_force_present(shell) == IKB_OK);

    /* 1) Open BOOK_A -> lands on Chapter 101 Page 0 and IMMEDIATELY queues prefetch(102) */
    SendKey(shell, IBR_KEY_SELECT);
    const rd_session_t *sess = ibr_shell_reader_session(shell);
    assert(sess != nullptr && !sess->cur.missing && sess->cur.chapter_uid == 101u);
    assert(sess->cur_page == 0u && sess->cur.layout.page_count >= 3u);

    wra_provider_stats_t pst_open{};
    weread_provider_get_stats(wra_ctx, &pst_open);
    assert(pst_open.jobs_submitted == 1u && pst_open.inflight_jobs == 1u);
    assert(!fs::exists(ikc102));

    /* 2) Complete prefetch(102) in background IO + poll UI -> 102.ikc materialized on Page 0! */
    assert(ibr_pal_task_esp32_run_one_io(h.task));
    assert(ibr_shell_poll_providers(shell) == IKB_OK);
    assert(fs::exists(ikc102));

    /* 3) Advance to penultimate page so prerender worker warms next_cache + Page 0 of Chapter 102 */
    while (sess->cur_page + 2u < sess->cur.layout.page_count) {
        SendKey(shell, IBR_KEY_NEXT);
    }
    assert(sess->cur.chapter_uid == 101u);
    h.pal.task.wait_prerender(h.pal.task.ctx);
    assert(sess->next_cache.valid && !sess->next_cache.missing
           && sess->next_cache.chapter_uid == 102u);

    /* Turn to final page of 101, let prerender settle (102 Page 0 stays cached/rendered) */
    SendKey(shell, IBR_KEY_NEXT);
    assert(sess->cur.chapter_uid == 101u && sess->cur_page + 1u == sess->cur.layout.page_count);
    h.pal.task.wait_prerender(h.pal.task.ctx);

    ibr_shell_stats_t sh_before{};
    ibr_shell_get_stats(shell, &sh_before);

    /* 4) Cross chapter boundary -> zero open/read/layout time + Page 0 prerender hit! */
    SendKey(shell, IBR_KEY_NEXT);
    assert(sess->cur.chapter_uid == 102u && !sess->cur.missing && sess->cur_page == 0u);
    assert(sess->last_timings.open_us == 0u);
    assert(sess->last_timings.read_us == 0u);
    assert(sess->last_timings.layout_us == 0u);

    ibr_shell_stats_t sh_after{};
    ibr_shell_get_stats(shell, &sh_after);
    assert(sh_after.prerender_hits > sh_before.prerender_hits);

    DrainManualIoAndPoll(h.task, shell, 4);
    ibr_shell_destroy(shell);
    weread_provider_set_platform_hooks(nullptr);
    wr_client_destroy(ic);
    h.DestroyAndAssertClean();

    std::printf(
        "PASS  Test 5H (PreloadWarm): on-open prefetch(102) -> next_cache 0us switch "
        "+ Page 0 prerender hit (hits %u -> %u)\n",
        static_cast<unsigned>(sh_before.prerender_hits),
        static_cast<unsigned>(sh_after.prerender_hits));
}

}  // namespace

int main() {
    const fs::path work_root = fs::current_path() / "pal_integ_work";
    fs::remove_all(work_root);
    fs::create_directories(work_root);

    /* Control groups (Wave 2 baseline) */
    TestStandbySdUnmountAndEpochIsolation(work_root);
    TestPowerLossAtomicRecovery(work_root);
    Test200PageSoakAndPsramWatermark(work_root);
    Test4A_P0OnlineQrLoginBatchedShelfAndOfflineReopen(work_root);
    Test4B_P1SlowNetworkNonBlockingPageTurn(work_root);
    Test4C_P1LateMaterializationNavigationGuard(work_root);
    Test4D_P2WakePlaceholderRecoveryAndCycles(work_root);

    /* Round-2 firmware integration acceptance suite (Static ABI V2 + P0-1..P2-1) */
    Test5_StaticAbiCheck(work_root);
    Test5A_P01DirectDestroyBlockedQrPoll(work_root);
    Test5B_P02ShelfBatchCompletenessAndSdFiles(work_root);
    Test5C_P11CrossBookConflictIsolation(work_root);
    Test5D_P12Wrq2Chinese1187DualScreenReopen(work_root);
    Test5E_P13StandbyConversionDenialRetryAndCycles(work_root);
    Test5F_P21CorruptBookIkbIsolationAnd1000ChapterScan(work_root);
    Test5G_Large3000ChapterCatalogUnderEsp32PsramBudget(work_root);
    Test5H_WeReadImmediatePrefetchWarmNextAndPrerenderHit(work_root);

    fs::remove_all(work_root);
    WaitTaskExitsSettled();
    assert(g_sim_heap.psram_used == 0u);
    assert(g_task_audit.io_creates.load() >= 19u);
    assert(g_task_audit.pre_creates.load() >= 19u);
    assert(g_task_audit.internal_deletes.load() == g_task_audit.io_creates.load());
    assert(g_task_audit.caps_deletes.load() == g_task_audit.pre_creates.load());
    std::puts("ALL EINK-FIRMWARE ESP32 PAL INTEGRATION TESTS PASSED");
    return 0;
}
