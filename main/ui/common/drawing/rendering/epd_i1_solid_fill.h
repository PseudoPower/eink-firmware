#pragma once
#include <stdint.h>
#include <string.h>

// I1 is MSB-first. Preserve neighboring pixels in the first/last byte.
static inline void epd_i1_solid_fill(uint8_t* dst, int32_t width, int32_t height, int32_t stride, unsigned offset,
                                     int white) {
    if (width <= 0 || height <= 0) {
        return;
    }
    offset &= 7;
    for (int32_t y = 0; y < height; ++y) {
        uint8_t* row = dst;
        unsigned remaining = (unsigned)width;
        if (offset) {
            const unsigned count = remaining < 8 - offset ? remaining : 8 - offset;
            const uint8_t mask = (uint8_t)((0xffu >> offset) & (0xffu << (8 - offset - count)));
            *row = white ? (uint8_t)(*row | mask) : (uint8_t)(*row & ~mask);
            ++row;
            remaining -= count;
        }
        const unsigned bytes = remaining / 8;
        if (bytes) {
            memset(row, white ? 0xff : 0, bytes);
        }
        row += bytes;
        const unsigned tail = remaining % 8;
        if (tail) {
            const uint8_t mask = (uint8_t)(0xffu << (8 - tail));
            *row = white ? (uint8_t)(*row | mask) : (uint8_t)(*row & ~mask);
        }
        dst += stride;
    }
}

// Public LVGL blend hook, injected only into the I1 translation unit.
// Opaque L8 pages: pack thresholded pixels per store, fast-skipping uniform 32/8-pixel white/black runs.
static inline __attribute__((optimize("O3"))) void epd_i1_l8_copy_ex(uint8_t* dst, const uint8_t* src, int32_t width,
                                                                     int32_t height, int32_t dst_stride,
                                                                     int32_t src_stride, unsigned offset,
                                                                     unsigned threshold, int invert) {
    if (width <= 0 || height <= 0) {
        return;
    }
    offset &= 7;
    const uint8_t white_byte = invert ? 0x00u : (threshold < 255u ? 0xffu : 0x00u);
    const uint8_t black_byte = invert ? (threshold < 255u ? 0xffu : 0x00u) : 0x00u;
    const uint32_t white_word = (uint32_t)white_byte * 0x01010101u;
    const uint32_t black_word = (uint32_t)black_byte * 0x01010101u;
    for (int32_t y = 0; y < height; ++y) {
        int32_t x = 0;
        if (offset) {
            const int32_t n = width < (int32_t)(8 - offset) ? width : (int32_t)(8 - offset);
            uint8_t bits = 0, mask = 0;
            for (; x < n; ++x) {
                const uint8_t bit = (uint8_t)(1u << (7 - offset - x));
                const unsigned lum = invert ? (255u - src[x]) : (unsigned)src[x];
                mask |= bit;
                if (lum > threshold) {
                    bits |= bit;
                }
            }
            dst[0] = (uint8_t)((dst[0] & ~mask) | bits);
        }
        int32_t byte_idx = (x + (int32_t)offset) >> 3;
        for (; x + 32 <= width; x += 32, byte_idx += 4) {
            uint32_t w0, w1, w2, w3, w4, w5, w6, w7;
            memcpy(&w0, src + x + 0, 4);
            memcpy(&w1, src + x + 4, 4);
            memcpy(&w2, src + x + 8, 4);
            memcpy(&w3, src + x + 12, 4);
            memcpy(&w4, src + x + 16, 4);
            memcpy(&w5, src + x + 20, 4);
            memcpy(&w6, src + x + 24, 4);
            memcpy(&w7, src + x + 28, 4);
            if ((w0 & w1 & w2 & w3 & w4 & w5 & w6 & w7) == 0xffffffffu) {
                memcpy(dst + byte_idx, &white_word, 4);
                continue;
            }
            if ((w0 | w1 | w2 | w3 | w4 | w5 | w6 | w7) == 0u) {
                memcpy(dst + byte_idx, &black_word, 4);
                continue;
            }
            const uint32_t pair_lo[4] = {w0, w2, w4, w6};
            const uint32_t pair_hi[4] = {w1, w3, w5, w7};
            for (int k = 0; k < 4; ++k) {
                const uint32_t a = pair_lo[k];
                const uint32_t b = pair_hi[k];
                if ((a & b) == 0xffffffffu) {
                    dst[byte_idx + k] = white_byte;
                } else if ((a | b) == 0u) {
                    dst[byte_idx + k] = black_byte;
                } else if (!invert) {
                    dst[byte_idx + k] = (uint8_t)((((a & 0xffu) > threshold) << 7) |
                                                  ((((a >> 8) & 0xffu) > threshold) << 6) |
                                                  ((((a >> 16) & 0xffu) > threshold) << 5) |
                                                  (((a >> 24) > threshold) << 4) |
                                                  (((b & 0xffu) > threshold) << 3) |
                                                  ((((b >> 8) & 0xffu) > threshold) << 2) |
                                                  ((((b >> 16) & 0xffu) > threshold) << 1) |
                                                  (((b >> 24) > threshold) << 0));
                } else {
                    dst[byte_idx + k] = (uint8_t)((((255u - (a & 0xffu)) > threshold) << 7) |
                                                  (((255u - ((a >> 8) & 0xffu)) > threshold) << 6) |
                                                  (((255u - ((a >> 16) & 0xffu)) > threshold) << 5) |
                                                  (((255u - (a >> 24)) > threshold) << 4) |
                                                  (((255u - (b & 0xffu)) > threshold) << 3) |
                                                  (((255u - ((b >> 8) & 0xffu)) > threshold) << 2) |
                                                  (((255u - ((b >> 16) & 0xffu)) > threshold) << 1) |
                                                  (((255u - (b >> 24)) > threshold) << 0));
                }
            }
        }
        for (; x + 8 <= width; x += 8, ++byte_idx) {
            uint32_t w0, w1;
            memcpy(&w0, src + x, 4);
            memcpy(&w1, src + x + 4, 4);
            if ((w0 & w1) == 0xffffffffu) {
                dst[byte_idx] = white_byte;
            } else if ((w0 | w1) == 0u) {
                dst[byte_idx] = black_byte;
            } else if (!invert) {
                dst[byte_idx] = (uint8_t)((((w0 & 0xffu) > threshold) << 7) |
                                          ((((w0 >> 8) & 0xffu) > threshold) << 6) |
                                          ((((w0 >> 16) & 0xffu) > threshold) << 5) |
                                          (((w0 >> 24) > threshold) << 4) |
                                          (((w1 & 0xffu) > threshold) << 3) |
                                          ((((w1 >> 8) & 0xffu) > threshold) << 2) |
                                          ((((w1 >> 16) & 0xffu) > threshold) << 1) |
                                          (((w1 >> 24) > threshold) << 0));
            } else {
                dst[byte_idx] = (uint8_t)((((255u - (w0 & 0xffu)) > threshold) << 7) |
                                          (((255u - ((w0 >> 8) & 0xffu)) > threshold) << 6) |
                                          (((255u - ((w0 >> 16) & 0xffu)) > threshold) << 5) |
                                          (((255u - (w0 >> 24)) > threshold) << 4) |
                                          (((255u - (w1 & 0xffu)) > threshold) << 3) |
                                          (((255u - ((w1 >> 8) & 0xffu)) > threshold) << 2) |
                                          (((255u - ((w1 >> 16) & 0xffu)) > threshold) << 1) |
                                          (((255u - (w1 >> 24)) > threshold) << 0));
            }
        }
        if (x < width) {
            uint8_t bits = 0, mask = 0;
            for (; x < width; ++x) {
                const uint8_t bit = (uint8_t)(1u << (7 - ((x + offset) & 7)));
                const unsigned lum = invert ? (255u - src[x]) : (unsigned)src[x];
                mask |= bit;
                if (lum > threshold) {
                    bits |= bit;
                }
            }
            dst[byte_idx] = (uint8_t)((dst[byte_idx] & ~mask) | bits);
        }
        dst += dst_stride;
        src += src_stride;
    }
}

static inline __attribute__((optimize("O3"))) void epd_i1_l8_copy(uint8_t* dst, const uint8_t* src, int32_t width,
                                                                  int32_t height, int32_t dst_stride,
                                                                  int32_t src_stride, unsigned offset,
                                                                  unsigned threshold) {
    epd_i1_l8_copy_ex(dst, src, width, height, dst_stride, src_stride, offset, threshold, 0);
}

static inline __attribute__((optimize("O3"))) void epd_i1_i1_copy_ex(uint8_t* dst, const uint8_t* src, int32_t width,
                                                                     int32_t height, int32_t dst_stride,
                                                                     int32_t src_stride, unsigned dst_offset,
                                                                     unsigned src_x, int invert) {
    if (width <= 0 || height <= 0) {
        return;
    }
    dst_offset &= 7u;
    const unsigned src_byte0 = src_x >> 3;
    const unsigned src_offset = src_x & 7u;
    const uint8_t xor_byte = invert ? 0xffu : 0x00u;
    const uint32_t xor_word = invert ? 0xffffffffu : 0x00000000u;
    src += src_byte0;
    for (int32_t y = 0; y < height; ++y) {
        if (dst_offset == src_offset) {
            int32_t rem = width;
            uint8_t* d = dst;
            const uint8_t* s = src;
            if (dst_offset) {
                const unsigned head = rem < (int32_t)(8u - dst_offset) ? (unsigned)rem : (8u - dst_offset);
                const uint8_t mask = (uint8_t)((0xffu >> dst_offset) & (0xffu << (8u - dst_offset - head)));
                const uint8_t sv = (uint8_t)(s[0] ^ xor_byte);
                d[0] = (uint8_t)((d[0] & ~mask) | (sv & mask));
                ++d;
                ++s;
                rem -= (int32_t)head;
            }
            const int32_t full = rem >> 3;
            if (full > 0) {
                if (!invert) {
                    memcpy(d, s, (size_t)full);
                } else {
                    int32_t bi = 0;
                    for (; bi + 4 <= full; bi += 4) {
                        uint32_t w;
                        memcpy(&w, s + bi, 4);
                        w ^= xor_word;
                        memcpy(d + bi, &w, 4);
                    }
                    for (; bi < full; ++bi) {
                        d[bi] = (uint8_t)(s[bi] ^ xor_byte);
                    }
                }
                d += full;
                s += full;
            }
            const unsigned tail = (unsigned)(rem & 7);
            if (tail) {
                const uint8_t mask = (uint8_t)(0xffu << (8u - tail));
                const uint8_t sv = (uint8_t)(s[0] ^ xor_byte);
                d[0] = (uint8_t)((d[0] & ~mask) | (sv & mask));
            }
        } else {
            // General bit-shifted I1->I1 copy (arbitrary src_offset and dst_offset, zero OOB reads).
            int32_t x = 0;
            const int32_t last_src_byte = (int32_t)((src_offset + (unsigned)width - 1u) >> 3);
            if (dst_offset) {
                const int32_t head = width < (int32_t)(8u - dst_offset) ? width : (int32_t)(8u - dst_offset);
                const uint8_t mask = (uint8_t)((0xffu >> dst_offset) & (0xffu << (8u - dst_offset - (unsigned)head)));
                uint32_t bits16 = ((uint32_t)(uint8_t)(src[0] ^ xor_byte)) << 8;
                if (last_src_byte >= 1) {
                    bits16 |= (uint32_t)(uint8_t)(src[1] ^ xor_byte);
                }
                const uint8_t aligned = (uint8_t)(((bits16 << src_offset) >> 8) >> dst_offset);
                dst[0] = (uint8_t)((dst[0] & ~mask) | (aligned & mask));
                x += head;
            }
            int32_t dbyte = (x + (int32_t)dst_offset) >> 3;
            const unsigned sbit_shift = (src_offset + (unsigned)x) & 7u;
            for (; x + 8 <= width; x += 8, ++dbyte) {
                const int32_t sb = (int32_t)((src_offset + (unsigned)x) >> 3);
                uint8_t out_b;
                if (sbit_shift == 0) {
                    out_b = (uint8_t)(src[sb] ^ xor_byte);
                } else {
                    const uint8_t b0 = (uint8_t)(src[sb] ^ xor_byte);
                    const uint8_t b1 = (uint8_t)(src[sb + 1] ^ xor_byte);
                    out_b = (uint8_t)((b0 << sbit_shift) | (b1 >> (8u - sbit_shift)));
                }
                dst[dbyte] = out_b;
            }
            if (x < width) {
                const unsigned tail = (unsigned)(width - x);
                const uint8_t mask = (uint8_t)(0xffu << (8u - tail));
                const int32_t sb = (int32_t)((src_offset + (unsigned)x) >> 3);
                const unsigned sh = (src_offset + (unsigned)x) & 7u;
                uint32_t bits16 = ((uint32_t)(uint8_t)(src[sb] ^ xor_byte)) << 8;
                if (sb + 1 <= last_src_byte) {
                    bits16 |= (uint32_t)(uint8_t)(src[sb + 1] ^ xor_byte);
                }
                const uint8_t aligned = (uint8_t)((bits16 << sh) >> 8);
                dst[dbyte] = (uint8_t)((dst[dbyte] & ~mask) | (aligned & mask));
            }
        }
        dst += dst_stride;
        src += src_stride;
    }
}

static inline __attribute__((optimize("O3"))) void epd_i1_i1_copy(uint8_t* dst, const uint8_t* src, int32_t width,
                                                                  int32_t height, int32_t dst_stride,
                                                                  int32_t src_stride, unsigned offset) {
    epd_i1_i1_copy_ex(dst, src, width, height, dst_stride, src_stride, offset, 0u, 0);
}

#define LV_DRAW_SW_I1_BLEND_NORMAL_TO_I1(dsc)                                                                     \
    (epd_i1_i1_copy((uint8_t*)(dsc)->dest_buf, (const uint8_t*)(dsc)->src_buf, (dsc)->dest_w, (dsc)->dest_h,      \
                    (dsc)->dest_stride, (dsc)->src_stride, (unsigned)((dsc)->relative_area.x1 % 8)),              \
     LV_RESULT_OK)

#define LV_DRAW_SW_L8_BLEND_NORMAL_TO_I1(dsc)                                                                    \
    (epd_i1_l8_copy((uint8_t*)(dsc)->dest_buf, (dsc)->src_buf, (dsc)->dest_w, (dsc)->dest_h, (dsc)->dest_stride, \
                    (dsc)->src_stride, (unsigned)((dsc)->relative_area.x1 % 8), LV_DRAW_SW_I1_LUM_THRESHOLD),    \
     LV_RESULT_OK)

#define LV_DRAW_SW_COLOR_BLEND_TO_I1(dsc)                                                           \
    (epd_i1_solid_fill((uint8_t*)(dsc)->dest_buf, (dsc)->dest_w, (dsc)->dest_h, (dsc)->dest_stride, \
                       (unsigned)((dsc)->relative_area.x1 % 8),                                     \
                       lv_color_luminance((dsc)->color) / (LV_DRAW_SW_I1_LUM_THRESHOLD + 1) != 0),  \
     LV_RESULT_OK)
