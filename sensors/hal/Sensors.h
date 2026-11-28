/*
 * Copyright (C) 2021 The Android Open Source Project
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Sensors HAL for the ef60: accelerometer, gyroscope, magnetometer, proximity and light behind
 * the ADSP Sensor Manager (see SmgrClient). The event queue / wake lock handling is taken from
 * hardware/interfaces/sensors/aidl/default (Sensors.h); the simulated sensors of that example
 * are replaced by reports requested from the ADSP.
 */

#pragma once

#include <aidl/android/hardware/common/fmq/SynchronizedReadWrite.h>
#include <aidl/android/hardware/sensors/BnSensors.h>
#include <android-base/thread_annotations.h>
#include <fmq/AidlMessageQueue.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "MagCal.h"
#include "SmgrClient.h"

namespace aidl {
namespace android {
namespace hardware {
namespace sensors {

class Sensors : public BnSensors, public ::ef60::SmgrListener {
  public:
    Sensors();
    virtual ~Sensors();

    ::ndk::ScopedAStatus activate(int32_t in_sensorHandle, bool in_enabled) override;
    ::ndk::ScopedAStatus batch(int32_t in_sensorHandle, int64_t in_samplingPeriodNs,
                               int64_t in_maxReportLatencyNs) override;
    ::ndk::ScopedAStatus configDirectReport(int32_t in_sensorHandle, int32_t in_channelHandle,
                                            ISensors::RateLevel in_rate,
                                            int32_t* _aidl_return) override;
    ::ndk::ScopedAStatus flush(int32_t in_sensorHandle) override;
    ::ndk::ScopedAStatus getSensorsList(std::vector<SensorInfo>* _aidl_return) override;
    ::ndk::ScopedAStatus initialize(
            const ::aidl::android::hardware::common::fmq::MQDescriptor<
                    Event, ::aidl::android::hardware::common::fmq::SynchronizedReadWrite>&
                    in_eventQueueDescriptor,
            const ::aidl::android::hardware::common::fmq::MQDescriptor<
                    int32_t, ::aidl::android::hardware::common::fmq::SynchronizedReadWrite>&
                    in_wakeLockDescriptor,
            const std::shared_ptr<ISensorsCallback>& in_sensorsCallback) override;
    ::ndk::ScopedAStatus injectSensorData(const Event& in_event) override;
    ::ndk::ScopedAStatus registerDirectChannel(const ISensors::SharedMemInfo& in_mem,
                                               int32_t* _aidl_return) override;
    ::ndk::ScopedAStatus setOperationMode(ISensors::OperationMode in_mode) override;
    ::ndk::ScopedAStatus unregisterDirectChannel(int32_t in_channelHandle) override;

    // SmgrListener (reader thread of the SMGR client)
    void onSmgrSamples(uint8_t sensorId, uint8_t dataType, const ::ef60::SmgrSample* samples,
                       size_t count, int64_t rxTimeNs) override;

  private:
    using EventQueue = ::android::AidlMessageQueue<
            Event, ::aidl::android::hardware::common::fmq::SynchronizedReadWrite>;
    using WakeLockQueue = ::android::AidlMessageQueue<
            int32_t, ::aidl::android::hardware::common::fmq::SynchronizedReadWrite>;

    static constexpr const char* kWakeLockName = "SensorsHAL_WAKEUP";

    struct SensorState {
        SensorInfo info;
        uint8_t smgrId;       // SMGR sensor id
        uint8_t dataType;     // SMGR data type (0 primary, 1 secondary)
        uint16_t maxRateHz;
        bool onChange;
        bool enabled = false;
        uint16_t rateHz = 0;       // rate of the report requested from the ADSP
        int64_t lastTimestampNs = 0;
        bool hasLastValue = false;  // on-change sensors: last value sent since activation
        float lastValue = 0;
    };

    SensorState* findSensor(int32_t handle) REQUIRES(mLock);
    bool makeEvent(SensorState& sensor, const ::ef60::SmgrSample& sample, int64_t timestampNs,
                   Event* event) REQUIRES(mLock);

    void postEvents(const std::vector<Event>& events, bool wakeup);
    void deleteEventFlagLocked() REQUIRES(mWriteLock);
    void readWakeLockFMQ();
    void updateWakeLock(int32_t eventsWritten, int32_t eventsHandled);

    // Sensor state. Lock order: mLock, then the SMGR client's own lock.
    std::mutex mLock;
    std::vector<SensorState> mSensors GUARDED_BY(mLock);
    ::ef60::SmgrClient mSmgr;
    // Magnetometer hard iron calibration, kept in the registry daemon's data directory.
    static constexpr const char* kMagCalFile = "/data/vendor/sensors/mag_cal";
    ::ef60::MagCal mMagCal GUARDED_BY(mLock);

    // Lock to protect writes to the FMQs.
    std::mutex mWriteLock;
    // The Event FMQ where sensor events are written
    std::unique_ptr<EventQueue> mEventQueue;
    // The Wake Lock FMQ that is read to determine when the framework has handled WAKE_UP events
    std::unique_ptr<WakeLockQueue> mWakeLockQueue;
    // Event Flag to signal to the framework when sensor events are available to be read
    ::android::hardware::EventFlag* mEventQueueFlag GUARDED_BY(mWriteLock) = nullptr;
    // Callback for asynchronous events, such as dynamic sensor connections (not used).
    std::shared_ptr<ISensorsCallback> mCallback;

    // Lock to protect acquiring and releasing the wake lock
    std::mutex mWakeLockLock;
    // Track the number of WAKE_UP events that have not been handled by the framework
    uint32_t mOutstandingWakeUpEvents = 0;
    // A thread to read the Wake Lock FMQ
    std::thread mWakeLockThread;
    // Flag to indicate that the Wake Lock Thread should continue to run
    std::atomic_bool mReadWakeLockQueueRun{false};
    // Track the time when the wake lock should automatically be released
    int64_t mAutoReleaseWakeLockTime = 0;
    // Flag to indicate if a wake lock has been acquired
    bool mHasWakeLock = false;
};

}  // namespace sensors
}  // namespace hardware
}  // namespace android
}  // namespace aidl
