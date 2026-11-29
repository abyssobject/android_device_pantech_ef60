/*
 * IRadioVoice of the EF60 radio HAL: circuit-switched call control over the QMI VOICE service.
 * Dial / answer / reject / hang up, call list, hold and conference (GSM supplementary services),
 * DTMF, USSD, call waiting, call forwarding status / (de)activation. Call audio is the audio
 * HAL's part (q6voice "CS-Voice" in mode IN_CALL).
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include "Ef60Radio.h"

#include <aidl/android/hardware/radio/voice/BnRadioVoice.h>

namespace android::hardware::radio::ef60 {

class RadioVoice : public ::aidl::android::hardware::radio::voice::BnRadioVoice {
  public:
    explicit RadioVoice(std::shared_ptr<Modem> modem) : mModem(std::move(modem)) {}

    /** registers the USSD / supplementary service indications (once, at start) */
    void setup();
    /** VOICE indications, called on the QMUX reader thread (no QMI requests from there). */
    void onIndication(uint16_t msg, const qmi::Tlvs& tlvs);

  protected:
    using ScopedAStatus = ::ndk::ScopedAStatus;
    template <typename T>
    using vec = std::vector<T>;

    ScopedAStatus acceptCall(int32_t serial) override;
    ScopedAStatus cancelPendingUssd(int32_t serial) override;
    ScopedAStatus conference(int32_t serial) override;
    ScopedAStatus dial(int32_t serial,
                       const ::aidl::android::hardware::radio::voice::Dial& dialInfo) override;
    ScopedAStatus emergencyDial(
            int32_t serial, const ::aidl::android::hardware::radio::voice::Dial& dialInfo,
            int32_t categories, const vec<std::string>& urns,
            ::aidl::android::hardware::radio::voice::EmergencyCallRouting routing,
            bool hasKnownUserIntentEmergency, bool isTesting) override;
    ScopedAStatus exitEmergencyCallbackMode(int32_t serial) override;
    ScopedAStatus explicitCallTransfer(int32_t serial) override;
    ScopedAStatus getCallForwardStatus(
            int32_t serial,
            const ::aidl::android::hardware::radio::voice::CallForwardInfo& callInfo) override;
    ScopedAStatus getCallWaiting(int32_t serial, int32_t serviceClass) override;
    ScopedAStatus getClip(int32_t serial) override;
    ScopedAStatus getClir(int32_t serial) override;
    ScopedAStatus getCurrentCalls(int32_t serial) override;
    ScopedAStatus getLastCallFailCause(int32_t serial) override;
    ScopedAStatus getMute(int32_t serial) override;
    ScopedAStatus getPreferredVoicePrivacy(int32_t serial) override;
    ScopedAStatus getTtyMode(int32_t serial) override;
    ScopedAStatus handleStkCallSetupRequestFromSim(int32_t serial, bool accept) override;
    ScopedAStatus hangup(int32_t serial, int32_t gsmIndex) override;
    ScopedAStatus hangupForegroundResumeBackground(int32_t serial) override;
    ScopedAStatus hangupWaitingOrBackground(int32_t serial) override;
    ScopedAStatus isVoNrEnabled(int32_t serial) override;
    ScopedAStatus rejectCall(int32_t serial) override;
    ScopedAStatus responseAcknowledgement() override;
    ScopedAStatus sendBurstDtmf(int32_t serial, const std::string& dtmf, int32_t on,
                                int32_t off) override;
    ScopedAStatus sendCdmaFeatureCode(int32_t serial, const std::string& featureCode) override;
    ScopedAStatus sendDtmf(int32_t serial, const std::string& s) override;
    ScopedAStatus sendUssd(int32_t serial, const std::string& ussd) override;
    ScopedAStatus separateConnection(int32_t serial, int32_t gsmIndex) override;
    ScopedAStatus setCallForward(
            int32_t serial,
            const ::aidl::android::hardware::radio::voice::CallForwardInfo& callInfo) override;
    ScopedAStatus setCallWaiting(int32_t serial, bool enable, int32_t serviceClass) override;
    ScopedAStatus setClir(int32_t serial, int32_t status) override;
    ScopedAStatus setMute(int32_t serial, bool enable) override;
    ScopedAStatus setPreferredVoicePrivacy(int32_t serial, bool enable) override;
    ScopedAStatus setResponseFunctions(
            const std::shared_ptr<::aidl::android::hardware::radio::voice::IRadioVoiceResponse>&
                    response,
            const std::shared_ptr<::aidl::android::hardware::radio::voice::IRadioVoiceIndication>&
                    indication) override;
    ScopedAStatus setTtyMode(int32_t serial,
                             ::aidl::android::hardware::radio::voice::TtyMode mode) override;
    ScopedAStatus setVoNrEnabled(int32_t serial, bool enable) override;
    ScopedAStatus startDtmf(int32_t serial, const std::string& s) override;
    ScopedAStatus stopDtmf(int32_t serial) override;
    ScopedAStatus switchWaitingOrHoldingAndActive(int32_t serial) override;

  private:
    struct CallEntry {
        uint8_t id = 0;
        uint8_t state = 0;  // QMI call state
        uint8_t direction = 0;  // 1 MO, 2 MT
        bool mpty = false;
        std::string number;
        uint8_t presentation = 0;
    };
    std::vector<CallEntry> calls();
    /** USSD indications: network request / notification, release, result of our request */
    void onUssdIndication(uint16_t msg, const qmi::Tlvs& tlvs);
    /** VOICE manage calls (supplementary service); 0 = done, QMI error otherwise */
    bool manageCalls(uint8_t supsType, int callId = -1);
    /** end every call in one of the given QMI states */
    bool endCallsInStates(std::initializer_list<uint8_t> states);
    std::shared_ptr<::aidl::android::hardware::radio::voice::IRadioVoiceResponse> respond();
    std::shared_ptr<::aidl::android::hardware::radio::voice::IRadioVoiceIndication> indicate();

    std::shared_ptr<Modem> mModem;
    std::mutex mGuard;
    std::shared_ptr<::aidl::android::hardware::radio::voice::IRadioVoiceResponse> mResponse;
    std::shared_ptr<::aidl::android::hardware::radio::voice::IRadioVoiceIndication> mIndication;
    bool mMuted = false;
    uint16_t mLastEndReason = 0;
    bool mUssdSession = false;  // the network expects a reply (sendUssd answers it)
};

}  // namespace android::hardware::radio::ef60
