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

    // Dynamic RGB illumination: starts the thread that takes the music colours of the audio HAL
    // from the socket init made for this service (see Lights.cpp). Service only.
    void startMusic();

  private:
    void applyRgbLocked();
    bool musicWinsLocked() const;
    void applyMusicLocked();
    void musicLoop(int fd);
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

    // Backlight level kept for the next boot (see Lights.cpp)
    std::mutex mSaveLock;
    std::condition_variable mSaveCv;
    std::thread mSaver;
    int mPending = 0;                                   // level waiting to be kept, 0 = none
    std::chrono::steady_clock::time_point mPendingSince{};
    int mSaved = 0;                                     // level in the file, 0 = unknown
};

}  // namespace aidl::android::hardware::light
