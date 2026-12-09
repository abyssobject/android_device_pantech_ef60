/*
 * Copyright (C) 2026 The LineageOS Project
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
#include <poll.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>

#include <algorithm>

#include <android-base/unique_fd.h>

#include "QmiLocInject.h"

#ifndef AF_QIPCRTR
#define AF_QIPCRTR 42
#endif

namespace aidl {
namespace android {
namespace hardware {
namespace gnss {
namespace implementation {
namespace {

using ::android::base::unique_fd;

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
// QMI LOC v02 messages (request, response and indication share the id)
constexpr uint16_t kLocInjectPredictedOrbits = 0x0035;
constexpr uint16_t kLocGetPredictedOrbitsValidity = 0x0037;
constexpr uint16_t kLocInjectUtcTime = 0x0038;

constexpr uint8_t kQmiRequest = 0;
constexpr uint8_t kQmiResponse = 2;
constexpr uint8_t kQmiIndication = 4;
constexpr size_t kQmiHeader = 7;  // type, transaction (2), message (2), length (2)

constexpr size_t kXtraPart = 1024;    // QMI_LOC_MAX_PREDICTED_ORBITS_PART_LEN_V02
constexpr uint32_t kFormatXtra = 0;   // eQMI_LOC_PREDICTED_ORBITS_XTRA_V02
constexpr int kAnswerMs = 5000;

int64_t nowMs() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
}

void tlvAdd(std::vector<uint8_t>& b, uint8_t type, const void* value, size_t len) {
    b.push_back(type);
    b.push_back(len & 0xff);
    b.push_back(len >> 8);
    const uint8_t* v = static_cast<const uint8_t*>(value);
    b.insert(b.end(), v, v + len);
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

class LocClient {
public:
    bool open() {
        mFd.reset(socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_CLOEXEC, 0));
        if (!mFd.ok()) return false;
        struct sockaddr_qrtr self = {AF_QIPCRTR, 0, 0};
        socklen_t selfLen = sizeof(self);
        if (getsockname(mFd.get(), (struct sockaddr*)&self, &selfLen) < 0) return false;
        struct qrtr_ctrl_pkt pkt = {};
        pkt.cmd = kQrtrNewLookup;
        pkt.server.service = kLocService;
        self.sq_port = kQrtrPortCtrl;
        if (sendto(mFd.get(), &pkt, sizeof(pkt), 0, (struct sockaddr*)&self, sizeof(self)) < 0) {
            return false;
        }
        bool found = false;
        const int64_t end = nowMs() + 2000;
        while (nowMs() < end) {
            struct pollfd p = {.fd = mFd.get(), .events = POLLIN, .revents = 0};
            if (poll(&p, 1, end - nowMs()) <= 0) break;
            const ssize_t n = recv(mFd.get(), &pkt, sizeof(pkt), 0);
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

    /*
     * One request and its indication (the engine's real answer). Returns the indication's status
     * (TLV 0x01, 0 = success), or the QMI error of the response, or -1 without an answer.
     * The indication's TLVs are left in mInd.
     */
    int call(uint16_t msg, const std::vector<uint8_t>& tlv) {
        const uint16_t id = mTransaction++;
        std::vector<uint8_t> frame = {kQmiRequest, static_cast<uint8_t>(id & 0xff),
                                      static_cast<uint8_t>(id >> 8), static_cast<uint8_t>(msg & 0xff),
                                      static_cast<uint8_t>(msg >> 8),
                                      static_cast<uint8_t>(tlv.size() & 0xff),
                                      static_cast<uint8_t>(tlv.size() >> 8)};
        frame.insert(frame.end(), tlv.begin(), tlv.end());
        struct sockaddr_qrtr to = {AF_QIPCRTR, mNode, mPort};
        if (sendto(mFd.get(), frame.data(), frame.size(), 0, (struct sockaddr*)&to, sizeof(to)) < 0) {
            return -1;
        }
        bool responded = false;
        const int64_t end = nowMs() + kAnswerMs;
        while (nowMs() < end) {
            struct pollfd p = {.fd = mFd.get(), .events = POLLIN, .revents = 0};
            if (poll(&p, 1, end - nowMs()) <= 0) break;
            uint8_t buf[4096];
            struct sockaddr_qrtr from;
            socklen_t fromLen = sizeof(from);
            const ssize_t n = recvfrom(mFd.get(), buf, sizeof(buf), 0, (struct sockaddr*)&from,
                                       &fromLen);
            if (n < static_cast<ssize_t>(kQmiHeader) || from.sq_port == kQrtrPortCtrl) continue;
            if ((buf[3] | buf[4] << 8) != msg) continue;
            if (buf[0] == kQmiResponse && (buf[1] | buf[2] << 8) == id) {
                size_t len = 0;
                const uint8_t* r = tlvFind(buf + kQmiHeader, n - kQmiHeader, 0x02, &len);
                if (!r || len < 4) return -1;
                if (r[0] | r[1] << 8) return r[2] | r[3] << 8;  // rejected, no indication follows
                responded = true;
            } else if (buf[0] == kQmiIndication && responded) {
                mInd.assign(buf + kQmiHeader, buf + n);
                size_t len = 0;
                const uint8_t* s = tlvFind(mInd.data(), mInd.size(), 0x01, &len);
                if (!s || len < 4) return -1;
                return s[0] | s[1] << 8 | s[2] << 16 | s[3] << 24;
            }
        }
        return -1;
    }

    std::vector<uint8_t> mInd;

private:
    unique_fd mFd;
    uint32_t mNode = 0;
    uint32_t mPort = 0;
    uint16_t mTransaction = 1;
};

}  // namespace

bool qmiLocInjectXtra(const std::vector<uint8_t>& data) {
    LocClient c;
    if (data.empty() || !c.open()) {
        ALOGE("%s: no location service on QRTR (or no data)", __func__);
        return false;
    }
    const uint32_t total = data.size();
    const uint16_t parts = (data.size() + kXtraPart - 1) / kXtraPart;
    for (uint16_t part = 1; part <= parts; ++part) {
        const size_t off = (part - 1) * kXtraPart;
        const uint16_t len = std::min(kXtraPart, data.size() - off);
        std::vector<uint8_t> tlv;
        tlvAdd(tlv, 0x01, &total, 4);
        tlvAdd(tlv, 0x02, &parts, 2);
        tlvAdd(tlv, 0x03, &part, 2);
        std::vector<uint8_t> partData(2 + len);  // variable array: 16-bit count, then the bytes
        partData[0] = len & 0xff;
        partData[1] = len >> 8;
        memcpy(partData.data() + 2, data.data() + off, len);
        tlvAdd(tlv, 0x04, partData.data(), partData.size());
        tlvAdd(tlv, 0x10, &kFormatXtra, 4);
        const int status = c.call(kLocInjectPredictedOrbits, tlv);
        if (status != 0) {
            ALOGE("%s: part %u/%u of %u bytes: status %d", __func__, part, parts, total, status);
            return false;
        }
    }
    // what the engine now holds: validity start (UTC) and duration
    const int status = c.call(kLocGetPredictedOrbitsValidity, {});
    size_t len = 0;
    const uint8_t* v = tlvFind(c.mInd.data(), c.mInd.size(), 0x10, &len);
    if (status == 0 && v && len >= 10) {
        uint64_t start;
        memcpy(&start, v, 8);
        ALOGI("%s: %u bytes in %u parts accepted, valid from %llu for %u h", __func__, total, parts,
              static_cast<unsigned long long>(start), v[8] | v[9] << 8);
    } else {
        ALOGI("%s: %u bytes in %u parts accepted (validity query: status %d)", __func__, total,
              parts, status);
    }
    return true;
}

bool qmiLocInjectUtcTime(uint64_t utcMs, uint32_t uncertaintyMs) {
    LocClient c;
    if (!c.open()) {
        ALOGE("%s: no location service on QRTR", __func__);
        return false;
    }
    std::vector<uint8_t> tlv;
    tlvAdd(tlv, 0x01, &utcMs, 8);
    tlvAdd(tlv, 0x02, &uncertaintyMs, 4);
    const int status = c.call(kLocInjectUtcTime, tlv);
    if (status != 0) {
        ALOGE("%s: status %d", __func__, status);
        return false;
    }
    ALOGI("%s: %llu ms (+/- %u ms) accepted", __func__, static_cast<unsigned long long>(utcMs),
          uncertaintyMs);
    return true;
}

void qmiLocLogEngineConfig() {
    LocClient c;
    if (!c.open()) {
        ALOGE("%s: no location service on QRTR", __func__);
        return;
    }
    // read only: what the engine holds (the HAL does not set it; the stock libloc sets the
    // operation mode before every session). Measured 2026-12-10: 4, answered within 1 ms.
    // The engine lock (0x003B) answers "status 4" during a session and the low power mode
    // (0x0041) not at all (5 s timeout, which delayed the start): neither is asked here.
    static const struct {
        uint16_t msg;
        const char* name;
    } kQueries[] = {
            {0x004B, "operation mode (1 default, 2 MSB, 3 MSA, 4 standalone, 5 cell id)"},
    };
    for (const auto& q : kQueries) {
        const int status = c.call(q.msg, {});
        size_t len = 0;
        const uint8_t* v = tlvFind(c.mInd.data(), c.mInd.size(), 0x10, &len);
        if (status == 0 && v && len >= 1) {
            uint32_t value = 0;
            memcpy(&value, v, std::min<size_t>(len, 4));
            ALOGI("engine config: %s = %u", q.name, value);
        } else {
            ALOGI("engine config: %s: status %d, value %s", q.name, status,
                  v ? "short" : "absent");
        }
    }
}

}  // namespace implementation
}  // namespace gnss
}  // namespace hardware
}  // namespace android
}  // namespace aidl
