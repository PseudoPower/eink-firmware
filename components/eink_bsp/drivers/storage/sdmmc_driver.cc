#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <driver/gpio.h>
#include <driver/sdmmc_defs.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_memory_utils.h>
#include <esp_private/esp_cache_private.h>
#include <esp_private/esp_gpio_reserve.h>
#include <esp_rom_gpio.h>
#include <esp_vfs_fat.h>
#include <sdkconfig.h>
#include <soc/gpio_sig_map.h>
#include <soc/soc_caps.h>
#include "drivers/storage/sdmmc_driver.h"

#if CONFIG_IDF_TARGET_ESP32S31
#include <soc/cnnt_io_mux_struct.h>
#endif

static const char *TAG = "BspSdmmc";
static constexpr uint32_t kSdInitFallbackKhz = 100u;

static std::atomic<bsp_sdmmc_ctx_t *> s_active_ctx{nullptr};

bsp_sdmmc_ctx_t *bsp_sdmmc_get_active_ctx(void) {
    return s_active_ctx.load(std::memory_order_acquire);
}

static void for_each_bus_pin(const bsp_sdmmc_cfg_t *cfg, void (*fn)(gpio_num_t)) {
    const gpio_num_t pins[6] = {
        cfg->clk_pin, cfg->cmd_pin, cfg->d0_pin,
        cfg->d1_pin,  cfg->d2_pin,  cfg->d3_pin,
    };
    const size_t n = (cfg->bus_width == 4u) ? 6u : 3u;
    for (size_t i = 0u; i < n; ++i) {
        if (pins[i] != GPIO_NUM_NC) {
            fn(pins[i]);
        }
    }
}

static void pin_release_hold(gpio_num_t pin) {
    gpio_hold_dis(pin);
}

static void pin_force_low(gpio_num_t pin) {
    gpio_hold_dis(pin);
    esp_gpio_revoke(1ULL << static_cast<unsigned>(pin));
    esp_rom_gpio_connect_out_signal(pin, SIG_GPIO_OUT_IDX, false, false);
    gpio_config_t conf = {
        .pin_bit_mask = 1ULL << static_cast<unsigned>(pin),
        .mode = GPIO_MODE_INPUT_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&conf);
    gpio_pullup_dis(pin);
    gpio_pulldown_dis(pin);
    gpio_set_drive_capability(pin, GPIO_DRIVE_CAP_3);
    gpio_set_level(pin, 0);
}

static void pin_latch_low(gpio_num_t pin) {
    gpio_set_level(pin, 0);
    const esp_err_t err = gpio_hold_en(pin);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "gpio_hold_en(%d): %s", static_cast<int>(pin), esp_err_to_name(err));
    }
}

#if CONFIG_IDF_TARGET_ESP32S31
static void sdio_cnnt_release_to_gpio(void) {
    CNNT_PAD_CTRL.sdio_clk.sdio_clk_fun_wpu = 0;
    CNNT_PAD_CTRL.sdio_clk.sdio_clk_fun_wpd = 1;
    CNNT_PAD_CTRL.sdio_cmd.sdio_cmd_fun_wpu = 0;
    CNNT_PAD_CTRL.sdio_cmd.sdio_cmd_fun_wpd = 1;
    CNNT_PAD_CTRL.sdio_data0.sdio_data0_fun_wpu = 0;
    CNNT_PAD_CTRL.sdio_data0.sdio_data0_fun_wpd = 1;
    CNNT_PAD_CTRL.sdio_data1.sdio_data1_fun_wpu = 0;
    CNNT_PAD_CTRL.sdio_data1.sdio_data1_fun_wpd = 1;
    CNNT_PAD_CTRL.sdio_data2.sdio_data2_fun_wpu = 0;
    CNNT_PAD_CTRL.sdio_data2.sdio_data2_fun_wpd = 1;
    CNNT_PAD_CTRL.sdio_data3.sdio_data3_fun_wpu = 0;
    CNNT_PAD_CTRL.sdio_data3.sdio_data3_fun_wpd = 1;
    CNNT_PAD_CTRL.ctrl.sdio_pad_pin_ctrl_ded_sel = 0;
    ESP_LOGI(TAG, "CNNT SDIO pad released to GPIO (ded_sel=0)");
}
#endif

static bool check_dma_buffer(int slot, const void *buffer, size_t size) {
    return esp_ptr_internal(buffer) && sdmmc_host_check_buffer_alignment(slot, buffer, size);
}

static esp_err_t do_transaction(int slot, sdmmc_command_t *command) {
    bsp_sdmmc_ctx_t *ctx = s_active_ctx.load(std::memory_order_acquire);
    if (ctx != nullptr && command->opcode == MMC_GO_IDLE_STATE) {
        const esp_err_t clk_err = sdmmc_host_set_card_clk(slot, ctx->init_freq_khz);
        if (clk_err != ESP_OK) {
            ESP_LOGE(TAG, "SD init clock config failed code=0x%x", static_cast<unsigned>(clk_err));
            return clk_err;
        }
    }
    const esp_err_t result = sdmmc_host_do_transaction(slot, command);
    if (ctx != nullptr && (result != ESP_OK || command->error != ESP_OK) && command->datalen > 0 &&
        (command->opcode == MMC_READ_BLOCK_SINGLE || command->opcode == MMC_READ_BLOCK_MULTIPLE ||
         command->opcode == MMC_WRITE_BLOCK_SINGLE || command->opcode == MMC_WRITE_BLOCK_MULTIPLE)) {
        ctx->io_error = true;
    }
    return result;
}

static esp_err_t prepare_dma_buffer(bsp_sdmmc_ctx_t *ctx, sdmmc_host_t &host) {
    s_active_ctx.store(ctx, std::memory_order_release);
    host.do_transaction = do_transaction;
    const uint32_t caps = MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL;
    const size_t bytes = ctx->cfg.dma_buf_bytes > 0u ? ctx->cfg.dma_buf_bytes : 512u;
    if (ctx->cfg.require_internal_dma) {
        host.check_buffer_alignment = check_dma_buffer;
    }
    size_t alignment = 0;
    const esp_err_t align_err = esp_cache_get_alignment(caps, &alignment);
    if (align_err != ESP_OK) {
        ESP_LOGE(TAG, "SD transfer buffer alignment failed code=0x%x", static_cast<unsigned>(align_err));
        return align_err;
    }
    if (alignment < 4u) {
        alignment = 4u;
    }
    if (ctx->dma_buffer != nullptr) {
        heap_caps_free(ctx->dma_buffer);
        ctx->dma_buffer = nullptr;
    }
    ctx->dma_buffer = heap_caps_aligned_alloc(alignment, bytes, caps);
    if (ctx->dma_buffer == nullptr) {
        ESP_LOGE(TAG, "SD transfer buffer alloc failed: bytes=%u caps=0x%lx",
                 static_cast<unsigned>(bytes), static_cast<unsigned long>(caps));
        return ESP_ERR_NO_MEM;
    }
    host.dma_aligned_buffer = ctx->dma_buffer;
    host.unaligned_multi_block_rw_max_chunk_size = bytes / 512u;
    ESP_LOGI(TAG, "SD transfer buffer ready: bytes=%u external=%d",
             static_cast<unsigned>(bytes), (caps & MALLOC_CAP_SPIRAM) != 0);
    return ESP_OK;
}

static void release_dma_buffer(bsp_sdmmc_ctx_t *ctx) {
    if (ctx->dma_buffer != nullptr) {
        heap_caps_free(ctx->dma_buffer);
        ctx->dma_buffer = nullptr;
    }
}

static void call_host_deinit(const sdmmc_host_t *host) {
    if (host == nullptr) {
        return;
    }
    if (host->flags & SDMMC_HOST_FLAG_DEINIT_ARG) {
        if (host->deinit_p != nullptr) {
            host->deinit_p(host->slot);
        }
    } else if (host->deinit != nullptr) {
        host->deinit();
    }
}

static sdmmc_slot_config_t make_slot_config(const bsp_sdmmc_cfg_t *cfg) {
    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.clk = cfg->clk_pin;
    slot.cmd = cfg->cmd_pin;
    slot.d0 = cfg->d0_pin;
    if (cfg->bus_width == 4u) {
        slot.d1 = cfg->d1_pin;
        slot.d2 = cfg->d2_pin;
        slot.d3 = cfg->d3_pin;
        slot.width = 4;
    } else {
        slot.d1 = GPIO_NUM_NC;
        slot.d2 = GPIO_NUM_NC;
        slot.d3 = GPIO_NUM_NC;
        slot.width = 1;
    }
    slot.flags = SDMMC_SLOT_FLAG_INTERNAL_PULLUP;
    return slot;
}

static const char *resolve_mount_point(bsp_sdmmc_ctx_t *ctx, const bsp_storage_mount_cfg_t *cfg) {
    const char *mp = (cfg != nullptr && cfg->mount_point != nullptr && cfg->mount_point[0] != '\0')
                         ? cfg->mount_point
                         : (ctx->mount_point[0] != '\0'
                                ? ctx->mount_point
                                : (ctx->cfg.default_mount_point != nullptr ? ctx->cfg.default_mount_point : "/sdcard"));
    std::snprintf(ctx->mount_point, sizeof(ctx->mount_point), "%s", mp);
    return ctx->mount_point;
}

esp_err_t bsp_sdmmc_prepare_dat3_pullup(bsp_sdmmc_ctx_t *ctx) {
    if (ctx == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    if (ctx->cfg.dat3_cd_pin == GPIO_NUM_NC) {
        return ESP_OK;
    }
    gpio_config_t dat3_cfg = {
        .pin_bit_mask = BIT64(ctx->cfg.dat3_cd_pin),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    const esp_err_t ret = gpio_config(&dat3_cfg);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "SD DAT3/CD GPIO%d pull-up config failed: %s",
                 static_cast<int>(ctx->cfg.dat3_cd_pin), esp_err_to_name(ret));
    } else {
        ESP_LOGD(TAG, "SD DAT3/CD GPIO%d input+pullup (idle high)", static_cast<int>(ctx->cfg.dat3_cd_pin));
    }
    return ret;
}

void bsp_sdmmc_release_hold(bsp_sdmmc_ctx_t *ctx) {
    if (ctx == nullptr) {
        return;
    }
    for_each_bus_pin(&ctx->cfg, pin_release_hold);
}

esp_err_t bsp_sdmmc_mount_ex(bsp_sdmmc_ctx_t *ctx,
                             const bsp_storage_mount_cfg_t *cfg,
                             sdmmc_card_t **out_card) {
    if (ctx == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    s_active_ctx.store(ctx, std::memory_order_release);
    if (ctx->mounted && ctx->card != nullptr) {
        if (out_card != nullptr) {
            *out_card = ctx->card;
        }
        return ESP_OK;
    }
    if (ctx->raw_owned) {
        bsp_sdmmc_release_raw_card(ctx);
    }
    bsp_sdmmc_release_hold(ctx);

    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    const esp_err_t dma_err = prepare_dma_buffer(ctx, host);
    if (dma_err != ESP_OK) {
        return dma_err;
    }
    const sdmmc_slot_config_t slot = make_slot_config(&ctx->cfg);
    const char *mp = resolve_mount_point(ctx, cfg);
    const uint8_t max_files = (cfg != nullptr && cfg->max_open_files > 0u)
                                  ? cfg->max_open_files
                                  : (ctx->cfg.default_max_open_files > 0u ? ctx->cfg.default_max_open_files : 12u);
    const esp_vfs_fat_sdmmc_mount_config_t mount_cfg = {
        .format_if_mount_failed = (cfg != nullptr) ? cfg->format_if_failed : false,
        .max_files = max_files,
        .allocation_unit_size = 16 * 1024,
    };

    ESP_LOGI(TAG, "mount SDMMC width=%d CLK=%d CMD=%d D0=%d", static_cast<int>(slot.width),
             static_cast<int>(ctx->cfg.clk_pin), static_cast<int>(ctx->cfg.cmd_pin),
             static_cast<int>(ctx->cfg.d0_pin));
    sdmmc_card_t *mounted_card = nullptr;
    ctx->init_freq_khz = SDMMC_FREQ_PROBING;
    esp_err_t err = esp_vfs_fat_sdmmc_mount(mp, &host, &slot, &mount_cfg, &mounted_card);
    if (err != ESP_OK && err != ESP_FAIL && err != ESP_ERR_NO_MEM) {
        ESP_LOGW(TAG, "SD initialization failed code=0x%x freq_khz=%lu; retry freq_khz=%lu",
                 static_cast<unsigned>(err), static_cast<unsigned long>(ctx->init_freq_khz),
                 static_cast<unsigned long>(kSdInitFallbackKhz));
        ctx->init_freq_khz = kSdInitFallbackKhz;
        err = esp_vfs_fat_sdmmc_mount(mp, &host, &slot, &mount_cfg, &mounted_card);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "SD mount fail: %s", esp_err_to_name(err));
        ctx->card = nullptr;
        ctx->mounted = false;
        release_dma_buffer(ctx);
        return err;
    }

    ctx->card = mounted_card;
    ctx->raw_owned = false;
    ctx->mounted = true;
    ctx->parked = false;
    if (out_card != nullptr) {
        *out_card = mounted_card;
    }
    return ESP_OK;
}

esp_err_t bsp_sdmmc_unmount_ex(bsp_sdmmc_ctx_t *ctx) {
    if (ctx == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!ctx->mounted || ctx->card == nullptr) {
        bsp_sdmmc_release_raw_card(ctx);
        return ESP_OK;
    }
    const char *mp = resolve_mount_point(ctx, nullptr);
    ESP_LOGI(TAG, "unmount SD");
    const esp_err_t err = esp_vfs_fat_sdcard_unmount(mp, ctx->card);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "sdcard_unmount: %s", esp_err_to_name(err));
        return err;
    }
    ctx->card = nullptr;
    ctx->mounted = false;
    ctx->raw_owned = false;
    release_dma_buffer(ctx);
    return ESP_OK;
}

sdmmc_card_t *bsp_sdmmc_init_raw_card(bsp_sdmmc_ctx_t *ctx, esp_err_t *out_err) {
    if (ctx == nullptr) {
        if (out_err != nullptr) {
            *out_err = ESP_ERR_INVALID_ARG;
        }
        return nullptr;
    }
    if (ctx->mounted) {
        const esp_err_t um = bsp_sdmmc_unmount_ex(ctx);
        if (um != ESP_OK) {
            if (out_err != nullptr) {
                *out_err = um;
            }
            return nullptr;
        }
    } else {
        bsp_sdmmc_release_raw_card(ctx);
    }
    bsp_sdmmc_release_hold(ctx);

    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    const esp_err_t dma_err = prepare_dma_buffer(ctx, host);
    if (dma_err != ESP_OK) {
        if (out_err != nullptr) {
            *out_err = dma_err;
        }
        return nullptr;
    }
    const sdmmc_slot_config_t slot = make_slot_config(&ctx->cfg);

    auto *card = static_cast<sdmmc_card_t *>(std::calloc(1, sizeof(sdmmc_card_t)));
    if (card == nullptr) {
        ESP_LOGE(TAG, "calloc sdmmc_card_t failed");
        release_dma_buffer(ctx);
        if (out_err != nullptr) {
            *out_err = ESP_ERR_NO_MEM;
        }
        return nullptr;
    }

    esp_err_t ret = ESP_FAIL;
    for (int attempt = 0; attempt < 2; ++attempt) {
        ctx->init_freq_khz = (attempt == 0) ? SDMMC_FREQ_PROBING : kSdInitFallbackKhz;
        ret = (*host.init)();
        if (ret == ESP_ERR_INVALID_STATE) {
            ESP_LOGW(TAG, "host already inited, force deinit then retry");
            call_host_deinit(&host);
            ret = (*host.init)();
        }
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "SDMMC host init failed code=0x%x", static_cast<unsigned>(ret));
            break;
        }

        ret = sdmmc_host_init_slot(host.slot, &slot);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "SDMMC slot init failed code=0x%x", static_cast<unsigned>(ret));
            call_host_deinit(&host);
            break;
        }

        ret = sdmmc_card_init(&host, card);
        if (ret == ESP_OK) {
            break;
        }
        call_host_deinit(&host);
        if (attempt == 0 && ret != ESP_ERR_NO_MEM) {
            ESP_LOGW(TAG, "SD initialization failed code=0x%x freq_khz=%lu; retry freq_khz=%lu",
                     static_cast<unsigned>(ret), static_cast<unsigned long>(ctx->init_freq_khz),
                     static_cast<unsigned long>(kSdInitFallbackKhz));
        } else {
            ESP_LOGE(TAG, "sdmmc_card_init failed code=0x%x", static_cast<unsigned>(ret));
            break;
        }
    }
    if (ret != ESP_OK) {
        std::free(card);
        release_dma_buffer(ctx);
        if (out_err != nullptr) {
            *out_err = ret;
        }
        return nullptr;
    }

    ret = sdmmc_get_status(card);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "sdmmc_get_status failed: %s", esp_err_to_name(ret));
        call_host_deinit(&card->host);
        std::free(card);
        release_dma_buffer(ctx);
        if (out_err != nullptr) {
            *out_err = ret;
        }
        return nullptr;
    }

    ctx->card = card;
    ctx->raw_owned = true;
    ctx->mounted = false;
    if (out_err != nullptr) {
        *out_err = ESP_OK;
    }
    ESP_LOGI(TAG, "raw SDMMC card ready for MSC init_khz=%lu", static_cast<unsigned long>(ctx->init_freq_khz));
    return ctx->card;
}

void bsp_sdmmc_release_raw_card(bsp_sdmmc_ctx_t *ctx) {
    if (ctx == nullptr) {
        return;
    }
    if (!ctx->raw_owned || ctx->card == nullptr) {
        if (!ctx->mounted) {
            ctx->card = nullptr;
            release_dma_buffer(ctx);
        }
        ctx->raw_owned = false;
        return;
    }
    ESP_LOGI(TAG, "release raw SDMMC card");
    call_host_deinit(&ctx->card->host);
    std::free(ctx->card);
    ctx->card = nullptr;
    ctx->raw_owned = false;
    ctx->mounted = false;
    release_dma_buffer(ctx);
}

void bsp_sdmmc_notify_external_mount(bsp_sdmmc_ctx_t *ctx, sdmmc_card_t *card, bool mounted) {
    if (ctx == nullptr) {
        return;
    }
    if (card != nullptr) {
        ctx->card = card;
    }
    ctx->mounted = mounted && (ctx->card != nullptr);
}

sdmmc_card_t *bsp_sdmmc_get_card(const bsp_sdmmc_ctx_t *ctx) {
    return ctx != nullptr ? ctx->card : nullptr;
}

bool bsp_sdmmc_has_card(const bsp_sdmmc_ctx_t *ctx) {
    return ctx != nullptr && ctx->card != nullptr;
}

bool bsp_sdmmc_has_io_error(const bsp_sdmmc_ctx_t *ctx) {
    return ctx != nullptr && ctx->io_error;
}

uint32_t bsp_sdmmc_last_init_freq_khz(const bsp_sdmmc_ctx_t *ctx) {
    return ctx != nullptr ? ctx->init_freq_khz : 0u;
}

void bsp_sdmmc_register_msc_hooks(bsp_sdmmc_ctx_t *ctx, const bsp_storage_msc_hooks_t *hooks) {
    if (ctx == nullptr) {
        return;
    }
    if (hooks != nullptr) {
        ctx->msc_hooks = *hooks;
        ctx->has_msc_hooks = true;
    } else {
        std::memset(&ctx->msc_hooks, 0, sizeof(ctx->msc_hooks));
        ctx->has_msc_hooks = false;
    }
}

/* ---- bsp_storage_ops_t implementation ---- */

static bsp_err_t sdmmc_ops_mount(void *raw_ctx, const bsp_storage_mount_cfg_t *cfg) {
    auto *ctx = static_cast<bsp_sdmmc_ctx_t *>(raw_ctx);
    return bsp_err_from_esp(bsp_sdmmc_mount_ex(ctx, cfg, nullptr));
}

static bsp_err_t sdmmc_ops_unmount(void *raw_ctx) {
    auto *ctx = static_cast<bsp_sdmmc_ctx_t *>(raw_ctx);
    return bsp_err_from_esp(bsp_sdmmc_unmount_ex(ctx));
}

static bool sdmmc_ops_is_mounted(void *raw_ctx) {
    const auto *ctx = static_cast<const bsp_sdmmc_ctx_t *>(raw_ctx);
    return ctx != nullptr && ctx->mounted;
}

static bool sdmmc_ops_is_card_present(void *raw_ctx) {
    const auto *ctx = static_cast<const bsp_sdmmc_ctx_t *>(raw_ctx);
    if (ctx == nullptr) {
        return false;
    }
    if (ctx->mounted && ctx->card != nullptr) {
        return sdmmc_get_status(ctx->card) == ESP_OK;
    }
    return ctx->card != nullptr;
}

static bsp_err_t sdmmc_ops_park_for_sleep(void *raw_ctx) {
    auto *ctx = static_cast<bsp_sdmmc_ctx_t *>(raw_ctx);
    if (ctx == nullptr) {
        return BSP_ERR_INVALID_ARG;
    }
    if (ctx->parked) {
        return BSP_OK;
    }
    ctx->restore_needed = ctx->mounted || ctx->cfg.always_mount_on_restore;
    bsp_sdmmc_release_hold(ctx);
    const esp_err_t um_err = bsp_sdmmc_unmount_ex(ctx);
    if (um_err != ESP_OK) {
        return bsp_err_from_esp(um_err);
    }
    if (ctx->cfg.hold_pins_low_on_park) {
#if CONFIG_IDF_TARGET_ESP32S31
        sdio_cnnt_release_to_gpio();
#endif
        for_each_bus_pin(&ctx->cfg, pin_force_low);
        for_each_bus_pin(&ctx->cfg, pin_latch_low);
        ESP_LOGI(TAG, "SD pins held low and latched for sleep");
    }
    ctx->parked = true;
    return BSP_OK;
}

static bsp_err_t sdmmc_ops_restore_from_sleep(void *raw_ctx) {
    auto *ctx = static_cast<bsp_sdmmc_ctx_t *>(raw_ctx);
    if (ctx == nullptr) {
        return BSP_ERR_INVALID_ARG;
    }
    if (!ctx->parked) {
        return BSP_OK;
    }
    bsp_sdmmc_release_hold(ctx);
    if (ctx->restore_needed) {
        const esp_err_t err = bsp_sdmmc_mount_ex(ctx, nullptr, nullptr);
        if (err != ESP_OK) {
            return bsp_err_from_esp(err);
        }
    }
    ctx->parked = false;
    ctx->restore_needed = false;
    return BSP_OK;
}

static bsp_err_t sdmmc_ops_usb_msc_enable(void *raw_ctx) {
    auto *ctx = static_cast<bsp_sdmmc_ctx_t *>(raw_ctx);
    if (ctx == nullptr || !ctx->has_msc_hooks || ctx->msc_hooks.enable == nullptr) {
        return BSP_ERR_NOT_SUPPORTED;
    }
    return ctx->msc_hooks.enable(ctx->msc_hooks.ctx);
}

static bsp_err_t sdmmc_ops_usb_msc_disable(void *raw_ctx) {
    auto *ctx = static_cast<bsp_sdmmc_ctx_t *>(raw_ctx);
    if (ctx == nullptr || !ctx->has_msc_hooks || ctx->msc_hooks.disable == nullptr) {
        return BSP_ERR_NOT_SUPPORTED;
    }
    return ctx->msc_hooks.disable(ctx->msc_hooks.ctx);
}

static bool sdmmc_ops_is_usb_msc_active(void *raw_ctx) {
    const auto *ctx = static_cast<const bsp_sdmmc_ctx_t *>(raw_ctx);
    if (ctx == nullptr || !ctx->has_msc_hooks || ctx->msc_hooks.is_active == nullptr) {
        return false;
    }
    return ctx->msc_hooks.is_active(ctx->msc_hooks.ctx);
}

const bsp_storage_ops_t k_bsp_sdmmc_storage_ops = {
    .mount              = sdmmc_ops_mount,
    .unmount            = sdmmc_ops_unmount,
    .is_mounted         = sdmmc_ops_is_mounted,
    .is_card_present    = sdmmc_ops_is_card_present,
    .park_for_sleep     = sdmmc_ops_park_for_sleep,
    .restore_from_sleep = sdmmc_ops_restore_from_sleep,
    .usb_msc_enable     = sdmmc_ops_usb_msc_enable,
    .usb_msc_disable    = sdmmc_ops_usb_msc_disable,
    .is_usb_msc_active  = sdmmc_ops_is_usb_msc_active,
};
