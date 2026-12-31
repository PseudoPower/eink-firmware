#pragma once

#include <cstdint>
#include <vector>
#include <utility>
#if defined(__has_include)
#if __has_include(<sdkconfig.h>)
#include <sdkconfig.h>
#endif
#endif
#if !defined(CONFIG_EINK_MINIMAL_UI)
#include <lvgl.h>

// 标记零拷贝内存 I1 位图（无调色板头、MSB-first、1=白 0=黑），供自定义解码器直通。
inline constexpr uint16_t kRasterImageDirectI1Flag = LV_IMAGE_FLAGS_USER5;
#endif

// 拥有 L8 灰度或零拷贝 I1 二值像素的共享图像值；LVGL 描述符由 BindDsc 绑定。
struct RasterImage {
#if !defined(CONFIG_EINK_MINIMAL_UI)
    lv_image_dsc_t dsc{};         // 借用当前对象像素的界面描述符
#endif
    std::vector<uint8_t> pixels;  // 拥有像素；dsc.data 指向此处
    uint16_t width = 0;           // 像素宽度
    uint16_t height = 0;          // 像素高度
    uint16_t stride = 0;          // 行字节步长（0 表示按格式自动推导）
    bool binary_i1 = false;       // true 为 1-bit MSB-first I1，false 为 L8

    RasterImage() = default;
    RasterImage(const RasterImage& other)
        : pixels(other.pixels),
          width(other.width),
          height(other.height),
          stride(other.stride),
          binary_i1(other.binary_i1) {
        BindDsc();
    }
    RasterImage(RasterImage&& other) noexcept
        : pixels(std::move(other.pixels)),
          width(other.width),
          height(other.height),
          stride(other.stride),
          binary_i1(other.binary_i1) {
        BindDsc();
        other.Reset();
    }
    RasterImage& operator=(const RasterImage& other) {
        if (this != &other) {
            pixels = other.pixels;
            width = other.width;
            height = other.height;
            stride = other.stride;
            binary_i1 = other.binary_i1;
            BindDsc();
        }
        return *this;
    }
    RasterImage& operator=(RasterImage&& other) noexcept {
        if (this != &other) {
            pixels = std::move(other.pixels);
            width = other.width;
            height = other.height;
            stride = other.stride;
            binary_i1 = other.binary_i1;
            BindDsc();
            other.Reset();
        }
        return *this;
    }

    bool empty() const {
        return pixels.empty() || width == 0 || height == 0;
    }

    void Reset() {
        pixels.clear();
        width = 0;
        height = 0;
        stride = 0;
        binary_i1 = false;
#if !defined(CONFIG_EINK_MINIMAL_UI)
        dsc = {};
#endif
    }

    void BindDsc() {
#if !defined(CONFIG_EINK_MINIMAL_UI)
        if (empty()) {
            dsc = {};
            return;
        }
        dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
        dsc.header.w = width;
        dsc.header.h = height;
        if (binary_i1) {
            dsc.header.cf = LV_COLOR_FORMAT_I1;
            dsc.header.flags = kRasterImageDirectI1Flag;
            dsc.header.stride = stride ? stride : static_cast<uint16_t>((width + 7u) >> 3);
        } else {
            dsc.header.cf = LV_COLOR_FORMAT_L8;
            dsc.header.flags = 0;
            dsc.header.stride = stride ? stride : width;
        }
        dsc.data_size = pixels.size();
        dsc.data = pixels.data();
#endif
    }
};
