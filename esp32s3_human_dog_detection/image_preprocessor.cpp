#include "image_preprocessor.h"
#include "img_converters.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include <cmath>
#include <algorithm>

static const char* TAG = "PREPROCESSOR";

ImagePreprocessor::ImagePreprocessor() {}
ImagePreprocessor::~ImagePreprocessor() {}

bool ImagePreprocessor::ResizeRGB565ToQuantizedTensor(const camera_fb_t* src_fb,
                                                     int8_t* dst_tensor,
                                                     int dst_w,
                                                     int dst_h,
                                                     float input_scale,
                                                     int32_t input_zero_point,
                                                     int dst_channels) {
    if (!src_fb || !src_fb->buf || !dst_tensor || dst_w <= 0 || dst_h <= 0) {
        ESP_LOGE(TAG, "Invalid buffer pointers or dimensions");
        return false;
    }

    const int src_w = src_fb->width;
    const int src_h = src_fb->height;
    const uint16_t* src_pixels = (const uint16_t*)src_fb->buf;

    // Aspect-ratio preserving square center-crop (zero geometric distortion)
    int crop_x = 0;
    int crop_y = 0;
    int crop_w = src_w;
    int crop_h = src_h;

    if (src_w > src_h) {
        crop_w = src_h;
        crop_x = (src_w - src_h) / 2;
    } else if (src_h > src_w) {
        crop_h = src_w;
        crop_y = (src_h - src_w) / 2;
    }

    // Fixed-point precision Q16
    const int32_t x_ratio = ((crop_w - 1) << 16) / dst_w;
    const int32_t y_ratio = ((crop_h - 1) << 16) / dst_h;
    const int32_t x_offset_fp = crop_x << 16;
    const int32_t y_offset_fp = crop_y << 16;

    (void)input_scale;
    (void)input_zero_point;
    int dst_idx = 0;

    for (int y = 0; y < dst_h; ++y) {
        const int32_t src_y_fp = (y * y_ratio) + y_offset_fp;
        const int y_low = src_y_fp >> 16;
        const int y_high = (y_low + 1 < src_h) ? (y_low + 1) : y_low;
        const int32_t y_weight = src_y_fp & 0xFFFF;
        const int32_t y_weight_inv = 0x10000 - y_weight;

        const uint16_t* row_low = &src_pixels[y_low * src_w];
        const uint16_t* row_high = &src_pixels[y_high * src_w];

        for (int x = 0; x < dst_w; ++x) {
            const int32_t src_x_fp = (x * x_ratio) + x_offset_fp;
            const int x_low = src_x_fp >> 16;
            const int x_high = (x_low + 1 < src_w) ? (x_low + 1) : x_low;
            const int32_t x_weight = src_x_fp & 0xFFFF;
            const int32_t x_weight_inv = 0x10000 - x_weight;

            // 4 neighbor pixels (RGB565)
            uint8_t r00, g00, b00;
            uint8_t r10, g10, b10;
            uint8_t r01, g01, b01;
            uint8_t r11, g11, b11;

            DecodeRGB565Pixel(row_low[x_low],   r00, g00, b00);
            DecodeRGB565Pixel(row_low[x_high],  r10, g10, b10);
            DecodeRGB565Pixel(row_high[x_low],  r01, g01, b01);
            DecodeRGB565Pixel(row_high[x_high], r11, g11, b11);

            // Bilinear interpolation in 32-bit fixed point (Q16)
            // Top and bottom horizontal blends
            const int32_t top_r = (r00 * x_weight_inv + r10 * x_weight) >> 16;
            const int32_t top_g = (g00 * x_weight_inv + g10 * x_weight) >> 16;
            const int32_t top_b = (b00 * x_weight_inv + b10 * x_weight) >> 16;

            const int32_t bot_r = (r01 * x_weight_inv + r11 * x_weight) >> 16;
            const int32_t bot_g = (g01 * x_weight_inv + g11 * x_weight) >> 16;
            const int32_t bot_b = (b01 * x_weight_inv + b11 * x_weight) >> 16;

            // Vertical blend
            const uint8_t interp_r = (uint8_t)((top_r * y_weight_inv + bot_r * y_weight) >> 16);
            const uint8_t interp_g = (uint8_t)((top_g * y_weight_inv + bot_g * y_weight) >> 16);
            const uint8_t interp_b = (uint8_t)((top_b * y_weight_inv + bot_b * y_weight) >> 16);

            // INT8 Quantization: TFLite Micro person_detect & MobileNet INT8
            // Pixel uint8 [0..255] maps directly to int8 [-128..127] by subtracting 128
            if (dst_channels == 1) {
                // Grayscale luminance: Y = 0.299R + 0.587G + 0.114B
                const uint8_t gray = (uint8_t)((interp_r * 77 + interp_g * 150 + interp_b * 29) >> 8);
                dst_tensor[dst_idx++] = (int8_t)((int16_t)gray - 128);
            } else {
                dst_tensor[dst_idx++] = (int8_t)((int16_t)interp_r - 128);
                dst_tensor[dst_idx++] = (int8_t)((int16_t)interp_g - 128);
                dst_tensor[dst_idx++] = (int8_t)((int16_t)interp_b - 128);
            }
        }
    }

    return true;
}

bool ImagePreprocessor::ResizeJPEGToQuantizedTensor(const camera_fb_t* src_fb,
                                                   int8_t* dst_tensor,
                                                   int dst_w,
                                                   int dst_h,
                                                   float input_scale,
                                                   int32_t input_zero_point,
                                                   int dst_channels) {
    if (!src_fb || !src_fb->buf || src_fb->format != PIXFORMAT_JPEG) {
        ESP_LOGE(TAG, "Source buffer is not JPEG");
        return false;
    }

    // 1. Auto-detect real image dimensions from JPEG SOF marker (supports 128x128 webcam, 640x480 VGA, etc.)
    int real_w = src_fb->width;
    int real_h = src_fb->height;
    const uint8_t* data = src_fb->buf;
    const size_t len = src_fb->len;

    if (data && len >= 4 && data[0] == 0xFF && data[1] == 0xD8) {
        size_t i = 2;
        while (i + 8 < len) {
            if (data[i] != 0xFF) { i++; continue; }
            while (i < len && data[i] == 0xFF) { i++; }
            if (i >= len) break;
            uint8_t marker = data[i];
            if (marker == 0xC0 || marker == 0xC1 || marker == 0xC2) {
                if (i + 7 < len) {
                    real_h = (data[i + 4] << 8) | data[i + 5];
                    real_w = (data[i + 6] << 8) | data[i + 7];
                }
                break;
            }
            if (marker == 0xD9 || marker == 0xDA) break;
            if (marker == 0x00) { i++; continue; }
            if (i + 2 >= len) break;
            uint16_t block_len = (data[i + 1] << 8) | data[i + 2];
            i += 1 + block_len;
        }
    }

    // 2. FAST-PATH: If JPEG is already at target model resolution (128x128 from webcam),
    // decode directly to raw 24-bit RGB888 with fmt2rgb888.
    // Zero downscaling, zero memory overrun, zero RGB565 endian bugs!
    if (real_w == dst_w && real_h == dst_h && dst_channels == 3) {
        static uint8_t* s_rgb888_scratch = nullptr;
        if (!s_rgb888_scratch) {
            s_rgb888_scratch = (uint8_t*)heap_caps_malloc(dst_w * dst_h * 3, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (!s_rgb888_scratch) {
                s_rgb888_scratch = (uint8_t*)malloc(dst_w * dst_h * 3);
            }
        }
        if (s_rgb888_scratch) {
            bool ok = fmt2rgb888(src_fb->buf, src_fb->len, PIXFORMAT_JPEG, s_rgb888_scratch);
            if (ok) {
                // fmt2rgb888 decodes JPEG into BGR layout: [B, G, R, B, G, R...]
                // Map to canonical RGB INT8: dst[0]=Red, dst[1]=Green, dst[2]=Blue
                const int num_pixels = dst_w * dst_h;
                for (int i = 0; i < num_pixels; ++i) {
                    const uint8_t b = s_rgb888_scratch[i * 3 + 0];
                    const uint8_t g = s_rgb888_scratch[i * 3 + 1];
                    const uint8_t r = s_rgb888_scratch[i * 3 + 2];
                    dst_tensor[i * 3 + 0] = (int8_t)((int16_t)r - 128);
                    dst_tensor[i * 3 + 1] = (int8_t)((int16_t)g - 128);
                    dst_tensor[i * 3 + 2] = (int8_t)((int16_t)b - 128);
                }
                return true;
            }
        }
    }

    // 3. GENERAL-PATH: For hardware camera sensor frames (e.g. 640x480 VGA)
    static uint16_t* s_rgb565_scratch = nullptr;
    const size_t max_scratch_pixels = 320 * 240;
    if (!s_rgb565_scratch) {
        s_rgb565_scratch = (uint16_t*)heap_caps_malloc(max_scratch_pixels * sizeof(uint16_t), MALLOC_CAP_SPIRAM);
        if (!s_rgb565_scratch) {
            ESP_LOGE(TAG, "Failed to allocate PSRAM scratch buffer for JPEG decode");
            return false;
        }
    }

    auto scale = JPG_SCALE_NONE;
    int scale_div = 1;
    if (real_w >= 1280 || real_h >= 720) {
        scale = JPG_SCALE_8X;
        scale_div = 8;
    } else if (real_w >= 640 || real_h >= 480) {
        scale = JPG_SCALE_4X;
        scale_div = 4;
    } else if (real_w >= 256 || real_h >= 256) {
        scale = JPG_SCALE_2X;
        scale_div = 2;
    } else {
        scale = JPG_SCALE_NONE;
        scale_div = 1;
    }

    const int scaled_w = real_w / scale_div;
    const int scaled_h = real_h / scale_div;

    bool ok = jpg2rgb565(src_fb->buf, src_fb->len, (uint8_t*)s_rgb565_scratch, scale);
    if (!ok) {
        ESP_LOGE(TAG, "jpg2rgb565 decode failed");
        return false;
    }

    camera_fb_t decoded_fb;
    decoded_fb.buf    = (uint8_t*)s_rgb565_scratch;
    decoded_fb.len    = scaled_w * scaled_h * 2;
    decoded_fb.width  = scaled_w;
    decoded_fb.height = scaled_h;
    decoded_fb.format = PIXFORMAT_RGB565;

    return ResizeRGB565ToQuantizedTensor(&decoded_fb, dst_tensor, dst_w, dst_h, input_scale, input_zero_point, dst_channels);
}
