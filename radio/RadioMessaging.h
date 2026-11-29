/*
 * IRadioMessaging of the EF60 radio HAL: GSM SMS over the QMI WMS service.
 * Sending, receiving (transfer-only route: messages are handed to Android, not stored by the
 * modem), acknowledging, SMSC address. CDMA, broadcast and SIM storage answer "not supported".
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include "Ef60Radio.h"

#include <aidl/android/hardware/radio/messaging/BnRadioMessaging.h>

namespace android::hardware::radio::ef60 {

class RadioMessaging : public ::aidl::android::hardware::radio::messaging::BnRadioMessaging {
  public:
    explicit RadioMessaging(std::shared_ptr<Modem> modem) : mModem(std::move(modem)) {}

    /** After the modem port is up: route incoming messages to us, enable event reports. */
    void setup();
    /** WMS indications, called on the QMUX reader thread (no QMI requests from there). */
    void onIndication(uint16_t msg, const qmi::Tlvs& tlvs);

  protected:
    using ScopedAStatus = ::ndk::ScopedAStatus;
    template <typename T>
    using vec = std::vector<T>;
    using Msg = ::aidl::android::hardware::radio::messaging::GsmSmsMessage;

    ScopedAStatus acknowledgeIncomingGsmSmsWithPdu(int32_t serial, bool success,
                                                   const std::string& ackPdu) override;
    ScopedAStatus acknowledgeLastIncomingCdmaSms(
            int32_t serial,
            const ::aidl::android::hardware::radio::messaging::CdmaSmsAck& smsAck) override;
    ScopedAStatus acknowledgeLastIncomingGsmSms(
            int32_t serial, bool success,
            ::aidl::android::hardware::radio::messaging::SmsAcknowledgeFailCause cause) override;
    ScopedAStatus deleteSmsOnRuim(int32_t serial, int32_t index) override;
    ScopedAStatus deleteSmsOnSim(int32_t serial, int32_t index) override;
    ScopedAStatus getCdmaBroadcastConfig(int32_t serial) override;
    ScopedAStatus getGsmBroadcastConfig(int32_t serial) override;
    ScopedAStatus getSmscAddress(int32_t serial) override;
    ScopedAStatus reportSmsMemoryStatus(int32_t serial, bool available) override;
    ScopedAStatus responseAcknowledgement() override;
    ScopedAStatus sendCdmaSms(
            int32_t serial,
            const ::aidl::android::hardware::radio::messaging::CdmaSmsMessage& sms) override;
    ScopedAStatus sendCdmaSmsExpectMore(
            int32_t serial,
            const ::aidl::android::hardware::radio::messaging::CdmaSmsMessage& sms) override;
    ScopedAStatus sendImsSms(
            int32_t serial,
            const ::aidl::android::hardware::radio::messaging::ImsSmsMessage& message) override;
    ScopedAStatus sendSms(int32_t serial, const Msg& message) override;
    ScopedAStatus sendSmsExpectMore(int32_t serial, const Msg& message) override;
    ScopedAStatus setCdmaBroadcastActivation(int32_t serial, bool activate) override;
    ScopedAStatus setCdmaBroadcastConfig(
            int32_t serial,
            const vec<::aidl::android::hardware::radio::messaging::CdmaBroadcastSmsConfigInfo>&
                    configInfo) override;
    ScopedAStatus setGsmBroadcastActivation(int32_t serial, bool activate) override;
    ScopedAStatus setGsmBroadcastConfig(
            int32_t serial,
            const vec<::aidl::android::hardware::radio::messaging::GsmBroadcastSmsConfigInfo>&
                    configInfo) override;
    ScopedAStatus setResponseFunctions(
            const std::shared_ptr<
                    ::aidl::android::hardware::radio::messaging::IRadioMessagingResponse>& response,
            const std::shared_ptr<
                    ::aidl::android::hardware::radio::messaging::IRadioMessagingIndication>&
                    indication) override;
    ScopedAStatus setSmscAddress(int32_t serial, const std::string& smsc) override;
    ScopedAStatus writeSmsToRuim(
            int32_t serial,
            const ::aidl::android::hardware::radio::messaging::CdmaSmsWriteArgs& cdmaSms) override;
    ScopedAStatus writeSmsToSim(
            int32_t serial,
            const ::aidl::android::hardware::radio::messaging::SmsWriteArgs& smsWriteArgs) override;

  private:
    void send(int32_t serial, const Msg& message, bool expectMore);
    std::shared_ptr<::aidl::android::hardware::radio::messaging::IRadioMessagingResponse> respond();
    std::shared_ptr<::aidl::android::hardware::radio::messaging::IRadioMessagingIndication>
    indicate();

    std::shared_ptr<Modem> mModem;
    std::mutex mGuard;  // the callbacks and the pending acknowledgement
    std::shared_ptr<::aidl::android::hardware::radio::messaging::IRadioMessagingResponse> mResponse;
    std::shared_ptr<::aidl::android::hardware::radio::messaging::IRadioMessagingIndication>
            mIndication;
    // transaction id of the last incoming message (WMS acknowledgement), 0 = none
    uint32_t mPendingAckId = 0;
    bool mPendingAckValid = false;
};

}  // namespace android::hardware::radio::ef60
