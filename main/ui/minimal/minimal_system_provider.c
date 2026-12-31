#include "minimal_system_provider.h"

#include <string.h>

#define SYS_MAX_ROWS        48u
#define SYS_TITLE_CAP       72u
#define SYS_BADGE_CAP       24u
#define SYS_META_CAP        40u
#define SYS_STATUS_CAP      96u
#define SYS_MODAL_BODY_CAP  768u
#define SYS_MAX_TOOLBAR     8u
#define SYS_MAX_MODAL_BTNS  4u

typedef enum {
    ROW_NONE = 0,
    ROW_HOME_RECENT,
    ROW_HOME_WIFI,
    ROW_HOME_TRANSFER,
    ROW_HOME_DISPLAY,
    ROW_HOME_FONTS,
    ROW_HOME_POWER,
    ROW_HOME_OTA,
    ROW_HOME_ABOUT,

    ROW_WIFI_STATUS,
    ROW_WIFI_AP,

    ROW_KB_CONNECT,
    ROW_KB_CYCLE_SET,
    ROW_KB_BACKSPACE,
    ROW_KB_CHAR,

    ROW_XFER_USB_MSC,
    ROW_XFER_HTTP_TOGGLE,
    ROW_XFER_HTTP_URL,

    ROW_DISP_FL_UP,
    ROW_DISP_FL_DOWN,
    ROW_DISP_WARM_UP,
    ROW_DISP_WARM_DOWN,
    ROW_DISP_REFRESH,
    ROW_DISP_VCOM_UP,
    ROW_DISP_VCOM_DOWN,
    ROW_DISP_WALLPAPER,
    ROW_DISP_INFO,

    ROW_FONT_ROM_STATUS,
    ROW_FONT_ENTRY,

    ROW_PWR_SLEEP_TIMEOUT,
    ROW_PWR_KEYMAP,
    ROW_PWR_TIME_SYNC,
    ROW_PWR_SLEEP_NOW
} sys_row_kind_t;

typedef struct {
    sys_row_kind_t kind;
    uint32_t       arg;
    char           title[SYS_TITLE_CAP];
    char           badge[SYS_BADGE_CAP];
    char           meta[SYS_META_CAP];
} sys_row_t;

typedef struct {
    char  *buf;
    size_t cap;
    size_t len;
} sys_sb_t;

typedef struct {
    ibr_host_t                host;
    minimal_sys_cfg_t         cfg;
    bool                      suspended;
    bool                      shutting_down;

    minimal_sys_page_t        page;
    minimal_sys_page_t        notice_return_page;

    minimal_wifi_status_t     wifi_status;
    minimal_wifi_ap_t         aps[MINIMAL_SYS_MAX_APS];
    uint32_t                  ap_count;

    char                      kb_ssid[MINIMAL_SYS_SSID_MAX];
    char                      kb_pass[MINIMAL_SYS_PASS_MAX];
    uint8_t                   kb_charset; /* 0=lower, 1=upper, 2=digit, 3=symbol */

    minimal_sys_state_t       state;
    bool                      usb_msc_active;
    bool                      http_upload_active;
    char                      http_url[MINIMAL_SYS_URL_MAX];

    minimal_font_entry_t      fonts[MINIMAL_SYS_MAX_FONTS];
    uint32_t                  font_count;
    minimal_rom_font_status_t rom_font;
    uint32_t                  selected_font_idx;

    minimal_ota_info_t        ota_info;

    char                      recent_title[MINIMAL_SYS_NAME_MAX];
    bool                      has_recent;

    char                      status_text[SYS_STATUS_CAP];
    char                      modal_title[SYS_TITLE_CAP];
    char                      modal_body[SYS_MODAL_BODY_CAP];
    int32_t                   modal_progress;

    ibr_action_item_t         toolbar[SYS_MAX_TOOLBAR];
    uint8_t                   toolbar_count;
    ibr_action_item_t         modal_btns[SYS_MAX_MODAL_BTNS];
    uint8_t                   modal_btn_count;

    sys_row_t                 rows[SYS_MAX_ROWS];
    uint32_t                  row_count;
} minimal_sys_ctx_t;

static minimal_sys_cfg_t s_default_cfg;
static bool s_has_default_cfg = false;

static const char kCharsetLower[] = "abcdefghijklmnopqrstuvwxyz";
static const char kCharsetUpper[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ";
static const char kCharsetDigit[] = "0123456789";
static const char kCharsetSym[]   = "!@#$%^&*()-_=+.,:;/?~`[]{}|\\\"'<> ";

/* -------------------------------------------------------------------------
 * Tiny zero-stdio bounded string builder (< 48 B stack)
 * ------------------------------------------------------------------------- */
static void sb_init(sys_sb_t *sb, char *buf, size_t cap) {
    sb->buf = buf;
    sb->cap = cap;
    sb->len = 0u;
    if (cap > 0u) {
        buf[0] = '\0';
    }
}

static void sb_ch(sys_sb_t *sb, char c) {
    if (sb->len + 1u < sb->cap) {
        sb->buf[sb->len++] = c;
        sb->buf[sb->len]   = '\0';
    }
}

static void sb_str(sys_sb_t *sb, const char *s) {
    if (s == NULL) {
        return;
    }
    while (*s != '\0' && sb->len + 1u < sb->cap) {
        sb->buf[sb->len++] = *s++;
    }
    if (sb->cap > 0u) {
        sb->buf[sb->len] = '\0';
    }
}

static void sb_u32(sys_sb_t *sb, uint32_t v) {
    char tmp[12];
    size_t n = 0u;
    if (v == 0u) {
        sb_ch(sb, '0');
        return;
    }
    while (v > 0u && n < sizeof(tmp)) {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    while (n > 0u) {
        sb_ch(sb, tmp[--n]);
    }
}

static void sb_i32(sys_sb_t *sb, int32_t v) {
    if (v < 0) {
        sb_ch(sb, '-');
        uint32_t mag = (uint32_t)(-(v + 1)) + 1u;
        sb_u32(sb, mag);
        return;
    }
    sb_u32(sb, (uint32_t)v);
}

static void copy_str(char *dst, size_t cap, const char *src) {
    sys_sb_t sb;
    sb_init(&sb, dst, cap);
    sb_str(&sb, src);
}

/* -------------------------------------------------------------------------
 * Hardware capability queries (pure C11, zero board macros)
 * ------------------------------------------------------------------------- */
static bool sys_has_cap(const minimal_sys_ctx_t *ctx, bsp_cap_flags_t cap) {
    return ctx != NULL && ctx->cfg.profile != NULL
        && ((ctx->cfg.profile->caps & (uint32_t)cap) != 0u);
}

static bool sys_has_frontlight(const minimal_sys_ctx_t *ctx) {
    return sys_has_cap(ctx, BSP_CAP_FRONTLIGHT);
}

static bool sys_has_frontlight_warm(const minimal_sys_ctx_t *ctx) {
    return sys_has_cap(ctx, BSP_CAP_FRONTLIGHT)
        && sys_has_cap(ctx, BSP_CAP_FRONTLIGHT_WARM);
}

static bool sys_has_vcom(const minimal_sys_ctx_t *ctx) {
    return sys_has_cap(ctx, BSP_CAP_VCOM_CALIB)
        && ctx->cfg.disp_caps.supports_vcom;
}

static bool sys_has_usb_msc(const minimal_sys_ctx_t *ctx) {
    return sys_has_cap(ctx, BSP_CAP_USB_MSC);
}

static bool sys_has_sd(const minimal_sys_ctx_t *ctx) {
    return sys_has_cap(ctx, BSP_CAP_SD_CARD);
}

static bool sys_is_epdiy(const minimal_sys_ctx_t *ctx) {
    return ctx != NULL
        && ctx->cfg.disp_caps.controller_name != NULL
        && strcmp(ctx->cfg.disp_caps.controller_name, "EPDiy") == 0;
}

static const char *refresh_profile_label(uint8_t profile) {
    switch (profile) {
        case (uint8_t)MINIMAL_REFRESH_FAST:     return "极速";
        case (uint8_t)MINIMAL_REFRESH_BALANCED: return "均衡";
        case (uint8_t)MINIMAL_REFRESH_CLEAR:    return "清晰";
        default:                                return "均衡";
    }
}

static const char *wallpaper_label(uint8_t idx) {
    switch (idx % 3u) {
        case 0u: return "极简时钟";
        case 1u: return "书籍封面";
        default: return "纯白留白";
    }
}

static const char *sleep_timeout_label(uint16_t sec) {
    switch (sec) {
        case 60u:  return "1 分钟";
        case 180u: return "3 分钟";
        case 300u: return "5 分钟";
        case 600u: return "10 分钟";
        case 0u:   return "从不";
        default:   return "3 分钟";
    }
}

static const char *kb_charset_chars(uint8_t set_idx, size_t *out_len) {
    const char *s = kCharsetLower;
    switch (set_idx % 4u) {
        case 0u: s = kCharsetLower; break;
        case 1u: s = kCharsetUpper; break;
        case 2u: s = kCharsetDigit; break;
        default: s = kCharsetSym;   break;
    }
    if (out_len != NULL) {
        *out_len = strlen(s);
    }
    return s;
}

static const char *kb_charset_name(uint8_t set_idx) {
    switch (set_idx % 4u) {
        case 0u: return "小写";
        case 1u: return "大写";
        case 2u: return "数字";
        default: return "符号";
    }
}

/* -------------------------------------------------------------------------
 * State synchronization with backend ops
 * ------------------------------------------------------------------------- */
static void sys_sync_backend_state(minimal_sys_ctx_t *ctx) {
    if (ctx == NULL) {
        return;
    }
    if (ctx->cfg.ops.get_recent_book != NULL) {
        ctx->recent_title[0] = '\0';
        ctx->has_recent = ctx->cfg.ops.get_recent_book(
            ctx->cfg.ops.ctx, ctx->recent_title, sizeof(ctx->recent_title));
    } else {
        ctx->has_recent = false;
    }

    if (ctx->cfg.ops.wifi_get_status != NULL) {
        memset(&ctx->wifi_status, 0, sizeof(ctx->wifi_status));
        ctx->cfg.ops.wifi_get_status(ctx->cfg.ops.ctx, &ctx->wifi_status);
    }
    if (ctx->cfg.ops.get_state != NULL) {
        ctx->cfg.ops.get_state(ctx->cfg.ops.ctx, &ctx->state);
    }
    if (sys_has_usb_msc(ctx) && ctx->cfg.ops.usb_msc_is_active != NULL) {
        ctx->usb_msc_active = ctx->cfg.ops.usb_msc_is_active(ctx->cfg.ops.ctx);
    } else {
        ctx->usb_msc_active = false;
    }
    if (ctx->cfg.ops.http_upload_is_active != NULL) {
        ctx->http_url[0] = '\0';
        ctx->http_upload_active = ctx->cfg.ops.http_upload_is_active(
            ctx->cfg.ops.ctx, ctx->http_url, sizeof(ctx->http_url));
    } else {
        ctx->http_upload_active = false;
    }
    if (ctx->cfg.ops.font_get_rom_status != NULL) {
        memset(&ctx->rom_font, 0, sizeof(ctx->rom_font));
        ctx->cfg.ops.font_get_rom_status(ctx->cfg.ops.ctx, &ctx->rom_font);
    }
}

static void sys_request_redraw(minimal_sys_ctx_t *ctx) {
    if (ctx != NULL && ctx->host.request_redraw != NULL) {
        ctx->host.request_redraw(ctx->host.host_ctx);
    }
}

static sys_row_t *push_row(minimal_sys_ctx_t *ctx, sys_row_kind_t kind, uint32_t arg,
                           const char *title, const char *badge, const char *meta) {
    if (ctx == NULL || ctx->row_count >= SYS_MAX_ROWS) {
        return NULL;
    }
    sys_row_t *r = &ctx->rows[ctx->row_count++];
    memset(r, 0, sizeof(*r));
    r->kind = kind;
    r->arg  = arg;
    copy_str(r->title, sizeof(r->title), title);
    copy_str(r->badge, sizeof(r->badge), badge);
    copy_str(r->meta, sizeof(r->meta), meta);
    return r;
}

static void push_toolbar(minimal_sys_ctx_t *ctx, uint32_t id,
                         const char *label, bool selected) {
    if (ctx == NULL || ctx->toolbar_count >= SYS_MAX_TOOLBAR) {
        return;
    }
    ibr_action_item_t *it = &ctx->toolbar[ctx->toolbar_count++];
    it->action_id = id;
    it->label     = label;
    it->selected  = selected;
}

static void push_modal_btn(minimal_sys_ctx_t *ctx, uint32_t id,
                           const char *label, bool selected) {
    if (ctx == NULL || ctx->modal_btn_count >= SYS_MAX_MODAL_BTNS) {
        return;
    }
    ibr_action_item_t *it = &ctx->modal_btns[ctx->modal_btn_count++];
    it->action_id = id;
    it->label     = label;
    it->selected  = selected;
}

static void open_notice(minimal_sys_ctx_t *ctx, minimal_sys_page_t ret_page,
                        const char *title, const char *body) {
    ctx->notice_return_page = ret_page;
    ctx->page               = MINIMAL_SYS_PAGE_NOTICE;
    copy_str(ctx->modal_title, sizeof(ctx->modal_title), title);
    copy_str(ctx->modal_body, sizeof(ctx->modal_body), body);
    ctx->modal_progress     = -1;
    sys_request_redraw(ctx);
}

/* -------------------------------------------------------------------------
 * Dynamic view builders (strictly capability-driven, zero board macros)
 * ------------------------------------------------------------------------- */
static void build_home_rows(minimal_sys_ctx_t *ctx) {
    sys_sb_t sb;
    ctx->row_count     = 0u;
    ctx->toolbar_count = 0u;

    push_toolbar(ctx, (uint32_t)MINIMAL_SYS_ACT_SLEEP, "待机", false);
    push_toolbar(ctx, (uint32_t)MINIMAL_SYS_ACT_REFRESH, "刷新", false);

    if (ctx->has_recent && ctx->recent_title[0] != '\0') {
        sys_row_t *r = push_row(ctx, ROW_HOME_RECENT, 0u, "", "最近", "直达");
        if (r != NULL) {
            sb_init(&sb, r->title, sizeof(r->title));
            sb_str(&sb, "继续阅读: ");
            sb_str(&sb, ctx->recent_title);
        }
    }

    push_row(ctx, ROW_HOME_WIFI, 0u, "Wi-Fi 与网络",
             ctx->wifi_status.connected ? "已连" : "未连",
             ctx->wifi_status.connected ? ctx->wifi_status.ssid : "扫描热点");

    push_row(ctx, ROW_HOME_TRANSFER, 0u, "传书中心",
             (ctx->usb_msc_active || ctx->http_upload_active) ? "运行" : "",
             sys_has_usb_msc(ctx) ? "USB / Wi-Fi" : "Wi-Fi 传书");

    {
        const char *disp_title = sys_has_frontlight(ctx) ? "显示与前光" : "显示与刷新";
        sys_row_t *r = push_row(ctx, ROW_HOME_DISPLAY, 0u, disp_title,
                                refresh_profile_label(ctx->state.refresh_profile), "");
        if (r != NULL) {
            sb_init(&sb, r->meta, sizeof(r->meta));
            if (sys_has_frontlight(ctx)) {
                sb_str(&sb, "前光 ");
                sb_u32(&sb, (uint32_t)ctx->state.brightness_pct);
                sb_ch(&sb, '%');
            } else {
                sb_str(&sb, (ctx->cfg.disp_caps.gray_levels > 2u) ? "16灰阶" : "单色快刷");
            }
        }
    }

    if (sys_has_sd(ctx) || ctx->rom_font.supported) {
        const char *font_meta = ctx->rom_font.installed
                              ? ctx->rom_font.filename
                              : (ctx->rom_font.supported ? "可烧录ROM" : "SD 字库");
        push_row(ctx, ROW_HOME_FONTS, 0u, "字库管理",
                 ctx->rom_font.installed ? "ROM" : "", font_meta);
    }

    push_row(ctx, ROW_HOME_POWER, 0u, "电源、按键与时间",
             sleep_timeout_label(ctx->state.sleep_timeout_sec),
             ctx->state.time_str[0] != '\0' ? ctx->state.time_str : "时间同步");

    if (sys_has_sd(ctx)) {
        push_row(ctx, ROW_HOME_OTA, 0u, "本地固件升级", "", "SD .bin");
    }

    push_row(ctx, ROW_HOME_ABOUT, 0u, "关于与开源许可", "",
             (ctx->cfg.profile != NULL && ctx->cfg.profile->board_id != NULL)
             ? ctx->cfg.profile->board_id : "eink-bsp");

    sb_init(&sb, ctx->status_text, sizeof(ctx->status_text));
    if (ctx->cfg.profile != NULL && ctx->cfg.profile->panel.width > 0u) {
        sb_u32(&sb, (uint32_t)ctx->cfg.profile->panel.width);
        sb_ch(&sb, 'x');
        sb_u32(&sb, (uint32_t)ctx->cfg.profile->panel.height);
    }
}

static void build_wifi_list_rows(minimal_sys_ctx_t *ctx) {
    sys_sb_t sb;
    ctx->row_count     = 0u;
    ctx->toolbar_count = 0u;

    push_toolbar(ctx, (uint32_t)MINIMAL_SYS_ACT_WIFI_SCAN, "扫描", false);
    if (ctx->wifi_status.connected) {
        push_toolbar(ctx, (uint32_t)MINIMAL_SYS_ACT_WIFI_DISCONN, "断开", false);
    }
    push_toolbar(ctx, (uint32_t)MINIMAL_SYS_ACT_BACK, "返回", false);

    {
        sys_row_t *r = push_row(ctx, ROW_WIFI_STATUS, 0u, "", "", "");
        if (r != NULL) {
            sb_init(&sb, r->title, sizeof(r->title));
            if (ctx->wifi_status.connected) {
                sb_str(&sb, "已连接: ");
                sb_str(&sb, ctx->wifi_status.ssid);
                copy_str(r->badge, sizeof(r->badge), "在线");
                copy_str(r->meta, sizeof(r->meta), ctx->wifi_status.ip);
            } else {
                sb_str(&sb, "未连接网络 (点击重新扫描)");
                copy_str(r->badge, sizeof(r->badge), "离线");
                copy_str(r->meta, sizeof(r->meta), "扫描");
            }
        }
    }

    for (uint32_t i = 0u; i < ctx->ap_count && i < MINIMAL_SYS_MAX_APS; i++) {
        const minimal_wifi_ap_t *ap = &ctx->aps[i];
        sys_row_t *r = push_row(ctx, ROW_WIFI_AP, i, ap->ssid,
                                ap->open ? "开放" : "加密", "");
        if (r != NULL) {
            sb_init(&sb, r->meta, sizeof(r->meta));
            sb_i32(&sb, (int32_t)ap->rssi);
            sb_str(&sb, " dBm");
        }
    }

    sb_init(&sb, ctx->status_text, sizeof(ctx->status_text));
    sb_str(&sb, "热点 ");
    sb_u32(&sb, ctx->ap_count);
}

static void build_wifi_kb_rows(minimal_sys_ctx_t *ctx) {
    sys_sb_t sb;
    ctx->row_count     = 0u;
    ctx->toolbar_count = 0u;

    push_toolbar(ctx, (uint32_t)MINIMAL_SYS_ACT_KB_LOWER, "a-z", ctx->kb_charset == 0u);
    push_toolbar(ctx, (uint32_t)MINIMAL_SYS_ACT_KB_UPPER, "A-Z", ctx->kb_charset == 1u);
    push_toolbar(ctx, (uint32_t)MINIMAL_SYS_ACT_KB_DIGIT, "0-9", ctx->kb_charset == 2u);
    push_toolbar(ctx, (uint32_t)MINIMAL_SYS_ACT_KB_SYM,   "!@#", ctx->kb_charset == 3u);
    push_toolbar(ctx, (uint32_t)MINIMAL_SYS_ACT_KB_BACKSPACE, "退格", false);
    push_toolbar(ctx, (uint32_t)MINIMAL_SYS_ACT_KB_CLEAR,     "清空", false);
    push_toolbar(ctx, (uint32_t)MINIMAL_SYS_ACT_KB_CONNECT,   "连接", false);

    /* Row 0: Connect directly (shows SSID + current input) */
    {
        sys_row_t *r = push_row(ctx, ROW_KB_CONNECT, 0u, "", "连接", "");
        if (r != NULL) {
            sb_init(&sb, r->title, sizeof(r->title));
            sb_str(&sb, "确认连接: ");
            sb_str(&sb, ctx->kb_ssid);
            copy_str(r->meta, sizeof(r->meta),
                     ctx->kb_pass[0] != '\0' ? ctx->kb_pass : "(空密码)");
        }
    }

    /* Row 1: Cycle charset page (buttons-only friendly, no MENU key required) */
    push_row(ctx, ROW_KB_CYCLE_SET, 0u, "切换字符页",
             kb_charset_name(ctx->kb_charset), "下一组");

    /* Row 2: Backspace */
    push_row(ctx, ROW_KB_BACKSPACE, 0u, "退格删除", "", "删除末位");

    /* Rows 3..: Discrete characters in active charset */
    size_t clen = 0u;
    const char *chars = kb_charset_chars(ctx->kb_charset, &clen);
    const char *set_lbl = kb_charset_name(ctx->kb_charset);
    for (size_t i = 0u; i < clen && ctx->row_count < SYS_MAX_ROWS; i++) {
        char ch = chars[i];
        sys_row_t *r = push_row(ctx, ROW_KB_CHAR, (uint32_t)(unsigned char)ch,
                                "", set_lbl, "输入");
        if (r != NULL) {
            sb_init(&sb, r->title, sizeof(r->title));
            sb_str(&sb, "字符: ");
            if (ch == ' ') {
                sb_str(&sb, "[空格]");
            } else {
                sb_ch(&sb, ch);
            }
        }
    }

    sb_init(&sb, ctx->status_text, sizeof(ctx->status_text));
    sb_ch(&sb, '[');
    sb_str(&sb, ctx->kb_pass[0] != '\0' ? ctx->kb_pass : "空");
    sb_ch(&sb, ']');
}

static void build_transfer_rows(minimal_sys_ctx_t *ctx) {
    ctx->row_count     = 0u;
    ctx->toolbar_count = 0u;

    push_toolbar(ctx, (uint32_t)MINIMAL_SYS_ACT_REFRESH, "刷新", false);
    push_toolbar(ctx, (uint32_t)MINIMAL_SYS_ACT_BACK, "返回", false);

    if (sys_has_usb_msc(ctx)) {
        push_row(ctx, ROW_XFER_USB_MSC, 0u, "USB 虚拟 U 盘",
                 ctx->usb_msc_active ? "已开启" : "已关闭",
                 ctx->usb_msc_active ? "点击关闭" : "点击开启");
    }

    push_row(ctx, ROW_XFER_HTTP_TOGGLE, 0u, "局域网 Wi-Fi 传书",
             ctx->http_upload_active ? "运行中" : "已停止",
             ctx->http_upload_active ? "点击停止" : "点击启动");

    if (ctx->http_upload_active && ctx->http_url[0] != '\0') {
        sys_sb_t sb;
        sys_row_t *r = push_row(ctx, ROW_XFER_HTTP_URL, 0u, "", "HTTP", ".ikb/.ttf");
        if (r != NULL) {
            sb_init(&sb, r->title, sizeof(r->title));
            sb_str(&sb, "地址: ");
            sb_str(&sb, ctx->http_url);
        }
    }

    copy_str(ctx->status_text, sizeof(ctx->status_text),
             sys_has_usb_msc(ctx) ? "USB / HTTP" : "HTTP 传书");
}

static void build_display_rows(minimal_sys_ctx_t *ctx) {
    sys_sb_t sb;
    ctx->row_count     = 0u;
    ctx->toolbar_count = 0u;

    push_toolbar(ctx, (uint32_t)MINIMAL_SYS_ACT_FULL_CLEAN, "全刷清屏", false);
    push_toolbar(ctx, (uint32_t)MINIMAL_SYS_ACT_BACK, "返回", false);

    if (sys_has_frontlight(ctx)) {
        sys_row_t *up = push_row(ctx, ROW_DISP_FL_UP, 0u, "前光亮度增加 (+10%)", "", "");
        sys_row_t *dn = push_row(ctx, ROW_DISP_FL_DOWN, 0u, "前光亮度降低 (-10%)", "", "");
        if (up != NULL) {
            sb_init(&sb, up->meta, sizeof(up->meta));
            sb_u32(&sb, (uint32_t)ctx->state.brightness_pct);
            sb_ch(&sb, '%');
        }
        if (dn != NULL) {
            copy_str(dn->meta, sizeof(dn->meta), up != NULL ? up->meta : "");
        }
    }

    if (sys_has_frontlight_warm(ctx)) {
        sys_row_t *wu = push_row(ctx, ROW_DISP_WARM_UP, 0u, "前光色温偏暖 (+10%)", "", "");
        sys_row_t *wd = push_row(ctx, ROW_DISP_WARM_DOWN, 0u, "前光色温偏冷 (-10%)", "", "");
        if (wu != NULL) {
            sb_init(&sb, wu->meta, sizeof(wu->meta));
            sb_u32(&sb, (uint32_t)ctx->state.warmth_pct);
            sb_ch(&sb, '%');
        }
        if (wd != NULL) {
            copy_str(wd->meta, sizeof(wd->meta), wu != NULL ? wu->meta : "");
        }
    }

    push_row(ctx, ROW_DISP_REFRESH, 0u, "刷新档位",
             refresh_profile_label(ctx->state.refresh_profile), "切换");

    if (sys_has_vcom(ctx)) {
        sys_row_t *vu = push_row(ctx, ROW_DISP_VCOM_UP, 0u, "VCOM 校准 (+10 mV)", "", "");
        sys_row_t *vd = push_row(ctx, ROW_DISP_VCOM_DOWN, 0u, "VCOM 校准 (-10 mV)", "", "");
        if (vu != NULL) {
            sb_init(&sb, vu->meta, sizeof(vu->meta));
            sb_ch(&sb, '-');
            sb_i32(&sb, (int32_t)ctx->state.vcom_mv);
            sb_str(&sb, " mV");
        }
        if (vd != NULL) {
            copy_str(vd->meta, sizeof(vd->meta), vu != NULL ? vu->meta : "");
        }
    }

    push_row(ctx, ROW_DISP_WALLPAPER, 0u, "待机/关机壁纸",
             wallpaper_label(ctx->state.wallpaper_index), "切换");

    {
        sys_row_t *info = push_row(ctx, ROW_DISP_INFO, 0u, "面板规格", "", "");
        if (info != NULL) {
            sb_init(&sb, info->meta, sizeof(info->meta));
            if (ctx->cfg.profile != NULL) {
                sb_u32(&sb, (uint32_t)ctx->cfg.profile->panel.width);
                sb_ch(&sb, 'x');
                sb_u32(&sb, (uint32_t)ctx->cfg.profile->panel.height);
                sb_ch(&sb, ' ');
            }
            sb_str(&sb, (ctx->cfg.disp_caps.native_format == BSP_PIXFMT_I4) ? "I4" : "I1");
            if (ctx->cfg.disp_caps.controller_name != NULL) {
                sb_ch(&sb, ' ');
                sb_str(&sb, ctx->cfg.disp_caps.controller_name);
            }
        }
    }

    copy_str(ctx->status_text, sizeof(ctx->status_text),
             refresh_profile_label(ctx->state.refresh_profile));
}

static void build_font_rows(minimal_sys_ctx_t *ctx) {
    sys_sb_t sb;
    ctx->row_count     = 0u;
    ctx->toolbar_count = 0u;

    push_toolbar(ctx, (uint32_t)MINIMAL_SYS_ACT_FONT_SCAN, "扫描字库", false);
    if (ctx->rom_font.supported && ctx->rom_font.installed) {
        push_toolbar(ctx, (uint32_t)MINIMAL_SYS_ACT_FONT_ROM_CLR, "清除ROM", false);
    }
    push_toolbar(ctx, (uint32_t)MINIMAL_SYS_ACT_BACK, "返回", false);

    if (ctx->rom_font.supported) {
        push_row(ctx, ROW_FONT_ROM_STATUS, 0u, "10 MiB ROM 字库槽 (user_font)",
                 ctx->rom_font.installed ? "已烧录" : "空槽",
                 ctx->rom_font.installed ? ctx->rom_font.filename : "未安装");
    }

    for (uint32_t i = 0u; i < ctx->font_count && i < MINIMAL_SYS_MAX_FONTS; i++) {
        const minimal_font_entry_t *fe = &ctx->fonts[i];
        sys_row_t *r = push_row(ctx, ROW_FONT_ENTRY, i, fe->filename,
                                fe->is_ttf ? "TTF" : "EF", "");
        if (r != NULL) {
            if (fe->active) {
                copy_str(r->meta, sizeof(r->meta), "当前使用");
            } else if (fe->in_rom) {
                copy_str(r->meta, sizeof(r->meta), "已在ROM");
            } else {
                sb_init(&sb, r->meta, sizeof(r->meta));
                sb_u32(&sb, (fe->size_bytes + 1023u) / 1024u);
                sb_str(&sb, " KB");
            }
        }
    }

    sb_init(&sb, ctx->status_text, sizeof(ctx->status_text));
    sb_str(&sb, "共 ");
    sb_u32(&sb, ctx->font_count);
    sb_str(&sb, " 个");
}

static void build_power_rows(minimal_sys_ctx_t *ctx) {
    ctx->row_count     = 0u;
    ctx->toolbar_count = 0u;

    push_toolbar(ctx, (uint32_t)MINIMAL_SYS_ACT_SLEEP, "立即待机", false);
    push_toolbar(ctx, (uint32_t)MINIMAL_SYS_ACT_BACK, "返回", false);

    push_row(ctx, ROW_PWR_SLEEP_TIMEOUT, 0u, "无操作自动待机",
             sleep_timeout_label(ctx->state.sleep_timeout_sec), "切换");

    push_row(ctx, ROW_PWR_KEYMAP, 0u, "翻页按键方向",
             (ctx->state.keymap_mode == (uint8_t)MINIMAL_KEYMAP_INVERTED)
             ? "左手翻转" : "默认方向",
             "切换");

    push_row(ctx, ROW_PWR_TIME_SYNC, 0u, "网络时间同步 (SNTP)",
             ctx->state.time_synced ? "已同步" : "未同步",
             ctx->state.time_str[0] != '\0' ? ctx->state.time_str : "同步");

    push_row(ctx, ROW_PWR_SLEEP_NOW, 0u, "立即进入待机", "", "浅睡");

    copy_str(ctx->status_text, sizeof(ctx->status_text),
             sleep_timeout_label(ctx->state.sleep_timeout_sec));
}

static void build_about_modal(minimal_sys_ctx_t *ctx) {
    sys_sb_t sb;
    copy_str(ctx->modal_title, sizeof(ctx->modal_title), "关于与开源许可");
    ctx->modal_progress  = -1;
    ctx->modal_btn_count = 0u;
    push_modal_btn(ctx, (uint32_t)MINIMAL_SYS_ACT_BACK, "返回", true);

    sb_init(&sb, ctx->modal_body, sizeof(ctx->modal_body));
    sb_str(&sb, "设备标识: ");
    sb_str(&sb, (ctx->cfg.profile != NULL && ctx->cfg.profile->board_id != NULL)
           ? ctx->cfg.profile->board_id : "unknown");
    sb_str(&sb, "\n固件版本: ");
    sb_str(&sb, (ctx->cfg.fw_version != NULL && ctx->cfg.fw_version[0] != '\0')
           ? ctx->cfg.fw_version : "0.0.0");
    sb_str(&sb, " (Zero-LVGL Minimal UI)\n面板: ");
    if (ctx->cfg.profile != NULL) {
        sb_u32(&sb, (uint32_t)ctx->cfg.profile->panel.width);
        sb_ch(&sb, 'x');
        sb_u32(&sb, (uint32_t)ctx->cfg.profile->panel.height);
        sb_ch(&sb, ' ');
    }
    sb_str(&sb, (ctx->cfg.disp_caps.native_format == BSP_PIXFMT_I4) ? "I4 " : "I1 ");
    sb_u32(&sb, (uint32_t)(ctx->cfg.disp_caps.gray_levels > 0u
                           ? ctx->cfg.disp_caps.gray_levels : 2u));
    sb_str(&sb, "灰阶 ");
    sb_str(&sb, ctx->cfg.disp_caps.controller_name != NULL
           ? ctx->cfg.disp_caps.controller_name : "EPD");

    sb_str(&sb, "\n\n第三方开源许可摘要 (THIRD_PARTY_LICENSES):\n");
    sb_str(&sb, "- FreeType 2 (FTL): (C) The FreeType Project\n");
    if (sys_is_epdiy(ctx)) {
        sb_str(&sb, "- EPDiy 并行屏驱: LGPL-3.0 (Scheme B non-LTO)\n");
    }
    sb_str(&sb, "- 字体: LXGW ZhenKai / Noto Emoji (SIL OFL-1.1), Latin Modern Math (GFL)\n");
    sb_str(&sb, "- 基础库: ESP-IDF (Apache-2.0), esp_new_jpeg (Espressif MIT), zlib/cJSON (MIT)");
}

static void build_ota_modal(minimal_sys_ctx_t *ctx) {
    sys_sb_t sb;
    copy_str(ctx->modal_title, sizeof(ctx->modal_title), "本地 SD 固件升级");
    ctx->modal_progress  = -1;
    ctx->modal_btn_count = 0u;

    sb_init(&sb, ctx->modal_body, sizeof(ctx->modal_body));
    if (ctx->ota_info.available && ctx->ota_info.filename[0] != '\0') {
        sb_str(&sb, "检测到 SD 固件镜像:\n");
        sb_str(&sb, ctx->ota_info.filename);
        sb_str(&sb, "\n大小: ");
        sb_u32(&sb, (ctx->ota_info.size_bytes + 1023u) / 1024u);
        sb_str(&sb, " KB\n\n升级期间请勿断电或拔出 SD 卡。确认立即写入 OTA 分区？");
        push_modal_btn(ctx, (uint32_t)MINIMAL_SYS_ACT_OTA_CONFIRM, "确认升级", true);
        push_modal_btn(ctx, (uint32_t)MINIMAL_SYS_ACT_BACK, "取消", false);
    } else {
        sb_str(&sb, "未在 SD 卡根目录发现有效的 .bin 固件文件。\n请放入固件镜像后点击重新检测。");
        push_modal_btn(ctx, (uint32_t)MINIMAL_SYS_ACT_OTA_CHECK, "重新检测", true);
        push_modal_btn(ctx, (uint32_t)MINIMAL_SYS_ACT_BACK, "返回", false);
    }
}

static void build_font_action_modal(minimal_sys_ctx_t *ctx) {
    sys_sb_t sb;
    copy_str(ctx->modal_title, sizeof(ctx->modal_title), "字库操作");
    ctx->modal_progress  = -1;
    ctx->modal_btn_count = 0u;

    const char *fname = (ctx->selected_font_idx < ctx->font_count)
                      ? ctx->fonts[ctx->selected_font_idx].filename : "";
    uint32_t fsize = (ctx->selected_font_idx < ctx->font_count)
                   ? ctx->fonts[ctx->selected_font_idx].size_bytes : 0u;

    sb_init(&sb, ctx->modal_body, sizeof(ctx->modal_body));
    sb_str(&sb, "字体文件: ");
    sb_str(&sb, fname);
    sb_str(&sb, "\n文件大小: ");
    sb_u32(&sb, (fsize + 1023u) / 1024u);
    sb_str(&sb, " KB\n\n可设为当前阅读字体，或烧录至 10 MiB user_font ROM 分区实现零拷贝 XIP 加载。");

    push_modal_btn(ctx, (uint32_t)MINIMAL_SYS_ACT_FONT_USE, "设为阅读字体", false);
    if (ctx->rom_font.supported) {
        push_modal_btn(ctx, (uint32_t)MINIMAL_SYS_ACT_FONT_ROM_INST, "烧录至 ROM", true);
    }
    push_modal_btn(ctx, (uint32_t)MINIMAL_SYS_ACT_BACK, "返回", false);
}

static void rebuild_current_view(minimal_sys_ctx_t *ctx) {
    if (ctx == NULL) {
        return;
    }
    sys_sync_backend_state(ctx);
    switch (ctx->page) {
        case MINIMAL_SYS_PAGE_HOME:
            build_home_rows(ctx);
            break;
        case MINIMAL_SYS_PAGE_WIFI_LIST:
            build_wifi_list_rows(ctx);
            break;
        case MINIMAL_SYS_PAGE_WIFI_KB:
            build_wifi_kb_rows(ctx);
            break;
        case MINIMAL_SYS_PAGE_TRANSFER:
            build_transfer_rows(ctx);
            break;
        case MINIMAL_SYS_PAGE_DISPLAY:
            build_display_rows(ctx);
            break;
        case MINIMAL_SYS_PAGE_FONTS:
            build_font_rows(ctx);
            break;
        case MINIMAL_SYS_PAGE_FONT_MODAL:
            build_font_action_modal(ctx);
            break;
        case MINIMAL_SYS_PAGE_POWER:
            build_power_rows(ctx);
            break;
        case MINIMAL_SYS_PAGE_OTA_MODAL:
            build_ota_modal(ctx);
            break;
        case MINIMAL_SYS_PAGE_ABOUT:
            build_about_modal(ctx);
            break;
        case MINIMAL_SYS_PAGE_NOTICE:
            ctx->modal_btn_count = 0u;
            push_modal_btn(ctx, (uint32_t)MINIMAL_SYS_ACT_NOTICE_OK, "确定", true);
            break;
        default:
            ctx->page = MINIMAL_SYS_PAGE_HOME;
            build_home_rows(ctx);
            break;
    }
}

/* -------------------------------------------------------------------------
 * Actions & helper triggers
 * ------------------------------------------------------------------------- */
static void trigger_wifi_scan(minimal_sys_ctx_t *ctx) {
    ctx->ap_count = 0u;
    if (ctx->cfg.ops.wifi_scan != NULL) {
        uint32_t cnt = 0u;
        if (ctx->cfg.ops.wifi_scan(ctx->cfg.ops.ctx, ctx->aps,
                                   MINIMAL_SYS_MAX_APS, &cnt) == IKB_OK) {
            ctx->ap_count = (cnt <= MINIMAL_SYS_MAX_APS) ? cnt : MINIMAL_SYS_MAX_APS;
        }
    }
}

static void trigger_font_scan(minimal_sys_ctx_t *ctx) {
    ctx->font_count = 0u;
    if (ctx->cfg.ops.font_list != NULL) {
        uint32_t cnt = 0u;
        if (ctx->cfg.ops.font_list(ctx->cfg.ops.ctx, ctx->fonts,
                                   MINIMAL_SYS_MAX_FONTS, &cnt) == IKB_OK) {
            ctx->font_count = (cnt <= MINIMAL_SYS_MAX_FONTS) ? cnt : MINIMAL_SYS_MAX_FONTS;
        }
    }
}

static void trigger_ota_check(minimal_sys_ctx_t *ctx) {
    memset(&ctx->ota_info, 0, sizeof(ctx->ota_info));
    if (ctx->cfg.ops.ota_check_sd != NULL) {
        (void)ctx->cfg.ops.ota_check_sd(ctx->cfg.ops.ctx, &ctx->ota_info);
    }
}

static void trigger_wifi_connect(minimal_sys_ctx_t *ctx) {
    ikb_err_t err = IKB_ERR_UNSUPPORTED;
    if (ctx->cfg.ops.wifi_connect != NULL) {
        err = ctx->cfg.ops.wifi_connect(ctx->cfg.ops.ctx, ctx->kb_ssid, ctx->kb_pass);
    }
    if (err == IKB_OK) {
        open_notice(ctx, MINIMAL_SYS_PAGE_WIFI_LIST, "Wi-Fi 连接",
                    "Wi-Fi 连接请求已成功完成。");
    } else {
        open_notice(ctx, MINIMAL_SYS_PAGE_WIFI_LIST, "Wi-Fi 连接失败",
                    "连接热点失败，请检查密码或信号强度。");
    }
}

static void adjust_frontlight(minimal_sys_ctx_t *ctx, int delta_b, int delta_w) {
    if (!sys_has_frontlight(ctx)) {
        return;
    }
    int nb = (int)ctx->state.brightness_pct + delta_b;
    int nw = (int)ctx->state.warmth_pct + delta_w;
    if (nb < 0) nb = 0;
    if (nb > 100) nb = 100;
    if (nw < 0) nw = 0;
    if (nw > 100) nw = 100;
    ctx->state.brightness_pct = (uint8_t)nb;
    ctx->state.warmth_pct     = (uint8_t)nw;
    if (ctx->cfg.ops.set_frontlight != NULL) {
        (void)ctx->cfg.ops.set_frontlight(ctx->cfg.ops.ctx,
                                          ctx->state.brightness_pct,
                                          ctx->state.warmth_pct);
    }
}

static void adjust_vcom(minimal_sys_ctx_t *ctx, int16_t delta_mv) {
    if (!sys_has_vcom(ctx)) {
        return;
    }
    int32_t min_v = (ctx->cfg.disp_caps.min_vcom_mv > 0)
                  ? (int32_t)ctx->cfg.disp_caps.min_vcom_mv : 1000;
    int32_t max_v = (ctx->cfg.disp_caps.max_vcom_mv > min_v)
                  ? (int32_t)ctx->cfg.disp_caps.max_vcom_mv : 3000;
    int32_t cur = (ctx->state.vcom_mv > 0)
                ? (int32_t)ctx->state.vcom_mv
                : (int32_t)ctx->cfg.disp_caps.default_vcom_mv;
    int32_t next = cur + (int32_t)delta_mv;
    if (next < min_v) next = min_v;
    if (next > max_v) next = max_v;
    ctx->state.vcom_mv = (int16_t)next;
    if (ctx->cfg.ops.set_vcom_mv != NULL) {
        (void)ctx->cfg.ops.set_vcom_mv(ctx->cfg.ops.ctx, ctx->state.vcom_mv);
    }
}

static uint16_t next_sleep_timeout(uint16_t cur) {
    switch (cur) {
        case 60u:  return 180u;
        case 180u: return 300u;
        case 300u: return 600u;
        case 600u: return 0u;
        default:   return 60u;
    }
}

/* -------------------------------------------------------------------------
 * ibr_provider_t V2 Callbacks
 * ------------------------------------------------------------------------- */
static bool sys_get_item(void *provider_ctx, uint32_t index, ibr_list_item_t *out_item) {
    const minimal_sys_ctx_t *ctx = (const minimal_sys_ctx_t *)provider_ctx;
    if (ctx == NULL || out_item == NULL || index >= ctx->row_count) {
        return false;
    }
    const sys_row_t *r = &ctx->rows[index];
    memset(out_item, 0, sizeof(*out_item));
    out_item->title      = r->title;
    out_item->badge      = (r->badge[0] != '\0') ? r->badge : NULL;
    out_item->meta_right = (r->meta[0] != '\0') ? r->meta : NULL;
    return true;
}

static ikb_err_t sys_init(void **out_ctx, const ibr_host_t *host) {
    if (out_ctx == NULL || host == NULL || host->pal == NULL
        || host->pal->fast_alloc.alloc == NULL || host->pal->fast_alloc.free == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    if (host->api_version < IBR_PROVIDER_API_V2
        || host->struct_size < (uint32_t)sizeof(ibr_host_t)) {
        return IKB_ERR_UNSUPPORTED;
    }
    *out_ctx = NULL;

    minimal_sys_ctx_t *ctx = (minimal_sys_ctx_t *)host->pal->fast_alloc.alloc(
        host->pal->fast_alloc.ctx, sizeof(*ctx));
    if (ctx == NULL) {
        return IKB_ERR_NOMEM;
    }
    memset(ctx, 0, sizeof(*ctx));
    ctx->host           = *host;
    ctx->page           = MINIMAL_SYS_PAGE_HOME;
    ctx->modal_progress = -1;
    ctx->state.sleep_timeout_sec = 180u;
    ctx->state.refresh_profile   = (uint8_t)MINIMAL_REFRESH_BALANCED;

    if (s_has_default_cfg) {
        ctx->cfg = s_default_cfg;
        if (ctx->state.vcom_mv == 0 && ctx->cfg.disp_caps.default_vcom_mv > 0) {
            ctx->state.vcom_mv = ctx->cfg.disp_caps.default_vcom_mv;
        }
    }

    rebuild_current_view(ctx);
    *out_ctx = ctx;
    return IKB_OK;
}

static void sys_suspend(void *raw_ctx) {
    minimal_sys_ctx_t *ctx = (minimal_sys_ctx_t *)raw_ctx;
    if (ctx != NULL) {
        ctx->suspended = true;
    }
}

static void sys_resume(void *raw_ctx) {
    minimal_sys_ctx_t *ctx = (minimal_sys_ctx_t *)raw_ctx;
    if (ctx != NULL) {
        ctx->suspended = false;
        rebuild_current_view(ctx);
        sys_request_redraw(ctx);
    }
}

static void sys_prepare_shutdown(void *raw_ctx) {
    minimal_sys_ctx_t *ctx = (minimal_sys_ctx_t *)raw_ctx;
    if (ctx != NULL) {
        ctx->shutting_down = true;
        ctx->suspended     = true;
    }
}

static void sys_shutdown(void *raw_ctx) {
    minimal_sys_ctx_t *ctx = (minimal_sys_ctx_t *)raw_ctx;
    if (ctx == NULL) {
        return;
    }
    ikb_alloc_t alloc = ctx->host.pal->fast_alloc;
    if (alloc.free != NULL) {
        alloc.free(alloc.ctx, ctx);
    }
}

static const char *page_heading(const minimal_sys_ctx_t *ctx) {
    switch (ctx->page) {
        case MINIMAL_SYS_PAGE_HOME:      return "系统中心";
        case MINIMAL_SYS_PAGE_WIFI_LIST: return "Wi-Fi 与网络";
        case MINIMAL_SYS_PAGE_WIFI_KB:   return "Wi-Fi 密码输入";
        case MINIMAL_SYS_PAGE_TRANSFER:  return "传书中心";
        case MINIMAL_SYS_PAGE_DISPLAY:
            return sys_has_frontlight(ctx) ? "显示与前光" : "显示与刷新";
        case MINIMAL_SYS_PAGE_FONTS:     return "字库管理";
        case MINIMAL_SYS_PAGE_POWER:     return "电源、按键与时间";
        default:                         return "系统中心";
    }
}

static ikb_err_t sys_describe_view(void *raw_ctx, ibr_view_desc_t *out_view) {
    minimal_sys_ctx_t *ctx = (minimal_sys_ctx_t *)raw_ctx;
    if (ctx == NULL || out_view == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    rebuild_current_view(ctx);
    memset(out_view, 0, sizeof(*out_view));

    if (ctx->page == MINIMAL_SYS_PAGE_ABOUT
        || ctx->page == MINIMAL_SYS_PAGE_OTA_MODAL
        || ctx->page == MINIMAL_SYS_PAGE_FONT_MODAL
        || ctx->page == MINIMAL_SYS_PAGE_NOTICE) {
        out_view->kind                    = IBR_VIEW_MODAL;
        out_view->modal.title             = ctx->modal_title;
        out_view->modal.body              = ctx->modal_body;
        out_view->modal.center_image      = NULL;
        out_view->modal.progress_permille = ctx->modal_progress;
        out_view->modal.buttons           = ctx->modal_btns;
        out_view->modal.button_count      = ctx->modal_btn_count;
        return IKB_OK;
    }

    out_view->kind                 = IBR_VIEW_LIST;
    out_view->list.heading         = page_heading(ctx);
    out_view->list.status_text     = (ctx->status_text[0] != '\0') ? ctx->status_text : NULL;
    out_view->list.item_count      = ctx->row_count;
    out_view->list.with_covers     = false;
    out_view->list.get_item        = sys_get_item;
    out_view->list.toolbar_actions = ctx->toolbar;
    out_view->list.toolbar_count   = ctx->toolbar_count;
    return IKB_OK;
}

static ikb_err_t sys_on_select_item(void *raw_ctx, uint32_t index) {
    minimal_sys_ctx_t *ctx = (minimal_sys_ctx_t *)raw_ctx;
    if (ctx == NULL || ctx->shutting_down || index >= ctx->row_count) {
        return IKB_ERR_INVALID_ARG;
    }
    const sys_row_t row = ctx->rows[index];

    switch (row.kind) {
        case ROW_HOME_RECENT:
            if (ctx->cfg.ops.open_recent_book != NULL) {
                (void)ctx->cfg.ops.open_recent_book(ctx->cfg.ops.ctx);
            }
            break;
        case ROW_HOME_WIFI:
            ctx->page = MINIMAL_SYS_PAGE_WIFI_LIST;
            trigger_wifi_scan(ctx);
            break;
        case ROW_HOME_TRANSFER:
            ctx->page = MINIMAL_SYS_PAGE_TRANSFER;
            break;
        case ROW_HOME_DISPLAY:
            ctx->page = MINIMAL_SYS_PAGE_DISPLAY;
            break;
        case ROW_HOME_FONTS:
            ctx->page = MINIMAL_SYS_PAGE_FONTS;
            trigger_font_scan(ctx);
            break;
        case ROW_HOME_POWER:
            ctx->page = MINIMAL_SYS_PAGE_POWER;
            break;
        case ROW_HOME_OTA:
            ctx->page = MINIMAL_SYS_PAGE_OTA_MODAL;
            trigger_ota_check(ctx);
            break;
        case ROW_HOME_ABOUT:
            ctx->page = MINIMAL_SYS_PAGE_ABOUT;
            break;

        case ROW_WIFI_STATUS:
            trigger_wifi_scan(ctx);
            break;
        case ROW_WIFI_AP:
            if (row.arg < ctx->ap_count) {
                copy_str(ctx->kb_ssid, sizeof(ctx->kb_ssid), ctx->aps[row.arg].ssid);
                ctx->kb_pass[0] = '\0';
                ctx->kb_charset = 0u;
                if (ctx->aps[row.arg].open) {
                    trigger_wifi_connect(ctx);
                } else {
                    ctx->page = MINIMAL_SYS_PAGE_WIFI_KB;
                }
            }
            break;

        case ROW_KB_CONNECT:
            trigger_wifi_connect(ctx);
            break;
        case ROW_KB_CYCLE_SET:
            ctx->kb_charset = (uint8_t)((ctx->kb_charset + 1u) % 4u);
            break;
        case ROW_KB_BACKSPACE: {
            size_t len = strlen(ctx->kb_pass);
            if (len > 0u) {
                ctx->kb_pass[len - 1u] = '\0';
            }
            break;
        }
        case ROW_KB_CHAR: {
            size_t len = strlen(ctx->kb_pass);
            if (len + 1u < sizeof(ctx->kb_pass)) {
                ctx->kb_pass[len]      = (char)row.arg;
                ctx->kb_pass[len + 1u] = '\0';
            }
            break;
        }

        case ROW_XFER_USB_MSC:
            if (sys_has_usb_msc(ctx) && ctx->cfg.ops.usb_msc_set_enabled != NULL) {
                ikb_err_t err = ctx->cfg.ops.usb_msc_set_enabled(
                    ctx->cfg.ops.ctx, !ctx->usb_msc_active);
                if (err != IKB_OK) {
                    open_notice(ctx, MINIMAL_SYS_PAGE_TRANSFER, "USB 虚拟 U 盘",
                                "切换 USB 虚拟 U 盘状态失败，请检查 SD 卡与数据线。");
                }
            }
            break;
        case ROW_XFER_HTTP_TOGGLE:
            if (ctx->cfg.ops.http_upload_set_enabled != NULL) {
                ikb_err_t err = ctx->cfg.ops.http_upload_set_enabled(
                    ctx->cfg.ops.ctx, !ctx->http_upload_active);
                if (err != IKB_OK) {
                    open_notice(ctx, MINIMAL_SYS_PAGE_TRANSFER, "局域网传书",
                                "启动或停止 Wi-Fi HTTP 传书服务失败，请先连接 Wi-Fi。");
                }
            }
            break;
        case ROW_XFER_HTTP_URL:
            break;

        case ROW_DISP_FL_UP:
            adjust_frontlight(ctx, +10, 0);
            break;
        case ROW_DISP_FL_DOWN:
            adjust_frontlight(ctx, -10, 0);
            break;
        case ROW_DISP_WARM_UP:
            adjust_frontlight(ctx, 0, +10);
            break;
        case ROW_DISP_WARM_DOWN:
            adjust_frontlight(ctx, 0, -10);
            break;
        case ROW_DISP_REFRESH:
            ctx->state.refresh_profile = (uint8_t)((ctx->state.refresh_profile + 1u) % 3u);
            if (ctx->cfg.ops.set_refresh_profile != NULL) {
                (void)ctx->cfg.ops.set_refresh_profile(
                    ctx->cfg.ops.ctx, (minimal_refresh_profile_t)ctx->state.refresh_profile);
            }
            break;
        case ROW_DISP_VCOM_UP:
            adjust_vcom(ctx, +10);
            break;
        case ROW_DISP_VCOM_DOWN:
            adjust_vcom(ctx, -10);
            break;
        case ROW_DISP_WALLPAPER:
            ctx->state.wallpaper_index = (uint8_t)((ctx->state.wallpaper_index + 1u) % 3u);
            if (ctx->cfg.ops.set_wallpaper_index != NULL) {
                (void)ctx->cfg.ops.set_wallpaper_index(ctx->cfg.ops.ctx,
                                                       ctx->state.wallpaper_index);
            }
            break;
        case ROW_DISP_INFO:
            break;

        case ROW_FONT_ROM_STATUS:
            if (ctx->rom_font.installed && ctx->cfg.ops.font_select != NULL) {
                (void)ctx->cfg.ops.font_select(ctx->cfg.ops.ctx, "@rom.ttf");
            }
            break;
        case ROW_FONT_ENTRY:
            if (row.arg < ctx->font_count) {
                ctx->selected_font_idx = row.arg;
                if (ctx->fonts[row.arg].is_ttf && ctx->rom_font.supported) {
                    ctx->page = MINIMAL_SYS_PAGE_FONT_MODAL;
                } else if (ctx->cfg.ops.font_select != NULL) {
                    ikb_err_t err = ctx->cfg.ops.font_select(
                        ctx->cfg.ops.ctx, ctx->fonts[row.arg].filename);
                    open_notice(ctx, MINIMAL_SYS_PAGE_FONTS, "字库切换",
                                (err == IKB_OK) ? "已切换当前阅读字库。" : "切换字库失败。");
                }
            }
            break;

        case ROW_PWR_SLEEP_TIMEOUT:
            ctx->state.sleep_timeout_sec = next_sleep_timeout(ctx->state.sleep_timeout_sec);
            if (ctx->cfg.ops.set_sleep_timeout != NULL) {
                (void)ctx->cfg.ops.set_sleep_timeout(ctx->cfg.ops.ctx,
                                                     ctx->state.sleep_timeout_sec);
            }
            break;
        case ROW_PWR_KEYMAP:
            ctx->state.keymap_mode = (ctx->state.keymap_mode == (uint8_t)MINIMAL_KEYMAP_NORMAL)
                                   ? (uint8_t)MINIMAL_KEYMAP_INVERTED
                                   : (uint8_t)MINIMAL_KEYMAP_NORMAL;
            if (ctx->cfg.ops.set_keymap_mode != NULL) {
                (void)ctx->cfg.ops.set_keymap_mode(
                    ctx->cfg.ops.ctx, (minimal_keymap_mode_t)ctx->state.keymap_mode);
            }
            break;
        case ROW_PWR_TIME_SYNC:
            if (ctx->cfg.ops.sync_time != NULL) {
                ikb_err_t err = ctx->cfg.ops.sync_time(ctx->cfg.ops.ctx);
                open_notice(ctx, MINIMAL_SYS_PAGE_POWER, "时间同步",
                            (err == IKB_OK) ? "已触发 SNTP 网络时间同步。"
                                            : "时间同步失败，请确认网络已连接。");
            }
            break;
        case ROW_PWR_SLEEP_NOW:
            if (ctx->cfg.ops.enter_standby != NULL) {
                (void)ctx->cfg.ops.enter_standby(ctx->cfg.ops.ctx);
            }
            break;

        default:
            break;
    }

    rebuild_current_view(ctx);
    sys_request_redraw(ctx);
    return IKB_OK;
}

static bool sys_on_back(void *raw_ctx) {
    minimal_sys_ctx_t *ctx = (minimal_sys_ctx_t *)raw_ctx;
    if (ctx == NULL || ctx->page == MINIMAL_SYS_PAGE_HOME) {
        return false;
    }
    if (ctx->page == MINIMAL_SYS_PAGE_WIFI_KB) {
        ctx->page = MINIMAL_SYS_PAGE_WIFI_LIST;
    } else if (ctx->page == MINIMAL_SYS_PAGE_FONT_MODAL) {
        ctx->page = MINIMAL_SYS_PAGE_FONTS;
    } else if (ctx->page == MINIMAL_SYS_PAGE_NOTICE) {
        ctx->page = ctx->notice_return_page;
    } else {
        ctx->page = MINIMAL_SYS_PAGE_HOME;
    }
    rebuild_current_view(ctx);
    sys_request_redraw(ctx);
    return true;
}

static ikb_err_t sys_on_action(void *raw_ctx, uint32_t action_id) {
    minimal_sys_ctx_t *ctx = (minimal_sys_ctx_t *)raw_ctx;
    if (ctx == NULL || ctx->shutting_down) {
        return IKB_ERR_INVALID_ARG;
    }

    switch ((minimal_sys_action_t)action_id) {
        case MINIMAL_SYS_ACT_BACK:
        case MINIMAL_SYS_ACT_NOTICE_OK:
            (void)sys_on_back(ctx);
            return IKB_OK;
        case MINIMAL_SYS_ACT_REFRESH:
            break;
        case MINIMAL_SYS_ACT_SLEEP:
            if (ctx->cfg.ops.enter_standby != NULL) {
                (void)ctx->cfg.ops.enter_standby(ctx->cfg.ops.ctx);
            }
            break;
        case MINIMAL_SYS_ACT_WIFI_SCAN:
            trigger_wifi_scan(ctx);
            break;
        case MINIMAL_SYS_ACT_WIFI_DISCONN:
            if (ctx->cfg.ops.wifi_disconnect != NULL) {
                (void)ctx->cfg.ops.wifi_disconnect(ctx->cfg.ops.ctx);
            }
            break;
        case MINIMAL_SYS_ACT_KB_LOWER:
            ctx->kb_charset = 0u;
            break;
        case MINIMAL_SYS_ACT_KB_UPPER:
            ctx->kb_charset = 1u;
            break;
        case MINIMAL_SYS_ACT_KB_DIGIT:
            ctx->kb_charset = 2u;
            break;
        case MINIMAL_SYS_ACT_KB_SYM:
            ctx->kb_charset = 3u;
            break;
        case MINIMAL_SYS_ACT_KB_BACKSPACE: {
            size_t len = strlen(ctx->kb_pass);
            if (len > 0u) {
                ctx->kb_pass[len - 1u] = '\0';
            }
            break;
        }
        case MINIMAL_SYS_ACT_KB_CLEAR:
            ctx->kb_pass[0] = '\0';
            break;
        case MINIMAL_SYS_ACT_KB_CONNECT:
            trigger_wifi_connect(ctx);
            break;
        case MINIMAL_SYS_ACT_FULL_CLEAN:
            if (ctx->cfg.ops.request_full_clean != NULL) {
                (void)ctx->cfg.ops.request_full_clean(ctx->cfg.ops.ctx);
            }
            break;
        case MINIMAL_SYS_ACT_FONT_SCAN:
            trigger_font_scan(ctx);
            break;
        case MINIMAL_SYS_ACT_FONT_USE:
            if (ctx->selected_font_idx < ctx->font_count
                && ctx->cfg.ops.font_select != NULL) {
                ikb_err_t err = ctx->cfg.ops.font_select(
                    ctx->cfg.ops.ctx, ctx->fonts[ctx->selected_font_idx].filename);
                open_notice(ctx, MINIMAL_SYS_PAGE_FONTS, "字库切换",
                            (err == IKB_OK) ? "已设为当前阅读字体。" : "切换字体失败。");
            }
            break;
        case MINIMAL_SYS_ACT_FONT_ROM_INST:
            if (ctx->selected_font_idx < ctx->font_count
                && ctx->cfg.ops.font_install_rom != NULL) {
                ikb_err_t err = ctx->cfg.ops.font_install_rom(
                    ctx->cfg.ops.ctx, ctx->fonts[ctx->selected_font_idx].filename);
                open_notice(ctx, MINIMAL_SYS_PAGE_FONTS, "ROM 字库烧录",
                            (err == IKB_OK) ? "字体已烧录至 10 MiB ROM 分区。"
                                            : "烧录失败，请检查文件大小与分区支持。");
            }
            break;
        case MINIMAL_SYS_ACT_FONT_ROM_CLR:
            if (ctx->cfg.ops.font_clear_rom != NULL) {
                ikb_err_t err = ctx->cfg.ops.font_clear_rom(ctx->cfg.ops.ctx);
                open_notice(ctx, MINIMAL_SYS_PAGE_FONTS, "清除 ROM 字库",
                            (err == IKB_OK) ? "已清空 user_font 分区。" : "清除 ROM 字库失败。");
            }
            break;
        case MINIMAL_SYS_ACT_OTA_CHECK:
            trigger_ota_check(ctx);
            break;
        case MINIMAL_SYS_ACT_OTA_CONFIRM:
            if (ctx->ota_info.available && ctx->cfg.ops.ota_apply_sd != NULL) {
                ikb_err_t err = ctx->cfg.ops.ota_apply_sd(
                    ctx->cfg.ops.ctx, ctx->ota_info.filename);
                open_notice(ctx, MINIMAL_SYS_PAGE_HOME, "本地固件升级",
                            (err == IKB_OK) ? "固件已写入 OTA 分区，正在重启..."
                                            : "固件校验或写入失败，原系统保持不变。");
            }
            break;
        default:
            return IKB_ERR_INVALID_ARG;
    }

    rebuild_current_view(ctx);
    sys_request_redraw(ctx);
    return IKB_OK;
}

static void sys_on_poll(void *raw_ctx) {
    minimal_sys_ctx_t *ctx = (minimal_sys_ctx_t *)raw_ctx;
    if (ctx == NULL || ctx->suspended || ctx->shutting_down) {
        return;
    }
    sys_sync_backend_state(ctx);
}

static const ibr_provider_t s_minimal_system_provider = {
    .id               = "system",
    .display_name     = "系统中心",
    .api_version      = IBR_PROVIDER_API_V2,
    .init             = sys_init,
    .suspend          = sys_suspend,
    .resume           = sys_resume,
    .shutdown         = sys_shutdown,
    .describe_view    = sys_describe_view,
    .on_select_item   = sys_on_select_item,
    .on_action        = sys_on_action,
    .on_back          = sys_on_back,
    .on_poll          = sys_on_poll,
    .struct_size      = (uint32_t)sizeof(ibr_provider_t),
    .prepare_shutdown = sys_prepare_shutdown
};

const ibr_provider_t *minimal_system_provider_get(void) {
    return &s_minimal_system_provider;
}

void minimal_system_provider_set_config(const minimal_sys_cfg_t *cfg) {
    if (cfg == NULL) {
        memset(&s_default_cfg, 0, sizeof(s_default_cfg));
        s_has_default_cfg = false;
        return;
    }
    s_default_cfg     = *cfg;
    s_has_default_cfg = true;
}

ikb_err_t minimal_system_provider_configure(void *provider_ctx,
                                            const minimal_sys_cfg_t *cfg) {
    minimal_sys_ctx_t *ctx = (minimal_sys_ctx_t *)provider_ctx;
    if (ctx == NULL || cfg == NULL) {
        return IKB_ERR_INVALID_ARG;
    }
    ctx->cfg = *cfg;
    if (ctx->state.vcom_mv == 0 && ctx->cfg.disp_caps.default_vcom_mv > 0) {
        ctx->state.vcom_mv = ctx->cfg.disp_caps.default_vcom_mv;
    }
    rebuild_current_view(ctx);
    sys_request_redraw(ctx);
    return IKB_OK;
}

ikb_err_t minimal_system_provider_open_wifi(void *provider_ctx) {
    minimal_sys_ctx_t *ctx = (minimal_sys_ctx_t *)provider_ctx;
    if (ctx == NULL || ctx->shutting_down) {
        return IKB_ERR_INVALID_ARG;
    }
    ctx->page = MINIMAL_SYS_PAGE_WIFI_LIST;
    trigger_wifi_scan(ctx);
    rebuild_current_view(ctx);
    sys_request_redraw(ctx);
    return IKB_OK;
}

minimal_sys_page_t minimal_system_provider_current_page(const void *provider_ctx) {
    const minimal_sys_ctx_t *ctx = (const minimal_sys_ctx_t *)provider_ctx;
    return (ctx != NULL) ? ctx->page : MINIMAL_SYS_PAGE_HOME;
}

uint32_t minimal_system_provider_row_count(const void *provider_ctx) {
    const minimal_sys_ctx_t *ctx = (const minimal_sys_ctx_t *)provider_ctx;
    return (ctx != NULL) ? ctx->row_count : 0u;
}

const char *minimal_system_provider_row_title(const void *provider_ctx, uint32_t index) {
    const minimal_sys_ctx_t *ctx = (const minimal_sys_ctx_t *)provider_ctx;
    if (ctx == NULL || index >= ctx->row_count) {
        return NULL;
    }
    return ctx->rows[index].title;
}

const char *minimal_system_provider_kb_text(const void *provider_ctx) {
    const minimal_sys_ctx_t *ctx = (const minimal_sys_ctx_t *)provider_ctx;
    return (ctx != NULL) ? ctx->kb_pass : "";
}

const char *minimal_system_provider_about_text(const void *provider_ctx) {
    const minimal_sys_ctx_t *ctx = (const minimal_sys_ctx_t *)provider_ctx;
    return (ctx != NULL) ? ctx->modal_body : "";
}

bool minimal_system_provider_is_shutdown_prepared(const void *provider_ctx) {
    const minimal_sys_ctx_t *ctx = (const minimal_sys_ctx_t *)provider_ctx;
    return ctx != NULL && ctx->shutting_down;
}
