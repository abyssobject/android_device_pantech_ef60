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

// EF60: QMI LOC over QRTR instead of the emulator's qemud pipe (see GnssHwConn.h).

#include <log/log.h>
#include <poll.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <future>

#include <android-base/file.h>

#include "GnssHwConn.h"
#include "GnssHwListener.h"

#ifndef AF_QIPCRTR
#define AF_QIPCRTR 42
#endif

namespace aidl {
namespace android {
namespace hardware {
namespace gnss {
namespace implementation {
namespace {

struct sockaddr_qrtr {
    unsigned short sq_family;
    uint32_t sq_node;
    uint32_t sq_port;
};

struct qrtr_ctrl_pkt {
    uint32_t cmd;
    struct {
        uint32_t service;
        uint32_t instance;
        uint32_t node;
        uint32_t port;
    } server;
} __attribute__((packed));

constexpr uint32_t kQrtrPortCtrl = 0xfffffffeu;
constexpr uint32_t kQrtrNewServer = 4;
constexpr uint32_t kQrtrNewLookup = 10;

constexpr uint32_t kLocService = 16;
constexpr uint16_t kLocRegEvents = 0x0021;
constexpr uint16_t kLocStart = 0x0022;
constexpr uint16_t kLocStop = 0x0023;
constexpr uint16_t kLocEventNmea = 0x0026;
constexpr uint64_t kEventMaskNmea = 0x4;

constexpr uint8_t kQmiRequest = 0;
constexpr uint8_t kQmiResponse = 2;
constexpr uint8_t kQmiIndication = 4;
constexpr size_t kQmiHeader = 7;  // type, transaction (2), message (2), length (2)

constexpr uint8_t kSessionId = 1;
constexpr char kCmdQuit = 'q';

int64_t nowMs() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
}

size_t tlvAdd(uint8_t* p, uint8_t type, const void* value, size_t len) {
    p[0] = type;
    p[1] = len & 0xff;
    p[2] = len >> 8;
    memcpy(p + 3, value, len);
    return 3 + len;
}

const uint8_t* tlvFind(const uint8_t* b, size_t n, uint8_t type, size_t* len) {
    for (size_t o = 0; o + 3 <= n;) {
        const size_t l = b[o + 1] | b[o + 2] << 8;
        if (o + 3 + l > n) break;
        if (b[o] == type) {
            *len = l;
            return b + o + 3;
        }
        o += 3 + l;
    }
    return nullptr;
}

void workerThread(const int qrtrFd, const int threadsFd, GnssHwListener& listener) {
    while (true) {
        struct pollfd fds[2] = {{.fd = qrtrFd, .events = POLLIN, .revents = 0},
                                {.fd = threadsFd, .events = POLLIN, .revents = 0}};
        if (TEMP_FAILURE_RETRY(poll(fds, 2, 60000)) < 0) {
            ALOGE("%s: poll failed: %s", __func__, strerror(errno));
            continue;
        }
        if (fds[1].revents) return;  // quit, or the other end is gone
        if (!(fds[0].revents & POLLIN)) continue;

        uint8_t buf[4096];
        struct sockaddr_qrtr from;
        socklen_t fromLen = sizeof(from);
        const ssize_t n = TEMP_FAILURE_RETRY(recvfrom(qrtrFd, buf, sizeof(buf), MSG_DONTWAIT,
                                                      (struct sockaddr*)&from, &fromLen));
        if (n < static_cast<ssize_t>(kQmiHeader) || from.sq_port == kQrtrPortCtrl) continue;
        if (buf[0] != kQmiIndication || (buf[3] | buf[4] << 8) != kLocEventNmea) continue;
        size_t len = 0;
        const uint8_t* nmea = tlvFind(buf + kQmiHeader, n - kQmiHeader, 0x01, &len);
        if (!nmea || len == 0) continue;
        // one sentence per indication; the parser wants it terminated
        listener.consume(reinterpret_cast<const char*>(nmea), len);
        if (nmea[len - 1] != '\n') listener.consume("\r\n", 2);
    }
}

}  // namespace

bool GnssHwConn::findService() {
    struct sockaddr_qrtr self = {AF_QIPCRTR, 0, 0};
    socklen_t selfLen = sizeof(self);
    if (getsockname(mQrtrFd.get(), (struct sockaddr*)&self, &selfLen) < 0) return false;

    struct qrtr_ctrl_pkt pkt = {};
    pkt.cmd = kQrtrNewLookup;
    pkt.server.service = kLocService;
    self.sq_port = kQrtrPortCtrl;
    if (sendto(mQrtrFd.get(), &pkt, sizeof(pkt), 0, (struct sockaddr*)&self, sizeof(self)) < 0) {
        return false;
    }
    bool found = false;
    const int64_t end = nowMs() + 2000;
    while (nowMs() < end) {
        struct pollfd p = {.fd = mQrtrFd.get(), .events = POLLIN, .revents = 0};
        if (poll(&p, 1, end - nowMs()) <= 0) break;
        const ssize_t n = recv(mQrtrFd.get(), &pkt, sizeof(pkt), 0);
        if (n < static_cast<ssize_t>(sizeof(pkt)) || pkt.cmd != kQrtrNewServer) continue;
        if (!pkt.server.service && !pkt.server.node && !pkt.server.port) break;  // end of list
        if (pkt.server.service == kLocService && !found) {
            mNode = pkt.server.node;
            mPort = pkt.server.port;
            found = true;
        }
    }
    return found;
}

/* One request; returns the QMI error code, 0 on success, -1 without an answer. */
int GnssHwConn::request(uint16_t msg, const uint8_t* tlv, size_t tlvLen) {
    uint8_t frame[128];
    if (tlvLen > sizeof(frame) - kQmiHeader) return -1;
    const uint16_t id = mTransaction++;
    frame[0] = kQmiRequest;
    frame[1] = id & 0xff;
    frame[2] = id >> 8;
    frame[3] = msg & 0xff;
    frame[4] = msg >> 8;
    frame[5] = tlvLen & 0xff;
    frame[6] = tlvLen >> 8;
    memcpy(frame + kQmiHeader, tlv, tlvLen);
    struct sockaddr_qrtr to = {AF_QIPCRTR, mNode, mPort};
    if (sendto(mQrtrFd.get(), frame, kQmiHeader + tlvLen, 0, (struct sockaddr*)&to, sizeof(to)) < 0) {
        return -1;
    }
    const int64_t end = nowMs() + 4000;
    while (nowMs() < end) {
        struct pollfd p = {.fd = mQrtrFd.get(), .events = POLLIN, .revents = 0};
        if (poll(&p, 1, end - nowMs()) <= 0) break;
        uint8_t buf[4096];
        const ssize_t n = recv(mQrtrFd.get(), buf, sizeof(buf), 0);
        if (n < static_cast<ssize_t>(kQmiHeader) || buf[0] != kQmiResponse) continue;
        if ((buf[1] | buf[2] << 8) != id || (buf[3] | buf[4] << 8) != msg) continue;
        size_t len = 0;
        const uint8_t* result = tlvFind(buf + kQmiHeader, n - kQmiHeader, 0x02, &len);
        if (!result || len < 4) return -1;
        return (result[0] | result[1] << 8) ? (result[2] | result[3] << 8) : 0;
    }
    return -1;
}

GnssHwConn::GnssHwConn(IDataSink& sink) {
    mQrtrFd.reset(socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_CLOEXEC, 0));
    if (!mQrtrFd.ok() || !findService()) {
        ALOGE("%s: no location service on QRTR (is the modem running?)", __func__);
        mQrtrFd.reset();
        return;
    }

    uint8_t tlv[64];
    size_t n = tlvAdd(tlv, 0x01, &kEventMaskNmea, sizeof(kEventMaskNmea));
    int error = request(kLocRegEvents, tlv, n);
    if (error != 0) ALOGW("%s: registering for NMEA events: QMI result %d", __func__, error);

    // periodic fixes, intermediate reports on, one report per second
    const uint32_t periodic = 1, intermediate = 1, intervalMs = 1000;
    n = tlvAdd(tlv, 0x01, &kSessionId, 1);
    n += tlvAdd(tlv + n, 0x10, &periodic, 4);
    n += tlvAdd(tlv + n, 0x12, &intermediate, 4);
    n += tlvAdd(tlv + n, 0x13, &intervalMs, 4);
    error = request(kLocStart, tlv, n);
    if (error != 0) {
        ALOGE("%s: starting the location session: QMI result %d", __func__, error);
        mQrtrFd.reset();
        return;
    }
    mStarted = true;

    unique_fd threadsFd;
    if (!::android::base::Socketpair(AF_LOCAL, SOCK_STREAM, 0, &mCallersFd, &threadsFd)) {
        ALOGE("%s: Socketpair failed", __func__);
        return;
    }

    std::promise<void> isReadyPromise;
    const int qrtrFd = mQrtrFd.get();
    mThread = std::thread([qrtrFd, threadsFd = std::move(threadsFd), &sink, &isReadyPromise]() {
        GnssHwListener listener(sink);
        isReadyPromise.set_value();
        workerThread(qrtrFd, threadsFd.get(), listener);
    });
    isReadyPromise.get_future().wait();
    ALOGI("%s: location session started", __func__);
}

GnssHwConn::~GnssHwConn() {
    if (mThread.joinable()) {
        TEMP_FAILURE_RETRY(write(mCallersFd.get(), &kCmdQuit, 1));
        mThread.join();
    }
    if (mStarted) {
        uint8_t tlv[8];
        const size_t n = tlvAdd(tlv, 0x01, &kSessionId, 1);
        const int error = request(kLocStop, tlv, n);
        ALOGI("%s: location session stopped (QMI result %d)", __func__, error);
    }
}

bool GnssHwConn::ok() const {
    return mThread.joinable();
}

}  // namespace implementation
}  // namespace gnss
}  // namespace hardware
}  // namespace android
}  // namespace aidl
