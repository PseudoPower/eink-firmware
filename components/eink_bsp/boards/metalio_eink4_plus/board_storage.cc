#include "bsp_storage.h"
#include "boards/metalio_eink4_plus/board_pins.h"
#include "drivers/storage/sdmmc_driver.h"

static bsp_sdmmc_ctx_t s_plus_sd_ctx = {
    .cfg = {
        .clk_pin                 = BSP_PIN_SDMMC_CLK,
        .cmd_pin                 = BSP_PIN_SDMMC_CMD,
        .d0_pin                  = BSP_PIN_SDMMC_D0,
        .d1_pin                  = BSP_PIN_SDMMC_D1,
        .d2_pin                  = BSP_PIN_SDMMC_D2,
        .d3_pin                  = BSP_PIN_SDMMC_D3,
        .dat3_cd_pin             = GPIO_NUM_NC,
        .bus_width               = 4u,
        .dma_buf_bytes           = 4096u,
        .require_internal_dma    = true,
        .hold_pins_low_on_park   = true,
        .always_mount_on_restore = true,
        .default_mount_point     = "/sdcard",
        .default_max_open_files  = 12u,
    },
    .card           = nullptr,
    .dma_buffer     = nullptr,
    .init_freq_khz  = 0u,
    .mount_point    = "/sdcard",
    .mounted        = false,
    .raw_owned      = false,
    .parked         = false,
    .restore_needed = false,
    .io_error       = false,
    .msc_hooks      = {},
    .has_msc_hooks  = false,
};

static bsp_storage_t s_plus_storage = {
    .ops = &k_bsp_sdmmc_storage_ops,
    .ctx = &s_plus_sd_ctx,
};

extern "C" bsp_storage_t *bsp_storage_get(void) {
    return &s_plus_storage;
}
