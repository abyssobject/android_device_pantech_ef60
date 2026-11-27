#pragma once

#include <aidl/android/hardware/light/BnLights.h>

#include <string>

namespace aidl::android::hardware::light {

class Lights : public BnLights {
  public:
    Lights();

    ndk::ScopedAStatus setLightState(int32_t id, const HwLightState& state) override;
    ndk::ScopedAStatus getLights(std::vector<HwLight>* lights) override;

  private:
    std::string mBrightnessPath;
    int mMaxBrightness = 255;
};

}  // namespace aidl::android::hardware::light
