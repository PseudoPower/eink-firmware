#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include "config.h"

struct EpdChangeAnalysis {
    int changed;              // 变化像素数
    bool binary;              // 前后帧均为黑白，供动画路径判断
    bool writes_gray;         // 至少一个变化像素的目标值为中间灰阶
};
static inline __attribute__((always_inline)) uint32_t EpdNonzeroNibbles(uint32_t value) {
    return (value | (value >> 1) | (value >> 2) | (value >> 3)) & 0x11111111u;
}
static inline __attribute__((always_inline)) uint32_t EpdGrayNibbles(uint32_t value) {
    return ((value ^ (value >> 1)) | (value ^ (value >> 2)) | (value ^ (value >> 3))) & 0x11111111u;
}
static inline __attribute__((always_inline)) uint32_t EpdHasGrayNibble(uint32_t value) {
    return (value ^ (value >> 1)) & 0x77777777u;
}
// 每四字节包含八个像素，每个变化的半字节只计数一次。
// 尚未确定灰度状态时，相同的数据字仍需检查是否含灰度。
[[maybe_unused]] static __attribute__((noinline, optimize("O3"))) EpdChangeAnalysis
EpdAnalyzeChanges(const uint8_t* old, const uint8_t* target, size_t bytes) {
    EpdChangeAnalysis result{0, true, false};
    size_t i = 0;
    if (((reinterpret_cast<uintptr_t>(old) | reinterpret_cast<uintptr_t>(target)) & 3) == 0) {
        typedef uint32_t AliasWord __attribute__((may_alias));
        const auto* a = reinterpret_cast<const AliasWord*>(old);
        const auto* b = reinterpret_cast<const AliasWord*>(target);
        auto inspect_word = [&](uint32_t av, uint32_t bv) {
            const uint32_t delta = av ^ bv;
            if (!delta) {
                if (result.binary && EpdHasGrayNibble(av) != 0) {
                    result.binary = false;
                }
                return;
            }
            const uint32_t changed = EpdNonzeroNibbles(delta);
            result.changed += (changed * 0x11111111u) >> 28;
            if (result.binary || !result.writes_gray) {
                const uint32_t bv_gray_any = EpdHasGrayNibble(bv);
                if (result.binary && (bv_gray_any | EpdHasGrayNibble(av)) != 0) {
                    result.binary = false;
                }
                if (!result.writes_gray && bv_gray_any != 0) {
                    result.writes_gray = (EpdGrayNibbles(bv) & changed) != 0;
                }
            }
        };
        for (; i + 16 <= bytes; i += 16) {
            const size_t w = i >> 2;
            const uint32_t a0 = a[w], b0 = b[w];
            const uint32_t a1 = a[w + 1], b1 = b[w + 1];
            const uint32_t a2 = a[w + 2], b2 = b[w + 2];
            const uint32_t a3 = a[w + 3], b3 = b[w + 3];
            if (((a0 ^ b0) | (a1 ^ b1) | (a2 ^ b2) | (a3 ^ b3)) == 0) {
                if (result.binary &&
                    (EpdHasGrayNibble(a0) | EpdHasGrayNibble(a1) | EpdHasGrayNibble(a2) | EpdHasGrayNibble(a3)) != 0) {
                    result.binary = false;
                }
                continue;
            }
            inspect_word(a0, b0);
            inspect_word(a1, b1);
            inspect_word(a2, b2);
            inspect_word(a3, b3);
        }
        for (; i + 4 <= bytes; i += 4) {
            inspect_word(a[i >> 2], b[i >> 2]);
        }
    }
    // 未对齐输入及末尾不足四字节的数据按相同规则逐字节处理。
    for (; i < bytes; ++i) {
        const unsigned av = old[i], bv = target[i], delta = av ^ bv;
        const uint32_t changed = EpdNonzeroNibbles(delta);
        result.changed += bool(delta & 15) + bool(delta & 240);
        if (result.binary || !result.writes_gray) {
            const uint32_t target_gray = EpdGrayNibbles(bv);
            result.binary = result.binary && (target_gray | EpdGrayNibbles(av)) == 0;
            result.writes_gray |= (target_gray & changed) != 0;
        }
    }
    return result;
}

// 推白只反转分带顺序，不旋转目标像素；方向值与 display_orient.h 一致。
static inline int EpdWipeOrient(int orient, int direction) {
    return direction > 0 ? (orient ^ 3) : orient;
}

// 以下函数仅准备像素数据，波形选择和扫描调度由调用方处理。
static inline __attribute__((always_inline)) uint8_t EpdRevealPixel(unsigned old, unsigned target, int band) {
    return ((old == 15 && target == 15 ? 15 : band) << 4) | (old == 15 ? 1 : 0) | (target == 0 ? 2 : 0);
}
// 分带循环复用同一像素内核，避免优化器在多个方向路径重复展开。
[[maybe_unused]] static __attribute__((noinline, optimize("Os"))) void EpdRevealSpan(
    uint8_t* out, const uint8_t* old, const uint8_t* target, int first, int end, int band) {
    if (first >= end) {
        return;
    }
    if (first & 1) {
        out[first] = EpdRevealPixel(old[first / 2] >> 4, target[first / 2] >> 4, band);
        ++first;
    }
    for (; first + 1 < end; first += 2) {
        const unsigned a = old[first / 2], b = target[first / 2];
        out[first] = EpdRevealPixel(a & 15, b & 15, band);
        out[first + 1] = EpdRevealPixel(a >> 4, b >> 4, band);
    }
    if (first < end) {
        out[first] = EpdRevealPixel(old[first / 2] & 15, target[first / 2] & 15, band);
    }
}
[[maybe_unused]] static __attribute__((noinline, optimize("Os"))) void EpdPackBinaryReveal(
    uint8_t* out, const uint8_t* old, const uint8_t* target, int width, int height, int orient) {
    for (int y = 0; y < height; ++y) {
        auto* dst = out + y * width;
        const auto* a = old + y * (width / 2);
        const auto* b = target + y * (width / 2);
        if (orient == 1 || orient == 2) {
            for (int band = 0; band < 10; ++band) {
                const int lo = (band * width + 9) / 10, hi = ((band + 1) * width + 9) / 10;
                EpdRevealSpan(dst, a, b, orient == 1 ? lo : width - hi, orient == 1 ? hi : width - lo, band);
            }
        } else {
            const int band = (orient == 3 ? y : height - 1 - y) * 10 / height;
            EpdRevealSpan(dst, a, b, 0, width, band);
        }
    }
}
[[maybe_unused]] static __attribute__((noinline, optimize("O3"))) void EpdPackDifference(uint8_t* out,
                                                                                         const uint8_t* old,
                                                                                         const uint8_t* target,
                                                                                         size_t bytes) {
    for (size_t i = 0; i < bytes; ++i) {
        const unsigned a = old[i], b = target[i];
        out[2 * i] = ((b & 15) << 4) | (a & 15);
        out[2 * i + 1] = (b & 240) | (a >> 4);
    }
}

#ifndef BOARD_DISPLAY_GRAY_GAMMA
#define BOARD_DISPLAY_GRAY_GAMMA 2.0
#endif
static_assert(BOARD_DISPLAY_GRAY_GAMMA > 0);
inline constexpr auto kEpdOutputL8 = [] {
    std::array<uint8_t, 256> table{};
    for (size_t i = 0; i < table.size(); ++i) {
        table[i] = static_cast<uint8_t>(std::pow(i / 255.0, BOARD_DISPLAY_GRAY_GAMMA) * 255.0 + 0.5);
    }
    return table;
}();

inline constexpr auto kEpdOutputGray4 = [] {
    std::array<uint8_t, 256> table{};
    for (size_t i = 0; i < table.size(); ++i) {
        table[i] = static_cast<uint8_t>((static_cast<unsigned>(kEpdOutputL8[i]) * 15u + 127u) / 255u);
    }
    return table;
}();

static inline __attribute__((always_inline)) unsigned EpdL8Gray(uint8_t pixel, unsigned opacity = 255,
                                                               unsigned background = 0) {
    if (opacity == 255) {
        return kEpdOutputGray4[pixel];
    }
    unsigned value = kEpdOutputL8[pixel];
    // 透明壁纸的底图已是校正后的 4 位面板灰度，只对新像素应用输出曲线。
    value = (value * opacity + background * 17 * (255 - opacity) + 127) / 255;
    return (value * 15 + 127) / 255;
}

// 通用回退共用像素内核，常用横竖屏路径保留成对写入。
[[maybe_unused]] static __attribute__((noinline, noclone, optimize("Os"))) void EpdBlitScalar(
    uint8_t* fb, const uint8_t* pixels, int stride, int origin_x, int origin_y, int x1, int y1, int x2, int y2,
    int panel_w, int panel_h, int base_px, int base_py, int dx_px, int dx_py, int dy_px, int dy_py, bool binary) {
    for (int ty = y1; ty <= y2; ty += 16) {
        for (int tx = x1; tx <= x2; tx += 16) {
            const int ey = ty + 15 < y2 ? ty + 15 : y2, ex = tx + 15 < x2 ? tx + 15 : x2;
            for (int y = ty; y <= ey; ++y) {
                const auto* row = pixels + size_t(y - origin_y) * stride;
                int px = base_px + (tx - x1) * dx_px + (y - y1) * dy_px;
                int py = base_py + (tx - x1) * dx_py + (y - y1) * dy_py;
                for (int x = tx; x <= ex; ++x, px += dx_px, py += dx_py) {
                    if (unsigned(px) >= unsigned(panel_w) || unsigned(py) >= unsigned(panel_h)) {
                        continue;
                    }
                    const int offset = x - origin_x;
                    const unsigned gray = binary ? ((row[offset >> 3] >> (7 - (offset & 7))) & 1) * 15u
                                                 : EpdL8Gray(row[offset]);
                    auto& dst = fb[size_t(py) * (panel_w / 2) + px / 2];
                    const unsigned shift = (px & 1) * 4;
                    dst = (dst & ~(15u << shift)) | (gray << shift);
                }
            }
        }
    }
}

// 竖屏块裁剪辅助：将逻辑 [x1..x2]×[y1..y2] 预先裁剪到合法面板范围，内层循环零越界检查。
static inline bool EpdClampPortraitRect(int x1, int y1, int x2, int y2, int panel_w, int panel_h, int base_px,
                                        int base_py, int dx_py, int dy_px, int& vx1, int& vy1, int& vx2, int& vy2) {
    if (dy_px > 0) {
        vy1 = std::max(y1, y1 - base_px);
        vy2 = std::min(y2, y1 + panel_w - 1 - base_px);
    } else {
        vy1 = std::max(y1, y1 + base_px - (panel_w - 1));
        vy2 = std::min(y2, y1 + base_px);
    }
    if (dx_py > 0) {
        vx1 = std::max(x1, x1 - base_py);
        vx2 = std::min(x2, x1 + panel_h - 1 - base_py);
    } else {
        vx1 = std::max(x1, x1 + base_py - (panel_h - 1));
        vx2 = std::min(x2, x1 + base_py);
    }
    return vx1 <= vx2 && vy1 <= vy2;
}

// 沿面板 X 轴成对量化并按 64 字节缓存行转置写满整行；奇数边缘保留相邻半字节。
[[maybe_unused]] static __attribute__((noinline, optimize("O3"))) void EpdBlitL8(
    uint8_t* fb, const uint8_t* pixels, int stride, int origin_x, int origin_y, int x1, int y1, int x2, int y2,
    int panel_w, int panel_h, int base_px, int base_py, int dx_px, int dx_py, int dy_px, int dy_py) {
    const bool portrait = dx_px == 0 && dy_py == 0 && (dx_py == 1 || dx_py == -1) && (dy_px == 1 || dy_px == -1);
    const bool landscape = dx_py == 0 && dy_px == 0 && (dx_px == 1 || dx_px == -1) && (dy_py == 1 || dy_py == -1);
    if ((panel_w & 1) || (!portrait && !landscape)) {
        EpdBlitScalar(fb, pixels, stride, origin_x, origin_y, x1, y1, x2, y2, panel_w, panel_h, base_px, base_py,
                      dx_px, dx_py, dy_px, dy_py, false);
        return;
    }
    if (portrait) {
        int vx1 = 0, vy1 = 0, vx2 = 0, vy2 = 0;
        if (!EpdClampPortraitRect(x1, y1, x2, y2, panel_w, panel_h, base_px, base_py, dx_py, dy_px, vx1, vy1, vx2,
                                  vy2)) {
            return;
        }
        const size_t fb_stride = static_cast<size_t>(panel_w / 2);
        auto emit_single_row = [&](int y) {
            const int px = base_px + (y - y1) * dy_px;
            const unsigned shift = static_cast<unsigned>(px & 1) * 4u;
            const uint8_t keep = static_cast<uint8_t>(~(15u << shift));
            const size_t byte_off = static_cast<size_t>(px >> 1);
            const auto* row = pixels + static_cast<size_t>(y - origin_y) * stride;
            int py = base_py + (vx1 - x1) * dx_py;
            for (int x = vx1; x <= vx2; ++x, py += dx_py) {
                auto& dst = fb[static_cast<size_t>(py) * fb_stride + byte_off];
                dst = static_cast<uint8_t>((dst & keep) | (kEpdOutputGray4[row[x - origin_x]] << shift));
            }
        };
        const int px_first = base_px + (vy1 - y1) * dy_px;
        if ((px_first & 1) != (dy_px < 0)) {
            emit_single_row(vy1++);
            if (vy1 > vy2) {
                return;
            }
        }
        if (((vy2 - vy1 + 1) & 1) != 0) {
            emit_single_row(vy2--);
            if (vy1 > vy2) {
                return;
            }
        }
        // 每次转置最多 128 逻辑行（64 连续物理字节 = 1 条 L1 DCache 行）× 16 逻辑列到片上栈缓冲，
        // 消除 608 字节跨行写 PSRAM 带来的 8× 缓存行写放大。
        alignas(16) uint8_t tile[16][64];
        for (int ty = vy1; ty <= vy2;) {
            const int rem_pairs = (vy2 - ty + 1) / 2;
            const int px0 = base_px + (ty - y1) * dy_px;
            int chunk_pairs = 0;
            size_t dst_byte_base = 0;
            if (dy_px > 0) {
                const int off = px0 >> 1;
                chunk_pairs = std::min(rem_pairs, 64 - (off & 63));
                dst_byte_base = static_cast<size_t>(off);
            } else {
                const int off_hi = (px0 - 1) >> 1;
                chunk_pairs = std::min(rem_pairs, (off_hi & 63) + 1);
                dst_byte_base = static_cast<size_t>(off_hi - chunk_pairs + 1);
            }
            for (int tx = vx1; tx <= vx2; tx += 16) {
                const int w = std::min(16, vx2 - tx + 1);
                const int src_x = tx - origin_x;
                for (int k = 0; k < chunk_pairs; ++k) {
                    const auto* r0 = pixels + static_cast<size_t>(ty + 2 * k - origin_y) * stride + src_x;
                    const auto* r1 = r0 + stride;
                    const auto* lo_row = dy_px > 0 ? r0 : r1;
                    const auto* hi_row = dy_px > 0 ? r1 : r0;
                    const int col = dy_px > 0 ? k : (chunk_pairs - 1 - k);
                    for (int j = 0; j < w; ++j) {
                        tile[j][col] =
                            static_cast<uint8_t>(kEpdOutputGray4[lo_row[j]] | (kEpdOutputGray4[hi_row[j]] << 4));
                    }
                }
                int py = base_py + (tx - x1) * dx_py;
                for (int j = 0; j < w; ++j, py += dx_py) {
                    std::memcpy(fb + static_cast<size_t>(py) * fb_stride + dst_byte_base, tile[j],
                                static_cast<size_t>(chunk_pairs));
                }
            }
            ty += chunk_pairs * 2;
        }
        return;
    }
    for (int ty = y1; ty <= y2; ty += 16) {
        for (int tx = x1; tx <= x2; tx += 16) {
            const int ey = ty + 15 < y2 ? ty + 15 : y2, ex = tx + 15 < x2 ? tx + 15 : x2;
            for (int y = ty; y <= ey; ++y) {
                const auto* row = pixels + size_t(y - origin_y) * stride;
                const int py = base_py + (y - y1) * dy_py;
                if (unsigned(py) >= unsigned(panel_h)) {
                    continue;
                }
                int px = base_px + (tx - x1) * dx_px;
                for (int x = tx; x <= ex;) {
                    if (unsigned(px) >= unsigned(panel_w)) {
                        ++x;
                        px += dx_px;
                        continue;
                    }
                    const int neighbour = px + dx_px;
                    const bool pair = x < ex && (px & 1) == (dx_px < 0) && unsigned(neighbour) < unsigned(panel_w);
                    const unsigned first = kEpdOutputGray4[row[x - origin_x]];
                    const int offset = (pair && neighbour < px ? neighbour : px) / 2;
                    auto& dst = fb[size_t(py) * (panel_w / 2) + offset];
                    if (pair) {
                        const unsigned second = kEpdOutputGray4[row[x + 1 - origin_x]];
                        dst = dx_px > 0 ? first | (second << 4) : second | (first << 4);
                    } else {
                        const unsigned shift = (px & 1) * 4;
                        dst = (dst & ~(15u << shift)) | (first << shift);
                    }
                    const int step = pair ? 2 : 1;
                    x += step;
                    px += step * dx_px;
                }
            }
        }
    }
}

static inline __attribute__((always_inline)) unsigned EpdI1White(const uint8_t* row, int bit) {
    return (row[bit >> 3] >> (7 - (bit & 7))) & 1;
}
static inline __attribute__((always_inline)) void EpdWriteBinaryPixel(uint8_t* fb, int px, int py, int panel_w,
                                                                      int panel_h, unsigned white) {
    if (unsigned(px) >= unsigned(panel_w) || unsigned(py) >= unsigned(panel_h)) {
        return;
    }
    auto& dst = fb[py * (panel_w / 2) + px / 2];
    const unsigned shift = (px & 1) * 4, mask = 15u << shift;
    dst = (dst & ~mask) | ((0u - white) & mask);
}
// 沿映射到面板 X 轴的逻辑方向成对写入，竖屏走 64 字节缓存行片上转置，整行顺序写入 PSRAM。
// 奇数边缘和裁剪边界保留相邻半字节。
[[maybe_unused]] static __attribute__((noinline, optimize("O3"))) void EpdBlitI1(
    uint8_t* fb, const uint8_t* bits, int stride, int origin_x, int origin_y, int x1, int y1, int x2, int y2,
    int panel_w, int panel_h, int base_px, int base_py, int dx_px, int dx_py, int dy_px, int dy_py) {
    const bool portrait = dx_px == 0 && dy_py == 0 && (dx_py == 1 || dx_py == -1) && (dy_px == 1 || dy_px == -1);
    const bool landscape = dx_py == 0 && dy_px == 0 && (dx_px == 1 || dx_px == -1) && (dy_py == 1 || dy_py == -1);
    // 小面积横屏脏区沿用逐像素路径。
    if ((panel_w & 1) || (!portrait && !landscape) ||
        (landscape && int64_t(x2 - x1 + 1) * (y2 - y1 + 1) <= 4096)) {
        EpdBlitScalar(fb, bits, stride, origin_x, origin_y, x1, y1, x2, y2, panel_w, panel_h, base_px, base_py, dx_px,
                      dx_py, dy_px, dy_py, true);
        return;
    }
    if (portrait) {
        int vx1 = 0, vy1 = 0, vx2 = 0, vy2 = 0;
        if (!EpdClampPortraitRect(x1, y1, x2, y2, panel_w, panel_h, base_px, base_py, dx_py, dy_px, vx1, vy1, vx2,
                                  vy2)) {
            return;
        }
        const size_t fb_stride = static_cast<size_t>(panel_w / 2);
        auto emit_single_row = [&](int y) {
            const int px = base_px + (y - y1) * dy_px;
            const unsigned shift = static_cast<unsigned>(px & 1) * 4u;
            const uint8_t mask = static_cast<uint8_t>(15u << shift);
            const size_t byte_off = static_cast<size_t>(px >> 1);
            const auto* row = bits + static_cast<size_t>(y - origin_y) * stride;
            int py = base_py + (vx1 - x1) * dx_py;
            for (int x = vx1; x <= vx2; ++x, py += dx_py) {
                const unsigned white = EpdI1White(row, x - origin_x);
                auto& dst = fb[static_cast<size_t>(py) * fb_stride + byte_off];
                dst = static_cast<uint8_t>((dst & ~mask) | ((0u - white) & mask));
            }
        };
        const int px_first = base_px + (vy1 - y1) * dy_px;
        if ((px_first & 1) != (dy_px < 0)) {
            emit_single_row(vy1++);
            if (vy1 > vy2) {
                return;
            }
        }
        if (((vy2 - vy1 + 1) & 1) != 0) {
            emit_single_row(vy2--);
            if (vy1 > vy2) {
                return;
            }
        }
        // 128 逻辑行（64 连续字节）× 16 逻辑列片上转置，全缓存行顺序回写 fb，彻底消除跨行抖动。
        alignas(16) uint8_t tile[16][64];
        for (int ty = vy1; ty <= vy2;) {
            const int rem_pairs = (vy2 - ty + 1) / 2;
            const int px0 = base_px + (ty - y1) * dy_px;
            int chunk_pairs = 0;
            size_t dst_byte_base = 0;
            if (dy_px > 0) {
                const int off = px0 >> 1;
                chunk_pairs = std::min(rem_pairs, 64 - (off & 63));
                dst_byte_base = static_cast<size_t>(off);
            } else {
                const int off_hi = (px0 - 1) >> 1;
                chunk_pairs = std::min(rem_pairs, (off_hi & 63) + 1);
                dst_byte_base = static_cast<size_t>(off_hi - chunk_pairs + 1);
            }
            for (int tx = vx1; tx <= vx2; tx += 16) {
                const int w = std::min(16, vx2 - tx + 1);
                const int bit0 = tx - origin_x;
                const int byte0 = bit0 >> 3;
                const int shift = bit0 & 7;
                const int last_byte = (bit0 + w - 1) >> 3;
                const bool need_b1 = last_byte >= byte0 + 1;
                const bool need_b2 = last_byte >= byte0 + 2;
                const uint32_t mask_w = w == 16 ? 0xFFFFu : (((1u << w) - 1u) << (16 - w));
                const uint8_t* first_row = bits + static_cast<size_t>(ty - origin_y) * stride;
                const bool bg_white = ((first_row[byte0] >> (7 - shift)) & 1u) != 0;
                const uint8_t bg_byte = bg_white ? 0xFFu : 0x00u;
                for (int j = 0; j < w; ++j) {
                    std::memset(tile[j], bg_byte, static_cast<size_t>(chunk_pairs));
                }
                const bool aligned16 = (shift == 0 && w == 16);
                for (int k = 0; k < chunk_pairs; ++k) {
                    const auto* r0 = bits + static_cast<size_t>(ty + 2 * k - origin_y) * stride;
                    const auto* r1 = r0 + stride;
                    uint32_t b0, b1;
                    if (aligned16) {
                        b0 = (static_cast<uint32_t>(r0[byte0]) << 8) | static_cast<uint32_t>(r0[byte0 + 1]);
                        b1 = (static_cast<uint32_t>(r1[byte0]) << 8) | static_cast<uint32_t>(r1[byte0 + 1]);
                    } else {
                        uint32_t m0 = static_cast<uint32_t>(r0[byte0]) << 16;
                        uint32_t m1 = static_cast<uint32_t>(r1[byte0]) << 16;
                        if (need_b1) {
                            m0 |= static_cast<uint32_t>(r0[byte0 + 1]) << 8;
                            m1 |= static_cast<uint32_t>(r1[byte0 + 1]) << 8;
                        }
                        if (need_b2) {
                            m0 |= static_cast<uint32_t>(r0[byte0 + 2]);
                            m1 |= static_cast<uint32_t>(r1[byte0 + 2]);
                        }
                        b0 = ((m0 << shift) >> 8) & mask_w;
                        b1 = ((m1 << shift) >> 8) & mask_w;
                    }
                    const uint32_t diff = bg_white ? ((~(b0 & b1)) & mask_w) : ((b0 | b1) & mask_w);
                    if (diff == 0) {
                        continue;
                    }
                    const uint32_t lo = dy_px > 0 ? b0 : b1;
                    const uint32_t hi = dy_px > 0 ? b1 : b0;
                    const int col = dy_px > 0 ? k : (chunk_pairs - 1 - k);
                    auto emit4 = [&](int j0, unsigned shift_base) {
                        const int lim = j0 + 4 < w ? j0 + 4 : w;
                        for (int j = j0; j < lim; ++j) {
                            const unsigned b = shift_base - static_cast<unsigned>(j - j0);
                            tile[j][col] = static_cast<uint8_t>(((0u - ((lo >> b) & 1u)) & 0x0Fu) |
                                                                ((0u - ((hi >> b) & 1u)) & 0xF0u));
                        }
                    };
                    if (diff & 0xF000u) emit4(0, 15);
                    if (diff & 0x0F00u) emit4(4, 11);
                    if (diff & 0x00F0u) emit4(8, 7);
                    if (diff & 0x000Fu) emit4(12, 3);
                }
                int py = base_py + (tx - x1) * dx_py;
                for (int j = 0; j < w; ++j, py += dx_py) {
                    std::memcpy(fb + static_cast<size_t>(py) * fb_stride + dst_byte_base, tile[j],
                                static_cast<size_t>(chunk_pairs));
                }
            }
            ty += chunk_pairs * 2;
        }
        return;
    }
    for (int ty = y1; ty <= y2; ty += 16) {
        for (int tx = x1; tx <= x2; tx += 16) {
            const int ey = ty + 15 < y2 ? ty + 15 : y2, ex = tx + 15 < x2 ? tx + 15 : x2;
            for (int y = ty; y <= ey; ++y) {
                const auto* row = bits + size_t(y - origin_y) * stride;
                const int py = base_py + (y - y1) * dy_py;
                if (unsigned(py) >= unsigned(panel_h)) {
                    continue;
                }
                int px = base_px + (tx - x1) * dx_px;
                for (int x = tx; x <= ex;) {
                    const int neighbour = px + dx_px;
                    const bool pair = x < ex && (px & 1) == (dx_px < 0) && unsigned(px) < unsigned(panel_w) &&
                                      unsigned(neighbour) < unsigned(panel_w);
                    const unsigned first = EpdI1White(row, x - origin_x);
                    if (pair) {
                        const unsigned second = EpdI1White(row, x + 1 - origin_x);
                        const int offset = (px < neighbour ? px : neighbour) / 2;
                        fb[py * (panel_w / 2) + offset] =
                            dx_px > 0 ? first * 15 + second * 240 : first * 240 + second * 15;
                    } else {
                        EpdWriteBinaryPixel(fb, px, py, panel_w, panel_h, first);
                    }
                    const int step = pair ? 2 : 1;
                    x += step;
                    px += step * dx_px;
                }
            }
        }
    }
}
