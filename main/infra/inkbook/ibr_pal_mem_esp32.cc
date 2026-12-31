#include "infra/inkbook/ibr_pal_mem_esp32.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <mutex>
#include <new>

#include <esp_heap_caps.h>
#include <esp_log.h>

#ifdef ESP_PLATFORM
#include "infra/diagnostics/firmware_memory.h"
#endif

namespace {

constexpr const char *kTag = "IbrPalMem";
constexpr uint32_t kMemMagic = 0x49424D33u;
constexpr uint32_t kPoolFast = 0u;
constexpr uint32_t kPoolLarge = 1u;
constexpr size_t kDefaultInternalReserve = 48u * 1024u;
constexpr size_t kDefaultPsramReserve = 512u * 1024u;

union MemHeader {
    struct {
        size_t   size;
        uint32_t magic;
        uint32_t pool;
    } info;
    std::max_align_t align_pad;
};

}  // namespace

struct ibr_pal_mem_esp32_s {
    ibr_pal_mem_esp32_cfg_t   cfg{};
    mutable std::mutex        lock;
    ibr_pal_mem_esp32_stats_t stats{};
};

void ibr_pal_mem_esp32_cfg_default(ibr_pal_mem_esp32_cfg_t *out_cfg) {
    if (out_cfg == nullptr) {
        return;
    }
    std::memset(out_cfg, 0, sizeof(*out_cfg));
    out_cfg->internal_reserve_bytes       = kDefaultInternalReserve;
    out_cfg->psram_reserve_bytes          = kDefaultPsramReserve;
    out_cfg->fast_quota_bytes             = 0u;
    out_cfg->large_quota_bytes            = 0u;
    out_cfg->allow_internal_fast_fallback = true;
}

namespace {

size_t ComputeLargeFreeUnlocked(const ibr_pal_mem_esp32_t *m) {
    const size_t int_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (int_free < m->cfg.internal_reserve_bytes) {
        return 0u;
    }
    const size_t psram_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    const size_t psram_largest = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (psram_free <= m->cfg.psram_reserve_bytes || psram_largest <= sizeof(MemHeader)) {
        return 0u;
    }
    size_t avail = psram_free - m->cfg.psram_reserve_bytes;
    const size_t max_contig = psram_largest - sizeof(MemHeader);
    if (avail > max_contig) {
        avail = max_contig;
    }
    if (m->cfg.large_quota_bytes > 0u) {
        const size_t quota_rem = (m->stats.large_live_bytes < m->cfg.large_quota_bytes)
                               ? (m->cfg.large_quota_bytes - m->stats.large_live_bytes)
                               : 0u;
        if (avail > quota_rem) {
            avail = quota_rem;
        }
    }
    return avail;
}

bool TryReclaimFirmwareCaches(size_t raw_need) {
#ifdef ESP_PLATFORM
    static thread_local bool s_in_reclaim = false;
    if (s_in_reclaim) {
        return false;
    }
    s_in_reclaim = true;
    /* Pass at least psram_free so FirmwareMemoryDemand triggers cache reclaim
     * even when failure is caused by fragmentation (largest_free_block < raw_need)
     * rather than total free PSRAM alone. */
    const size_t psram_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    const size_t trigger_bytes = std::max(raw_need, psram_free);
    {
        FirmwareMemoryDemand demand(trigger_bytes);
    }
    s_in_reclaim = false;
    return true;
#else
    (void)raw_need;
    return false;
#endif
}

bool CheckLargeReserveUnlocked(const ibr_pal_mem_esp32_t *m, size_t raw_need) {
    const size_t int_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    const size_t psram_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    const size_t psram_largest = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return !(int_free < m->cfg.internal_reserve_bytes ||
             psram_free <= m->cfg.psram_reserve_bytes ||
             raw_need > psram_free - m->cfg.psram_reserve_bytes ||
             raw_need > psram_largest);
}

void *AllocImpl(ibr_pal_mem_esp32_t *m, uint32_t pool, size_t size) {
    if (m == nullptr) {
        return nullptr;
    }
    const size_t eff_size = (size == 0u) ? 1u : size;
    if (eff_size > std::numeric_limits<size_t>::max() - sizeof(MemHeader)) {
        return nullptr;
    }
    const size_t raw_need = sizeof(MemHeader) + eff_size;
    bool reclaimed = false;

    for (;;) {
        bool need_reclaim = false;
        {
            std::lock_guard<std::mutex> guard(m->lock);
            if (pool == kPoolLarge) {
                if (m->cfg.large_quota_bytes > 0u &&
                    eff_size > m->cfg.large_quota_bytes - std::min(m->stats.large_live_bytes, m->cfg.large_quota_bytes)) {
                    m->stats.large_oom_count++;
                    m->stats.reserve_throttled_count++;
                    return nullptr;
                }
                if (!CheckLargeReserveUnlocked(m, raw_need)) {
                    if (!reclaimed) {
                        need_reclaim = true;
                    } else {
                        m->stats.large_oom_count++;
                        m->stats.reserve_throttled_count++;
                        return nullptr;
                    }
                }
            } else {
                if (m->cfg.fast_quota_bytes > 0u &&
                    eff_size > m->cfg.fast_quota_bytes - std::min(m->stats.fast_live_bytes, m->cfg.fast_quota_bytes)) {
                    return nullptr;
                }
            }
        }
        if (need_reclaim) {
            reclaimed = true;
            if (TryReclaimFirmwareCaches(raw_need)) {
                continue;
            }
            std::lock_guard<std::mutex> guard(m->lock);
            m->stats.large_oom_count++;
            m->stats.reserve_throttled_count++;
            return nullptr;
        }
        break;
    }

    MemHeader *hdr = static_cast<MemHeader *>(
        heap_caps_malloc(raw_need, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (hdr == nullptr && pool == kPoolLarge && !reclaimed && TryReclaimFirmwareCaches(raw_need)) {
        reclaimed = true;
        bool ok_reserve = false;
        {
            std::lock_guard<std::mutex> guard(m->lock);
            ok_reserve = CheckLargeReserveUnlocked(m, raw_need);
        }
        if (ok_reserve) {
            hdr = static_cast<MemHeader *>(
                heap_caps_malloc(raw_need, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        }
    }
    if (hdr == nullptr && pool == kPoolFast && m->cfg.allow_internal_fast_fallback) {
        const size_t int_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (int_free > m->cfg.internal_reserve_bytes + raw_need) {
            hdr = static_cast<MemHeader *>(
                heap_caps_malloc(raw_need, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        }
    }
    if (hdr == nullptr) {
        if (pool == kPoolLarge) {
            std::lock_guard<std::mutex> guard(m->lock);
            m->stats.large_oom_count++;
        }
        return nullptr;
    }

    {
        std::lock_guard<std::mutex> guard(m->lock);
        if (pool == kPoolLarge) {
            if (m->cfg.large_quota_bytes > 0u &&
                eff_size > m->cfg.large_quota_bytes - std::min(m->stats.large_live_bytes, m->cfg.large_quota_bytes)) {
                m->stats.large_oom_count++;
                m->stats.reserve_throttled_count++;
                heap_caps_free(hdr);
                return nullptr;
            }
            m->stats.large_live_bytes += eff_size;
            m->stats.large_live_blocks++;
            if (m->stats.large_live_bytes > m->stats.large_peak_bytes) {
                m->stats.large_peak_bytes = m->stats.large_live_bytes;
            }
        } else {
            if (m->cfg.fast_quota_bytes > 0u &&
                eff_size > m->cfg.fast_quota_bytes - std::min(m->stats.fast_live_bytes, m->cfg.fast_quota_bytes)) {
                heap_caps_free(hdr);
                return nullptr;
            }
            m->stats.fast_live_bytes += eff_size;
            m->stats.fast_live_blocks++;
            if (m->stats.fast_live_bytes > m->stats.fast_peak_bytes) {
                m->stats.fast_peak_bytes = m->stats.fast_live_bytes;
            }
        }
    }

    hdr->info.size  = eff_size;
    hdr->info.magic = kMemMagic;
    hdr->info.pool  = pool;
    return static_cast<void *>(hdr + 1);
}

void FreeImpl(ibr_pal_mem_esp32_t *m, void *ptr) {
    if (ptr == nullptr) {
        return;
    }
    MemHeader *hdr = static_cast<MemHeader *>(ptr) - 1;
    if (hdr->info.magic != kMemMagic) {
        ESP_LOGE(kTag, "corrupt or foreign pointer passed to PAL free");
        return;
    }
    const uint32_t pool = hdr->info.pool;
    const size_t sz = hdr->info.size;
    hdr->info.magic = 0u;

    if (m != nullptr) {
        std::lock_guard<std::mutex> guard(m->lock);
        if (pool == kPoolLarge) {
            m->stats.large_live_bytes = (m->stats.large_live_bytes >= sz)
                                      ? (m->stats.large_live_bytes - sz)
                                      : 0u;
            if (m->stats.large_live_blocks > 0u) {
                m->stats.large_live_blocks--;
            }
        } else {
            m->stats.fast_live_bytes = (m->stats.fast_live_bytes >= sz)
                                     ? (m->stats.fast_live_bytes - sz)
                                     : 0u;
            if (m->stats.fast_live_blocks > 0u) {
                m->stats.fast_live_blocks--;
            }
        }
    }
    heap_caps_free(hdr);
}

void *PalFastAlloc(void *ctx, size_t size) {
    return AllocImpl(static_cast<ibr_pal_mem_esp32_t *>(ctx), kPoolFast, size);
}

void PalFastFree(void *ctx, void *ptr) {
    FreeImpl(static_cast<ibr_pal_mem_esp32_t *>(ctx), ptr);
}

void *PalLargeAlloc(void *ctx, size_t size) {
    return AllocImpl(static_cast<ibr_pal_mem_esp32_t *>(ctx), kPoolLarge, size);
}

void PalLargeFree(void *ctx, void *ptr) {
    FreeImpl(static_cast<ibr_pal_mem_esp32_t *>(ctx), ptr);
}

}  // namespace

ikb_err_t ibr_pal_mem_esp32_create(ibr_pal_mem_esp32_t **out_mem,
                                   const ibr_pal_mem_esp32_cfg_t *cfg) {
    if (out_mem == nullptr) {
        return IKB_ERR_INVALID_ARG;
    }
    *out_mem = nullptr;

    void *raw = heap_caps_malloc(sizeof(ibr_pal_mem_esp32_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (raw == nullptr) {
        raw = heap_caps_malloc(sizeof(ibr_pal_mem_esp32_t), MALLOC_CAP_8BIT);
    }
    if (raw == nullptr) {
        return IKB_ERR_NOMEM;
    }
    auto *m = new (raw) ibr_pal_mem_esp32_t();
    if (cfg != nullptr) {
        m->cfg = *cfg;
        if (m->cfg.internal_reserve_bytes == 0u) {
            m->cfg.internal_reserve_bytes = kDefaultInternalReserve;
        }
        if (m->cfg.psram_reserve_bytes == 0u) {
            m->cfg.psram_reserve_bytes = kDefaultPsramReserve;
        }
    } else {
        ibr_pal_mem_esp32_cfg_default(&m->cfg);
    }
    *out_mem = m;
    return IKB_OK;
}

void ibr_pal_mem_esp32_destroy(ibr_pal_mem_esp32_t *mem) {
    if (mem == nullptr) {
        return;
    }
    if (mem->stats.fast_live_blocks != 0u || mem->stats.large_live_blocks != 0u) {
        ESP_LOGW(kTag, "destroying PAL mem with live blocks fast=%u (%u B) large=%u (%u B)",
                 static_cast<unsigned>(mem->stats.fast_live_blocks),
                 static_cast<unsigned>(mem->stats.fast_live_bytes),
                 static_cast<unsigned>(mem->stats.large_live_blocks),
                 static_cast<unsigned>(mem->stats.large_live_bytes));
    }
    mem->~ibr_pal_mem_esp32_s();
    heap_caps_free(mem);
}

size_t ibr_pal_mem_esp32_large_free_bytes(void *mem_ctx) {
    const auto *m = static_cast<const ibr_pal_mem_esp32_t *>(mem_ctx);
    if (m == nullptr) {
        return 0u;
    }
    std::lock_guard<std::mutex> guard(m->lock);
    return ComputeLargeFreeUnlocked(m);
}

void ibr_pal_mem_esp32_bind(ibr_pal_mem_esp32_t *mem, ibr_pal_t *inout_pal) {
    if (mem == nullptr || inout_pal == nullptr) {
        return;
    }
    inout_pal->fast_alloc.alloc  = PalFastAlloc;
    inout_pal->fast_alloc.free   = PalFastFree;
    inout_pal->fast_alloc.ctx    = mem;
    inout_pal->large_alloc.alloc = PalLargeAlloc;
    inout_pal->large_alloc.free  = PalLargeFree;
    inout_pal->large_alloc.ctx   = mem;
    inout_pal->large_free_bytes  = ibr_pal_mem_esp32_large_free_bytes;
    inout_pal->mem_ctx           = mem;
}

void ibr_pal_mem_esp32_get_stats(const ibr_pal_mem_esp32_t *mem,
                                 ibr_pal_mem_esp32_stats_t *out_stats) {
    if (out_stats == nullptr) {
        return;
    }
    std::memset(out_stats, 0, sizeof(*out_stats));
    if (mem == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> guard(mem->lock);
    *out_stats = mem->stats;
}
