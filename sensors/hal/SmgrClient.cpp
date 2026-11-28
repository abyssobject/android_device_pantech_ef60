/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * ADSP Sensor Manager (SMGR) client. Message formats as verified on the ef60 with raw QMI probes
 * (little endian; QMI header {type u8: 0 request / 2 response / 4 indication, txn u16, msg id u16,
 * length u16}, then TLVs {type u8, len u16, value}):
 *
 *   0x05 all sensor info      req: no TLVs
 *   0x06 single sensor info   req: 0x01 sensor id u8
 *        resp: 0x02 {result u8, err u8}, 0x03 {n u8, [sensor u8, datatype u8, name_len u8, name,
 *        vendor_len u8, vendor, version u32, max_rate_hz u16, idle_power u16, max_power_ua u16,
 *        range u32, resolution u32]}
 *   0x21 buffering request    0x01 report_id u8; 0x02 action u8 (1 add, 2 delete); 0x03 report
 *        rate u32 (Hz, Q16); 0x04 {n u8, [sensor u8, datatype u8, u16 = 3, sampling_rate_hz u16,
 *        u16 = 1]}
 *        resp: 0x02 {result, err}, 0x10 report_id u8, 0x11 ack u8 (1 seen for success)
 *   0x22 buffering indication 0x01 report_id u8; 0x02 {n u8, [sensor u8, datatype u8,
 *        first_sample_idx u8, sample_count u8, first_ts u32 (32768 Hz ADSP ticks), rate u32 Q16]};
 *        0x03 {n u8, [x i32, y i32, z i32 (Q16), ts_offset u16, flags u8, quality u8]}
 *
 * The ADSP drops the reports of a client by itself when the client's QRTR port closes.
 */

#define LOG_TAG "sensors-ef60"

#include "SmgrClient.h"

#include <errno.h>
#include <poll.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <linux/qrtr.h>

#include <string>

#include <log/log.h>
#include <utils/SystemClock.h>

namespace ef60 {

namespace {

constexpr uint32_t kSmgrService = 256;
constexpr uint32_t kSmgrVersion = 1;  // QRTR instance field = version | instance << 8

constexpr uint16_t kMsgAllSensorInfo = 0x05;
constexpr uint16_t kMsgSingleSensorInfo = 0x06;
constexpr uint16_t kMsgBuffering = 0x21;
constexpr uint16_t kMsgBufferingInd = 0x22;

constexpr uint8_t kQmiRequest = 0, kQmiResponse = 2, kQmiIndication = 4;
constexpr size_t kQmiHeader = 7;

constexpr uint8_t kSmgrSensorIds[] = {0, 10, 20, 40};

constexpr int kSocketRetryMs = 2000;      // AF_QIPCRTR socket could not be created
constexpr int64_t kLookupRetryMs = 5000;  // service not announced: look it up again
constexpr int64_t kPingAfterMs = 5000;    // reports wanted but nothing received: probe the service
constexpr int64_t kSilenceMs = 20000;     // still nothing: start over with a new socket

uint16_t get16(const uint8_t* p) {
    return p[0] | (p[1] << 8);
}

uint32_t get32(const uint8_t* p) {
    return p[0] | (p[1] << 8) | (p[2] << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

// Find TLV `type` in a QMI body; returns the value and its length, or nullptr.
const uint8_t* tlvFind(const uint8_t* p, size_t n, uint8_t type, size_t* len) {
    for (size_t o = 0; o + 3 <= n;) {
        size_t l = get16(p + o + 1);
        if (o + 3 + l > n) return nullptr;
        if (p[o] == type) {
            *len = l;
            return p + o + 3;
        }
        o += 3 + l;
    }
    return nullptr;
}

}  // namespace

SmgrClient::SmgrClient(SmgrListener* listener) : mListener(listener) {}

SmgrClient::~SmgrClient() {
    mStop = true;
    if (mThread.joinable()) mThread.join();
    closeSocket();
}

void SmgrClient::start() {
    mThread = std::thread([this] { run(); });
}

void SmgrClient::sleepMs(int ms) {
    for (int i = 0; i < ms && !mStop; i += 100) usleep(100 * 1000);
}

void SmgrClient::run() {
    while (!mStop) {
        if (!openSocket()) {
            sleepMs(kSocketRetryMs);
            continue;
        }
        serve();
        closeSocket();
        sleepMs(500);
    }
}

// New socket + name service lookup. The lookup stays registered with the QRTR name service for
// the life of the socket, so a service that appears later is announced to us (NEW_SERVER) and a
// service that goes away is reported too (DEL_SERVER).
bool SmgrClient::openSocket() {
    int fd = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        ALOGE("AF_QIPCRTR socket: %s", strerror(errno));
        return false;
    }
    struct sockaddr_qrtr sq = {};
    socklen_t sl = sizeof(sq);
    if (getsockname(fd, reinterpret_cast<struct sockaddr*>(&sq), &sl) < 0) {
        ALOGE("getsockname: %s", strerror(errno));
        close(fd);
        return false;
    }
    struct qrtr_ctrl_pkt pkt = {};
    pkt.cmd = QRTR_TYPE_NEW_LOOKUP;
    pkt.server.service = kSmgrService;
    pkt.server.instance = 0;  // any; the version is checked on the answers
    sq.sq_port = QRTR_PORT_CTRL;
    if (sendto(fd, &pkt, sizeof(pkt), 0, reinterpret_cast<struct sockaddr*>(&sq), sizeof(sq)) < 0) {
        ALOGE("service lookup: %s", strerror(errno));
        close(fd);
        return false;
    }
    std::lock_guard<std::mutex> lock(mLock);
    mFd = fd;
    mConnected = false;
    return true;
}

void SmgrClient::closeSocket() {
    std::lock_guard<std::mutex> lock(mLock);
    if (mFd >= 0) close(mFd);
    mFd = -1;
    mConnected = false;
}

// Reads the socket until it has to be replaced.
void SmgrClient::serve() {
    const int fd = mFd;
    const int64_t openedMs = ::android::uptimeMillis();
    int64_t lastPingMs = 0;
    uint8_t buf[4096];

    mLastActivityMs = openedMs;
    while (!mStop) {
        struct pollfd pfd = {fd, POLLIN, 0};
        int r = poll(&pfd, 1, 1000);
        if (r < 0) {
            if (errno == EINTR) continue;
            ALOGE("poll: %s", strerror(errno));
            return;
        }
        if (r == 0) {
            const int64_t now = ::android::uptimeMillis();
            std::lock_guard<std::mutex> lock(mLock);
            if (!mConnected) {
                if (now - openedMs >= kLookupRetryMs) {
                    if (!mLoggedMissing) {
                        ALOGW("SMGR service %u v%u not announced yet, retrying in the background",
                              kSmgrService, kSmgrVersion);
                        mLoggedMissing = true;
                    }
                    return;
                }
            } else if (!mReports.empty()) {
                const int64_t idle = now - mLastActivityMs;
                if (idle >= kSilenceMs) {
                    ALOGW("nothing from the SMGR for %lld ms with %zu report(s), reconnecting",
                          static_cast<long long>(idle), mReports.size());
                    return;
                }
                if (idle >= kPingAfterMs && now - lastPingMs >= kPingAfterMs) {
                    lastPingMs = now;
                    sendRequest(kMsgAllSensorInfo, nullptr, 0);
                }
            }
            continue;
        }

        struct sockaddr_qrtr from = {};
        socklen_t sl = sizeof(from);
        ssize_t n = recvfrom(fd, buf, sizeof(buf), 0, reinterpret_cast<struct sockaddr*>(&from), &sl);
        const int64_t rxTimeNs = ::android::elapsedRealtimeNano();
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN) continue;
            ALOGW("recvfrom: %s, reconnecting", strerror(errno));
            return;
        }
        if (from.sq_port == QRTR_PORT_CTRL) {
            if (!handleCtrl(buf, n)) return;
            continue;
        }
        {
            std::lock_guard<std::mutex> lock(mLock);
            if (!mConnected || from.sq_node != mNode || from.sq_port != mPort) continue;
        }
        mLastActivityMs = ::android::uptimeMillis();
        handleQmi(buf, n, rxTimeNs);
    }
}

// Name service notification. Returns false when the socket has to be replaced.
bool SmgrClient::handleCtrl(const uint8_t* buf, size_t len) {
    struct qrtr_ctrl_pkt pkt;
    if (len < sizeof(pkt)) return true;
    memcpy(&pkt, buf, sizeof(pkt));

    std::lock_guard<std::mutex> lock(mLock);
    if (pkt.cmd == QRTR_TYPE_NEW_SERVER) {
        // The lookup also lists entries with other versions (version 0 was seen); the end of the
        // list is an all-zero entry.
        if (mConnected || pkt.server.service != kSmgrService ||
            (pkt.server.instance & 0xff) != kSmgrVersion) {
            return true;
        }
        mNode = pkt.server.node;
        mPort = pkt.server.port;
        mConnected = true;
        mLoggedMissing = false;
        mLastActivityMs = ::android::uptimeMillis();
        ALOGI("SMGR service at node %u port %u, %zu report(s) to add", mNode, mPort,
              mReports.size());
        for (uint8_t id : kSmgrSensorIds) {
            const uint8_t tlv[] = {0x01, 0x01, 0x00, id};
            sendRequest(kMsgSingleSensorInfo, tlv, sizeof(tlv));
        }
        for (const auto& [reportId, report] : mReports) sendAdd(reportId, report);
    } else if (pkt.cmd == QRTR_TYPE_DEL_SERVER) {
        if (mConnected && pkt.server.node == mNode && pkt.server.port == mPort) {
            ALOGW("SMGR service went away (ADSP restart?), looking it up again");
            return false;
        }
    }
    return true;
}

bool SmgrClient::sendRequest(uint16_t msgId, const uint8_t* tlvs, size_t len) {
    uint8_t buf[kQmiHeader + 64];
    if (mFd < 0 || !mConnected || len > sizeof(buf) - kQmiHeader) return false;

    const uint16_t txn = ++mTxn;
    buf[0] = kQmiRequest;
    buf[1] = txn & 0xff;
    buf[2] = txn >> 8;
    buf[3] = msgId & 0xff;
    buf[4] = msgId >> 8;
    buf[5] = len & 0xff;
    buf[6] = len >> 8;
    if (len) memcpy(buf + kQmiHeader, tlvs, len);

    struct sockaddr_qrtr to = {};
    to.sq_family = AF_QIPCRTR;
    to.sq_node = mNode;
    to.sq_port = mPort;
    if (sendto(mFd, buf, kQmiHeader + len, 0, reinterpret_cast<struct sockaddr*>(&to), sizeof(to)) <
        0) {
        // The reader thread notices a dead service (DEL_SERVER or silence) and starts over.
        ALOGW("request 0x%02x: %s", msgId, strerror(errno));
        return false;
    }
    return true;
}

void SmgrClient::sendAdd(uint8_t reportId, const Report& r) {
    const uint8_t tlvs[] = {
            0x01, 0x01, 0x00, reportId,
            0x02, 0x01, 0x00, 0x01,  // add
            // report rate = sampling rate (Hz, Q16): no batching on the ADSP
            0x03, 0x04, 0x00, 0x00, 0x00, static_cast<uint8_t>(r.rateHz & 0xff),
            static_cast<uint8_t>(r.rateHz >> 8),
            0x04, 0x09, 0x00, 0x01, r.sensorId, r.dataType, 0x03, 0x00,
            static_cast<uint8_t>(r.rateHz & 0xff), static_cast<uint8_t>(r.rateHz >> 8), 0x01, 0x00,
    };
    ALOGD("report %u: add sensor %u/%u at %u Hz", reportId, r.sensorId, r.dataType, r.rateHz);
    sendRequest(kMsgBuffering, tlvs, sizeof(tlvs));
    mLastActivityMs = ::android::uptimeMillis();
}

void SmgrClient::sendDelete(uint8_t reportId) {
    // Same layout as the reference driver's delete: rate 0, empty item list.
    const uint8_t tlvs[] = {
            0x01, 0x01, 0x00, reportId,
            0x02, 0x01, 0x00, 0x02,  // delete
            0x03, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x04, 0x01, 0x00, 0x00,
    };
    ALOGD("report %u: delete", reportId);
    sendRequest(kMsgBuffering, tlvs, sizeof(tlvs));
}

void SmgrClient::setReport(uint8_t reportId, uint8_t sensorId, uint8_t dataType, uint16_t rateHz) {
    std::lock_guard<std::mutex> lock(mLock);
    auto max = mMaxRate.find(sensorId << 8 | dataType);
    if (max != mMaxRate.end() && max->second && rateHz > max->second) rateHz = max->second;
    if (rateHz < 1) rateHz = 1;

    auto it = mReports.find(reportId);
    if (it != mReports.end()) {
        if (it->second.sensorId == sensorId && it->second.dataType == dataType &&
            it->second.rateHz == rateHz) {
            return;
        }
        if (mConnected) sendDelete(reportId);
    }
    const Report report = {sensorId, dataType, rateHz};
    mReports[reportId] = report;
    if (mConnected) sendAdd(reportId, report);
}

void SmgrClient::clearReport(uint8_t reportId) {
    std::lock_guard<std::mutex> lock(mLock);
    if (mReports.erase(reportId) && mConnected) sendDelete(reportId);
}

void SmgrClient::handleQmi(const uint8_t* buf, size_t len, int64_t rxTimeNs) {
    if (len < kQmiHeader) return;
    const uint8_t type = buf[0];
    const uint16_t msg = get16(buf + 3);
    size_t blen = get16(buf + 5);
    if (blen > len - kQmiHeader) blen = len - kQmiHeader;
    const uint8_t* body = buf + kQmiHeader;

    if (type == kQmiIndication) {
        if (msg == kMsgBufferingInd) handleIndication(body, blen, rxTimeNs);
        return;
    }
    if (type != kQmiResponse) return;

    size_t l = 0;
    const uint8_t* res = tlvFind(body, blen, 0x02, &l);
    const bool failed = res && l >= 2 && (res[0] || res[1]);
    if (failed) ALOGW("request 0x%02x failed: result %u error %u", msg, res[0], res[1]);

    if (msg == kMsgBuffering) {
        const uint8_t* id = tlvFind(body, blen, 0x10, &l);
        const int reportId = id && l >= 1 ? id[0] : -1;
        const uint8_t* ack = tlvFind(body, blen, 0x11, &l);
        const int ackValue = ack && l >= 1 ? ack[0] : -1;
        // 1 was seen for an accepted add; anything else is logged for the bring-up.
        if (ackValue != 1) {
            ALOGI("report %d: ack %d", reportId, ackValue);
        } else {
            ALOGV("report %d: ack %d", reportId, ackValue);
        }
    } else if (msg == kMsgSingleSensorInfo && !failed) {
        handleInfo(body, blen);
    }
}

// Single sensor info: logged, and the maximum rates limit later report requests.
void SmgrClient::handleInfo(const uint8_t* tlvs, size_t len) {
    size_t l = 0;
    const uint8_t* p = tlvFind(tlvs, len, 0x03, &l);
    if (!p || l < 1) return;
    const uint8_t* end = p + l;
    const unsigned count = *p++;

    for (unsigned i = 0; i < count; i++) {
        if (end - p < 3) return;
        const uint8_t sensorId = p[0], dataType = p[1];
        size_t n = p[2];
        p += 3;
        if (static_cast<size_t>(end - p) < n + 1) return;
        const std::string name(reinterpret_cast<const char*>(p), n);
        p += n;
        n = *p++;
        if (static_cast<size_t>(end - p) < n + 18) return;
        const std::string vendor(reinterpret_cast<const char*>(p), n);
        p += n;
        const uint32_t version = get32(p);
        const uint16_t maxRate = get16(p + 4), idlePower = get16(p + 6), maxPower = get16(p + 8);
        const uint32_t range = get32(p + 10), resolution = get32(p + 14);
        p += 18;
        ALOGI("SMGR sensor %u/%u: \"%s\" (%s) version 0x%x, max %u Hz, power %u/%u uA, "
              "range %.4f, resolution %.6f",
              sensorId, dataType, name.c_str(), vendor.c_str(), version, maxRate, idlePower,
              maxPower, range / 65536.0, resolution / 65536.0);
        std::lock_guard<std::mutex> lock(mLock);
        mMaxRate[sensorId << 8 | dataType] = maxRate;
    }
}

void SmgrClient::handleIndication(const uint8_t* tlvs, size_t len, int64_t rxTimeNs) {
    constexpr size_t kMetaSize = 12, kSampleSize = 16, kMaxSamples = 255;
    size_t ml = 0, sl = 0;
    const uint8_t* meta = tlvFind(tlvs, len, 0x02, &ml);
    const uint8_t* data = tlvFind(tlvs, len, 0x03, &sl);
    if (!meta || !data || ml < 1 || sl < 1) return;

    const size_t metaCount = meta[0], sampleCount = data[0];
    if (ml < 1 + metaCount * kMetaSize || sl < 1 + sampleCount * kSampleSize) {
        ALOGW("short buffering indication (%zu/%zu bytes for %zu/%zu entries)", ml, sl, metaCount,
              sampleCount);
        return;
    }

    SmgrSample samples[kMaxSamples];
    for (size_t i = 0; i < sampleCount; i++) {
        const uint8_t* s = data + 1 + i * kSampleSize;
        samples[i].v[0] = static_cast<int32_t>(get32(s));
        samples[i].v[1] = static_cast<int32_t>(get32(s + 4));
        samples[i].v[2] = static_cast<int32_t>(get32(s + 8));
        samples[i].tsOffsetTicks = get16(s + 12);
        samples[i].flags = s[14];
        samples[i].quality = s[15];
    }
    for (size_t i = 0; i < metaCount; i++) {
        const uint8_t* m = meta + 1 + i * kMetaSize;
        const size_t first = m[2], count = m[3];
        if (!count || first + count > sampleCount) continue;
        mListener->onSmgrSamples(m[0], m[1], samples + first, count, rxTimeNs);
    }
}

}  // namespace ef60
