/*
 * c2dec: decode an H.264 elementary stream through the Android codec framework (NDK
 * AMediaCodec) with a codec chosen by name - for ef60 "c2.v4l2.avc.decoder", the V4L2 Codec2
 * service on top of the Venus kernel driver - and write the visible frames as I420, so that the
 * PC can compare them bit for bit with its software reference. Test tool, not part of the ROM.
 *   c2dec <codec name> <in.h264> <width> <height> <out.yuv>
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

static std::vector<uint8_t> bs;
static size_t bs_pos;

static long next_nal(size_t p) {
    for (size_t i = p; i + 3 <= bs.size(); i++)
        if (bs[i] == 0 && bs[i + 1] == 0 && bs[i + 2] == 1) return i + 3;
    return -1;
}

/* same splitter as tools/v4l2dec: one picture per access unit */
static size_t next_access_unit(size_t* start) {
    long n = next_nal(bs_pos);
    int seen_slice = 0;
    if (n < 0) return 0;
    *start = n - 3;
    if (*start > 0 && bs[*start - 1] == 0) (*start)--;
    for (;;) {
        int type = bs[n] & 0x1f;
        int first_mb0 = (n + 1 < (long)bs.size()) && (bs[n + 1] & 0x80);
        int is_slice = type == 1 || type == 5;
        if (seen_slice && ((is_slice && first_mb0) || type == 6 || type == 7 || type == 8 || type == 9)) {
            size_t end = n - 3;
            if (end > *start && bs[end - 1] == 0) end--;
            bs_pos = end;
            return end - *start;
        }
        if (is_slice) seen_slice = 1;
        long m = next_nal(n);
        if (m < 0) {
            bs_pos = bs.size();
            return bs.size() - *start;
        }
        n = m;
    }
}

static long now_ms() {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static int32_t fmt_int(AMediaFormat* f, const char* key, int32_t def) {
    int32_t v;
    return AMediaFormat_getInt32(f, key, &v) ? v : def;
}

int main(int argc, char** argv) {
    if (argc < 6) {
        printf("usage: c2dec <codec name> <in.h264> <width> <height> <out.yuv>\n");
        return 2;
    }
    const char* name = argv[1];
    const int w = atoi(argv[3]), h = atoi(argv[4]);
    FILE* in = fopen(argv[2], "rb");
    FILE* out = fopen(argv[5], "wb");
    if (!in || !out) {
        printf("cannot open the files\n");
        return 1;
    }
    uint8_t chunk[65536];
    size_t r;
    while ((r = fread(chunk, 1, sizeof(chunk), in)) > 0) bs.insert(bs.end(), chunk, chunk + r);
    fclose(in);

    /*
     * A codec service hands its output buffers over with a call INTO this process (buffer pool
     * client manager). An app has binder threads for that; a plain command line process has none
     * and the service then blocks on its first output buffer. Start the thread pool (looked up at
     * run time: the tool only links libmediandk).
     */
    if (void* nb = dlopen("libbinder_ndk.so", RTLD_NOW)) {
        if (auto start = (void (*)())dlsym(nb, "ABinderProcess_startThreadPool")) start();
        else printf("no ABinderProcess_startThreadPool\n");
    } else {
        printf("no libbinder_ndk.so: %s\n", dlerror());
    }

    AMediaCodec* codec = AMediaCodec_createCodecByName(name);
    if (!codec) {
        printf("RESULT C2DEC no codec %s\n", name);
        return 1;
    }
    AMediaFormat* fmt = AMediaFormat_new();
    AMediaFormat_setString(fmt, AMEDIAFORMAT_KEY_MIME, "video/avc");
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_WIDTH, w);
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_HEIGHT, h);
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_COLOR_FORMAT, 0x7f420888);  // YUV420Flexible
    media_status_t st = AMediaCodec_configure(codec, fmt, nullptr, nullptr, 0);
    AMediaFormat_delete(fmt);
    if (st != AMEDIA_OK || AMediaCodec_start(codec) != AMEDIA_OK) {
        printf("RESULT C2DEC configure/start failed (%d)\n", st);
        return 1;
    }
    char* cname = nullptr;
    if (AMediaCodec_getName(codec, &cname) == AMEDIA_OK) {
        printf("codec: %s\n", cname);
        AMediaCodec_releaseName(codec, cname);
    }

    int32_t stride = w, slice = h, color = 0, cl = 0, ct = 0, cr = w - 1, cb = h - 1;
    int sent = 0, got = 0;
    bool in_eos = false, out_eos = false;
    int64_t pts = 0;
    const long t0 = now_ms();
    std::vector<uint8_t> frame((size_t)w * h * 3 / 2);
    while (!out_eos && now_ms() - t0 < 60000) {
        if (!in_eos) {
            ssize_t ii = AMediaCodec_dequeueInputBuffer(codec, 5000);
            if (ii >= 0) {
                size_t cap, start = 0, len = next_access_unit(&start);
                uint8_t* buf = AMediaCodec_getInputBuffer(codec, ii, &cap);
                if (len == 0) {
                    AMediaCodec_queueInputBuffer(codec, ii, 0, 0, pts,
                                                 AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
                    in_eos = true;
                } else if (len > cap) {
                    printf("access unit of %zu bytes does not fit (%zu)\n", len, cap);
                    return 1;
                } else {
                    memcpy(buf, bs.data() + start, len);
                    AMediaCodec_queueInputBuffer(codec, ii, 0, len, pts, 0);
                    pts += 33333;
                    sent++;
                }
            }
        }
        AMediaCodecBufferInfo info;
        ssize_t oi = AMediaCodec_dequeueOutputBuffer(codec, &info, 5000);
        if (oi == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
            AMediaFormat* of = AMediaCodec_getOutputFormat(codec);
            stride = fmt_int(of, AMEDIAFORMAT_KEY_STRIDE, w);
            slice = fmt_int(of, AMEDIAFORMAT_KEY_SLICE_HEIGHT, h);
            color = fmt_int(of, AMEDIAFORMAT_KEY_COLOR_FORMAT, 0);
            AMediaFormat_getRect(of, AMEDIAFORMAT_KEY_DISPLAY_CROP, &cl, &ct, &cr, &cb);
            printf("output format: %s\n", AMediaFormat_toString(of));
            AMediaFormat_delete(of);
        } else if (oi >= 0) {
            size_t osz;
            uint8_t* ob = AMediaCodec_getOutputBuffer(codec, oi, &osz);
            if (info.size > 0 && ob) {
                /* semi-planar (NV12) or planar (I420) input, visible w x h as I420 out */
                const uint8_t* y = ob + info.offset + (size_t)ct * stride + cl;
                const uint8_t* c = ob + info.offset + (size_t)stride * slice;
                const bool planar = color == 19 /* YUV420Planar */;
                for (int row = 0; row < h; row++) memcpy(&frame[(size_t)row * w], y + (size_t)row * stride, w);
                uint8_t* u = &frame[(size_t)w * h];
                uint8_t* v = u + (size_t)(w / 2) * (h / 2);
                for (int row = 0; row < h / 2; row++) {
                    for (int col = 0; col < w / 2; col++) {
                        if (planar) {
                            u[row * (w / 2) + col] = c[(size_t)(row + ct / 2) * (stride / 2) + col + cl / 2];
                            v[row * (w / 2) + col] = c[(size_t)(stride / 2) * (slice / 2) +
                                                       (row + ct / 2) * (stride / 2) + col + cl / 2];
                        } else {
                            const uint8_t* p = c + (size_t)(row + ct / 2) * stride + (col + cl / 2) * 2;
                            u[row * (w / 2) + col] = p[0];
                            v[row * (w / 2) + col] = p[1];
                        }
                    }
                }
                fwrite(frame.data(), 1, frame.size(), out);
                got++;
            }
            if (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) out_eos = true;
            AMediaCodec_releaseOutputBuffer(codec, oi, false);
        } else if (oi < AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED) {
            /* not "try again"/"changed": the codec failed (e.g. its service died) */
            printf("dequeueOutputBuffer error %zd after %d frames\n", oi, got);
            break;
        }
    }
    const long ms = now_ms() - t0;
    fclose(out);
    AMediaCodec_stop(codec);
    AMediaCodec_delete(codec);
    printf("access units %d, frames %d in %ld ms (%.1f fps), stride %d slice %d color %#x crop %d,%d-%d,%d\n",
           sent, got, ms, ms ? got * 1000.0 / ms : 0.0, stride, slice, color, cl, ct, cr, cb);
    printf("RESULT C2DEC frames=%d eos=%d\n", got, out_eos ? 1 : 0);
    return got > 0 ? 0 : 1;
}
