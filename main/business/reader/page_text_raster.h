#pragma once

#include <atomic>
#include <lvgl.h>
#include "reader_types.h"

/**
 * @brief 计算整页阅读方格或点阵背景像素
 * @note 方格和完整灰点均分整页，间距取整误差不超过 1 像素；方格底线内收 1 像素。
 */
uint8_t ReadingBackgroundPixel(int mode, int x, int y, int width, int height);

/**
 * @brief 将已分页的正文页画成 L8 位图（白 0xFF / 黑 0x00）
 * @note 按行绘制（PageItem 已是折行结果）；插图保留空位，由现有图片加载流程填充。
 * @param page_h 完整阅读视口高度；内部按实际占用裁剪输出，保留完整视口的行布局
 * @param image_tops 按页内插图顺序返回插图顶部坐标，可为空
 * @param cancelled 可选取消标记；取消后返回 false，调用方不得发布输出
 * @param underline_mode kBookReaderUnderline* 同名取值（0/1/2），本头不依赖 book UI
 */
bool RasterPageTextToL8(const Page& page, const lv_font_t* font, int spacing_percent, lv_coord_t para_gap, int page_w,
                        int page_h, int underline_mode, RasterImage& out, bool antialias = false,
                        std::vector<int>* image_tops = nullptr, const TextStyle& style = {},
                        const std::atomic<bool>* cancelled = nullptr);

/**
 * @brief 将竖排正文画成 L8 位图，按文字方向排列各列
 * @param cancelled 可选取消标记；取消后返回 false，调用方不得发布输出
 * @param right_to_left 为真时列从右往左排列；下划线始终位于列右侧
 */
bool RasterPageVerticalTextToL8(const Page& page, const lv_font_t* font, int spacing_percent, lv_coord_t para_gap,
                                int page_w, int page_h, int rule_mode, RasterImage& out, bool antialias = false,
                                bool right_to_left = false, const TextStyle& style = {},
                                const std::atomic<bool>* cancelled = nullptr);

/**
 * @brief 按完整视口的共享行单元及插图占位计算已用高度，供裁剪短页输出
 * @return 返回已用高度；页面不适配当前布局或没有内容时返回 0
 */
int EstimatePageTextHeight(const Page& page, const lv_font_t* font, int spacing_percent, lv_coord_t para_gap, int max_h,
                           int line_gap = -1);

/** @brief 页内是否仅有文本（可走页光栅） */
bool PageIsTextOnly(const Page& page);

/** @brief 一行已定位的 UTF-8 文本切片，供各阅读器共用 L8 离屏光栅化。 */
struct RasterTextLine {
    const char* text = nullptr;
    size_t length = 0;       // UTF-8 字节长度（零拷贝切片）
    int16_t x = 0;           // 页内起点 X，像素
    int16_t y = 0;           // 页内行顶 Y，像素
    int16_t max_width = 0;   // 两端对齐可用宽度，<=0 时取 page_w - x
    bool justify = false;    // 是否两端对齐拉伸字距
    bool faux_bold = false;  // 是否横向 +1px 伪加粗（用于标题）
};

/**
 * @brief 将一组已定位的 UTF-8 文本行直接光栅化到 L8 位图（0xFF 白底 / 0x00 黑字）
 * @note 复用正文光栅化与抗锯齿管线，线程安全，支持按 cancelled 标志随时中断。
 */
bool RasterPositionedLinesToL8(const RasterTextLine* lines, size_t line_count, const lv_font_t* font, int page_w,
                               int page_h, RasterImage& out, bool antialias = false, int letter_gap = 0,
                               int aa_strength = 1, const std::atomic<bool>* cancelled = nullptr);

/**
 * @brief 将一组已定位的 UTF-8 文本行直接光栅化到 1-bit MSB-first I1 位图（1=白 / 0=黑）
 * @note 专用于非抗锯齿阅读预渲：内存降至 L8 的 1/8，并由零拷贝 I1 解码器直通绘制。
 */
bool RasterPositionedLinesToI1(const RasterTextLine* lines, size_t line_count, const lv_font_t* font, int page_w,
                               int page_h, RasterImage& out, int letter_gap = 0,
                               const std::atomic<bool>* cancelled = nullptr);
