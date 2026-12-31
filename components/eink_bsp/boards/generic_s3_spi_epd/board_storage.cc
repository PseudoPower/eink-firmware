#include "bsp_storage.h"
#include "boards/generic_s3_spi_epd/board_pins.h"
#include "drivers/storage/sdmmc_driver.h"

static bsp_sdmmc_ctx_t s_generic_sd_ctx = {
    .cfg = {
        .clk_pin                 = BSP_PIN_SDMMC_CLK,
        .cmd_pin                 = BSP_PIN_SDMMC_CMD,
        .d0_pin                  = BSP_PIN_SDMMC_D0,
        .d1_pin                  = GPIO_NUM_NC,
        .d2_pin                  = GPIO_NUM_NC,
        .d3_pin                  = GPIO_NUM_NC,
        .dat3_cd_pin             = BSP_PIN_SDMMC_DAT3,
        .bus_width               = 1u,
        .dma_buf_bytes           = 512u,
        .require_internal_dma    = false,
        .hold_pins_low_on_park   = false,
        .always_mount_on_restore = false,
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

static bsp_storage_t s_generic_storage = {
    .ops = &k_bsp_sdmmc_storage_ops,
    .ctx = &s_generic_sd_ctx,
};

extern "C" bsp_storage_t *bsp_storage_get(void) {
    return &s_generic_storage;
}
