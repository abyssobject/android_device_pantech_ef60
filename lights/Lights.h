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

    // Dynamic RGB illumination: starts the thread that takes the music colours of the audio HAL
    // from the socket init made for this service (see Lights.cpp). Service only.
    void startMusic();

  private:
    void applyRgbLocked();
    bool musicWinsLocked() const;
    void applyMusicLocked();
    void musicLoop(int fd);

    std::string mBrightnessPath;
    int mMaxBrightness = 255;
    bool mHasRgb = false;
    bool mHasButtons = false;

    // RGB LED (LP5523): attention > notification > battery
    std::mutex mLock;
    HwLightState mAttention{};
    HwLightState mNotification{};
    HwLightState mBattery{};
    // ... and the music colour: below a notification, an attention light and a blinking
    // battery light, above a steady battery light
    void stopBlinkLocked();
    bool mBlinking = false;         // the chip blinks (rgb_blink)
    int mBlink[5] = {0, 0, 0, 0, 0};  // red, green, blue, on ms, off ms
    bool mMusicActive = false;      // the audio HAL holds a colour
    int mMusic[3] = {0, 0, 0};      // red, green, blue
    bool mMusicShown = false;       // the LED shows the music colour
    int mMusicFd[6] = {-1, -1, -1, -1, -1, -1};
    int mMusicLast[6] = {-1, -1, -1, -1, -1, -1};
};

}  // namespace aidl::android::hardware::light
