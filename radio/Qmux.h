/*
 * QMI over QMUX, as spoken by the MSM8974 modem on its DATA5_CNTL control port
 * (/dev/wwan0qmi0 with CONFIG_RPMSG_WWAN_CTRL). One message per read()/write().
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <atomic>
#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace android::hardware::radio::ef60::qmi {

using Bytes = std::vector<uint8_t>;

enum Service : uint8_t {
    CTL = 0x00,
    WDS = 0x01,
    DMS = 0x02,
    NAS = 0x03,
    WMS = 0x05,
    UIM = 0x0b,
};

/** Builder and reader for the TLV area of a QMI message. */
class Tlvs {
  public:
    Tlvs() = default;
    explicit Tlvs(Bytes data) : mData(std::move(data)) {}

    Tlvs& add(uint8_t type, const void* value, size_t len);
    Tlvs& u8(uint8_t type, uint8_t value) { return add(type, &value, 1); }
    Tlvs& u32(uint8_t type, uint32_t value);

    /** Value of the first TLV of that type (empty optional if absent). */
    std::optional<Bytes> find(uint8_t type) const;
    std::optional<std::string> string(uint8_t type) const;
    std::optional<uint8_t> u8(uint8_t type) const;

    const Bytes& data() const { return mData; }

  private:
    Bytes mData;
};

class Qmux {
  public:
    /** svc, client id, message id, TLVs of an indication. Called on the reader thread. */
    using IndicationCallback = std::function<void(uint8_t, uint8_t, uint16_t, const Tlvs&)>;

    /** Opens the port and starts the reader. onDisconnect is called once when the port dies. */
    bool start(const std::string& path, IndicationCallback onIndication,
               std::function<void()> onDisconnect);

    /**
     * One request. Returns the response TLVs when the modem answered with QMI success.
     * On a QMI error the optional is empty and *qmiError holds the error code; on a transport
     * error or timeout *qmiError is 0xffff. Some answers carry information next to a QMI error
     * (the PIN retries left): *failed receives the TLVs of such an answer.
     */
    std::optional<Tlvs> request(uint8_t svc, uint16_t msg, const Tlvs& tlvs = Tlvs(),
                                uint16_t* qmiError = nullptr, int timeoutMs = 5000,
                                Tlvs* failed = nullptr);

    /** The same with a client of its own (see newClient). */
    std::optional<Tlvs> requestAs(uint8_t svc, int cid, uint16_t msg, const Tlvs& tlvs = Tlvs(),
                                  uint16_t* qmiError = nullptr, int timeoutMs = 5000,
                                  Tlvs* failed = nullptr);

    /** The client id request() uses for the service (allocated on first use); -1 on failure. */
    int clientId(uint8_t svc);
    /**
     * One more client of the service, for state the modem keeps per client (WDS: one IP family
     * and one data call per client). -1 on failure.
     */
    int newClient(uint8_t svc);

    bool connected() const { return mConnected; }

  private:
    struct Pending {
        bool done = false;
        Bytes tlvs;
    };

    std::optional<Bytes> transact(uint8_t svc, uint8_t cid, uint16_t msg, const Bytes& tlvs,
                                  int timeoutMs);
    void readerLoop();

    int mFd = -1;
    std::atomic<bool> mConnected = false;
    std::thread mReader;
    IndicationCallback mOnIndication;
    std::function<void()> mOnDisconnect;

    std::mutex mLock;  // guards everything below and serialises writes
    std::condition_variable mResponse;
    std::map<uint32_t, std::shared_ptr<Pending>> mPending;  // key: svc << 16 | transaction id
    std::map<uint8_t, int> mClientIds;
    uint16_t mNextTransaction = 1;
};

}  // namespace android::hardware::radio::ef60::qmi
