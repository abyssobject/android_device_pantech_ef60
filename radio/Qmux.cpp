/*
 * SPDX-License-Identifier: Apache-2.0
 */
#include "Qmux.h"

#include <android-base/logging.h>

#include <chrono>
#include <cstring>

#include <fcntl.h>
#include <unistd.h>

namespace android::hardware::radio::ef60::qmi {

namespace {
constexpr uint8_t kQmuxMarker = 0x01;
constexpr uint8_t kFlagCtlResponse = 0x01;
constexpr uint8_t kFlagCtlIndication = 0x02;
constexpr uint8_t kFlagResponse = 0x02;
constexpr uint8_t kFlagIndication = 0x04;
constexpr uint16_t kCtlGetClientId = 0x0022;
constexpr uint8_t kTlvResult = 0x02;
}  // namespace

Tlvs& Tlvs::add(uint8_t type, const void* value, size_t len) {
    const auto* p = static_cast<const uint8_t*>(value);
    mData.push_back(type);
    mData.push_back(len & 0xff);
    mData.push_back(len >> 8);
    mData.insert(mData.end(), p, p + len);
    return *this;
}

Tlvs& Tlvs::u32(uint8_t type, uint32_t value) {
    const uint8_t b[] = {static_cast<uint8_t>(value), static_cast<uint8_t>(value >> 8),
                         static_cast<uint8_t>(value >> 16), static_cast<uint8_t>(value >> 24)};
    return add(type, b, sizeof(b));
}

std::optional<Bytes> Tlvs::find(uint8_t type) const {
    for (size_t o = 0; o + 3 <= mData.size();) {
        const size_t len = mData[o + 1] | mData[o + 2] << 8;
        if (o + 3 + len > mData.size()) break;
        if (mData[o] == type) return Bytes(mData.begin() + o + 3, mData.begin() + o + 3 + len);
        o += 3 + len;
    }
    return std::nullopt;
}

std::optional<std::string> Tlvs::string(uint8_t type) const {
    const auto v = find(type);
    if (!v) return std::nullopt;
    return std::string(v->begin(), v->end());
}

std::optional<uint8_t> Tlvs::u8(uint8_t type) const {
    const auto v = find(type);
    if (!v || v->empty()) return std::nullopt;
    return (*v)[0];
}

bool Qmux::start(const std::string& path, IndicationCallback onIndication,
                 std::function<void()> onDisconnect) {
    mFd = open(path.c_str(), O_RDWR | O_CLOEXEC);
    if (mFd < 0) {
        PLOG(ERROR) << "Cannot open " << path;
        return false;
    }
    mOnIndication = std::move(onIndication);
    mOnDisconnect = std::move(onDisconnect);
    mConnected = true;
    mReader = std::thread([this] { readerLoop(); });
    return true;
}

void Qmux::readerLoop() {
    uint8_t buf[4096];
    for (;;) {
        const ssize_t n = TEMP_FAILURE_RETRY(read(mFd, buf, sizeof(buf)));
        if (n <= 0) {
            PLOG(ERROR) << "QMUX port closed (read returned " << n << ")";
            break;
        }
        // I/F type, length (2), control flags, service, client id, then the service message
        if (n < 12 || buf[0] != kQmuxMarker) continue;
        const uint8_t svc = buf[4];
        size_t o = 6;
        const uint8_t flags = buf[o++];
        uint16_t transaction = buf[o++];
        if (svc != CTL) transaction |= buf[o++] << 8;
        if (o + 4 > static_cast<size_t>(n)) continue;
        const uint16_t msg = buf[o] | buf[o + 1] << 8;
        const size_t len = buf[o + 2] | buf[o + 3] << 8;
        o += 4;
        if (o + len > static_cast<size_t>(n)) continue;
        Bytes tlvs(buf + o, buf + o + len);

        const bool response = svc == CTL ? flags == kFlagCtlResponse : flags == kFlagResponse;
        const bool indication = svc == CTL ? flags == kFlagCtlIndication : flags == kFlagIndication;
        if (response) {
            std::lock_guard lock(mLock);
            const auto it = mPending.find(svc << 16 | transaction);
            if (it == mPending.end()) continue;
            it->second->tlvs = std::move(tlvs);
            it->second->done = true;
            mResponse.notify_all();
        } else if (indication && mOnIndication) {
            mOnIndication(svc, buf[5], msg, Tlvs(std::move(tlvs)));
        }
    }
    mConnected = false;
    {
        std::lock_guard lock(mLock);
        mResponse.notify_all();
    }
    if (mOnDisconnect) mOnDisconnect();
}

std::optional<Bytes> Qmux::transact(uint8_t svc, uint8_t cid, uint16_t msg, const Bytes& tlvs,
                                    int timeoutMs) {
    std::unique_lock lock(mLock);
    if (!mConnected) return std::nullopt;

    uint16_t transaction = mNextTransaction++;
    if (svc == CTL) transaction &= 0xff;
    if (transaction == 0) transaction = mNextTransaction++;

    Bytes frame = {kQmuxMarker, 0, 0, 0x00 /* from the control point */, svc, cid, 0x00 /* request */};
    frame.push_back(transaction & 0xff);
    if (svc != CTL) frame.push_back(transaction >> 8);
    frame.push_back(msg & 0xff);
    frame.push_back(msg >> 8);
    frame.push_back(tlvs.size() & 0xff);
    frame.push_back(tlvs.size() >> 8);
    frame.insert(frame.end(), tlvs.begin(), tlvs.end());
    frame[1] = (frame.size() - 1) & 0xff;
    frame[2] = (frame.size() - 1) >> 8;

    const uint32_t key = svc << 16 | transaction;
    const auto pending = std::make_shared<Pending>();
    mPending[key] = pending;
    if (TEMP_FAILURE_RETRY(write(mFd, frame.data(), frame.size())) !=
        static_cast<ssize_t>(frame.size())) {
        PLOG(ERROR) << "QMUX write failed";
        mPending.erase(key);
        return std::nullopt;
    }
    const bool answered = mResponse.wait_for(lock, std::chrono::milliseconds(timeoutMs),
                                             [&] { return pending->done || !mConnected; });
    mPending.erase(key);
    if (!answered || !pending->done) {
        LOG(WARNING) << "No QMI response: service " << static_cast<int>(svc) << " message 0x"
                     << std::hex << msg;
        return std::nullopt;
    }
    return pending->tlvs;
}

int Qmux::clientId(uint8_t svc) {
    {
        std::lock_guard lock(mLock);
        const auto it = mClientIds.find(svc);
        if (it != mClientIds.end()) return it->second;
    }
    const int cid = newClient(svc);
    if (cid < 0) return -1;
    std::lock_guard lock(mLock);
    // two threads may have asked at once: keep the first, the other id stays unused
    return mClientIds.emplace(svc, cid).first->second;
}

int Qmux::newClient(uint8_t svc) {
    const auto resp = transact(CTL, 0, kCtlGetClientId, Tlvs().u8(0x01, svc).data(), 5000);
    if (!resp) return -1;
    const Tlvs tlvs(*resp);
    const auto result = tlvs.find(kTlvResult);
    const auto assigned = tlvs.find(0x01);
    if (!result || result->size() < 4 || (*result)[0] || (*result)[1] || !assigned ||
        assigned->size() < 2) {
        LOG(ERROR) << "No QMI client id for service " << static_cast<int>(svc);
        return -1;
    }
    return (*assigned)[1];
}

std::optional<Tlvs> Qmux::request(uint8_t svc, uint16_t msg, const Tlvs& tlvs, uint16_t* qmiError,
                                  int timeoutMs, Tlvs* failed) {
    int cid = 0;
    if (svc != CTL) {
        cid = clientId(svc);
        if (cid < 0) {
            if (qmiError) *qmiError = 0xffff;
            return std::nullopt;
        }
    }
    return requestAs(svc, cid, msg, tlvs, qmiError, timeoutMs, failed);
}

std::optional<Tlvs> Qmux::requestAs(uint8_t svc, int cid, uint16_t msg, const Tlvs& tlvs,
                                    uint16_t* qmiError, int timeoutMs, Tlvs* failed) {
    if (qmiError) *qmiError = 0xffff;
    if (cid < 0) return std::nullopt;
    const auto resp = transact(svc, cid, msg, tlvs.data(), timeoutMs);
    if (!resp) return std::nullopt;
    Tlvs out(*resp);
    const auto result = out.find(kTlvResult);
    if (!result || result->size() < 4) return std::nullopt;
    const uint16_t code = (*result)[0] | (*result)[1] << 8;
    const uint16_t error = (*result)[2] | (*result)[3] << 8;
    if (code != 0) {
        if (qmiError) *qmiError = error;
        if (failed) *failed = out;
        return std::nullopt;
    }
    if (qmiError) *qmiError = 0;
    return out;
}

}  // namespace android::hardware::radio::ef60::qmi
