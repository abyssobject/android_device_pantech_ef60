/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <memory>
#include <string>

#include <aidl/android/hardware/camera/provider/ICameraProviderCallback.h>

namespace android {
namespace hardware {
namespace camera {
namespace provider {
namespace implementation {

// The camera light next to the rear camera: the two flash LED outputs of the PM8941 in
// torch mode (kernel LED "white:torch", drivers/leds/leds-pm8941-flash.c). One level is
// 12.5 mA per output; 16 is the vendor's torch current (200 mA per output). There is no
// flash (pulse) mode in the kernel driver: a "flash" for a still picture is this light,
// switched on for the precapture metering and the picture.
namespace torch {

constexpr int kMaxLevel = 16;
constexpr int kDefaultLevel = 16;

bool present();             // the LED exists and this process may write it
// 0 = off. Levels are clamped to 1..min(kMaxLevel, debug.ef60.camera.light.max).
bool set(int level);
int level();                // what was written last

// torch mode status to the camera service (ICameraProviderCallback)
void setProviderCallback(
    std::shared_ptr<aidl::android::hardware::camera::provider::ICameraProviderCallback> cb);
enum class Status { kNotAvailable, kOff, kOn };
void notify(const std::string& cameraName, Status status);

}  // namespace torch
}  // namespace implementation
}  // namespace provider
}  // namespace camera
}  // namespace hardware
}  // namespace android
