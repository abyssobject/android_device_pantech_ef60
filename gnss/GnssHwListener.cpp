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

// EF60: QMI LOC indications -> GNSS HAL callbacks (see GnssHwListener.h). The emulator's NMEA
// parser that was here made the satellite list up from the satellite count of $GPGGA.
// Coordinates are never logged.

#include <algorithm>
#include <chrono>
#include <cmath>
#include <mutex>
#include <time.h>

#include <log/log.h>
#include <utils/SystemClock.h>

#include <aidl/android/hardware/gnss/ElapsedRealtime.h>
#include <aidl/android/hardware/gnss/GnssConstellationType.h>

#include "GnssHwListener.h"

namespace aidl {
namespace android {
namespace hardware {
namespace gnss {
namespace implementation {

namespace {

constexpr int64_t kSummaryPeriodMs = 60000;
// the "used in fix" list of a position report older than this says nothing about now
constexpr int64_t kSvUsedMaxAgeMs = 5000;
// L1 C/A; GLONASS L1 depends on the frequency channel, which the satellite report lacks
constexpr int64_t kL1Hz = 1575420000;

int64_t steadyMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

ElapsedRealtime makeElapsedRealtime(const int64_t timestampNs) {
    return {
        .flags = ElapsedRealtime::HAS_TIMESTAMP_NS |
                 ElapsedRealtime::HAS_TIME_UNCERTAINTY_NS,
        .timestampNs = timestampNs,
        .timeUncertaintyNs = 1000000.0
    };
}

bool toAidlConstellation(const qmiloc::Constellation c, GnssConstellationType* out) {
    switch (c) {
        case qmiloc::Constellation::GPS: *out = GnssConstellationType::GPS; return true;
        case qmiloc::Constellation::SBAS: *out = GnssConstellationType::SBAS; return true;
        case qmiloc::Constellation::GLONASS: *out = GnssConstellationType::GLONASS; return true;
        case qmiloc::Constellation::QZSS: *out = GnssConstellationType::QZSS; return true;
        case qmiloc::Constellation::BEIDOU: *out = GnssConstellationType::BEIDOU; return true;
        case qmiloc::Constellation::GALILEO: *out = GnssConstellationType::GALILEO; return true;
        default: return false;
    }
}

const char* kindName(const int kind) {
    static const char* const names[] = {"position report", "satellite report", "NMEA",
                                        "engine state", "fix session state"};
    return names[kind];
}

}  // namespace

GnssHwListener::GnssHwListener(IDataSink& sink)
        : mSink(sink), mStartMs(steadyMs()), mSummaryMs(mStartMs) {}

GnssHwListener::~GnssHwListener() {
    summary(steadyMs(), true);
    if (mSessionBegun) {
        // the stop request went out (or the client is gone): the session is over for the modem
        // as well, it only did not say so in time
        ALOGI("session end (stopped by the HAL, not reported by the modem)");
        mSessionBegun = false;
        mSink.onGnssStatusCb(IGnssCallback::GnssStatusValue::SESSION_END);
    }
    if (mEngine == 1) ALOGI("the modem did not report the engine off after the stop");
}

void GnssHwListener::onStopRequested() {
    mStopping = true;
}

bool GnssHwListener::settled() const {
    return !mSessionBegun && mEngine != 1;
}

void GnssHwListener::onIndication(const uint16_t message, const uint8_t* tlv, const size_t len) {
    switch (message) {
        case qmiloc::kMsgEventPositionReport: onPositionReport(tlv, len); break;
        case qmiloc::kMsgEventGnssSvInfo: onSvReport(tlv, len); break;
        case qmiloc::kMsgEventNmea: onNmea(tlv, len); break;
        case qmiloc::kMsgEventEngineState: onEngineState(tlv, len); break;
        case qmiloc::kMsgEventFixSessionState: onFixSessionState(tlv, len); break;
        default: return;  // not asked for
    }
    summary(steadyMs(), false);
}

void GnssHwListener::rejected(const Kind kind, const qmiloc::Result why, const size_t len) {
    ++mRejected;
    const uint32_t bit = 1u << (kind * 6 + static_cast<int>(why));
    if (mRejectLogged & bit) return;
    mRejectLogged |= bit;
    ALOGW("dropping %s (%zu bytes of TLVs): %s; logged once", kindName(kind), len,
          qmiloc::resultName(why));
}

// Diagnostics: what the engine searches from. Its seed position (intermediate report) is kept
// for a comparison with the framework's location (Gnss::injectLocation logs the distance, never
// a coordinate), and the engine's UTC is compared with the system clock once per session.
namespace {
std::mutex gSeedMtx;
bool gSeedValid = false;
double gSeedLat = 0, gSeedLon = 0;
float gSeedUncM = -1;
}  // namespace

bool gnssEngineSeed(double* lat, double* lon, float* uncM) {
    std::lock_guard<std::mutex> lock(gSeedMtx);
    if (!gSeedValid) return false;
    *lat = gSeedLat;
    *lon = gSeedLon;
    *uncM = gSeedUncM;
    return true;
}

void GnssHwListener::noteEngineSeed(const qmiloc::PositionReport& p) {
    const bool hasPos = (p.fields & (qmiloc::POS_LATITUDE | qmiloc::POS_LONGITUDE)) ==
                        (qmiloc::POS_LATITUDE | qmiloc::POS_LONGITUDE);
    if (hasPos) {
        std::lock_guard<std::mutex> lock(gSeedMtx);
        gSeedValid = true;
        gSeedLat = p.latitude;
        gSeedLon = p.longitude;
        gSeedUncM = (p.fields & qmiloc::POS_HOR_UNC_CIRCULAR) ? p.horUncCircular : -1;
    }
    if (mSeedLogged) return;
    if (!hasPos && !(p.fields & qmiloc::POS_TIMESTAMP_UTC)) return;
    mSeedLogged = true;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    const int64_t sysMs = ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
    ALOGI("engine seed (intermediate report, fields 0x%x): position %s, circular uncertainty "
          "%.0f m, technology 0x%x; engine UTC %s, engine minus system clock %.1f s",
          p.fields, hasPos ? "present" : "absent",
          (p.fields & qmiloc::POS_HOR_UNC_CIRCULAR) ? p.horUncCircular : -1.0,
          (p.fields & qmiloc::POS_TECHNOLOGY_MASK) ? p.technologyMask : 0,
          (p.fields & qmiloc::POS_TIMESTAMP_UTC) ? "present" : "absent",
          (p.fields & qmiloc::POS_TIMESTAMP_UTC)
                  ? (static_cast<int64_t>(p.timestampUtcMs) - sysMs) / 1000.0
                  : 0.0);
}

void GnssHwListener::onPositionReport(const uint8_t* tlv, const size_t len) {
    qmiloc::PositionReport p;
    const qmiloc::Result r = qmiloc::decodePositionReport(tlv, len, &p);
    if (r != qmiloc::Result::OK) return rejected(KIND_POSITION, r, len);
    ++mPositionReports;

    const bool final = p.sessionStatus == qmiloc::kSessionStatusSuccess;
    if (!final && p.sessionStatus != qmiloc::kSessionStatusInProgress) {
        mSvUsed.clear();  // a failed fix (timeout, ...) used nothing
        return;
    }

    // "used in fix" of the satellite reports comes from here
    if (p.fields & qmiloc::POS_SV_USED_LIST) {
        mSvUsed = p.svUsed;
    } else {
        mSvUsed.clear();
    }
    mSvUsedMs = steadyMs();

    // Only the fix of a finished session is a location. An intermediate report is the
    // engine's seed (measured indoors: latitude and longitude with an elliptical uncertainty
    // and no satellite, one second after the start); the stock HAL does not hand those to
    // the framework either (gps.conf INTERMEDIATE_POS=0).
    if (!final) {
        noteEngineSeed(p);
        return;
    }

    if ((p.fields & (qmiloc::POS_LATITUDE | qmiloc::POS_LONGITUDE)) !=
        (qmiloc::POS_LATITUDE | qmiloc::POS_LONGITUDE)) {
        return;  // no position yet
    }
    if (!(p.fields & qmiloc::POS_TIMESTAMP_UTC)) return;
    if (!(std::fabs(p.latitude) <= 90.0) || !(std::fabs(p.longitude) <= 180.0)) {
        return rejected(KIND_POSITION, qmiloc::Result::BAD_VALUE, len);
    }

    GnssLocation loc;
    loc.elapsedRealtime = makeElapsedRealtime(::android::elapsedRealtimeNano());
    loc.timestampMillis = static_cast<int64_t>(p.timestampUtcMs);
    loc.latitudeDegrees = p.latitude;
    loc.longitudeDegrees = p.longitude;
    loc.gnssLocationFlags = GnssLocation::HAS_LAT_LONG;

    // only what the modem sent, and as it sent it
    if ((p.fields & qmiloc::POS_ALTITUDE_ELLIPSOID) && std::isfinite(p.altitudeWrtEllipsoid)) {
        loc.altitudeMeters = p.altitudeWrtEllipsoid;
        loc.gnssLocationFlags |= GnssLocation::HAS_ALTITUDE;
    }
    if ((p.fields & qmiloc::POS_SPEED_HORIZONTAL) && std::isfinite(p.speedHorizontal)) {
        loc.speedMetersPerSec = p.speedHorizontal;
        loc.gnssLocationFlags |= GnssLocation::HAS_SPEED;
    }
    if ((p.fields & qmiloc::POS_HEADING) && std::isfinite(p.heading)) {
        loc.bearingDegrees = p.heading;
        loc.gnssLocationFlags |= GnssLocation::HAS_BEARING;
    }
    if ((p.fields & qmiloc::POS_HOR_UNC_CIRCULAR) && std::isfinite(p.horUncCircular)) {
        loc.horizontalAccuracyMeters = p.horUncCircular;
        loc.gnssLocationFlags |= GnssLocation::HAS_HORIZONTAL_ACCURACY;
    }
    if ((p.fields & qmiloc::POS_VERT_UNC) && std::isfinite(p.vertUnc)) {
        loc.verticalAccuracyMeters = p.vertUnc;
        loc.gnssLocationFlags |= GnssLocation::HAS_VERTICAL_ACCURACY;
    }
    if ((p.fields & qmiloc::POS_SPEED_UNC) && std::isfinite(p.speedUnc)) {
        loc.speedAccuracyMetersPerSecond = p.speedUnc;
        loc.gnssLocationFlags |= GnssLocation::HAS_SPEED_ACCURACY;
    }
    if ((p.fields & qmiloc::POS_HEADING_UNC) && std::isfinite(p.headingUnc)) {
        loc.bearingAccuracyDegrees = p.headingUnc;
        loc.gnssLocationFlags |= GnssLocation::HAS_BEARING_ACCURACY;
    }

    ++mPositionsDelivered;
    if (final) ++mFinalFixes;
    if (!mFirstPositionLogged || (final && !mFirstFixLogged)) {
        mFirstPositionLogged = true;
        if (final) mFirstFixLogged = true;
        ALOGI("%s %.1f s after the start: flags 0x%x, horizontal uncertainty %.0f m, "
              "%zu satellites used",
              final ? "first fix" : "first position (intermediate report)",
              (steadyMs() - mStartMs) / 1000.0, loc.gnssLocationFlags,
              (p.fields & qmiloc::POS_HOR_UNC_CIRCULAR) ? p.horUncCircular : -1.0,
              mSvUsed.size());
    }
    mSink.onGnssLocationCb(std::move(loc));
}

void GnssHwListener::onSvReport(const uint8_t* tlv, const size_t len) {
    qmiloc::SvReport report;
    const qmiloc::Result r = qmiloc::decodeSvReport(tlv, len, &report);
    if (r != qmiloc::Result::OK) return rejected(KIND_SV, r, len);
    ++mSvReports;

    const bool usedValid = (steadyMs() - mSvUsedMs) <= kSvUsedMaxAgeMs;
    unsigned tracked = 0, used = 0, skipped = 0;
    float maxCn0 = 0;

    unsigned rawIdle = 0, rawSearch = 0, rawTrack = 0, rawNoStatus = 0, rawSnrValid = 0;

    std::vector<IGnssCallback::GnssSvInfo> svInfo;
    svInfo.reserve(report.svList.size());
    for (const qmiloc::SvInfo& sv : report.svList) {
        // log only: the modem's values as they are
        mRawValidOr |= sv.validMask;
        if (!(sv.validMask & qmiloc::SV_VALID_PROCESS_STATUS)) ++rawNoStatus;
        else if (sv.svStatus == qmiloc::SV_STATUS_TRACK) ++rawTrack;
        else if (sv.svStatus == qmiloc::SV_STATUS_SEARCH) ++rawSearch;
        else ++rawIdle;
        if (sv.validMask & qmiloc::SV_VALID_SNR) {
            ++rawSnrValid;
            if (std::isfinite(sv.snr)) mRawSnrMax = std::max(mRawSnrMax, sv.snr);
        }

        qmiloc::Constellation constellation;
        GnssConstellationType type;
        int svid;
        if ((sv.validMask & (qmiloc::SV_VALID_SYSTEM | qmiloc::SV_VALID_GNSS_SVID)) !=
                    (qmiloc::SV_VALID_SYSTEM | qmiloc::SV_VALID_GNSS_SVID) ||
            !qmiloc::toAndroidSv(sv.system, sv.gnssSvId, &constellation, &svid) ||
            !toAidlConstellation(constellation, &type)) {
            ++skipped;
            if (!mBadSvLogged) {
                mBadSvLogged = true;
                ALOGW("satellite not reported: valid mask 0x%x, system %u, id %u; logged once",
                      sv.validMask, sv.system, sv.gnssSvId);
            }
            continue;
        }

        IGnssCallback::GnssSvInfo info;
        info.svid = svid;
        info.constellation = type;
        info.basebandCN0DbHz = 0;  // not in the report
        info.svFlag = static_cast<int>(IGnssCallback::GnssSvFlags::NONE);
        info.carrierFrequencyHz = 0;

        // a signal level only of a satellite that is being tracked
        const bool notTracked = (sv.validMask & qmiloc::SV_VALID_PROCESS_STATUS) &&
                                sv.svStatus != qmiloc::SV_STATUS_TRACK;
        const bool snrValid = (sv.validMask & qmiloc::SV_VALID_SNR) && std::isfinite(sv.snr) &&
                              sv.snr > 0;
        info.cN0Dbhz = (snrValid && !notTracked) ? sv.snr : 0;
        if ((sv.validMask & qmiloc::SV_VALID_PROCESS_STATUS) &&
            sv.svStatus == qmiloc::SV_STATUS_TRACK) {
            ++tracked;
        }
        maxCn0 = std::max(maxCn0, info.cN0Dbhz);

        info.elevationDegrees =
                ((sv.validMask & qmiloc::SV_VALID_ELEVATION) && std::isfinite(sv.elevation))
                        ? sv.elevation : 0;
        info.azimuthDegrees =
                ((sv.validMask & qmiloc::SV_VALID_AZIMUTH) && std::isfinite(sv.azimuth))
                        ? sv.azimuth : 0;

        if (sv.validMask & qmiloc::SV_VALID_SVINFO_MASK) {
            if (sv.svInfoMask & qmiloc::kSvInfoHasEphemeris) {
                info.svFlag |= static_cast<int>(IGnssCallback::GnssSvFlags::HAS_EPHEMERIS_DATA);
            }
            if (sv.svInfoMask & qmiloc::kSvInfoHasAlmanac) {
                info.svFlag |= static_cast<int>(IGnssCallback::GnssSvFlags::HAS_ALMANAC_DATA);
            }
        }
        if (usedValid &&
            std::find(mSvUsed.begin(), mSvUsed.end(), sv.gnssSvId) != mSvUsed.end()) {
            info.svFlag |= static_cast<int>(IGnssCallback::GnssSvFlags::USED_IN_FIX);
            ++used;
        }
        if (constellation == qmiloc::Constellation::GPS ||
            constellation == qmiloc::Constellation::SBAS ||
            constellation == qmiloc::Constellation::QZSS) {
            info.carrierFrequencyHz = kL1Hz;
            info.svFlag |= static_cast<int>(IGnssCallback::GnssSvFlags::HAS_CARRIER_FREQUENCY);
        }
        svInfo.push_back(std::move(info));
    }

    mLastListed = svInfo.size();
    mLastTracked = tracked;
    mLastUsed = used;
    mLastMaxCn0 = maxCn0;
    mRawIdle = rawIdle;
    mRawSearch = rawSearch;
    mRawTrack = rawTrack;
    mRawNoStatus = rawNoStatus;
    mRawSnrValid = rawSnrValid;
    if (!mFirstSvLogged) {
        mFirstSvLogged = true;
        ALOGI("first satellite report: %zu listed (%u not reportable), %u tracked, "
              "max C/N0 %.1f dB-Hz",
              svInfo.size(), skipped, tracked, maxCn0);
    }
    mSink.onGnssSvStatusCb(std::move(svInfo));
}

void GnssHwListener::onNmea(const uint8_t* tlv, const size_t len) {
    std::string sentence;
    const qmiloc::Result r = qmiloc::decodeNmea(tlv, len, &sentence);
    if (r != qmiloc::Result::OK) return rejected(KIND_NMEA, r, len);
    ++mNmea;
    if (sentence.back() != '\n') sentence += "\r\n";

    using namespace std::chrono;
    const int64_t timestampMs =
            time_point_cast<milliseconds>(system_clock::now()).time_since_epoch().count();
    mSink.onGnssNmeaCb(timestampMs, std::move(sentence));
}

void GnssHwListener::onEngineState(const uint8_t* tlv, const size_t len) {
    uint32_t state = 0;
    const qmiloc::Result r = qmiloc::decodeEngineState(tlv, len, &state);
    if (r != qmiloc::Result::OK) return rejected(KIND_ENGINE, r, len);

    const int on = state == qmiloc::kEngineStateOn;
    if (on == mEngine) return;
    mEngine = on;
    ALOGI("engine %s", on ? "on" : "off");
    mSink.onGnssStatusCb(on ? IGnssCallback::GnssStatusValue::ENGINE_ON
                            : IGnssCallback::GnssStatusValue::ENGINE_OFF);
}

/*
 * In a periodic session the modem reports "finished" and "started" around every fix interval
 * (measured: once a second each). Those are not the begin and the end of the HAL's session:
 * the first "started" begins it, and the "finished" after the stop request ends it.
 */
void GnssHwListener::onFixSessionState(const uint8_t* tlv, const size_t len) {
    uint32_t state = 0;
    const qmiloc::Result r = qmiloc::decodeFixSessionState(tlv, len, &state);
    if (r != qmiloc::Result::OK) return rejected(KIND_SESSION, r, len);
    ++mSessionToggles;

    if (state == qmiloc::kFixSessionStarted) {
        if (mSessionBegun || mStopping) return;
        mSessionBegun = true;
        ALOGI("session begin");
        mSink.onGnssStatusCb(IGnssCallback::GnssStatusValue::SESSION_BEGIN);
    } else {
        if (!mSessionBegun || !mStopping) return;
        mSessionBegun = false;
        ALOGI("session end");
        mSink.onGnssStatusCb(IGnssCallback::GnssStatusValue::SESSION_END);
    }
}

void GnssHwListener::summary(const int64_t nowMs, const bool force) {
    if (!force && nowMs - mSummaryMs < kSummaryPeriodMs) return;
    const bool any = mSvReports || mPositionReports || mNmea || mSessionToggles || mRejected;
    if (any) {
        ALOGI("%.0f s: satellite reports %u (last: %u listed, %u tracked, %u used, max C/N0 "
              "%.1f dB-Hz); position reports %u (delivered %u, final fixes %u); NMEA %u; "
              "fix session state changes %u; dropped %u",
              (nowMs - mSummaryMs) / 1000.0, mSvReports, mLastListed, mLastTracked, mLastUsed,
              mLastMaxCn0, mPositionReports, mPositionsDelivered, mFinalFixes, mNmea,
              mSessionToggles, mRejected);
        if (mSvReports) {
            ALOGI("modem per satellite (last report): idle %u, searching %u, tracking %u, no "
                  "status %u, SNR valid %u; highest SNR of the period %.1f dB-Hz whatever the "
                  "status; valid bits seen 0x%x",
                  mRawIdle, mRawSearch, mRawTrack, mRawNoStatus, mRawSnrValid, mRawSnrMax,
                  mRawValidOr);
        }
    }
    mRawSnrMax = 0;
    mRawValidOr = 0;
    mSummaryMs = nowMs;
    mSvReports = mPositionReports = mPositionsDelivered = mFinalFixes = 0;
    mNmea = mSessionToggles = mRejected = 0;
}

}  // namespace implementation
}  // namespace gnss
}  // namespace hardware
}  // namespace android
}  // namespace aidl
