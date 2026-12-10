#pragma once

#include <aidl/android/hardware/light/BnLights.h>

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>

namespace aidl::android::hardware::light {

class Lights : public BnLights {
  public:
    // restoreOnly: no saver thread, the caller only wants restoreBacklight() (boot, before the
    // service starts)
    explicit Lights(bool restoreOnly = false);

    ndk::ScopedAStatus setLightState(int32_t id, const HwLightState& state) override;
    ndk::ScopedAStatus getLights(std::vector<HwLight>* lights) override;

    // Writes the level kept from the last boot to the panel. False: nothing kept or no backlight.
    bool restoreBacklight();

  private:
    void applyRgbLocked();
    void saverLoop();
    void noteBacklight(int value);

    std::string mBrightnessPath;
    int mMaxBrightness = 255;
    bool mHasRgb = false;
    bool mHasButtons = false;

    // RGB LED (LP5523): attention > notification > battery
    std::mutex mLock;
    HwLightState mAttention{};
    HwLightState mNotification{};
    HwLightState mBattery{};

    // Backlight level kept for the next boot (see Lights.cpp)
    std::mutex mSaveLock;
    std::condition_variable mSaveCv;
    std::thread mSaver;
    int mPending = 0;                                   // level waiting to be kept, 0 = none
    std::chrono::steady_clock::time_point mPendingSince{};
    int mSaved = 0;                                     // level in the file, 0 = unknown
};

}  // namespace aidl::android::hardware::light
