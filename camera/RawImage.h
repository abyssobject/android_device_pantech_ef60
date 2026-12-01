/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <vector>

#include <system/graphics.h>

namespace android {
namespace hardware {
namespace camera {
namespace provider {
namespace implementation {
namespace raw {

// Software image path for MIPI packed RAW10 Bayer frames (4 pixels in 5 bytes:
// bytes 0..3 are the high 8 bits, byte 4 holds the four 2-bit remainders). Only
// the high 8 bits are used: the outputs are 8 bit.

struct Geometry {
    uint16_t width;
    uint16_t height;
    uint8_t redX;       // column and row parity of the red pixels
    uint8_t redY;
    uint8_t black;      // black level in 8-bit units (10-bit level / 4)
};

// Averages over a sparse grid of Bayer cells, black level removed, 1.0 = white level
struct Stats {
    float allR, allG, allB; // of all cells (exposure)
    float r, g, b;          // of the cells that are neither dark nor clipped (colour)
    bool colorValid;        // enough such cells for r, g, b to mean something
};

Stats measure(const Geometry& geo, const uint8_t* data, uint32_t bytesPerLine);

// raw 8-bit value -> black level, white balance gain and sRGB gamma, per channel
struct Tone {
    uint8_t r[256];
    uint8_t g[256];
    uint8_t b[256];

    void set(uint8_t black, float gainR, float gainG, float gainB);
};

// Centre crop to the output's aspect ratio and nearest-neighbour scaling: every
// output pixel takes the 2x2 Bayer cell at its place in the sensor image (red,
// blue and the mean of the two greens).
struct Scaler {
    Scaler() = default;
    Scaler(const Geometry& geo, uint16_t outWidth, uint16_t outHeight);

    uint16_t width = 0;
    uint16_t height = 0;
    std::vector<uint16_t> colR, colB;   // byte offsets inside a line
    std::vector<uint16_t> rowR, rowB;   // lines
};

void toRGBA(const uint8_t* data, uint32_t bytesPerLine, const Scaler& scaler,
            const Tone& tone, uint8_t* dst, size_t dstBytesPerLine);

// 4:2:0, any chroma_step; BT.601, full range (JFIF: the JPEG path) or narrow range (what a
// display or a GLES consumer expects of a camera stream: Mesa samples every YUV buffer as
// narrow range, whatever its dataspace says - a full range stream came out 7 % too bright,
// camyuv1, 2026-12-01)
void toYCbCr(const uint8_t* data, uint32_t bytesPerLine, const Scaler& scaler,
             const Tone& tone, const android_ycbcr& dst, bool narrowRange = false);

}  // namespace raw
}  // namespace implementation
}  // namespace provider
}  // namespace camera
}  // namespace hardware
}  // namespace android
