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

#include <log/log.h>
#include <debug.h>

#include "Agnss.h"
#include "AgnssRil.h"
#include "GnssAntennaInfo.h"
#include "GnssBatching.h"
#include "GnssDebug.h"
#include "GnssGeofence.h"
#include "GnssMeasurementInterface.h"
#include "GnssNavigationMessageInterface.h"
#include "GnssPowerIndication.h"
#include "GnssPsds.h"
#include "GnssVisibilityControl.h"
#include "Gnss.h"
#include "MeasurementCorrectionsInterface.h"
#include "QmiLocInject.h"

#include <math.h>
#include <time.h>

#include "GnssHwListener.h"

namespace aidl {
namespace android {
namespace hardware {
namespace gnss {
namespace implementation {
namespace {
// (the HAL is derived from the emulator's NMEA HAL; the position source is the modem's QMI
// location service)
constexpr char kGnssDeviceName[] = "Pantech IM-A900 (MSM8974 gpsOne, QMI LOC)";
}  // namespace

Gnss::Gnss()
        : mGnssBatching(ndk::SharedRefBase::make<GnssBatching>())
        , mGnssConfiguration(ndk::SharedRefBase::make<GnssConfiguration>()) {
}

Gnss::~Gnss() {
}

ndk::ScopedAStatus Gnss::setCallback(const std::shared_ptr<IGnssCallback>& callback) {
    if (callback == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCode(FAILURE(IGnss::ERROR_INVALID_ARGUMENT));
    }

    // No CAPABILITY_MEASUREMENTS: raw measurements are not read from the modem (the emulator
    // HAL this one started from served a fixed table of seven made-up satellites).
    callback->gnssSetCapabilitiesCb(IGnssCallback::CAPABILITY_SCHEDULING);

    callback->gnssSetSystemInfoCb({.yearOfHw = 2014, .name = kGnssDeviceName});

    {
        std::lock_guard<std::mutex> lock(mMtx);
        mCallback = callback;
    }
    // EF60: the engine has no time and no predicted orbits after a boot, see GnssPsds.h
    gnssAssistSetGnssCallback(callback);
    gnssAssistRequest("gnss callback");

    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::close() {
    mGnssHwConn.reset();
    gnssAssistSetGnssCallback(nullptr);

    std::lock_guard<std::mutex> lock(mMtx);
    mCallback.reset();

    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::getExtensionPsds(std::shared_ptr<IGnssPsds>* iGnssPsds) {
    *iGnssPsds = ndk::SharedRefBase::make<GnssPsds>();
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::getExtensionGnssConfiguration(
        std::shared_ptr<IGnssConfiguration>* iGnssConfiguration) {
    *iGnssConfiguration = mGnssConfiguration;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::getExtensionGnssMeasurement(
        std::shared_ptr<IGnssMeasurementInterface>* iGnssMeasurement) {
    *iGnssMeasurement = ndk::SharedRefBase::make<GnssMeasurementInterface>();
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::getExtensionGnssPowerIndication(
        std::shared_ptr<IGnssPowerIndication>* iGnssPowerIndication) {
    *iGnssPowerIndication = ndk::SharedRefBase::make<GnssPowerIndication>(
        std::bind(&Gnss::getRunningTime, this));
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::getExtensionGnssBatching(
        std::shared_ptr<IGnssBatching>* iGnssBatching) {
    *iGnssBatching = mGnssBatching;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::getExtensionGnssGeofence(
        std::shared_ptr<IGnssGeofence>* iGnssGeofence) {
    *iGnssGeofence = ndk::SharedRefBase::make<GnssGeofence>();
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::getExtensionGnssNavigationMessage(
        std::shared_ptr<IGnssNavigationMessageInterface>* iGnssNavigationMessage) {
    *iGnssNavigationMessage = ndk::SharedRefBase::make<GnssNavigationMessageInterface>();
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::getExtensionAGnss(std::shared_ptr<IAGnss>* iAGnss) {
    *iAGnss = ndk::SharedRefBase::make<AGnss>();
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::getExtensionAGnssRil(std::shared_ptr<IAGnssRil>* iAGnssRil) {
    *iAGnssRil = ndk::SharedRefBase::make<AGnssRil>();
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::getExtensionGnssDebug(std::shared_ptr<IGnssDebug>* iGnssDebug) {
    *iGnssDebug = ndk::SharedRefBase::make<GnssDebug>();
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::getExtensionGnssVisibilityControl(
        std::shared_ptr<IGnssVisibilityControl>* iGnssVisibilityControl) {
    *iGnssVisibilityControl = ndk::SharedRefBase::make<GnssVisibilityControl>();
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::start() {
    {
        std::lock_guard<std::mutex> lock(mMtx);
        if (!mCallback) {
            return ndk::ScopedAStatus::fromExceptionCode(FAILURE(IGnss::ERROR_INVALID_ARGUMENT));
        }
    }

    if (!mGnssHwConn) {
        std::optional<Clock::time_point> previousStartT;
        {
            // before the connection exists: the modem's "session started" can arrive while
            // the connection is still being set up (onGnssStatusCb)
            std::lock_guard<std::mutex> lock(mMtx);
            mSessionState = SessionState::STARTING;
            previousStartT = mStartT;
            mStartT = std::chrono::steady_clock::now();
        }
        auto conn = std::make_unique<GnssHwConn>(*this);
        if (!conn->ok()) {
            conn.reset();  // reports the end of what it reported as begun
            std::lock_guard<std::mutex> lock(mMtx);
            mSessionState = SessionState::OFF;
            mStartT = previousStartT;
            return ndk::ScopedAStatus::fromExceptionCode(FAILURE(IGnss::ERROR_GENERIC));
        }
        mGnssHwConn = std::move(conn);
    }
    // nothing to do when the engine accepted both in the last 24 hours
    gnssAssistRequest("session start");

    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::stop() {
    if (!mGnssHwConn) {
        return ndk::ScopedAStatus::fromExceptionCode(FAILURE(IGnss::ERROR_INVALID_ARGUMENT));
    }

    {
        std::lock_guard<std::mutex> lock(mMtx);
        if (!mCallback) {
            return ndk::ScopedAStatus::fromExceptionCode(FAILURE(IGnss::ERROR_INVALID_ARGUMENT));
        }
    }

    // SESSION_END (and ENGINE_OFF) come from the modem's states while the connection stops,
    // see GnssHwListener
    mGnssHwConn.reset();

    {
        std::lock_guard<std::mutex> lock(mMtx);
        mSessionState = SessionState::STOPPED;
    }

    return ndk::ScopedAStatus::ok();
}

// EF60: network time for the modem's location engine (XTRA orbits are useless to an engine that
// does not know the time; without a SIM it gets none from the network).
ndk::ScopedAStatus Gnss::injectTime(int64_t timeMs,
                                    int64_t timeReferenceMs,
                                    int uncertaintyMs) {
    if (timeMs <= 0 || uncertaintyMs < 0) {
        return ndk::ScopedAStatus::fromExceptionCode(FAILURE(IGnss::ERROR_INVALID_ARGUMENT));
    }
    // timeMs was valid at elapsedRealtime() == timeReferenceMs
    struct timespec ts;
    clock_gettime(CLOCK_BOOTTIME, &ts);
    const int64_t elapsedMs = ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
    const int64_t nowUtcMs = timeMs + (elapsedMs - timeReferenceMs);
    if (!qmiLocInjectUtcTime(nowUtcMs, uncertaintyMs)) {
        return ndk::ScopedAStatus::fromServiceSpecificError(IGnss::ERROR_GENERIC);
    }
    gnssAssistTimeInjected();
    return ndk::ScopedAStatus::ok();
}

namespace {
// Diagnostics (log only, no coordinate): how far the framework's location is from the position
// the engine searches from. The location itself is NOT handed to the engine here.
void logSeedDistance(const char* what, const GnssLocation& location) {
    double lat = 0, lon = 0;
    float unc = -1;
    if (!gnssEngineSeed(&lat, &lon, &unc)) {
        ALOGI("%s: accuracy %.0f m; the engine has reported no seed position yet", what,
              location.horizontalAccuracyMeters);
        return;
    }
    const double kRad = M_PI / 180.0;
    const double dLat = (location.latitudeDegrees - lat) * kRad;
    const double dLon = (location.longitudeDegrees - lon) * kRad;
    const double a = sin(dLat / 2) * sin(dLat / 2) + cos(lat * kRad) *
                     cos(location.latitudeDegrees * kRad) * sin(dLon / 2) * sin(dLon / 2);
    const double km = 2 * 6371.0 * atan2(sqrt(a), sqrt(1 - a));
    ALOGI("%s: accuracy %.0f m; the engine's seed position is %.1f km away (seed uncertainty "
          "%.0f m)", what, location.horizontalAccuracyMeters, km, unc);
}
}  // namespace

ndk::ScopedAStatus Gnss::injectLocation(const GnssLocation& location) {
    logSeedDistance("injectLocation (not passed to the engine)", location);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::injectBestLocation(const GnssLocation& location) {
    logSeedDistance("injectBestLocation (not passed to the engine)", location);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::deleteAidingData(const GnssAidingData /*aidingDataFlags*/) {
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::setPositionMode(const PositionModeOptions& options) {
    if (options.minIntervalMs < 0) {
        return ndk::ScopedAStatus::fromExceptionCode(FAILURE(IGnss::ERROR_INVALID_ARGUMENT));
    }

    std::lock_guard<std::mutex> lock(mMtx);

    mRecurrence = options.recurrence ==
        (IGnss::GnssPositionRecurrence::RECURRENCE_PERIODIC) ? -1 : 1;
    mMinInterval = std::chrono::milliseconds(options.minIntervalMs);
    mFirstFix = Clock::now();
    mLastFix = mFirstFix - mMinInterval;
    mLowPowerMode = options.lowPowerMode;

    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::getExtensionGnssAntennaInfo(
        std::shared_ptr<IGnssAntennaInfo>* iGnssAntennaInfo) {
    *iGnssAntennaInfo = ndk::SharedRefBase::make<GnssAntennaInfo>();
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::getExtensionMeasurementCorrections(
        std::shared_ptr<IMeasurementCorrectionsInterface>* iMeasurementCorrections) {
    *iMeasurementCorrections = ndk::SharedRefBase::make<MeasurementCorrectionsInterface>();
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::startSvStatus() {
    std::lock_guard<std::mutex> lock(mMtx);
    mSendSvStatus = true;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::stopSvStatus() {
    std::lock_guard<std::mutex> lock(mMtx);
    mSendSvStatus = false;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::startNmea() {
    std::lock_guard<std::mutex> lock(mMtx);
    mSendNmea = true;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Gnss::stopNmea() {
    std::lock_guard<std::mutex> lock(mMtx);
    mSendNmea = false;
    return ndk::ScopedAStatus::ok();
}

// EF60: the states are the modem's (engine state and fix session state indications), the HAL
// sends none of its own.
void Gnss::onGnssStatusCb(const IGnssCallback::GnssStatusValue status) {
    std::lock_guard<std::mutex> lock(mMtx);
    switch (status) {
    case IGnssCallback::GnssStatusValue::SESSION_BEGIN:
        if (mSessionState != SessionState::STARTING) {
            return;
        }
        mSessionState = SessionState::STARTED;
        break;

    case IGnssCallback::GnssStatusValue::SESSION_END:
        if (mSessionState != SessionState::STARTED) {
            return;
        }
        mSessionState = SessionState::STOPPED;
        break;

    default:
        break;
    }
    if (mCallback) {
        mCallback->gnssStatusCb(status);
    }
}

void Gnss::onGnssSvStatusCb(std::vector<IGnssCallback::GnssSvInfo> svInfo) {
    std::lock_guard<std::mutex> lock(mMtx);
    if (!mCallback || !mSendSvStatus) {
        return;
    }

    if (mSessionState != SessionState::STARTING && mSessionState != SessionState::STARTED) {
        return;
    }

    mCallback->gnssSvStatusCb(std::move(svInfo));
}

void Gnss::onGnssNmeaCb(const int64_t timestampMs, std::string nmea) {
    std::lock_guard<std::mutex> lock(mMtx);
    if (!mCallback || !mSendNmea) {
        return;
    }

    if (!isWarmedUpLocked(Clock::now())) {
        return;
    }

    if (mSessionState != SessionState::STARTING && mSessionState != SessionState::STARTED) {
        return;
    }

    mCallback->gnssNmeaCb(timestampMs, std::move(nmea));
}

void Gnss::onGnssLocationCb(GnssLocation location) {
    std::lock_guard<std::mutex> lock(mMtx);
    if (!mCallback) {
        return;
    }

    const auto now = Clock::now();
    // The modem reports once per interval with some jitter: a report that comes a little
    // early is the next fix, not a duplicate (it used to drop every other one).
    if (!isWarmedUpLocked(now) || (now < mFirstFix) ||
        (now + mMinInterval / 4 < (mLastFix + mMinInterval))) {
        return;
    }

    if (mSessionState != SessionState::STARTING && mSessionState != SessionState::STARTED) {
        return;
    }

    if (mRecurrence == 0) {
        return;
    } else if (mRecurrence > 0) {
        --mRecurrence;
    }

    mLastFix = now;
    mCallback->gnssLocationCb(location);
    mGnssBatching->onGnssLocationCb(std::move(location));
}

double Gnss::getRunningTime() const {
    std::lock_guard<std::mutex> lock(mMtx);
    return getRunningTimeLocked(Clock::now());
}

double Gnss::getRunningTimeLocked(const Clock::time_point now) const {
    if (mStartT.has_value()) {
        return std::chrono::duration<double>(now - mStartT.value()).count();
    } else {
        return 0.0;
    }
}

bool Gnss::isWarmedUpLocked(const Clock::time_point now) const {
    return getRunningTimeLocked(now) >= 3.5;   // CTS requires warming up time
}

}  // namespace implementation
}  // namespace gnss
}  // namespace hardware
}  // namespace android
}  // namespace aidl
