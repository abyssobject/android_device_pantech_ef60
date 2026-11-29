/*
 * SPDX-License-Identifier: Apache-2.0
 */
#include "RadioVoice.h"

#include <aidl/android/hardware/radio/RadioIndicationType.h>
#include <android-base/logging.h>
#include <libminradio/response.h>

namespace android::hardware::radio::ef60 {

using ::ndk::ScopedAStatus;
using ::aidl::android::hardware::radio::RadioError;
using ::aidl::android::hardware::radio::RadioIndicationType;
using ::android::hardware::radio::minimal::errorResponse;
using ::android::hardware::radio::minimal::noError;
using ::android::hardware::radio::minimal::notSupported;
namespace aidl = ::aidl::android::hardware::radio::voice;
constexpr auto ok = &ScopedAStatus::ok;

namespace {

constexpr uint8_t kVoice = 0x09;

constexpr uint16_t kDialCall = 0x0020;
constexpr uint16_t kEndCall = 0x0021;
constexpr uint16_t kAnswerCall = 0x0022;
constexpr uint16_t kStartContDtmf = 0x0029;
constexpr uint16_t kStopContDtmf = 0x002a;
constexpr uint16_t kAllCallStatusInd = 0x002e;
constexpr uint16_t kGetAllCallInfo = 0x002f;
constexpr uint16_t kManageCalls = 0x0031;

// QMI call states
constexpr uint8_t kOrigination = 1, kIncoming = 2, kConversation = 3, kCcInProgress = 4,
                  kAlerting = 5, kHold = 6, kWaiting = 7, kDisconnecting = 8, kEnd = 9,
                  kSetup = 10;

// QMI supplementary service types for "manage calls"
constexpr uint8_t kReleaseHeldOrWaiting = 0x01;
constexpr uint8_t kReleaseActiveAcceptHeldOrWaiting = 0x02;
constexpr uint8_t kHoldActiveAcceptWaitingOrHeld = 0x03;
constexpr uint8_t kHoldAllExceptSpecifiedCall = 0x04;
constexpr uint8_t kMakeConferenceCall = 0x05;
constexpr uint8_t kExplicitCallTransfer = 0x06;

int toAidlState(uint8_t qmi) {
    switch (qmi) {
        case kConversation: return aidl::Call::STATE_ACTIVE;
        case kHold: return aidl::Call::STATE_HOLDING;
        case kOrigination:
        case kCcInProgress: return aidl::Call::STATE_DIALING;
        case kAlerting: return aidl::Call::STATE_ALERTING;
        case kIncoming:
        case kSetup: return aidl::Call::STATE_INCOMING;
        case kWaiting: return aidl::Call::STATE_WAITING;
        default: return -1;  // disconnecting / ended: not reported
    }
}

}  // namespace

std::shared_ptr<aidl::IRadioVoiceResponse> RadioVoice::respond() {
    std::lock_guard lock(mGuard);
    return mResponse;
}

std::shared_ptr<aidl::IRadioVoiceIndication> RadioVoice::indicate() {
    std::lock_guard lock(mGuard);
    return mIndication;
}

void RadioVoice::onIndication(uint16_t msg, const qmi::Tlvs& tlvs) {
    if (msg != kAllCallStatusInd) return;
    bool ringing = false;
    if (const auto info = tlvs.find(0x01); info && !info->empty()) {
        // num(1), per call: id state type direction mode mpty als
        for (size_t i = 0; i < (*info)[0] && 1 + i * 7 + 7 <= info->size(); i++) {
            if ((*info)[1 + i * 7 + 1] == kIncoming) ringing = true;
        }
    }
    if (const auto end = tlvs.find(0x20); end && end->size() >= 4) {
        // num(1), per call: id(1) reason(2)
        std::lock_guard lock(mGuard);
        mLastEndReason = (*end)[2] | (*end)[3] << 8;
    }
    const auto ind = indicate();
    if (!ind) return;
    ind->callStateChanged(RadioIndicationType::UNSOLICITED);
    if (ringing) ind->callRing(RadioIndicationType::UNSOLICITED, true, {});
}

std::vector<RadioVoice::CallEntry> RadioVoice::calls() {
    std::vector<CallEntry> out;
    const auto resp = mModem->qmux.request(kVoice, kGetAllCallInfo);
    if (!resp) return out;
    const auto info = resp->find(0x10);
    if (!info || info->empty()) return out;
    for (size_t i = 0; i < (*info)[0] && 1 + i * 7 + 7 <= info->size(); i++) {
        const uint8_t* c = info->data() + 1 + i * 7;
        out.push_back({.id = c[0], .state = c[1], .direction = c[3], .mpty = c[5] != 0});
    }
    // remote party numbers: num(1), per call: id(1) presentation(1) len(1) digits
    if (const auto nums = resp->find(0x11); nums && !nums->empty()) {
        size_t o = 1;
        for (size_t i = 0; i < (*nums)[0] && o + 3 <= nums->size(); i++) {
            const uint8_t id = (*nums)[o], pi = (*nums)[o + 1];
            const size_t len = std::min<size_t>((*nums)[o + 2], nums->size() - o - 3);
            for (auto& call : out) {
                if (call.id == id) {
                    call.number.assign(nums->begin() + o + 3, nums->begin() + o + 3 + len);
                    call.presentation = pi;
                }
            }
            o += 3 + len;
        }
    }
    return out;
}

bool RadioVoice::manageCalls(uint8_t supsType, int callId) {
    qmi::Tlvs tlvs;
    tlvs.u8(0x01, supsType);
    if (callId >= 0) tlvs.u8(0x10, static_cast<uint8_t>(callId));
    uint16_t error = 0;
    const bool done = mModem->qmux.request(kVoice, kManageCalls, tlvs, &error, 20000).has_value();
    if (!done) LOG(WARNING) << "VOICE manage calls " << static_cast<int>(supsType) << ": " << error;
    return done;
}

bool RadioVoice::endCallsInStates(std::initializer_list<uint8_t> states) {
    bool any = false, done = true;
    for (const auto& call : calls()) {
        if (std::find(states.begin(), states.end(), call.state) == states.end()) continue;
        any = true;
        done &= mModem->qmux.request(kVoice, kEndCall, qmi::Tlvs().u8(0x01, call.id)).has_value();
    }
    return any && done;
}

ScopedAStatus RadioVoice::getCurrentCalls(int32_t serial) {
    std::vector<aidl::Call> list;
    for (const auto& c : calls()) {
        const int state = toAidlState(c.state);
        if (state < 0) continue;
        aidl::Call call{};
        call.state = state;
        call.index = c.id;
        call.toa = (!c.number.empty() && c.number[0] == '+') ? 145 : 129;
        call.isMpty = c.mpty;
        call.isMT = c.direction == 2;
        call.isVoice = true;
        call.number = c.number;
        call.numberPresentation = c.presentation == 0 ? aidl::Call::PRESENTATION_ALLOWED
                                                      : c.presentation == 1
                                                                ? aidl::Call::PRESENTATION_RESTRICTED
                                                                : aidl::Call::PRESENTATION_UNKNOWN;
        call.namePresentation = aidl::Call::PRESENTATION_UNKNOWN;
        list.push_back(call);
    }
    if (const auto r = respond()) r->getCurrentCallsResponse(noError(serial), list);
    return ok();
}

ScopedAStatus RadioVoice::dial(int32_t serial, const aidl::Dial& dialInfo) {
    // Only reached when the user places a call. The number is not logged.
    LOG(INFO) << "Dial";
    qmi::Tlvs tlvs;
    tlvs.add(0x01, dialInfo.address.data(), dialInfo.address.size());
    uint16_t error = 0;
    const bool done = mModem->qmux.request(kVoice, kDialCall, tlvs, &error, 20000).has_value();
    if (!done) LOG(WARNING) << "VOICE dial: QMI error " << error;
    if (const auto r = respond()) {
        r->dialResponse(done ? noError(serial) : errorResponse(serial, RadioError::GENERIC_FAILURE));
    }
    return ok();
}

ScopedAStatus RadioVoice::emergencyDial(int32_t serial, const aidl::Dial& dialInfo, int32_t,
                                        const vec<std::string>&, aidl::EmergencyCallRouting, bool,
                                        bool isTesting) {
    LOG(INFO) << "Emergency dial" << (isTesting ? " (test)" : "");
    bool done = false;
    if (!isTesting) {
        qmi::Tlvs tlvs;
        tlvs.add(0x01, dialInfo.address.data(), dialInfo.address.size());
        tlvs.u8(0x10, 0x09);  // call type: emergency
        done = mModem->qmux.request(kVoice, kDialCall, tlvs, nullptr, 20000).has_value();
    }
    if (const auto r = respond()) {
        r->emergencyDialResponse(done ? noError(serial)
                                      : errorResponse(serial, RadioError::GENERIC_FAILURE));
    }
    return ok();
}

ScopedAStatus RadioVoice::acceptCall(int32_t serial) {
    bool done = false;
    for (const auto& call : calls()) {
        if (call.state == kIncoming || call.state == kSetup) {
            done = mModem->qmux.request(kVoice, kAnswerCall, qmi::Tlvs().u8(0x01, call.id))
                           .has_value();
            break;
        }
        if (call.state == kWaiting) {
            done = manageCalls(kHoldActiveAcceptWaitingOrHeld);
            break;
        }
    }
    if (const auto r = respond()) {
        r->acceptCallResponse(done ? noError(serial)
                                   : errorResponse(serial, RadioError::INVALID_STATE));
    }
    return ok();
}

ScopedAStatus RadioVoice::rejectCall(int32_t serial) {
    const bool done = endCallsInStates({kIncoming, kSetup, kWaiting});
    if (const auto r = respond()) {
        r->rejectCallResponse(done ? noError(serial)
                                   : errorResponse(serial, RadioError::INVALID_STATE));
    }
    return ok();
}

ScopedAStatus RadioVoice::hangup(int32_t serial, int32_t gsmIndex) {
    const bool done = mModem->qmux
                              .request(kVoice, kEndCall,
                                       qmi::Tlvs().u8(0x01, static_cast<uint8_t>(gsmIndex)))
                              .has_value();
    if (const auto r = respond()) {
        r->hangupConnectionResponse(done ? noError(serial)
                                         : errorResponse(serial, RadioError::INVALID_STATE));
    }
    return ok();
}

ScopedAStatus RadioVoice::hangupWaitingOrBackground(int32_t serial) {
    const bool done = manageCalls(kReleaseHeldOrWaiting);
    if (const auto r = respond()) {
        r->hangupWaitingOrBackgroundResponse(
                done ? noError(serial) : errorResponse(serial, RadioError::GENERIC_FAILURE));
    }
    return ok();
}

ScopedAStatus RadioVoice::hangupForegroundResumeBackground(int32_t serial) {
    const bool done = manageCalls(kReleaseActiveAcceptHeldOrWaiting);
    if (const auto r = respond()) {
        r->hangupForegroundResumeBackgroundResponse(
                done ? noError(serial) : errorResponse(serial, RadioError::GENERIC_FAILURE));
    }
    return ok();
}

ScopedAStatus RadioVoice::switchWaitingOrHoldingAndActive(int32_t serial) {
    const bool done = manageCalls(kHoldActiveAcceptWaitingOrHeld);
    if (const auto r = respond()) {
        r->switchWaitingOrHoldingAndActiveResponse(
                done ? noError(serial) : errorResponse(serial, RadioError::GENERIC_FAILURE));
    }
    return ok();
}

ScopedAStatus RadioVoice::conference(int32_t serial) {
    const bool done = manageCalls(kMakeConferenceCall);
    if (const auto r = respond()) {
        r->conferenceResponse(done ? noError(serial)
                                   : errorResponse(serial, RadioError::GENERIC_FAILURE));
    }
    return ok();
}

ScopedAStatus RadioVoice::explicitCallTransfer(int32_t serial) {
    const bool done = manageCalls(kExplicitCallTransfer);
    if (const auto r = respond()) {
        r->explicitCallTransferResponse(done ? noError(serial)
                                             : errorResponse(serial, RadioError::GENERIC_FAILURE));
    }
    return ok();
}

ScopedAStatus RadioVoice::separateConnection(int32_t serial, int32_t gsmIndex) {
    const bool done = manageCalls(kHoldAllExceptSpecifiedCall, gsmIndex);
    if (const auto r = respond()) {
        r->separateConnectionResponse(done ? noError(serial)
                                           : errorResponse(serial, RadioError::GENERIC_FAILURE));
    }
    return ok();
}

ScopedAStatus RadioVoice::startDtmf(int32_t serial, const std::string& s) {
    bool done = false;
    if (!s.empty()) {
        const uint8_t dtmf[] = {0xff /* current call */, static_cast<uint8_t>(s[0])};
        done = mModem->qmux.request(kVoice, kStartContDtmf, qmi::Tlvs().add(0x01, dtmf, 2))
                       .has_value();
    }
    if (const auto r = respond()) {
        r->startDtmfResponse(done ? noError(serial)
                                  : errorResponse(serial, RadioError::GENERIC_FAILURE));
    }
    return ok();
}

ScopedAStatus RadioVoice::stopDtmf(int32_t serial) {
    const bool done = mModem->qmux.request(kVoice, kStopContDtmf, qmi::Tlvs().u8(0x01, 0xff))
                              .has_value();
    if (const auto r = respond()) {
        r->stopDtmfResponse(done ? noError(serial)
                                 : errorResponse(serial, RadioError::GENERIC_FAILURE));
    }
    return ok();
}

ScopedAStatus RadioVoice::sendDtmf(int32_t serial, const std::string& s) {
    bool done = !s.empty();
    for (const char c : s) {
        const uint8_t dtmf[] = {0xff, static_cast<uint8_t>(c)};
        done &= mModem->qmux.request(kVoice, kStartContDtmf, qmi::Tlvs().add(0x01, dtmf, 2))
                        .has_value();
        usleep(150000);
        done &= mModem->qmux.request(kVoice, kStopContDtmf, qmi::Tlvs().u8(0x01, 0xff))
                        .has_value();
    }
    if (const auto r = respond()) {
        r->sendDtmfResponse(done ? noError(serial)
                                 : errorResponse(serial, RadioError::GENERIC_FAILURE));
    }
    return ok();
}

ScopedAStatus RadioVoice::getLastCallFailCause(int32_t serial) {
    aidl::LastCallFailCauseInfo info{};
    {
        std::lock_guard lock(mGuard);
        // QMI end reasons are not 3GPP causes; report "normal clearing" with the raw reason
        info.causeCode = aidl::LastCallFailCause::NORMAL;
        info.vendorCause = std::to_string(mLastEndReason);
    }
    if (const auto r = respond()) r->getLastCallFailCauseResponse(noError(serial), info);
    return ok();
}

ScopedAStatus RadioVoice::getMute(int32_t serial) {
    bool muted;
    {
        std::lock_guard lock(mGuard);
        muted = mMuted;
    }
    if (const auto r = respond()) r->getMuteResponse(noError(serial), muted);
    return ok();
}

ScopedAStatus RadioVoice::setMute(int32_t serial, bool enable) {
    {
        std::lock_guard lock(mGuard);
        mMuted = enable;
    }
    if (const auto r = respond()) r->setMuteResponse(noError(serial));
    return ok();
}

ScopedAStatus RadioVoice::getClir(int32_t serial) {
    // n = 0: network default; m = 4: temporary mode presentation allowed
    if (const auto r = respond()) r->getClirResponse(noError(serial), 0, 4);
    return ok();
}

ScopedAStatus RadioVoice::setClir(int32_t serial, int32_t) {
    if (const auto r = respond()) r->setClirResponse(noError(serial));
    return ok();
}

ScopedAStatus RadioVoice::getTtyMode(int32_t serial) {
    if (const auto r = respond()) r->getTtyModeResponse(noError(serial), aidl::TtyMode::OFF);
    return ok();
}

ScopedAStatus RadioVoice::setTtyMode(int32_t serial, aidl::TtyMode) {
    if (const auto r = respond()) r->setTtyModeResponse(noError(serial));
    return ok();
}

ScopedAStatus RadioVoice::getPreferredVoicePrivacy(int32_t serial) {
    if (const auto r = respond()) r->getPreferredVoicePrivacyResponse(noError(serial), false);
    return ok();
}

ScopedAStatus RadioVoice::setPreferredVoicePrivacy(int32_t serial, bool) {
    if (const auto r = respond()) r->setPreferredVoicePrivacyResponse(noError(serial));
    return ok();
}

ScopedAStatus RadioVoice::isVoNrEnabled(int32_t serial) {
    if (const auto r = respond()) r->isVoNrEnabledResponse(noError(serial), false);
    return ok();
}

ScopedAStatus RadioVoice::setVoNrEnabled(int32_t serial, bool) {
    if (const auto r = respond()) r->setVoNrEnabledResponse(notSupported(serial));
    return ok();
}

ScopedAStatus RadioVoice::responseAcknowledgement() {
    return ok();
}

ScopedAStatus RadioVoice::setResponseFunctions(
        const std::shared_ptr<aidl::IRadioVoiceResponse>& response,
        const std::shared_ptr<aidl::IRadioVoiceIndication>& indication) {
    std::lock_guard lock(mGuard);
    mResponse = response;
    mIndication = indication;
    return ok();
}

// ---- not supported yet -------------------------------------------------------------------

ScopedAStatus RadioVoice::cancelPendingUssd(int32_t serial) {
    if (const auto r = respond()) r->cancelPendingUssdResponse(notSupported(serial));
    return ok();
}
ScopedAStatus RadioVoice::exitEmergencyCallbackMode(int32_t serial) {
    if (const auto r = respond()) r->exitEmergencyCallbackModeResponse(noError(serial));
    return ok();
}
ScopedAStatus RadioVoice::getCallForwardStatus(int32_t serial, const aidl::CallForwardInfo&) {
    if (const auto r = respond()) r->getCallForwardStatusResponse(notSupported(serial), {});
    return ok();
}
ScopedAStatus RadioVoice::getCallWaiting(int32_t serial, int32_t) {
    if (const auto r = respond()) r->getCallWaitingResponse(notSupported(serial), false, 0);
    return ok();
}
ScopedAStatus RadioVoice::getClip(int32_t serial) {
    if (const auto r = respond()) r->getClipResponse(notSupported(serial), aidl::ClipStatus::UNKNOWN);
    return ok();
}
ScopedAStatus RadioVoice::handleStkCallSetupRequestFromSim(int32_t serial, bool) {
    if (const auto r = respond()) r->handleStkCallSetupRequestFromSimResponse(notSupported(serial));
    return ok();
}
ScopedAStatus RadioVoice::sendBurstDtmf(int32_t serial, const std::string&, int32_t, int32_t) {
    if (const auto r = respond()) r->sendBurstDtmfResponse(notSupported(serial));
    return ok();
}
ScopedAStatus RadioVoice::sendCdmaFeatureCode(int32_t serial, const std::string&) {
    if (const auto r = respond()) r->sendCdmaFeatureCodeResponse(notSupported(serial));
    return ok();
}
ScopedAStatus RadioVoice::sendUssd(int32_t serial, const std::string&) {
    if (const auto r = respond()) r->sendUssdResponse(notSupported(serial));
    return ok();
}
ScopedAStatus RadioVoice::setCallForward(int32_t serial, const aidl::CallForwardInfo&) {
    if (const auto r = respond()) r->setCallForwardResponse(notSupported(serial));
    return ok();
}
ScopedAStatus RadioVoice::setCallWaiting(int32_t serial, bool, int32_t) {
    if (const auto r = respond()) r->setCallWaitingResponse(notSupported(serial));
    return ok();
}

}  // namespace android::hardware::radio::ef60
