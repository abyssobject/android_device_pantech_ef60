/*
 * Thermal HAL for the Pantech IM-A900 (ef60) on a mainline kernel.
 *
 * Temperatures come from the thermal zones the kernel registers for the MSM8974 tsens sensors and
 * the fuel gauge (/sys/class/thermal/thermal_zone*, matched by their "type"). There is no skin
 * thermistor in the device tree, so no SKIN sensor is reported and the framework's overall thermal
 * status stays NONE; the HAL makes the CPU, GPU and battery temperatures visible and reports the
 * two CPU levels the stock software had values for.
 *
 * The kernel does the actual protection (cpufreq limit in the ef60 cpufreq driver, critical trip
 * of the cpu zones); nothing here controls a cooling device, and none is reported.
 */
#pragma once

#include <aidl/android/hardware/thermal/BnThermal.h>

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
    float shutdown;         // degrees C, NAN = no threshold
    std::string tempPath;   // resolved at start, empty = zone not present
    ThrottlingSeverity lastStatus = ThrottlingSeverity::NONE;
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

    std::mutex mLock;   // sensors' lastStatus, callbacks
    std::vector<Sensor> mSensors;
    std::vector<Callback> mCallbacks;
    std::vector<std::shared_ptr<ICoolingDeviceChangedCallback>> mCdevCallbacks;

    std::thread mWatcher;
    std::condition_variable mWake;
    bool mStop = false;
};

}  // namespace aidl::android::hardware::thermal::impl::ef60