/*
 * SPDX-License-Identifier: Apache-2.0
 */
#include "Ef60Radio.h"

#include <aidl/android/hardware/radio/RadioConst.h>
#include <aidl/android/hardware/radio/RadioIndicationType.h>
#include <aidl/android/hardware/radio/sim/CardStatus.h>
#include <android-base/stringprintf.h>
#include <libminradio/debug.h>
#include <libnetdevice/libnetdevice.h>
#include <libminradio/network/structs.h>
#include <libminradio/response.h>

#define RADIO_MODULE "Ef60"

namespace android::hardware::radio::ef60 {

using ::aidl::android::hardware::radio::RadioConst;
using ::aidl::android::hardware::radio::RadioError;
using ::aidl::android::hardware::radio::RadioIndicationType;
using ::aidl::android::hardware::radio::RadioTechnology;
using ::android::base::StringPrintf;
using ::android::hardware::radio::minimal::errorResponse;
using ::android::hardware::radio::minimal::noError;
using ::ndk::ScopedAStatus;
namespace aidlConfig = ::aidl::android::hardware::radio::config;
namespace aidlData = ::aidl::android::hardware::radio::data;
namespace aidlModem = ::aidl::android::hardware::radio::modem;
namespace aidlNetwork = ::aidl::android::hardware::radio::network;
namespace aidlSim = ::aidl::android::hardware::radio::sim;
constexpr auto ok = &ScopedAStatus::ok;

namespace {

// QMI message ids
constexpr uint16_t kDmsGetRevision = 0x0023;
constexpr uint16_t kDmsGetSerialNumbers = 0x0025;
constexpr uint16_t kDmsGetOperatingMode = 0x002d;
constexpr uint16_t kDmsSetOperatingMode = 0x002e;
constexpr uint16_t kDmsUimGetImsi = 0x0043;
constexpr uint16_t kUimGetCardStatus = 0x002f;
constexpr uint16_t kNasGetSignalStrength = 0x0020;
constexpr uint16_t kNasGetServingSystem = 0x0024;
constexpr uint16_t kNasSetEventReport = 0x0002;
constexpr uint16_t kNasGetSignalInfo = 0x004f;
constexpr uint16_t kNasRegisterIndications = 0x0003;
constexpr uint16_t kNasConfigSignalInfo = 0x0050;

constexpr uint16_t kUimReadTransparent = 0x0020;
constexpr uint16_t kUimReadRecord = 0x0021;
constexpr uint16_t kUimGetFileAttributes = 0x0024;
constexpr uint16_t kUimSetPinProtection = 0x0025;
constexpr uint16_t kUimVerifyPin = 0x0026;
constexpr uint16_t kUimUnblockPin = 0x0027;
constexpr uint16_t kUimChangePin = 0x0028;
constexpr uint16_t kUimGetServiceStatus = 0x0036;
constexpr uint8_t kPin1 = 1;
constexpr uint16_t kDmsGetCapabilities = 0x0020;
constexpr uint16_t kNasNetworkScan = 0x0021;
constexpr uint16_t kNasInitiateNetworkRegister = 0x0022;
constexpr uint16_t kNasSetSystemSelectionPreference = 0x0033;
constexpr uint16_t kNasGetSystemSelectionPreference = 0x0034;
// QMI errors
constexpr uint16_t kQmiErrIncorrectPin = 12;
constexpr uint16_t kQmiErrNoEffect = 26;
constexpr uint16_t kQmiErrPinBlocked = 35;
constexpr uint16_t kQmiErrPinPermBlocked = 36;
// QMI mode preference bits
constexpr uint16_t kModeCdma = 1 << 0;
constexpr uint16_t kModeEvdo = 1 << 1;
constexpr uint16_t kModeGsm = 1 << 2;
constexpr uint16_t kModeUmts = 1 << 3;
constexpr uint16_t kModeLte = 1 << 4;
// android.hardware.radio.RadioAccessFamily, grouped the way the modem sees it
constexpr int32_t kRafGsm = 1 << 16 | 1 << 1 | 1 << 2;                       // GSM GPRS EDGE
constexpr int32_t kRafUmts = 1 << 3 | 1 << 9 | 1 << 10 | 1 << 11 | 1 << 15;  // UMTS HSxPA HSPA+
constexpr int32_t kRafLte = 1 << 14 | 1 << 19;                               // LTE LTE_CA
constexpr int32_t kRafCdma = 1 << 4 | 1 << 5 | 1 << 6;                       // IS95A/B 1xRTT
constexpr int32_t kRafEvdo = 1 << 7 | 1 << 8 | 1 << 12 | 1 << 13;            // EVDO 0/A/B eHRPD

// UIM session types
constexpr uint8_t kSessionPrimaryGw = 0;  // files of the GSM/UMTS subscription (ADF, 7FFF)
constexpr uint8_t kSessionCardSlot1 = 6;  // files addressed from the MF of the card in slot 1

// SIM commands of IRadioSim.iccIoForApp (3GPP TS 51.011 instruction bytes)
constexpr int kCommandReadBinary = 0xb0;
constexpr int kCommandReadRecord = 0xb2;
constexpr int kCommandGetResponse = 0xc0;

constexpr uint8_t kModeOnline = 0;
constexpr uint8_t kModeLowPower = 1;

// QMI NAS radio interface numbers
constexpr uint8_t kRadioIfGsm = 4;
constexpr uint8_t kRadioIfUmts = 5;
constexpr uint8_t kRadioIfLte = 8;

std::string toHex(const uint8_t* p, size_t n) {
    std::string s;
    for (size_t i = 0; i < n; i++) s += StringPrintf("%02X", p[i]);
    return s;
}

aidlSim::PinState pinState(uint8_t qmi) {
    switch (qmi) {
        case 1: return aidlSim::PinState::ENABLED_NOT_VERIFIED;
        case 2: return aidlSim::PinState::ENABLED_VERIFIED;
        case 3: return aidlSim::PinState::DISABLED;
        case 4: return aidlSim::PinState::ENABLED_BLOCKED;
        case 5: return aidlSim::PinState::ENABLED_PERM_BLOCKED;
        default: return aidlSim::PinState::UNKNOWN;
    }
}

int appState(uint8_t qmi) {
    switch (qmi) {
        case 1: return aidlSim::AppStatus::APP_STATE_DETECTED;
        case 2: return aidlSim::AppStatus::APP_STATE_PIN;
        case 3:
        case 5: return aidlSim::AppStatus::APP_STATE_PUK;
        case 4: return aidlSim::AppStatus::APP_STATE_SUBSCRIPTION_PERSO;
        case 7: return aidlSim::AppStatus::APP_STATE_READY;
        default: return aidlSim::AppStatus::APP_STATE_UNKNOWN;
    }
}

int cardStateForFramework(const CardInfo& card) {
    // A slot without a card answers "error, no ATR received" on this modem: that is "absent".
    if (!card.valid || card.cardState != 1) return aidlSim::CardStatus::STATE_ABSENT;
    return aidlSim::CardStatus::STATE_PRESENT;
}

/**
 * Session and file TLVs of a UIM file request. pathHex is the framework's path, e.g. "3F007FFF":
 * QMI wants each 16-bit file id of the path little-endian.
 */
qmi::Tlvs uimFileRequest(uint8_t session, int fileId, const std::string& pathHex) {
    qmi::Tlvs tlvs;
    const uint8_t sessionInfo[] = {session, 0 /* no AID */};
    tlvs.add(0x01, sessionInfo, sizeof(sessionInfo));
    qmi::Bytes file = {static_cast<uint8_t>(fileId), static_cast<uint8_t>(fileId >> 8), 0};
    for (size_t i = 0; i + 4 <= pathHex.size(); i += 4) {
        const unsigned id = strtoul(pathHex.substr(i, 4).c_str(), nullptr, 16);
        file.push_back(id & 0xff);
        file.push_back(id >> 8);
    }
    file[2] = file.size() - 3;
    tlvs.add(0x02, file.data(), file.size());
    return tlvs;
}

/** Appends a length byte and the characters: how QMI carries a PIN or PUK. */
void appendCode(qmi::Bytes& bytes, const std::string& code) {
    bytes.push_back(code.size());
    bytes.insert(bytes.end(), code.begin(), code.end());
}

/** A PIN/PUK the card can take at all (4 to 8 digits). */
bool plausibleCode(const std::string& code) {
    return code.size() >= 4 && code.size() <= 8 &&
           std::all_of(code.begin(), code.end(), [](char c) { return c >= '0' && c <= '9'; });
}

bool containsIgnoreCase(const std::string& haystack, const std::string& needle) {
    return std::search(haystack.begin(), haystack.end(), needle.begin(), needle.end(),
                       [](char a, char b) { return toupper(a) == toupper(b); }) != haystack.end();
}

/** dBm to the 0..31 scale of 3GPP TS 27.007 (99 = unknown). */
int toAsu(int dbm) {
    if (dbm >= 0 || dbm < -120) return 99;
    return std::clamp((dbm + 113) / 2, 0, 31);
}

}  // namespace

// ---- Modem ---------------------------------------------------------------------------------

int Modem::operatingMode() {
    const auto resp = qmux.request(qmi::DMS, kDmsGetOperatingMode);
    if (!resp) return -1;
    return resp->u8(0x01).value_or(0xff);
}

bool Modem::setOperatingMode(uint8_t mode) {
    uint16_t error = 0;
    const auto resp = qmux.request(qmi::DMS, kDmsSetOperatingMode, qmi::Tlvs().u8(0x01, mode),
                                   &error, 20000);
    if (!resp) LOG(ERROR) << "Set operating mode " << static_cast<int>(mode) << " failed: " << error;
    return resp.has_value();
}

CardInfo Modem::cardInfo() {
    CardInfo card;
    const auto resp = qmux.request(qmi::UIM, kUimGetCardStatus);
    if (!resp) return card;
    const auto v = resp->find(0x10);
    // index_gw_pri(2) index_1x_pri(2) index_gw_sec(2) index_1x_sec(2) num_slot(1), per slot:
    // card_state upin_state upin_retries upuk_retries error_code num_app, per application:
    // type state perso_state perso_feature perso_retries perso_unblock_retries aid_len aid[]
    // univ_pin pin1_state pin1_retries puk1_retries pin2_state pin2_retries puk2_retries
    if (!v || v->size() < 15 || (*v)[8] < 1) return card;
    const auto& b = *v;
    const uint16_t gwPri = b[0] | b[1] << 8;
    card.valid = true;
    card.cardState = b[9];
    card.errorCode = b[13];
    size_t o = 15;
    for (int i = 0; i < b[14]; i++) {
        if (o + 7 > b.size()) break;
        CardInfo::App app;
        app.type = b[o];
        app.state = b[o + 1];
        const size_t aidLen = b[o + 6];
        if (o + 7 + aidLen + 7 > b.size()) break;
        app.aid = toHex(&b[o + 7], aidLen);
        app.pin1State = b[o + 7 + aidLen + 1];
        app.pin2State = b[o + 7 + aidLen + 4];
        card.apps.push_back(app);
        o += 7 + aidLen + 7;
    }
    // high byte: slot (0 = first), low byte: application
    if (gwPri != 0xffff && (gwPri >> 8) == 0 && (gwPri & 0xff) < card.apps.size()) {
        card.gwAppIndex = gwPri & 0xff;
    }
    return card;
}

std::string Modem::iccid(const CardInfo& card) {
    std::lock_guard lock(mIccidGuard);
    if (!card.valid || card.cardState != 1) {
        mIccid.clear();
        return "";
    }
    if (!mIccid.empty()) return mIccid;
    // EF_ICCID (2FE2) under the MF: 10 bytes, BCD with swapped nibbles, padded with F
    auto req = uimFileRequest(kSessionCardSlot1, 0x2fe2, "3F00");
    const uint8_t whole[] = {0, 0, 0, 0};  // offset 0, length 0 = the whole file
    req.add(0x03, whole, sizeof(whole));
    const auto resp = qmux.request(qmi::UIM, kUimReadTransparent, req);
    const auto data = resp ? resp->find(0x11) : std::nullopt;
    if (!data || data->size() < 2) return "";
    std::string iccid;
    bool padding = false;
    for (size_t i = 2; i < data->size() && !padding; i++) {
        for (const int nibble : {(*data)[i] & 0xf, (*data)[i] >> 4}) {
            if (nibble > 9) {
                padding = true;
                break;
            }
            iccid += static_cast<char>('0' + nibble);
        }
    }
    mIccid = iccid;
    return mIccid;
}

// ---- IRadioConfig --------------------------------------------------------------------------

ScopedAStatus RadioConfig::getSimSlotsStatus(int32_t serial) {
    LOG_CALL;
    const CardInfo card = mModem->cardInfo();
    aidlConfig::SimSlotStatus slot{
            .cardState = cardStateForFramework(card),
            .atr = "",
            .eid = "",
            .portInfo = {{
                    .iccId = mModem->iccid(card),
                    .logicalSlotId = 0,
                    .portActive = true,
            }},
    };
    respond()->getSimSlotsStatusResponse(noError(serial), {slot});
    return ok();
}

// ---- IRadioModem ---------------------------------------------------------------------------

RadioModem::RadioModem(std::shared_ptr<minimal::SlotContext> context, std::shared_ptr<Modem> modem)
    : minimal::RadioModem(context, {{RadioTechnology::GSM, RadioTechnology::UMTS,
                                     RadioTechnology::HSPA, RadioTechnology::LTE}}),
      mModem(std::move(modem)) {}

void RadioModem::onUpdatedResponseFunctions() {
    indicate()->rilConnected(RadioIndicationType::UNSOLICITED);
    const int mode = mModem->operatingMode();
    indicate()->radioStateChanged(RadioIndicationType::UNSOLICITED,
                                  mode < 0 ? aidlModem::RadioState::UNAVAILABLE
                                           : mode == kModeOnline ? aidlModem::RadioState::ON
                                                                 : aidlModem::RadioState::OFF);
}

void RadioModem::onOperatingMode(uint8_t mode) {
    indicate()->radioStateChanged(RadioIndicationType::UNSOLICITED,
                                  mode == kModeOnline ? aidlModem::RadioState::ON
                                                      : aidlModem::RadioState::OFF);
}

ScopedAStatus RadioModem::getBasebandVersion(int32_t serial) {
    LOG_CALL;
    const auto resp = mModem->qmux.request(qmi::DMS, kDmsGetRevision);
    // The modem's revision: "M8974A-AAAANAZM-1.0.190113  1  [Sep 08 2014 04:00:00]". The
    // framework keeps the last 45 characters only (GsmCdmaPhone, half a property value), which
    // cuts the front of the build name off. Report the build name and its date, both as the
    // modem gave them, without the padding and the time of day.
    std::string version = resp ? resp->string(0x01).value_or("") : "";
    if (version.size() > 45) {
        const size_t nameEnd = version.find(' ');
        const size_t dateStart = version.find('[');
        if (nameEnd != std::string::npos && dateStart != std::string::npos &&
            version.size() >= dateStart + 12) {
            version = version.substr(0, nameEnd) + " " + version.substr(dateStart, 12) + "]";
        }
    }
    respond()->getBasebandVersionResponse(
            resp ? noError(serial) : errorResponse(serial, RadioError::MODEM_ERR), version);
    return ok();
}

ScopedAStatus RadioModem::getImei(int32_t serial) {
    LOG_CALL;
    // The identity goes to the framework only; it is never written to the log.
    const auto resp = mModem->qmux.request(qmi::DMS, kDmsGetSerialNumbers);
    const auto imei = resp ? resp->string(0x11) : std::nullopt;
    if (!imei) {
        respond()->getImeiResponse(errorResponse(serial, RadioError::MODEM_ERR), {});
        return ok();
    }
    aidlModem::ImeiInfo info{
            .type = aidlModem::ImeiInfo::ImeiType::PRIMARY,
            .imei = *imei,
            .svn = resp->string(0x13).value_or("00"),
    };
    respond()->getImeiResponse(noError(serial), info);
    return ok();
}

ScopedAStatus RadioModem::setRadioPower(int32_t serial, bool powerOn, bool forEmergencyCall,
                                        bool preferredForEmergencyCall) {
    LOG_CALL << powerOn << " " << forEmergencyCall << " " << preferredForEmergencyCall;
    const bool done = mModem->setOperatingMode(powerOn ? kModeOnline : kModeLowPower);
    respond()->setRadioPowerResponse(done ? noError(serial)
                                          : errorResponse(serial, RadioError::MODEM_ERR));
    if (done) {
        indicate()->radioStateChanged(RadioIndicationType::UNSOLICITED,
                                      powerOn ? aidlModem::RadioState::ON
                                              : aidlModem::RadioState::OFF);
    }
    return ok();
}

// ---- IRadioSim -----------------------------------------------------------------------------

RadioSim::RadioSim(std::shared_ptr<minimal::SlotContext> context, std::shared_ptr<Modem> modem)
    : minimal::RadioSim(context), mModem(std::move(modem)) {}

void RadioSim::onCardStatusChanged() {
    indicate()->simStatusChanged(RadioIndicationType::UNSOLICITED);
}

ScopedAStatus RadioSim::getIccCardStatus(int32_t serial) {
    LOG_CALL;
    const CardInfo card = mModem->cardInfo();
    aidlSim::CardStatus status{
            .cardState = cardStateForFramework(card),
            .universalPinState = aidlSim::PinState::UNKNOWN,
            .gsmUmtsSubscriptionAppIndex = -1,
            .cdmaSubscriptionAppIndex = -1,
            .imsSubscriptionAppIndex = -1,
            .applications = {},
            .atr = "",
            .iccid = "",
            .eid = "",
            .slotMap = {.physicalSlotId = 0, .portId = 0},
            .supportedMepMode = aidlConfig::MultipleEnabledProfilesMode::NONE,
    };
    if (status.cardState == aidlSim::CardStatus::STATE_PRESENT) {
        for (const auto& app : card.apps) {
            status.applications.push_back(aidlSim::AppStatus{
                    .appType = app.type <= 5 ? app.type : aidlSim::AppStatus::APP_TYPE_UNKNOWN,
                    .appState = appState(app.state),
                    .persoSubstate = app.state == 7 ? aidlSim::PersoSubstate::READY
                                                    : aidlSim::PersoSubstate::UNKNOWN,
                    .aidPtr = app.aid,
                    .appLabelPtr = "",
                    .pin1Replaced = false,
                    .pin1 = pinState(app.pin1State),
                    .pin2 = pinState(app.pin2State),
            });
        }
        status.gsmUmtsSubscriptionAppIndex = card.gwAppIndex;
        status.iccid = mModem->iccid(card);
    }
    LOG(INFO) << "Card: " << (card.valid ? "" : "no answer, ") << "state "
              << static_cast<int>(card.cardState) << " error " << static_cast<int>(card.errorCode)
              << " applications " << card.apps.size();
    respond()->getIccCardStatusResponse(noError(serial), status);
    return ok();
}

ScopedAStatus RadioSim::getImsiForApp(int32_t serial, const std::string& aid) {
    LOG_CALL << aid;
    const auto resp = mModem->qmux.request(qmi::DMS, kDmsUimGetImsi);
    const auto imsi = resp ? resp->string(0x01) : std::nullopt;
    respond()->getImsiForAppResponse(
            imsi ? noError(serial) : errorResponse(serial, RadioError::SIM_ABSENT),
            imsi.value_or(""));
    return ok();
}

ScopedAStatus RadioSim::iccIoForApp(int32_t serial, const aidlSim::IccIo& iccIo) {
    // File contents are subscriber data: only the command and the file id are logged.
    LOG_CALL << std::hex << iccIo.command << " file " << iccIo.fileId << " path " << iccIo.path
             << std::dec << " p1 " << iccIo.p1 << " p2 " << iccIo.p2 << " p3 " << iccIo.p3;

    // Files of the USIM/SIM application (ADF 7FFF, or an AID given) belong to the primary
    // GSM/UMTS provisioning session; files reached from the MF (ICCID, DF_TELECOM) to the card.
    const bool provisioning = !iccIo.aid.empty() || containsIgnoreCase(iccIo.path, "7FFF");
    auto req = uimFileRequest(provisioning ? kSessionPrimaryGw : kSessionCardSlot1, iccIo.fileId,
                              iccIo.path);
    uint16_t message = 0;
    switch (iccIo.command) {
        case kCommandGetResponse:
            message = kUimGetFileAttributes;
            break;
        case kCommandReadBinary: {
            const uint16_t offset = (iccIo.p1 & 0xff) << 8 | (iccIo.p2 & 0xff);
            const uint8_t read[] = {static_cast<uint8_t>(offset), static_cast<uint8_t>(offset >> 8),
                                    static_cast<uint8_t>(iccIo.p3), 0};
            req.add(0x03, read, sizeof(read));
            message = kUimReadTransparent;
            break;
        }
        case kCommandReadRecord: {
            const uint8_t read[] = {static_cast<uint8_t>(iccIo.p1), 0,
                                    static_cast<uint8_t>(iccIo.p3), 0};
            req.add(0x03, read, sizeof(read));
            message = kUimReadRecord;
            break;
        }
        default:
            // nothing is written to the card (UPDATE BINARY / UPDATE RECORD and the rest)
            LOG(WARNING) << "iccIoForApp: command 0x" << std::hex << iccIo.command
                         << " is not supported";
            respond()->iccIoForAppResponse(
                    errorResponse(serial, RadioError::REQUEST_NOT_SUPPORTED), {});
            return ok();
    }

    uint16_t qmiError = 0;
    const auto resp = mModem->qmux.request(qmi::UIM, message, req, &qmiError);
    if (!resp) {
        // The framework probes many optional files: answer like a card would, "file not found".
        LOG(INFO) << "iccIoForApp: file " << std::hex << iccIo.fileId << " QMI error " << qmiError;
        respond()->iccIoForAppResponse(noError(serial), {.sw1 = 0x6a, .sw2 = 0x82, .simResponse = ""});
        return ok();
    }

    aidlSim::IccIoResult result{.sw1 = 0x90, .sw2 = 0x00, .simResponse = ""};
    if (const auto sw = resp->find(0x10); sw && sw->size() >= 2) {
        result.sw1 = (*sw)[0];
        result.sw2 = (*sw)[1];
    }
    if (const auto v = resp->find(0x11)) {
        if (message == kUimGetFileAttributes) {
            // file_size(2) file_id(2) file_type(1) rec_size(2) rec_count(2), five security
            // attributes of (1 + 2) bytes, then raw_len(2) and the card's own response (FCP)
            constexpr size_t kRawLen = 9 + 5 * 3;
            if (v->size() >= kRawLen + 2) {
                const size_t n = std::min<size_t>((*v)[kRawLen] | (*v)[kRawLen + 1] << 8,
                                                  v->size() - kRawLen - 2);
                result.simResponse = toHex(v->data() + kRawLen + 2, n);
            }
        } else if (v->size() >= 2) {
            const size_t n = std::min<size_t>((*v)[0] | (*v)[1] << 8, v->size() - 2);
            result.simResponse = toHex(v->data() + 2, n);
        }
    }
    respond()->iccIoForAppResponse(noError(serial), result);
    return ok();
}

// PIN and PUK values are never logged, only that the request was made and how it ended.
RadioError RadioSim::pinRequest(uint16_t message, const qmi::Bytes& pinTlv, bool unblock,
                                int32_t* retries) {
    *retries = -1;
    if (cardStateForFramework(mModem->cardInfo()) != aidlSim::CardStatus::STATE_PRESENT) {
        return RadioError::SIM_ABSENT;
    }
    qmi::Tlvs req;
    const uint8_t session[] = {kSessionPrimaryGw, 0 /* no AID */};
    req.add(0x01, session, sizeof(session));
    req.add(0x02, pinTlv.data(), pinTlv.size());
    uint16_t error = 0;
    qmi::Tlvs failed;
    const auto resp = mModem->qmux.request(qmi::UIM, message, req, &error, 5000, &failed);
    // attempts left: verify (PIN), unblock (PUK)
    if (const auto left = (resp ? *resp : failed).find(0x10); left && left->size() >= 2) {
        *retries = (*left)[unblock ? 1 : 0];
    }
    if (resp) return RadioError::NONE;
    LOG(WARNING) << "UIM PIN request 0x" << std::hex << message << std::dec << " failed: QMI error "
                 << error << ", attempts left " << *retries;
    switch (error) {
        case kQmiErrIncorrectPin:
        case kQmiErrPinBlocked:
        case kQmiErrPinPermBlocked:
            return RadioError::PASSWORD_INCORRECT;
        case 0xffff:
            return RadioError::MODEM_ERR;
        default:
            return RadioError::SIM_ERR;
    }
}

ScopedAStatus RadioSim::supplyIccPinForApp(int32_t serial, const std::string& pin,
                                           const std::string&) {
    LOG_CALL;
    int32_t retries = -1;
    RadioError error = RadioError::PASSWORD_INCORRECT;
    if (plausibleCode(pin)) {
        qmi::Bytes tlv = {kPin1};
        appendCode(tlv, pin);
        error = pinRequest(kUimVerifyPin, tlv, false, &retries);
    }
    respond()->supplyIccPinForAppResponse(errorResponse(serial, error), retries);
    return ok();
}

ScopedAStatus RadioSim::supplyIccPukForApp(int32_t serial, const std::string& puk,
                                           const std::string& pin, const std::string&) {
    LOG_CALL;
    int32_t retries = -1;
    RadioError error = RadioError::PASSWORD_INCORRECT;
    if (plausibleCode(puk) && plausibleCode(pin)) {
        qmi::Bytes tlv = {kPin1};
        appendCode(tlv, puk);
        appendCode(tlv, pin);
        error = pinRequest(kUimUnblockPin, tlv, true, &retries);
    }
    respond()->supplyIccPukForAppResponse(errorResponse(serial, error), retries);
    return ok();
}

ScopedAStatus RadioSim::changeIccPinForApp(int32_t serial, const std::string& oldPin,
                                           const std::string& newPin, const std::string&) {
    LOG_CALL;
    int32_t retries = -1;
    RadioError error = RadioError::PASSWORD_INCORRECT;
    if (plausibleCode(oldPin) && plausibleCode(newPin)) {
        qmi::Bytes tlv = {kPin1};
        appendCode(tlv, oldPin);
        appendCode(tlv, newPin);
        error = pinRequest(kUimChangePin, tlv, false, &retries);
    }
    respond()->changeIccPinForAppResponse(errorResponse(serial, error), retries);
    return ok();
}

/**
 * "SC" is the PIN1 lock of the card, "FD" fixed dialling: both are answered from the card. The
 * network's call barring facilities are not implemented and say so.
 */
ScopedAStatus RadioSim::getFacilityLockForApp(int32_t serial, const std::string& facility,
                                              const std::string&, int32_t serviceClass,
                                              const std::string&) {
    LOG_CALL << facility << " class " << serviceClass;
    const auto fail = [&](RadioError error) {
        respond()->getFacilityLockForAppResponse(errorResponse(serial, error), 0);
        return ok();
    };
    if (facility != "SC" && facility != "FD") return fail(RadioError::REQUEST_NOT_SUPPORTED);

    const CardInfo card = mModem->cardInfo();
    if (cardStateForFramework(card) != aidlSim::CardStatus::STATE_PRESENT) {
        return fail(RadioError::SIM_ABSENT);
    }
    bool enabled = false;
    if (facility == "SC") {
        if (card.gwAppIndex < 0 || card.gwAppIndex >= static_cast<int>(card.apps.size())) {
            return fail(RadioError::SIM_ERR);
        }
        const uint8_t pin1 = card.apps[card.gwAppIndex].pin1State;
        if (pin1 == 0) return fail(RadioError::SIM_ERR);  // the modem does not know yet
        enabled = pin1 != 3;  // everything but "disabled"
    } else {
        qmi::Tlvs req;
        const uint8_t session[] = {kSessionPrimaryGw, 0};
        req.add(0x01, session, sizeof(session));
        req.u32(0x02, 0x1);  // capability: fixed dialling
        uint16_t error = 0;
        const auto resp = mModem->qmux.request(qmi::UIM, kUimGetServiceStatus, req, &error);
        const auto fdn = resp ? resp->u8(0x10) : std::nullopt;
        if (!fdn) {
            LOG(WARNING) << "UIM get service status failed: QMI error " << error;
            return fail(RadioError::SIM_ERR);
        }
        enabled = *fdn == 2;  // 0 not on the card, 1 available and off, 2 on
    }
    // the answer is the set of service classes the lock is active for
    respond()->getFacilityLockForAppResponse(noError(serial),
                                             enabled ? (serviceClass ? serviceClass : 1) : 0);
    return ok();
}

ScopedAStatus RadioSim::setFacilityLockForApp(int32_t serial, const std::string& facility,
                                              bool lockState, const std::string& password,
                                              int32_t, const std::string&) {
    LOG_CALL << facility << ' ' << lockState;
    int32_t retries = -1;
    RadioError error = RadioError::REQUEST_NOT_SUPPORTED;
    if (facility == "SC") {
        error = RadioError::PASSWORD_INCORRECT;
        if (plausibleCode(password)) {
            qmi::Bytes tlv = {kPin1, static_cast<uint8_t>(lockState ? 1 : 0)};
            appendCode(tlv, password);
            error = pinRequest(kUimSetPinProtection, tlv, false, &retries);
        }
    }
    respond()->setFacilityLockForAppResponse(errorResponse(serial, error), retries);
    return ok();
}

// ---- IRadioNetwork -------------------------------------------------------------------------

RadioNetwork::RadioNetwork(std::shared_ptr<minimal::SlotContext> context,
                           std::shared_ptr<Modem> modem)
    : minimal::RadioNetwork(context), mModem(std::move(modem)) {}

void RadioNetwork::onNetworkStateChanged() {
    indicate()->networkStateChanged(RadioIndicationType::UNSOLICITED);
}

/**
 * NAS serving system as a registration state of one domain: circuit switched (voice, SMS) or
 * packet switched (data).
 */
aidlNetwork::RegStateResult RadioNetwork::servingSystem(bool voice) {
    aidlNetwork::RegStateResult res{};
    const auto resp = mModem->qmux.request(qmi::NAS, kNasGetServingSystem);
    const auto sys = resp ? resp->find(0x01) : std::nullopt;
    if (!sys || sys->size() < 5) {
        res.regState = aidlNetwork::RegState::UNKNOWN;
        return res;
    }
    // registration_state cs_attach ps_attach selected_network n radio_if[n]
    const uint8_t reg = (*sys)[0];
    const bool attached = (*sys)[voice ? 1 : 2] == 1;  // 1 = attached, 2 = detached
    const bool registered = reg == 1 && attached;
    uint8_t radioIf = 0;
    for (size_t i = 0; i < (*sys)[4] && 5 + i < sys->size(); i++) radioIf = (*sys)[5 + i];

    std::string mcc, mnc, name;
    if (const auto plmn = resp->find(0x12); plmn && plmn->size() >= 5) {
        mcc = StringPrintf("%03u", (*plmn)[0] | (*plmn)[1] << 8);
        mnc = StringPrintf("%02u", (*plmn)[2] | (*plmn)[3] << 8);
        const size_t n = std::min<size_t>((*plmn)[4], plmn->size() - 5);
        name.assign(plmn->begin() + 5, plmn->begin() + 5 + n);
    }
    const bool roaming = resp->u8(0x10).value_or(1) == 0;  // 0 = roaming, 1 = home

    switch (reg) {
        case 1:
            // on the network, but this domain is not attached (yet): still looking for service
            res.regState = !attached ? aidlNetwork::RegState::NOT_REG_MT_SEARCHING_OP
                           : roaming ? aidlNetwork::RegState::REG_ROAMING
                                     : aidlNetwork::RegState::REG_HOME;
            break;
        case 2: res.regState = aidlNetwork::RegState::NOT_REG_MT_SEARCHING_OP; break;
        case 3: res.regState = aidlNetwork::RegState::REG_DENIED; break;
        case 0: res.regState = aidlNetwork::RegState::NOT_REG_MT_NOT_SEARCHING_OP; break;
        default: res.regState = aidlNetwork::RegState::UNKNOWN; break;
    }
    // Limited service: not registered, but the modem sits on a cell (no SIM, or the network
    // refused it). Emergency calls are possible there; the voice domain says so.
    if (voice && !registered && radioIf != 0) {
        switch (res.regState) {
            case aidlNetwork::RegState::NOT_REG_MT_NOT_SEARCHING_OP:
                res.regState = aidlNetwork::RegState::NOT_REG_MT_NOT_SEARCHING_OP_EM;
                break;
            case aidlNetwork::RegState::NOT_REG_MT_SEARCHING_OP:
                res.regState = aidlNetwork::RegState::NOT_REG_MT_SEARCHING_OP_EM;
                break;
            case aidlNetwork::RegState::REG_DENIED:
                res.regState = aidlNetwork::RegState::REG_DENIED_EM;
                break;
            default:
                break;
        }
    }
    if (registered) {
        const aidlNetwork::OperatorInfo names{
                .alphaLong = name,
                .alphaShort = name,
                .operatorNumeric = mcc + mnc,
                .status = aidlNetwork::OperatorInfo::STATUS_CURRENT,
        };
        res.registeredPlmn = mcc + mnc;
        if (radioIf == kRadioIfLte) {
            res.rat = RadioTechnology::LTE;
            aidlNetwork::CellIdentityLte id{};
            id.mcc = mcc;
            id.mnc = mnc;
            id.ci = RadioConst::VALUE_UNAVAILABLE;
            id.pci = RadioConst::VALUE_UNAVAILABLE;
            id.tac = RadioConst::VALUE_UNAVAILABLE;
            id.earfcn = RadioConst::VALUE_UNAVAILABLE;
            id.operatorNames = names;
            id.bandwidth = RadioConst::VALUE_UNAVAILABLE;
            res.cellIdentity = id;
            res.accessTechnologySpecificInfo = aidlNetwork::EutranRegistrationInfo{};
        } else if (radioIf == kRadioIfUmts) {
            res.rat = RadioTechnology::UMTS;
            aidlNetwork::CellIdentityWcdma id{};
            id.mcc = mcc;
            id.mnc = mnc;
            id.lac = RadioConst::VALUE_UNAVAILABLE;
            id.cid = RadioConst::VALUE_UNAVAILABLE;
            id.psc = RadioConst::VALUE_UNAVAILABLE;
            id.uarfcn = RadioConst::VALUE_UNAVAILABLE;
            id.operatorNames = names;
            res.cellIdentity = id;
        } else if (radioIf == kRadioIfGsm) {
            res.rat = RadioTechnology::GSM;
            aidlNetwork::CellIdentityGsm id{};
            id.mcc = mcc;
            id.mnc = mnc;
            id.lac = RadioConst::VALUE_UNAVAILABLE;
            id.cid = RadioConst::VALUE_UNAVAILABLE;
            id.arfcn = RadioConst::VALUE_UNAVAILABLE;
            id.bsic = static_cast<int8_t>(0xff);
            id.operatorNames = names;
            res.cellIdentity = id;
        }
    }
    LOG(INFO) << "Serving system (" << (voice ? "voice" : "data") << "): registration "
              << static_cast<int>(reg) << " attached " << attached << " radio interface "
              << static_cast<int>(radioIf) << " plmn " << mcc << mnc;
    return res;
}

ScopedAStatus RadioNetwork::getDataRegistrationState(int32_t serial) {
    LOG_CALL;
    respond()->getDataRegistrationStateResponse(noError(serial), servingSystem(false));
    return ok();
}

ScopedAStatus RadioNetwork::getVoiceRegistrationState(int32_t serial) {
    LOG_CALL;
    respond()->getVoiceRegistrationStateResponse(noError(serial), servingSystem(true));
    return ok();
}

ScopedAStatus RadioNetwork::getVoiceRadioTechnology(int32_t serial) {
    LOG_CALL;
    // The phone type follows this: the modem is a 3GPP one whatever it is camped on.
    const auto rat = servingSystem(true).rat;
    respond()->getVoiceRadioTechnologyResponse(
            noError(serial), rat == RadioTechnology::UNKNOWN ? RadioTechnology::UMTS : rat);
    return ok();
}

uint16_t RadioNetwork::modemModes() {
    const std::lock_guard lock(mGuard);
    if (mModemModes != 0) return mModemModes;
    // max tx (4), max rx (4), data service capability, SIM capability, then the radio interfaces
    const auto resp = mModem->qmux.request(qmi::DMS, kDmsGetCapabilities);
    const auto caps = resp ? resp->find(0x01) : std::nullopt;
    if (!caps || caps->size() < 11) return 0;
    uint16_t modes = 0;
    for (size_t i = 0; i < (*caps)[10] && 11 + i < caps->size(); i++) {
        switch ((*caps)[11 + i]) {
            case 1: modes |= kModeCdma; break;
            case 2: modes |= kModeEvdo; break;
            case kRadioIfGsm: modes |= kModeGsm; break;
            case kRadioIfUmts: modes |= kModeUmts; break;
            case kRadioIfLte: modes |= kModeLte; break;
        }
    }
    LOG(INFO) << "Modem radio technologies (QMI mode bits): 0x" << std::hex << modes;
    return mModemModes = modes;
}

ScopedAStatus RadioNetwork::getAllowedNetworkTypesBitmap(int32_t serial) {
    LOG_CALL;
    // What the modem really uses, in the framework's terms; before anything was set that is all
    // the modem has.
    uint16_t mode = modemModes();
    const auto resp = mModem->qmux.request(qmi::NAS, kNasGetSystemSelectionPreference);
    if (const auto v = resp ? resp->find(0x11) : std::nullopt; v && v->size() >= 2) {
        mode &= (*v)[0] | (*v)[1] << 8;
    }
    if (mode == 0) {
        respond()->getAllowedNetworkTypesBitmapResponse(
                errorResponse(serial, RadioError::MODEM_ERR), 0);
        return ok();
    }
    int32_t types = 0;
    if (mode & kModeGsm) types |= kRafGsm;
    if (mode & kModeUmts) types |= kRafUmts;
    if (mode & kModeLte) types |= kRafLte;
    if (mode & kModeCdma) types |= kRafCdma;
    if (mode & kModeEvdo) types |= kRafEvdo;
    respond()->getAllowedNetworkTypesBitmapResponse(noError(serial), types);
    return ok();
}

ScopedAStatus RadioNetwork::setAllowedNetworkTypesBitmap(int32_t serial, int32_t types) {
    LOG_CALL << "0x" << std::hex << types;
    uint16_t mode = 0;
    if (types & kRafGsm) mode |= kModeGsm;
    if (types & kRafUmts) mode |= kModeUmts;
    if (types & kRafLte) mode |= kModeLte;
    if (types & kRafCdma) mode |= kModeCdma;
    if (types & kRafEvdo) mode |= kModeEvdo;
    mode &= modemModes();
    if (mode == 0) {
        LOG(WARNING) << "setAllowedNetworkTypesBitmap: nothing of 0x" << std::hex << types
                     << " is a technology of this modem";
        respond()->setAllowedNetworkTypesBitmapResponse(
                errorResponse(serial, RadioError::MODE_NOT_SUPPORTED));
        return ok();
    }
    const uint8_t pref[] = {static_cast<uint8_t>(mode), static_cast<uint8_t>(mode >> 8)};
    uint16_t error = 0;
    // change duration 0 = until the modem restarts: the framework sets it again at every start
    // and nothing is stored in the modem's own settings.
    const auto resp = mModem->qmux.request(qmi::NAS, kNasSetSystemSelectionPreference,
                                           qmi::Tlvs().add(0x11, pref, 2).u8(0x17, 0), &error);
    if (!resp && error != kQmiErrNoEffect) {
        LOG(ERROR) << "NAS set mode preference 0x" << std::hex << mode << std::dec
                   << " failed: QMI error " << error;
        respond()->setAllowedNetworkTypesBitmapResponse(
                errorResponse(serial, RadioError::MODEM_ERR));
        return ok();
    }
    LOG(INFO) << "Mode preference set to 0x" << std::hex << mode;
    respond()->setAllowedNetworkTypesBitmapResponse(noError(serial));
    return ok();
}

ScopedAStatus RadioNetwork::getNetworkSelectionMode(int32_t serial) {
    LOG_CALL;
    uint16_t error = 0;
    const auto resp =
            mModem->qmux.request(qmi::NAS, kNasGetSystemSelectionPreference, qmi::Tlvs(), &error);
    const auto selection = resp ? resp->u8(0x16) : std::nullopt;  // 0 automatic, 1 manual
    if (!selection) {
        LOG(WARNING) << "NAS get system selection preference: no network selection, QMI error "
                     << error;
        respond()->getNetworkSelectionModeResponse(errorResponse(serial, RadioError::MODEM_ERR),
                                                   false);
        return ok();
    }
    respond()->getNetworkSelectionModeResponse(noError(serial), *selection == 1);
    return ok();
}

bool RadioNetwork::scanNetworks(std::vector<aidlNetwork::OperatorInfo>* found,
                                uint16_t* qmiError) {
    const auto resp =
            mModem->qmux.request(qmi::NAS, kNasNetworkScan, qmi::Tlvs(), qmiError, 300000);
    const auto nets = resp ? resp->find(0x10) : std::nullopt;
    if (!nets || nets->size() < 2) return false;
    const auto le16 = [](const qmi::Bytes& b, size_t at) { return b[at] | b[at + 1] << 8; };

    // TLV 0x12: which of the networks have a three digit MNC (count, then MCC, MNC, flag)
    std::vector<uint32_t> threeDigitMnc;
    if (const auto pcs = resp->find(0x12); pcs && pcs->size() >= 2) {
        for (size_t at = 2; at + 5 <= pcs->size(); at += 5) {
            if ((*pcs)[at + 4]) threeDigitMnc.push_back(le16(*pcs, at) << 16 | le16(*pcs, at + 2));
        }
    }
    // TLV 0x10: count, then MCC (2), MNC (2), status (1), length and text of the name
    const size_t count = le16(*nets, 0);
    size_t at = 2;
    for (size_t i = 0; i < count && at + 6 <= nets->size(); i++) {
        const uint16_t mcc = le16(*nets, at);
        const uint16_t mnc = le16(*nets, at + 2);
        const uint8_t status = (*nets)[at + 4];
        const size_t nameLen = std::min<size_t>((*nets)[at + 5], nets->size() - at - 6);
        const std::string name(nets->begin() + at + 6, nets->begin() + at + 6 + nameLen);
        at += 6 + nameLen;

        const bool three = std::find(threeDigitMnc.begin(), threeDigitMnc.end(),
                                     static_cast<uint32_t>(mcc << 16 | mnc)) != threeDigitMnc.end();
        aidlNetwork::OperatorInfo info;
        info.operatorNumeric = StringPrintf(three ? "%03u%03u" : "%03u%02u", mcc, mnc);
        info.alphaLong = name.empty() ? info.operatorNumeric : name;
        info.alphaShort = info.alphaLong;
        // status bits: 0-1 in use (1 current, 2 available), 4-5 forbidden (1 forbidden)
        if ((status & 0x3) == 1) {
            info.status = aidlNetwork::OperatorInfo::STATUS_CURRENT;
        } else if ((status >> 4 & 0x3) == 1) {
            info.status = aidlNetwork::OperatorInfo::STATUS_FORBIDDEN;
        } else if ((status & 0x3) == 2) {
            info.status = aidlNetwork::OperatorInfo::STATUS_AVAILABLE;
        } else {
            info.status = aidlNetwork::OperatorInfo::STATUS_UNKNOWN;
        }
        // the modem lists a network once per radio technology: the framework wants it once
        const auto same = std::find_if(found->begin(), found->end(), [&](const auto& other) {
            return other.operatorNumeric == info.operatorNumeric;
        });
        if (same == found->end()) {
            found->push_back(info);
        } else if (info.status == aidlNetwork::OperatorInfo::STATUS_CURRENT) {
            same->status = info.status;
        }
    }
    return true;
}

ScopedAStatus RadioNetwork::getAvailableNetworks(int32_t serial) {
    LOG_CALL;
    // The scan takes the modem up to a few minutes: answer from a thread of its own.
    std::thread([this, serial] {
        std::vector<aidlNetwork::OperatorInfo> found;
        uint16_t error = 0;
        if (!scanNetworks(&found, &error)) {
            LOG(ERROR) << "NAS network scan failed: QMI error " << error;
            respond()->getAvailableNetworksResponse(errorResponse(serial, RadioError::MODEM_ERR),
                                                    {});
            return;
        }
        LOG(INFO) << "Network scan: " << found.size() << " networks";
        respond()->getAvailableNetworksResponse(noError(serial), found);
    }).detach();
    return ok();
}

ScopedAStatus RadioNetwork::setNetworkSelectionModeAutomatic(int32_t serial) {
    LOG_CALL;
    uint16_t error = 0;
    const auto resp = mModem->qmux.request(qmi::NAS, kNasInitiateNetworkRegister,
                                           qmi::Tlvs().u8(0x01, 1 /* automatic */), &error, 30000);
    const bool done = resp || error == kQmiErrNoEffect;  // "no effect": it is automatic already
    if (!done) LOG(ERROR) << "NAS automatic registration failed: QMI error " << error;
    respond()->setNetworkSelectionModeAutomaticResponse(
            done ? noError(serial) : errorResponse(serial, RadioError::MODEM_ERR));
    return ok();
}

ScopedAStatus RadioNetwork::setNetworkSelectionModeManual(
        int32_t serial, const std::string& operatorNumeric,
        ::aidl::android::hardware::radio::AccessNetwork ran) {
    LOG_CALL << operatorNumeric << " ran " << static_cast<int>(ran);
    using ::aidl::android::hardware::radio::AccessNetwork;
    const bool digits = std::all_of(operatorNumeric.begin(), operatorNumeric.end(),
                                    [](char c) { return c >= '0' && c <= '9'; });
    if (!digits || (operatorNumeric.size() != 5 && operatorNumeric.size() != 6)) {
        respond()->setNetworkSelectionModeManualResponse(
                errorResponse(serial, RadioError::INVALID_ARGUMENTS));
        return ok();
    }
    const uint16_t mcc = atoi(operatorNumeric.substr(0, 3).c_str());
    const uint16_t mnc = atoi(operatorNumeric.substr(3).c_str());
    uint8_t radioIf = 0xff;  // any
    if (ran == AccessNetwork::GERAN) radioIf = kRadioIfGsm;
    if (ran == AccessNetwork::UTRAN) radioIf = kRadioIfUmts;
    if (ran == AccessNetwork::EUTRAN) radioIf = kRadioIfLte;
    const uint8_t manual[] = {static_cast<uint8_t>(mcc), static_cast<uint8_t>(mcc >> 8),
                              static_cast<uint8_t>(mnc), static_cast<uint8_t>(mnc >> 8), radioIf};
    qmi::Tlvs req;
    req.u8(0x01, 2 /* manual */);
    req.add(0x10, manual, sizeof(manual));
    req.u8(0x11, 0);  // until the modem restarts
    req.u8(0x12, operatorNumeric.size() == 6);  // the MNC has three digits
    uint16_t error = 0;
    const auto resp =
            mModem->qmux.request(qmi::NAS, kNasInitiateNetworkRegister, req, &error, 60000);
    const bool done = resp || error == kQmiErrNoEffect;
    if (!done) LOG(ERROR) << "NAS manual registration failed: QMI error " << error;
    respond()->setNetworkSelectionModeManualResponse(
            done ? noError(serial) : errorResponse(serial, RadioError::ILLEGAL_SIM_OR_ME));
    return ok();
}

/**
 * Ask the modem to report when the signal crosses a level. The framework derives the bars from
 * RSRP on LTE and from RSCP on WCDMA, so RSSI steps alone leave them stale: "config signal
 * info" takes thresholds for each (the framework's default level limits), reported with the
 * "signal info" indication. Firmware without it gets the older event report (RSSI only).
 */
void RadioNetwork::setup() {
    const uint8_t rssi[] = {5, static_cast<uint8_t>(-105), static_cast<uint8_t>(-95),
                            static_cast<uint8_t>(-85), static_cast<uint8_t>(-75),
                            static_cast<uint8_t>(-65)};
    // count, then 16-bit little-endian dBm: -128, -118, -108, -98
    const uint8_t rsrp[] = {4, 0x80, 0xff, 0x8a, 0xff, 0x94, 0xff, 0x9e, 0xff};
    const uint8_t rscp[] = {4, static_cast<uint8_t>(-115), static_cast<uint8_t>(-105),
                            static_cast<uint8_t>(-95), static_cast<uint8_t>(-85)};
    uint16_t error = 0;
    qmi::Tlvs config;
    config.add(0x10, rssi, sizeof(rssi)).add(0x16, rsrp, sizeof(rsrp));
    qmi::Tlvs withRscp = config;
    withRscp.add(0x18, rscp, sizeof(rscp));
    bool configured = mModem->qmux.request(qmi::NAS, kNasConfigSignalInfo, withRscp, &error)
                              .has_value();
    if (!configured) {
        LOG(INFO) << "NAS config signal info with RSCP: QMI error " << error << ", without it";
        configured = mModem->qmux.request(qmi::NAS, kNasConfigSignalInfo, config, &error)
                             .has_value();
    }
    if (configured) {
        configured = mModem->qmux.request(qmi::NAS, kNasRegisterIndications,
                                          qmi::Tlvs().u8(0x19, 1), &error)
                             .has_value();
    }
    LOG(INFO) << "Signal reports: " << (configured ? "signal info thresholds" : "event report")
              << (configured ? "" : " (config signal info failed, QMI error ")
              << (configured ? "" : std::to_string(error) + ")");
    if (!configured) {
        const uint8_t report[] = {1, 5, static_cast<uint8_t>(-105), static_cast<uint8_t>(-95),
                                  static_cast<uint8_t>(-85), static_cast<uint8_t>(-75),
                                  static_cast<uint8_t>(-65)};
        if (!mModem->qmux.request(qmi::NAS, kNasSetEventReport,
                                  qmi::Tlvs().add(0x10, report, sizeof(report)), &error)) {
            LOG(ERROR) << "NAS set event report failed: " << error;
        }
    }
    // For the log: what the modem has and what it is set to use (read only).
    const auto pref = mModem->qmux.request(qmi::NAS, kNasGetSystemSelectionPreference);
    const auto mode = pref ? pref->find(0x11) : std::nullopt;
    LOG(INFO) << "Modem technologies 0x" << std::hex << modemModes() << ", mode preference 0x"
              << (mode && mode->size() >= 2 ? (*mode)[0] | (*mode)[1] << 8 : 0) << std::dec
              << ", network selection "
              << static_cast<int>((pref ? pref->u8(0x16) : std::nullopt).value_or(0xff));
}

/**
 * The signal of the serving cell. NAS "get signal info" has the values the framework derives
 * its level from (LTE: RSRP/RSRQ/SNR, WCDMA: RSSI and Ec/Io); older firmware only has the plain
 * signal strength (RSSI).
 */
aidlNetwork::SignalStrength RadioNetwork::signal() {
    auto signal = minimal::structs::makeSignalStrength();
    const auto s16 = [](const qmi::Bytes& b, size_t o) {
        return static_cast<int16_t>(b[o] | b[o + 1] << 8);
    };
    if (const auto info = mModem->qmux.request(qmi::NAS, kNasGetSignalInfo)) {
        if (const auto lte = info->find(0x14); lte && lte->size() >= 6) {
            // rssi(1, dBm) rsrq(1, dB) rsrp(2, dBm) snr(2, 0.1 dB)
            signal.lte.signalStrength = toAsu(static_cast<int8_t>((*lte)[0]));
            signal.lte.rsrq = -static_cast<int8_t>((*lte)[1]);
            signal.lte.rsrp = -s16(*lte, 2);
            signal.lte.rssnr = s16(*lte, 4);
            LOG(INFO) << "Signal: LTE rsrp " << s16(*lte, 2) << " dBm";
            return signal;
        }
        if (const auto wcdma = info->find(0x13); wcdma && wcdma->size() >= 3) {
            // rssi(1, dBm) ecio(2, steps of -0.5 dB); RSCP = RSSI + Ec/Io
            const int rssi = static_cast<int8_t>((*wcdma)[0]);
            const int ecio = s16(*wcdma, 1);
            signal.wcdma.signalStrength = toAsu(rssi);
            signal.wcdma.rscp = std::clamp(rssi - ecio / 2 + 120, 0, 96);
            signal.wcdma.ecno = std::clamp(49 - ecio, 0, 49);
            LOG(INFO) << "Signal: WCDMA rssi " << rssi << " dBm, Ec/Io " << -ecio / 2.0 << " dB";
            return signal;
        }
        if (const auto gsm = info->find(0x12); gsm && gsm->size() >= 1) {
            signal.gsm.signalStrength = toAsu(static_cast<int8_t>((*gsm)[0]));
            LOG(INFO) << "Signal: GSM rssi " << static_cast<int>(static_cast<int8_t>((*gsm)[0]))
                      << " dBm";
            return signal;
        }
    }
    const auto resp = mModem->qmux.request(qmi::NAS, kNasGetSignalStrength);
    if (const auto v = resp ? resp->find(0x01) : std::nullopt; v && v->size() >= 2) {
        const int dbm = static_cast<int8_t>((*v)[0]);
        const uint8_t radioIf = (*v)[1];
        if (radioIf == kRadioIfLte) {
            signal.lte.signalStrength = toAsu(dbm);
        } else if (radioIf == kRadioIfUmts) {
            signal.wcdma.signalStrength = toAsu(dbm);
        } else if (radioIf == kRadioIfGsm) {
            signal.gsm.signalStrength = toAsu(dbm);
        }
        LOG(INFO) << "Signal: rssi " << dbm << " dBm on radio interface "
                  << static_cast<int>(radioIf);
    }
    return signal;
}

ScopedAStatus RadioNetwork::getSignalStrength(int32_t serial) {
    LOG_CALL;
    respond()->getSignalStrengthResponse(noError(serial), signal());
    return ok();
}

/**
 * NAS event report: the signal crossed a threshold. Called on the QMUX reader thread, which
 * must not wait for a QMI answer itself: the new values are read on a thread of their own.
 */
void RadioNetwork::onSignalChanged() {
    LOG(DEBUG) << "Signal change reported by the modem";
    std::thread([this] {
        indicate()->currentSignalStrength(RadioIndicationType::UNSOLICITED, signal());
    }).detach();
}

// ---- IRadioData ----------------------------------------------------------------------------

namespace {

constexpr char kDataInterface[] = "wwan0";  // BAM-DMUX channel 0 = the modem's A2_MUX_RMNET0

constexpr uint8_t kServiceWda = 0x1a;
constexpr uint16_t kWdaSetDataFormat = 0x0020;
constexpr uint16_t kWdsStartNetwork = 0x0020;
constexpr uint16_t kWdsStopNetwork = 0x0021;
constexpr uint16_t kWdsGetRuntimeSettings = 0x002d;
constexpr uint16_t kWdsBindDataPort = 0x0089;
constexpr uint16_t kSioPortA2MuxRmnet0 = 0x0e04;

/** QMI carries an IPv4 address as a little-endian 32-bit integer of the host-order value. */
std::string ipv4(const qmi::Bytes& v) {
    if (v.size() < 4) return "";
    return StringPrintf("%u.%u.%u.%u", v[3], v[2], v[1], v[0]);
}

}  // namespace

RadioData::RadioData(std::shared_ptr<minimal::SlotContext> context, std::shared_ptr<Modem> modem)
    : minimal::RadioData(context), mModem(std::move(modem)) {}

/** Once per modem start: raw IP on the data path, WDS bound to the first multiplexed port. */
bool RadioData::preparePort() {
    if (mPortPrepared) return true;
    uint16_t error = 0;
    // link layer protocol 2 = raw IP (what the BAM-DMUX network devices carry)
    if (!mModem->qmux.request(kServiceWda, kWdaSetDataFormat, qmi::Tlvs().u32(0x11, 2), &error)) {
        LOG(WARNING) << "WDA set data format failed: " << error << " (continuing)";
    }
    const uint8_t port[] = {kSioPortA2MuxRmnet0 & 0xff, kSioPortA2MuxRmnet0 >> 8};
    if (!mModem->qmux.request(qmi::WDS, kWdsBindDataPort, qmi::Tlvs().add(0x01, port, 2), &error)) {
        LOG(ERROR) << "WDS bind data port failed: " << error;
        return false;
    }
    mPortPrepared = true;
    return true;
}

ScopedAStatus RadioData::setupDataCall(int32_t serial, ::aidl::android::hardware::radio::AccessNetwork,
                                       const aidlData::DataProfileInfo& dataProfileInfo, bool,
                                       aidlData::DataRequestReason,
                                       const std::vector<aidlData::LinkAddress>&,
                                       const std::vector<std::string>&, int32_t,
                                       const std::optional<aidlData::SliceInfo>&, bool) {
    LOG_CALL << "apn " << dataProfileInfo.apn;
    const std::lock_guard lock(mGuard);
    const auto fail = [&](RadioError error) {
        respond()->setupDataCallResponse(errorResponse(serial, error), {});
        return ok();
    };
    if (!mPacketDataHandles.empty()) {
        LOG(WARNING) << "Only one data call is supported";
        return fail(RadioError::NO_RESOURCES);
    }
    if (!preparePort()) return fail(RadioError::MODEM_ERR);

    uint16_t error = 0;
    qmi::Tlvs start;
    start.add(0x14, dataProfileInfo.apn.data(), dataProfileInfo.apn.size());
    start.u8(0x19, 4);  // IPv4
    const auto started = mModem->qmux.request(qmi::WDS, kWdsStartNetwork, start, &error, 60000);
    const auto handle = started ? started->find(0x01) : std::nullopt;
    if (!handle || handle->size() < 4) {
        LOG(ERROR) << "WDS start network failed: QMI error " << error;
        return fail(RadioError::MODEM_ERR);
    }
    const uint32_t packetDataHandle =
            (*handle)[0] | (*handle)[1] << 8 | (*handle)[2] << 16 | (*handle)[3] << 24;
    const auto stop = [&] {
        mModem->qmux.request(qmi::WDS, kWdsStopNetwork, qmi::Tlvs().u32(0x01, packetDataHandle));
    };

    // requested settings: DNS (bit 4), IP address (bit 8), gateway (bit 9), MTU (bit 13)
    const auto settings = mModem->qmux.request(qmi::WDS, kWdsGetRuntimeSettings,
                                               qmi::Tlvs().u32(0x10, 0x2310), &error);
    const auto address = settings ? settings->find(0x1e) : std::nullopt;
    if (!address) {
        LOG(ERROR) << "WDS runtime settings without an address: QMI error " << error;
        stop();
        return fail(RadioError::MODEM_ERR);
    }
    int prefix = 0;
    if (const auto mask = settings->find(0x21); mask && mask->size() >= 4) {
        for (const uint8_t b : *mask) prefix += __builtin_popcount(b);
    }
    if (prefix <= 0 || prefix > 30) prefix = 30;
    const std::string ip = ipv4(*address);
    if (!netdevice::setAddr4(kDataInterface, ip, prefix) || !netdevice::up(kDataInterface)) {
        LOG(ERROR) << "Cannot configure " << kDataInterface;
        stop();
        return fail(RadioError::INTERNAL_ERR);
    }

    aidlData::SetupDataCallResult result{
            .cause = aidlData::DataCallFailCause::NONE,
            .suggestedRetryTime = RadioConst::VALUE_UNAVAILABLE_LONG,
            .cid = setupDataCallCid(),
            .active = aidlData::SetupDataCallResult::DATA_CONNECTION_STATUS_ACTIVE,
            .type = aidlData::PdpProtocolType::IP,
            .ifname = kDataInterface,
            .addresses = {{
                    .address = StringPrintf("%s/%d", ip.c_str(), prefix),
                    .addressProperties = 0,
                    .deprecationTime = RadioConst::VALUE_UNAVAILABLE_LONG,
                    .expirationTime = RadioConst::VALUE_UNAVAILABLE_LONG,
            }},
            .dnses = {},
            .gateways = {},
            .pcscf = {},
            .mtuV4 = 0,
            .mtuV6 = 0,
            .defaultQos = {},
            .qosSessions = {},
            .handoverFailureMode = aidlData::SetupDataCallResult::HANDOVER_FAILURE_MODE_LEGACY,
            .pduSessionId = 0,
            .sliceInfo = std::nullopt,
            .trafficDescriptors = {},
    };
    for (const uint8_t type : {0x15, 0x16}) {
        if (const auto dns = settings->find(type); dns && ipv4(*dns) != "0.0.0.0") {
            result.dnses.push_back(ipv4(*dns));
        }
    }
    if (const auto gateway = settings->find(0x20)) result.gateways.push_back(ipv4(*gateway));
    if (const auto mtu = settings->find(0x29); mtu && mtu->size() >= 4) {
        result.mtuV4 = (*mtu)[0] | (*mtu)[1] << 8;
    }
    mPacketDataHandles[result.cid] = packetDataHandle;
    LOG(INFO) << "Data call " << result.cid << " up on " << kDataInterface << ", prefix /" << prefix
              << ", " << result.dnses.size() << " DNS, mtu " << result.mtuV4;

    setupDataCallBase(result);
    respond()->setupDataCallResponse(noError(serial), result);
    return ok();
}

/**
 * The network (or the modem) ended the data connection: take the interface down and tell the
 * framework, which otherwise keeps a data call that no longer carries anything. Called on the
 * QMUX reader thread, so the work is done on a thread of its own. Our own stop arrives here as
 * well; then the call is gone from the list already and nothing is left to do.
 */
void RadioData::onPacketServiceStatus(uint8_t status) {
    if (status != 1 /* disconnected */) return;
    std::thread([this] {
        std::vector<int32_t> cids;
        {
            const std::lock_guard lock(mGuard);
            if (mPacketDataHandles.empty()) return;
            LOG(WARNING) << "Data connection ended by the network";
            for (const auto& [cid, handle] : mPacketDataHandles) {
                // release our handle, or the next start reports the stale one
                mModem->qmux.request(qmi::WDS, kWdsStopNetwork, qmi::Tlvs().u32(0x01, handle));
                cids.push_back(cid);
            }
            mPacketDataHandles.clear();
            netdevice::down(kDataInterface);
        }
        for (const int32_t cid : cids) deactivateDataCallBase(cid);
    }).detach();
}

ScopedAStatus RadioData::deactivateDataCall(int32_t serial, int32_t cid,
                                            aidlData::DataRequestReason reason) {
    LOG_CALL << cid << " reason " << static_cast<int>(reason);
    const std::lock_guard lock(mGuard);
    if (const auto it = mPacketDataHandles.find(cid); it != mPacketDataHandles.end()) {
        mModem->qmux.request(qmi::WDS, kWdsStopNetwork, qmi::Tlvs().u32(0x01, it->second));
        netdevice::down(kDataInterface);
        mPacketDataHandles.erase(it);
    }
    deactivateDataCallBase(cid);
    respond()->deactivateDataCallResponse(noError(serial));
    return ok();
}

}  // namespace android::hardware::radio::ef60
