/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <thread>

namespace ef60 {

// One sample of a buffering indication, as the ADSP sends it.
struct SmgrSample {
    int32_t v[3];            // Q16, NED axes
    uint16_t tsOffsetTicks;  // 32768 Hz ticks after the previous sample of the indication
    uint8_t flags;
    uint8_t quality;
};

class SmgrListener {
  public:
    virtual ~SmgrListener() {}
    // Called on the reader thread, oldest sample first. rxTimeNs: elapsedRealtimeNano at reception.
    virtual void onSmgrSamples(uint8_t sensorId, uint8_t dataType, const SmgrSample* samples,
                               size_t count, int64_t rxTimeNs) = 0;
};

/*
 * Client of the ADSP Sensor Manager (SNS SMGR: QMI service 256, version 1, instance 0) over
 * AF_QIPCRTR. One socket and one reader thread. The wanted reports are remembered here and are
 * added again whenever the service (re)appears, e.g. after an ADSP restart.
 */
class SmgrClient {
  public:
    explicit SmgrClient(SmgrListener* listener);
    ~SmgrClient();

    void start();

    // Add or change the periodic report `reportId` for one sensor data type.
    void setReport(uint8_t reportId, uint8_t sensorId, uint8_t dataType, uint16_t rateHz);
    // Delete the report (no-op when it does not exist).
    void clearReport(uint8_t reportId);

  private:
    struct Report {
        uint8_t sensorId;
        uint8_t dataType;
        uint16_t rateHz;
    };

    void run();
    bool openSocket();
    void closeSocket();
    void serve();
    bool handleCtrl(const uint8_t* buf, size_t len);
    void handleQmi(const uint8_t* buf, size_t len, int64_t rxTimeNs);
    void handleInfo(const uint8_t* tlvs, size_t len);
    void handleIndication(const uint8_t* tlvs, size_t len, int64_t rxTimeNs);
    void sleepMs(int ms);

    // mLock held:
    bool sendRequest(uint16_t msgId, const uint8_t* tlvs, size_t len);
    void sendAdd(uint8_t reportId, const Report& report);
    void sendDelete(uint8_t reportId);

    SmgrListener* const mListener;
    std::thread mThread;
    std::atomic_bool mStop{false};
    std::atomic<int64_t> mLastActivityMs{0};

    std::mutex mLock;
    int mFd = -1;                  // written by the reader thread only (under mLock)
    bool mConnected = false;       // SMGR service known
    uint32_t mNode = 0, mPort = 0;  // SMGR service address
    uint16_t mTxn = 0;
    std::map<uint8_t, Report> mReports;     // wanted reports by report id
    std::map<uint16_t, uint16_t> mMaxRate;  // sensorId << 8 | dataType -> max rate (Hz) from SMGR
    bool mLoggedMissing = false;
};

}  // namespace ef60
