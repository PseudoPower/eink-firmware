#include "host.h"

#include "cart_disk_v1.h"
#include "cart_esp32.h"
#include "cart_files_v1.h"
#include "cart_font.h"
#include "cart_pixel_font.h"
#include "cart_profile.h"
#include "cart_sim_pcm.h"
#include "cart_ui_lvgl.h"
#include "inkbook_reader_manifest.h"
#include "mod_audio.h"
#include "mod_catalog.h"
#include "mod_files.h"
#include "mod_ibreader.h"
#include "mod_power.h"
#include "mod_settings.h"
#include "mod_timer.h"
#include "music_manifest.h"
#include "native_runner.h"
#include "rv32vm_runner.h"
#include "settings_manifest.h"
#include "static_loader.h"

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#define KIB(n)       ((uint32_t)(n) * 1024u)
#define HOME         "launcher"
#define READER       "inkbook_reader"
#define PLAYER       "music"
#define SERVICES     8u
#define FONT_CACHE   KIB(256)
#define LAYOUT_STACK KIB(24)
#define AUDIO_STACK  KIB(24)
#define CLEAR_EVERY  10u
#define CARTS        32u /* 存储卡上的应用数上限 */
#define CART_NAME    96u
#define PARK_MS      2000

static const char TAG[] = "cartos";

/* embedded.S */
extern const uint8_t font_start[], font_end[], launcher_start[], launcher_end[];

extern const cart_app_entry_t app_inkbook_reader;
extern const cart_app_entry_t app_music;
extern const cart_app_entry_t app_settings;
static const cart_static_app_t apps[] = {
    {READER, inkbook_reader_name, &inkbook_reader_manifest, &app_inkbook_reader, true, inkbook_reader_icon},
    {PLAYER, music_name, &music_manifest, &app_music, true, music_icon},
    {"settings", settings_name, &settings_manifest, &app_settings, true, settings_icon}
};
static const cart_registry_t registry = {apps, 3u};

static struct {
    host_cfg_t           cfg;
    TaskHandle_t         task;
    /* 主机与各模块各有自己的锁；大块内存来自 PSRAM。 */
    cart_esp32_hal_t     hal, large, font_hal, reader_hal, audio_hal, input_hal;
    cart_esp32_worker_t  refresh, layout, sound;
    cart_esp32_files_t   books, music, carts;
    cart_eink_t          eink;
    cart_eink_input_t    input;
    cart_font_t         *font;
    cart_mem_ticket_t    font_ticket;
    cart_ui_lvgl_t      *ui;
    mod_ibreader_t      *reader;
    mod_audio_t         *audio;
    cart_sim_pcm_t       pcm;
    mod_files_t         *names;
    mod_settings_t      *settings;
    mod_timer_t         *timer;
    mod_power_t          power;
    cart_power_state_t   supply; /* 正在显示的 */
    cart_native_runner_t runner;
    cart_rv32vm_runner_t vm_runner;
    cart_static_loader_t loader;
    cart_loader_t        flash_loader, card_loader;
    cart_loader_pair_t   mapped_then_card, builtin_then_rest;
    cart_source_t        source;
    cart_service_t       catalog, service[SERVICES];
    cart_host_t         *host;
    cart_stop_reason_t   stop;
    bool                 suspended, sound_paused, layout_paused;
    atomic_bool          settled;
} d;

static int64_t now_ms(void) { return esp_timer_get_time() / 1000; }

static void must(cart_err_t err, const char *what)
{
    if (err == CART_OK) return;
    ESP_LOGE(TAG, "%s: error %d", what, (int)err);
    abort();
}

static void log_line(void *ctx, const char *app_id, int level, const char *msg, size_t len)
{
    (void)ctx;
    ESP_LOGI(TAG, "%s (%d): %.*s", app_id, level, (int)len, msg);
}

/* 卡上的应用不能与内置应用同名，见 cart_source_add_file。 */
static bool authorize(void *ctx, const char *app_id, const char *service, uint16_t version)
{
    (void)ctx;
    (void)version;
    if (strcmp(service, CART_FILES_SERVICE) == 0) return strcmp(app_id, PLAYER) == 0 || strcmp(app_id, READER) == 0;
    return strcmp(service, CART_DISK_SERVICE) != 0;
}

static void wake_main(void *ctx)
{
    (void)ctx;
    xTaskNotifyGive(d.task);
}

/* 桌面在 Flash 中原地执行。 */
static cart_err_t find_in_flash(void *ctx, const char *id, cart_location_t *out)
{
    (void)ctx;
    if (strcmp(id, HOME) != 0) return CART_ERR_NOT_FOUND;
    out->mapped = launcher_start;
    out->mapped_bytes = (uint32_t)(launcher_end - launcher_start);
    return CART_OK;
}

static uint64_t pcm_clock(void *ctx)
{
    (void)ctx;
    return (uint64_t)esp_timer_get_time();
}

static cart_sys_hal_t large_heap(cart_esp32_hal_t *h, TaskHandle_t wake)
{
    cart_esp32_hal_init(h, wake);
    h->psram_from = 1u;
    return cart_esp32_hal_interface(h);
}

static void start_panel(void)
{
    const host_cfg_t *c = &d.cfg;
    const cart_eink_cfg_t eink = {
        .sys = cart_esp32_hal_interface(&d.large), .board = c->board, .display = c->display,
        .work = {cart_esp32_worker_notify, &d.refresh}, .done = {wake_main, NULL},
        .guard = c->refreshing, .clear_every = CLEAR_EVERY
    };
    must(cart_eink_init(&d.eink, &eink), "panel");
    must(cart_esp32_worker_start(&d.refresh, "refresh", KIB(8), 4u, tskNO_AFFINITY, cart_eink_work, &d.eink), "refresh");
    cart_esp32_hal_init(&d.input_hal, d.task);
    const cart_sys_hal_t input = cart_esp32_hal_interface(&d.input_hal);
    cart_eink_input_init(&d.input, &input, c->board);
}

static cart_font_cfg_t font_cfg(void)
{
    return d.cfg.font
        ? (cart_font_cfg_t){.data = d.cfg.font, .size = d.cfg.font_size, .cache_bytes = FONT_CACHE}
        : (cart_font_cfg_t){.data = font_start, .size = (size_t)(font_end - font_start), .cache_bytes = FONT_CACHE};
}

static void start_font(void)
{
    const cart_sys_hal_t sys = large_heap(&d.font_hal, NULL);
    cart_font_cfg_t cfg = font_cfg();
    if (d.cfg.font && cart_font_create(&sys, &cfg, &d.font) != CART_OK) {
        d.cfg.font = NULL; /* 不能用时换回自带字体 */
        cfg = font_cfg();
    }
    if (!d.font) must(cart_font_create(&sys, &cfg, &d.font), "font");
}

static void charge_font(void)
{
    const cart_font_cfg_t cfg = font_cfg();
    const size_t bytes = cart_font_footprint(&cfg);
    cart_mem_account_t account = {.pool = CART_MEM_SYSTEM};
    must(cart_bind_service(d.host, CART_UI_SERVICE, CART_UI_VERSION, &account.svc_id), "font account");
    must(cart_mem_reserve(cart_host_memory(d.host), account, bytes, &d.font_ticket), "font memory");
    must(cart_mem_commit(cart_host_memory(d.host), d.font_ticket, bytes), "font memory");
}

/* 休眠时间在用到时才读取，没有别的要生效。 */
static void apply_setting(void *ctx, uint32_t id, uint32_t value)
{
    (void)ctx;
    (void)id;
    (void)value;
}

static void create_modules(void)
{
    const cart_sys_hal_t sys = cart_esp32_hal_interface(&d.hal), large = cart_esp32_hal_interface(&d.large);
    const cart_ui_lvgl_cfg_t ui = {
        .sys = large, .panel = cart_eink_panel(&d.eink, (uint32_t)CART_UI_CAP_GRAY), .font = d.font,
        .fallback = &cart_pixel_12, .icons = cart_source_icons(&d.source), .two_tone = true,
        .status_bar = true, .full = {.load = d.cfg.load_full, .save = d.cfg.save_full}
    };
    must(cart_ui_lvgl_create(&ui, &d.ui), "interface");

    const cart_sys_hal_t reading = large_heap(&d.reader_hal, d.task);
    const mod_ibreader_cfg_t reader = {
        .sys = &reading, .files = cart_esp32_files_interface(&d.books), .font = d.font,
        .notify = {cart_esp32_worker_notify, &d.layout}, .doc_bytes = KIB(1024)
    };
    must(mod_ibreader_create(&reader, &d.reader), "reader");

    const cart_sys_hal_t playing = large_heap(&d.audio_hal, NULL);
    cart_sim_pcm_init(&d.pcm, pcm_clock, NULL); /* 无声，直到喇叭通路接通 */
    const mod_audio_cfg_t audio = {
        .sys = &playing, .files = cart_esp32_files_interface(&d.music), .dirs = cart_esp32_dirs_interface(&d.music),
        .pcm = cart_sim_pcm_interface(&d.pcm), .notify = {cart_esp32_worker_notify, &d.sound}, .volume = 50u
    };
    must(mod_audio_create(&audio, &d.audio), "audio");

    const mod_settings_cfg_t settings = {
        .sys = &sys, .load = d.cfg.load, .save = d.cfg.save, .apply = apply_setting,
        .offered = 1u << CART_SETTING_SLEEP
    };
    must(mod_settings_create(&settings, &d.settings), "settings");
    const mod_files_cfg_t names = {.sys = &large, .dirs = cart_esp32_dirs_interface(&d.music)};
    must(mod_files_create(&names, &d.names), "files");
    must(mod_timer_create(&sys, &d.timer), "timer");
    mod_power_init(&d.power, &(mod_power_cfg_t){.sys = &sys, .read = d.cfg.read_supply});
    d.supply.percent = CART_POWER_NO_BATTERY;
}

static void create_host(void)
{
    const cart_sys_hal_t sys = cart_esp32_hal_interface(&d.hal), large = cart_esp32_hal_interface(&d.large);
    cart_native_runner_init(&d.runner, &large, &registry);
    cart_rv32vm_runner_init(&d.vm_runner, &large);
    cart_static_loader_init(&d.loader, &registry);
    cart_loader_init(&d.flash_loader, &(cart_loader_cfg_t){
        .sys = large, .isa_flags = cart_rv32vm_isa_flags(), .find = find_in_flash
    });
    cart_loader_init(&d.card_loader, &(cart_loader_cfg_t){
        .sys = large, .files = cart_esp32_files_interface(&d.carts), .isa_flags = cart_rv32vm_isa_flags(),
        .find = cart_source_find_location, .find_ctx = &d.source
    });
    /* 内置应用、Flash 中的桌面、存储卡，前者优先。 */
    const cart_app_loader_t builtin = cart_static_loader_interface(&d.loader);
    const cart_app_loader_t mapped = cart_loader_interface(&d.flash_loader);
    const cart_app_loader_t card = cart_loader_interface(&d.card_loader);
    cart_loader_pair_init(&d.mapped_then_card, &mapped, &card);
    const cart_app_loader_t rest = cart_loader_pair_interface(&d.mapped_then_card);
    cart_loader_pair_init(&d.builtin_then_rest, &builtin, &rest);

    cart_host_cfg_t cfg = {
        .sys = sys, .mode = CART_HOST_MODE_LAUNCHER, .home_app_id = HOME, .fallback_app_id = HOME,
        .supported_abi_ver = CART_GUEST_ABI_VERSION, .memory = cart_profile_paper.memory,
        .max_app_ram_bytes = KIB(256), .max_app_image_bytes = KIB(256), .authorize_svc = authorize,
        /* 在慢卡上列一个大目录算一次事件。 */
        .event_exec_timeout_ms = 5000u, .event_wall_timeout_ms = 10000u,
        .pause_budget_insns = 20000u, .pause_wall_timeout_ms = 500u, .log_fn = log_line
    };
    cfg.runners[CART_ARCH_NATIVE] = cart_native_runner_interface(&d.runner);
    cfg.runners[CART_ARCH_RV32IM] = cart_rv32vm_runner_interface(&d.vm_runner);
    cfg.loader = cart_loader_pair_interface(&d.builtin_then_rest);
    d.host = cart_host_create(&cfg);
    if (!d.host) must(CART_ERR_NOMEM, "host");
    d.catalog = cart_mod_catalog_source_service(&d.source);
    must(cart_register_service(d.host, &d.catalog, NULL), "catalog");
    const cart_service_t impls[] = {
        cart_ui_lvgl_service(d.ui), mod_timer_service(d.timer), mod_power_service(&d.power),
        mod_settings_service(d.settings), mod_ibreader_service(d.reader), mod_files_service(d.names),
        mod_audio_service(d.audio)
    };
    const size_t count = sizeof(impls) / sizeof(impls[0]);
    _Static_assert(sizeof(impls) / sizeof(impls[0]) <= SERVICES, "SERVICES");
    must(cart_profile_assemble(d.host, &cart_profile_paper, impls, count, d.service, SERVICES, NULL), "services");
    charge_font();
}

void host_start(const host_cfg_t *cfg)
{
    d.cfg = *cfg;
    d.task = xTaskGetCurrentTaskHandle();
    cart_esp32_hal_init(&d.hal, d.task);
    (void)large_heap(&d.large, NULL);
    cart_source_init(&d.source, &registry, NULL, 0u);
    start_panel();
    start_font();
    create_modules();
    create_host();
    must(cart_esp32_worker_start(&d.layout, "layout", LAYOUT_STACK, 3u, tskNO_AFFINITY, mod_ibreader_work, d.reader), "layout task");
    must(cart_esp32_worker_start(&d.sound, "audio", AUDIO_STACK, 10u, 1, mod_audio_work, d.audio), "audio task");
    must(cart_host_start(d.host, HOME, NULL, 0u), "desktop");
}

/* ---- 存储卡 ---- */

typedef struct {
    char   (*names)[CART_NAME];
    uint32_t count;
} cart_list_t;

static bool list_cart(void *to, const char *name, bool is_dir)
{
    cart_list_t *l = (cart_list_t *)to;
    const size_t len = strlen(name);
    /* macOS 会留下 ._ 开头的文件。 */
    if (is_dir || name[0] == '.' || len <= 5u || strcasecmp(name + len - 5u, ".cart") != 0) return true;
    if (len >= CART_NAME) {
        ESP_LOGW(TAG, "%s: name too long", name);
        return true;
    }
    if (l->count == CARTS) return false;
    memcpy(l->names[l->count++], name, len + 1u);
    return true;
}

static int by_name(const void *a, const void *b) { return strcmp((const char *)a, (const char *)b); }

static void look_for_carts(void)
{
    const uint32_t caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    cart_list_t l = {(char (*)[CART_NAME])heap_caps_calloc(CARTS, CART_NAME, caps), 0u};
    if (!l.names) return;
    const cart_dir_api_t dirs = cart_esp32_dirs_interface(&d.carts);
    (void)dirs.scan(dirs.ctx, "", 0u, list_cart, &l); /* 多数卡上没有这个目录 */
    qsort(l.names, l.count, CART_NAME, by_name);
    if (l.count != 0u) {
        d.source.ext = (cart_ext_app_t *)heap_caps_calloc(l.count, sizeof(cart_ext_app_t), caps);
        d.source.icons = (uint8_t *)heap_caps_malloc(l.count * CART_ICON_BYTES, caps); /* 没有也能用 */
        d.source.icon_side = CART_ICON_SIDE;
        d.source.cap = d.source.ext ? (uint16_t)l.count : 0u;
    }
    for (uint32_t i = 0u; i < l.count; ++i) {
        const cart_err_t err = cart_source_add_file(&d.source, &d.card_loader, l.names[i], true);
        if (err != CART_OK) ESP_LOGW(TAG, "%s: not used, error %d", l.names[i], (int)err);
    }
    free(l.names);
    ESP_LOGI(TAG, "%u applications on the card", d.source.count);
}

static const char *in_front(void)
{
    for (uint32_t i = 0u; i < CART_STATIC_LOADER_SLOTS; ++i) {
        if (d.loader.slots[i].load_id != 0u && d.loader.slots[i].body) return d.loader.slots[i].app->id;
    }
    for (uint32_t i = 0u; i < CART_LOADER_SLOTS; ++i) {
        if (d.card_loader.slots[i].load_id != 0u && d.card_loader.slots[i].body) return d.card_loader.slots[i].app_id;
    }
    return HOME;
}

void host_card(const host_card_t *card)
{
    d.books.root = d.music.root = card ? card->files : NULL;
    d.carts.root = card ? card->apps : NULL;
    if (!card || d.source.ext) return;
    look_for_carts();
    /* 桌面只在启动时数应用。 */
    if (d.source.count != 0u && strcmp(in_front(), HOME) == 0) (void)cart_host_request_switch(d.host, HOME, NULL, 0u);
}

/* ---- 输入 ---- */

void host_input(const bsp_input_event_t *event) { cart_eink_input_put(event, &d.input); }

void host_home(void)
{
    mod_power_used(&d.power);
    if (d.stop == CART_STOP_NONE && strcmp(in_front(), HOME) != 0) (void)cart_host_request_switch(d.host, HOME, NULL, 0u);
}

static void key(uint32_t k)
{
    /* 翻页键先给列表或书页，都不需要时再交给应用。 */
    if ((k == CART_KEY_PREV || k == CART_KEY_NEXT) && cart_ui_lvgl_turn(d.ui, k == CART_KEY_NEXT ? 1 : -1)) return;
    const cart_event_t ev = {.type = CART_EV_KEY, .target_app_gen = cart_host_app_gen(d.host), .arg0 = k};
    if (ev.target_app_gen != 0u) (void)cart_post_event(d.host, &ev);
}

void host_side_key(int way)
{
    mod_power_used(&d.power);
    if (d.stop != CART_STOP_NONE) return;
    if (strcmp(in_front(), READER) == 0) {
        key(way > 0 ? CART_KEY_PREV : CART_KEY_NEXT); /* 上面的键是上一页 */
        return;
    }
    const int to = (int)mod_audio_volume(d.audio) + 5 * way;
    mod_audio_set_volume(d.audio, d.host, (uint8_t)(to < 0 ? 0 : to > 100 ? 100 : to));
    cart_ui_lvgl_level(d.ui, "音量", mod_audio_volume(d.audio));
}

static void read_input(void)
{
    cart_eink_event_t e;
    while (cart_eink_input_take(&d.input, &e)) {
        if (d.suspended || d.stop != CART_STOP_NONE) continue;
        mod_power_used(&d.power);
        if (e.touch) {
            cart_ui_lvgl_pointer(d.ui, e.x, e.y, e.pressed);
            continue;
        }
        if (!e.pressed) continue;
        if (e.key == BSP_KEY_HOME || e.key == BSP_KEY_COVER_HOME) {
            host_home();
            continue;
        }
        uint32_t k = cart_eink_key(e.key);
        /* 盖板左键在阅读时是上一页，其他时候是返回。 */
        if (e.key == BSP_KEY_COVER_PREV && strcmp(in_front(), READER) != 0) k = CART_KEY_BACK;
        if (k != 0u) key(k);
    }
}

/* ---- 提示、待机 ---- */

void host_redraw(void)
{
    atomic_store(&d.settled, false);
    cart_ui_lvgl_redraw(d.ui, CART_REFRESH_FULL);
    xTaskNotifyGive(d.task);
}

void host_notice(const char *title, const char *text)
{
    cart_ui_lvgl_notice(d.ui, title, text);
    host_redraw();
}

bool host_settled(void) { return atomic_load(&d.settled); }
bool host_panel_ready(void) { return cart_eink_ready(&d.eink); }

void host_suspend(void)
{
    if (d.suspended) return;
    const int64_t until = now_ms() + PARK_MS;
    while (!mod_audio_park(d.audio) && now_ms() < until) vTaskDelay(pdMS_TO_TICKS(10));
    (void)mod_audio_tick(d.audio);
    d.sound_paused = cart_esp32_worker_pause(&d.sound, pdMS_TO_TICKS(PARK_MS));
    d.layout_paused = cart_esp32_worker_pause(&d.layout, pdMS_TO_TICKS(PARK_MS));
    /* 仍在读文件的一方留着句柄，电源侧会等它，等不到就取消待机。 */
    if (d.sound_paused) cart_esp32_files_suspend(&d.music);
    if (d.layout_paused) cart_esp32_files_suspend(&d.books);
    if (!d.sound_paused || !d.layout_paused) {
        ESP_LOGW(TAG, "suspend: audio %d, layout %d", (int)d.sound_paused, (int)d.layout_paused);
    }
    cart_esp32_files_suspend(&d.carts);
    d.suspended = true;
}

void host_resume(void)
{
    if (!d.suspended) return;
    d.suspended = false;
    if (d.sound_paused) cart_esp32_worker_resume(&d.sound);
    if (d.layout_paused) cart_esp32_worker_resume(&d.layout);
    d.sound_paused = d.layout_paused = false;
    mod_power_used(&d.power);
}

host_frames_t host_frames(void)
{
    return (host_frames_t){atomic_load(&d.eink.shown), atomic_load(&d.eink.failed), !cart_eink_ready(&d.eink)};
}

/* ---- 运行 ---- */

static uint32_t tick_power(void)
{
    const mod_power_rules_t rules = {
        .sleep_s = mod_settings_get(d.settings, CART_SETTING_SLEEP), .busy = mod_audio_is_playing(d.audio)
    };
    mod_power_due_t due;
    const uint32_t wait = mod_power_tick(&d.power, d.host, &rules, &due);
    if (due == MOD_POWER_SLEEP) d.cfg.sleep();
    const cart_power_state_t s = mod_power_state(&d.power);
    if (s.percent != d.supply.percent || s.flags != d.supply.flags) {
        d.supply = s;
        cart_ui_lvgl_battery(d.ui, s.percent, mod_power_note(&s));
    }
    if (mod_power_low(&d.power)) cart_ui_lvgl_level(d.ui, "电量低", s.percent);
    return wait;
}

/* 时钟没有设置过时不显示时间。 */
static void tick_status(void)
{
    char name[96];
    mod_audio_name(d.audio, name, sizeof(name));
    cart_ui_lvgl_playing(d.ui, name);
    struct tm t;
    const time_t now = time(NULL);
    const bool known = localtime_r(&now, &t) && t.tm_year >= 125; /* 2025 年起 */
    cart_ui_lvgl_clock(d.ui, known ? t.tm_hour * 60 + t.tm_min : -1);
}

static void draw(uint32_t *wait)
{
    if (!cart_eink_ready(&d.eink)) return; /* 刷新结束会唤醒主任务 */
    tick_status();
    const uint32_t ui = cart_ui_lvgl_tick(d.ui);
    if (ui < *wait) *wait = ui;
    if (cart_eink_ready(&d.eink) && ui != 0u) atomic_store(&d.settled, true);
}

uint32_t host_step(void)
{
    uint32_t wait = UINT32_MAX;
    read_input();
    if (d.suspended) {
        /* 只画完待机提示，之后面板交给电源侧。 */
        if (!host_settled()) draw(&wait);
        return wait;
    }
    bool more = false;
    if (d.stop == CART_STOP_NONE) {
        const cart_pump_result_t r = cart_host_pump(d.host, 50000u, 4000u);
        more = r.needs_more || r.waiting_load;
        d.stop = r.stop_reason;
        if (d.stop != CART_STOP_NONE) {
            ESP_LOGE(TAG, "stopped, reason %d", (int)d.stop);
            host_notice("CartOS", "桌面无法运行，请重新开机。");
        }
    }
    draw(&wait);
    const uint32_t due[] = {mod_timer_tick(d.timer), mod_settings_tick(d.settings), mod_audio_tick(d.audio), tick_power()};
    for (size_t i = 0u; i < sizeof(due) / sizeof(due[0]); ++i) {
        if (due[i] < wait) wait = due[i];
    }
    return more ? 0u : wait;
}

bool host_running(void) { return d.stop == CART_STOP_NONE; }

void host_report(void)
{
    const uint32_t in = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT, ext = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    ESP_LOGI(TAG, "internal free %u least %u largest %u; psram free %u least %u largest %u",
             (unsigned)heap_caps_get_free_size(in), (unsigned)heap_caps_get_minimum_free_size(in),
             (unsigned)heap_caps_get_largest_free_block(in), (unsigned)heap_caps_get_free_size(ext),
             (unsigned)heap_caps_get_minimum_free_size(ext), (unsigned)heap_caps_get_largest_free_block(ext));
    ESP_LOGI(TAG, "stack left: main %u refresh %u layout %u audio %u; pictures %u, failed %u; slowest read %u us",
             (unsigned)uxTaskGetStackHighWaterMark(d.task), (unsigned)uxTaskGetStackHighWaterMark(d.refresh.task),
             (unsigned)uxTaskGetStackHighWaterMark(d.layout.task), (unsigned)uxTaskGetStackHighWaterMark(d.sound.task),
             (unsigned)atomic_load(&d.eink.shown), (unsigned)atomic_load(&d.eink.failed), (unsigned)d.books.slowest_us);
}
