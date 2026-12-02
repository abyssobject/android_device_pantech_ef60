/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include <math.h>
#include <string.h>
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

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

// The steps of a row are functions of their own, not inlined into one: a profile
// (simpleperf) then says which of them the time goes to. One call per row each.
#define EF60_STEP __attribute__((noinline))

namespace {
constexpr unsigned kStatsCols = 64;
constexpr unsigned kStatsRows = 48;
constexpr int kClipped = 250;       // raw 8-bit value treated as saturated
constexpr int kDark = 8;            // above black: too dark to carry colour
// what the high 8 bits of a 10-bit value leave out on average (1.5 / 4)
constexpr float kTruncation = 0.375f;
// Grey candidates for the white balance: within this distance of the grey locus, in
// natural log units of the gains (0.14 = 15 %: the tint of real lamps off the
// calibration lights, the module's deviation from the calibrated one, pale colours)
constexpr float kGreyTolerance = 0.14f;
constexpr float kGreyLocusExtend = 0.35f;   // of the end segments' length
constexpr unsigned kMaxThreads = 4; // quad Krait 400
// (a 640x480 output gets all four threads: reading the sensor frame sparsely costs about as
// much per output pixel as a large output does - 5.4 ms on two threads, rawbench3)
constexpr size_t kPixelsPerThread = 64 * 1024;
constexpr unsigned kBandsPerThread = 8;

// byte offset of pixel x inside a packed RAW10 line (high 8 bits)
constexpr unsigned packedOffset(const unsigned x) {
    return (x >> 2) * 5 + (x & 3);
}

// linear (Tone::kWhite = 1.0) -> sRGB 8-bit
const uint8_t* gammaTable() {
    static const struct Table {
        uint8_t v[Tone::kWhite];
        Table() {
            for (int i = 0; i < Tone::kWhite; ++i) {
                const float l = i / float(Tone::kWhite - 1);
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
template <class F> void forRowBands(const unsigned rows, const size_t pixels, const F& f,
                                    const unsigned bandsPerThread = kBandsPerThread) {
    const unsigned n = std::min<size_t>(kMaxThreads, std::max<size_t>(1, pixels / kPixelsPerThread));
    const unsigned band = std::max(2U, ((rows / (n * bandsPerThread)) + 1) & ~1U);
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

namespace {
// roll-off gain of one channel at (x, y) of a frame of width x height
float meshGain(const float* const table, const unsigned x, const unsigned y,
               const unsigned width, const unsigned height) {
    const float u = float(x) * (kMeshWidth - 1) / width;
    const float v = float(y) * (kMeshHeight - 1) / height;
    const int x0 = std::min(int(u), kMeshWidth - 2);
    const int y0 = std::min(int(v), kMeshHeight - 2);
    const float fx = u - x0;
    const float fy = v - y0;
    const float* const p = table + y0 * kMeshWidth + x0;
    return (p[0] * (1 - fx) + p[1] * fx) * (1 - fy) +
           (p[kMeshWidth] * (1 - fx) + p[kMeshWidth + 1] * fx) * fy;
}

// One output row, linear and white balanced (Tone::r/g/b of the raw values, signed), in
// place: roll-off gain (shade: R, G, B gains x256 for every column, or nullptr), clip at
// white (a saturated pixel then stays white through the matrix, whose rows sum to 1),
// colour correction, clip to 0..kWhite-1 - ready for the gamma table.
// These are the multiplications of the picture, 12 per pixel; done on whole rows so
// that they are NEON's and not 12 scalar ones (the scalar version doubled the time of
// a conversion: 10.8 -> 21.7 ms for the 1280x960 preview, colour3, 2026-12-02).
EF60_STEP void colourRow(const Tone& tone, const uint16_t* const shade, const unsigned width,
               int16_t* const r, int16_t* const g, int16_t* const b) {
    unsigned x = 0;

#if defined(__ARM_NEON)
    const int16x8_t white = vdupq_n_s16(Tone::kWhite);
    const int16x8_t top = vdupq_n_s16(Tone::kWhite - 1);
    const int16x8_t zero = vdupq_n_s16(0);
    int16x4_t m[9];
    for (int i = 0; i < 9; ++i) {
        m[i] = vdup_n_s16(int16_t(tone.ccm[i]));
    }
    // (the gains are below 128.0: they fit a signed 16-bit value)
    const auto gain = [](const int16x8_t v, const uint16_t* const s) {
        const int16x8_t sv = vreinterpretq_s16_u16(vld1q_u16(s));
        return vcombine_s16(vqshrn_n_s32(vmull_s16(vget_low_s16(v), vget_low_s16(sv)), 8),
                            vqshrn_n_s32(vmull_s16(vget_high_s16(v), vget_high_s16(sv)), 8));
    };
    const auto mix = [&m](const int16x4_t cr, const int16x4_t cg, const int16x4_t cb,
                          const int row) {
        int32x4_t acc = vmull_s16(cr, m[row * 3]);
        acc = vmlal_s16(acc, cg, m[row * 3 + 1]);
        acc = vmlal_s16(acc, cb, m[row * 3 + 2]);
        return vqshrn_n_s32(acc, 10);
    };

    for (; x + 8 <= width; x += 8) {
        int16x8_t vr = vld1q_s16(r + x);
        int16x8_t vg = vld1q_s16(g + x);
        int16x8_t vb = vld1q_s16(b + x);
        if (shade) {
            vr = gain(vr, shade + x);
            vg = gain(vg, shade + width + x);
            vb = gain(vb, shade + 2 * width + x);
        }
        vr = vminq_s16(vr, white);
        vg = vminq_s16(vg, white);
        vb = vminq_s16(vb, white);
        if (tone.hasCcm) {
            const int16x4_t rl = vget_low_s16(vr), rh = vget_high_s16(vr);
            const int16x4_t gl = vget_low_s16(vg), gh = vget_high_s16(vg);
            const int16x4_t bl = vget_low_s16(vb), bh = vget_high_s16(vb);
            vr = vcombine_s16(mix(rl, gl, bl, 0), mix(rh, gh, bh, 0));
            vg = vcombine_s16(mix(rl, gl, bl, 1), mix(rh, gh, bh, 1));
            vb = vcombine_s16(mix(rl, gl, bl, 2), mix(rh, gh, bh, 2));
        }
        vst1q_s16(r + x, vmaxq_s16(vminq_s16(vr, top), zero));
        vst1q_s16(g + x, vmaxq_s16(vminq_s16(vg, top), zero));
        vst1q_s16(b + x, vmaxq_s16(vminq_s16(vb, top), zero));
    }
#endif

    for (; x < width; ++x) {
        int cr = r[x], cg = g[x], cb = b[x];
        if (shade) {
            cr = (cr * int(shade[x])) >> 8;
            cg = (cg * int(shade[width + x])) >> 8;
            cb = (cb * int(shade[2 * width + x])) >> 8;
        }
        cr = std::min(cr, int(Tone::kWhite));
        cg = std::min(cg, int(Tone::kWhite));
        cb = std::min(cb, int(Tone::kWhite));
        if (tone.hasCcm) {
            const int32_t* const m = tone.ccm;
            const int mr = (m[0] * cr + m[1] * cg + m[2] * cb) >> 10;
            const int mg = (m[3] * cr + m[4] * cg + m[5] * cb) >> 10;
            const int mb = (m[6] * cr + m[7] * cg + m[8] * cb) >> 10;
            cr = mr;
            cg = mg;
            cb = mb;
        }
        r[x] = int16_t(std::clamp(cr, 0, int(Tone::kWhite) - 1));
        g[x] = int16_t(std::clamp(cg, 0, int(Tone::kWhite) - 1));
        b[x] = int16_t(std::clamp(cb, 0, int(Tone::kWhite) - 1));
    }
}

// the roll-off gains (x256) of one output row: R, G, B for every column
EF60_STEP void shadeLine(const Scaler& scaler, const unsigned y, uint16_t* const out) {
    const unsigned width = scaler.width;
    const uint16_t* const a = scaler.shadeCols.data() + size_t(scaler.shadeRow[y]) * 3 * width;
    const uint16_t* const b = a + 3 * width;
    const unsigned wb = scaler.shadeWeight[y];
    const unsigned wa = 256 - wb;
    for (unsigned i = 0; i < 3 * width; ++i) {
        out[i] = uint16_t((a[i] * wa + b[i] * wb) >> 8);
    }
}

// The rows of an output picture as linear sRGB, 0..kWhite-1 (what the gamma table takes),
// one after the other from a first row on: one of these per thread and band of rows.
class Rows {
  public:
    // rows the colour low-pass is run over before the first row of a band, so that the
    // band starts with (nearly) what the rows above it would have left: 0.75^8 = 0.1
    static constexpr unsigned kWarmUp = 8;

    Rows(const uint8_t* const data, const uint32_t bytesPerLine, const Scaler& scaler,
         const Tone& tone)
            : mData(data), mBytesPerLine(bytesPerLine), mScaler(scaler), mTone(tone)
            , mWidth(scaler.width), mShaded(!scaler.shadeCols.empty())
            , mLinear(3 * size_t(scaler.width)), mShade(mShaded ? 3 * size_t(scaler.width) : 0)
            , mChroma(tone.chromaBox ? 2 * size_t(scaler.width) : 0)
            , mDiff(tone.chromaBox ? size_t(scaler.width) + (size_t(1) << tone.chromaBox) : 0) {}

    const int16_t* r() const { return mLinear.data(); }
    const int16_t* g() const { return mLinear.data() + mWidth; }
    const int16_t* b() const { return mLinear.data() + 2 * mWidth; }

    void start(const unsigned firstRow) {
        if (mChroma.empty()) {
            return;
        }
        mPrimed = false;
        for (unsigned y = (firstRow > kWarmUp) ? (firstRow - kWarmUp) : 0; y < firstRow; ++y) {
            load(y);
            smooth();
        }
    }

    void make(const unsigned y) {
        load(y);
        if (!mChroma.empty()) {
            smooth();
        }
        if (mShaded) {
            shadeLine(mScaler, y, mShade.data());
        }
        int16_t* const l = mLinear.data();
        colourRow(mTone, mShaded ? mShade.data() : nullptr, mWidth, l, l + mWidth, l + 2 * mWidth);
    }

  private:
    // white balanced, linear, signed: the 2x2 cell of every output pixel
    EF60_STEP void load(const unsigned y) {
        const uint8_t* const rowR = mData + size_t(mScaler.rowR[y]) * mBytesPerLine;
        const uint8_t* const rowB = mData + size_t(mScaler.rowB[y]) * mBytesPerLine;
        const uint16_t* const colR = mScaler.colR.data();
        const uint16_t* const colB = mScaler.colB.data();
        int16_t* const lr = mLinear.data();
        int16_t* const lg = lr + mWidth;
        int16_t* const lb = lg + mWidth;
        unsigned x = 0;

#if defined(__ARM_NEON)
        // Eight pixels at a time: their bytes out of 32 bytes of each of the two lines
        // by table look-up, the tables' arithmetic on them. (One pixel at a time - two
        // offsets, four bytes, three table entries - this step was 57 % of a
        // conversion: benchperf1, 2026-12-02.)
        if (mScaler.gather && mTone.arithmetic) {
            const uint16_t* const base = mScaler.gatherBase.data();
            const uint8_t* const gr = mScaler.gatherR.data();
            const uint8_t* const gb = mScaler.gatherB.data();
            const int16x8_t offset = vdupq_n_s16(mTone.offset);
            const int16x8_t white = vdupq_n_s16(Tone::kWhite);
            const int16x8_t mulR = vdupq_n_s16(mTone.mulR);
            const int16x8_t mulG = vdupq_n_s16(mTone.mulG);
            const int16x8_t mulB = vdupq_n_s16(mTone.mulB);
            const uint8x8_t clipped = vdup_n_u8(255);
            const auto linear = [&](const uint16x8_t v8, const int16x8_t mul) {
                const int16x8_t t = vshlq_n_s16(vaddq_s16(vreinterpretq_s16_u16(v8), offset), 4);
                return vminq_s16(vqrdmulhq_s16(t, mul), white);
            };
            const unsigned blocks = mWidth / 8;
            for (unsigned b = 0; b < blocks; ++b, x += 8) {
                const uint8_t* const pr = rowR + base[b];
                const uint8_t* const pb = rowB + base[b];
                uint8x8x4_t tr, tb;
                tr.val[0] = vld1_u8(pr);
                tr.val[1] = vld1_u8(pr + 8);
                tr.val[2] = vld1_u8(pr + 16);
                tr.val[3] = vld1_u8(pr + 24);
                tb.val[0] = vld1_u8(pb);
                tb.val[1] = vld1_u8(pb + 8);
                tb.val[2] = vld1_u8(pb + 16);
                tb.val[3] = vld1_u8(pb + 24);
                const uint8x8_t ir = vld1_u8(gr + x);
                const uint8x8_t ib = vld1_u8(gb + x);
                const uint8x8_t r8 = vtbl4_u8(tr, ir);
                const uint8x8_t g1 = vtbl4_u8(tr, ib);
                const uint8x8_t g2 = vtbl4_u8(tb, ir);
                const uint8x8_t b8 = vtbl4_u8(tb, ib);
                // 8 * v; green: 4 * (the sum of the two)
                int16x8_t vr = linear(vshll_n_u8(r8, 3), mulR);
                int16x8_t vg = linear(vshlq_n_u16(vaddl_u8(g1, g2), 2), mulG);
                int16x8_t vb = linear(vshll_n_u8(b8, 3), mulB);
                // a clipped pixel is white whatever its gain
                vr = vbslq_s16(vreinterpretq_u16_s16(
                         vmovl_s8(vreinterpret_s8_u8(vceq_u8(r8, clipped)))), white, vr);
                vg = vbslq_s16(vreinterpretq_u16_s16(vmovl_s8(vreinterpret_s8_u8(
                         vand_u8(vceq_u8(g1, clipped), vceq_u8(g2, clipped))))), white, vg);
                vb = vbslq_s16(vreinterpretq_u16_s16(
                         vmovl_s8(vreinterpret_s8_u8(vceq_u8(b8, clipped)))), white, vb);
                vst1q_s16(lr + x, vr);
                vst1q_s16(lg + x, vg);
                vst1q_s16(lb + x, vb);
            }
        }
#endif

        for (; x < mWidth; ++x) {
            const unsigned cr = colR[x];
            const unsigned cb = colB[x];
            lr[x] = mTone.r[rowR[cr]];
            lg[x] = mTone.g[rowR[cb] + rowB[cr]];
            lb[x] = mTone.b[rowB[cb]];
        }
    }

    // Tone::chromaBox, chromaShift: red and blue become green plus the low-passed
    // difference: a box along the row (sums kept as they are, no division until the
    // end), then a recursive filter down the rows. Eight pixels at a time; with the
    // box as a running sum, one pixel after the other, this step was 38 % of the
    // HAL's time in a recording at 8x gain (p56-recperf-report, 2026-12-02).
    EF60_STEP void smooth() {
        const int width = int(mWidth);
        const int boxShift = mTone.chromaBox;
        const int box = 1 << boxShift;
        const int half = box / 2;
        const int shift = mTone.chromaShift;
        const int16_t* const lg = mLinear.data() + mWidth;
        int16_t* const diff = mDiff.data() + half;      // [-half, width + half)
        for (int c = 0; c < 2; ++c) {
            int16_t* const l = mLinear.data() + (c ? 2 * mWidth : 0);
            int32_t* const state = mChroma.data() + (c ? mWidth : 0);
            for (int x = 0; x < width; ++x) {
                diff[x] = int16_t(l[x] - lg[x]);
            }
            // the row is continued with its end values
            for (int i = 1; i <= half; ++i) {
                diff[-i] = diff[0];
                diff[width - 1 + i] = diff[width - 1];
            }
            int x = 0;
#if defined(__ARM_NEON)
            if (box == 4 || box == 8) {
                const int32x4_t down = vdupq_n_s32(-shift);
                const int32x4_t mean = vdupq_n_s32(-boxShift);
                const int16x8_t floor = vdupq_n_s16(Tone::kFloor);
                const int16x8_t white = vdupq_n_s16(Tone::kWhite);
                for (; x + 8 <= width; x += 8) {
                    const int16_t* const d = diff + x - half;
                    // pairs stay within 16 bits (a difference is at most 12096)
                    const int16x8_t p0 = vaddq_s16(vld1q_s16(d), vld1q_s16(d + 1));
                    const int16x8_t p1 = vaddq_s16(vld1q_s16(d + 2), vld1q_s16(d + 3));
                    int32x4_t lo = vaddl_s16(vget_low_s16(p0), vget_low_s16(p1));
                    int32x4_t hi = vaddl_s16(vget_high_s16(p0), vget_high_s16(p1));
                    if (box == 8) {
                        const int16x8_t p2 = vaddq_s16(vld1q_s16(d + 4), vld1q_s16(d + 5));
                        const int16x8_t p3 = vaddq_s16(vld1q_s16(d + 6), vld1q_s16(d + 7));
                        lo = vaddq_s32(lo, vaddl_s16(vget_low_s16(p2), vget_low_s16(p3)));
                        hi = vaddq_s32(hi, vaddl_s16(vget_high_s16(p2), vget_high_s16(p3)));
                    }
                    if (mPrimed) {
                        const int32x4_t s0 = vld1q_s32(state + x);
                        const int32x4_t s1 = vld1q_s32(state + x + 4);
                        lo = vaddq_s32(s0, vshlq_s32(vsubq_s32(lo, s0), down));
                        hi = vaddq_s32(s1, vshlq_s32(vsubq_s32(hi, s1), down));
                    }
                    vst1q_s32(state + x, lo);
                    vst1q_s32(state + x + 4, hi);
                    const int16x8_t m = vcombine_s16(vqmovn_s32(vshlq_s32(lo, mean)),
                                                     vqmovn_s32(vshlq_s32(hi, mean)));
                    const int16x8_t v = vqaddq_s16(vld1q_s16(lg + x), m);
                    vst1q_s16(l + x, vminq_s16(vmaxq_s16(v, floor), white));
                }
            }
#endif
            for (; x < width; ++x) {
                int32_t sum = 0;
                for (int i = -half; i < half; ++i) {
                    sum += diff[x + i];
                }
                if (mPrimed) {
                    sum = state[x] + ((sum - state[x]) >> shift);
                }
                state[x] = sum;
                const int32_t v = lg[x] + (sum >> boxShift);
                l[x] = int16_t(std::min(std::max(v, int32_t(Tone::kFloor)), int32_t(Tone::kWhite)));
            }
        }
        mPrimed = true;
    }

    const uint8_t* const mData;
    const uint32_t mBytesPerLine;
    const Scaler& mScaler;
    const Tone& mTone;
    const unsigned mWidth;
    const bool mShaded;
    std::vector<int16_t> mLinear;       // R, G, B rows
    std::vector<uint16_t> mShade;
    std::vector<int32_t> mChroma;       // state R-G, state B-G (box sums)
    std::vector<int16_t> mDiff;         // R-G or B-G of a row, continued at both ends
    bool mPrimed = false;
};

// linear rows -> sRGB bytes R, G, B, A in memory (little endian)
EF60_STEP void packRGBA(const uint8_t* const gamma, const int16_t* const lr, const int16_t* const lg,
                        const int16_t* const lb, const unsigned width, uint32_t* const out) {
    for (unsigned x = 0; x < width; ++x) {
        out[x] = uint32_t(gamma[lr[x]]) | (uint32_t(gamma[lg[x]]) << 8) |
                 (uint32_t(gamma[lb[x]]) << 16) | 0xff000000U;
    }
}

// bands per thread (forRowBands): fewer and longer with the colour low-pass, whose
// warm-up rows every band pays for
unsigned bandsFor(const Tone& tone) {
    return tone.chromaBox ? 3 : kBandsPerThread;
}
}  // namespace

Stats measure(const Geometry& geo, const uint8_t* const data, const uint32_t bytesPerLine,
              const Mesh* const mesh, const WhitePoints* const white) {
    const int black = geo.black;
    float allR = 0, allG = 0, allB = 0;
    float sumR = 0, sumG = 0, sumB = 0;
    uint32_t colorCells = 0;

    // the grey locus as a line through the calibration lights, in log gains, a little
    // longer at both ends (lights warmer than "A", cooler than "D65")
    float locus[kWhitePoints + 2][2];
    if (white) {
        for (int i = 0; i < kWhitePoints; ++i) {
            locus[i + 1][0] = logf((*white)[i][0]);
            locus[i + 1][1] = logf((*white)[i][1]);
        }
        for (int k = 0; k < 2; ++k) {
            locus[0][k] = locus[1][k] + kGreyLocusExtend * (locus[1][k] - locus[2][k]);
            locus[kWhitePoints + 1][k] = locus[kWhitePoints][k] +
                kGreyLocusExtend * (locus[kWhitePoints][k] - locus[kWhitePoints - 1][k]);
        }
    }
    float greyWeight = 0, greyLogR = 0, greyLogB = 0;
    uint32_t greyCells = 0;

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
            float r = std::max(rawR + kTruncation - black, 0.0f);
            float b = std::max(rawB + kTruncation - black, 0.0f);
            float g = std::max(0.5f * (rawG1 + rawG2) + kTruncation - black, 0.0f);
            if (mesh) {
                r *= meshGain((*mesh)[0], x, y, geo.width, geo.height);
                g *= 0.5f * (meshGain((*mesh)[1], x, y, geo.width, geo.height) +
                             meshGain((*mesh)[2], x, y, geo.width, geo.height));
                b *= meshGain((*mesh)[3], x, y, geo.width, geo.height);
            }

            allR += r;
            allG += g;
            allB += b;
            if ((std::max({rawR, rawB, rawG1, rawG2}) < kClipped) && (g >= kDark)) {
                sumR += r;
                sumG += g;
                sumB += b;
                ++colorCells;

                if (white && (r > 0) && (b > 0)) {
                    // distance of this cell's "gains to grey" from the locus
                    const float lr = logf(g / r);
                    const float lb = logf(g / b);
                    float best = 1e9f;
                    for (int i = 0; i <= kWhitePoints; ++i) {
                        const float ax = locus[i][0], ay = locus[i][1];
                        const float dx = locus[i + 1][0] - ax, dy = locus[i + 1][1] - ay;
                        const float t = std::clamp(((lr - ax) * dx + (lb - ay) * dy) /
                                                   std::max(dx * dx + dy * dy, 1e-9f), 0.0f, 1.0f);
                        const float ex = lr - (ax + t * dx), ey = lb - (ay + t * dy);
                        best = std::min(best, ex * ex + ey * ey);
                    }
                    if (best <= kGreyTolerance * kGreyTolerance) {
                        greyWeight += g;
                        greyLogR += g * lr;
                        greyLogB += g * lb;
                        ++greyCells;
                    }
                }
            }
        }
    }

    const float whiteLevel = 255 - black;
    const unsigned cells = kStatsCols * kStatsRows;
    Stats s;
    s.allR = allR / (cells * whiteLevel);
    s.allG = allG / (cells * whiteLevel);
    s.allB = allB / (cells * whiteLevel);
    s.colorValid = (colorCells >= cells / 16) && (sumR > 0) && (sumB > 0);
    if (s.colorValid) {
        s.r = sumR / (colorCells * whiteLevel);
        s.g = sumG / (colorCells * whiteLevel);
        s.b = sumB / (colorCells * whiteLevel);
    } else {
        s.r = s.g = s.b = 0;
    }
    s.greyFraction = float(greyCells) / cells;
    if (greyCells > 0) {
        s.greyR = expf(greyLogR / greyWeight);
        s.greyB = expf(greyLogB / greyWeight);
    } else {
        s.greyR = s.greyB = 1.0f;
    }
    return s;
}

float sharpness(const Geometry& geo, const uint8_t* const data, const uint32_t bytesPerLine) {
    // Green pixels of the rows without red: columns of red's parity. Taken 8 apart
    // (same byte position in the next but one 5-byte group) the difference spans the
    // blur of a lens that is out of focus by a few steps, and sums of four pixels
    // keep the sensor noise out of it.
    const unsigned x0 = (geo.width / 4) & ~7U;
    const unsigned x1 = (geo.width * 3 / 4) & ~7U;
    const unsigned y0 = (geo.height / 4) & ~1U;
    const unsigned y1 = geo.height * 3 / 4;
    const unsigned phase = geo.redX;            // 0 or 1: the green column in a red-less row
    uint64_t sumSq = 0, sum = 0;
    uint32_t n = 0;

    for (unsigned y = y0 + (geo.redY ^ 1); y + 2 < y1; y += 8) {
        const uint8_t* const row = data + size_t(y) * bytesPerLine;
        const uint8_t* const row2 = row + 2 * size_t(bytesPerLine);
        int previous = -1;
        for (unsigned x = x0; x + 4 <= x1; x += 8) {
            // two green pixels of this row and of the next row of the same kind
            const unsigned o = packedOffset(x + phase);
            const int v = row[o] + row[o + 2] + row2[o] + row2[o + 2];
            if (previous >= 0) {
                const int d = v - previous;
                sumSq += uint32_t(d * d);
                ++n;
            }
            previous = v;
            sum += v;
        }
    }
    if (n == 0) {
        return 0;
    }
    const float mean = float(sum) / n - 4.0f * geo.black;
    return (float(sumSq) / n) / std::max(mean * mean, 16.0f);
}

void Tone::set(const uint8_t black, const float gainR, const float gainG, const float gainB,
               const float* const matrix) {
    const float scale = float(kWhite) / (255 - black);

    const auto entry = [](const float value) {
        return int16_t(lrintf(std::clamp(value, float(kFloor), float(kWhite))));
    };

    for (int v = 0; v < 256; ++v) {
        // a clipped pixel (255) is white even if its gain is below 1
        const float linear = (v + kTruncation - black) * scale;
        r[v] = (v == 255) ? int16_t(kWhite) : entry(linear * gainR);
        b[v] = (v == 255) ? int16_t(kWhite) : entry(linear * gainB);
    }
    for (int sum = 0; sum < 511; ++sum) {
        const float linear = (0.5f * sum + kTruncation - black) * scale;
        g[sum] = (sum == 510) ? int16_t(kWhite) : entry(linear * gainG);
    }

    // (8 * 255 + offset) << 4 must fit 16 bits, and so must the multipliers
    offset = int16_t(3 - 8 * int(black));
    const float unit = scale / 128.0f * 32768.0f;
    const float largest = std::max({gainR, gainG, gainB}) * unit;
    arithmetic = (largest < 32767.0f);
    mulR = int16_t(lrintf(std::min(gainR * unit, 32767.0f)));
    mulG = int16_t(lrintf(std::min(gainG * unit, 32767.0f)));
    mulB = int16_t(lrintf(std::min(gainB * unit, 32767.0f)));

    hasCcm = (matrix != nullptr);
    for (int i = 0; i < 9; ++i) {
        ccm[i] = matrix ? int32_t(lrintf(matrix[i] * 1024.0f)) : ((i % 4 == 0) ? 1024 : 0);
    }
}

void Tone::setNoise(const float analogueGain) {
    const bool high = (analogueGain >= 8.0f);
    const bool some = (analogueGain >= 4.0f);
    chromaBox = high ? 3 : (some ? 2 : 0);
    chromaShift = high ? 2 : (some ? 1 : 0);
}

namespace {
// the centre crop of the sensor frame with the output's aspect ratio
void cropOf(const Geometry& geo, const uint32_t outWidth, const uint32_t outHeight,
            const uint32_t limitWidth, uint32_t* const cropW, uint32_t* const cropH) {
    *cropW = limitWidth ? std::min<uint32_t>(geo.width, limitWidth) : geo.width;
    *cropH = *cropW * outHeight / outWidth;
    if (*cropH > geo.height) {
        *cropH = geo.height;
        *cropW = uint32_t(geo.height) * outWidth / outHeight;
    }
}

// first pixel of the 2x2 window centred on output pixel i
uint32_t window(const uint32_t i, const uint32_t out, const uint32_t crop, const uint32_t size) {
    const uint32_t centre2 = (2 * i + 1) * crop;    // in 1/(2*out) source pixels
    const uint32_t first = (size - crop) / 2 + ((centre2 > out) ? ((centre2 - out) / (2 * out)) : 0);
    return std::min(first, size - 2);
}
}  // namespace

Scaler::Scaler(const Geometry& geo, const uint16_t outWidth, const uint16_t outHeight,
               const Mesh* const mesh, const uint32_t limitWidth)
        : width(outWidth), height(outHeight)
        , colR(outWidth), colB(outWidth), rowR(outHeight), rowB(outHeight) {
    cropOf(geo, outWidth, outHeight, limitWidth, &cropWidth, &cropHeight);
    const uint32_t cropW = cropWidth, cropH = cropHeight;

    for (uint32_t x = 0; x < outWidth; ++x) {
        const uint32_t sx = window(x, outWidth, cropW, geo.width);
        const uint32_t xr = ((sx & 1) == geo.redX) ? sx : (sx + 1);
        colR[x] = packedOffset(xr);
        colB[x] = packedOffset((xr == sx) ? (sx + 1) : sx);
    }

    // blocks of eight columns for the NEON look-up (32 bytes are read from the first
    // byte on: not beyond the pixels of a line, the last line has nothing after it)
    const uint32_t lineBytes = uint32_t(geo.width) * 5 / 4;
    const uint32_t blocks = outWidth / 8;
    gatherBase.resize(blocks);
    gatherR.resize(size_t(blocks) * 8);
    gatherB.resize(size_t(blocks) * 8);
    gather = (lineBytes >= 32) && (blocks > 0);
    for (uint32_t b = 0; gather && (b < blocks); ++b) {
        uint32_t first = lineBytes, last = 0;
        for (uint32_t x = b * 8; x < b * 8 + 8; ++x) {
            first = std::min<uint32_t>({first, colR[x], colB[x]});
            last = std::max<uint32_t>({last, colR[x], colB[x]});
        }
        first = std::min(first, lineBytes - 32);
        if (last - first > 31) {
            gather = false;
            break;
        }
        gatherBase[b] = uint16_t(first);
        for (uint32_t x = b * 8; x < b * 8 + 8; ++x) {
            gatherR[x] = uint8_t(colR[x] - first);
            gatherB[x] = uint8_t(colB[x] - first);
        }
    }

    for (uint32_t y = 0; y < outHeight; ++y) {
        const uint32_t sy = window(y, outHeight, cropH, geo.height);
        const uint32_t yr = ((sy & 1) == geo.redY) ? sy : (sy + 1);
        rowR[y] = yr;
        rowB[y] = (yr == sy) ? (sy + 1) : sy;
    }

    setShading(geo, mesh);
}

bool Scaler::sharesRowsOf(const Scaler& other, unsigned* const firstRow) const {
    if ((width != other.width) || (height > other.height) || (height == 0) ||
            (colR != other.colR) || (colB != other.colB)) {
        return false;
    }
    for (unsigned first = 0; first + height <= other.height; ++first) {
        if ((other.rowR[first] == rowR[0]) && (other.rowB[first] == rowB[0])) {
            if (!std::equal(rowR.begin(), rowR.end(), other.rowR.begin() + first) ||
                    !std::equal(rowB.begin(), rowB.end(), other.rowB.begin() + first)) {
                return false;
            }
            *firstRow = first;
            return true;
        }
    }
    return false;
}

void Scaler::setShading(const Geometry& geo, const Mesh* const mesh) {
    if (!mesh || (width == 0)) {
        shadeCols.clear();
        return;
    }
    const uint32_t outWidth = width;
    const uint32_t outHeight = height;
    const uint32_t cropW = cropWidth, cropH = cropHeight;

    // Lens roll-off. Horizontally the gains are interpolated here, once; between
    // two mesh rows per output row, in shadeLine().
    shadeCols.resize(size_t(kMeshHeight) * 3 * outWidth);
    shadeRow.resize(outHeight);
    shadeWeight.resize(outHeight);
    for (uint32_t x = 0; x < outWidth; ++x) {
        const float u = float(window(x, outWidth, cropW, geo.width) + 1) *
                        (kMeshWidth - 1) / geo.width;
        const int x0 = std::min(int(u), kMeshWidth - 2);
        const float fx = u - x0;
        for (int m = 0; m < kMeshHeight; ++m) {
            const auto at = [&](const int channel) {
                const float* const p = (*mesh)[channel] + m * kMeshWidth + x0;
                return p[0] * (1 - fx) + p[1] * fx;
            };
            uint16_t* const out = shadeCols.data() + size_t(m) * 3 * outWidth;
            out[x] = uint16_t(lrintf(at(0) * 256.0f));
            out[outWidth + x] = uint16_t(lrintf(0.5f * (at(1) + at(2)) * 256.0f));
            out[2 * outWidth + x] = uint16_t(lrintf(at(3) * 256.0f));
        }
    }
    for (uint32_t y = 0; y < outHeight; ++y) {
        const float v = float(window(y, outHeight, cropH, geo.height) + 1) *
                        (kMeshHeight - 1) / geo.height;
        const int y0 = std::min(int(v), kMeshHeight - 2);
        shadeRow[y] = uint8_t(y0);
        shadeWeight[y] = uint16_t(lrintf((v - y0) * 256.0f));
    }
}

void toRGBA(const uint8_t* const data, const uint32_t bytesPerLine, const Scaler& scaler,
            const Tone& tone, uint8_t* const dst, const size_t dstBytesPerLine,
            const SharedRows* const second) {
    const unsigned width = scaler.width;
    const uint8_t* const gamma = gammaTable();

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
        Rows rows(data, bytesPerLine, scaler, tone);
        const int16_t* const lr = rows.r();
        const int16_t* const lg = rows.g();
        const int16_t* const lb = rows.b();

        rows.start(firstRow);
        for (unsigned y = firstRow; y < endRow; ++y) {
            rows.make(y);
            packRGBA(gamma, lr, lg, lb, width, out);
            memcpy(dst + y * dstBytesPerLine, out, width * size_t(4));
            if (second && (y >= second->firstRow) && (y - second->firstRow < second->rows)) {
                memcpy(second->dst + (y - second->firstRow) * second->bytesPerLine, out,
                       width * size_t(4));
            }
        }
    }, bandsFor(tone));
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
    const uint8_t* const gamma = gammaTable();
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
        Rows rows(data, bytesPerLine, scaler, tone);
        const int16_t* const lr = rows.r();
        const int16_t* const lg = rows.g();
        const int16_t* const lb = rows.b();

        rows.start(firstRow);
        for (unsigned y = firstRow; y < endRow; ++y) {
            // chroma is taken from the even pixels of the even rows
            const bool chromaRow = !(y & 1);
            rows.make(y);

            for (unsigned x = 0; x < width; ++x) {
                const int r = gamma[lr[x]];
                const int g = gamma[lg[x]];
                const int b = gamma[lb[x]];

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
    }, bandsFor(tone));
}

}  // namespace raw
}  // namespace implementation
}  // namespace provider
}  // namespace camera
}  // namespace hardware
}  // namespace android
