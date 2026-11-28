/*
 * Copyright (C) 2021 The Android Open Source Project
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "sensors-ef60"

#include "Sensors.h"

#include <cmath>

#include <hardware_legacy/power.h>
#include <log/log.h>
#include <utils/SystemClock.h>

using ::aidl::android::hardware::common::fmq::MQDescriptor;
using ::aidl::android::hardware::common::fmq::SynchronizedReadWrite;
using ::android::OK;
using ::android::hardware::EventFlag;
using ::ef60::SmgrSample;
using ::ndk::ScopedAStatus;

namespace aidl {
namespace android {
namespace hardware {
namespace sensors {

namespace {

using EventPayload = Event::EventPayload;

constexpr float kQ16 = 1.0f / 65536.0f;
constexpr int64_t kNsPerSec = 1000000000LL;
constexpr int64_t kAdspTicksPerSec = 32768;  // ts_offset unit of the buffering indication
constexpr int32_t kMaxDelayUs = 1000000;     // 1 Hz, the slowest report requested from the ADSP
constexpr float kProximityMaxRangeCm = 5.0f;

/*
 * Static sensor list (getSensorsList must work before the ADSP answers). Names, vendors, maximum
 * rates and currents are what the SMGR "single sensor info" request returned on the ef60
 * (device-logs/sns-stream.txt of the project); the SMGR client logs the live values at start.
 *   SMGR id 0  "BMA2X2 Accelerometer/Temperature/Double-tap" BOSCH, 200 Hz, 130 uA
 *   SMGR id 10 "BMG160 Gyroscope" BOSCH, 200 Hz, 5000 uA, range 500 (deg/s)
 *   SMGR id 20 "MS-3R Magnetometer" Yamaha, 500 Hz reported (limited to 100 Hz here), 400 uA,
 *              resolution 0.003 Gauss
 *   SMGR id 40 "apds9930 avago_dev" AVAGO, primary = proximity (5 Hz, 12675 uA, range 0.05 m),
 *              secondary = light
 * Accelerometer range (4 g) and resolution, magnetometer range and the light values are estimates.
 */
struct SensorDef {
    int32_t handle;  // also used as the SMGR report id
    uint8_t smgrId;
    uint8_t dataType;
    SensorType type;
    const char* name;
    const char* vendor;
    float maxRange;
    float resolution;
    float powerMa;
    uint16_t maxRateHz;
    bool onChange;
    bool wakeUp;
};

constexpr SensorDef kSensorDefs[] = {
        {1, 0, 0, SensorType::ACCELEROMETER, "BMA2X2 Accelerometer", "BOSCH", 39.24f, 0.0064f,
         0.13f, 200, false, false},
        {2, 10, 0, SensorType::GYROSCOPE, "BMG160 Gyroscope", "BOSCH", 8.7266f, 0.000266f, 5.0f,
         200, false, false},
        {3, 20, 0, SensorType::MAGNETIC_FIELD, "MS-3R Magnetometer", "Yamaha", 2000.0f, 0.3f, 0.4f,
         100, false, false},
        {4, 40, 0, SensorType::PROXIMITY, "APDS-9930 Proximity", "AVAGO", kProximityMaxRangeCm,
         kProximityMaxRangeCm, 12.675f, 5, true, true},
        {5, 40, 1, SensorType::LIGHT, "APDS-9930 Light", "AVAGO", 30000.0f, 1.0f, 0.25f, 5, true,
         false},
};

}  // namespace

Sensors::Sensors() : mSmgr(this) {
    {
        std::lock_guard<std::mutex> lock(mLock);
        for (const SensorDef& def : kSensorDefs) {
            SensorState s;
            s.info.sensorHandle = def.handle;
            s.info.name = def.name;
            s.info.vendor = def.vendor;
            s.info.version = 1;
            s.info.type = def.type;
            s.info.typeAsString = "";
            s.info.maxRange = def.maxRange;
            s.info.resolution = def.resolution;
            s.info.power = def.powerMa;
            // on-change sensors: minDelay 0; the ADSP is polled at the sensor's maximum rate
            s.info.minDelayUs = def.onChange ? 0 : 1000000 / def.maxRateHz;
            s.info.maxDelayUs = kMaxDelayUs;
            s.info.fifoReservedEventCount = 0;
            s.info.fifoMaxEventCount = 0;
            s.info.requiredPermission = "";
            s.info.flags = def.onChange ? SensorInfo::SENSOR_FLAG_BITS_ON_CHANGE_MODE
                                        : SensorInfo::SENSOR_FLAG_BITS_CONTINUOUS_MODE;
            if (def.wakeUp) s.info.flags |= SensorInfo::SENSOR_FLAG_BITS_WAKE_UP;
            s.smgrId = def.smgrId;
            s.dataType = def.dataType;
            s.maxRateHz = def.maxRateHz;
            s.onChange = def.onChange;
            s.rateHz = def.maxRateHz < 5 ? def.maxRateHz : 5;
            mSensors.push_back(s);
        }
        if (mMagCal.load(kMagCalFile)) {
            float o[3];
            mMagCal.offset(o);
            ALOGI("magnetometer calibration loaded: offset %.1f %.1f %.1f uT, field %.1f uT", o[0],
                  o[1], o[2], mMagCal.radius());
        }
    }
    mSmgr.start();
}

Sensors::~Sensors() {
    {
        std::lock_guard<std::mutex> lock(mWriteLock);
        deleteEventFlagLocked();
    }
    if (mReadWakeLockQueueRun.exchange(false)) mWakeLockThread.join();
}

Sensors::SensorState* Sensors::findSensor(int32_t handle) {
    for (SensorState& s : mSensors) {
        if (s.info.sensorHandle == handle) return &s;
    }
    return nullptr;
}

ScopedAStatus Sensors::activate(int32_t in_sensorHandle, bool in_enabled) {
    std::lock_guard<std::mutex> lock(mLock);
    SensorState* s = findSensor(in_sensorHandle);
    if (!s) return ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);

    ALOGD("activate %s: %d (%u Hz)", s->info.name.c_str(), in_enabled, s->rateHz);
    if (s->enabled == in_enabled) return ScopedAStatus::ok();
    s->enabled = in_enabled;
    // an on-change sensor reports its current value once after every activation
    s->hasLastValue = false;
    if (in_enabled) {
        mSmgr.setReport(s->info.sensorHandle, s->smgrId, s->dataType, s->rateHz);
    } else {
        mSmgr.clearReport(s->info.sensorHandle);
    }
    return ScopedAStatus::ok();
}

ScopedAStatus Sensors::batch(int32_t in_sensorHandle, int64_t in_samplingPeriodNs,
                             int64_t /* in_maxReportLatencyNs */) {
    std::lock_guard<std::mutex> lock(mLock);
    SensorState* s = findSensor(in_sensorHandle);
    if (!s) return ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);

    // No FIFO: the report rate is the sampling rate. The ADSP takes whole Hz in [1, max rate];
    // on-change sensors are always sampled at their maximum rate.
    int64_t hz = s->maxRateHz;
    if (!s->onChange && in_samplingPeriodNs > 0) {
        hz = (kNsPerSec + in_samplingPeriodNs / 2) / in_samplingPeriodNs;
        if (hz < 1) hz = 1;
        if (hz > s->maxRateHz) hz = s->maxRateHz;
    }
    if (s->rateHz != hz) {
        s->rateHz = hz;
        if (s->enabled) mSmgr.setReport(s->info.sensorHandle, s->smgrId, s->dataType, s->rateHz);
    }
    return ScopedAStatus::ok();
}

ScopedAStatus Sensors::flush(int32_t in_sensorHandle) {
    {
        std::lock_guard<std::mutex> lock(mLock);
        SensorState* s = findSensor(in_sensorHandle);
        if (!s) return ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        // A flush complete event is only generated for an enabled sensor (none is one-shot).
        if (!s->enabled) {
            return ScopedAStatus::fromServiceSpecificError(
                    static_cast<int32_t>(BnSensors::ERROR_BAD_VALUE));
        }
    }
    // Nothing is batched, so there is nothing to deliver first.
    Event ev;
    ev.sensorHandle = in_sensorHandle;
    ev.sensorType = SensorType::META_DATA;
    ev.timestamp = 0;
    EventPayload::MetaData meta = {
            .what = EventPayload::MetaData::MetaDataEventType::META_DATA_FLUSH_COMPLETE,
    };
    ev.payload.set<EventPayload::Tag::meta>(meta);
    // Not counted as a wake-up event: the framework only acknowledges sensor data of wake-up
    // sensors on the wake lock queue.
    postEvents(std::vector<Event>{ev}, false /* wakeup */);
    return ScopedAStatus::ok();
}

ScopedAStatus Sensors::getSensorsList(std::vector<SensorInfo>* _aidl_return) {
    std::lock_guard<std::mutex> lock(mLock);
    for (const SensorState& s : mSensors) _aidl_return->push_back(s.info);
    return ScopedAStatus::ok();
}

ScopedAStatus Sensors::initialize(
        const MQDescriptor<Event, SynchronizedReadWrite>& in_eventQueueDescriptor,
        const MQDescriptor<int32_t, SynchronizedReadWrite>& in_wakeLockDescriptor,
        const std::shared_ptr<ISensorsCallback>& in_sensorsCallback) {
    ALOGI("Sensors initializing");
    ScopedAStatus result = ScopedAStatus::ok();

    // Ensure that all sensors are disabled.
    {
        std::lock_guard<std::mutex> lock(mLock);
        for (SensorState& s : mSensors) {
            s.enabled = false;
            s.hasLastValue = false;
            mSmgr.clearReport(s.info.sensorHandle);
        }
    }

    // Stop the Wake Lock thread if it is currently running
    if (mReadWakeLockQueueRun.exchange(false)) mWakeLockThread.join();

    // Save a reference to the callback
    mCallback = in_sensorsCallback;

    {
        // Hold the lock to ensure that re-creation of event flag is atomic
        std::lock_guard<std::mutex> lock(mWriteLock);

        mEventQueue =
                std::make_unique<EventQueue>(in_eventQueueDescriptor, true /* resetPointers */);

        // Ensure that any existing EventFlag is properly deleted
        deleteEventFlagLocked();

        // Create the EventFlag that is used to signal to the framework that sensor events have been
        // written to the Event FMQ
        if (EventFlag::createEventFlag(mEventQueue->getEventFlagWord(), &mEventQueueFlag) != OK) {
            result = ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        }

        // Create the Wake Lock FMQ that is used by the framework to communicate whenever WAKE_UP
        // events have been successfully read and handled by the framework.
        mWakeLockQueue =
                std::make_unique<WakeLockQueue>(in_wakeLockDescriptor, true /* resetPointers */);

        if (!mCallback || !mEventQueue || !mWakeLockQueue || mEventQueueFlag == nullptr) {
            result = ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        }
    }

    // Start the thread to read events from the Wake Lock FMQ
    mReadWakeLockQueueRun = true;
    mWakeLockThread = std::thread([this] { readWakeLockFMQ(); });
    return result;
}

ScopedAStatus Sensors::injectSensorData(const Event& in_event) {
    // ADDITIONAL_INFO pushes operating environment data in normal mode: accepted and ignored.
    if (in_event.sensorType == SensorType::ADDITIONAL_INFO) return ScopedAStatus::ok();
    return ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ScopedAStatus Sensors::setOperationMode(ISensors::OperationMode in_mode) {
    // No sensor has SENSOR_FLAG_BITS_DATA_INJECTION.
    if (in_mode == ISensors::OperationMode::NORMAL) return ScopedAStatus::ok();
    return ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ScopedAStatus Sensors::registerDirectChannel(const ISensors::SharedMemInfo& /* in_mem */,
                                             int32_t* _aidl_return) {
    *_aidl_return = EX_UNSUPPORTED_OPERATION;
    return ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ScopedAStatus Sensors::unregisterDirectChannel(int32_t /* in_channelHandle */) {
    return ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ScopedAStatus Sensors::configDirectReport(int32_t /* in_sensorHandle */,
                                          int32_t /* in_channelHandle */,
                                          ISensors::RateLevel /* in_rate */,
                                          int32_t* _aidl_return) {
    *_aidl_return = EX_UNSUPPORTED_OPERATION;
    return ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

/*
 * SMGR sample -> Android event. SMGR values are Q16 in NED axes: accelerometer m/s^2, gyroscope
 * rad/s, magnetometer Gauss. Android axes: x = d[1], y = d[0], z = -d[2] (checked for the
 * accelerometer: flat on a table gives z = +9.3). Proximity: d[0] != 0 near; light: lux in d[0].
 * Returns false when an on-change sensor did not change.
 */
bool Sensors::makeEvent(SensorState& sensor, const SmgrSample& sample, int64_t timestampNs,
                        Event* event) {
    event->sensorHandle = sensor.info.sensorHandle;
    event->sensorType = sensor.info.type;
    event->timestamp = timestampNs;

    switch (sensor.info.type) {
        case SensorType::ACCELEROMETER:
        case SensorType::GYROSCOPE:
        case SensorType::MAGNETIC_FIELD: {
            // Gauss -> uT for the magnetometer
            const bool mag = sensor.info.type == SensorType::MAGNETIC_FIELD;
            const float scale = mag ? kQ16 * 100.0f : kQ16;
            EventPayload::Vec3 vec3 = {
                    .x = sample.v[1] * scale,
                    .y = sample.v[0] * scale,
                    .z = -sample.v[2] * scale,
                    .status = SensorStatus::ACCURACY_HIGH,
            };
            if (mag) {
                // The SMGR magnetometer data carries the sensor's offsets and this ADSP has no
                // calibration service: hard iron calibration here (MagCal). Until the phone has
                // been turned through enough orientations the raw values go out as UNRELIABLE.
                switch (mMagCal.apply(&vec3.x, &vec3.y, &vec3.z)) {
                    case ::ef60::MagCal::HIGH:
                        vec3.status = SensorStatus::ACCURACY_HIGH;
                        break;
                    case ::ef60::MagCal::MEDIUM:
                        vec3.status = SensorStatus::ACCURACY_MEDIUM;
                        break;
                    case ::ef60::MagCal::LOW:
                        vec3.status = SensorStatus::ACCURACY_LOW;
                        break;
                    default:
                        vec3.status = SensorStatus::UNRELIABLE;
                        break;
                }
                if (mMagCal.takeChanged()) {
                    float o[3];
                    mMagCal.offset(o);
                    bool saved = mMagCal.save(kMagCalFile);
                    ALOGI("magnetometer calibration: offset %.1f %.1f %.1f uT, field %.1f uT, "
                          "accuracy %d%s",
                          o[0], o[1], o[2], mMagCal.radius(), static_cast<int>(vec3.status),
                          saved ? "" : " (not saved)");
                }
            }
            event->payload.set<EventPayload::Tag::vec3>(vec3);
            return true;
        }
        case SensorType::PROXIMITY:
        case SensorType::LIGHT: {
            float value;
            if (sensor.info.type == SensorType::PROXIMITY) {
                value = sample.v[0] != 0 ? 0.0f : kProximityMaxRangeCm;
            } else {
                value = sample.v[0] * kQ16;
                if (value < 0) value = 0;
            }
            if (sensor.hasLastValue && sensor.lastValue == value) return false;
            sensor.hasLastValue = true;
            sensor.lastValue = value;
            event->payload.set<EventPayload::Tag::scalar>(value);
            return true;
        }
        default:
            return false;
    }
}

void Sensors::onSmgrSamples(uint8_t sensorId, uint8_t dataType, const SmgrSample* samples,
                            size_t count, int64_t rxTimeNs) {
    std::vector<Event> events;
    bool wakeup = false;
    {
        std::lock_guard<std::mutex> lock(mLock);
        SensorState* sensor = nullptr;
        for (SensorState& s : mSensors) {
            if (s.smgrId == sensorId && s.dataType == dataType) sensor = &s;
        }
        // Reports that were still on their way when the sensor was disabled are dropped.
        if (!sensor || !sensor->enabled || !count) return;
        wakeup = sensor->info.flags & SensorInfo::SENSOR_FLAG_BITS_WAKE_UP;

        // The last sample of the indication gets the reception time; earlier samples lie
        // ts_offset ticks (32768 Hz) before their successor.
        int64_t ticksToLast = 0;
        for (size_t i = 1; i < count; i++) ticksToLast += samples[i].tsOffsetTicks;

        events.reserve(count);
        for (size_t i = 0; i < count; i++) {
            if (i) ticksToLast -= samples[i].tsOffsetTicks;
            int64_t ts = rxTimeNs - ticksToLast * kNsPerSec / kAdspTicksPerSec;
            // strictly increasing per sensor
            if (ts <= sensor->lastTimestampNs) ts = sensor->lastTimestampNs + 1;

            Event ev;
            if (!makeEvent(*sensor, samples[i], ts, &ev)) continue;
            sensor->lastTimestampNs = ts;
            events.push_back(ev);
        }
    }
    if (!events.empty()) postEvents(events, wakeup);
}

void Sensors::postEvents(const std::vector<Event>& events, bool wakeup) {
    std::lock_guard<std::mutex> lock(mWriteLock);
    if (mEventQueue == nullptr) {
        return;
    }
    if (mEventQueue->write(&events.front(), events.size())) {
        if (mEventQueueFlag == nullptr) {
            // Don't take the wake lock if we can't wake the receiver to avoid holding it
            // indefinitely.
            return;
        }
        mEventQueueFlag->wake(
                static_cast<uint32_t>(BnSensors::EVENT_QUEUE_FLAG_BITS_READ_AND_PROCESS));
        if (wakeup) {
            // Keep track of the number of outstanding WAKE_UP events in order to properly hold
            // a wake lock until the framework has secured a wake lock
            updateWakeLock(events.size(), 0 /* eventsHandled */);
        }
    } else {
        ALOGW("event queue full, %zu event(s) dropped", events.size());
    }
}

void Sensors::deleteEventFlagLocked() {
    if (mEventQueueFlag != nullptr) {
        ::android::status_t status = EventFlag::deleteEventFlag(&mEventQueueFlag);
        if (status != OK) {
            ALOGI("Failed to delete event flag: %d", status);
        }
    }
}

// Read the Wake Lock FMQ and release the wake lock when appropriate
void Sensors::readWakeLockFMQ() {
    while (mReadWakeLockQueueRun.load()) {
        constexpr int64_t kReadTimeoutNs = 500 * 1000 * 1000;  // 500 ms
        int32_t eventsHandled = 0;

        // Read events from the Wake Lock FMQ. Timeout after a reasonable amount of time to
        // ensure that any held wake lock is able to be released if it is held for too long.
        mWakeLockQueue->readBlocking(
                &eventsHandled, 1 /* count */, 0 /* readNotification */,
                static_cast<uint32_t>(WAKE_LOCK_QUEUE_FLAG_BITS_DATA_WRITTEN), kReadTimeoutNs);
        updateWakeLock(0 /* eventsWritten */, eventsHandled);
    }
}

// Acquire and release a wake lock when there are unhandled WAKE_UP events
void Sensors::updateWakeLock(int32_t eventsWritten, int32_t eventsHandled) {
    std::lock_guard<std::mutex> lock(mWakeLockLock);
    int32_t newVal = mOutstandingWakeUpEvents + eventsWritten - eventsHandled;
    if (newVal < 0) {
        mOutstandingWakeUpEvents = 0;
    } else {
        mOutstandingWakeUpEvents = newVal;
    }

    if (eventsWritten > 0) {
        // Update the time at which the last WAKE_UP event was sent
        mAutoReleaseWakeLockTime = ::android::uptimeMillis() +
                                   static_cast<uint32_t>(WAKE_LOCK_TIMEOUT_SECONDS) * 1000;
    }

    if (!mHasWakeLock && mOutstandingWakeUpEvents > 0 &&
        acquire_wake_lock(PARTIAL_WAKE_LOCK, kWakeLockName) == 0) {
        mHasWakeLock = true;
    } else if (mHasWakeLock) {
        // Check if the wake lock should be released automatically if WAKE_LOCK_TIMEOUT_SECONDS
        // has elapsed since the last WAKE_UP event was written to the Wake Lock FMQ.
        if (::android::uptimeMillis() > mAutoReleaseWakeLockTime) {
            ALOGD("No events read from wake lock FMQ for %d seconds, auto releasing wake lock",
                  WAKE_LOCK_TIMEOUT_SECONDS);
            mOutstandingWakeUpEvents = 0;
        }

        if (mOutstandingWakeUpEvents == 0 && release_wake_lock(kWakeLockName) == 0) {
            mHasWakeLock = false;
        }
    }
}

}  // namespace sensors
}  // namespace hardware
}  // namespace android
}  // namespace aidl
