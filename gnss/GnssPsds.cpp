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
#include <log/log.h>

#include <chrono>
#include <mutex>
#include <optional>

#include "GnssPsds.h"
#include "QmiLocInject.h"

namespace aidl {
namespace android {
namespace hardware {
namespace gnss {
namespace implementation {
namespace {

using Clock = std::chrono::steady_clock;

constexpr auto kAssistFresh = std::chrono::hours(24);
// a request the framework is still working on (download, or waiting for the network)
constexpr auto kAskAgain = std::chrono::minutes(2);

std::mutex gMtx;
std::shared_ptr<IGnssPsdsCallback> gPsdsCallback;
std::shared_ptr<IGnssCallback> gGnssCallback;
std::optional<Clock::time_point> gXtraAccepted, gTimeAccepted, gXtraAsked, gTimeAsked;

bool within(const std::optional<Clock::time_point>& t, Clock::duration d) {
    return t && (Clock::now() - *t) < d;
}

}  // namespace

void gnssAssistSetGnssCallback(const std::shared_ptr<IGnssCallback>& callback) {
    std::lock_guard<std::mutex> lock(gMtx);
    gGnssCallback = callback;
}

void gnssAssistTimeInjected() {
    std::lock_guard<std::mutex> lock(gMtx);
    gTimeAccepted = Clock::now();
}

void gnssAssistRequest(const char* why) {
    std::shared_ptr<IGnssPsdsCallback> psds;
    std::shared_ptr<IGnssCallback> gnss;
    {
        std::lock_guard<std::mutex> lock(gMtx);
        if (gPsdsCallback && !within(gXtraAccepted, kAssistFresh) &&
            !within(gXtraAsked, kAskAgain)) {
            psds = gPsdsCallback;
            gXtraAsked = Clock::now();
        }
        if (gGnssCallback && !within(gTimeAccepted, kAssistFresh) &&
            !within(gTimeAsked, kAskAgain)) {
            gnss = gGnssCallback;
            gTimeAsked = Clock::now();
        }
    }
    // outside the lock: the framework may call back in (injectPsdsData, injectTime)
    if (psds) {
        const auto st = psds->downloadRequestCb(PsdsType::LONG_TERM);
        ALOGI("assistance (%s): XTRA download requested%s", why, st.isOk() ? "" : " - FAILED");
    }
    if (gnss) {
        const auto st = gnss->gnssRequestTimeCb();
        ALOGI("assistance (%s): network time requested%s", why, st.isOk() ? "" : " - FAILED");
    }
}

ndk::ScopedAStatus GnssPsds::setCallback(const std::shared_ptr<IGnssPsdsCallback>& callback) {
    {
        std::lock_guard<std::mutex> lock(gMtx);
        gPsdsCallback = callback;
    }
    if (callback) gnssAssistRequest("psds callback");
    return ndk::ScopedAStatus::ok();
}

// EF60: the long-term PSDS file is Qualcomm XTRA (config_gnssParameters), handed to the modem's
// location engine. The emulator HAL this comes from accepted and dropped the data.
ndk::ScopedAStatus GnssPsds::injectPsdsData(PsdsType psdsType,
                                            const std::vector<uint8_t>& psdsData) {
    if (psdsData.empty() || psdsType != PsdsType::LONG_TERM) {
        return ndk::ScopedAStatus::fromServiceSpecificError(IGnss::ERROR_INVALID_ARGUMENT);
    }
    if (!qmiLocInjectXtra(psdsData)) {
        return ndk::ScopedAStatus::fromServiceSpecificError(IGnss::ERROR_GENERIC);
    }
    std::lock_guard<std::mutex> lock(gMtx);
    gXtraAccepted = Clock::now();
    return ndk::ScopedAStatus::ok();
}

}  // namespace implementation
}  // namespace gnss
}  // namespace hardware
}  // namespace android
}  // namespace aidl
