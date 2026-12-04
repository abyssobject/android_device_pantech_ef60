/*
 * android.hardware.radio-service.ef60: see Ef60Radio.h.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "Ef60Radio.h"
#include "RadioMessaging.h"
#include "RadioVoice.h"

#include <android-base/logging.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>

#include <unistd.h>

namespace android::hardware::radio::ef60 {

using namespace std::string_literals;

// The modem's QMUX control port (SMD channel DATA5_CNTL); exists while the modem runs.
static constexpr char kQmuxPort[] = "/dev/wwan0qmi0";

static constexpr uint16_t kCtlGetVersionInfo = 0x0021;
static constexpr uint16_t kDmsSetEventReport = 0x0001;
static constexpr uint16_t kDmsEventReportInd = 0x0001;
static constexpr uint16_t kUimEventRegistration = 0x002e;
static constexpr uint16_t kUimStatusChangeInd = 0x0032;
static constexpr uint16_t kNasEventReportInd = 0x0002;
static constexpr uint16_t kNasServingSystemInd = 0x0024;
static constexpr uint16_t kNasSignalInfoInd = 0x0051;
static constexpr uint16_t kWdsPacketServiceStatusInd = 0x0022;

static std::vector<std::shared_ptr<ndk::ICInterface>> gPublishedHals;

template <typename T>
static void publish(const std::shared_ptr<T>& hal, const std::string& name) {
    const auto instance = T::descriptor + "/"s + name;
    gPublishedHals.push_back(hal);
    const auto status = AServiceManager_addService(hal->asBinder().get(), instance.c_str());
    CHECK_EQ(status, STATUS_OK) << instance;
    LOG(INFO) << "Published " << instance;
}

void main() {
    base::InitLogging(nullptr, base::LogdLogger(base::RADIO));
    base::SetDefaultTag("ef60-radio");
    base::SetMinimumLogSeverity(base::DEBUG);

    // Nothing is published before the modem is up: without it the phone simply has no radio.
    LOG(INFO) << "Waiting for " << kQmuxPort << " (appears when the modem runs)";
    while (access(kQmuxPort, R_OK | W_OK) != 0) sleep(2);

    ABinderProcess_setThreadPoolMaxThreadCount(2);
    ABinderProcess_startThreadPool();

    auto modem = std::make_shared<Modem>();
    auto context = std::make_shared<minimal::SlotContext>(1);
    auto config = ndk::SharedRefBase::make<RadioConfig>(modem);
    auto radioModem = ndk::SharedRefBase::make<RadioModem>(context, modem);
    auto sim = ndk::SharedRefBase::make<RadioSim>(context, modem);
    auto network = ndk::SharedRefBase::make<RadioNetwork>(context, modem);
    auto data = ndk::SharedRefBase::make<RadioData>(context, modem);
    auto messaging = ndk::SharedRefBase::make<RadioMessaging>(modem);
    auto voice = ndk::SharedRefBase::make<RadioVoice>(modem);

    // Indications arrive on the QMUX reader thread: only notify the framework here, it asks
    // for the new state through the HAL (a QMI request from this thread would wait for itself).
    const auto onIndication = [=](uint8_t svc, uint8_t client, uint16_t msg,
                                  const qmi::Tlvs& tlvs) {
        if (svc == qmi::DMS && msg == kDmsEventReportInd) {
            if (const auto mode = tlvs.u8(0x14)) radioModem->onOperatingMode(*mode);
        } else if (svc == qmi::UIM && msg == kUimStatusChangeInd) {
            sim->onCardStatusChanged();
        } else if (svc == qmi::NAS && msg == kNasServingSystemInd) {
            network->onNetworkStateChanged();
        } else if (svc == qmi::NAS && (msg == kNasEventReportInd || msg == kNasSignalInfoInd)) {
            network->onSignalChanged();
        } else if (svc == qmi::WDS && msg == kWdsPacketServiceStatusInd) {
            if (const auto v = tlvs.find(0x01); v && !v->empty()) {
                data->onPacketServiceStatus(client, (*v)[0]);
            }
        } else if (svc == qmi::WMS) {
            messaging->onIndication(msg, tlvs);
        } else if (svc == 0x09 /* VOICE */) {
            voice->onIndication(msg, tlvs);
        }
    };
    // The port goes away with the modem (stopped or restarted): start over through init.
    // A plain exit, not an abort: this is an expected event and should not leave a tombstone.
    const auto onDisconnect = [] {
        LOG(ERROR) << "Modem control port lost, restarting";
        _exit(1);
    };
    CHECK(modem->qmux.start(kQmuxPort, onIndication, onDisconnect));

    LOG(INFO) << "Modem operating mode " << modem->operatingMode();
    // For the log: the QMI services of this modem firmware (service id:major.minor).
    if (const auto versions = modem->qmux.request(qmi::CTL, kCtlGetVersionInfo)) {
        std::string list;
        if (const auto v = versions->find(0x01); v && !v->empty()) {
            for (size_t at = 1; at + 5 <= v->size() && at < 1 + 5u * (*v)[0]; at += 5) {
                list += " " + std::to_string((*v)[at]) + ":" +
                        std::to_string((*v)[at + 1] | (*v)[at + 2] << 8) + "." +
                        std::to_string((*v)[at + 3] | (*v)[at + 4] << 8);
            }
        }
        LOG(INFO) << "QMI services:" << list;
    }
    modem->qmux.request(qmi::DMS, kDmsSetEventReport, qmi::Tlvs().u8(0x14, 1));
    modem->qmux.request(qmi::UIM, kUimEventRegistration, qmi::Tlvs().u32(0x01, 0x1));
    network->setup();
    messaging->setup();
    voice->setup();

    publish<minimal::RadioConfig>(config, "default");
    for (const std::shared_ptr<minimal::RadioSlotBase>& hal :
         std::vector<std::shared_ptr<minimal::RadioSlotBase>>{radioModem, sim, network, data}) {
        context->addHal(hal);
    }
    publish<minimal::RadioData>(data, "slot1");
    publish<minimal::RadioModem>(radioModem, "slot1");
    publish<minimal::RadioNetwork>(network, "slot1");
    publish<minimal::RadioSim>(sim, "slot1");
    publish<RadioMessaging>(messaging, "slot1");
    publish<RadioVoice>(voice, "slot1");

    context->setConnected();
    LOG(INFO) << "EF60 radio HAL is operational";
    ABinderProcess_joinThreadPool();
    LOG(FATAL) << "EF60 radio HAL has stopped";
}

}  // namespace android::hardware::radio::ef60

int main() {
    android::hardware::radio::ef60::main();
    return EXIT_FAILURE;
}
