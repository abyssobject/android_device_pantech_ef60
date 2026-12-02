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
    // the lowest linear value kept (far below what the black level times any gain
    // gives): differences of two channels then fit 16 bits
    static constexpr int kFloor = -8000;

    // Indexed by the high 8 bits of a red or blue pixel, and by the sum of the two
    // green pixels of a cell. The 8-bit value v stands for v + 0.375 (the two low bits
    // that are cut off are 1.5 of 4 on average) and the greens are not rounded to one
    // value first: in a dark picture at high gain the signal is a few units above
    // black, and a cut of 0.375 that weighs more on the weaker red and blue, plus
    // 0.25 of rounding up on green, turned the dark edges green and the middle purple
    // (front camera indoors, p54, 2026-12-02).
    //
    // Signed: a pixel below the black level stays negative until the very end. Noise
    // cut off at zero here has a mean above zero, larger for red and blue with their
    // larger gains - where there is no light at all the picture came out purple
    // instead of black (the edges of colour9, 2026-12-02). Not above kWhite: a
    // saturated pixel is white, whatever the gains.
    int16_t r[256];
    int16_t g[511];
    int16_t b[256];
    int32_t ccm[9];     // x1024; rows R, G, B out
    bool hasCcm = false;

    // The same as the tables, as arithmetic for eight pixels at a time (NEON):
    // linear = ((8 * v + offset) << 4) * mul / 32768, v the 8-bit value (for green the
    // sum of the two / 2). arithmetic: the gains are small enough for that.
    int16_t offset = 0;
    int16_t mulR = 0, mulG = 0, mulB = 0;
    bool arithmetic = false;

    // Low-pass of the colour (red - green, blue - green, linear) for a noisy picture:
    // a box of 2^chromaBox pixels along the row, and down the rows a first-order
    // filter taking 1 / 2^chromaShift of each new row. chromaBox 0 = none.
    // The three channels of a pixel then carry the same noise - green's, the least -
    // and what the display's zero and the gamma curve make of noise is the same for
    // all three: dark grey, not a colour. (As seen after the gamma curve the middle of
    // a grey ceiling at 16x gain had red/green 0.95 and blue/green 0.92 from this
    // alone, 1.06 and 1.08 with the low-pass - raw_noise_sim.py, gain2/.)
    uint8_t chromaBox = 0;
    uint8_t chromaShift = 0;
    // ... as the sensor's analogue gain asks for: none below 4x
    void setNoise(float analogueGain);

    // ccm: 9 floats, rows summing to 1, or nullptr for none
    void set(uint8_t black, float gainR, float gainG, float gainB, const float* ccm = nullptr);
};

// Centre crop to the output's aspect ratio and nearest-neighbour scaling: every
// output pixel takes the 2x2 Bayer cell at its place in the sensor image (red,
// blue and the mean of the two greens).
struct Scaler {
    Scaler() = default;
    // cropWidth: not more than this many sensor columns (0: all the aspect ratio allows)
    Scaler(const Geometry& geo, uint16_t outWidth, uint16_t outHeight,
           const Mesh* mesh = nullptr, uint32_t cropWidth = 0);
    // another roll-off mesh for the same output (nullptr: none)
    void setShading(const Geometry& geo, const Mesh* mesh);

    // Is every row of this output a row of that one - same columns, same sensor rows,
    // from row *firstRow of that one on? (A 16:9 output and a 4:3 one of the same width
    // and the same crop width.) One conversion can then fill both: toRGBA().
    bool sharesRowsOf(const Scaler& other, unsigned* firstRow) const;

    uint16_t width = 0;
    uint16_t height = 0;
    uint32_t cropWidth = 0;             // the part of the sensor frame that is used
    uint32_t cropHeight = 0;
    std::vector<uint16_t> colR, colB;   // byte offsets inside a line
    // The same for eight columns at a time (NEON table look-up), where the bytes of
    // eight output pixels lie within 32 bytes of a line (a reduction below about 3):
    // the first of those bytes per block of eight columns, and each column's place
    // among them. gather: this is filled in.
    std::vector<uint16_t> gatherBase;
    std::vector<uint8_t> gatherR, gatherB;
    bool gather = false;
    std::vector<uint16_t> rowR, rowB;   // lines

    // lens roll-off for this output (empty: none): the gain of every output column on
    // each mesh row, x256, as [mesh row][R, G, B][column]; per output row the mesh row
    // above it and the weight (x256) of the one below
    std::vector<uint16_t> shadeCols;
    std::vector<uint8_t> shadeRow;
    std::vector<uint16_t> shadeWeight;
};

// a second picture made of rows [firstRow, firstRow + rows) of the one being converted
struct SharedRows {
    uint8_t* dst;
    size_t bytesPerLine;
    unsigned firstRow;
    unsigned rows;
};

void toRGBA(const uint8_t* data, uint32_t bytesPerLine, const Scaler& scaler,
            const Tone& tone, uint8_t* dst, size_t dstBytesPerLine,
            const SharedRows* second = nullptr);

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
