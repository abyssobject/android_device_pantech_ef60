/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "camera.provider.ef60"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <algorithm>
#include <mutex>

#include <cutils/properties.h>
#include <log/log.h>

#include <aidl/android/hardware/camera/common/TorchModeStatus.h>

#include "Torch.h"

namespace android {
namespace hardware {
namespace camera {
namespace provider {
namespace implementation {
namespace torch {
namespace {

using aidl::android::hardware::camera::common::TorchModeStatus;
using aidl::android::hardware::camera::provider::ICameraProviderCallback;

constexpr char kBrightness[] = "/sys/class/leds/white:torch/brightness";

std::mutex gMutex;
int gLevel = 0;
std::shared_ptr<ICameraProviderCallback> gCallback;

}  // namespace

bool present() {
    return access(kBrightness, W_OK) == 0;
}

bool set(const int level) {
    std::lock_guard<std::mutex> guard(gMutex);

    // (debug.ef60.camera.light.max: a lower ceiling for tests, never set by the ROM)
    const int limit = std::clamp<int>(
        property_get_int32("debug.ef60.camera.light.max", kMaxLevel), 1, kMaxLevel);
    const int value = (level > 0) ? std::clamp(level, 1, limit) : 0;
    if (value == gLevel) {
        return true;
    }

    const int fd = open(kBrightness, O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        ALOGE("torch: %s: %s", kBrightness, strerror(errno));
        return false;
    }
    char buf[8];
    const int len = snprintf(buf, sizeof(buf), "%d\n", value);
    const bool ok = (write(fd, buf, len) == len);
    if (!ok) {
        ALOGE("torch: writing %d: %s", value, strerror(errno));
    }
    close(fd);
    if (ok) {
        ALOGI("torch: level %d -> %d", gLevel, value);
        gLevel = value;
    }
    return ok;
}

int level() {
    std::lock_guard<std::mutex> guard(gMutex);
    return gLevel;
}

void setProviderCallback(std::shared_ptr<ICameraProviderCallback> cb) {
    std::lock_guard<std::mutex> guard(gMutex);
    gCallback = std::move(cb);
}

void notify(const std::string& cameraName, const Status status) {
    std::shared_ptr<ICameraProviderCallback> cb;
    {
        std::lock_guard<std::mutex> guard(gMutex);
        cb = gCallback;
    }
    if (!cb) {
        return;
    }
    const TorchModeStatus s =
        (status == Status::kOn) ? TorchModeStatus::AVAILABLE_ON :
        (status == Status::kOff) ? TorchModeStatus::AVAILABLE_OFF :
                                   TorchModeStatus::NOT_AVAILABLE;
    cb->torchModeStatusChange(cameraName, s);
}

}  // namespace torch
}  // namespace implementation
}  // namespace provider
}  // namespace camera
}  // namespace hardware
}  // namespace android
