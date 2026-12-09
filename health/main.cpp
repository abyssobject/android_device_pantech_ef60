/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Health HAL of the ef60: the default implementation (battery through the power supply
 * class) plus the eMMC statistics.
 */

#define LOG_TAG "health-ef60"

#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/parseint.h>
#include <android-base/strings.h>
#include <android/binder_interface_utils.h>
#include <health-impl/ChargerUtils.h>
#include <health-impl/Health.h>
#include <health/utils.h>

#include <mutex>
#include <sstream>

// battery temperature zones of the vendor charger policy (tools/chargerd)
#include "policy.h"

using aidl::android::hardware::health::BatteryChargingPolicy;
using aidl::android::hardware::health::BatteryHealth;
using aidl::android::hardware::health::DiskStats;
using aidl::android::hardware::health::HealthInfo;
using aidl::android::hardware::health::HalHealthLoop;
using aidl::android::hardware::health::Health;
using aidl::android::hardware::health::StorageInfo;
using aidl::android::hardware::health::charger::ChargerCallback;
using aidl::android::hardware::health::charger::ChargerModeMain;

namespace {

// The eMMC (sdhci f9824900, card mmc0:0001). The real path, not /sys/block/mmcblk0 or
// /sys/bus/mmc/devices: those are symbolic links.
constexpr char kCard[] = "/sys/devices/platform/soc/f9824900.mmc/mmc_host/mmc0/mmc0:0001/";

// Upper charging limit of the SMB347 driver, set by the Lineage health HAL (charging control,
// BoardConfig.mk). Below 100 the charger stops at that level on purpose.
constexpr char kChargeLimit[] = "/sys/class/power_supply/smb347-usb/charge_control_end_threshold";

// The charging policy the framework sees. The mainline charger has no "charging_policy" attribute,
// so BatteryMonitor left it INVALID: with the charging limit holding the battery at 75 %, the
// framework never considered the plugged-in phone as charging, and jobs that need charging - ART
// background dexopt above all - never ran; updated apps stayed uncompiled ("verify") and slow to
// start (12-06: YouTube Music ANR at its first start). LONG_LIFE (static threshold) is what
// JobScheduler counts as charging from 70 % on while power is connected.
BatteryChargingPolicy ChargingPolicy() {
    std::string text;
    unsigned limit = 100;
    if (!android::base::ReadFileToString(kChargeLimit, &text) ||
        !android::base::ParseUint(android::base::Trim(text), &limit)) {
        return BatteryChargingPolicy::DEFAULT;
    }
    return limit < 100 ? BatteryChargingPolicy::LONG_LIFE : BatteryChargingPolicy::DEFAULT;
}

class HealthEf60 : public Health {
  public:
    using Health::Health;

    void UpdateHealthInfo(HealthInfo* health_info) override {
        Health::UpdateHealthInfo(health_info);
        health_info->chargingPolicy = ChargingPolicy();
        health_info->batteryHealth = BatteryHealthFromZone(*health_info);
    }

    // The fuel gauge (max17058) has no "health" attribute, so the framework saw UNKNOWN.
    // The vendor kernel reported it from the battery temperature zone of its charger policy
    // (qpnp-charger.c get_prop_batt_health(): cold zone -> COLD, hot zone -> OVERHEAT, else
    // GOOD). Same zones and hysteresis here, from the function ef60-chargerd stops charging with.
    BatteryHealth BatteryHealthFromZone(const HealthInfo& info) {
        if (info.batteryHealth != BatteryHealth::UNKNOWN) return info.batteryHealth;
        if (!info.batteryPresent) return BatteryHealth::UNKNOWN;
        std::lock_guard<std::mutex> lock(mZoneLock);
        mZone = zone_next(mZone, info.batteryTemperatureTenthsCelsius);
        if (mZone == ZONE_COLD) return BatteryHealth::COLD;
        if (mZone == ZONE_HOT) return BatteryHealth::OVERHEAT;
        return mZone == ZONE_UNKNOWN ? BatteryHealth::UNKNOWN : BatteryHealth::GOOD;
    }

    ndk::ScopedAStatus getChargingPolicy(BatteryChargingPolicy* out) override {
        *out = ChargingPolicy();
        return ndk::ScopedAStatus::ok();
    }

    // Documentation/block/stat.rst: the first eleven fields, in the order of DiskStats.
    ndk::ScopedAStatus getDiskStats(std::vector<DiskStats>* out) override {
        std::string text;
        if (!android::base::ReadFileToString(std::string(kCard) + "block/mmcblk0/stat", &text)) {
            PLOG(ERROR) << "block/mmcblk0/stat";
            return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
        }
        std::istringstream in(text);
        int64_t v[11] = {};
        for (auto& x : v) {
            if (!(in >> x)) {
                LOG(ERROR) << "block/mmcblk0/stat: fewer than 11 fields";
                return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
            }
        }
        DiskStats s;
        s.reads = v[0];
        s.readMerges = v[1];
        s.readSectors = v[2];
        s.readTicks = v[3];
        s.writes = v[4];
        s.writeMerges = v[5];
        s.writeSectors = v[6];
        s.writeTicks = v[7];
        s.ioInFlight = v[8];
        s.ioTicks = v[9];
        s.ioInQueue = v[10];
        out->clear();
        out->push_back(s);
        return ndk::ScopedAStatus::ok();
    }

    // EXT_CSD of the card as the mmc core shows it: rev (EXT_CSD_REV), pre_eol_info and
    // life_time ("0xAA 0xBB") exist for eMMC 5.0 and later; an older card reports 0 for them.
    ndk::ScopedAStatus getStorageInfo(std::vector<StorageInfo>* out) override {
        static const char* const kVersion[] = {"4.0", "4.1", "4.2", "4.3", "Obsolete",
                                               "4.41", "4.5", "5.0", "5.1"};
        std::string rev;
        if (!android::base::ReadFileToString(std::string(kCard) + "rev", &rev)) {
            PLOG(ERROR) << "rev";
            return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
        }
        StorageInfo info;
        unsigned r = 0;
        info.version = "emmc";
        if (android::base::ParseUint(android::base::Trim(rev), &r) && r < std::size(kVersion)) {
            info.version = std::string("emmc ") + kVersion[r];
        }
        std::string text;
        unsigned eol = 0, a = 0, b = 0;
        if (android::base::ReadFileToString(std::string(kCard) + "pre_eol_info", &text)) {
            android::base::ParseUint(android::base::Trim(text), &eol);
        }
        if (android::base::ReadFileToString(std::string(kCard) + "life_time", &text)) {
            const auto parts = android::base::Tokenize(text, " \n");
            if (parts.size() >= 2) {
                android::base::ParseUint(parts[0], &a);
                android::base::ParseUint(parts[1], &b);
            }
        }
        info.eol = static_cast<int32_t>(eol);
        info.lifetimeA = static_cast<int32_t>(a);
        info.lifetimeB = static_cast<int32_t>(b);
        out->clear();
        out->push_back(info);
        return ndk::ScopedAStatus::ok();
    }

  private:
    std::mutex mZoneLock;
    int mZone = ZONE_UNKNOWN;
};

}  // namespace

int main(int argc, char** argv) {
    auto config = std::make_unique<healthd_config>();
    ::android::hardware::health::InitHealthdConfig(config.get());
    // Offline charging (androidboot.mode=charger) is what the stock LK starts at <= 4 % battery.
    // A long power-key press there restarts the phone, and a restart boots Android: only allow
    // it above 5 %, the level at which the stock kernel itself restarted into Android
    // (kernel drivers/misc/ef60_pwron.c, docs/OFFLINE_CHARGING.md).
    config->boot_min_cap = 6;
    auto binder = ndk::SharedRefBase::make<HealthEf60>("default", std::move(config));

    if (argc >= 2 && std::string_view(argv[1]) == "--charger") {
        return ChargerModeMain(binder, std::make_shared<ChargerCallback>(binder));
    }
    LOG(INFO) << "Starting health HAL.";
    auto loop = std::make_shared<HalHealthLoop>(binder, binder);
    return loop->StartLoop();
}