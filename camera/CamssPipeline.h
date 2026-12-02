/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <stdint.h>
#include <string>
#include <vector>

#include <android-base/unique_fd.h>

namespace android {
namespace hardware {
namespace camera {
namespace provider {
namespace implementation {
namespace hw {

// One sensor on the qcom-camss media device, captured as packed RAW10 through
//   sensor -> msm_csiphyN -> msm_csidM -> msm_ispif0 -> msm_vfe0_rdi0 -> msm_vfe0_video0
// (the ioctl sequence of tools/camcap in the project tree). Both sensors share
// ispif0/rdi0/video0, so only one pipeline can be open at a time.
struct CamssPipeline {
    struct Config {
        const char* sensorEntity;
        int csiphy;
        int csid;
        uint32_t width;
        uint32_t height;
        uint32_t mbusCode;
        uint32_t fourcc;
        uint32_t numBuffers;    // V4L2 buffers to ask for, 0: the default (4)
        // the focus actuator's entity (a prefix, as sensorEntity), or nullptr. A kernel
        // without the lens driver simply has no such entity: fixed focus then.
        const char* lensEntity;
    };

    struct Frame {
        const uint8_t* data = nullptr;
        uint32_t bytesPerLine = 0;
        uint32_t sequence = 0;
        int64_t timestampNs = 0;    // CLOCK_MONOTONIC
        int index = -1;
        int64_t copyNs = 0;         // time the copy out of the V4L2 buffer took
    };

    CamssPipeline() = default;
    ~CamssPipeline() { close(); }

    // is there an entity whose name starts with prefix in the camss media graph?
    static bool entityPresent(const char* prefix);

    // links, pad formats, video node format and buffers; nothing is powered yet
    bool open(const Config& cfg);
    // queues the buffers and starts streaming (this is what powers the sensor)
    bool start();
    // stream off, buffers and nodes released, links disabled
    void close();

    bool isOpen() const { return mVideoFd.ok(); }
    bool isStreaming() const { return mStreaming; }

    // Waits for a frame and returns the newest one, older frames that queued up
    // meanwhile go straight back to the driver. The frame is a copy in ordinary
    // memory, valid until the next call; its V4L2 buffer is already requeued
    // (releaseFrame() is then a no-op).
    bool acquireNewestFrame(Frame* frame, int timeoutMs);
    void releaseFrame(const Frame& frame);

    // a V4L2 control of the sensor subdevice
    bool setSensorControl(uint32_t id, int32_t value);

    // The focus actuator (V4L2_CID_FOCUS_ABSOLUTE of the lens subdevice). It answers
    // only while the sensor streams, and it is without power - the lens back at its
    // rest position - after every close(): the position is written again after start().
    bool hasLens() const { return mLensFd.ok(); }
    bool setLensPosition(int32_t position);

private:
    struct Entity {
        std::string name;
        uint32_t id;
        std::string node;
    };

    struct Buffer {
        void* map;
        size_t length;
    };

    bool enumerateEntities();
    const Entity* findEntity(const char* name) const;
    bool setupLink(const char* src, int srcPad, const char* dst, int dstPad, bool on);
    bool setPadFormat(const char* entity, int pad) const;
    bool setupLinks(bool on);
    bool queueBuffer(int index);

    Config mCfg = {};
    char mCsiphy[16] = {};
    char mCsid[16] = {};
    std::vector<Entity> mEntities;
    std::vector<Buffer> mBuffers;
    std::vector<uint8_t> mFrameCopy;    // the frame handed out by acquireNewestFrame()
    base::unique_fd mMediaFd;
    base::unique_fd mSensorFd;
    base::unique_fd mLensFd;
    base::unique_fd mVideoFd;
    uint32_t mBytesPerLine = 0;
    bool mLinked = false;
    bool mStreaming = false;
};

}  // namespace hw
}  // namespace implementation
}  // namespace provider
}  // namespace camera
}  // namespace hardware
}  // namespace android
