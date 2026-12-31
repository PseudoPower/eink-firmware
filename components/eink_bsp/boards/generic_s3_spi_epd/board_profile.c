#include "bsp_input.h"
#include "bsp_profile.h"

static const bsp_board_profile_t s_profile = {
    .contract_major = EINK_BSP_CONTRACT_MAJOR,
    .contract_minor = EINK_BSP_CONTRACT_MINOR,
    .board_id       = "generic-s3-spi-epd",
    .display_name   = "Generic ESP32-S3 SPI E-Ink (3.97 SSD1677)",
    .caps           = (uint32_t)BSP_CAP_SD_CARD,
    .key_mask       = (1u << BSP_KEY_BOOT) |
                      (1u << BSP_KEY_PAGE_PREV) |
                      (1u << BSP_KEY_PAGE_NEXT) |
                      (1u << BSP_KEY_BACK) |
                      (1u << BSP_KEY_CONFIRM),
    .panel          = {
        .width                = 480u,
        .height               = 800u,
        .default_rotation_deg = 270u,
        .insets               = {
            .left   = 0u,
            .right  = 0u,
            .top    = 0u,
            .bottom = 0u
        },
        .corner_radius_px     = 0u,
        .dpi                  = 235u,
        .ui_scale_pct         = 100u,
        .mirror_x             = false,
        .mirror_y             = false
    },
    .hints          = {
        .cpu_min_mhz               = 80u,
        .cpu_idle_mhz              = 80u,
        .cpu_active_mhz            = 240u,
        .cpu_max_mhz               = 240u,
        .power_off_hold_ms         = 3000u,
        .wifi_max_tx_power         = 0u,
        .frontlight_max_duty_pct   = 0u,
        .battery_design_mah        = 0u,
        .battery_full_mv           = 0u,
        .battery_full_exit_mv      = 0u,
        .battery_step_pct          = 1u,
        .charge_current_count      = 0u,
        .charge_current_options_ma = {0u, 0u, 0u, 0u},
        .charge_current_default_ma = 0u
    }
};

const bsp_board_profile_t *bsp_board_get_profile(void) {
    return &s_profile;
}
