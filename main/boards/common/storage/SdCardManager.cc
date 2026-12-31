#include <cerrno>
#include <cstdio>
#include <new>
#include <sys/stat.h>
#include <esp_log.h>
#include <esp_vfs_fat.h>
#include <sdkconfig.h>
#include "bsp_storage.h"
#include "drivers/storage/sdmmc_driver.h"
#include "SdCardManager.hpp"
#include "sd_access.h"
#include "infra/storage/sd_data_layout.h"
#include "sd_log_writer.h"
#include "sysmgmt/tasks/task_executor.h"

#define TAG "SdCardManager"

#if CONFIG_METALIO_LINKUI
// FAT writes and TRIM stay disabled until the mounted card explicitly opts in.
// Always use a separate test card. Never enable the raw USB mass storage path.
#include <atomic>
#include <sdmmc_cmd.h>
static std::atomic<sdmmc_card_t*> s_test_card{nullptr};

extern "C" esp_err_t __real_sdmmc_write_sectors(sdmmc_card_t*, const void*, size_t, size_t);
extern "C" esp_err_t __real_sdmmc_erase_sectors(sdmmc_card_t*, size_t, size_t, sdmmc_erase_arg_t);
extern "C" esp_err_t __wrap_sdmmc_write_sectors(sdmmc_card_t* card, const void* src, size_t start, size_t n) {
    return card && card == s_test_card.load() ? __real_sdmmc_write_sectors(card, src, start, n)
                                              : ESP_ERR_NOT_SUPPORTED;
}
extern "C" esp_err_t __wrap_sdmmc_erase_sectors(sdmmc_card_t* card, size_t start, size_t n, sdmmc_erase_arg_t arg) {
    return card && card == s_test_card.load() ? __real_sdmmc_erase_sectors(card, start, n, arg)
                                              : ESP_ERR_NOT_SUPPORTED;
}
#endif

static bsp_sdmmc_ctx_t* ActiveSdmmcCtx() {
    bsp_storage_t* storage = bsp_storage_get();
    return (storage != nullptr) ? static_cast<bsp_sdmmc_ctx_t*>(storage->ctx) : nullptr;
}

static void ReportMountFailure(esp_err_t error) {
    const auto code = error == ESP_ERR_TIMEOUT ? StorageErrorCode::Timeout :
                      error == ESP_ERR_NO_MEM ? StorageErrorCode::NoMemory : StorageErrorCode::Io;
    SdAccessSetMounted(false, {code, StorageStage::Mount, 0, error});
}

SdCardManager& SdCardManager::GetInstance() {
    static SdCardManager instance;
    return instance;
}

void SdCardManager::PrepareBootPins() {
    if (bsp_sdmmc_ctx_t* ctx = ActiveSdmmcCtx()) {
        bsp_sdmmc_release_hold(ctx);
        (void)bsp_sdmmc_prepare_dat3_pullup(ctx);
    }
}

std::shared_ptr<const SdCapacityResult> SdCardManager::QueryCapacityAsync() try {
    auto request = std::make_shared<SdCapacityResult>();
    request->mount_generation = SdAccessMountGeneration();
    if (!TaskExecutor::Schedule([request] {
        SdAccessTransaction transaction;
        if (transaction && request->mount_generation == SdAccessMountGeneration()) {
            const esp_err_t result = esp_vfs_fat_info(SD_MOUNT_POINT, &request->total_bytes, &request->free_bytes);
            request->ok = result == ESP_OK;
            if (!request->ok) {
                request->error = {StorageErrorCode::Io, StorageStage::Capacity, 0, result};
                LogStorageError(TAG, request->error);
            }
        }
        if (transaction && request->mount_generation != SdAccessMountGeneration()) {
            request->error = {StorageErrorCode::Cancelled, StorageStage::Capacity};
        }
        if (!transaction) {
            request->error = transaction.Error();
            LogStorageError(TAG, request->error);
        }
        request->ready.store(true, std::memory_order_release);
    }, TaskDomain::Storage)) {
        return {};
    }
    return request;
} catch (const std::bad_alloc&) {
    ESP_LOGE(TAG, "operation=capacity stage=allocate result=no_memory");
    return {};
}

bool SdCardManager::FinalizeMountedCard(sdmmc_card_t* mounted_card) {
    bsp_sdmmc_ctx_t* ctx = ActiveSdmmcCtx();
#if CONFIG_METALIO_LINKUI
    struct stat marker{};
    struct stat stock{};
    const bool opted_in = stat(SD_MOUNT_POINT "/.linkui-test", &marker) == 0 &&
                          S_ISREG(marker.st_mode) && marker.st_size == 0 &&
                          stat(SD_MOUNT_POINT "/metalio/e-ink", &stock) != 0 && errno == ENOENT;
    if (!opted_in) {
        ESP_LOGW(TAG, "SD ignored: dedicated test card required");
        if (ctx != nullptr) {
            ESP_ERROR_CHECK(bsp_sdmmc_unmount_ex(ctx));
        }
        card_ = nullptr;
        mounted_ = false;
        raw_owned_ = false;
        return false;
    }
    s_test_card.store(mounted_card);
#endif
    card_ = mounted_card;
    raw_owned_ = false;
    mounted_ = true;
    if (mounted_card != nullptr) {
        sdmmc_card_print_info(stdout, mounted_card);
    }
#if !CONFIG_METALIO_LINKUI
    static bool prepared = false;
    if (!prepared) {
        SdDataPrepare();
        prepared = true;
    } else if (!SdEnsureAppLayout()) {
        ESP_LOGW(TAG, "app layout incomplete");
    }
#else
    if (!SdEnsureAppLayout()) {
        ESP_LOGW(TAG, "test card layout incomplete");
    }
#endif
    if (SdAccessIsQuiescing()) {
        SdLogWriter_OnSdUnmounting();
    } else {
        SdLogWriter_OnSdMounted();
    }
    ESP_LOGI(TAG, "SD mounted init_khz=%lu",
             static_cast<unsigned long>(bsp_sdmmc_last_init_freq_khz(ctx)));
    return true;
}

bool SdCardManager::Mount() {
    SdAccessTransition transition;
    if (!transition) {
        return false;
    }
    if (mounted_) {
        return true;
    }
    bsp_sdmmc_ctx_t* ctx = ActiveSdmmcCtx();
    if (ctx == nullptr) {
        ReportMountFailure(ESP_ERR_NOT_SUPPORTED);
        return false;
    }
    ReleaseRawCard();
    const bsp_storage_mount_cfg_t cfg = {
        .mount_point = kMountPoint,
        .max_open_files = 12,
        .format_if_failed = false,
    };
    sdmmc_card_t* mounted_card = nullptr;
    const esp_err_t err = bsp_sdmmc_mount_ex(ctx, &cfg, &mounted_card);
    if (err != ESP_OK) {
        card_ = nullptr;
        mounted_ = false;
        ReportMountFailure(err);
        return false;
    }
    return FinalizeMountedCard(mounted_card);
}

bool SdCardManager::Unmount() {
    SdAccessTransition transition;
    if (!transition) {
        return false;
    }
    SdLogWriter_OnSdUnmounting();
    if (!mounted_ || card_ == nullptr) {
        ReleaseRawCard();
        return true;
    }
    bsp_sdmmc_ctx_t* ctx = ActiveSdmmcCtx();
    if (ctx == nullptr) {
        return false;
    }
    const esp_err_t err = bsp_sdmmc_unmount_ex(ctx);
    if (err != ESP_OK) {
        return false;
    }
#if CONFIG_METALIO_LINKUI
    s_test_card.store(nullptr);
#endif
    card_ = nullptr;
    mounted_ = false;
    raw_owned_ = false;
    return true;
}

bool SdCardManager::ParkForSleep() {
    SdAccessTransition transition;
    if (!transition) {
        return false;
    }
    if (!SdAccessIsQuiescing() || !SdAccessIsIdle()) {
        return false;
    }
    SdLogWriter_OnSdUnmounting();
    bsp_storage_t* storage = bsp_storage_get();
    if (storage == nullptr || storage->ops == nullptr || storage->ops->park_for_sleep == nullptr) {
        return true;
    }
    if (storage->ops->park_for_sleep(storage->ctx) != BSP_OK) {
        return false;
    }
#if CONFIG_METALIO_LINKUI
    s_test_card.store(nullptr);
#endif
    card_ = nullptr;
    mounted_ = false;
    raw_owned_ = false;
    return true;
}

bool SdCardManager::RestoreFromSleep() {
    SdAccessTransition transition;
    if (!transition) {
        return false;
    }
    SdAccessPermit permit;
    bsp_storage_t* storage = bsp_storage_get();
    if (storage == nullptr || storage->ops == nullptr || storage->ops->restore_from_sleep == nullptr) {
        return true;
    }
    const bsp_err_t err = storage->ops->restore_from_sleep(storage->ctx);
    if (err != BSP_OK) {
        card_ = nullptr;
        mounted_ = false;
        ReportMountFailure(ESP_FAIL);
        return false;
    }
    if (storage->ops->is_mounted != nullptr && storage->ops->is_mounted(storage->ctx)) {
        bsp_sdmmc_ctx_t* ctx = ActiveSdmmcCtx();
        return FinalizeMountedCard(bsp_sdmmc_get_card(ctx));
    }
    return true;
}

sdmmc_card_t* SdCardManager::InitRawCardForMsc() {
#if CONFIG_METALIO_LINKUI
    return nullptr;
#endif
    SdAccessTransition transition;
    if (!transition) {
        return nullptr;
    }
    if (mounted_) {
        if (!Unmount()) {
            return nullptr;
        }
    } else {
        ReleaseRawCard();
    }
    bsp_sdmmc_ctx_t* ctx = ActiveSdmmcCtx();
    if (ctx == nullptr) {
        ReportMountFailure(ESP_ERR_NOT_SUPPORTED);
        return nullptr;
    }
    esp_err_t err = ESP_OK;
    sdmmc_card_t* card = bsp_sdmmc_init_raw_card(ctx, &err);
    if (card == nullptr) {
        ReportMountFailure(err != ESP_OK ? err : ESP_FAIL);
        return nullptr;
    }
    card_ = card;
    raw_owned_ = true;
    mounted_ = false;
    SdAccessSetMounted(false);
    return card_;
}

void SdCardManager::ReleaseRawCard() {
    SdAccessTransition transition;
    if (!transition) {
        return;
    }
    bsp_sdmmc_ctx_t* ctx = ActiveSdmmcCtx();
    if (!raw_owned_ || card_ == nullptr) {
        if (!mounted_) {
            card_ = nullptr;
            if (ctx != nullptr) {
                bsp_sdmmc_release_raw_card(ctx);
            }
        }
        raw_owned_ = false;
        return;
    }
    SdAccessSetMounted(false);
    if (ctx != nullptr) {
        bsp_sdmmc_release_raw_card(ctx);
    }
    card_ = nullptr;
    raw_owned_ = false;
    mounted_ = false;
}

void SdCardManager::NotifyExternalAppMount(sdmmc_card_t* card) {
    card_ = card;
    mounted_ = (card != nullptr);
    if (bsp_sdmmc_ctx_t* ctx = ActiveSdmmcCtx()) {
        bsp_sdmmc_notify_external_mount(ctx, card, mounted_);
    }
    if (!mounted_) {
        SdAccessSetMounted(false);
    }
    if (mounted_) {
        SdLogWriter_OnSdMounted();
    }
}

void SdCardManager::NotifyExportedToHost() {
    SdAccessSetMounted(false, {StorageErrorCode::UsbOwned, StorageStage::Access, EBUSY});
    SdLogWriter_OnSdUnmounting();
    mounted_ = false;
    if (bsp_sdmmc_ctx_t* ctx = ActiveSdmmcCtx()) {
        bsp_sdmmc_notify_external_mount(ctx, nullptr, false);
    }
}

bool SdCardManager::RemountVfsFromCard() {
    SdAccessTransition transition;
    if (!transition) {
        return false;
    }
    if (mounted_ && !raw_owned_) {
        return true;
    }
    ReleaseRawCard();
    return Mount();
}

bool SdCardManager::IsMounted() const {
    return mounted_;
}

bool SdCardManager::HasCard() const {
    return card_ != nullptr;
}

bool SdCardManager::HasIoError() const {
    return bsp_sdmmc_has_io_error(ActiveSdmmcCtx());
}
