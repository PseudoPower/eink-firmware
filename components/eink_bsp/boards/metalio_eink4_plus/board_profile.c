#include "bsp_input.h"
#include "bsp_profile.h"

static const bsp_board_profile_t s_profile = {
    .contract_major = EINK_BSP_CONTRACT_MAJOR,
    .contract_minor = EINK_BSP_CONTRACT_MINOR,
    .board_id       = "metalio-eink4-plus",
    .display_name   = "Metalio E-Ink4-Plus (4.7 Parallel EPD)",
    .caps           = (uint32_t)(BSP_CAP_TOUCH |
                                 BSP_CAP_TOUCH_COVER_KEYS |
                                 BSP_CAP_FRONTLIGHT |
                                 BSP_CAP_FRONTLIGHT_WARM |
                                 BSP_CAP_HAPTIC |
                                 BSP_CAP_RTC |
                                 BSP_CAP_IMU |
                                 BSP_CAP_SD_CARD |
                                 BSP_CAP_USB_MSC |
                                 BSP_CAP_BATTERY_GAUGE |
                                 BSP_CAP_CHARGER_IC |
                                 BSP_CAP_VCOM_CALIB |
                                 BSP_CAP_HW_POWER_OFF |
                                 BSP_CAP_DISPLAY_PAGE_WIPE |
                                 BSP_CAP_SPEAKER),
    .key_mask       = (1u << BSP_KEY_POWER) |
                      (1u << BSP_KEY_BOOT) |
                      (1u << BSP_KEY_VOL_UP) |
                      (1u << BSP_KEY_VOL_DOWN) |
                      (1u << BSP_KEY_COVER_HOME) |
                      (1u << BSP_KEY_COVER_PREV) |
                      (1u << BSP_KEY_COVER_NEXT),
    .panel          = {
        .width                = 684u,
        .height               = 1216u,
        .default_rotation_deg = 270u,
        .insets               = {
            .left   = 2u,
            .right  = 2u,
            .top    = 2u,
            .bottom = 2u
        },
        .corner_radius_px     = 0u,
        .dpi                  = 297u,
        .ui_scale_pct         = 142u,
        .mirror_x             = false,
        .mirror_y             = false
    },
    .hints          = {
        .cpu_min_mhz               = 53u,
        .cpu_idle_mhz              = 53u,
        .cpu_active_mhz            = 320u,
        .cpu_max_mhz               = 320u,
        .power_off_hold_ms         = 3000u,
        .wifi_max_tx_power         = 48u,
        .frontlight_max_duty_pct   = 10u,
        .battery_design_mah        = 2000u,
        .battery_full_mv           = 4300u,
        .battery_full_exit_mv      = 4280u,
        .battery_step_pct          = 5u,
        .charge_current_count      = 3u,
        .charge_current_options_ma = {500u, 1000u, 1500u, 0u},
        .charge_current_default_ma = 1000u
    }
};

const bsp_board_profile_t *bsp_board_get_profile(void) {
    return &s_profile;
}
