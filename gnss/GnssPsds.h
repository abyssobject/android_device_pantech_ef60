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

#pragma once
#include <memory>
#include <vector>
#include <aidl/android/hardware/gnss/BnGnssPsds.h>
#include <aidl/android/hardware/gnss/IGnssCallback.h>

namespace aidl {
namespace android {
namespace hardware {
namespace gnss {
namespace implementation {

struct GnssPsds : public BnGnssPsds {
    ndk::ScopedAStatus setCallback(const std::shared_ptr<IGnssPsdsCallback>& callback) override;
    ndk::ScopedAStatus injectPsdsData(PsdsType psdsType,
                                      const std::vector<uint8_t>& psdsData) override;
};

/*
 * EF60: assistance the engine does not have. The modem's EFS is served read-only (rmtfs -r), so
 * predicted orbits and time are gone after every boot, and the framework only downloads the
 * XTRA file when the HAL asks for it (IGnssPsdsCallback::downloadRequestCb). Nothing asked: the
 * engine started cold every time (12-09: no injection in 55 minutes of GPS use, while a forced
 * one was accepted at once).
 *
 * gnssAssistRequest() asks the framework for the XTRA file and for the network time unless the
 * engine accepted one in the last 24 hours; it is called when the callbacks are registered and
 * at every start of a location session. The framework keeps a request it cannot serve yet (no
 * network) and serves it when the network is up.
 */
void gnssAssistSetGnssCallback(const std::shared_ptr<IGnssCallback>& callback);
void gnssAssistTimeInjected();
void gnssAssistRequest(const char* why);

}  // namespace implementation
}  // namespace gnss
}  // namespace hardware
}  // namespace android
}  // namespace aidl
