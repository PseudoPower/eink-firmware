#ifndef EINK_MINIMAL_SYSTEM_PROVIDER_H
#define EINK_MINIMAL_SYSTEM_PROVIDER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "bsp_display.h"
#include "bsp_profile.h"
#include "ibr_ui/ibr_provider.h"

#ifdef __cplusplus
extern "C" {
#endif

/* -------------------------------------------------------------------------
 * Minimalist Zero-LVGL E-Ink System Provider (IBR_PROVIDER_API_V2)
 *
 * Pure portable C11 (< 512 B stack frame per function, zero LVGL headers,
 * zero ESP-IDF headers, zero board macros).
 *
 * Mounts alongside `ibr_local_provider_get()` and `weread_provider_get()`
 * inside `ibr_shell`, exposing hardware-capability-pruned system screens:
 *   1) System Home & Quick Recent Book / Provider Launcher
 *   2) Wi-Fi Scan & Discrete Paged ASCII Password Keyboard (touch + keys)
 *   3) Transfer Center (USB MSC when BSP_CAP_USB_MSC + Wi-Fi HTTP Upload)
 *   4) Display & Frontlight (brightness/warmth/refresh/VCOM/wallpaper)
 *   5) Font Manager (SD .ttf/.ef listing + 10 MiB ROM user_font install)
 *   6) Power / Keymap / SNTP Time / Local SD OTA / About & Licenses
 * ------------------------------------------------------------------------- */

#define MINIMAL_SYS_MAX_APS    16u
#define MINIMAL_SYS_MAX_FONTS  16u
#define MINIMAL_SYS_SSID_MAX   33u
#define MINIMAL_SYS_PASS_MAX   65u
#define MINIMAL_SYS_NAME_MAX   64u
#define MINIMAL_SYS_URL_MAX    96u

typedef enum {
    MINIMAL_REFRESH_FAST     = 0,
    MINIMAL_REFRESH_BALANCED = 1,
    MINIMAL_REFRESH_CLEAR    = 2
} minimal_refresh_profile_t;

typedef enum {
    MINIMAL_KEYMAP_NORMAL   = 0,
    MINIMAL_KEYMAP_INVERTED = 1
} minimal_keymap_mode_t;

typedef enum {
    MINIMAL_SYS_PAGE_HOME       = 0,
    MINIMAL_SYS_PAGE_WIFI_LIST  = 1,
    MINIMAL_SYS_PAGE_WIFI_KB    = 2,
    MINIMAL_SYS_PAGE_TRANSFER   = 3,
    MINIMAL_SYS_PAGE_DISPLAY    = 4,
    MINIMAL_SYS_PAGE_FONTS      = 5,
    MINIMAL_SYS_PAGE_FONT_MODAL = 6,
    MINIMAL_SYS_PAGE_POWER      = 7,
    MINIMAL_SYS_PAGE_OTA_MODAL  = 8,
    MINIMAL_SYS_PAGE_ABOUT      = 9,
    MINIMAL_SYS_PAGE_NOTICE     = 10
} minimal_sys_page_t;

typedef enum {
    MINIMAL_SYS_ACT_BACK          = 1,
    MINIMAL_SYS_ACT_REFRESH       = 2,
    MINIMAL_SYS_ACT_SLEEP         = 3,
    MINIMAL_SYS_ACT_WIFI_SCAN     = 10,
    MINIMAL_SYS_ACT_WIFI_DISCONN  = 11,
    MINIMAL_SYS_ACT_KB_LOWER      = 20,
    MINIMAL_SYS_ACT_KB_UPPER      = 21,
    MINIMAL_SYS_ACT_KB_DIGIT      = 22,
    MINIMAL_SYS_ACT_KB_SYM        = 23,
    MINIMAL_SYS_ACT_KB_BACKSPACE  = 24,
    MINIMAL_SYS_ACT_KB_CLEAR      = 25,
    MINIMAL_SYS_ACT_KB_CONNECT    = 26,
    MINIMAL_SYS_ACT_FULL_CLEAN    = 30,
    MINIMAL_SYS_ACT_FONT_SCAN     = 40,
    MINIMAL_SYS_ACT_FONT_USE      = 41,
    MINIMAL_SYS_ACT_FONT_ROM_INST = 42,
    MINIMAL_SYS_ACT_FONT_ROM_CLR  = 43,
    MINIMAL_SYS_ACT_OTA_CHECK     = 50,
    MINIMAL_SYS_ACT_OTA_CONFIRM   = 51,
    MINIMAL_SYS_ACT_NOTICE_OK     = 60
} minimal_sys_action_t;

typedef struct {
    char   ssid[MINIMAL_SYS_SSID_MAX];
    int8_t rssi;
    bool   open;
} minimal_wifi_ap_t;

typedef struct {
    bool connected;
    bool scanning;
    char ssid[MINIMAL_SYS_SSID_MAX];
    char ip[20];
} minimal_wifi_status_t;

typedef struct {
    char     filename[MINIMAL_SYS_NAME_MAX];
    uint32_t size_bytes;
    bool     is_ttf;
    bool     active;
    bool     in_rom;
} minimal_font_entry_t;

typedef struct {
    bool     supported;
    bool     installed;
    uint32_t size_bytes;
    uint32_t capacity_bytes;
    char     filename[MINIMAL_SYS_NAME_MAX];
} minimal_rom_font_status_t;

typedef struct {
    bool     available;
    uint32_t size_bytes;
    char     filename[MINIMAL_SYS_NAME_MAX];
} minimal_ota_info_t;

typedef struct {
    uint8_t  brightness_pct;    /* 0..100 */
    uint8_t  warmth_pct;        /* 0..100 */
    uint8_t  refresh_profile;   /* minimal_refresh_profile_t */
    int16_t  vcom_mv;           /* positive mV magnitude, e.g. 1650 */
    uint8_t  wallpaper_index;   /* 0..2 */
    uint16_t sleep_timeout_sec; /* 60 / 180 / 300 / 600 / 0 (never) */
    uint8_t  keymap_mode;       /* minimal_keymap_mode_t */
    char     time_str[24];
    bool     time_synced;
} minimal_sys_state_t;

typedef struct {
    void *ctx;

    /* Optional launcher / quick switch hooks */
    bool      (*get_recent_book)(void *ctx, char *out_title, size_t cap);
    ikb_err_t (*open_recent_book)(void *ctx);
    ikb_err_t (*switch_to_provider)(void *ctx, const char *provider_id);

    /* Wi-Fi */
    void      (*wifi_get_status)(void *ctx, minimal_wifi_status_t *out_status);
    ikb_err_t (*wifi_scan)(void *ctx, minimal_wifi_ap_t *out_aps,
                           uint32_t max_aps, uint32_t *out_count);
    ikb_err_t (*wifi_connect)(void *ctx, const char *ssid, const char *password);
    ikb_err_t (*wifi_disconnect)(void *ctx);

    /* Transfer Center */
    bool      (*usb_msc_is_active)(void *ctx);
    ikb_err_t (*usb_msc_set_enabled)(void *ctx, bool enable);
    bool      (*http_upload_is_active)(void *ctx, char *out_url, size_t url_cap);
    ikb_err_t (*http_upload_set_enabled)(void *ctx, bool enable);

    /* Display & Frontlight */
    void      (*get_state)(void *ctx, minimal_sys_state_t *out_state);
    ikb_err_t (*set_frontlight)(void *ctx, uint8_t brightness_pct, uint8_t warmth_pct);
    ikb_err_t (*set_refresh_profile)(void *ctx, minimal_refresh_profile_t profile);
    ikb_err_t (*set_vcom_mv)(void *ctx, int16_t mv);
    ikb_err_t (*set_wallpaper_index)(void *ctx, uint8_t index);
    ikb_err_t (*request_full_clean)(void *ctx);

    /* Font Manager */
    ikb_err_t (*font_list)(void *ctx, minimal_font_entry_t *out_fonts,
                           uint32_t max_fonts, uint32_t *out_count);
    void      (*font_get_rom_status)(void *ctx, minimal_rom_font_status_t *out_rom);
    ikb_err_t (*font_select)(void *ctx, const char *filename);
    ikb_err_t (*font_install_rom)(void *ctx, const char *filename);
    ikb_err_t (*font_clear_rom)(void *ctx);

    /* Power, Keymap, Time & Local SD OTA */
    ikb_err_t (*set_sleep_timeout)(void *ctx, uint16_t timeout_sec);
    ikb_err_t (*set_keymap_mode)(void *ctx, minimal_keymap_mode_t mode);
    ikb_err_t (*sync_time)(void *ctx);
    ikb_err_t (*enter_standby)(void *ctx);
    ikb_err_t (*ota_check_sd)(void *ctx, minimal_ota_info_t *out_info);
    ikb_err_t (*ota_apply_sd)(void *ctx, const char *filename);
} minimal_sys_ops_t;

typedef struct {
    const bsp_board_profile_t *profile;
    bsp_display_caps_t         disp_caps;
    minimal_sys_ops_t          ops;
    const char                *fw_version;
} minimal_sys_cfg_t;

const ibr_provider_t *minimal_system_provider_get(void);

/* Configure defaults consumed by minimal_system_provider_get()->init(). */
void minimal_system_provider_set_config(const minimal_sys_cfg_t *cfg);

/* Reconfigure an already initialized provider instance. */
ikb_err_t minimal_system_provider_configure(void *provider_ctx,
                                            const minimal_sys_cfg_t *cfg);

/* Jump directly to the Wi-Fi screen (e.g. from pal->sys.open_network_settings). */
ikb_err_t minimal_system_provider_open_wifi(void *provider_ctx);

/* Read-only inspection helpers for diagnostics and Host verification. */
minimal_sys_page_t minimal_system_provider_current_page(const void *provider_ctx);
uint32_t           minimal_system_provider_row_count(const void *provider_ctx);
const char        *minimal_system_provider_row_title(const void *provider_ctx,
                                                     uint32_t index);
const char        *minimal_system_provider_kb_text(const void *provider_ctx);
const char        *minimal_system_provider_about_text(const void *provider_ctx);
bool               minimal_system_provider_is_shutdown_prepared(const void *provider_ctx);

#ifdef __cplusplus
}
#endif

#endif /* EINK_MINIMAL_SYSTEM_PROVIDER_H */
