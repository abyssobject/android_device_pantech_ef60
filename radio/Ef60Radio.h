/*
 * Radio HAL of the Pantech EF60 on a mainline kernel: libminradio skeleton + QMI over the
 * modem's QMUX control port. Step 1: modem identity and radio power, SIM card state,
 * registration state and signal strength. No data, SMS or voice yet.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include "Qmux.h"

#include <libminradio/config/RadioConfig.h>
#include <libminradio/data/RadioData.h>
#include <libminradio/modem/RadioModem.h>
#include <libminradio/network/RadioNetwork.h>
#include <libminradio/sim/RadioSim.h>

#include <map>
#include <mutex>

namespace android::hardware::radio::ef60 {

/** What the QMI UIM service reports about the card in slot 1. */
struct CardInfo {
    bool valid = false;        // the modem answered
    uint8_t cardState = 0;     // 0 absent, 1 present, 2 error
    uint8_t errorCode = 0;
    int gwAppIndex = -1;       // index into apps of the GSM/UMTS subscription
    struct App {
        uint8_t type = 0;      // 1 SIM, 2 USIM, 3 RUIM, 4 CSIM, 5 ISIM
        uint8_t state = 0;     // 1 detected, 2 PIN1 required, 3 PUK1 required, 4 perso, 5 PIN1
                               // blocked, 6 illegal, 7 ready
        uint8_t pin1State = 0; // 0 unknown, 1 enabled not verified, 2 enabled verified,
                               // 3 disabled, 4 blocked, 5 permanently blocked
        uint8_t pin2State = 0;
        std::string aid;       // hex
    };
    std::vector<App> apps;
};

/** State shared by the HAL objects of the one slot. */
class Modem {
  public:
    qmi::Qmux qmux;

    /** DMS operating mode (0 = online); -1 when the modem did not answer. */
    int operatingMode();
    bool setOperatingMode(uint8_t mode);
    CardInfo cardInfo();

    /**
     * ICCID of the card (EF 2FE2), read once per card and cached; empty without a card.
     * Handed to the framework only, never logged.
     */
    std::string iccid(const CardInfo& card);

  private:
    std::mutex mIccidGuard;
    std::string mIccid;
};

class RadioConfig : public minimal::RadioConfig {
  public:
    explicit RadioConfig(std::shared_ptr<Modem> modem) : mModem(std::move(modem)) {}

  protected:
    ::ndk::ScopedAStatus getSimSlotsStatus(int32_t serial) override;

  private:
    std::shared_ptr<Modem> mModem;
};

class RadioModem : public minimal::RadioModem {
  public:
    RadioModem(std::shared_ptr<minimal::SlotContext> context, std::shared_ptr<Modem> modem);

    /** DMS told us the operating mode changed. */
    void onOperatingMode(uint8_t mode);

  protected:
    void onUpdatedResponseFunctions() override;
    ::ndk::ScopedAStatus getBasebandVersion(int32_t serial) override;
    ::ndk::ScopedAStatus getImei(int32_t serial) override;
    ::ndk::ScopedAStatus setRadioPower(int32_t serial, bool powerOn, bool forEmergencyCall,
                                       bool preferredForEmergencyCall) override;

  private:
    std::shared_ptr<Modem> mModem;
};

class RadioSim : public minimal::RadioSim {
  public:
    RadioSim(std::shared_ptr<minimal::SlotContext> context, std::shared_ptr<Modem> modem);

    /** UIM told us the card status changed. */
    void onCardStatusChanged();

  protected:
    ::ndk::ScopedAStatus getIccCardStatus(int32_t serial) override;
    ::ndk::ScopedAStatus getImsiForApp(int32_t serial, const std::string& aid) override;
    // SIM files come from the real card (UIM read transparent / read record / get file
    // attributes), not from libminradio's in-memory file system.
    ::ndk::ScopedAStatus iccIoForApp(
            int32_t serial, const ::aidl::android::hardware::radio::sim::IccIo& iccIo) override;
    // PIN1 of the card: verify, unblock with the PUK, change, switch the lock on and off.
    ::ndk::ScopedAStatus supplyIccPinForApp(int32_t serial, const std::string& pin,
                                            const std::string& aid) override;
    ::ndk::ScopedAStatus supplyIccPukForApp(int32_t serial, const std::string& puk,
                                            const std::string& pin,
                                            const std::string& aid) override;
    ::ndk::ScopedAStatus changeIccPinForApp(int32_t serial, const std::string& oldPin,
                                            const std::string& newPin,
                                            const std::string& aid) override;
    ::ndk::ScopedAStatus getFacilityLockForApp(int32_t serial, const std::string& facility,
                                               const std::string& password, int32_t serviceClass,
                                               const std::string& appId) override;
    ::ndk::ScopedAStatus setFacilityLockForApp(int32_t serial, const std::string& facility,
                                               bool lockState, const std::string& password,
                                               int32_t serviceClass,
                                               const std::string& appId) override;

  private:
    /**
     * One UIM PIN1 request (pinTlv is the value of its TLV 0x02). *retries receives the
     * attempts left (of the PUK if unblock), -1 when the modem did not say.
     */
    ::aidl::android::hardware::radio::RadioError pinRequest(uint16_t message,
                                                            const qmi::Bytes& pinTlv,
                                                            bool unblock, int32_t* retries);

    std::shared_ptr<Modem> mModem;
};

class RadioNetwork : public minimal::RadioNetwork {
  public:
    RadioNetwork(std::shared_ptr<minimal::SlotContext> context, std::shared_ptr<Modem> modem);

    /** NAS told us the serving system or the signal changed. */
    void onNetworkStateChanged();
    /** NAS reported a signal change: read the new values and tell the framework. */
    void onSignalChanged();
    /** Once after the QMUX client is up. */
    void setup();

  protected:
    ::ndk::ScopedAStatus getDataRegistrationState(int32_t serial) override;
    ::ndk::ScopedAStatus getVoiceRegistrationState(int32_t serial) override;
    ::ndk::ScopedAStatus getVoiceRadioTechnology(int32_t serial) override;
    ::aidl::android::hardware::radio::network::RegStateResult servingSystem(bool voice);
    ::aidl::android::hardware::radio::network::SignalStrength signal();
    ::ndk::ScopedAStatus getSignalStrength(int32_t serial) override;
    // Which radio technologies the modem may use, and how it picks the network.
    ::ndk::ScopedAStatus getAllowedNetworkTypesBitmap(int32_t serial) override;
    ::ndk::ScopedAStatus setAllowedNetworkTypesBitmap(int32_t serial,
                                                      int32_t networkTypeBitmap) override;
    ::ndk::ScopedAStatus getNetworkSelectionMode(int32_t serial) override;
    ::ndk::ScopedAStatus getAvailableNetworks(int32_t serial) override;
    /** The networks the modem finds (NAS network scan, up to a few minutes). */
    bool scanNetworks(std::vector<::aidl::android::hardware::radio::network::OperatorInfo>* found,
                      uint16_t* qmiError);
    ::ndk::ScopedAStatus setNetworkSelectionModeAutomatic(int32_t serial) override;
    ::ndk::ScopedAStatus setNetworkSelectionModeManual(
            int32_t serial, const std::string& operatorNumeric,
            ::aidl::android::hardware::radio::AccessNetwork ran) override;

  private:
    /** QMI mode preference bits (GSM, UMTS, LTE, ...) of the technologies the modem has. */
    uint16_t modemModes();

    std::shared_ptr<Modem> mModem;
    std::mutex mGuard;
    uint16_t mModemModes = 0;
};

/**
 * Mobile data: one IPv4 data call. QMI WDS starts the network on the modem's first multiplexed
 * data port; the kernel's BAM-DMUX driver carries it as the raw-IP network device wwan0, which
 * gets the address the network assigned.
 */
class RadioData : public minimal::RadioData {
  public:
    RadioData(std::shared_ptr<minimal::SlotContext> context, std::shared_ptr<Modem> modem);

    /** WDS told us the packet data connection changed (1 = disconnected). */
    void onPacketServiceStatus(uint8_t status);

  protected:
    ::ndk::ScopedAStatus deactivateDataCall(
            int32_t serial, int32_t cid,
            ::aidl::android::hardware::radio::data::DataRequestReason reason) override;
    ::ndk::ScopedAStatus setupDataCall(
            int32_t serial, ::aidl::android::hardware::radio::AccessNetwork accessNetwork,
            const ::aidl::android::hardware::radio::data::DataProfileInfo& dataProfileInfo,
            bool roamingAllowed, ::aidl::android::hardware::radio::data::DataRequestReason reason,
            const std::vector<::aidl::android::hardware::radio::data::LinkAddress>& addresses,
            const std::vector<std::string>& dnses, int32_t pduSessionId,
            const std::optional<::aidl::android::hardware::radio::data::SliceInfo>& sliceInfo,
            bool matchAllRuleAllowed) override;

  private:
    bool preparePort();

    std::shared_ptr<Modem> mModem;
    std::mutex mGuard;
    bool mPortPrepared = false;
    std::map<int32_t, uint32_t> mPacketDataHandles;  // data call id -> WDS packet data handle
};

}  // namespace android::hardware::radio::ef60
