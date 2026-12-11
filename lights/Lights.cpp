#define LOG_TAG "lights-ef60"

#include "Lights.h"

#include <cutils/sockets.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/parseint.h>
#include <android-base/strings.h>

#include <algorithm>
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

/*
 * Blinking is done by the LP5523 itself (kernel: leds-lp5523 rgb_blink, "<red> <green> <blue>
 * <on ms> <off ms>", "0" = stop): one engine per colour, started together. The timer trigger
 * that was used before is one software timer per channel, each started when its channel is
 * set up - the red, green and blue of a colour were lit at different times (measured
 * 2026-12-12: a magenta light blinking 1 s / 1 s was red alone, then blue alone), and the
 * timers stop while the phone is suspended.
 */
constexpr char kBlinkPath[] = "/sys/devices/platform/soc/f9965000.i2c/i2c-3/3-0032/rgb_blink";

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

/*
 * Dynamic RGB illumination. The audio HAL converts the music it plays to colours and sends them
 * as datagrams (8 bytes: 'E' 'L' 1, 1 = colour / 0 = release, red, green, blue, 0) to the socket
 * init creates for this service; the LED stays with this HAL. The music colour is one more
 * state next to the three of the framework:
 *
 *   attention > notification > battery light that blinks (battery low) > music >
 *   steady battery light (charging, full)
 *
 * A steady battery light is below the music because it is on for as long as the phone charges;
 * it is back the moment the music colour is released. Nothing of the framework's states is
 * changed or dropped: they are kept as they come and shown again by applyRgbLocked().
 * A colour that is not followed by another packet within kMusicTimeoutMs is released here (the
 * audio HAL sends at least every 100 ms while it holds one).
 */
constexpr char kMusicSocket[] = "ef60_musicled";
constexpr int kMusicTimeoutMs = 500;

bool Lights::musicWinsLocked() const {
    if (!mMusicActive || isLit(mAttention) || isLit(mNotification)) return false;
    return !(isLit(mBattery) && mBattery.flashMode != FlashMode::NONE);
}

// Up to 50 colours per second: the six brightness files stay open and only a value that changed
// is written (one I2C register each).
void Lights::applyMusicLocked() {
    const char* const leds[6] = {kRed[0], kRed[1], kGreen[0], kGreen[1], kBlue[0], kBlue[1]};
    if (!mMusicShown) {
        stopBlinkLocked();
        for (int i = 0; i < 6; i++) {
            writeLed(leds[i], "trigger", "none");
            mMusicLast[i] = -1;
        }
        mMusicShown = true;
    }
    for (int i = 0; i < 6; i++) {
        const int value = mMusic[i / 2];
        if (value == mMusicLast[i]) continue;
        if (mMusicFd[i] < 0) {
            const std::string path = std::string(kLedDir) + leds[i] + "/brightness";
            mMusicFd[i] = open(path.c_str(), O_WRONLY | O_CLOEXEC);
            if (mMusicFd[i] < 0) {
                PLOG(WARNING) << "open " << path;
                continue;
            }
        }
        char text[8];
        const int len = snprintf(text, sizeof(text), "%d", value);
        if (pwrite(mMusicFd[i], text, len, 0) == len) mMusicLast[i] = value;
    }
}

void Lights::musicLoop(int fd) {
    bool held = false;
    for (;;) {
        struct pollfd p = {fd, POLLIN, 0};
        // no timeout (and no wakeup) while no colour is held
        const int n = TEMP_FAILURE_RETRY(poll(&p, 1, held ? kMusicTimeoutMs : -1));
        uint8_t pkt[16];
        bool colour = false;
        if (n > 0) {
            const ssize_t len = TEMP_FAILURE_RETRY(recv(fd, pkt, sizeof(pkt), 0));
            if (len != 8 || pkt[0] != 'E' || pkt[1] != 'L' || pkt[2] != 1) continue;
            colour = pkt[3] == 1;
        } else if (n < 0) {
            PLOG(ERROR) << "music socket";
            return;
        }
        std::lock_guard<std::mutex> lock(mLock);
        held = colour;
        mMusicActive = colour;
        if (colour) {
            mMusic[0] = pkt[4];
            mMusic[1] = pkt[5];
            mMusic[2] = pkt[6];
        }
        if (musicWinsLocked()) {
            applyMusicLocked();
        } else if (mMusicShown) {
            applyRgbLocked();  // released, or something above the music came on
        }
    }
}

void Lights::startMusic() {
    if (!mHasRgb) return;
    const int fd = android_get_control_socket(kMusicSocket);
    if (fd < 0) {
        LOG(WARNING) << "no music socket: dynamic RGB illumination is not available";
        return;
    }
    std::thread(&Lights::musicLoop, this, fd).detach();
}

void Lights::stopBlinkLocked() {
    if (!mBlinking) return;
    // the channels show the brightness of their LED class devices again
    if (!::android::base::WriteStringToFile("0", kBlinkPath)) PLOG(WARNING) << "stop " << kBlinkPath;
    mBlinking = false;
}

void Lights::applyRgbLocked() {
    if (musicWinsLocked()) {
        applyMusicLocked();
        return;
    }
    mMusicShown = false;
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
    if (onMs > 0 && offMs > 0 && (r | g | b) != 0) {
        const int want[5] = {r, g, b, onMs, offMs};
        if (mBlinking && std::equal(want, want + 5, mBlink)) return;  // as it blinks already
        // what the channels show when the blinking ends: nothing, until the next state
        for (const char* led : kRed) setLed(led, 0, 0, 0);
        for (const char* led : kGreen) setLed(led, 0, 0, 0);
        for (const char* led : kBlue) setLed(led, 0, 0, 0);
        char text[48];
        snprintf(text, sizeof(text), "%d %d %d %d %d", r, g, b, onMs, offMs);
        if (::android::base::WriteStringToFile(text, kBlinkPath)) {
            mBlinking = true;
            std::copy(want, want + 5, mBlink);
            return;
        }
        // a kernel without rgb_blink: the timer triggers, as before
        PLOG(WARNING) << "write " << kBlinkPath << " = " << text;
    }
    stopBlinkLocked();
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
