#include "infra/inkbook/ibr_pal_image_esp32.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>

#include <esp_heap_caps.h>

#include "infra/image/image_decode.h"

struct ibr_pal_image_esp32_s {
    ikb_alloc_t alloc{};
};

namespace {

void *AllocPixels(ibr_pal_image_esp32_t *ctx, size_t bytes) {
    if (ctx != nullptr && ctx->alloc.alloc != nullptr) {
        return ctx->alloc.alloc(ctx->alloc.ctx, bytes);
    }
    return heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

void FreePixels(ibr_pal_image_esp32_t *ctx, void *ptr) {
    if (ptr == nullptr) {
        return;
    }
    if (ctx != nullptr && ctx->alloc.free != nullptr) {
        ctx->alloc.free(ctx->alloc.ctx, ptr);
    } else {
        heap_caps_free(ptr);
    }
}

ikb_err_t PalImageDecode(void *raw_ctx, const ikb_image_info_t * /*info*/,
                         const uint8_t *blob, size_t blob_len,
                         uint16_t want_w, uint16_t want_h, rd_bitmap_t *out) {
    if (out == nullptr) {
        return IKB_ERR_INVALID_ARG;
    }
    std::memset(out, 0, sizeof(*out));
    if (blob == nullptr || blob_len == 0u) {
        return IKB_ERR_INVALID_ARG;
    }

    auto *ctx = static_cast<ibr_pal_image_esp32_t *>(raw_ctx);
    const int max_w = (want_w > 0u) ? static_cast<int>(want_w) : 0;
    const int max_h = (want_h > 0u) ? static_cast<int>(want_h) : 0;

    RasterImage raster;
    ImageDecodeError derr = ImageDecodeError::kNone;
    if (!DecodeImageToL8(blob, blob_len, max_w, max_h, raster, nullptr, nullptr, &derr) ||
        raster.empty()) {
        if (derr == ImageDecodeError::kNoMemory) {
            return IKB_ERR_NOMEM;
        }
        if (derr == ImageDecodeError::kUnsupported) {
            return IKB_ERR_UNSUPPORTED;
        }
        if (derr == ImageDecodeError::kCancelled) {
            return IKB_ERR_ABORTED;
        }
        return IKB_ERR_FORMAT;
    }

    const uint16_t w = raster.width;
    const uint16_t h = raster.height;
    const size_t total = static_cast<size_t>(w) * static_cast<size_t>(h);
    auto *dst = static_cast<uint8_t *>(AllocPixels(ctx, total));
    if (dst == nullptr) {
        return IKB_ERR_NOMEM;
    }

    if (!raster.binary_i1) {
        const uint16_t src_stride = (raster.stride >= w) ? raster.stride : w;
        if (src_stride == w && raster.pixels.size() >= total) {
            std::memcpy(dst, raster.pixels.data(), total);
        } else {
            for (uint16_t y = 0u; y < h; ++y) {
                std::memcpy(dst + static_cast<size_t>(y) * w,
                            raster.pixels.data() + static_cast<size_t>(y) * src_stride,
                            w);
            }
        }
    } else {
        const uint16_t src_stride = raster.stride ? raster.stride : static_cast<uint16_t>((w + 7u) >> 3);
        for (uint16_t y = 0u; y < h; ++y) {
            const uint8_t *srow = raster.pixels.data() + static_cast<size_t>(y) * src_stride;
            uint8_t *drow = dst + static_cast<size_t>(y) * w;
            for (uint16_t x = 0u; x < w; ++x) {
                const uint8_t bit = static_cast<uint8_t>((srow[x >> 3] >> (7u - (x & 7u))) & 1u);
                drow[x] = bit ? 255u : 0u;
            }
        }
    }

    out->pixels = dst;
    out->width  = w;
    out->height = h;
    out->stride = w;
    return IKB_OK;
}

void PalImageRelease(void *raw_ctx, rd_bitmap_t *bmp) {
    if (bmp == nullptr) {
        return;
    }
    auto *ctx = static_cast<ibr_pal_image_esp32_t *>(raw_ctx);
    FreePixels(ctx, bmp->pixels);
    std::memset(bmp, 0, sizeof(*bmp));
}

}  // namespace

ikb_err_t ibr_pal_image_esp32_create(ibr_pal_image_esp32_t **out_img,
                                     const ikb_alloc_t *pixel_alloc) {
    if (out_img == nullptr) {
        return IKB_ERR_INVALID_ARG;
    }
    *out_img = nullptr;
    void *raw = heap_caps_malloc(sizeof(ibr_pal_image_esp32_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (raw == nullptr) {
        raw = heap_caps_malloc(sizeof(ibr_pal_image_esp32_t), MALLOC_CAP_8BIT);
    }
    if (raw == nullptr) {
        return IKB_ERR_NOMEM;
    }
    auto *img = new (raw) ibr_pal_image_esp32_t();
    if (pixel_alloc != nullptr) {
        img->alloc = *pixel_alloc;
    }
    *out_img = img;
    return IKB_OK;
}

void ibr_pal_image_esp32_destroy(ibr_pal_image_esp32_t *img) {
    if (img == nullptr) {
        return;
    }
    img->~ibr_pal_image_esp32_s();
    heap_caps_free(img);
}

void ibr_pal_image_esp32_bind(ibr_pal_image_esp32_t *img, ibr_pal_t *inout_pal) {
    if (img == nullptr || inout_pal == nullptr) {
        return;
    }
    inout_pal->image_decoder.decode  = PalImageDecode;
    inout_pal->image_decoder.release = PalImageRelease;
    inout_pal->image_decoder.ctx     = img;
}
