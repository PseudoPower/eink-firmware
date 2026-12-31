#include "bsp_input.h"
#include "bsp_profile.h"

static const bsp_board_profile_t s_profile = {
    .contract_major = EINK_BSP_CONTRACT_MAJOR,
    .contract_minor = EINK_BSP_CONTRACT_MINOR,
    .board_id       = "metalio-eink4",
    .display_name   = "Metalio E-Ink4 (3.97 SPI EPD)",
    .caps           = (uint32_t)(BSP_CAP_TOUCH |
                                 BSP_CAP_TOUCH_COVER_KEYS |
                                 BSP_CAP_HAPTIC |
                                 BSP_CAP_RTC |
                                 BSP_CAP_IMU |
                                 BSP_CAP_SD_CARD |
                                 BSP_CAP_USB_MSC |
                                 BSP_CAP_USB_MSC_SHARES_CONSOLE |
                                 BSP_CAP_BATTERY_GAUGE |
                                 BSP_CAP_CHARGER_IC |
                                 BSP_CAP_HW_POWER_OFF),
    .key_mask       = (1u << BSP_KEY_POWER) |
                      (1u << BSP_KEY_BOOT) |
                      (1u << BSP_KEY_VOL_UP) |
                      (1u << BSP_KEY_VOL_DOWN) |
                      (1u << BSP_KEY_COVER_HOME) |
                      (1u << BSP_KEY_COVER_PREV) |
                      (1u << BSP_KEY_COVER_NEXT),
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
        .battery_design_mah        = 1000u,
        .battery_full_mv           = 4330u,
        .battery_full_exit_mv      = 4280u,
        .battery_step_pct          = 1u,
        .charge_current_count      = 3u,
        .charge_current_options_ma = {500u, 1000u, 1500u, 0u},
        .charge_current_default_ma = 1000u
    }
};

const bsp_board_profile_t *bsp_board_get_profile(void) {
    return &s_profile;
}
