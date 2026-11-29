/*
 * SPDX-License-Identifier: Apache-2.0
 */
#include "Ef60Radio.h"

#include <aidl/android/hardware/radio/RadioConst.h>
#include <aidl/android/hardware/radio/RadioIndicationType.h>
#include <aidl/android/hardware/radio/sim/CardStatus.h>
#include <android-base/stringprintf.h>
#include <libminradio/debug.h>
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

// ---- IRadioConfig --------------------------------------------------------------------------

ScopedAStatus RadioConfig::getSimSlotsStatus(int32_t serial) {
    LOG_CALL;
    aidlConfig::SimSlotStatus slot{
            .cardState = cardStateForFramework(mModem->cardInfo()),
            .atr = "",
            .eid = "",
            .portInfo = {{
                    .iccId = "",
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
    respond()->getBasebandVersionResponse(
            resp ? noError(serial) : errorResponse(serial, RadioError::MODEM_ERR),
            resp ? resp->string(0x01).value_or("") : "");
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
        status.iccid = getIccid().value_or("");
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

// ---- IRadioNetwork -------------------------------------------------------------------------

RadioNetwork::RadioNetwork(std::shared_ptr<minimal::SlotContext> context,
                           std::shared_ptr<Modem> modem)
    : minimal::RadioNetwork(context), mModem(std::move(modem)) {}

void RadioNetwork::onNetworkStateChanged() {
    indicate()->networkStateChanged(RadioIndicationType::UNSOLICITED);
}

ScopedAStatus RadioNetwork::getDataRegistrationState(int32_t serial) {
    LOG_CALL;
    aidlNetwork::RegStateResult res{};
    const auto resp = mModem->qmux.request(qmi::NAS, kNasGetServingSystem);
    const auto sys = resp ? resp->find(0x01) : std::nullopt;
    if (!sys || sys->size() < 5) {
        res.regState = aidlNetwork::RegState::UNKNOWN;
        respond()->getDataRegistrationStateResponse(noError(serial), res);
        return ok();
    }
    // registration_state cs_attach ps_attach selected_network n radio_if[n]
    const uint8_t reg = (*sys)[0];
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
            res.regState = roaming ? aidlNetwork::RegState::REG_ROAMING
                                   : aidlNetwork::RegState::REG_HOME;
            break;
        case 2: res.regState = aidlNetwork::RegState::NOT_REG_MT_SEARCHING_OP; break;
        case 3: res.regState = aidlNetwork::RegState::REG_DENIED; break;
        case 0: res.regState = aidlNetwork::RegState::NOT_REG_MT_NOT_SEARCHING_OP; break;
        default: res.regState = aidlNetwork::RegState::UNKNOWN; break;
    }
    if (reg == 1) {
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
    LOG(INFO) << "Serving system: registration " << static_cast<int>(reg) << " radio interface "
              << static_cast<int>(radioIf) << " plmn " << mcc << mnc;
    respond()->getDataRegistrationStateResponse(noError(serial), res);
    return ok();
}

ScopedAStatus RadioNetwork::getSignalStrength(int32_t serial) {
    LOG_CALL;
    auto signal = minimal::structs::makeSignalStrength();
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
    }
    respond()->getSignalStrengthResponse(noError(serial), signal);
    return ok();
}

// ---- IRadioData ----------------------------------------------------------------------------

ScopedAStatus RadioData::setupDataCall(int32_t serial, ::aidl::android::hardware::radio::AccessNetwork,
                                       const aidlData::DataProfileInfo&, bool,
                                       aidlData::DataRequestReason,
                                       const std::vector<aidlData::LinkAddress>&,
                                       const std::vector<std::string>&, int32_t,
                                       const std::optional<aidlData::SliceInfo>&, bool) {
    LOG_NOT_SUPPORTED;
    respond()->setupDataCallResponse(errorResponse(serial, RadioError::REQUEST_NOT_SUPPORTED), {});
    return ok();
}

}  // namespace android::hardware::radio::ef60
