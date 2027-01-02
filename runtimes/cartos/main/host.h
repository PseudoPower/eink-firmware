#pragma once

/* CartOS 的装配：界面、应用、阅读、音乐与设置。只依赖 CartOS 与 eink_bsp 的公开头文件，
 * 板级、电源与存储由 C++ 一侧经 host_cfg_t 提供。除标注“任意任务”外，都在主任务调用。 */
#include "cart_eink.h"
#include "cart_power_v1.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const bsp_board_profile_t* board;
    const bsp_display_t* display; /* 已初始化 */
    const uint8_t* font;          /* 一直映射着的字体文件，须可信；NULL 用自带字体 */
    size_t font_size;
    cart_guard_t refreshing;      /* 刷新期间持有，在刷新任务中调用 */
    cart_guard_t playing;         /* 喇叭打开期间持有，在任意任务中调用 */
    void (*read_supply)(void* ctx, cart_power_state_t* out);
    bool (*load)(void* ctx, uint32_t id, uint32_t* out); /* 设置项，见 cart_settings_v1.h */
    void (*save)(void* ctx, uint32_t id, uint32_t value);
    void (*apply)(void* ctx, uint32_t id, uint32_t value); /* 每次改变时，以及启动时各一次 */
    const uint8_t* device_id; /* 16 字节，随机且不变，写入阅读进度；NULL 为没有 */
    bool (*load_full)(void* ctx, const char* app_id, bool* on); /* 用户为应用选的全屏，没选过时返回 false */
    void (*save_full)(void* ctx, const char* app_id, bool on);
    size_t (*load_keys)(void* ctx, uint8_t* buf, size_t cap); /* 用户改过的按键，没有时返回 0 */
    void (*save_keys)(void* ctx, const uint8_t* buf, size_t size);
    void (*buzz)(void* ctx, uint8_t strength, uint16_t ms); /* 马达以强度 1 至 3 震动，立即返回；ms 为 0 时停下 */
    const char* card_root;    /* 存储卡挂载后的位置 */
    bool (*lend_card)(void); /* 把存储卡交给电脑，此时没有打开的文件；失败时仍在本机 */
    void (*take_back_card)(void); /* 之后会重启 */
    void (*look_for_card)(void);  /* 重新调用 host_card */
    void (*sleep)(void); /* 无操作时间已到设置值，或电量耗尽 */
} host_cfg_t;

/** 创建全部模块并启动桌面。失败时记录原因并重启，由启动计数决定是否切回旧固件。 */
void host_start(const host_cfg_t* cfg);

/** 存储卡上的目录，NULL 表示没有卡。应用只在第一次给出时扫描。 */
typedef struct {
    const char *files, *apps; /* 应用能看到的文件，以及应用本身 */
} host_card_t;
void host_card(const host_card_t* card);
bool host_card_lent(void); /* 存储卡在电脑那边，或正在收回 */

/** 运行一轮，返回最多可以等待的毫秒数。 */
uint32_t host_step(void);

/** 桌面与应用仍在运行；出错停止后只剩一条提示。 */
bool host_running(void);

void host_input(const bsp_input_event_t* event); /* 任意任务：触摸与盖板按键 */
/** 采样任务识别的实体按键。按下之后的事件应在下一次 host_step 之前全部给出，松手才不会被当成长按。 */
typedef enum { HOST_KEY_DOWN, HOST_KEY_UP, HOST_KEY_LONG } host_press_t;
void host_key(bsp_key_t key, host_press_t press);
void host_keys_cancel(void); /* 松手可能已丢失：按住的键不再有作用 */

/** 系统自己的整屏提示，title 为 NULL 时撤下并整屏重画。 */
void host_notice(const char* title, const char* text);
/** 整屏清晰重画，例如面板电压改变之后。 */
void host_redraw(void);
/** 任意任务：最近一次提示或撤下之后，画面是否已经全部落墨。 */
bool host_settled(void);
/** 任意任务：是否没有正在进行的刷新。 */
bool host_panel_ready(void);

/** 停下音乐与排版，关闭所有文件，不再画面更新。两秒内停不下来时仍会继续。 */
void host_suspend(void);
void host_resume(void);

typedef struct {
    uint32_t shown, failed;
    bool busy;
} host_frames_t;
host_frames_t host_frames(void); /* 任意任务 */

void host_report(void); /* 内存水位，写入日志 */

#ifdef __cplusplus
}
#endif
