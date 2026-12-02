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
    // Of those cells, the ones that could be something grey under a real light: their
    // colour is close to the module's grey locus. A blue sign, a yellow wall or a face
    // is not, and does not pull the white balance the way it pulls a plain average.
    float greyFraction;     // their share of all cells
    float greyR, greyB;     // the gains (green 1) that make them grey, brightness weighted
};

// Lens roll-off of a camera module: gain per Bayer channel (R, Gr, Gb, B) on a mesh of
// kMeshWidth x kMeshHeight points over the whole sensor frame, corner to corner (the
// vendor's calibration, ChromatixTables.h). Without it the picture is darker towards the
// corners and - the channels fall off differently - changes colour from the centre to
// the edges (front camera: red/green 0.85 in the centre, 0.70 at the left and right edge).
constexpr int kMeshWidth = 13;
constexpr int kMeshHeight = 10;
using Mesh = float[4][kMeshWidth * kMeshHeight];

// White balance gains (red, blue; green 1) that make grey grey under the calibration
// lights of a camera module, warmest light first: its "grey locus".
constexpr int kWhitePoints = 4;
using WhitePoints = float[kWhitePoints][2];

// mesh: the roll-off is taken out of the averages, as it is out of the picture.
// white: Stats::grey* are filled in.
Stats measure(const Geometry& geo, const uint8_t* data, uint32_t bytesPerLine,
              const Mesh* mesh = nullptr, const WhitePoints* white = nullptr);

// Focus measure of the middle of the frame (half its width and height): mean squared
// difference of green pixels 8 apart on every 8th row, over the squared mean level -
// what the picture's detail contributes, not its brightness. Larger = sharper; only the
// comparison between lens positions of one scene means anything.
float sharpness(const Geometry& geo, const uint8_t* data, uint32_t bytesPerLine);

// The colour of a pixel, in this order:
//   raw 8-bit value -> black level removed, white balance gain: linear, 4096 = white
//   (lens roll-off gain, from the Scaler)
//   colour correction matrix: sensor RGB -> sRGB primaries (the vendor's calibration)
//   sRGB gamma -> 8 bit
struct Tone {
    static constexpr int kWhite = 4096;

    uint16_t r[256];
    uint16_t g[256];
    uint16_t b[256];
    int32_t ccm[9];     // x1024; rows R, G, B out
    bool hasCcm = false;

    // ccm: 9 floats, rows summing to 1, or nullptr for none
    void set(uint8_t black, float gainR, float gainG, float gainB, const float* ccm = nullptr);
};

// Centre crop to the output's aspect ratio and nearest-neighbour scaling: every
// output pixel takes the 2x2 Bayer cell at its place in the sensor image (red,
// blue and the mean of the two greens).
struct Scaler {
    Scaler() = default;
    Scaler(const Geometry& geo, uint16_t outWidth, uint16_t outHeight,
           const Mesh* mesh = nullptr);

    uint16_t width = 0;
    uint16_t height = 0;
    std::vector<uint16_t> colR, colB;   // byte offsets inside a line
    std::vector<uint16_t> rowR, rowB;   // lines

    // lens roll-off for this output (empty: none): the gain of every output column on
    // each mesh row, x256, as [mesh row][R, G, B][column]; per output row the mesh row
    // above it and the weight (x256) of the one below
    std::vector<uint16_t> shadeCols;
    std::vector<uint8_t> shadeRow;
    std::vector<uint16_t> shadeWeight;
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
