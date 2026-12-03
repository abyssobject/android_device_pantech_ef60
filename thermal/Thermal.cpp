#define LOG_TAG "thermal-ef60"

#include "Thermal.h"

#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/parseint.h>
#include <android-base/strings.h>

#include <algorithm>
#include <chrono>
#include <cmath>

namespace aidl::android::hardware::thermal::impl::ef60 {

using ndk::ScopedAStatus;

namespace {

/*
 * Thresholds, in degrees C. Only values the stock software used are set:
 *  - 90: the stock kernel's msm_thermal starts to lower the CPU frequency (qcom,limit-temp) and
 *    lets go 10 degrees lower (qcom,temp-hysteresis),
 *  - 120: the stock thermal-engine-8974.conf shuts the phone down (CPUn_MONITOR).
 * The stock configuration has no GPU, modem or battery levels, so those are reported without
 * thresholds.
 */
constexpr float kCpuSevere = 90.0f;
constexpr float kCpuShutdown = 120.0f;
constexpr float kHysteresis = 10.0f;
constexpr auto kPollInterval = std::chrono::seconds(5);
constexpr size_t kSeverityCount = static_cast<size_t>(ThrottlingSeverity::SHUTDOWN) + 1;

std::vector<Sensor> makeSensors() {
    return {
            {"cpu0", "cpu0-thermal", TemperatureType::CPU, kCpuSevere, kCpuShutdown, ""},
            {"cpu1", "cpu1-thermal", TemperatureType::CPU, kCpuSevere, kCpuShutdown, ""},
            {"cpu2", "cpu2-thermal", TemperatureType::CPU, kCpuSevere, kCpuShutdown, ""},
            {"cpu3", "cpu3-thermal", TemperatureType::CPU, kCpuSevere, kCpuShutdown, ""},
            {"gpu-top", "gpu-top-thermal", TemperatureType::GPU, NAN, NAN, ""},
            {"gpu-bottom", "gpu-bottom-thermal", TemperatureType::GPU, NAN, NAN, ""},
            {"battery", "battery", TemperatureType::BATTERY, NAN, NAN, ""},
            {"modem-tx", "modemtx-thermal", TemperatureType::POWER_AMPLIFIER, NAN, NAN, ""},
    };
}

bool interfacesEqual(const std::shared_ptr<::ndk::ICInterface>& left,
                     const std::shared_ptr<::ndk::ICInterface>& right) {
    if (left == nullptr || right == nullptr || !left->isRemote() || !right->isRemote()) {
        return left == right;
    }
    return left->asBinder() == right->asBinder();
}

ThrottlingSeverity severityFor(const Sensor& s, float value) {
    if (!std::isnan(s.shutdown) && value >= s.shutdown) return ThrottlingSeverity::SHUTDOWN;
    if (std::isnan(s.severe)) return ThrottlingSeverity::NONE;
    if (value >= s.severe) return ThrottlingSeverity::SEVERE;
    /* stay at SEVERE until the temperature has dropped by the hysteresis */
    if (s.lastStatus >= ThrottlingSeverity::SEVERE && value > s.severe - kHysteresis) {
        return ThrottlingSeverity::SEVERE;
    }
    return ThrottlingSeverity::NONE;
}

TemperatureThreshold thresholdOf(const Sensor& s) {
    TemperatureThreshold t;
    t.type = s.type;
    t.name = s.name;
    t.hotThrottlingThresholds.assign(kSeverityCount, NAN);
    t.coldThrottlingThresholds.assign(kSeverityCount, NAN);
    t.hotThrottlingThresholds[static_cast<size_t>(ThrottlingSeverity::SEVERE)] = s.severe;
    t.hotThrottlingThresholds[static_cast<size_t>(ThrottlingSeverity::SHUTDOWN)] = s.shutdown;
    return t;
}

}  // namespace

Thermal::Thermal() : mSensors(makeSensors()) {
    for (int i = 0; i < 64; i++) {
        const std::string zone = "/sys/class/thermal/thermal_zone" + std::to_string(i);
        std::string type;
        if (!::android::base::ReadFileToString(zone + "/type", &type)) continue;
        type = ::android::base::Trim(type);
        for (auto& s : mSensors) {
            if (s.zoneType == type) s.tempPath = zone + "/temp";
        }
    }
    for (const auto& s : mSensors) {
        if (s.tempPath.empty()) {
            LOG(WARNING) << "no thermal zone of type " << s.zoneType << ", " << s.name
                         << " is not reported";
        } else {
            LOG(INFO) << s.name << " = " << s.tempPath;
        }
    }
    mWatcher = std::thread(&Thermal::watch, this);
}

Thermal::~Thermal() {
    {
        std::lock_guard<std::mutex> lock(mLock);
        mStop = true;
    }
    mWake.notify_all();
    if (mWatcher.joinable()) mWatcher.join();
}

/* Caller holds mLock. With store, the sensor remembers the status (the watcher's job). */
bool Thermal::readTemperature(Sensor& s, bool store, Temperature* out) {
    if (s.tempPath.empty()) return false;
    std::string text;
    int milli;
    if (!::android::base::ReadFileToString(s.tempPath, &text) ||
        !::android::base::ParseInt(::android::base::Trim(text), &milli)) {
        return false;
    }
    out->type = s.type;
    out->name = s.name;
    out->value = milli / 1000.0f;
    out->throttlingStatus = severityFor(s, out->value);
    if (store) s.lastStatus = out->throttlingStatus;
    return true;
}

/* Reports every change of a monitored sensor's level to the registered callbacks. */
void Thermal::watch() {
    std::unique_lock<std::mutex> lock(mLock);
    while (!mStop) {
        std::vector<Temperature> changed;
        for (auto& s : mSensors) {
            if (std::isnan(s.severe) && std::isnan(s.shutdown)) continue;
            const ThrottlingSeverity before = s.lastStatus;
            Temperature t;
            if (readTemperature(s, true, &t) && t.throttlingStatus != before) {
                LOG(WARNING) << s.name << " " << t.value << " C: level "
                             << toString(before) << " -> " << toString(t.throttlingStatus);
                changed.push_back(t);
            }
        }
        if (!changed.empty()) {
            const std::vector<Callback> callbacks = mCallbacks;
            lock.unlock();
            for (const auto& t : changed) {
                for (const auto& c : callbacks) {
                    if (c.filtered && c.type != t.type) continue;
                    if (!c.cb->notifyThrottling(t).isOk()) {
                        LOG(WARNING) << "a thermal callback could not be reached";
                    }
                }
            }
            lock.lock();
        }
        mWake.wait_for(lock, kPollInterval, [this] { return mStop; });
    }
}

ScopedAStatus Thermal::getCoolingDevices(std::vector<CoolingDevice>* out) {
    out->clear();
    return ScopedAStatus::ok();
}

ScopedAStatus Thermal::getCoolingDevicesWithType(CoolingType, std::vector<CoolingDevice>* out) {
    out->clear();
    return ScopedAStatus::ok();
}

ScopedAStatus Thermal::getTemperatures(std::vector<Temperature>* out) {
    std::lock_guard<std::mutex> lock(mLock);
    out->clear();
    for (auto& s : mSensors) {
        Temperature t;
        if (readTemperature(s, false, &t)) out->push_back(t);
    }
    return ScopedAStatus::ok();
}

ScopedAStatus Thermal::getTemperaturesWithType(TemperatureType type,
                                               std::vector<Temperature>* out) {
    std::lock_guard<std::mutex> lock(mLock);
    out->clear();
    for (auto& s : mSensors) {
        Temperature t;
        if (s.type == type && readTemperature(s, false, &t)) out->push_back(t);
    }
    return ScopedAStatus::ok();
}

ScopedAStatus Thermal::getTemperatureThresholds(std::vector<TemperatureThreshold>* out) {
    std::lock_guard<std::mutex> lock(mLock);
    out->clear();
    for (const auto& s : mSensors) {
        if (!s.tempPath.empty()) out->push_back(thresholdOf(s));
    }
    return ScopedAStatus::ok();
}

ScopedAStatus Thermal::getTemperatureThresholdsWithType(TemperatureType type,
                                                        std::vector<TemperatureThreshold>* out) {
    std::lock_guard<std::mutex> lock(mLock);
    out->clear();
    for (const auto& s : mSensors) {
        if (s.type == type && !s.tempPath.empty()) out->push_back(thresholdOf(s));
    }
    return ScopedAStatus::ok();
}

ScopedAStatus Thermal::addCallback(const std::shared_ptr<IThermalChangedCallback>& callback,
                                   bool filtered, TemperatureType type) {
    if (callback == nullptr) {
        return ScopedAStatus::fromExceptionCodeWithMessage(EX_ILLEGAL_ARGUMENT,
                                                           "Invalid nullptr callback");
    }
    std::vector<Temperature> current;
    {
        std::lock_guard<std::mutex> lock(mLock);
        if (std::any_of(mCallbacks.begin(), mCallbacks.end(), [&](const Callback& c) {
                return interfacesEqual(c.cb, callback);
            })) {
            return ScopedAStatus::fromExceptionCodeWithMessage(EX_ILLEGAL_ARGUMENT,
                                                               "Callback already registered");
        }
        mCallbacks.push_back({callback, filtered, type});
        /* a new listener learns the present level of every monitored sensor */
        for (auto& s : mSensors) {
            if (std::isnan(s.severe) && std::isnan(s.shutdown)) continue;
            if (filtered && s.type != type) continue;
            Temperature t;
            if (readTemperature(s, false, &t)) current.push_back(t);
        }
    }
    for (const auto& t : current) callback->notifyThrottling(t);
    return ScopedAStatus::ok();
}

ScopedAStatus Thermal::registerThermalChangedCallback(
        const std::shared_ptr<IThermalChangedCallback>& callback) {
    return addCallback(callback, false, TemperatureType::UNKNOWN);
}

ScopedAStatus Thermal::registerThermalChangedCallbackWithType(
        const std::shared_ptr<IThermalChangedCallback>& callback, TemperatureType type) {
    return addCallback(callback, true, type);
}

ScopedAStatus Thermal::unregisterThermalChangedCallback(
        const std::shared_ptr<IThermalChangedCallback>& callback) {
    if (callback == nullptr) {
        return ScopedAStatus::fromExceptionCodeWithMessage(EX_ILLEGAL_ARGUMENT,
                                                           "Invalid nullptr callback");
    }
    std::lock_guard<std::mutex> lock(mLock);
    const auto before = mCallbacks.size();
    mCallbacks.erase(std::remove_if(mCallbacks.begin(), mCallbacks.end(),
                                    [&](const Callback& c) {
                                        return interfacesEqual(c.cb, callback);
                                    }),
                     mCallbacks.end());
    if (mCallbacks.size() == before) {
        return ScopedAStatus::fromExceptionCodeWithMessage(EX_ILLEGAL_ARGUMENT,
                                                           "Callback wasn't registered");
    }
    return ScopedAStatus::ok();
}

/* No cooling device exists, so these callbacks are kept but never called. */
ScopedAStatus Thermal::registerCoolingDeviceChangedCallbackWithType(
        const std::shared_ptr<ICoolingDeviceChangedCallback>& callback, CoolingType) {
    if (callback == nullptr) {
        return ScopedAStatus::fromExceptionCodeWithMessage(EX_ILLEGAL_ARGUMENT,
                                                           "Invalid nullptr callback");
    }
    std::lock_guard<std::mutex> lock(mLock);
    if (std::any_of(mCdevCallbacks.begin(), mCdevCallbacks.end(),
                    [&](const std::shared_ptr<ICoolingDeviceChangedCallback>& c) {
                        return interfacesEqual(c, callback);
                    })) {
        return ScopedAStatus::fromExceptionCodeWithMessage(EX_ILLEGAL_ARGUMENT,
                                                           "Callback already registered");
    }
    mCdevCallbacks.push_back(callback);
    return ScopedAStatus::ok();
}

ScopedAStatus Thermal::unregisterCoolingDeviceChangedCallback(
        const std::shared_ptr<ICoolingDeviceChangedCallback>& callback) {
    if (callback == nullptr) {
        return ScopedAStatus::fromExceptionCodeWithMessage(EX_ILLEGAL_ARGUMENT,
                                                           "Invalid nullptr callback");
    }
    std::lock_guard<std::mutex> lock(mLock);
    const auto before = mCdevCallbacks.size();
    mCdevCallbacks.erase(
            std::remove_if(mCdevCallbacks.begin(), mCdevCallbacks.end(),
                           [&](const std::shared_ptr<ICoolingDeviceChangedCallback>& c) {
                               return interfacesEqual(c, callback);
                           }),
            mCdevCallbacks.end());
    if (mCdevCallbacks.size() == before) {
        return ScopedAStatus::fromExceptionCodeWithMessage(EX_ILLEGAL_ARGUMENT,
                                                           "Callback wasn't registered");
    }
    return ScopedAStatus::ok();
}

ScopedAStatus Thermal::forecastSkinTemperature(int32_t, float*) {
    return ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

}  // namespace aidl::android::hardware::thermal::impl::ef60