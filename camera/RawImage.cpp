/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include <math.h>
#include <string.h>

#include <algorithm>
#include <atomic>
#include <thread>

#include "RawImage.h"

namespace android {
namespace hardware {
namespace camera {
namespace provider {
namespace implementation {
namespace raw {

namespace {
constexpr unsigned kStatsCols = 64;
constexpr unsigned kStatsRows = 48;
constexpr int kClipped = 250;       // raw 8-bit value treated as saturated
constexpr int kDark = 8;            // above black: too dark to carry colour
constexpr unsigned kMaxThreads = 4; // quad Krait 400
// (a 640x480 output gets all four threads: reading the sensor frame sparsely costs about as
// much per output pixel as a large output does - 5.4 ms on two threads, rawbench3)
constexpr size_t kPixelsPerThread = 64 * 1024;
constexpr unsigned kBandsPerThread = 8;

// byte offset of pixel x inside a packed RAW10 line (high 8 bits)
constexpr unsigned packedOffset(const unsigned x) {
    return (x >> 2) * 5 + (x & 3);
}

// linear 10-bit -> sRGB 8-bit
const uint8_t* gammaTable() {
    static const struct Table {
        uint8_t v[1024];
        Table() {
            for (int i = 0; i < 1024; ++i) {
                const float l = i / 1023.0f;
                const float s = (l <= 0.0031308f) ?
                    (12.92f * l) : (1.055f * powf(l, 1.0f / 2.4f) - 0.055f);
                v[i] = uint8_t(lrintf(s * 255.0f));
            }
        }
    } table;

    return table.v;
}

// Runs f(firstRow, endRow) over [0, rows) on up to kMaxThreads threads; the
// bands start on even rows (4:2:0 chroma rows are written from even rows).
//
// The rows are handed out in small bands that the threads take one after the
// other, not as one fixed share per thread: with fixed quarters the picture was
// done when the slowest thread was, and while a recording runs one of the four
// cores is usually busy with something else - the two conversions of a request
// then took 45-53 ms instead of the 14 ms they need on four free cores
// (camyuv2 and rawbench2, 2026-12-01).
template <class F> void forRowBands(const unsigned rows, const size_t pixels, const F& f) {
    const unsigned n = std::min<size_t>(kMaxThreads, std::max<size_t>(1, pixels / kPixelsPerThread));
    const unsigned band = std::max(2U, ((rows / (n * kBandsPerThread)) + 1) & ~1U);
    std::atomic<unsigned> next{0};
    const auto work = [&]() {
        for (;;) {
            const unsigned begin = next.fetch_add(band, std::memory_order_relaxed);
            if (begin >= rows) {
                break;
            }
            f(begin, std::min(begin + band, rows));
        }
    };
    std::thread threads[kMaxThreads];
    unsigned started = 0;

    for (; started + 1 < n; ++started) {
        threads[started] = std::thread(work);
    }
    work();

    for (unsigned i = 0; i < started; ++i) {
        threads[i].join();
    }
}
}  // namespace

Stats measure(const Geometry& geo, const uint8_t* const data, const uint32_t bytesPerLine) {
    const int black = geo.black;
    uint32_t allR = 0, allG = 0, allB = 0;
    uint32_t sumR = 0, sumG = 0, sumB = 0, colorCells = 0;

    for (unsigned gy = 0; gy < kStatsRows; ++gy) {
        const unsigned y = ((2 * gy + 1) * geo.height / (2 * kStatsRows)) & ~1U;
        const uint8_t* const rowR = data + size_t(y + geo.redY) * bytesPerLine;
        const uint8_t* const rowB = data + size_t(y + (geo.redY ^ 1)) * bytesPerLine;

        for (unsigned gx = 0; gx < kStatsCols; ++gx) {
            // a multiple of 4: both columns of the cell are in one 5-byte group
            const unsigned x = ((2 * gx + 1) * geo.width / (2 * kStatsCols)) & ~3U;
            const unsigned offR = packedOffset(x + geo.redX);
            const unsigned offB = packedOffset(x + (geo.redX ^ 1));
            const int rawR = rowR[offR];
            const int rawB = rowB[offB];
            const int rawG1 = rowR[offB];
            const int rawG2 = rowB[offR];
            const int r = std::max(rawR - black, 0);
            const int b = std::max(rawB - black, 0);
            const int g = std::max((rawG1 + rawG2) / 2 - black, 0);

            allR += r;
            allG += g;
            allB += b;
            if ((std::max({rawR, rawB, rawG1, rawG2}) < kClipped) && (g >= kDark)) {
                sumR += r;
                sumG += g;
                sumB += b;
                ++colorCells;
            }
        }
    }

    const float white = 255 - black;
    const unsigned cells = kStatsCols * kStatsRows;
    Stats s;
    s.allR = allR / (cells * white);
    s.allG = allG / (cells * white);
    s.allB = allB / (cells * white);
    s.colorValid = (colorCells >= cells / 16) && (sumR > 0) && (sumB > 0);
    if (s.colorValid) {
        s.r = sumR / (colorCells * white);
        s.g = sumG / (colorCells * white);
        s.b = sumB / (colorCells * white);
    } else {
        s.r = s.g = s.b = 0;
    }
    return s;
}

void Tone::set(const uint8_t black, const float gainR, const float gainG, const float gainB) {
    const uint8_t* const gamma = gammaTable();
    const float scale = 1023.0f / (255 - black);

    for (int v = 0; v < 256; ++v) {
        const float linear = std::max(v - black, 0) * scale;
        r[v] = gamma[std::min(int(linear * gainR + 0.5f), 1023)];
        g[v] = gamma[std::min(int(linear * gainG + 0.5f), 1023)];
        b[v] = gamma[std::min(int(linear * gainB + 0.5f), 1023)];
    }
}

Scaler::Scaler(const Geometry& geo, const uint16_t outWidth, const uint16_t outHeight)
        : width(outWidth), height(outHeight)
        , colR(outWidth), colB(outWidth), rowR(outHeight), rowB(outHeight) {
    uint32_t cropW = geo.width;
    uint32_t cropH = uint32_t(geo.width) * outHeight / outWidth;
    if (cropH > geo.height) {
        cropH = geo.height;
        cropW = uint32_t(geo.height) * outWidth / outHeight;
    }

    // first pixel of the 2x2 window centred on output pixel i
    const auto window = [](const uint32_t i, const uint32_t out, const uint32_t crop,
                           const uint32_t size) -> uint32_t {
        const uint32_t centre2 = (2 * i + 1) * crop;    // in 1/(2*out) source pixels
        const uint32_t first = (size - crop) / 2 + ((centre2 > out) ? ((centre2 - out) / (2 * out)) : 0);
        return std::min(first, size - 2);
    };

    for (uint32_t x = 0; x < outWidth; ++x) {
        const uint32_t sx = window(x, outWidth, cropW, geo.width);
        const uint32_t xr = ((sx & 1) == geo.redX) ? sx : (sx + 1);
        colR[x] = packedOffset(xr);
        colB[x] = packedOffset((xr == sx) ? (sx + 1) : sx);
    }

    for (uint32_t y = 0; y < outHeight; ++y) {
        const uint32_t sy = window(y, outHeight, cropH, geo.height);
        const uint32_t yr = ((sy & 1) == geo.redY) ? sy : (sy + 1);
        rowR[y] = yr;
        rowB[y] = (yr == sy) ? (sy + 1) : sy;
    }
}

void toRGBA(const uint8_t* const data, const uint32_t bytesPerLine, const Scaler& scaler,
            const Tone& tone, uint8_t* const dst, const size_t dstBytesPerLine) {
    const unsigned width = scaler.width;
    const uint16_t* const colR = scaler.colR.data();
    const uint16_t* const colB = scaler.colB.data();

    // The destination is a gralloc buffer: with the minigbm/msm allocator that is
    // write-combined (uncached) memory, where every single byte store is a bus
    // access - writing the pixels straight into it cost 10-22 ms per megapixel
    // (p48, 2026-12-01: 50-64 ms for a 1600x1200 preview plus a 1280x720 video
    // frame, 14 fps). Each row is put together in ordinary memory and copied
    // over in one piece.
    forRowBands(scaler.height, scaler.width * size_t(scaler.height),
                [&](const unsigned firstRow, const unsigned endRow) {
        std::vector<uint32_t> line(width);
        uint32_t* const out = line.data();

        for (unsigned y = firstRow; y < endRow; ++y) {
            const uint8_t* const rowR = data + size_t(scaler.rowR[y]) * bytesPerLine;
            const uint8_t* const rowB = data + size_t(scaler.rowB[y]) * bytesPerLine;

            for (unsigned x = 0; x < width; ++x) {
                const unsigned r = colR[x];
                const unsigned b = colB[x];
                // bytes R, G, B, A in memory (little endian)
                out[x] = uint32_t(tone.r[rowR[r]]) |
                         (uint32_t(tone.g[(rowR[b] + rowB[r] + 1) >> 1]) << 8) |
                         (uint32_t(tone.b[rowB[b]]) << 16) | 0xff000000U;
            }
            memcpy(dst + y * dstBytesPerLine, out, width * size_t(4));
        }
    });
}

void toYCbCr(const uint8_t* const data, const uint32_t bytesPerLine, const Scaler& scaler,
             const Tone& tone, const android_ycbcr& dst, const bool narrowRange) {
    const unsigned width = scaler.width;
    // BT.601, 8-bit integer coefficients (x256): full range (JFIF) or narrow range
    // (luma 16..235, chroma 16..240)
    const int yr = narrowRange ? 66 : 77, yg = narrowRange ? 129 : 150, yb = narrowRange ? 25 : 29;
    const int yOffset = narrowRange ? 16 : 0;
    const int ur = narrowRange ? -38 : -43, ug = narrowRange ? -74 : -85, ub = narrowRange ? 112 : 128;
    const int vr = narrowRange ? 112 : 128, vg = narrowRange ? -94 : -107, vb = narrowRange ? -18 : -21;
    const uint16_t* const colR = scaler.colR.data();
    const uint16_t* const colB = scaler.colB.data();
    const size_t chromaStep = dst.chroma_step;

    // Rows are put together in ordinary memory and copied over in one piece (see
    // toRGBA). Semi-planar chroma (step 2, Cb and Cr one byte apart) is one
    // interleaved row; planar chroma is two rows.
    const uint8_t* const cbBase = static_cast<const uint8_t*>(dst.cb);
    const uint8_t* const crBase = static_cast<const uint8_t*>(dst.cr);
    const bool semiPlanar = (chromaStep == 2) && ((crBase - cbBase == 1) || (cbBase - crBase == 1));
    const unsigned cbFirst = (cbBase < crBase) ? 0 : 1;     // semi-planar: byte of Cb in a pair
    const unsigned chromaWidth = (width + 1) / 2;

    forRowBands(scaler.height, scaler.width * size_t(scaler.height),
                [&](const unsigned firstRow, const unsigned endRow) {
        std::vector<uint8_t> lineY(width);
        std::vector<uint8_t> lineC(2 * chromaWidth);    // interleaved, or Cb row then Cr row
        uint8_t* const lumaOut = lineY.data();
        uint8_t* const chromaOut = lineC.data();

        for (unsigned y = firstRow; y < endRow; ++y) {
            const uint8_t* const rowR = data + size_t(scaler.rowR[y]) * bytesPerLine;
            const uint8_t* const rowB = data + size_t(scaler.rowB[y]) * bytesPerLine;
            // chroma is taken from the even pixels of the even rows
            const bool chromaRow = !(y & 1);

            for (unsigned x = 0; x < width; ++x) {
                const unsigned cr = colR[x];
                const unsigned cb = colB[x];
                const int r = tone.r[rowR[cr]];
                const int g = tone.g[(rowR[cb] + rowB[cr] + 1) >> 1];
                const int b = tone.b[rowB[cb]];

                lumaOut[x] = ((yr * r + yg * g + yb * b + 128) >> 8) + yOffset;
                if (chromaRow && !(x & 1)) {
                    // (no rounding term: +128 would take the largest full range value to 256)
                    const uint8_t u = ((ur * r + ug * g + ub * b) >> 8) + 128;
                    const uint8_t v = ((vr * r + vg * g + vb * b) >> 8) + 128;
                    if (semiPlanar) {
                        chromaOut[x + cbFirst] = u;
                        chromaOut[x + (cbFirst ^ 1)] = v;
                    } else {
                        chromaOut[x / 2] = u;
                        chromaOut[chromaWidth + x / 2] = v;
                    }
                }
            }

            memcpy(static_cast<uint8_t*>(dst.y) + y * dst.ystride, lumaOut, width);
            if (chromaRow) {
                uint8_t* const outCb = static_cast<uint8_t*>(dst.cb) + (y / 2) * dst.cstride;
                uint8_t* const outCr = static_cast<uint8_t*>(dst.cr) + (y / 2) * dst.cstride;
                if (semiPlanar) {
                    // the pair starts at the lower of the two addresses; the last
                    // pair may be half (odd width): 2 * chromaWidth - 1 bytes then
                    memcpy(std::min(outCb, outCr), chromaOut,
                           (width & 1) ? (2 * chromaWidth - 1) : (2 * chromaWidth));
                } else if (chromaStep == 1) {
                    memcpy(outCb, chromaOut, chromaWidth);
                    memcpy(outCr, chromaOut + chromaWidth, chromaWidth);
                } else {
                    for (unsigned i = 0; i < chromaWidth; ++i) {
                        outCb[i * chromaStep] = chromaOut[i];
                        outCr[i * chromaStep] = chromaOut[chromaWidth + i];
                    }
                }
            }
        }
    });
}

}  // namespace raw
}  // namespace implementation
}  // namespace provider
}  // namespace camera
}  // namespace hardware
}  // namespace android
