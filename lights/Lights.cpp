#define LOG_TAG "lights-ef60"

#include "Lights.h"

#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/parseint.h>
#include <android-base/strings.h>

#include <dirent.h>
#include <stdio.h>
#include <unistd.h>

namespace aidl::android::hardware::light {

namespace {

constexpr char kBacklightDir[] = "/sys/class/backlight";
constexpr char kLedDir[] = "/sys/class/leds/";
// Never write 0 while the panel is on: the framework turns the display off through the
// composer, and a zero level here would only leave a lit-but-black panel state.
constexpr int kMinBrightness = 2;

/*
 * The level the panel had, kept for the next boot. The kernel lights the panel 1.5 s into the
 * boot and cannot know the user's brightness (it starts with the panel's on-sequence value,
 * 110 of 216); Android only writes its level when the display power controller starts, about
 * 30 s later, with the boot animation already running. "--restore" (init, post-fs-data: the
 * first moment /data can be read) writes the kept level, so the boot animation starts with it.
 *
 * Kept is a level that stayed for kSaveHold: not the steps of a brightness ramp, and not the
 * dimmed level before the screen times out (the framework dims for at most 7 s,
 * config_maximumScreenDimDuration). Off (0) is never kept.
 */
constexpr char kSavedLevelDir[] = "/data/vendor/ef60_bl";
constexpr char kSavedLevelPath[] = "/data/vendor/ef60_bl/level";
constexpr char kSavedLevelTmp[] = "/data/vendor/ef60_bl/level.tmp";
constexpr auto kSaveHold = std::chrono::seconds(10);

enum : int32_t {
    kBacklightId = 0,
    kButtonsId = 1,
    kNotificationsId = 2,
    kAttentionId = 3,
    kBatteryId = 4,
};

/*
 * LP5523 channels as named in the kernel device tree (channel map of the vendor software, see
 * the dts): the notification LED has a left and a right RGB group that always show the same.
 * The colours have not been checked by eye yet.
 */
constexpr const char* kRed[] = {"rgb-left-red", "rgb-right-red"};
constexpr const char* kGreen[] = {"rgb-left-green", "rgb-right-green"};
constexpr const char* kBlue[] = {"rgb-left-blue", "rgb-right-blue"};
constexpr const char* kButtons[] = {"button-backlight-0", "button-backlight-1"};

int rgbToBrightness(int32_t color) {
    int r = (color >> 16) & 0xff, g = (color >> 8) & 0xff, b = color & 0xff;
    return (77 * r + 150 * g + 29 * b) >> 8;
}

bool isLit(const HwLightState& state) {
    return (state.color & 0x00ffffff) != 0;
}

bool writeLed(const char* led, const char* attr, const std::string& value) {
    const std::string path = std::string(kLedDir) + led + "/" + attr;
    if (::android::base::WriteStringToFile(value, path)) return true;
    PLOG(WARNING) << "write " << path << " = " << value;
    return false;
}

// delay_on / delay_off appear when the timer trigger is set and get their owner from ueventd
// a moment later (change uevent): retry for a short while.
bool writeLedRetry(const char* led, const char* attr, const std::string& value) {
    const std::string path = std::string(kLedDir) + led + "/" + attr;
    for (int i = 0; i < 30; i++) {
        if (::android::base::WriteStringToFile(value, path)) return true;
        usleep(10000);
    }
    PLOG(WARNING) << "write " << path << " = " << value;
    return false;
}

void setLed(const char* led, int level, int onMs, int offMs) {
    if (level <= 0) {
        writeLed(led, "trigger", "none");
        writeLed(led, "brightness", "0");
        return;
    }
    if (onMs > 0 && offMs > 0) {
        // Blinking by the kernel's timer trigger (software timer: it does not run while the
        // phone is suspended, the LED then keeps its last state).
        writeLed(led, "trigger", "timer");
        writeLedRetry(led, "delay_on", std::to_string(onMs));
        writeLedRetry(led, "delay_off", std::to_string(offMs));
        writeLed(led, "brightness", std::to_string(level));
    } else {
        writeLed(led, "trigger", "none");
        writeLed(led, "brightness", std::to_string(level));
    }
}

}  // namespace

bool Lights::restoreBacklight() {
    if (mBrightnessPath.empty() || mSaved <= 0) {
        LOG(INFO) << "backlight restore: nothing kept";
        return false;
    }
    if (!::android::base::WriteStringToFile(std::to_string(mSaved), mBrightnessPath)) {
        PLOG(ERROR) << "backlight restore: write " << mBrightnessPath;
        return false;
    }
    LOG(INFO) << "backlight restore: " << mSaved << " of " << mMaxBrightness;
    return true;
}

void Lights::noteBacklight(int value) {
    std::lock_guard<std::mutex> lock(mSaveLock);
    if (value <= 0) {
        mPending = 0;
    } else if (value != mPending) {
        mPending = value;
        mPendingSince = std::chrono::steady_clock::now();
        mSaveCv.notify_one();
    }
}

void Lights::saverLoop() {
    std::unique_lock<std::mutex> lock(mSaveLock);
    for (;;) {
        if (mPending == 0 || mPending == mSaved) {
            mSaveCv.wait(lock);
            continue;
        }
        const auto due = mPendingSince + kSaveHold;
        if (std::chrono::steady_clock::now() < due) {
            mSaveCv.wait_until(lock, due);
            continue;  // look again: the level may have changed or gone off meanwhile
        }
        const int value = mPending;
        lock.unlock();
        bool ok = ::android::base::WriteStringToFile(std::to_string(value) + "\n",
                                                     kSavedLevelTmp) &&
                  rename(kSavedLevelTmp, kSavedLevelPath) == 0;
        if (!ok) PLOG(WARNING) << "keep backlight level " << value;
        lock.lock();
        // a failed write is not retried until the level changes again
        mSaved = value;
    }
}

Lights::Lights(bool restoreOnly) {
    // The backlight device is the DSI panel's (fd922800.dsi.0); take the first entry.
    if (DIR* d = opendir(kBacklightDir)) {
        while (struct dirent* e = readdir(d)) {
            if (e->d_name[0] == '.') continue;
            std::string base = std::string(kBacklightDir) + "/" + e->d_name;
            std::string max;
            if (::android::base::ReadFileToString(base + "/max_brightness", &max)) {
                ::android::base::ParseInt(::android::base::Trim(max), &mMaxBrightness);
                mBrightnessPath = base + "/brightness";
                break;
            }
        }
        closedir(d);
    }
    mHasRgb = access((std::string(kLedDir) + kRed[0] + "/brightness").c_str(), F_OK) == 0;
    mHasButtons = access((std::string(kLedDir) + kButtons[0] + "/brightness").c_str(), F_OK) == 0;
    LOG(INFO) << "backlight: " << (mBrightnessPath.empty() ? "none" : mBrightnessPath) << " max "
              << mMaxBrightness << ", rgb led " << mHasRgb << ", button backlight " << mHasButtons;

    std::string kept;
    int level = 0;
    if (::android::base::ReadFileToString(kSavedLevelPath, &kept) &&
        ::android::base::ParseInt(::android::base::Trim(kept), &level) &&
        level >= kMinBrightness && level <= mMaxBrightness) {
        mSaved = level;
    }
    if (!restoreOnly && !mBrightnessPath.empty() && access(kSavedLevelDir, W_OK) == 0) {
        mSaver = std::thread(&Lights::saverLoop, this);
        mSaver.detach();
    }
}

void Lights::applyRgbLocked() {
    const HwLightState* state = &mNotification;
    if (isLit(mAttention)) {
        state = &mAttention;
    } else if (isLit(mNotification)) {
        state = &mNotification;
    } else if (isLit(mBattery)) {
        state = &mBattery;
    }
    int r = (state->color >> 16) & 0xff, g = (state->color >> 8) & 0xff, b = state->color & 0xff;
    int onMs = 0, offMs = 0;
    if (state->flashMode == FlashMode::TIMED || state->flashMode == FlashMode::HARDWARE) {
        onMs = state->flashOnMs;
        offMs = state->flashOffMs;
    }
    for (const char* led : kRed) setLed(led, r, onMs, offMs);
    for (const char* led : kGreen) setLed(led, g, onMs, offMs);
    for (const char* led : kBlue) setLed(led, b, onMs, offMs);
}

ndk::ScopedAStatus Lights::setLightState(int32_t id, const HwLightState& state) {
    switch (id) {
        case kBacklightId: {
            if (mBrightnessPath.empty()) break;
            int level = rgbToBrightness(state.color);
            int value = level * mMaxBrightness / 255;
            if (level > 0 && value < kMinBrightness) value = kMinBrightness;
            if (!::android::base::WriteStringToFile(std::to_string(value), mBrightnessPath)) {
                PLOG(ERROR) << "write " << mBrightnessPath;
                return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
            }
            noteBacklight(value);
            return ndk::ScopedAStatus::ok();
        }
        case kButtonsId: {
            if (!mHasButtons) break;
            int level = rgbToBrightness(state.color);
            for (const char* led : kButtons) writeLed(led, "brightness", std::to_string(level));
            return ndk::ScopedAStatus::ok();
        }
        case kNotificationsId:
        case kAttentionId:
        case kBatteryId: {
            if (!mHasRgb) break;
            std::lock_guard<std::mutex> lock(mLock);
            if (id == kNotificationsId) mNotification = state;
            if (id == kAttentionId) mAttention = state;
            if (id == kBatteryId) mBattery = state;
            applyRgbLocked();
            return ndk::ScopedAStatus::ok();
        }
        default:
            break;
    }
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Lights::getLights(std::vector<HwLight>* lights) {
    auto add = [lights](int32_t id, LightType type) {
        HwLight l;
        l.id = id;
        l.ordinal = 0;
        l.type = type;
        lights->push_back(l);
    };
    if (!mBrightnessPath.empty()) add(kBacklightId, LightType::BACKLIGHT);
    if (mHasButtons) add(kButtonsId, LightType::BUTTONS);
    if (mHasRgb) {
        add(kNotificationsId, LightType::NOTIFICATIONS);
        add(kAttentionId, LightType::ATTENTION);
        add(kBatteryId, LightType::BATTERY);
    }
    return ndk::ScopedAStatus::ok();
}

}  // namespace aidl::android::hardware::light
