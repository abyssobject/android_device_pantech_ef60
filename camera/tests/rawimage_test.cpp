// SPDX-License-Identifier: Apache-2.0
// Host test of the camera HAL's raw conversion (camera/RawImage.cpp): runs toRGBA and toYCbCr
// on a pseudo-random packed RAW10 frame for several output sizes and buffer layouts and writes
// every output buffer (padding included, pre-filled with 0xA5) to stdout. Two builds of this
// program - one with the previous RawImage.cpp, one with the changed one - must write
// identical bytes: scripts/dev/rawimage_cmp.sh.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <algorithm>
#include <vector>

#include "RawImage.h"

using namespace android::hardware::camera::provider::implementation::raw;

static double nowMs() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

int main() {
    const struct { Geometry geo; uint32_t bpl; } sensors[] = {
        {{2104, 1560, 1, 1, 16}, 2632},     // rear (BGGR)
        {{1920, 1088, 0, 1, 16}, 2400},     // front (GBRG)
    };
    const struct { uint16_t w, h; } sizes[] = {{176, 144}, {640, 480}, {1280, 720}, {1600, 1200}, {1920, 1080}};
    double msRGBA = 0, msYUV = 0;

    for (const auto& s : sensors) {
        std::vector<uint8_t> raw(size_t(s.bpl) * s.geo.height);
        uint32_t x = 0x12345678u ^ s.geo.width;
        for (auto& b : raw) {
            x = x * 1664525u + 1013904223u;
            b = x >> 24;
        }
        Tone tone;
        tone.set(s.geo.black, 1.7f, 1.0f, 1.3f);

        // RAWIMAGE_BENCH=1: what each step of the colour path costs, for the preview
        // sizes the camera app uses (roll-off: a made-up mesh, 1.0 in the middle to 2.0
        // in the corners; matrix: a made-up one with rows summing to 1)
        if (getenv("RAWIMAGE_BENCH")) {
            static Mesh mesh;
            for (int c = 0; c < 4; ++c) {
                for (int i = 0; i < kMeshWidth * kMeshHeight; ++i) {
                    const float dx = (i % kMeshWidth) / float(kMeshWidth - 1) - 0.5f;
                    const float dy = (i / kMeshWidth) / float(kMeshHeight - 1) - 0.5f;
                    mesh[c][i] = 1.0f + 2.0f * (dx * dx + dy * dy);
                }
            }
            const float matrix[9] = {1.6f, -0.4f, -0.2f, -0.3f, 1.5f, -0.2f, -0.1f, -0.6f, 1.7f};
            const uint16_t w = (s.geo.width > 2000) ? 1280 : 640, h = (s.geo.width > 2000) ? 960 : 480;
            const struct { const char* name; bool mesh, ccm; float gain; } steps[] = {
                {"plain", false, false, 1}, {"matrix", false, true, 1}, {"roll-off", true, false, 1},
                {"roll-off + matrix", true, true, 1}, {"... + noise 4x", true, true, 4},
                {"... + noise 8x", true, true, 8},
            };
            for (const auto& step : steps) {
                Tone t2;
                t2.set(s.geo.black, 1.7f, 1.0f, 1.3f, step.ccm ? matrix : nullptr);
                t2.setNoise(step.gain);
                const Scaler scaler(s.geo, w, h, step.mesh ? &mesh : nullptr);
                const size_t stride = w * 4 + 64;
                std::vector<uint8_t> rgba(stride * h, 0xA5);
                std::vector<uint8_t> yPlane(size_t(w) * h), cPlane(size_t(w) * h / 2 + 2);
                android_ycbcr d;
                memset(&d, 0, sizeof(d));
                d.y = yPlane.data();
                d.ystride = w;
                d.cstride = w;
                d.cb = cPlane.data();
                d.cr = cPlane.data() + 1;
                d.chroma_step = 2;
                double best[2] = {1e9, 1e9};
                for (int i = 0; i < 12; ++i) {
                    double t = nowMs();
                    toRGBA(raw.data(), s.bpl, scaler, t2, rgba.data(), stride);
                    best[0] = std::min(best[0], nowMs() - t);
                    t = nowMs();
                    toYCbCr(raw.data(), s.bpl, scaler, t2, d, true);
                    best[1] = std::min(best[1], nowMs() - t);
                }
                fprintf(stderr, "%ux%u %-20s toRGBA %6.2f ms  toYCbCr %6.2f ms (best of 12)\n",
                        w, h, step.name, best[0], best[1]);
            }
        }

        for (const auto& z : sizes) {
            if (z.w > s.geo.width || z.h > s.geo.height) continue;
            const Scaler scaler(s.geo, z.w, z.h);

            // RGBA with a padded stride
            const size_t stride = z.w * 4 + 64;
            std::vector<uint8_t> rgba(stride * z.h, 0xA5);
            double t = nowMs();
            toRGBA(raw.data(), s.bpl, scaler, tone, rgba.data(), stride);
            msRGBA += nowMs() - t;
            // RAWIMAGE_BENCH=1: timing only (the phone): ten more runs of each conversion
            if (getenv("RAWIMAGE_BENCH")) {
                t = nowMs();
                for (int i = 0; i < 10; ++i) toRGBA(raw.data(), s.bpl, scaler, tone, rgba.data(), stride);
                const double ms = (nowMs() - t) / 10;
                // ... and thirty runs paced like camera frames: one conversion, then idle
                // until the next 33 ms tick (cores go idle, the governor sees a light load)
                double paced = 0;
                for (int i = 0; i < 30; ++i) {
                    const double start = nowMs();
                    toRGBA(raw.data(), s.bpl, scaler, tone, rgba.data(), stride);
                    const double took = nowMs() - start;
                    paced += took;
                    if (took < 33) usleep(useconds_t((33 - took) * 1000));
                }
                paced /= 30;
                fprintf(stderr, "toRGBA %4ux%-4u from %ux%u: back to back %6.2f ms (%5.2f ms/Mpixel), "
                        "one per 33 ms %6.2f ms\n", z.w, z.h, s.geo.width, s.geo.height, ms,
                        ms / (z.w * z.h / 1e6), paced);
                continue;
            }
            fwrite(rgba.data(), 1, rgba.size(), stdout);

            // 4:2:0 in three layouts: NV12 (Cb first), NV21 (Cr first), planar I420
            for (int layout = 0; layout < 3; ++layout) {
                const size_t ys = z.w + 32, cs = (layout == 2) ? (z.w / 2 + 16) : (z.w + 32);
                std::vector<uint8_t> yPlane(ys * z.h, 0xA5);
                std::vector<uint8_t> c1(cs * (z.h / 2) + 1, 0xA5), c2(cs * (z.h / 2) + 1, 0xA5);
                android_ycbcr d;
                memset(&d, 0, sizeof(d));
                d.y = yPlane.data();
                d.ystride = ys;
                d.cstride = cs;
                if (layout == 0) { d.cb = c1.data(); d.cr = c1.data() + 1; d.chroma_step = 2; }
                else if (layout == 1) { d.cr = c1.data(); d.cb = c1.data() + 1; d.chroma_step = 2; }
                else { d.cb = c1.data(); d.cr = c2.data(); d.chroma_step = 1; }
                t = nowMs();
                toYCbCr(raw.data(), s.bpl, scaler, tone, d);
                msYUV += nowMs() - t;
                fwrite(yPlane.data(), 1, yPlane.size(), stdout);
                fwrite(c1.data(), 1, c1.size(), stdout);
                fwrite(c2.data(), 1, c2.size(), stdout);
            }
        }
    }
    fprintf(stderr, "toRGBA %.1f ms, toYCbCr %.1f ms in total (host, ordinary memory)\n", msRGBA, msYUV);
    return 0;
}
