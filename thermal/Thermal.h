/*
 * Thermal HAL for the Pantech IM-A900 (ef60) on a mainline kernel.
 *
 * Temperatures come from the thermal zones the kernel registers for the MSM8974 tsens sensors and
 * the fuel gauge (/sys/class/thermal/thermal_zone*, matched by their "type"). There is no skin
 * thermistor in the device tree, so no SKIN sensor is reported and the framework's overall thermal
 * status stays NONE; the HAL makes the CPU, GPU and battery temperatures visible and reports the
 * two CPU levels the stock software had values for.
 *
 * The kernel does the actual protection and this HAL reports what the kernel does:
 *  - LIGHT: the zone's passive trip, read from the kernel at start (the thermal framework
 *    throttles the CPUs / the GPU step by step from there), with the trip's own hysteresis,
 *  - SEVERE (cpu): 90 C, the backstop poll of the ef60 cpufreq driver (stock msm-thermal value),
 *  - SHUTDOWN: the zone's critical trip, read from the kernel (the kernel powers off there).
 * The kernel's cooling devices (cpufreq-cpuN, devfreq GPU) are reported with their present
 * state; nothing here controls them.
 */
#pragma once

#include <aidl/android/hardware/thermal/BnThermal.h>

#include <cmath>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace aidl::android::hardware::thermal::impl::ef60 {

struct Sensor {
    std::string name;       // name reported to the framework
    std::string zoneType;   // "type" of the kernel thermal zone
    TemperatureType type;
    float severe;           // degrees C, NAN = no threshold
    float shutdown;         // degrees C, NAN = no threshold; replaced by the kernel's critical trip
    std::string tempPath;   // resolved at start, empty = zone not present
    ThrottlingSeverity lastStatus = ThrottlingSeverity::NONE;
    float light = NAN;      // the kernel's passive trip, NAN = the zone has none
    float lightHyst = 0;    // its hysteresis
};

struct Cooler {
    std::string name;       // "cpu0".."cpu3", "gpu"
    CoolingType type;
    std::string statePath;  // /sys/class/thermal/cooling_deviceN/cur_state
    int last = 0;           // state last reported to the callbacks
};

class Thermal : public BnThermal {
  public:
    Thermal();
    ~Thermal() override;

    ndk::ScopedAStatus getCoolingDevices(std::vector<CoolingDevice>* out) override;
    ndk::ScopedAStatus getCoolingDevicesWithType(CoolingType type,
                                                 std::vector<CoolingDevice>* out) override;
    ndk::ScopedAStatus getTemperatures(std::vector<Temperature>* out) override;
    ndk::ScopedAStatus getTemperaturesWithType(TemperatureType type,
                                               std::vector<Temperature>* out) override;
    ndk::ScopedAStatus getTemperatureThresholds(std::vector<TemperatureThreshold>* out) override;
    ndk::ScopedAStatus getTemperatureThresholdsWithType(
            TemperatureType type, std::vector<TemperatureThreshold>* out) override;
    ndk::ScopedAStatus registerThermalChangedCallback(
            const std::shared_ptr<IThermalChangedCallback>& callback) override;
    ndk::ScopedAStatus registerThermalChangedCallbackWithType(
            const std::shared_ptr<IThermalChangedCallback>& callback,
            TemperatureType type) override;
    ndk::ScopedAStatus unregisterThermalChangedCallback(
            const std::shared_ptr<IThermalChangedCallback>& callback) override;
    ndk::ScopedAStatus registerCoolingDeviceChangedCallbackWithType(
            const std::shared_ptr<ICoolingDeviceChangedCallback>& callback,
            CoolingType type) override;
    ndk::ScopedAStatus unregisterCoolingDeviceChangedCallback(
            const std::shared_ptr<ICoolingDeviceChangedCallback>& callback) override;
    ndk::ScopedAStatus forecastSkinTemperature(int32_t forecastSeconds, float* out) override;

  private:
    struct Callback {
        std::shared_ptr<IThermalChangedCallback> cb;
        bool filtered;
        TemperatureType type;
    };

    bool readTemperature(Sensor& s, bool keepStatus, Temperature* out);
    ndk::ScopedAStatus addCallback(const std::shared_ptr<IThermalChangedCallback>& callback,
                                   bool filtered, TemperatureType type);
    void watch();
    void findCoolers();
    bool readCooler(const Cooler& c, CoolingDevice* out);

    struct CdevCallback {
        std::shared_ptr<ICoolingDeviceChangedCallback> cb;
        CoolingType type;
    };

    std::mutex mLock;   // sensors' lastStatus, coolers' last, callbacks
    std::vector<Sensor> mSensors;
    std::vector<Cooler> mCoolers;
    std::vector<Callback> mCallbacks;
    std::vector<CdevCallback> mCdevCallbacks;

    std::thread mWatcher;
    std::condition_variable mWake;
    bool mStop = false;
};

}  // namespace aidl::android::hardware::thermal::impl::ef60