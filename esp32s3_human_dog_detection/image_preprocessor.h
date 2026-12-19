#pragma once

#include <stdint.h>
#include <stddef.h>
#include "esp_camera.h"
#include "img_converters.h"
#include "app_config.h"

class ImagePreprocessor {
public:
    ImagePreprocessor();
    ~ImagePreprocessor();

    /**
     * @brief Resize an RGB565 camera buffer to an INT8 quantized tensor using fixed-point bilinear interpolation.
     * 
     * @param src_fb Source camera framebuffer (RGB565, 16 bits per pixel)
     * @param dst_tensor Target INT8 tensor buffer (size: dst_w * dst_h * dst_channels bytes)
     * @param dst_w Model input width
     * @param dst_h Model input height
     * @param input_scale TFLite input tensor quantization scale
     * @param input_zero_point TFLite input tensor quantization zero-point
     * @param dst_channels Target color channels (1 for Grayscale, 3 for RGB)
     * @return true on success, false on invalid inputs
     */
    static bool ResizeRGB565ToQuantizedTensor(const camera_fb_t* src_fb,
                                             int8_t* dst_tensor,
                                             int dst_w,
                                             int dst_h,
                                             float input_scale,
                                             int32_t input_zero_point,
                                             int dst_channels = MODEL_INPUT_CHANNELS);

    /**
     * @brief Converts a JPEG camera framebuffer to an INT8 tensor.
     * Fast 1/2 hardware-scaled IDCT decode followed by fixed-point Q16 downsampling.
     */
    static bool ResizeJPEGToQuantizedTensor(const camera_fb_t* src_fb,
                                           int8_t* dst_tensor,
                                           int dst_w,
                                           int dst_h,
                                           float input_scale,
                                           int32_t input_zero_point,
                                           int dst_channels = MODEL_INPUT_CHANNELS);

private:
    static inline void DecodeRGB565Pixel(uint16_t pixel, uint8_t &r, uint8_t &g, uint8_t &b) {
        // Because ESP32-camera jpg2rgb565 writes big-endian bytes (MSB then LSB) into buffer,
        // but Xtensa LX7 is little-endian, a 16-bit uint16_t read swaps MSB and LSB.
        // We byte-swap to restore canonical [RRRRRGGG GGGBBBBB] representation.
        const uint16_t be = __builtin_bswap16(pixel);

        // High 5 bits: Red (expand 5 to 8 bits)
        r = (uint8_t)((be >> 8) & 0xF8);
        r |= (r >> 5);

        // Middle 6 bits: Green (expand 6 to 8 bits)
        g = (uint8_t)((be >> 3) & 0xFC);
        g |= (g >> 6);

        // Low 5 bits: Blue (expand 5 to 8 bits)
        b = (uint8_t)((be << 3) & 0xF8);
        b |= (b >> 5);
    }
};
