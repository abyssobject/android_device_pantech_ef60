#pragma once

#include <aidl/android/hardware/light/BnLights.h>

#include <mutex>
#include <string>

namespace aidl::android::hardware::light {

class Lights : public BnLights {
  public:
    Lights();

    ndk::ScopedAStatus setLightState(int32_t id, const HwLightState& state) override;
    ndk::ScopedAStatus getLights(std::vector<HwLight>* lights) override;

  private:
    void applyRgbLocked();

    std::string mBrightnessPath;
    int mMaxBrightness = 255;
    bool mHasRgb = false;
    bool mHasButtons = false;

    // RGB LED (LP5523): attention > notification > battery
    std::mutex mLock;
    HwLightState mAttention{};
    HwLightState mNotification{};
    HwLightState mBattery{};
};

}  // namespace aidl::android::hardware::light
