#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bsp_display.h"
#include "bsp_profile.h"
#include "font_builtin.h"
#include "ibr_pal/ibr_pal.h"
#include "ibr_ui/ibr_local_provider.h"
#include "ibr_ui/ibr_shell.h"
#include "ui/minimal/minimal_system_provider.h"

/* Real board profiles compiled from components/eink_bsp/boards/<board>/board_profile.c */
extern const bsp_board_profile_t *bsp_profile_metalio_eink4_plus(void);
extern const bsp_board_profile_t *bsp_profile_metalio_eink4(void);
extern const bsp_board_profile_t *bsp_profile_generic_s3_spi_epd(void);

/* -------------------------------------------------------------------------
 * Minimal Host PAL (heap + framebuffer capture + built-in font)
 * ------------------------------------------------------------------------- */
typedef struct {
    size_t live_blocks;
    size_t total_allocs;
} host_mem_t;

static void *host_alloc(void *ctx, size_t size) {
    host_mem_t *m = (host_mem_t *)ctx;
    void *p = calloc(1u, size ? size : 1u);
    if (p != NULL && m != NULL) {
        m->live_blocks++;
        m->total_allocs++;
    }
    return p;
}

static void host_free(void *ctx, void *ptr) {
    if (ptr == NULL) {
        return;
    }
    host_mem_t *m = (host_mem_t *)ctx;
    if (m != NULL && m->live_blocks > 0u) {
        m->live_blocks--;
    }
    free(ptr);
}

static size_t host_large_free(void *ctx) {
    (void)ctx;
    return 8u * 1024u * 1024u;
}

typedef struct {
    uint16_t        width;
    uint16_t        height;
    uint8_t         gray_levels;
    ikb_pixel_fmt_t fmt;
    bool            has_touch;
    bool            has_frontlight;
    uint32_t        present_count;
    size_t          last_non_white_pixels;
    ikb_pixel_fmt_t last_fmt;
} host_disp_t;

static void host_disp_get_caps(void *ctx, ibr_display_caps_t *out) {
    const host_disp_t *d = (const host_disp_t *)ctx;
    memset(out, 0, sizeof(*out));
    out->width          = d->width;
    out->height         = d->height;
    out->gray_levels    = d->gray_levels;
    out->native_fmt     = d->fmt;
    out->has_touch      = d->has_touch;
    out->has_frontlight = d->has_frontlight;
}

static ikb_err_t host_disp_present(void *ctx, const rd_fb_t *fb, ibr_waveform_t wave) {
    (void)wave;
    host_disp_t *d = (host_disp_t *)ctx;
    assert(fb != NULL && fb->pixels != NULL);
    assert(fb->width == d->width && fb->height == d->height);
    assert(fb->fmt == d->fmt);

    size_t non_white = 0u;
    size_t bytes = (size_t)fb->stride * (size_t)fb->height;
    for (size_t i = 0u; i < bytes; i++) {
        if (fb->pixels[i] != 0xFFu) {
            non_white++;
        }
    }
    d->present_count++;
    d->last_non_white_pixels = non_white;
    d->last_fmt              = fb->fmt;
    return IKB_OK;
}

static uint64_t host_clock_us(void *ctx) {
    uint64_t *t = (uint64_t *)ctx;
    *t += 10000ull;
    return *t;
}

static int8_t host_battery(void *ctx) {
    (void)ctx;
    return 88;
}

static bool host_net_online(void *ctx) {
    const bool *online = (const bool *)ctx;
    return online != NULL && *online;
}

/* -------------------------------------------------------------------------
 * Mock Hardware/System Backend (`minimal_sys_ops_t`)
 * ------------------------------------------------------------------------- */
typedef struct {
    bool                  wifi_connected;
    char                  connected_ssid[MINIMAL_SYS_SSID_MAX];
    char                  connected_pass[MINIMAL_SYS_PASS_MAX];
    uint32_t              wifi_scan_calls;
    uint32_t              wifi_connect_calls;

    bool                  usb_msc_active;
    uint32_t              usb_msc_toggles;
    bool                  http_active;
    uint32_t              http_toggles;

    minimal_sys_state_t   state;
    uint32_t              frontlight_calls;
    uint32_t              vcom_calls;
    uint32_t              full_clean_calls;

    bool                  rom_supported;
    bool                  rom_installed;
    char                  rom_filename[MINIMAL_SYS_NAME_MAX];
    char                  selected_font[MINIMAL_SYS_NAME_MAX];
    uint32_t              font_install_calls;

    uint32_t              time_sync_calls;
    uint32_t              standby_calls;
    bool                  ota_present;
    uint32_t              ota_apply_calls;
} mock_backend_t;

static void mock_wifi_status(void *raw, minimal_wifi_status_t *out) {
    const mock_backend_t *b = (const mock_backend_t *)raw;
    memset(out, 0, sizeof(*out));
    out->connected = b->wifi_connected;
    if (b->wifi_connected) {
        strncpy(out->ssid, b->connected_ssid, sizeof(out->ssid) - 1u);
        strncpy(out->ip, "192.168.1.42", sizeof(out->ip) - 1u);
    }
}

static ikb_err_t mock_wifi_scan(void *raw, minimal_wifi_ap_t *out_aps,
                                uint32_t max_aps, uint32_t *out_count) {
    mock_backend_t *b = (mock_backend_t *)raw;
    b->wifi_scan_calls++;
    assert(max_aps >= 2u);
    memset(&out_aps[0], 0, sizeof(out_aps[0]));
    strncpy(out_aps[0].ssid, "InkBook-5G", sizeof(out_aps[0].ssid) - 1u);
    out_aps[0].rssi = -48;
    out_aps[0].open = false;

    memset(&out_aps[1], 0, sizeof(out_aps[1]));
    strncpy(out_aps[1].ssid, "Guest-Open", sizeof(out_aps[1].ssid) - 1u);
    out_aps[1].rssi = -67;
    out_aps[1].open = true;

    *out_count = 2u;
    return IKB_OK;
}

static ikb_err_t mock_wifi_connect(void *raw, const char *ssid, const char *pass) {
    mock_backend_t *b = (mock_backend_t *)raw;
    b->wifi_connect_calls++;
    b->wifi_connected = true;
    memset(b->connected_ssid, 0, sizeof(b->connected_ssid));
    memset(b->connected_pass, 0, sizeof(b->connected_pass));
    strncpy(b->connected_ssid, ssid ? ssid : "", sizeof(b->connected_ssid) - 1u);
    strncpy(b->connected_pass, pass ? pass : "", sizeof(b->connected_pass) - 1u);
    return IKB_OK;
}

static ikb_err_t mock_wifi_disconnect(void *raw) {
    mock_backend_t *b = (mock_backend_t *)raw;
    b->wifi_connected = false;
    b->connected_ssid[0] = '\0';
    return IKB_OK;
}

static bool mock_usb_is_active(void *raw) {
    return ((const mock_backend_t *)raw)->usb_msc_active;
}

static ikb_err_t mock_usb_set_enabled(void *raw, bool en) {
    mock_backend_t *b = (mock_backend_t *)raw;
    b->usb_msc_active = en;
    b->usb_msc_toggles++;
    return IKB_OK;
}

static bool mock_http_is_active(void *raw, char *out_url, size_t cap) {
    const mock_backend_t *b = (const mock_backend_t *)raw;
    if (b->http_active && out_url != NULL && cap > 0u) {
        strncpy(out_url, "http://192.168.1.42/", cap - 1u);
        out_url[cap - 1u] = '\0';
    }
    return b->http_active;
}

static ikb_err_t mock_http_set_enabled(void *raw, bool en) {
    mock_backend_t *b = (mock_backend_t *)raw;
    b->http_active = en;
    b->http_toggles++;
    return IKB_OK;
}

static void mock_get_state(void *raw, minimal_sys_state_t *out) {
    *out = ((const mock_backend_t *)raw)->state;
}

static ikb_err_t mock_set_frontlight(void *raw, uint8_t b_pct, uint8_t w_pct) {
    mock_backend_t *b = (mock_backend_t *)raw;
    b->state.brightness_pct = b_pct;
    b->state.warmth_pct     = w_pct;
    b->frontlight_calls++;
    return IKB_OK;
}

static ikb_err_t mock_set_refresh(void *raw, minimal_refresh_profile_t p) {
    ((mock_backend_t *)raw)->state.refresh_profile = (uint8_t)p;
    return IKB_OK;
}

static ikb_err_t mock_set_vcom(void *raw, int16_t mv) {
    mock_backend_t *b = (mock_backend_t *)raw;
    b->state.vcom_mv = mv;
    b->vcom_calls++;
    return IKB_OK;
}

static ikb_err_t mock_set_wallpaper(void *raw, uint8_t idx) {
    ((mock_backend_t *)raw)->state.wallpaper_index = idx;
    return IKB_OK;
}

static ikb_err_t mock_full_clean(void *raw) {
    ((mock_backend_t *)raw)->full_clean_calls++;
    return IKB_OK;
}

static ikb_err_t mock_font_list(void *raw, minimal_font_entry_t *out,
                                uint32_t max_fonts, uint32_t *out_count) {
    const mock_backend_t *b = (const mock_backend_t *)raw;
    assert(max_fonts >= 2u);
    memset(&out[0], 0, sizeof(out[0]));
    strncpy(out[0].filename, "LXGWZhenKai.ttf", sizeof(out[0].filename) - 1u);
    out[0].size_bytes = 4200u * 1024u;
    out[0].is_ttf     = true;
    out[0].in_rom     = b->rom_installed && strcmp(b->rom_filename, "LXGWZhenKai.ttf") == 0;
    out[0].active     = strcmp(b->selected_font, "LXGWZhenKai.ttf") == 0;

    memset(&out[1], 0, sizeof(out[1]));
    strncpy(out[1].filename, "SongTi_30_2.ef", sizeof(out[1].filename) - 1u);
    out[1].size_bytes = 860u * 1024u;
    out[1].is_ttf     = false;
    out[1].active     = strcmp(b->selected_font, "SongTi_30_2.ef") == 0;

    *out_count = 2u;
    return IKB_OK;
}

static void mock_font_rom_status(void *raw, minimal_rom_font_status_t *out) {
    const mock_backend_t *b = (const mock_backend_t *)raw;
    memset(out, 0, sizeof(*out));
    out->supported      = b->rom_supported;
    out->installed      = b->rom_installed;
    out->capacity_bytes = b->rom_supported ? (10u * 1024u * 1024u) : 0u;
    if (b->rom_installed) {
        out->size_bytes = 4200u * 1024u;
        strncpy(out->filename, b->rom_filename, sizeof(out->filename) - 1u);
    }
}

static ikb_err_t mock_font_select(void *raw, const char *filename) {
    mock_backend_t *b = (mock_backend_t *)raw;
    memset(b->selected_font, 0, sizeof(b->selected_font));
    strncpy(b->selected_font, filename ? filename : "", sizeof(b->selected_font) - 1u);
    return IKB_OK;
}

static ikb_err_t mock_font_install_rom(void *raw, const char *filename) {
    mock_backend_t *b = (mock_backend_t *)raw;
    if (!b->rom_supported) {
        return IKB_ERR_UNSUPPORTED;
    }
    b->rom_installed = true;
    memset(b->rom_filename, 0, sizeof(b->rom_filename));
    strncpy(b->rom_filename, filename ? filename : "", sizeof(b->rom_filename) - 1u);
    b->font_install_calls++;
    return IKB_OK;
}

static ikb_err_t mock_font_clear_rom(void *raw) {
    mock_backend_t *b = (mock_backend_t *)raw;
    b->rom_installed   = false;
    b->rom_filename[0] = '\0';
    return IKB_OK;
}

static ikb_err_t mock_set_sleep(void *raw, uint16_t sec) {
    ((mock_backend_t *)raw)->state.sleep_timeout_sec = sec;
    return IKB_OK;
}

static ikb_err_t mock_set_keymap(void *raw, minimal_keymap_mode_t m) {
    ((mock_backend_t *)raw)->state.keymap_mode = (uint8_t)m;
    return IKB_OK;
}

static ikb_err_t mock_sync_time(void *raw) {
    mock_backend_t *b = (mock_backend_t *)raw;
    b->time_sync_calls++;
    b->state.time_synced = true;
    strncpy(b->state.time_str, "2026-12-31 12:00", sizeof(b->state.time_str) - 1u);
    return IKB_OK;
}

static ikb_err_t mock_enter_standby(void *raw) {
    ((mock_backend_t *)raw)->standby_calls++;
    return IKB_OK;
}

static ikb_err_t mock_ota_check(void *raw, minimal_ota_info_t *out) {
    const mock_backend_t *b = (const mock_backend_t *)raw;
    memset(out, 0, sizeof(*out));
    out->available = b->ota_present;
    if (b->ota_present) {
        out->size_bytes = 2200u * 1024u;
        strncpy(out->filename, "firmware.bin", sizeof(out->filename) - 1u);
    }
    return IKB_OK;
}

static ikb_err_t mock_ota_apply(void *raw, const char *filename) {
    (void)filename;
    ((mock_backend_t *)raw)->ota_apply_calls++;
    return IKB_OK;
}

static void fill_mock_ops(minimal_sys_ops_t *ops, mock_backend_t *b) {
    memset(ops, 0, sizeof(*ops));
    ops->ctx                     = b;
    ops->wifi_get_status         = mock_wifi_status;
    ops->wifi_scan               = mock_wifi_scan;
    ops->wifi_connect            = mock_wifi_connect;
    ops->wifi_disconnect         = mock_wifi_disconnect;
    ops->usb_msc_is_active       = mock_usb_is_active;
    ops->usb_msc_set_enabled     = mock_usb_set_enabled;
    ops->http_upload_is_active   = mock_http_is_active;
    ops->http_upload_set_enabled = mock_http_set_enabled;
    ops->get_state               = mock_get_state;
    ops->set_frontlight          = mock_set_frontlight;
    ops->set_refresh_profile     = mock_set_refresh;
    ops->set_vcom_mv             = mock_set_vcom;
    ops->set_wallpaper_index     = mock_set_wallpaper;
    ops->request_full_clean      = mock_full_clean;
    ops->font_list               = mock_font_list;
    ops->font_get_rom_status     = mock_font_rom_status;
    ops->font_select             = mock_font_select;
    ops->font_install_rom        = mock_font_install_rom;
    ops->font_clear_rom          = mock_font_clear_rom;
    ops->set_sleep_timeout       = mock_set_sleep;
    ops->set_keymap_mode         = mock_set_keymap;
    ops->sync_time               = mock_sync_time;
    ops->enter_standby           = mock_enter_standby;
    ops->ota_check_sd            = mock_ota_check;
    ops->ota_apply_sd            = mock_ota_apply;
}

/* -------------------------------------------------------------------------
 * Navigation Helpers (driven exclusively through `ibr_shell_handle_event`)
 * ------------------------------------------------------------------------- */
static void send_key(ibr_shell_t *sh, ibr_key_t key) {
    ibr_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = IBR_EVT_KEY;
    ev.key  = key;
    bool quit = false;
    assert(ibr_shell_handle_event(sh, &ev, &quit) == IKB_OK);
    assert(!quit);
    assert(ibr_shell_present_if_needed(sh) == IKB_OK);
}

static bool has_row_containing(const void *pctx, const char *needle) {
    uint32_t cnt = minimal_system_provider_row_count(pctx);
    for (uint32_t i = 0u; i < cnt; i++) {
        const char *t = minimal_system_provider_row_title(pctx, i);
        if (t != NULL && strstr(t, needle) != NULL) {
            return true;
        }
    }
    return false;
}

static int find_row_containing(const void *pctx, const char *needle) {
    uint32_t cnt = minimal_system_provider_row_count(pctx);
    for (uint32_t i = 0u; i < cnt; i++) {
        const char *t = minimal_system_provider_row_title(pctx, i);
        if (t != NULL && strstr(t, needle) != NULL) {
            return (int)i;
        }
    }
    return -1;
}

static void select_row_by_keys(ibr_shell_t *sh, uint32_t from_idx, uint32_t target_idx) {
    while (from_idx < target_idx) {
        send_key(sh, IBR_KEY_NEXT);
        from_idx++;
    }
    while (from_idx > target_idx) {
        send_key(sh, IBR_KEY_PREV);
        from_idx--;
    }
    send_key(sh, IBR_KEY_SELECT);
}

static uint32_t kb_type_char_by_keys(ibr_shell_t *sh, const void *pctx,
                                     uint32_t cur_sel, char ch) {
    /* Cycle charset via row 1 until desired character row is visible */
    char pat[16];
    snprintf(pat, sizeof(pat), "字符: %c", ch);
    int idx = find_row_containing(pctx, pat);
    int guard = 0;
    while (idx < 0 && guard < 4) {
        select_row_by_keys(sh, cur_sel, 1u);
        cur_sel = 1u;
        idx = find_row_containing(pctx, pat);
        guard++;
    }
    assert(idx >= 0);
    select_row_by_keys(sh, cur_sel, (uint32_t)idx);
    return (uint32_t)idx;
}

static void setup_shell_for_profile(const bsp_board_profile_t *prof,
                                    const bsp_display_caps_t *dcaps,
                                    mock_backend_t *backend,
                                    host_mem_t *mem,
                                    host_disp_t *disp,
                                    uint64_t *clk,
                                    rd_builtin_font_t *bf,
                                    rd_font_t *builtin_font,
                                    ibr_shell_t **out_sh,
                                    void **out_sys_ctx) {
    memset(mem, 0, sizeof(*mem));
    memset(disp, 0, sizeof(*disp));
    disp->width          = prof->panel.width;
    disp->height         = prof->panel.height;
    disp->gray_levels    = dcaps->gray_levels;
    disp->fmt            = (dcaps->native_format == BSP_PIXFMT_I4) ? IKB_PIX_I4 : IKB_PIX_I1;
    disp->has_touch      = (prof->caps & (uint32_t)BSP_CAP_TOUCH) != 0u;
    disp->has_frontlight = (prof->caps & (uint32_t)BSP_CAP_FRONTLIGHT) != 0u;

    rd_builtin_font_init(bf, builtin_font);

    ibr_pal_t pal;
    memset(&pal, 0, sizeof(pal));
    pal.fast_alloc.alloc    = host_alloc;
    pal.fast_alloc.free     = host_free;
    pal.fast_alloc.ctx      = mem;
    pal.large_alloc.alloc   = host_alloc;
    pal.large_alloc.free    = host_free;
    pal.large_alloc.ctx     = mem;
    pal.large_free_bytes    = host_large_free;
    pal.mem_ctx             = mem;
    pal.display.get_caps    = host_disp_get_caps;
    pal.display.present     = host_disp_present;
    pal.display.ctx         = disp;
    pal.task.clock_us       = host_clock_us;
    pal.task.ctx            = clk;
    pal.sys.battery_percent = host_battery;
    pal.sys.network_online  = host_net_online;
    pal.sys.ctx             = &backend->wifi_connected;
    pal.ui_font             = *builtin_font;
    pal.book_font           = *builtin_font;

    minimal_sys_cfg_t syscfg;
    memset(&syscfg, 0, sizeof(syscfg));
    syscfg.profile    = prof;
    syscfg.disp_caps  = *dcaps;
    syscfg.fw_version = "2.0.94-minimal";
    fill_mock_ops(&syscfg.ops, backend);
    minimal_system_provider_set_config(&syscfg);

    ibr_shell_cfg_t scfg;
    ibr_shell_cfg_default(&scfg);
    scfg.pal              = &pal;
    scfg.enable_prerender = false;

    ibr_shell_t *sh = NULL;
    assert(ibr_shell_create(&sh, &scfg) == IKB_OK);

    /* Mount local_provider (index 0) + minimal_system_provider (index 1) */
    void *local_ctx = NULL;
    void *sys_ctx   = NULL;
    assert(ibr_shell_add_provider(sh, ibr_local_provider_get(), &local_ctx) == IKB_OK);
    assert(ibr_shell_add_provider(sh, minimal_system_provider_get(), &sys_ctx) == IKB_OK);
    assert(ibr_shell_provider_count(sh) == 2u);
    assert(ibr_shell_switch_provider(sh, 1u) == IKB_OK);
    assert(ibr_shell_present_if_needed(sh) == IKB_OK);

    *out_sh      = sh;
    *out_sys_ctx = sys_ctx;
}

/* -------------------------------------------------------------------------
 * Test 1: metalio-eink4-plus (684x1216 I4, full hardware capabilities)
 * ------------------------------------------------------------------------- */
static void test_profile_470_plus(void) {
    printf("[1/3] Testing metalio-eink4-plus (684x1216 I4, full caps)...\n");
    const bsp_board_profile_t *prof = bsp_profile_metalio_eink4_plus();
    assert(strcmp(prof->board_id, "metalio-eink4-plus") == 0);
    assert(prof->panel.width == 684u && prof->panel.height == 1216u);

    /* Validate ABI V2 contract directly */
    const ibr_provider_t *prov = minimal_system_provider_get();
    assert(prov->api_version == IBR_PROVIDER_API_V2);
    assert(prov->struct_size == (uint32_t)sizeof(ibr_provider_t));
    assert(prov->prepare_shutdown != NULL);
    assert(ibr_provider_validate_abi(prov) == IKB_OK);

    bsp_display_caps_t dcaps;
    memset(&dcaps, 0, sizeof(dcaps));
    dcaps.controller_name = "EPDiy";
    dcaps.native_format   = BSP_PIXFMT_I4;
    dcaps.gray_levels     = 16u;
    dcaps.supports_vcom   = true;
    dcaps.default_vcom_mv = 1650;
    dcaps.min_vcom_mv     = 1000;
    dcaps.max_vcom_mv     = 2500;

    mock_backend_t b;
    memset(&b, 0, sizeof(b));
    b.state.brightness_pct    = 40u;
    b.state.warmth_pct        = 50u;
    b.state.refresh_profile   = (uint8_t)MINIMAL_REFRESH_BALANCED;
    b.state.vcom_mv           = 1650;
    b.state.sleep_timeout_sec = 180u;
    b.rom_supported           = true;
    b.ota_present             = true;

    host_mem_t mem;
    host_disp_t disp;
    uint64_t clk = 0ull;
    rd_builtin_font_t bf;
    rd_font_t font;
    ibr_shell_t *sh = NULL;
    void *sctx      = NULL;
    setup_shell_for_profile(prof, &dcaps, &b, &mem, &disp, &clk, &bf, &font, &sh, &sctx);

    assert(disp.present_count >= 1u);
    assert(disp.last_fmt == IKB_PIX_I4);
    assert(disp.last_non_white_pixels > 500u);
    assert(has_row_containing(sctx, "显示与前光"));

    /* 1) Wi-Fi scan + Discrete Paged ASCII Keyboard typing "Pass!123" */
    int wifi_row = find_row_containing(sctx, "Wi-Fi");
    assert(wifi_row >= 0);
    select_row_by_keys(sh, 0u, (uint32_t)wifi_row);
    assert(minimal_system_provider_current_page(sctx) == MINIMAL_SYS_PAGE_WIFI_LIST);
    assert(b.wifi_scan_calls == 1u);

    int ap_row = find_row_containing(sctx, "InkBook-5G");
    assert(ap_row >= 0);
    select_row_by_keys(sh, 0u, (uint32_t)ap_row);
    assert(minimal_system_provider_current_page(sctx) == MINIMAL_SYS_PAGE_WIFI_KB);

    const char *target_pw = "Pass!123";
    uint32_t cur_sel = 0u;
    for (size_t i = 0u; target_pw[i] != '\0'; i++) {
        cur_sel = kb_type_char_by_keys(sh, sctx, cur_sel, target_pw[i]);
    }
    /* Test extra char + Backspace recovery */
    cur_sel = kb_type_char_by_keys(sh, sctx, cur_sel, 'x');
    assert(strcmp(minimal_system_provider_kb_text(sctx), "Pass!123x") == 0);
    select_row_by_keys(sh, cur_sel, 2u); /* Row 2 = Backspace */
    cur_sel = 2u;
    assert(strcmp(minimal_system_provider_kb_text(sctx), "Pass!123") == 0);

    /* Connect via Row 0 */
    select_row_by_keys(sh, cur_sel, 0u);
    assert(b.wifi_connect_calls == 1u);
    assert(strcmp(b.connected_ssid, "InkBook-5G") == 0);
    assert(strcmp(b.connected_pass, "Pass!123") == 0);
    assert(minimal_system_provider_current_page(sctx) == MINIMAL_SYS_PAGE_NOTICE);
    send_key(sh, IBR_KEY_SELECT); /* Dismiss notice -> Wi-Fi list */
    send_key(sh, IBR_KEY_BACK);   /* Back to Home */
    assert(minimal_system_provider_current_page(sctx) == MINIMAL_SYS_PAGE_HOME);

    /* 2) Transfer Center: verify BOTH USB MSC & HTTP Upload present and toggleable */
    int xfer_row = find_row_containing(sctx, "传书中心");
    assert(xfer_row >= 0);
    select_row_by_keys(sh, 0u, (uint32_t)xfer_row);
    assert(minimal_system_provider_current_page(sctx) == MINIMAL_SYS_PAGE_TRANSFER);
    assert(has_row_containing(sctx, "USB 虚拟 U 盘"));
    assert(has_row_containing(sctx, "局域网 Wi-Fi 传书"));
    select_row_by_keys(sh, 0u, 0u); /* Toggle USB MSC ON */
    assert(b.usb_msc_active && b.usb_msc_toggles == 1u);
    select_row_by_keys(sh, 0u, 1u); /* Toggle HTTP Upload ON */
    assert(b.http_active && b.http_toggles == 1u);
    assert(has_row_containing(sctx, "http://192.168.1.42/"));
    send_key(sh, IBR_KEY_BACK);

    /* 3) Display & Frontlight: verify brightness, warmth, refresh, VCOM all present */
    int disp_row = find_row_containing(sctx, "显示与前光");
    assert(disp_row >= 0);
    select_row_by_keys(sh, 0u, (uint32_t)disp_row);
    assert(has_row_containing(sctx, "前光亮度增加"));
    assert(has_row_containing(sctx, "前光色温偏暖"));
    assert(has_row_containing(sctx, "VCOM 校准 (+10 mV)"));
    int fl_up   = find_row_containing(sctx, "前光亮度增加");
    int warm_up = find_row_containing(sctx, "前光色温偏暖");
    int vcom_up = find_row_containing(sctx, "VCOM 校准 (+10 mV)");
    select_row_by_keys(sh, 0u, (uint32_t)fl_up);
    assert(b.state.brightness_pct == 50u && b.frontlight_calls == 1u);
    select_row_by_keys(sh, (uint32_t)fl_up, (uint32_t)warm_up);
    assert(b.state.warmth_pct == 60u && b.frontlight_calls == 2u);
    select_row_by_keys(sh, (uint32_t)warm_up, (uint32_t)vcom_up);
    assert(b.state.vcom_mv == 1660 && b.vcom_calls == 1u);
    send_key(sh, IBR_KEY_BACK);

    /* 4) Font Manager: browse SD fonts + trigger 10 MiB ROM install */
    int font_row = find_row_containing(sctx, "字库管理");
    assert(font_row >= 0);
    select_row_by_keys(sh, 0u, (uint32_t)font_row);
    assert(has_row_containing(sctx, "10 MiB ROM"));
    int ttf_row = find_row_containing(sctx, "LXGWZhenKai.ttf");
    assert(ttf_row >= 0);
    select_row_by_keys(sh, 0u, (uint32_t)ttf_row);
    assert(minimal_system_provider_current_page(sctx) == MINIMAL_SYS_PAGE_FONT_MODAL);
    send_key(sh, IBR_KEY_SELECT); /* Default selected modal button: 烧录至 ROM */
    assert(b.font_install_calls == 1u && b.rom_installed);
    assert(strcmp(b.rom_filename, "LXGWZhenKai.ttf") == 0);
    send_key(sh, IBR_KEY_SELECT); /* Dismiss notice */
    send_key(sh, IBR_KEY_BACK);   /* Back to Home */

    /* 4b) Local SD OTA check & confirm modal + suspend/resume cycle */
    int ota_row = find_row_containing(sctx, "本地固件升级");
    assert(ota_row >= 0);
    select_row_by_keys(sh, 0u, (uint32_t)ota_row);
    assert(minimal_system_provider_current_page(sctx) == MINIMAL_SYS_PAGE_OTA_MODAL);
    send_key(sh, IBR_KEY_SELECT); /* Confirm OTA apply */
    assert(b.ota_apply_calls == 1u);
    send_key(sh, IBR_KEY_SELECT); /* Dismiss notice -> Home */
    assert(minimal_system_provider_current_page(sctx) == MINIMAL_SYS_PAGE_HOME);

    /* Suspend & resume round-trip */
    ibr_shell_suspend(sh);
    assert(ibr_shell_resume(sh) == IKB_OK);

    /* 5) About modal: verify board ID, geometry, and third-party license summary */
    int about_row = find_row_containing(sctx, "关于与开源许可");
    assert(about_row >= 0);
    select_row_by_keys(sh, 0u, (uint32_t)about_row);
    assert(minimal_system_provider_current_page(sctx) == MINIMAL_SYS_PAGE_ABOUT);
    const char *about = minimal_system_provider_about_text(sctx);
    assert(strstr(about, "metalio-eink4-plus") != NULL);
    assert(strstr(about, "684x1216") != NULL);
    assert(strstr(about, "FreeType 2 (FTL)") != NULL);
    assert(strstr(about, "EPDiy") != NULL && strstr(about, "LGPL-3.0") != NULL);
    assert(strstr(about, "SIL OFL-1.1") != NULL);
    assert(disp.last_non_white_pixels > 500u);

    /* Clean ABI V2 prepare_shutdown + destroy -> 0 leaks */
    prov->prepare_shutdown(sctx);
    assert(minimal_system_provider_is_shutdown_prepared(sctx));
    ibr_shell_destroy(sh);
    assert(mem.live_blocks == 0u);
    printf("      PASS (I4 renders=%u, non_white=%zu, live_blocks=0)\n",
           disp.present_count, disp.last_non_white_pixels);
}

/* -------------------------------------------------------------------------
 * Test 2: metalio-eink4 (480x800 I1, no frontlight/VCOM, USB MSC present)
 * ------------------------------------------------------------------------- */
static void test_profile_397(void) {
    printf("[2/3] Testing metalio-eink4 (480x800 I1, no FL/VCOM, has USB MSC)...\n");
    const bsp_board_profile_t *prof = bsp_profile_metalio_eink4();
    assert(strcmp(prof->board_id, "metalio-eink4") == 0);
    assert(prof->panel.width == 480u && prof->panel.height == 800u);

    bsp_display_caps_t dcaps;
    memset(&dcaps, 0, sizeof(dcaps));
    dcaps.controller_name = "SSD1677";
    dcaps.native_format   = BSP_PIXFMT_I1;
    dcaps.gray_levels     = 2u;
    dcaps.supports_vcom   = false;

    mock_backend_t b;
    memset(&b, 0, sizeof(b));
    b.state.sleep_timeout_sec = 180u;

    host_mem_t mem;
    host_disp_t disp;
    uint64_t clk = 0ull;
    rd_builtin_font_t bf;
    rd_font_t font;
    ibr_shell_t *sh = NULL;
    void *sctx      = NULL;
    setup_shell_for_profile(prof, &dcaps, &b, &mem, &disp, &clk, &bf, &font, &sh, &sctx);

    assert(disp.last_fmt == IKB_PIX_I1);
    assert(disp.last_non_white_pixels > 200u);

    /* Home must NOT advertise frontlight */
    assert(!has_row_containing(sctx, "显示与前光"));
    assert(has_row_containing(sctx, "显示与刷新"));

    /* Display page: frontlight, warmth, VCOM MUST all be hidden */
    int disp_row = find_row_containing(sctx, "显示与刷新");
    assert(disp_row >= 0);
    select_row_by_keys(sh, 0u, (uint32_t)disp_row);
    assert(!has_row_containing(sctx, "前光亮度"));
    assert(!has_row_containing(sctx, "色温"));
    assert(!has_row_containing(sctx, "VCOM"));
    assert(has_row_containing(sctx, "刷新档位"));
    assert(has_row_containing(sctx, "待机/关机壁纸"));
    send_key(sh, IBR_KEY_BACK);

    /* Transfer Center: USB MSC MUST be present on metalio-eink4 */
    int xfer_row = find_row_containing(sctx, "传书中心");
    assert(xfer_row >= 0);
    select_row_by_keys(sh, 0u, (uint32_t)xfer_row);
    assert(has_row_containing(sctx, "USB 虚拟 U 盘"));
    send_key(sh, IBR_KEY_BACK);

    /* About modal: no EPDiy LGPL notice on SSD1677 board */
    int about_row = find_row_containing(sctx, "关于与开源许可");
    assert(about_row >= 0);
    select_row_by_keys(sh, 0u, (uint32_t)about_row);
    const char *about = minimal_system_provider_about_text(sctx);
    assert(strstr(about, "metalio-eink4") != NULL);
    assert(strstr(about, "480x800") != NULL);
    assert(strstr(about, "SSD1677") != NULL);
    assert(strstr(about, "EPDiy") == NULL);

    ibr_shell_destroy(sh);
    assert(mem.live_blocks == 0u);
    printf("      PASS (I1 renders=%u, non_white=%zu, live_blocks=0)\n",
           disp.present_count, disp.last_non_white_pixels);
}

/* -------------------------------------------------------------------------
 * Test 3: generic-s3-spi-epd (480x800 I1, buttons-only, no FL/VCOM/USB MSC)
 * ------------------------------------------------------------------------- */
static void test_profile_generic_buttons_only(void) {
    printf("[3/3] Testing generic-s3-spi-epd (480x800 I1, buttons-only, minimal caps)...\n");
    const bsp_board_profile_t *prof = bsp_profile_generic_s3_spi_epd();
    assert(strcmp(prof->board_id, "generic-s3-spi-epd") == 0);
    assert((prof->caps & (uint32_t)BSP_CAP_TOUCH) == 0u);
    assert((prof->caps & (uint32_t)BSP_CAP_FRONTLIGHT) == 0u);
    assert((prof->caps & (uint32_t)BSP_CAP_VCOM_CALIB) == 0u);
    assert((prof->caps & (uint32_t)BSP_CAP_USB_MSC) == 0u);

    bsp_display_caps_t dcaps;
    memset(&dcaps, 0, sizeof(dcaps));
    dcaps.controller_name = "SSD1677";
    dcaps.native_format   = BSP_PIXFMT_I1;
    dcaps.gray_levels     = 2u;
    dcaps.supports_vcom   = false;

    mock_backend_t b;
    memset(&b, 0, sizeof(b));
    b.state.sleep_timeout_sec = 60u;

    host_mem_t mem;
    host_disp_t disp;
    uint64_t clk = 0ull;
    rd_builtin_font_t bf;
    rd_font_t font;
    ibr_shell_t *sh = NULL;
    void *sctx      = NULL;
    setup_shell_for_profile(prof, &dcaps, &b, &mem, &disp, &clk, &bf, &font, &sh, &sctx);

    /* Transfer Center: USB MSC MUST be hidden! Only Wi-Fi HTTP upload remains */
    int xfer_row = find_row_containing(sctx, "传书中心");
    assert(xfer_row >= 0);
    select_row_by_keys(sh, 0u, (uint32_t)xfer_row);
    assert(!has_row_containing(sctx, "USB 虚拟 U 盘"));
    assert(has_row_containing(sctx, "局域网 Wi-Fi 传书"));
    select_row_by_keys(sh, 0u, 0u);
    assert(b.http_active && b.http_toggles == 1u);
    send_key(sh, IBR_KEY_BACK);

    /* Display: frontlight, warmth, VCOM MUST all be hidden */
    int disp_row = find_row_containing(sctx, "显示与刷新");
    assert(disp_row >= 0);
    select_row_by_keys(sh, 0u, (uint32_t)disp_row);
    assert(!has_row_containing(sctx, "前光"));
    assert(!has_row_containing(sctx, "VCOM"));
    send_key(sh, IBR_KEY_BACK);

    /* Pure buttons-only keyboard typing (zero IBR_EVT_TAP!) */
    int wifi_row = find_row_containing(sctx, "Wi-Fi");
    assert(wifi_row >= 0);
    select_row_by_keys(sh, 0u, (uint32_t)wifi_row);
    int ap_row = find_row_containing(sctx, "InkBook-5G");
    assert(ap_row >= 0);
    select_row_by_keys(sh, 0u, (uint32_t)ap_row);

    const char *btn_pw = "Ab9!";
    uint32_t cur_sel = 0u;
    for (size_t i = 0u; btn_pw[i] != '\0'; i++) {
        cur_sel = kb_type_char_by_keys(sh, sctx, cur_sel, btn_pw[i]);
    }
    assert(strcmp(minimal_system_provider_kb_text(sctx), "Ab9!") == 0);
    select_row_by_keys(sh, cur_sel, 0u);
    assert(b.wifi_connect_calls == 1u);
    assert(strcmp(b.connected_pass, "Ab9!") == 0);
    send_key(sh, IBR_KEY_SELECT);
    send_key(sh, IBR_KEY_BACK);

    /* Power & Keymap & Time Sync purely via buttons */
    int pwr_row = find_row_containing(sctx, "电源、按键与时间");
    assert(pwr_row >= 0);
    select_row_by_keys(sh, 0u, (uint32_t)pwr_row);
    select_row_by_keys(sh, 0u, 0u); /* Cycle sleep timeout 60 -> 180 */
    assert(b.state.sleep_timeout_sec == 180u);
    select_row_by_keys(sh, 0u, 1u); /* Toggle keymap -> inverted */
    assert(b.state.keymap_mode == (uint8_t)MINIMAL_KEYMAP_INVERTED);
    select_row_by_keys(sh, 1u, 2u); /* Trigger SNTP sync */
    assert(b.time_sync_calls == 1u && b.state.time_synced);
    send_key(sh, IBR_KEY_SELECT);   /* Dismiss notice */
    send_key(sh, IBR_KEY_BACK);     /* Back to Home */

    /* Provider switch purely via IBR_KEY_HOME */
    ibr_shell_stats_t st;
    send_key(sh, IBR_KEY_HOME);
    ibr_shell_get_stats(sh, &st);
    assert(st.active_provider_index == 0u);
    send_key(sh, IBR_KEY_HOME);
    ibr_shell_get_stats(sh, &st);
    assert(st.active_provider_index == 1u);

    assert(disp.last_fmt == IKB_PIX_I1);
    assert(disp.last_non_white_pixels > 200u);

    ibr_shell_destroy(sh);
    assert(mem.live_blocks == 0u);
    printf("      PASS (buttons-only I1 renders=%u, non_white=%zu, live_blocks=0)\n",
           disp.present_count, disp.last_non_white_pixels);
}

int main(void) {
    test_profile_470_plus();
    test_profile_397();
    test_profile_generic_buttons_only();
    printf("ALL MINIMAL UI HOST TESTS PASSED (3/3 profiles, 0 leaks)\n");
    return 0;
}
