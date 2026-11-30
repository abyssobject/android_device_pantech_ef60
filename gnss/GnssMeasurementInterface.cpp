/*
 * Copyright (C) 2020 The Android Open Source Project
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

#include <aidl/android/hardware/gnss/IGnss.h>

#include <debug.h>
#include "GnssMeasurementInterface.h"

namespace aidl {
namespace android {
namespace hardware {
namespace gnss {
namespace implementation {

GnssMeasurementInterface::~GnssMeasurementInterface() {
    closeImpl();
}

ndk::ScopedAStatus GnssMeasurementInterface::setCallback(
        const std::shared_ptr<IGnssMeasurementCallback>& callback,
        const bool /*enableFullTracking*/,
        const bool enableCorrVecOutputs) {
    return setCallbackImpl(callback, enableCorrVecOutputs, 1000);
}

ndk::ScopedAStatus GnssMeasurementInterface::close() {
    closeImpl();
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus GnssMeasurementInterface::setCallbackWithOptions(
        const std::shared_ptr<IGnssMeasurementCallback>& callback,
        const Options& options) {
    return setCallbackImpl(callback, options.enableCorrVecOutputs, options.intervalMs);
}

void GnssMeasurementInterface::closeImpl() {
    bool needJoin;

    {
        std::lock_guard<std::mutex> lock(mMtx);
        if (mThread.joinable()) {
            mRunning = false;
            mThreadNotification.notify_all();
            needJoin = true;
        } else {
            needJoin = false;
        }
    }

    if (needJoin) {
        mThread.join();
    }
}

ndk::ScopedAStatus GnssMeasurementInterface::setCallbackImpl(
        const std::shared_ptr<IGnssMeasurementCallback>& callback,
        const bool /*enableCorrVecOutputs*/,
        const int intervalMs) {
    if (!callback) {
        return ndk::ScopedAStatus::fromExceptionCode(FAILURE(IGnss::ERROR_INVALID_ARGUMENT));
    }

    if (intervalMs <= 0) {
        return ndk::ScopedAStatus::fromExceptionCode(FAILURE(IGnss::ERROR_INVALID_ARGUMENT));
    }

    // ef60: the modem's raw measurements are not read (QMI LOC position and NMEA only). The
    // emulator HAL this one started from reported a fixed table of seven made-up satellites
    // here every interval - an app asking for raw measurements would have seen satellites that
    // do not exist. Accept the callback and report nothing; CAPABILITY_MEASUREMENTS is not
    // announced either (Gnss.cpp).
    closeImpl();
    return ndk::ScopedAStatus::ok();
}

}  // namespace implementation
}  // namespace gnss
}  // namespace hardware
}  // namespace android
}  // namespace aidl
