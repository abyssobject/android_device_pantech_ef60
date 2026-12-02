/*
 * Copyright (C) 2023 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#pragma once

#include <android-base/unique_fd.h>
#include <cutils/native_handle.h>

#include <aidl/android/hardware/camera/device/StreamBuffer.h>
#include <aidl/android/hardware/common/NativeHandle.h>

namespace android {
namespace hardware {
namespace camera {
namespace provider {
namespace implementation {

using aidl::android::hardware::common::NativeHandle;
using aidl::android::hardware::camera::device::StreamBuffer;

struct CachedStreamBuffer {
    CachedStreamBuffer(const StreamBuffer& sb);
    CachedStreamBuffer(CachedStreamBuffer&&) noexcept;
    ~CachedStreamBuffer();

    int32_t getStreamId() const { return mStreamId; }
    int64_t getBufferId() const { return mBufferId; }
    const native_handle_t* getBuffer() const { return mBuffer; }

    // Keeps the buffer mapped until it leaves the cache. To be called while the buffer
    // is locked: one more lock, given back in the destructor. minigbm unmaps a buffer
    // with its last unlock, and a new mapping takes a page fault for every page that
    // is written (msm_gem_fault(): 900 for a 1280x720 RGBA buffer); in a recording
    // that was a third of the conversion threads' time (p56-recperf-report).
    void keepMapped(uint32_t width, uint32_t height);

    void importAcquireFence(const NativeHandle& fence);
    bool waitAcquireFence(unsigned timeoutMs);

    // this methods are used by cameras to save on lookups by `getStreamId()`
    void setStreamInfo(const void* ptr) { mStreamInfoPtr = ptr; }
    template <class T> const T* getStreamInfo() const {
        return static_cast<const T*>(mStreamInfoPtr);
    }

    StreamBuffer finish(bool success);

private:
    const native_handle_t* mBuffer;  // owned by this class
    const void* mStreamInfoPtr = nullptr;
    int64_t mBufferId;
    base::unique_fd mAcquireFence;
    int32_t mStreamId;
    bool mProcessed = false;
    bool mMapped = false;

    CachedStreamBuffer(const CachedStreamBuffer&) = delete;
    CachedStreamBuffer& operator=(const CachedStreamBuffer&) = delete;
    CachedStreamBuffer& operator=(CachedStreamBuffer&&) = delete;
};

}  // namespace implementation
}  // namespace provider
}  // namespace camera
}  // namespace hardware
}  // namespace android
