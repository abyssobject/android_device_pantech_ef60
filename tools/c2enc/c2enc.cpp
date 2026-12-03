/*
 * c2enc: encode a moving test pattern through the Android codec framework (NDK AMediaCodec,
 * byte buffer input) with an encoder chosen by name - for ef60 "c2.v4l2.avc.encoder" and
 * "c2.v4l2.vp8.encoder", the V4L2 Codec2 service on top of the Venus kernel driver - and write
 * the coded stream. Test tool, not part of the ROM.
 *   c2enc <codec name> <mime> <width> <height> <frames> <fps> <bit rate> <out> [frame list]
 * The frame list gets one line per coded frame: size, key frame (1/0), time stamp in us - the
 * format tools/c2dec reads with C2DEC_INFO (needed for VP8, whose frames have no start code).
 * The pattern is the one of tools/v4l2enc (its host build writes the same frames as I420, for a
 * PSNR comparison on the PC). C2ENC_COLOR: the input color format to ask for (default 19,
 * YUV420Planar; 21 = YUV420SemiPlanar).
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>

#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <vector>

static long now_ms() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000;
}

/* frame n of the test pattern as I420 (same as tools/v4l2enc): a diagonal luma gradient that
 * moves 4 pixels per frame, a square that crosses the picture, slowly changing chroma */
static void pattern(std::vector<uint8_t>& f, unsigned width, unsigned height, unsigned n) {
    uint8_t *y = f.data(), *u = y + (size_t)width * height, *v = u + (size_t)width * height / 4;
    const unsigned bx = (n * 6) % (width - 64), by = (n * 3) % (height - 64);

    for (unsigned r = 0; r < height; r++)
        for (unsigned c = 0; c < width; c++) y[r * width + c] = (c + r + 4 * n) & 0xff;
    for (unsigned r = by; r < by + 64; r++) memset(y + r * width + bx, 235, 64);
    for (unsigned r = 0; r < height / 2; r++) {
        for (unsigned c = 0; c < width / 2; c++) {
            u[r * (width / 2) + c] = 64 + (((c + n) >> 2) & 0x7f);
            v[r * (width / 2) + c] = 64 + (((r + n) >> 2) & 0x7f);
        }
    }
}

/* I420 -> the input buffer: planar (19) or semiplanar (21) with the codec's stride */
static size_t fill(uint8_t* dst, size_t cap, const std::vector<uint8_t>& f, unsigned width,
                   unsigned height, int color, unsigned stride, unsigned slice) {
    const uint8_t *y = f.data(), *u = y + (size_t)width * height, *v = u + (size_t)width * height / 4;
    const size_t need = (size_t)stride * slice + (color == 21 ? (size_t)stride * (height / 2)
                                                              : 2 * (size_t)(stride / 2) * (height / 2));
    if (need > cap) return 0;
    for (unsigned r = 0; r < height; r++) memcpy(dst + (size_t)r * stride, y + (size_t)r * width, width);
    uint8_t* c0 = dst + (size_t)stride * slice;
    if (color == 21) {
        for (unsigned r = 0; r < height / 2; r++) {
            uint8_t* d = c0 + (size_t)r * stride;
            for (unsigned c = 0; c < width / 2; c++) {
                d[2 * c] = u[r * (width / 2) + c];
                d[2 * c + 1] = v[r * (width / 2) + c];
            }
        }
    } else {
        uint8_t* c1 = c0 + (size_t)(stride / 2) * (slice / 2);
        for (unsigned r = 0; r < height / 2; r++) {
            memcpy(c0 + (size_t)r * (stride / 2), u + (size_t)r * (width / 2), width / 2);
            memcpy(c1 + (size_t)r * (stride / 2), v + (size_t)r * (width / 2), width / 2);
        }
    }
    return need;
}

int main(int argc, char** argv) {
    if (argc < 9) {
        printf("usage: c2enc <codec name> <mime> <width> <height> <frames> <fps> <bit rate> <out> [frame list]\n");
        return 2;
    }
    setvbuf(stdout, nullptr, _IONBF, 0);
    const char *name = argv[1], *mime = argv[2];
    const unsigned width = atoi(argv[3]), height = atoi(argv[4]);
    const int frames = atoi(argv[5]), fps = atoi(argv[6]), bitrate = atoi(argv[7]);
    int color = getenv("C2ENC_COLOR") ? atoi(getenv("C2ENC_COLOR")) : 19;

    if (width < 96 || height < 96 || frames < 1 || fps < 1) {
        printf("RESULT C2ENC bad arguments\n");
        return 2;
    }
    FILE* out = fopen(argv[8], "wb");
    FILE* list = argc > 9 ? fopen(argv[9], "w") : nullptr;
    if (!out) {
        printf("RESULT C2ENC cannot write %s\n", argv[8]);
        return 1;
    }
    /*
     * A codec service hands its output buffers over with a call INTO this process (buffer pool
     * client manager). An app has binder threads for that; a plain command line process has none
     * and no coded buffer ever arrives. Start the thread pool (looked up at run time: the tool
     * only links libmediandk). Same as tools/c2dec.
     */
    if (void* nb = dlopen("libbinder_ndk.so", RTLD_NOW)) {
        if (auto start = (void (*)())dlsym(nb, "ABinderProcess_startThreadPool")) start();
        else printf("no ABinderProcess_startThreadPool\n");
    } else {
        printf("no libbinder_ndk.so: %s\n", dlerror());
    }

    AMediaCodec* codec = AMediaCodec_createCodecByName(name);
    if (!codec) {
        printf("RESULT C2ENC no codec %s\n", name);
        return 1;
    }
    AMediaFormat* fmt = AMediaFormat_new();
    AMediaFormat_setString(fmt, AMEDIAFORMAT_KEY_MIME, mime);
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_WIDTH, width);
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_HEIGHT, height);
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_COLOR_FORMAT, color);
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_BIT_RATE, bitrate);
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_FRAME_RATE, fps);
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_I_FRAME_INTERVAL, 1);
    media_status_t st = AMediaCodec_configure(codec, fmt, nullptr, nullptr, AMEDIACODEC_CONFIGURE_FLAG_ENCODE);
    AMediaFormat_delete(fmt);
    if (st != AMEDIA_OK) {
        printf("RESULT C2ENC configure failed (%d)\n", (int)st);
        return 1;
    }
    printf("configured\n");
    st = AMediaCodec_start(codec);
    if (st != AMEDIA_OK) {
        printf("RESULT C2ENC start failed (%d)\n", (int)st);
        return 1;
    }
    int32_t stride = width, slice = height, v;
    AMediaFormat* in = AMediaCodec_getInputFormat(codec);
    if (in) {
        printf("input format: %s\n", AMediaFormat_toString(in));
        if (AMediaFormat_getInt32(in, AMEDIAFORMAT_KEY_COLOR_FORMAT, &v)) color = v;
        if (AMediaFormat_getInt32(in, AMEDIAFORMAT_KEY_STRIDE, &v) && v >= (int32_t)width) stride = v;
        if (AMediaFormat_getInt32(in, AMEDIAFORMAT_KEY_SLICE_HEIGHT, &v) && v >= (int32_t)height) slice = v;
        AMediaFormat_delete(in);
    }
    if (color != 19 && color != 21) {
        printf("RESULT C2ENC input color format %d is not one this tool writes\n", color);
        AMediaCodec_stop(codec);
        AMediaCodec_delete(codec);
        return 1;
    }
    printf("codec: %s, input color %d stride %d slice %d\n", name, color, stride, slice);

    std::vector<uint8_t> frame((size_t)width * height * 3 / 2);
    int n_in = 0, n_out = 0, keys = 0, in_eos = 0, out_eos = 0;
    long long bytes = 0, csd = 0;
    const long t0 = now_ms();
    long first = -1, deadline = t0 + 120000;

    while (!out_eos && now_ms() < deadline) {
        if (!in_eos) {
            ssize_t i = AMediaCodec_dequeueInputBuffer(codec, 5000);
            if (i >= 0) {
                size_t cap = 0;
                uint8_t* buf = AMediaCodec_getInputBuffer(codec, i, &cap);
                const int64_t pts = (int64_t)n_in * 1000000 / fps;
                if (n_in < frames) {
                    pattern(frame, width, height, n_in);
                    size_t len = buf ? fill(buf, cap, frame, width, height, color, stride, slice) : 0;
                    if (n_in < 2) printf("input buffer %zd: %p, %zu bytes, frame needs %zu\n", i, buf, cap, len);
                    if (!len) {
                        printf("RESULT C2ENC input buffer of %zu bytes is too small\n", cap);
                        AMediaCodec_stop(codec);
                        AMediaCodec_delete(codec);
                        return 1;
                    }
                    AMediaCodec_queueInputBuffer(codec, i, 0, len, pts, 0);
                    n_in++;
                } else {
                    AMediaCodec_queueInputBuffer(codec, i, 0, 0, pts, AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
                    in_eos = 1;
                }
            }
        }
        AMediaCodecBufferInfo info;
        ssize_t o = AMediaCodec_dequeueOutputBuffer(codec, &info, 5000);
        if (o != AMEDIACODEC_INFO_TRY_AGAIN_LATER && n_out < 2)
            printf("output %zd: size %d flags 0x%x\n", o, o >= 0 ? info.size : 0, o >= 0 ? info.flags : 0);
        if (o >= 0) {
            size_t cap = 0;
            uint8_t* buf = AMediaCodec_getOutputBuffer(codec, o, &cap);
            if (buf && info.size > 0) {
                fwrite(buf + info.offset, 1, info.size, out);
                if (info.flags & 2 /* codec config */) {
                    csd += info.size;
                } else {
                    const int key = (info.flags & 1) ? 1 : 0;
                    if (first < 0) first = now_ms() - t0;
                    if (list) fprintf(list, "%d %d %lld\n", info.size, key, (long long)info.presentationTimeUs);
                    bytes += info.size;
                    keys += key;
                    n_out++;
                }
            }
            if (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) out_eos = 1;
            AMediaCodec_releaseOutputBuffer(codec, o, false);
        } else if (o == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
            AMediaFormat* of = AMediaCodec_getOutputFormat(codec);
            printf("output format: %s\n", AMediaFormat_toString(of));
            AMediaFormat_delete(of);
        }
    }
    const long ms = now_ms() - t0;
    fclose(out);
    if (list) fclose(list);
    AMediaCodec_stop(codec);
    AMediaCodec_delete(codec);
    printf("frames in %d, coded %d (%d key), %lld bytes + %lld config in %ld ms (%.1f fps), first after %ld ms, %lld kbit/s\n",
           n_in, n_out, keys, bytes, csd, ms, ms ? n_out * 1000.0 / ms : 0.0, first,
           n_out ? bytes * 8 * fps / n_out / 1000 : 0);
    printf("RESULT C2ENC in=%d coded=%d eos=%d\n", n_in, n_out, out_eos);
    return n_out > 0 && out_eos ? 0 : 1;
}