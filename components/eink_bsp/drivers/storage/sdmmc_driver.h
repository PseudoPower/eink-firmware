#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <driver/gpio.h>
#include <driver/sdmmc_host.h>
#include <esp_err.h>
#include <sdmmc_cmd.h>
#include "bsp_storage.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    gpio_num_t  clk_pin;
    gpio_num_t  cmd_pin;
    gpio_num_t  d0_pin;
    gpio_num_t  d1_pin;                 /* GPIO_NUM_NC for 1-bit bus */
    gpio_num_t  d2_pin;                 /* GPIO_NUM_NC for 1-bit bus */
    gpio_num_t  d3_pin;                 /* GPIO_NUM_NC for 1-bit bus */
    gpio_num_t  dat3_cd_pin;            /* optional idle-high input pullup pin (S3 1-bit) */
    uint8_t     bus_width;              /* 1 or 4 */
    size_t      dma_buf_bytes;          /* 4096 on S31, 512 on S3 */
    bool        require_internal_dma;   /* true on S31 */
    bool        hold_pins_low_on_park;  /* true on S31 (CNNT release + force low + gpio_hold_en) */
    bool        always_mount_on_restore;/* true on S31, false on S3 (remount only if mounted before park) */
    const char *default_mount_point;    /* e.g. "/sdcard" */
    uint8_t     default_max_open_files; /* e.g. 12 */
} bsp_sdmmc_cfg_t;

typedef struct {
    bsp_err_t (*enable)(void *ctx);
    bsp_err_t (*disable)(void *ctx);
    bool      (*is_active)(void *ctx);
    void      *ctx;
} bsp_storage_msc_hooks_t;

typedef struct {
    bsp_sdmmc_cfg_t         cfg;
    sdmmc_card_t           *card;
    void                   *dma_buffer;
    uint32_t                init_freq_khz;
    char                    mount_point[32];
    bool                    mounted;
    bool                    raw_owned;
    bool                    parked;
    bool                    restore_needed;
    volatile bool           io_error;
    bsp_storage_msc_hooks_t msc_hooks;
    bool                    has_msc_hooks;
} bsp_sdmmc_ctx_t;

extern const bsp_storage_ops_t k_bsp_sdmmc_storage_ops;

/* ---- Low-level hardware helpers for main/ SdCardManager & UsbVirtualDisk arbitration ---- */

bsp_sdmmc_ctx_t *bsp_sdmmc_get_active_ctx(void);

esp_err_t bsp_sdmmc_prepare_dat3_pullup(bsp_sdmmc_ctx_t *ctx);
void      bsp_sdmmc_release_hold(bsp_sdmmc_ctx_t *ctx);

/**
 * @brief Mount FAT VFS via SDMMC hardware (caller owns SdAccessTransition arbitration).
 *        Returns exact ESP-IDF error code and mounted card handle on success.
 */
esp_err_t bsp_sdmmc_mount_ex(bsp_sdmmc_ctx_t *ctx,
                             const bsp_storage_mount_cfg_t *cfg,
                             sdmmc_card_t **out_card);

/**
 * @brief Unmount FAT VFS and release hardware DMA buffer (caller owns SdAccessTransition).
 */
esp_err_t bsp_sdmmc_unmount_ex(bsp_sdmmc_ctx_t *ctx);

/**
 * @brief Initialize a raw sdmmc_card_t (without VFS mount) for TinyUSB MSC.
 */
sdmmc_card_t *bsp_sdmmc_init_raw_card(bsp_sdmmc_ctx_t *ctx, esp_err_t *out_err);

/**
 * @brief Release a raw sdmmc_card_t acquired by bsp_sdmmc_init_raw_card().
 */
void bsp_sdmmc_release_raw_card(bsp_sdmmc_ctx_t *ctx);

/**
 * @brief Synchronize external mount state (e.g. TinyUSB MSC APP/USB ownership switch).
 */
void bsp_sdmmc_notify_external_mount(bsp_sdmmc_ctx_t *ctx, sdmmc_card_t *card, bool mounted);

sdmmc_card_t *bsp_sdmmc_get_card(const bsp_sdmmc_ctx_t *ctx);
bool          bsp_sdmmc_has_card(const bsp_sdmmc_ctx_t *ctx);
bool          bsp_sdmmc_has_io_error(const bsp_sdmmc_ctx_t *ctx);
uint32_t      bsp_sdmmc_last_init_freq_khz(const bsp_sdmmc_ctx_t *ctx);

/**
 * @brief Register optional USB MSC downward hooks from main/ UsbVirtualDisk.
 */
void bsp_sdmmc_register_msc_hooks(bsp_sdmmc_ctx_t *ctx, const bsp_storage_msc_hooks_t *hooks);

#ifdef __cplusplus
}
#endif
