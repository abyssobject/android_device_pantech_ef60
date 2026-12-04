/*
 * SPDX-License-Identifier: Apache-2.0
 */
#include "RadioVoice.h"

#include <algorithm>
#include <optional>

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
constexpr uint16_t kIndicationRegister = 0x0003;
constexpr uint16_t kSetSupsService = 0x0033;
constexpr uint16_t kGetCallWaiting = 0x0034;
constexpr uint16_t kGetCallForwarding = 0x0038;
constexpr uint16_t kAnswerUssd = 0x003b;
constexpr uint16_t kCancelUssd = 0x003c;
constexpr uint16_t kReleaseUssdInd = 0x003d;
constexpr uint16_t kUssdInd = 0x003e;
constexpr uint16_t kOrigUssdNoWait = 0x0043;  // request and its result indication

// USS data coding schemes, user action (QMI VOICE)
constexpr uint8_t kUssAscii = 0x01, kUss8bit = 0x02, kUssUcs2 = 0x03;
constexpr uint8_t kUserActionRequired = 0x02;
// supplementary service actions / reasons (QMI VOICE "set supplementary service")
constexpr uint8_t kSupsActivate = 0x01, kSupsDeactivate = 0x02, kSupsErase = 0x04;
constexpr uint8_t kSupsReasonCallWaiting = 0x0f;

/** UTF-16 code units -> UTF-8 */
std::string utf16ToUtf8(const std::vector<uint16_t>& u) {
    std::string out;
    for (size_t i = 0; i < u.size(); i++) {
        uint32_t c = u[i];
        if (c >= 0xd800 && c < 0xdc00 && i + 1 < u.size() && u[i + 1] >= 0xdc00 &&
            u[i + 1] < 0xe000) {
            c = 0x10000 + ((c - 0xd800) << 10) + (u[i + 1] - 0xdc00);
            i++;
        }
        if (c < 0x80) {
            out += static_cast<char>(c);
        } else if (c < 0x800) {
            out += static_cast<char>(0xc0 | c >> 6);
            out += static_cast<char>(0x80 | (c & 0x3f));
        } else if (c < 0x10000) {
            out += static_cast<char>(0xe0 | c >> 12);
            out += static_cast<char>(0x80 | (c >> 6 & 0x3f));
            out += static_cast<char>(0x80 | (c & 0x3f));
        } else {
            out += static_cast<char>(0xf0 | c >> 18);
            out += static_cast<char>(0x80 | (c >> 12 & 0x3f));
            out += static_cast<char>(0x80 | (c >> 6 & 0x3f));
            out += static_cast<char>(0x80 | (c & 0x3f));
        }
    }
    return out;
}

/**
 * USSD text of an indication: the UTF-16 TLV (host order, element count first) if the modem
 * sent one, else the "USS data" TLV (dcs, len, bytes): ASCII / 8 bit as is, UCS2 big endian.
 */
std::optional<std::string> ussText(const qmi::Tlvs& tlvs, uint8_t ussType, uint8_t utf16Type) {
    if (const auto w = tlvs.find(utf16Type); w && !w->empty()) {
        const size_t n = std::min<size_t>((*w)[0], (w->size() - 1) / 2);
        std::vector<uint16_t> u(n);
        for (size_t i = 0; i < n; i++) u[i] = (*w)[1 + 2 * i] | (*w)[2 + 2 * i] << 8;
        return utf16ToUtf8(u);
    }
    const auto d = tlvs.find(ussType);
    if (!d || d->size() < 2) return std::nullopt;
    const uint8_t dcs = (*d)[0];
    const size_t len = std::min<size_t>((*d)[1], d->size() - 2);
    const uint8_t* p = d->data() + 2;
    if (dcs == kUssUcs2) {
        std::vector<uint16_t> u(len / 2);
        for (size_t i = 0; i < u.size(); i++) u[i] = p[2 * i] << 8 | p[2 * i + 1];
        return utf16ToUtf8(u);
    }
    std::string s;
    for (size_t i = 0; i < len; i++) {
        // 8 bit data is taken as Latin-1
        if (p[i] < 0x80 || dcs == kUssAscii) {
            s += static_cast<char>(p[i] & 0x7f);
        } else {
            s += static_cast<char>(0xc0 | p[i] >> 6);
            s += static_cast<char>(0x80 | (p[i] & 0x3f));
        }
    }
    (void)kUss8bit;
    return s;
}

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

void RadioVoice::setup() {
    // USSD and supplementary service notifications are off by default
    qmi::Tlvs tlvs;
    tlvs.u8(0x12, 1);  // supplementary service notification events
    tlvs.u8(0x16, 1);  // USSD notification events
    uint16_t error = 0;
    if (!mModem->qmux.request(kVoice, kIndicationRegister, tlvs, &error)) {
        LOG(WARNING) << "VOICE indication register: QMI error " << error;
    }
}

void RadioVoice::onUssdIndication(uint16_t msg, const qmi::Tlvs& tlvs) {
    const auto ind = indicate();
    aidl::UssdModeType mode = aidl::UssdModeType::NOTIFY;
    std::string text;
    if (msg == kReleaseUssdInd) {
        std::lock_guard lock(mGuard);
        mUssdSession = false;
        mode = aidl::UssdModeType::NW_RELEASE;
    } else if (msg == kUssdInd) {
        // network initiated, or a further step of our session
        const bool reply = tlvs.u8(0x01).value_or(0) == kUserActionRequired;
        text = ussText(tlvs, 0x10, 0x11).value_or("");
        std::lock_guard lock(mGuard);
        mUssdSession = reply;
        mode = reply ? aidl::UssdModeType::REQUEST : aidl::UssdModeType::NOTIFY;
    } else {  // result of our "originate USSD no wait"
        const auto err = tlvs.find(0x10);
        const auto t = ussText(tlvs, 0x12, 0x14);
        std::lock_guard lock(mGuard);
        if ((err && err->size() >= 2 && ((*err)[0] | (*err)[1] << 8) != 0) || !t) {
            mUssdSession = false;
            mode = aidl::UssdModeType::NOT_SUPPORTED;
        } else {
            // the network's answer; it may still expect a reply (menus), so keep the session
            // open until the network releases it or the user cancels
            text = *t;
            mUssdSession = true;
            mode = aidl::UssdModeType::REQUEST;
        }
    }
    LOG(INFO) << "USSD indication " << msg << " mode " << static_cast<int>(mode);
    if (ind) ind->onUssd(RadioIndicationType::UNSOLICITED, mode, text);
}

void RadioVoice::onIndication(uint16_t msg, const qmi::Tlvs& tlvs) {
    if (msg == kUssdInd || msg == kReleaseUssdInd || msg == kOrigUssdNoWait) {
        onUssdIndication(msg, tlvs);
        return;
    }
    if (msg != kAllCallStatusInd) return;
    bool ringing = false;
    if (const auto info = tlvs.find(0x01); info && !info->empty()) {
        // num(1), per call: id state type direction mode mpty als
        for (size_t i = 0; i < (*info)[0] && 1 + i * 7 + 7 <= info->size(); i++) {
            const uint8_t* c = info->data() + 1 + i * 7;
            if (c[1] == kIncoming) ringing = true;
            // type 0 voice, 2 voice over IP (the modem's IMS), 9 emergency; mode 3 UMTS, 4 LTE
            LOG(INFO) << "Call " << static_cast<int>(c[0]) << ": state " << static_cast<int>(c[1])
                      << " type " << static_cast<int>(c[2]) << " mode " << static_cast<int>(c[4]);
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
    const bool done = mModem->qmux.request(kVoice, kCancelUssd, qmi::Tlvs(), nullptr, 20000)
                              .has_value();
    {
        std::lock_guard lock(mGuard);
        mUssdSession = false;
    }
    if (const auto r = respond()) {
        r->cancelPendingUssdResponse(done ? noError(serial)
                                          : errorResponse(serial, RadioError::GENERIC_FAILURE));
    }
    return ok();
}
ScopedAStatus RadioVoice::exitEmergencyCallbackMode(int32_t serial) {
    if (const auto r = respond()) r->exitEmergencyCallbackModeResponse(noError(serial));
    return ok();
}
ScopedAStatus RadioVoice::getCallForwardStatus(int32_t serial, const aidl::CallForwardInfo& in) {
    std::vector<aidl::CallForwardInfo> list;
    bool done = false;
    if (in.reason >= 0 && in.reason <= 5) {
        qmi::Tlvs tlvs;
        tlvs.u8(0x01, static_cast<uint8_t>(in.reason + 1));  // 27.007 reason -> QMI reason
        if (in.serviceClass > 0) tlvs.u8(0x10, static_cast<uint8_t>(in.serviceClass));
        uint16_t error = 0;
        const auto resp = mModem->qmux.request(kVoice, kGetCallForwarding, tlvs, &error, 30000);
        done = resp.has_value();
        if (!done) LOG(WARNING) << "VOICE get call forwarding: QMI error " << error;
        // forwarding info: num(1), per entry: active(1) class(1) len(1) number timer(1)
        if (resp) {
            if (const auto info = resp->find(0x10); info && !info->empty()) {
                size_t o = 1;
                for (size_t i = 0; i < (*info)[0] && o + 3 <= info->size(); i++) {
                    const size_t len = std::min<size_t>((*info)[o + 2], info->size() - o - 3);
                    aidl::CallForwardInfo cf{};
                    cf.status = (*info)[o] ? 1 : 0;
                    cf.reason = in.reason;
                    cf.serviceClass = (*info)[o + 1];
                    cf.number.assign(info->begin() + o + 3, info->begin() + o + 3 + len);
                    cf.toa = (!cf.number.empty() && cf.number[0] == '+') ? 145 : 129;
                    cf.timeSeconds = o + 3 + len < info->size() ? (*info)[o + 3 + len] : 0;
                    list.push_back(cf);
                    o += 4 + len;
                }
            }
            if (list.empty()) {
                aidl::CallForwardInfo cf{};
                cf.status = 0;
                cf.reason = in.reason;
                cf.serviceClass = in.serviceClass;
                list.push_back(cf);
            }
        }
    }
    if (const auto r = respond()) {
        r->getCallForwardStatusResponse(
                done ? noError(serial) : errorResponse(serial, RadioError::GENERIC_FAILURE), list);
    }
    return ok();
}
ScopedAStatus RadioVoice::getCallWaiting(int32_t serial, int32_t serviceClass) {
    qmi::Tlvs tlvs;
    if (serviceClass > 0) tlvs.u8(0x10, static_cast<uint8_t>(serviceClass));
    uint16_t error = 0;
    const auto resp = mModem->qmux.request(kVoice, kGetCallWaiting, tlvs, &error, 30000);
    if (!resp) LOG(WARNING) << "VOICE get call waiting: QMI error " << error;
    // service class bit mask of the classes for which call waiting is active (0: off)
    const int active = resp ? resp->u8(0x10).value_or(0) : 0;
    if (const auto r = respond()) {
        r->getCallWaitingResponse(
                resp ? noError(serial) : errorResponse(serial, RadioError::GENERIC_FAILURE),
                active != 0, active);
    }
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
ScopedAStatus RadioVoice::sendUssd(int32_t serial, const std::string& ussd) {
    // Only reached on a user action (dialer code or a reply in the USSD dialog). Codes and
    // replies are ASCII digits / * / #; anything else is refused. The text is not logged.
    const bool ascii = !ussd.empty() && ussd.size() <= 182 &&
                       std::all_of(ussd.begin(), ussd.end(),
                                   [](char c) { return c > 0 && static_cast<unsigned char>(c) < 0x80; });
    bool done = false;
    if (ascii) {
        std::vector<uint8_t> uss = {kUssAscii, static_cast<uint8_t>(ussd.size())};
        uss.insert(uss.end(), ussd.begin(), ussd.end());
        bool session;
        {
            std::lock_guard lock(mGuard);
            session = mUssdSession;
        }
        uint16_t error = 0;
        // a reply within a session the network keeps open, else a new request; the network's
        // answer comes as an indication (see onUssdIndication)
        done = mModem->qmux.request(kVoice, session ? kAnswerUssd : kOrigUssdNoWait,
                                    qmi::Tlvs().add(0x01, uss.data(), uss.size()), &error, 30000)
                       .has_value();
        LOG(INFO) << "USSD " << (session ? "answer" : "request") << (done ? " sent" : " failed ")
                  << (done ? "" : std::to_string(error));
    }
    if (const auto r = respond()) {
        r->sendUssdResponse(done    ? noError(serial)
                            : ascii ? errorResponse(serial, RadioError::GENERIC_FAILURE)
                                    : errorResponse(serial, RadioError::INVALID_ARGUMENTS));
    }
    return ok();
}
ScopedAStatus RadioVoice::setCallForward(int32_t serial, const aidl::CallForwardInfo& cf) {
    // Activate / deactivate / erase an existing forwarding. Registering a new number needs the
    // number TLV of "set supplementary service", whose layout is not verified: not supported.
    uint8_t action = 0;
    switch (cf.status) {
        case 0: action = kSupsDeactivate; break;
        case 1: action = cf.number.empty() ? kSupsActivate : 0; break;
        case 4: action = kSupsErase; break;
        default: break;
    }
    bool done = false;
    const bool supported = action != 0 && cf.reason >= 0 && cf.reason <= 5;
    if (supported) {
        const uint8_t info[] = {action, static_cast<uint8_t>(cf.reason + 1)};
        qmi::Tlvs tlvs;
        tlvs.add(0x01, info, sizeof(info));
        if (cf.serviceClass > 0) tlvs.u8(0x10, static_cast<uint8_t>(cf.serviceClass));
        uint16_t error = 0;
        done = mModem->qmux.request(kVoice, kSetSupsService, tlvs, &error, 30000).has_value();
        if (!done) LOG(WARNING) << "VOICE set call forwarding: QMI error " << error;
    }
    if (const auto r = respond()) {
        r->setCallForwardResponse(done        ? noError(serial)
                                  : supported ? errorResponse(serial, RadioError::GENERIC_FAILURE)
                                              : notSupported(serial));
    }
    return ok();
}
ScopedAStatus RadioVoice::setCallWaiting(int32_t serial, bool enable, int32_t serviceClass) {
    const uint8_t info[] = {enable ? kSupsActivate : kSupsDeactivate, kSupsReasonCallWaiting};
    qmi::Tlvs tlvs;
    tlvs.add(0x01, info, sizeof(info));
    if (serviceClass > 0) tlvs.u8(0x10, static_cast<uint8_t>(serviceClass));
    uint16_t error = 0;
    const bool done = mModem->qmux.request(kVoice, kSetSupsService, tlvs, &error, 30000).has_value();
    if (!done) LOG(WARNING) << "VOICE set call waiting: QMI error " << error;
    if (const auto r = respond()) {
        r->setCallWaitingResponse(done ? noError(serial)
                                       : errorResponse(serial, RadioError::GENERIC_FAILURE));
    }
    return ok();
}

}  // namespace android::hardware::radio::ef60
