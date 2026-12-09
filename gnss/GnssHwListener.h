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
#include <stddef.h>
#include <stdint.h>

#include <vector>

#include "IDataSink.h"
#include "QmiLocDecode.h"

namespace aidl {
namespace android {
namespace hardware {
namespace gnss {
namespace implementation {

/*
 * EF60: turns the indications of the modem's location service (QMI LOC) into the callbacks of
 * the GNSS HAL. Nothing is synthesized: satellites, positions and states are the modem's.
 *
 * Not thread safe: GnssHwConn calls it from its own thread while that runs, and from the
 * caller's thread before the thread starts and after it is joined.
 */
class GnssHwListener {
public:
    explicit GnssHwListener(IDataSink& sink);
    ~GnssHwListener();

    /* One indication: the message id and its TLVs. */
    void onIndication(uint16_t message, const uint8_t* tlv, size_t len);

    /* The HAL is stopping the session: the next "fix session finished" ends it. */
    void onStopRequested();
    /* After onStopRequested: nothing more to wait for from the modem. */
    bool settled() const;

private:
    enum Kind { KIND_POSITION, KIND_SV, KIND_NMEA, KIND_ENGINE, KIND_SESSION, KIND_COUNT };

    void onPositionReport(const uint8_t* tlv, size_t len);
    void onSvReport(const uint8_t* tlv, size_t len);
    void onNmea(const uint8_t* tlv, size_t len);
    void onEngineState(const uint8_t* tlv, size_t len);
    void onFixSessionState(const uint8_t* tlv, size_t len);

    void rejected(Kind kind, qmiloc::Result why, size_t len);
    void summary(int64_t nowMs, bool force);

    IDataSink& mSink;
    const int64_t mStartMs;

    // states, as reported to the sink
    int mEngine = -1;            // -1 unknown, 0 off, 1 on
    bool mSessionBegun = false;  // SESSION_BEGIN sent, SESSION_END not yet
    bool mStopping = false;

    // the satellites used in the most recent position report (numbering of gnssSvId)
    std::vector<uint16_t> mSvUsed;
    int64_t mSvUsedMs = 0;

    // logging: one line per kind of rejected message, first events, a summary per minute
    uint32_t mRejectLogged = 0;  // one bit per Kind and Result
    bool mFirstSvLogged = false;
    bool mFirstPositionLogged = false;
    bool mFirstFixLogged = false;
    bool mBadSvLogged = false;
    int64_t mSummaryMs;

    // since the last summary
    unsigned mSvReports = 0;
    unsigned mPositionReports = 0;
    unsigned mPositionsDelivered = 0;
    unsigned mFinalFixes = 0;
    unsigned mNmea = 0;
    unsigned mSessionToggles = 0;
    unsigned mRejected = 0;
    // of the last satellite report
    unsigned mLastListed = 0;
    unsigned mLastTracked = 0;
    unsigned mLastUsed = 0;
    float mLastMaxCn0 = 0;
    // What the modem says per satellite, before this HAL's rules (log only): process status
    // counts of the last report, and over the summary period the highest SNR of any satellite
    // whatever its status, and the valid bits seen.
    unsigned mRawIdle = 0, mRawSearch = 0, mRawTrack = 0, mRawNoStatus = 0, mRawSnrValid = 0;
    float mRawSnrMax = 0;
    uint32_t mRawValidOr = 0;

    void noteEngineSeed(const qmiloc::PositionReport& p);
    bool mSeedLogged = false;
};

// Diagnostics: the engine's seed position of the most recent intermediate report (false before
// the first one). For a distance in the log only.
bool gnssEngineSeed(double* lat, double* lon, float* uncM);

}  // namespace implementation
}  // namespace gnss
}  // namespace hardware
}  // namespace android
}  // namespace aidl
