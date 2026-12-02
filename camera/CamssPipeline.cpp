/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define FAILURE_DEBUG_PREFIX "CamssPipeline"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>

#include <linux/media.h>
#include <linux/v4l2-subdev.h>
#include <linux/videodev2.h>

#include <log/log.h>

#include "CamssPipeline.h"
#include "debug.h"

namespace android {
namespace hardware {
namespace camera {
namespace provider {
namespace implementation {
namespace hw {

namespace {
constexpr char kIspif[] = "msm_ispif0";
constexpr char kRdi[] = "msm_vfe0_rdi0";
constexpr char kVideo[] = "msm_vfe0_video0";
constexpr int kNumBuffers = 4;
constexpr uint32_t kBufType = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
constexpr int64_t kOneSecondNs = 1000000000;

// The device node of a character device number. Looked up by stat() on the
// candidate names instead of /sys/dev/char/M:m/uevent: no sysfs access needed.
std::string findCharDevice(const unsigned devMajor, const unsigned devMinor) {
    static const struct { const char* fmt; int n; } kNames[] = {
        {"/dev/v4l-subdev%d", 64}, {"/dev/video%d", 32},
    };

    for (const auto& names : kNames) {
        for (int i = 0; i < names.n; ++i) {
            char path[32];
            snprintf(path, sizeof(path), names.fmt, i);
            struct stat st;
            if (!stat(path, &st) && S_ISCHR(st.st_mode) &&
                    (major(st.st_rdev) == devMajor) && (minor(st.st_rdev) == devMinor)) {
                return path;
            }
        }
    }

    return {};
}

int64_t monotonicNowNs() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return kOneSecondNs * ts.tv_sec + ts.tv_nsec;
}
}  // namespace

bool CamssPipeline::entityPresent(const char* const prefix) {
    const size_t len = strlen(prefix);

    for (int i = 0; i < 4; ++i) {
        char path[24];
        snprintf(path, sizeof(path), "/dev/media%d", i);
        base::unique_fd fd(::open(path, O_RDWR | O_CLOEXEC));
        struct media_device_info info;
        memset(&info, 0, sizeof(info));
        if (!fd.ok() || ioctl(fd.get(), MEDIA_IOC_DEVICE_INFO, &info) ||
                strcmp(info.driver, "qcom-camss")) {
            continue;
        }
        for (uint32_t id = 0;;) {
            struct media_entity_desc d;
            memset(&d, 0, sizeof(d));
            d.id = id | MEDIA_ENT_ID_FLAG_NEXT;
            if (ioctl(fd.get(), MEDIA_IOC_ENUM_ENTITIES, &d) < 0) {
                break;
            }
            id = d.id;
            if (!strncmp(d.name, prefix, len)) {
                return true;
            }
        }
    }

    return false;
}

bool CamssPipeline::enumerateEntities() {
    mEntities.clear();

    for (uint32_t id = 0;;) {
        struct media_entity_desc d;
        memset(&d, 0, sizeof(d));
        d.id = id | MEDIA_ENT_ID_FLAG_NEXT;
        if (ioctl(mMediaFd.get(), MEDIA_IOC_ENUM_ENTITIES, &d) < 0) {
            break;
        }
        id = d.id;
        mEntities.push_back({d.name, d.id, findCharDevice(d.dev.major, d.dev.minor)});
    }

    return !mEntities.empty();
}

const CamssPipeline::Entity* CamssPipeline::findEntity(const char* const name) const {
    for (const Entity& e : mEntities) {
        if (e.name == name) {
            return &e;
        }
    }

    // A name ending in a space is a prefix: sensor entities are "<driver> <bus>-<address>"
    // and the I2C bus number is not a property of the camera ("imx135 1-0010" became
    // "imx135 4-0010" when the bus numbers of the board were fixed).
    const size_t len = strlen(name);
    if ((len > 0) && (name[len - 1] == ' ')) {
        for (const Entity& e : mEntities) {
            if (e.name.compare(0, len, name) == 0) {
                return &e;
            }
        }
    }

    return FAILURE_V(nullptr, "no media entity '%s'", name);
}

bool CamssPipeline::setupLink(const char* const src, const int srcPad,
                              const char* const dst, const int dstPad,
                              const bool on) {
    const Entity* const s = findEntity(src);
    const Entity* const d = findEntity(dst);
    if (!s || !d) {
        return false;
    }

    struct media_link_desc l;
    memset(&l, 0, sizeof(l));
    l.source.entity = s->id;
    l.source.index = srcPad;
    l.source.flags = MEDIA_PAD_FL_SOURCE;
    l.sink.entity = d->id;
    l.sink.index = dstPad;
    l.sink.flags = MEDIA_PAD_FL_SINK;
    l.flags = on ? MEDIA_LNK_FL_ENABLED : 0;
    if (ioctl(mMediaFd.get(), MEDIA_IOC_SETUP_LINK, &l) < 0) {
        return FAILURE_V(false, "link %s:%d -> %s:%d %s: %s", src, srcPad, dst, dstPad,
                         (on ? "on" : "off"), strerror(errno));
    }

    return true;
}

bool CamssPipeline::setupLinks(const bool on) {
    if (on) {
        return setupLink(mCsiphy, 1, mCsid, 0, true) &&
               setupLink(mCsid, 1, kIspif, 0, true) &&
               setupLink(kIspif, 1, kRdi, 0, true);
    } else {
        // all three, even if one fails
        bool ok = setupLink(kIspif, 1, kRdi, 0, false);
        ok = setupLink(mCsid, 1, kIspif, 0, false) && ok;
        return setupLink(mCsiphy, 1, mCsid, 0, false) && ok;
    }
}

bool CamssPipeline::setPadFormat(const char* const entity, const int pad) const {
    const Entity* const e = findEntity(entity);
    if (!e) {
        return false;
    }

    base::unique_fd fd(::open(e->node.c_str(), O_RDWR | O_CLOEXEC));
    if (!fd.ok()) {
        return FAILURE_V(false, "open '%s' (%s): %s", e->node.c_str(), entity, strerror(errno));
    }

    struct v4l2_subdev_format f;
    memset(&f, 0, sizeof(f));
    f.which = V4L2_SUBDEV_FORMAT_ACTIVE;
    f.pad = pad;
    f.format.width = mCfg.width;
    f.format.height = mCfg.height;
    f.format.code = mCfg.mbusCode;
    f.format.field = V4L2_FIELD_NONE;
    if (ioctl(fd.get(), VIDIOC_SUBDEV_S_FMT, &f) < 0) {
        return FAILURE_V(false, "S_FMT %s:%d: %s", entity, pad, strerror(errno));
    }

    if ((f.format.width != mCfg.width) || (f.format.height != mCfg.height) ||
            (f.format.code != mCfg.mbusCode)) {
        return FAILURE_V(false, "%s:%d changed the format to %ux%u code 0x%04x", entity, pad,
                         f.format.width, f.format.height, f.format.code);
    }

    return true;
}

bool CamssPipeline::open(const Config& cfg) {
    close();

    mCfg = cfg;
    snprintf(mCsiphy, sizeof(mCsiphy), "msm_csiphy%d", cfg.csiphy);
    snprintf(mCsid, sizeof(mCsid), "msm_csid%d", cfg.csid);

    for (int i = 0; (i < 4) && !mMediaFd.ok(); ++i) {
        char path[24];
        snprintf(path, sizeof(path), "/dev/media%d", i);
        base::unique_fd fd(::open(path, O_RDWR | O_CLOEXEC));
        struct media_device_info info;
        memset(&info, 0, sizeof(info));
        if (fd.ok() && !ioctl(fd.get(), MEDIA_IOC_DEVICE_INFO, &info) &&
                !strcmp(info.driver, "qcom-camss")) {
            mMediaFd = std::move(fd);
        }
    }

    if (!mMediaFd.ok()) {
        return FAILURE_V(false, "%s", "no qcom-camss media device");
    }

    if (!enumerateEntities()) {
        close();
        return FAILURE(false);
    }

    // A link of the other sensor left enabled (a HAL that died while streaming)
    // would make ispif0's sink pad busy.
    for (int i = 0; i < 4; ++i) {
        char csid[16];
        snprintf(csid, sizeof(csid), "msm_csid%d", i);
        if (i != cfg.csid) {
            setupLink(csid, 1, kIspif, 0, false);
        }
    }

    mLinked = true;  // from here on close() takes the links down again
    if (!setupLinks(true)) {
        close();
        return false;
    }

    const Entity* const sensor = findEntity(cfg.sensorEntity);
    const Entity* const video = findEntity(kVideo);
    if (!sensor || !video) {
        close();
        return false;
    }

    mSensorFd.reset(::open(sensor->node.c_str(), O_RDWR | O_CLOEXEC));
    if (!mSensorFd.ok()) {
        close();
        return FAILURE_V(false, "open '%s' (%s): %s", sensor->node.c_str(), cfg.sensorEntity,
                         strerror(errno));
    }

    if (cfg.lensEntity) {
        const size_t len = strlen(cfg.lensEntity);
        for (const Entity& e : mEntities) {
            if (e.name.compare(0, len, cfg.lensEntity) == 0) {
                mLensFd.reset(::open(e.node.c_str(), O_RDWR | O_CLOEXEC));
                if (!mLensFd.ok()) {
                    ALOGW("%s: open '%s' (%s): %s", __func__, e.node.c_str(), e.name.c_str(),
                          strerror(errno));
                }
                break;
            }
        }
    }

    if (!setPadFormat(cfg.sensorEntity, 0) || !setPadFormat(mCsiphy, 0) ||
            !setPadFormat(mCsid, 0) || !setPadFormat(kIspif, 0) || !setPadFormat(kRdi, 0)) {
        close();
        return false;
    }

    mVideoFd.reset(::open(video->node.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC));
    if (!mVideoFd.ok()) {
        close();
        return FAILURE_V(false, "open '%s' (%s): %s", video->node.c_str(), kVideo,
                         strerror(errno));
    }

    struct v4l2_format f;
    memset(&f, 0, sizeof(f));
    f.type = kBufType;
    f.fmt.pix_mp.width = cfg.width;
    f.fmt.pix_mp.height = cfg.height;
    f.fmt.pix_mp.pixelformat = cfg.fourcc;
    f.fmt.pix_mp.field = V4L2_FIELD_NONE;
    f.fmt.pix_mp.num_planes = 1;
    if (ioctl(mVideoFd.get(), VIDIOC_S_FMT, &f) < 0) {
        close();
        return FAILURE_V(false, "S_FMT: %s", strerror(errno));
    }

    mBytesPerLine = f.fmt.pix_mp.plane_fmt[0].bytesperline;
    if ((f.fmt.pix_mp.width != cfg.width) || (f.fmt.pix_mp.height != cfg.height) ||
            (f.fmt.pix_mp.pixelformat != cfg.fourcc) ||
            (mBytesPerLine < (cfg.width * 5 + 3) / 4) ||
            (f.fmt.pix_mp.plane_fmt[0].sizeimage < mBytesPerLine * cfg.height)) {
        close();
        return FAILURE_V(false, "video node format %ux%u %.4s bytesperline=%u sizeimage=%u",
                         f.fmt.pix_mp.width, f.fmt.pix_mp.height,
                         reinterpret_cast<const char*>(&f.fmt.pix_mp.pixelformat),
                         mBytesPerLine, f.fmt.pix_mp.plane_fmt[0].sizeimage);
    }

    struct v4l2_requestbuffers rb;
    memset(&rb, 0, sizeof(rb));
    rb.count = cfg.numBuffers ? cfg.numBuffers : kNumBuffers;
    rb.type = kBufType;
    rb.memory = V4L2_MEMORY_MMAP;
    if ((ioctl(mVideoFd.get(), VIDIOC_REQBUFS, &rb) < 0) || (rb.count < 2)) {
        close();
        return FAILURE_V(false, "REQBUFS: %s (count=%u)", strerror(errno), rb.count);
    }

    for (unsigned i = 0; i < rb.count; ++i) {
        struct v4l2_plane plane;
        struct v4l2_buffer b;
        memset(&b, 0, sizeof(b));
        memset(&plane, 0, sizeof(plane));
        b.type = kBufType;
        b.memory = V4L2_MEMORY_MMAP;
        b.index = i;
        b.m.planes = &plane;
        b.length = 1;
        if (ioctl(mVideoFd.get(), VIDIOC_QUERYBUF, &b) < 0) {
            close();
            return FAILURE_V(false, "QUERYBUF: %s", strerror(errno));
        }

        void* const map = mmap(nullptr, plane.length, PROT_READ, MAP_SHARED,
                               mVideoFd.get(), plane.m.mem_offset);
        if (map == MAP_FAILED) {
            close();
            return FAILURE_V(false, "mmap: %s", strerror(errno));
        }
        mBuffers.push_back({map, plane.length});
    }

    ALOGI("%s: %s %ux%u %.4s bytesperline=%u, %zu buffers", __func__, cfg.sensorEntity,
          cfg.width, cfg.height, reinterpret_cast<const char*>(&cfg.fourcc),
          mBytesPerLine, mBuffers.size());
    return true;
}

bool CamssPipeline::queueBuffer(const int index) {
    struct v4l2_plane plane;
    struct v4l2_buffer b;
    memset(&b, 0, sizeof(b));
    memset(&plane, 0, sizeof(plane));
    b.type = kBufType;
    b.memory = V4L2_MEMORY_MMAP;
    b.index = index;
    b.m.planes = &plane;
    b.length = 1;
    if (ioctl(mVideoFd.get(), VIDIOC_QBUF, &b) < 0) {
        return FAILURE_V(false, "QBUF(%d): %s", index, strerror(errno));
    }

    return true;
}

bool CamssPipeline::start() {
    if (!isOpen()) {
        return FAILURE(false);
    }
    if (mStreaming) {
        return true;
    }

    for (size_t i = 0; i < mBuffers.size(); ++i) {
        if (!queueBuffer(i)) {
            return false;
        }
    }

    int type = kBufType;
    if (ioctl(mVideoFd.get(), VIDIOC_STREAMON, &type) < 0) {
        return FAILURE_V(false, "STREAMON: %s", strerror(errno));
    }

    mStreaming = true;
    ALOGI("%s: %s streaming", __func__, mCfg.sensorEntity);
    return true;
}

void CamssPipeline::close() {
    if (mVideoFd.ok()) {
        // also when STREAMON failed half way: STREAMOFF returns the queued buffers
        int type = kBufType;
        if (ioctl(mVideoFd.get(), VIDIOC_STREAMOFF, &type) < 0) {
            ALOGE("%s: STREAMOFF: %s", __func__, strerror(errno));
        }
    }
    mStreaming = false;

    for (const Buffer& b : mBuffers) {
        munmap(b.map, b.length);
    }
    mBuffers.clear();

    mVideoFd.reset();
    mLensFd.reset();
    mSensorFd.reset();

    if (mLinked) {
        setupLinks(false);
        mLinked = false;
        ALOGI("%s: %s released", __func__, mCfg.sensorEntity);
    }

    mMediaFd.reset();
    mEntities.clear();
}

bool CamssPipeline::acquireNewestFrame(Frame* const frame, const int timeoutMs) {
    if (!mStreaming) {
        return FAILURE(false);
    }

    const int64_t deadlineNs = monotonicNowNs() + timeoutMs * INT64_C(1000000);
    int newest = -1;

    while (true) {
        struct v4l2_plane plane;
        struct v4l2_buffer b;
        memset(&b, 0, sizeof(b));
        memset(&plane, 0, sizeof(plane));
        b.type = kBufType;
        b.memory = V4L2_MEMORY_MMAP;
        b.m.planes = &plane;
        b.length = 1;

        if (ioctl(mVideoFd.get(), VIDIOC_DQBUF, &b) < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno != EAGAIN) {
                if (newest >= 0) {
                    queueBuffer(newest);
                }
                return FAILURE_V(false, "DQBUF: %s", strerror(errno));
            }
            if (newest >= 0) {
                // The queue is drained, `frame` is the newest one. Copy it out and give the
                // buffer straight back: the V4L2 buffer is uncached DMA memory, which the
                // debayer (byte and line oriented reads) processed several times slower than
                // ordinary memory (p41: 640x480 preview at 13 fps, 1600x1200 at 4 fps), while
                // one bulk copy of the 2.6-4.1 MB frame takes 4-6 ms.
                const Buffer& buf = mBuffers[newest];
                if (mFrameCopy.size() < buf.length) {
                    mFrameCopy.resize(buf.length);
                }
                const int64_t copyStartNs = monotonicNowNs();
                memcpy(mFrameCopy.data(), buf.map, buf.length);
                frame->copyNs = monotonicNowNs() - copyStartNs;
                frame->data = mFrameCopy.data();
                frame->index = -1;
                queueBuffer(newest);
                return true;
            }

            const int64_t remainingNs = deadlineNs - monotonicNowNs();
            struct pollfd p = {.fd = mVideoFd.get(), .events = POLLIN, .revents = 0};
            if ((remainingNs <= 0) || (poll(&p, 1, remainingNs / 1000000 + 1) <= 0)) {
                return FAILURE_V(false, "no frame within %d ms", timeoutMs);
            }
            continue;
        }

        if (newest >= 0) {
            queueBuffer(newest);    // a stale frame
            newest = -1;
        }

        if ((b.flags & V4L2_BUF_FLAG_ERROR) || (b.index >= mBuffers.size())) {
            queueBuffer(b.index);   // a corrupted frame
            continue;
        }

        newest = b.index;
        frame->data = static_cast<const uint8_t*>(mBuffers[b.index].map);
        frame->bytesPerLine = mBytesPerLine;
        frame->sequence = b.sequence;
        frame->index = b.index;
        if ((b.flags & V4L2_BUF_FLAG_TIMESTAMP_MASK) == V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC) {
            frame->timestampNs = kOneSecondNs * b.timestamp.tv_sec +
                                 INT64_C(1000) * b.timestamp.tv_usec;
        } else {
            frame->timestampNs = monotonicNowNs();
        }
    }
}

void CamssPipeline::releaseFrame(const Frame& frame) {
    if (mStreaming && (frame.index >= 0)) {
        queueBuffer(frame.index);
    }
}

bool CamssPipeline::setSensorControl(const uint32_t id, const int32_t value) {
    struct v4l2_control c = {.id = id, .value = value};
    if (!mSensorFd.ok() || (ioctl(mSensorFd.get(), VIDIOC_S_CTRL, &c) < 0)) {
        return FAILURE_V(false, "S_CTRL 0x%08x = %d: %s", id, value, strerror(errno));
    }

    return true;
}

bool CamssPipeline::setLensPosition(const int32_t position) {
    struct v4l2_control c = {.id = V4L2_CID_FOCUS_ABSOLUTE, .value = position};
    if (!mLensFd.ok() || !mStreaming || (ioctl(mLensFd.get(), VIDIOC_S_CTRL, &c) < 0)) {
        return FAILURE_V(false, "lens position %d: %s", position,
                         !mLensFd.ok() ? "no lens" : !mStreaming ? "not streaming" :
                         strerror(errno));
    }

    return true;
}

}  // namespace hw
}  // namespace implementation
}  // namespace provider
}  // namespace camera
}  // namespace hardware
}  // namespace android
