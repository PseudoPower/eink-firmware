#pragma once
#include <cstdint>
#include "config.h"
#include "sysmgmt/product_defaults.h"

inline constexpr int kEpdFullRefreshOptions[] = BOARD_DISPLAY_FULL_REFRESH_OPTIONS;
inline constexpr int kEpdFullRefreshOptionCount = sizeof(kEpdFullRefreshOptions) / sizeof(kEpdFullRefreshOptions[0]);

static constexpr bool EpdFullRefreshCountSupported(int count) {
    for (int option : kEpdFullRefreshOptions) {
        if (option == count && option > 0 && option <= INT32_MAX - 2) {
            return true;
        }
    }
    return false;
}
static_assert(EpdFullRefreshCountSupported(BOARD_DISPLAY_PARTIALS_PER_FULL));

enum class EpdRefreshProfile : int {
    Clear = 0,     // 清晰档
    Balanced = 1,  // 均衡档
    Fast = 2,      // 快速档
};

/** @brief 检查板级声明是否支持该刷新档位；后端另行校验波形资源。 */
static constexpr bool EpdProfileSupported(EpdRefreshProfile profile) {
    const int value = static_cast<int>(profile);
    return value >= 0 && value <= 2 && (BOARD_REFRESH_PROFILE_MASK & (1 << value)) != 0;
}
static_assert(EpdProfileSupported(static_cast<EpdRefreshProfile>(BOARD_REFRESH_PROFILE_DEFAULT)));

/** @brief 读取当前刷新档位。 */
EpdRefreshProfile EpdGetRefreshProfile();

/** @brief 设置本板支持的刷新档位，不支持时返回false。 */
bool EpdSetRefreshProfile(EpdRefreshProfile profile);

enum class EpdBlackDepth : int {
    Default = 0,  // −1200 mV
    Medium = 1,   // −1600 mV
    Strong = 2,   // −2000 mV
};

/** @brief 获取无有效校准记录时使用的黑色深度档位 */
EpdBlackDepth EpdGetBlackDepth();

/** @brief 设置并启用黑色深度备用档位，已有有效校准值时拒绝修改 */
bool EpdSetBlackDepth(EpdBlackDepth depth);

/** @brief 将已校验的负毫伏校准值投递给显示线程 */
bool EpdSetVcomMv(int vcom_mv);

/** @brief 获取显示线程当前采用的负毫伏值 */
int EpdGetVcomMv();

enum class EpdEffect : int {
    None,    // 无附加动画
    Page,    // 分步翻页
    Ripple,  // 水波纹
    Wipe,    // 按翻页方向推白
};

/** @brief 读取周期全刷的局刷次数阈值。 */
int EpdGetFullRefreshCount();

/** @brief 设置周期全刷次数并请求保存，仅支持板级声明的选项。 */
bool EpdSetFullRefreshCount(int count);

/** @brief 读取 EPDiy 页面刷新方式，适用于应用切换、开关机及待机，默认直接刷新。 */
EpdEffect EpdGetScreenEffect();

/** @brief 设置 EPDiy 页面刷新方式并请求保存，仅支持推白和直接刷新。 */
bool EpdSetScreenEffect(EpdEffect effect);

enum class EpdPattern : int {
    White,    // 白底
    Black,    // 黑底
    Checker,  // 棋盘格
    Gray,     // 灰阶
    Lines,    // 线条
    Text,     // 文字
    Dither,   // 抖点
};

inline constexpr int kEpdTestModeGc16 = -1;  // 后端中立清晰灰阶测试模式（EPDiy 映射 MODE_GC16）
struct EpdRefreshStats {
    uint32_t submitted;        // 已提交次数
    uint32_t completed;        // 已完成次数
    uint32_t coalesced;        // 已合并次数
    uint32_t updates;          // 物理刷新次数
    uint32_t errors;           // 刷新失败次数
    uint32_t last_ms;          // 最近刷新耗时，毫秒
    int last_error;            // 最近错误码
    int mode;                  // 后端刷新模式
    int partials;              // 局部刷新计数
    bool busy;                 // 正在刷新
    bool test_active;          // 测试模式已启用
    uint32_t tests_submitted;  // 已提交测试次数
    uint32_t tests_completed;  // 已完成测试次数
    uint32_t test_ms;          // 测试耗时，毫秒
    uint32_t test_frames;      // 测试帧数
    int test_mode;             // 测试刷新模式
    uint32_t last_prep_ms;     // 最近提交到物理起波前的准备耗时，毫秒
    int64_t last_done_us;      // 最近一次提交完成时间戳，微秒
};

/** @brief 初始化选中后端的刷新协调。 */
bool EpdRefreshInit();

/** @brief 获取界面独占的绘制缓冲，调用方不得释放。 */
uint8_t* EpdRenderBuffer();

/**
 * @brief 按本次物理刷新覆盖范围获取绘制缓冲；单趟刷新若完全覆盖陈旧区则跳过全帧补同步。
 * @param cov_bx1/cov_py1/cov_bx2/cov_py2 本次必然完整覆写的物理字节矩形（不含半字节边缘）
 * @param touch_bx1/touch_py1/touch_bx2/touch_py2 本次实际触达的物理字节矩形（含半字节边缘）
 * @param single_pass 本次是否为单条带整帧刷新
 */
uint8_t* EpdRenderBufferForRect(int cov_bx1, int cov_py1, int cov_bx2, int cov_py2, int touch_bx1, int touch_py1,
                                int touch_bx2, int touch_py2, bool single_pass);
struct EpdFrameBuffer {
    uint8_t* pixels;     // UI上下文借用的像素缓冲
    int width;           // 面板物理列数
    int height;          // 面板物理行数
    int stride;          // 每行字节数
    int bits_per_pixel;  // I1高位在前或EPDiy的4位像素
};

/** @brief 获取当前后端的绘制缓冲与布局，仅在UI上下文或持显示锁时使用 */
EpdFrameBuffer EpdGetFrameBuffer();

/**
 * @brief 提交当前画面，返回供等待物理完成使用的序号。
 * @param details 提交补充内容，普通补充帧可在开始驱动前让路于导航
 */
uint32_t EpdSubmit(bool full, bool stream = false, bool restore_light = false, bool details = false);

/** @brief 等待指定提交物理完成，失败或超时返回false。 */
bool EpdWait(uint32_t sequence, uint32_t timeout_ms = 10000);

/** @brief 读取刷新统计快照。 */
EpdRefreshStats EpdGetStats();

/** @brief 尝试进入 UI 构建/绘制区；同任务允许嵌套，失败时保留请求稍后重试。 */
bool EpdTryBeginUiRender();

/** @brief 通知后端有页面切换请求；EPDiy 暂缓旧页刷新，目标页提交或取消请求后恢复。 */
void EpdSetNavigationPending(bool pending);

/** @brief 同屏内容即将切换时，让未起波的旧帧等待新内容覆盖。 */
void EpdRequestContentChange();

/** @brief 结束本任务的一层构建/绘制；全部退出后才可等待物理刷新。 */
void EpdEndUiRender();

/** @brief 设置当前显示效果，具体支持范围由后端限定。 */
void EpdSetEffect(EpdEffect effect);

/** @brief 设置阅读翻页效果。 */
void EpdSetReaderEffect(EpdEffect effect);

struct EpdPageTurnArea {
    int x = 0; // 正文区左上角横坐标
    int y = 0; // 正文区左上角纵坐标
    int width = 0; // 正文区宽度，像素
    int height = 0; // 正文区高度，像素
};

/** @brief 请求按指定方向翻页。 */
void EpdRequestPageTurn(int direction, const EpdPageTurnArea& area);

/** @brief 取消尚未完成的翻页效果。 */
void EpdCancelPageTurn();

/**
 * @brief 请求画面切换，下一次提交按当前后端能力刷新。
 * @param full_gc 请求后端支持的完整清理刷新；不支持推白的后端不增加推白。
 */
void EpdRequestScreenChange(bool full_gc = false);

/** @brief 请求下一次提交时统一整页纯黑像素的推黑驱动，不执行整页擦白。 */
void EpdRequestBlackEqualization();

/** @brief 启用或停止显示测试状态。 */
void EpdSetTestActive(bool active);

/** @brief 提交显示测试请求，无法接纳时返回false。 */
bool EpdTestRequest(EpdPattern pattern, int mode, bool clean = false, int repeats = 1);

/** @brief 停止显示测试。 */
void EpdTestStop();

/** @brief 同步后端 1bpp 字形抗锯齿状态（无 1bpp AA 侧缓冲的后端为 no-op）。 */
void EpdSetGlyphAa(bool enabled);

// 滚动帧与收尾帧的波形由所选后端决定。

/** @brief 更新界面滚动状态。 */
void EpdSetUiScrolling(bool scrolling);

/** @brief 请求在滚动结束后完成后端收尾刷新。 */
void EpdRequestUiScrollSettle();
