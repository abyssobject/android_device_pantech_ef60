/*
 * SPDX-License-Identifier: Apache-2.0
 */
#include "RadioMessaging.h"

#include <aidl/android/hardware/radio/RadioIndicationType.h>
#include <android-base/logging.h>
#include <android-base/stringprintf.h>
#include <libminradio/response.h>

namespace android::hardware::radio::ef60 {

using ::ndk::ScopedAStatus;
using ::aidl::android::hardware::radio::RadioError;
using ::aidl::android::hardware::radio::RadioIndicationType;
using ::android::base::StringPrintf;
using ::android::hardware::radio::minimal::errorResponse;
using ::android::hardware::radio::minimal::noError;
using ::android::hardware::radio::minimal::notSupported;
namespace aidl = ::aidl::android::hardware::radio::messaging;
constexpr auto ok = &::ndk::ScopedAStatus::ok;

namespace {

constexpr uint16_t kWmsSetEventReport = 0x0001;
constexpr uint16_t kWmsEventReportInd = 0x0001;
constexpr uint16_t kWmsRawSend = 0x0020;
constexpr uint16_t kWmsSetRoutes = 0x0032;
constexpr uint16_t kWmsGetSmscAddress = 0x0034;
constexpr uint16_t kWmsSetSmscAddress = 0x0035;
constexpr uint16_t kWmsSendAck = 0x0037;
constexpr uint16_t kWmsSetMemoryStatus = 0x0042;

constexpr uint8_t kFormatGwPp = 6;  // 3GPP point-to-point PDU

bool fromHex(const std::string& hex, qmi::Bytes* out) {
    if (hex.size() % 2) return false;
    for (size_t i = 0; i < hex.size(); i += 2) {
        char* end = nullptr;
        const std::string b = hex.substr(i, 2);
        const long v = strtol(b.c_str(), &end, 16);
        if (*end) return false;
        out->push_back(static_cast<uint8_t>(v));
    }
    return true;
}

}  // namespace

std::shared_ptr<aidl::IRadioMessagingResponse> RadioMessaging::respond() {
    std::lock_guard lock(mGuard);
    return mResponse;
}

std::shared_ptr<aidl::IRadioMessagingIndication> RadioMessaging::indicate() {
    std::lock_guard lock(mGuard);
    return mIndication;
}

void RadioMessaging::setup() {
    // route: GW point-to-point, every class -> transfer only (not stored), ack by the client
    // n_routes(2) { message_type(1)=0 point-to-point, message_class(1), storage(1)=0xff none,
    //               receipt_action(1)=1 transfer only }   (libqmi: "Route List", guint16 count)
    qmi::Bytes routes = {5, 0};
    for (uint8_t cls = 0; cls < 5; cls++) {
        routes.insert(routes.end(), {0x00, cls, 0xff, 0x01});
    }
    qmi::Tlvs tlvs;
    tlvs.add(0x01, routes.data(), routes.size());
    tlvs.u8(0x10, 0x01);  // transfer status reports to the client as well (1 = client)
    uint16_t error = 0;
    if (!mModem->qmux.request(qmi::WMS, kWmsSetRoutes, tlvs, &error)) {
        LOG(ERROR) << "WMS set routes failed: " << error;
    }
    // report new MT messages
    if (!mModem->qmux.request(qmi::WMS, kWmsSetEventReport, qmi::Tlvs().u8(0x10, 1), &error)) {
        LOG(ERROR) << "WMS set event report failed: " << error;
    }
}

void RadioMessaging::onIndication(uint16_t msg, const qmi::Tlvs& tlvs) {
    if (msg != kWmsEventReportInd) return;
    // transfer route MT message: ack_indicator(1) transaction_id(4) format(1) length(2) data
    const auto mt = tlvs.find(0x11);
    if (!mt || mt->size() < 8) return;
    const auto& b = *mt;
    const uint32_t id = b[1] | b[2] << 8 | b[3] << 16 | b[4] << 24;
    const uint8_t format = b[5];
    const size_t len = std::min<size_t>(b[6] | b[7] << 8, b.size() - 8);
    if (format != kFormatGwPp) {
        LOG(INFO) << "Incoming message of format " << static_cast<int>(format) << " ignored";
        return;
    }
    // The modem's PDU starts with the SMSC address, as Android's newSms expects.
    std::vector<uint8_t> pdu(b.begin() + 8, b.begin() + 8 + len);
    {
        std::lock_guard lock(mGuard);
        mPendingAckId = id;
        mPendingAckValid = b[0] == 0;  // 0 = the client must acknowledge
    }
    LOG(INFO) << "Incoming SMS, " << len << " bytes";  // the content is not logged
    if (const auto ind = indicate()) ind->newSms(RadioIndicationType::UNSOLICITED_ACK_EXP, pdu);
}

void RadioMessaging::send(int32_t serial, const Msg& message, bool expectMore) {
    // Sending happens only when the user sends a message from an app.
    qmi::Bytes pdu;
    if (!message.smscPdu.empty() && !fromHex(message.smscPdu, &pdu)) pdu.clear();
    if (message.smscPdu.empty()) pdu.push_back(0x00);  // modem's SMSC
    if (!fromHex(message.pdu, &pdu)) {
        const auto r = respond();
        if (r) r->sendSmsResponse(errorResponse(serial, RadioError::INVALID_ARGUMENTS), {});
        return;
    }
    qmi::Bytes raw = {kFormatGwPp, static_cast<uint8_t>(pdu.size()),
                      static_cast<uint8_t>(pdu.size() >> 8)};
    raw.insert(raw.end(), pdu.begin(), pdu.end());
    qmi::Tlvs tlvs;
    tlvs.add(0x01, raw.data(), raw.size());
    if (expectMore) tlvs.u8(0x13, 1);  // link control: keep the link
    uint16_t error = 0;
    const auto resp = mModem->qmux.request(qmi::WMS, kWmsRawSend, tlvs, &error, 60000);
    aidl::SendSmsResult result{.messageRef = 0, .ackPDU = "", .errorCode = -1};
    if (resp) {
        if (const auto ref = resp->find(0x01); ref && ref->size() >= 2) {
            result.messageRef = (*ref)[0] | (*ref)[1] << 8;
        }
    }
    LOG(INFO) << "SMS sent: " << (resp ? "ok" : StringPrintf("QMI error %u", error));
    const auto r = respond();
    if (!r) return;
    const auto info = resp ? noError(serial) : errorResponse(serial, RadioError::GENERIC_FAILURE);
    if (expectMore) {
        r->sendSmsExpectMoreResponse(info, result);
    } else {
        r->sendSmsResponse(info, result);
    }
}

ScopedAStatus RadioMessaging::sendSms(int32_t serial, const Msg& message) {
    send(serial, message, false);
    return ok();
}

ScopedAStatus RadioMessaging::sendSmsExpectMore(int32_t serial, const Msg& message) {
    send(serial, message, true);
    return ok();
}

ScopedAStatus RadioMessaging::acknowledgeLastIncomingGsmSms(int32_t serial, bool success,
                                                           aidl::SmsAcknowledgeFailCause cause) {
    uint32_t id;
    bool valid;
    {
        std::lock_guard lock(mGuard);
        id = mPendingAckId;
        valid = mPendingAckValid;
        mPendingAckValid = false;
    }
    bool done = true;
    if (valid) {
        // ack information: transaction_id(4) message_protocol(1)=1 (WCDMA/GSM) success(1)
        qmi::Bytes ack = {static_cast<uint8_t>(id), static_cast<uint8_t>(id >> 8),
                          static_cast<uint8_t>(id >> 16), static_cast<uint8_t>(id >> 24), 0x01,
                          static_cast<uint8_t>(success ? 1 : 0)};
        qmi::Tlvs tlvs;
        tlvs.add(0x01, ack.data(), ack.size());
        if (!success) {
            // GW failure information: rp_cause(1), tp_cause(1)
            const uint8_t failure[] = {0x6f, static_cast<uint8_t>(static_cast<int>(cause) & 0xff)};
            tlvs.add(0x11, failure, sizeof(failure));
        }
        done = mModem->qmux.request(qmi::WMS, kWmsSendAck, tlvs).has_value();
    }
    if (const auto r = respond()) {
        r->acknowledgeLastIncomingGsmSmsResponse(
                done ? noError(serial) : errorResponse(serial, RadioError::GENERIC_FAILURE));
    }
    return ok();
}

ScopedAStatus RadioMessaging::getSmscAddress(int32_t serial) {
    const auto resp = mModem->qmux.request(qmi::WMS, kWmsGetSmscAddress);
    std::string smsc;
    // address type(3 chars) length(1) digits
    if (const auto v = resp ? resp->find(0x01) : std::nullopt; v && v->size() >= 4) {
        const size_t n = std::min<size_t>((*v)[3], v->size() - 4);
        smsc.assign(v->begin() + 4, v->begin() + 4 + n);
    }
    if (const auto r = respond()) {
        r->getSmscAddressResponse(resp ? noError(serial)
                                       : errorResponse(serial, RadioError::GENERIC_FAILURE),
                                  smsc);
    }
    return ok();
}

ScopedAStatus RadioMessaging::setSmscAddress(int32_t serial, const std::string& smsc) {
    qmi::Tlvs tlvs;
    tlvs.add(0x01, smsc.data(), smsc.size());
    const bool done = mModem->qmux.request(qmi::WMS, kWmsSetSmscAddress, tlvs).has_value();
    if (const auto r = respond()) {
        r->setSmscAddressResponse(done ? noError(serial)
                                       : errorResponse(serial, RadioError::GENERIC_FAILURE));
    }
    return ok();
}

ScopedAStatus RadioMessaging::reportSmsMemoryStatus(int32_t serial, bool available) {
    const bool done = mModem->qmux
                              .request(qmi::WMS, kWmsSetMemoryStatus,
                                       qmi::Tlvs().u8(0x01, available ? 1 : 0))
                              .has_value();
    if (const auto r = respond()) {
        r->reportSmsMemoryStatusResponse(done ? noError(serial)
                                              : errorResponse(serial, RadioError::GENERIC_FAILURE));
    }
    return ok();
}

ScopedAStatus RadioMessaging::responseAcknowledgement() {
    return ok();
}

ScopedAStatus RadioMessaging::setResponseFunctions(
        const std::shared_ptr<aidl::IRadioMessagingResponse>& response,
        const std::shared_ptr<aidl::IRadioMessagingIndication>& indication) {
    std::lock_guard lock(mGuard);
    mResponse = response;
    mIndication = indication;
    return ok();
}

// ---- not supported -----------------------------------------------------------------------

#define NOT_SUPPORTED(call)                       \
    do {                                          \
        if (const auto r = respond()) r->call;    \
        return ok();                              \
    } while (0)

ScopedAStatus RadioMessaging::acknowledgeIncomingGsmSmsWithPdu(int32_t serial, bool,
                                                               const std::string&) {
    NOT_SUPPORTED(acknowledgeIncomingGsmSmsWithPduResponse(notSupported(serial)));
}
ScopedAStatus RadioMessaging::acknowledgeLastIncomingCdmaSms(int32_t serial, const aidl::CdmaSmsAck&) {
    NOT_SUPPORTED(acknowledgeLastIncomingCdmaSmsResponse(notSupported(serial)));
}
ScopedAStatus RadioMessaging::deleteSmsOnRuim(int32_t serial, int32_t) {
    NOT_SUPPORTED(deleteSmsOnRuimResponse(notSupported(serial)));
}
ScopedAStatus RadioMessaging::deleteSmsOnSim(int32_t serial, int32_t) {
    NOT_SUPPORTED(deleteSmsOnSimResponse(notSupported(serial)));
}
ScopedAStatus RadioMessaging::getCdmaBroadcastConfig(int32_t serial) {
    NOT_SUPPORTED(getCdmaBroadcastConfigResponse(notSupported(serial), {}));
}
ScopedAStatus RadioMessaging::getGsmBroadcastConfig(int32_t serial) {
    NOT_SUPPORTED(getGsmBroadcastConfigResponse(notSupported(serial), {}));
}
ScopedAStatus RadioMessaging::sendCdmaSms(int32_t serial, const aidl::CdmaSmsMessage&) {
    NOT_SUPPORTED(sendCdmaSmsResponse(notSupported(serial), {}));
}
ScopedAStatus RadioMessaging::sendCdmaSmsExpectMore(int32_t serial, const aidl::CdmaSmsMessage&) {
    NOT_SUPPORTED(sendCdmaSmsExpectMoreResponse(notSupported(serial), {}));
}
ScopedAStatus RadioMessaging::sendImsSms(int32_t serial, const aidl::ImsSmsMessage&) {
    NOT_SUPPORTED(sendImsSmsResponse(notSupported(serial), {}));
}
ScopedAStatus RadioMessaging::setCdmaBroadcastActivation(int32_t serial, bool) {
    NOT_SUPPORTED(setCdmaBroadcastActivationResponse(notSupported(serial)));
}
ScopedAStatus RadioMessaging::setCdmaBroadcastConfig(
        int32_t serial, const vec<aidl::CdmaBroadcastSmsConfigInfo>&) {
    NOT_SUPPORTED(setCdmaBroadcastConfigResponse(notSupported(serial)));
}
ScopedAStatus RadioMessaging::setGsmBroadcastActivation(int32_t serial, bool) {
    NOT_SUPPORTED(setGsmBroadcastActivationResponse(noError(serial)));
}
ScopedAStatus RadioMessaging::setGsmBroadcastConfig(
        int32_t serial, const vec<aidl::GsmBroadcastSmsConfigInfo>&) {
    NOT_SUPPORTED(setGsmBroadcastConfigResponse(noError(serial)));
}
ScopedAStatus RadioMessaging::writeSmsToRuim(int32_t serial, const aidl::CdmaSmsWriteArgs&) {
    NOT_SUPPORTED(writeSmsToRuimResponse(notSupported(serial), -1));
}
ScopedAStatus RadioMessaging::writeSmsToSim(int32_t serial, const aidl::SmsWriteArgs&) {
    NOT_SUPPORTED(writeSmsToSimResponse(notSupported(serial), -1));
}

}  // namespace android::hardware::radio::ef60
