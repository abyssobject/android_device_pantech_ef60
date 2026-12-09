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
 * Thresholds, in degrees C. What is reported is what the kernel does:
 *  - LIGHT: the passive trip of the sensor's thermal zone, read from the kernel at start (cpu
 *    and gpu zones: the thermal framework throttles from there),
 *  - SEVERE 90 (cpu): the backstop poll of the ef60 cpufreq driver, the stock msm_thermal
 *    numbers (qcom,limit-temp 90, qcom,temp-hysteresis 10),
 *  - SHUTDOWN: the critical trip of the zone, read from the kernel. Without one (a kernel
 *    without that trip) 120 stays, the stock thermal-engine-8974.conf value (CPUn_MONITOR).
 * Battery and modem have no kernel trip and are reported without thresholds (the charger
 * daemon handles the battery temperature).
 */
constexpr float kCpuSevere = 90.0f;
constexpr float kCpuShutdown = 120.0f;
constexpr float kHysteresis = 10.0f;
constexpr auto kPollInterval = std::chrono::seconds(2);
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
    if (!std::isnan(s.severe)) {
        if (value >= s.severe) return ThrottlingSeverity::SEVERE;
        /* stay at SEVERE until the temperature has dropped by the hysteresis */
        if (s.lastStatus >= ThrottlingSeverity::SEVERE && value > s.severe - kHysteresis) {
            return ThrottlingSeverity::SEVERE;
        }
    }
    if (!std::isnan(s.light)) {
        if (value >= s.light) return ThrottlingSeverity::LIGHT;
        /* as the kernel: the trip is left once the temperature is under trip - hysteresis */
        if (s.lastStatus >= ThrottlingSeverity::LIGHT && value >= s.light - s.lightHyst) {
            return ThrottlingSeverity::LIGHT;
        }
    }
    return ThrottlingSeverity::NONE;
}

bool monitored(const Sensor& s) {
    return !std::isnan(s.light) || !std::isnan(s.severe) || !std::isnan(s.shutdown);
}

bool readInt(const std::string& path, int* out) {
    std::string text;
    return ::android::base::ReadFileToString(path, &text) &&
           ::android::base::ParseInt(::android::base::Trim(text), out);
}

/* the passive and critical trips of a zone, as the kernel has them */
void readTrips(const std::string& zone, Sensor* s) {
    for (int i = 0; i < 12; i++) {
        const std::string trip = zone + "/trip_point_" + std::to_string(i);
        std::string type;
        int milli;
        if (!::android::base::ReadFileToString(trip + "_type", &type)) break;
        if (!readInt(trip + "_temp", &milli)) continue;
        type = ::android::base::Trim(type);
        if (type == "passive" && std::isnan(s->light)) {
            int hyst = 0;
            readInt(trip + "_hyst", &hyst);
            s->light = milli / 1000.0f;
            s->lightHyst = hyst / 1000.0f;
        } else if (type == "critical") {
            s->shutdown = milli / 1000.0f;
        }
    }
}

TemperatureThreshold thresholdOf(const Sensor& s) {
    TemperatureThreshold t;
    t.type = s.type;
    t.name = s.name;
    t.hotThrottlingThresholds.assign(kSeverityCount, NAN);
    t.coldThrottlingThresholds.assign(kSeverityCount, NAN);
    t.hotThrottlingThresholds[static_cast<size_t>(ThrottlingSeverity::LIGHT)] = s.light;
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
            if (s.zoneType != type) continue;
            s.tempPath = zone + "/temp";
            readTrips(zone, &s);
        }
    }
    for (const auto& s : mSensors) {
        if (s.tempPath.empty()) {
            LOG(WARNING) << "no thermal zone of type " << s.zoneType << ", " << s.name
                         << " is not reported";
        } else {
            LOG(INFO) << s.name << " = " << s.tempPath << " light " << s.light << " (hysteresis "
                      << s.lightHyst << ") severe " << s.severe << " shutdown " << s.shutdown;
        }
    }
    findCoolers();
    mWatcher = std::thread(&Thermal::watch, this);
}

/* The kernel's cooling devices: cpufreq-cpuN (one per CPU) and the GPU's devfreq one. */
void Thermal::findCoolers() {
    for (int i = 0; i < 32; i++) {
        const std::string dev = "/sys/class/thermal/cooling_device" + std::to_string(i);
        std::string type;
        if (!::android::base::ReadFileToString(dev + "/type", &type)) continue;
        type = ::android::base::Trim(type);
        Cooler c;
        if (type.rfind("cpufreq-", 0) == 0) {
            c.name = type.substr(8);
            c.type = CoolingType::CPU;
        } else if (type.rfind("devfreq-", 0) == 0 && type.find("gpu") != std::string::npos) {
            c.name = "gpu";
            c.type = CoolingType::GPU;
        } else {
            continue;
        }
        c.statePath = dev + "/cur_state";
        LOG(INFO) << "cooling device " << c.name << " = " << c.statePath;
        mCoolers.push_back(c);
    }
    if (mCoolers.empty()) LOG(WARNING) << "the kernel has no cpu / gpu cooling device";
}

bool Thermal::readCooler(const Cooler& c, CoolingDevice* out) {
    int state;
    if (!readInt(c.statePath, &state)) return false;
    out->type = c.type;
    out->name = c.name;
    out->value = state;
    return true;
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
            if (!monitored(s)) continue;
            const ThrottlingSeverity before = s.lastStatus;
            Temperature t;
            if (readTemperature(s, true, &t) && t.throttlingStatus != before) {
                LOG(WARNING) << s.name << " " << t.value << " C: level "
                             << toString(before) << " -> " << toString(t.throttlingStatus);
                changed.push_back(t);
            }
        }
        std::vector<CoolingDevice> moved;
        for (auto& c : mCoolers) {
            CoolingDevice d;
            if (readCooler(c, &d) && d.value != c.last) {
                /* the first step and the release are worth a log line, the steps between not */
                if (c.last == 0 || d.value == 0) {
                    LOG(INFO) << "cooling device " << c.name << ": state " << c.last << " -> "
                              << d.value;
                }
                c.last = static_cast<int>(d.value);
                moved.push_back(d);
            }
        }
        if (!changed.empty() || !moved.empty()) {
            const std::vector<Callback> callbacks = mCallbacks;
            const std::vector<CdevCallback> cdevCallbacks = mCdevCallbacks;
            lock.unlock();
            for (const auto& t : changed) {
                for (const auto& c : callbacks) {
                    if (c.filtered && c.type != t.type) continue;
                    if (!c.cb->notifyThrottling(t).isOk()) {
                        LOG(WARNING) << "a thermal callback could not be reached";
                    }
                }
            }
            for (const auto& d : moved) {
                for (const auto& c : cdevCallbacks) {
                    if (c.type != d.type) continue;
                    if (!c.cb->notifyCoolingDeviceChanged(d).isOk()) {
                        LOG(WARNING) << "a cooling device callback could not be reached";
                    }
                }
            }
            lock.lock();
        }
        mWake.wait_for(lock, kPollInterval, [this] { return mStop; });
    }
}

ScopedAStatus Thermal::getCoolingDevices(std::vector<CoolingDevice>* out) {
    std::lock_guard<std::mutex> lock(mLock);
    out->clear();
    for (const auto& c : mCoolers) {
        CoolingDevice d;
        if (readCooler(c, &d)) out->push_back(d);
    }
    return ScopedAStatus::ok();
}

ScopedAStatus Thermal::getCoolingDevicesWithType(CoolingType type,
                                                 std::vector<CoolingDevice>* out) {
    std::lock_guard<std::mutex> lock(mLock);
    out->clear();
    for (const auto& c : mCoolers) {
        CoolingDevice d;
        if (c.type == type && readCooler(c, &d)) out->push_back(d);
    }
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
            if (!monitored(s)) continue;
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

/* Called by the watcher when a cooling device of the registered type changes its state. */
ScopedAStatus Thermal::registerCoolingDeviceChangedCallbackWithType(
        const std::shared_ptr<ICoolingDeviceChangedCallback>& callback, CoolingType type) {
    if (callback == nullptr) {
        return ScopedAStatus::fromExceptionCodeWithMessage(EX_ILLEGAL_ARGUMENT,
                                                           "Invalid nullptr callback");
    }
    std::vector<CoolingDevice> current;
    {
        std::lock_guard<std::mutex> lock(mLock);
        if (std::any_of(mCdevCallbacks.begin(), mCdevCallbacks.end(),
                        [&](const CdevCallback& c) { return interfacesEqual(c.cb, callback); })) {
            return ScopedAStatus::fromExceptionCodeWithMessage(EX_ILLEGAL_ARGUMENT,
                                                               "Callback already registered");
        }
        mCdevCallbacks.push_back({callback, type});
        for (const auto& c : mCoolers) {
            CoolingDevice d;
            if (c.type == type && readCooler(c, &d)) current.push_back(d);
        }
    }
    for (const auto& d : current) callback->notifyCoolingDeviceChanged(d);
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
                           [&](const CdevCallback& c) { return interfacesEqual(c.cb, callback); }),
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