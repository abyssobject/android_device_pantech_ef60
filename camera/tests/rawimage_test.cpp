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
