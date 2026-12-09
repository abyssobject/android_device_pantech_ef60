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
#include <thread>

#include <android-base/unique_fd.h>

#include <aidl/android/hardware/gnss/IGnssCallback.h>

#include "IDataSink.h"

namespace aidl {
namespace android {
namespace hardware {
namespace gnss {
namespace implementation {

using ::android::base::unique_fd;

class GnssHwListener;

/*
 * EF60: the "hardware" is the modem's location engine, QMI LOC (service 16) over QRTR.
 * Constructing this object starts a tracking session with position, satellite, NMEA, engine
 * state and fix session state reporting, destroying it stops the session. The indications go
 * to GnssHwListener.
 */
class GnssHwConn {
public:
    GnssHwConn(IDataSink&);
    ~GnssHwConn();

    bool ok() const;

private:
    bool findService();
    int request(uint16_t msg, const uint8_t* tlv, size_t tlvLen);
    void drainAfterStop();

    unique_fd mQrtrFd;     // AF_QIPCRTR socket to the location service
    unique_fd mCallersFd;  // a channel to talk to the thread
    std::thread mThread;
    uint32_t mNode = 0;
    uint32_t mPort = 0;
    uint16_t mTransaction = 1;
    bool mStarted = false;
    // used by the thread while it runs, by the caller's thread before and after
    std::unique_ptr<GnssHwListener> mListener;
};

}  // namespace implementation
}  // namespace gnss
}  // namespace hardware
}  // namespace android
}  // namespace aidl
