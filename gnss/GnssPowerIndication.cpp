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

#include <utils/SystemClock.h>
#include <aidl/android/hardware/gnss/IGnss.h>

#include "GnssPowerIndication.h"
#include "debug.h"

namespace aidl {
namespace android {
namespace hardware {
namespace gnss {
namespace implementation {

GnssPowerIndication::GnssPowerIndication(std::function<double()> getRunningTime)
        : mGetRunningTime(std::move(getRunningTime)) {}

ndk::ScopedAStatus GnssPowerIndication::setCallback(
        const std::shared_ptr<IGnssPowerIndicationCallback>& callback) {
    mCb = callback;

    // ef60: the engine's energy use is not measured; the emulator's invented numbers are gone.
    callback->setCapabilitiesCb(0);

    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus GnssPowerIndication::requestGnssPowerStats() {
    if (mCb) {
        return doRequestGnssPowerStats(*mCb);
    } else {
        return ndk::ScopedAStatus::fromExceptionCode(FAILURE(IGnss::ERROR_INVALID_ARGUMENT));
    }
}

ndk::ScopedAStatus GnssPowerIndication::doRequestGnssPowerStats(
        IGnssPowerIndicationCallback& cb) {
    GnssPowerStats gnssPowerStats;

    // no measurement: zeroes with a valid timestamp (capabilities = 0)
    gnssPowerStats.elapsedRealtime = {
            .flags = ElapsedRealtime::HAS_TIMESTAMP_NS,
            .timestampNs = ::android::elapsedRealtimeNano(),
    };

    cb.gnssPowerStatsCb(gnssPowerStats);

    return ndk::ScopedAStatus::ok();
}

}  // namespace implementation
}  // namespace gnss
}  // namespace hardware
}  // namespace android
}  // namespace aidl
