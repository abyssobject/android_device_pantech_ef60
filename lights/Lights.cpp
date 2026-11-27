#define LOG_TAG "lights-ef60"

#include "Lights.h"

#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/parseint.h>
#include <android-base/strings.h>

#include <dirent.h>

namespace aidl::android::hardware::light {

namespace {

constexpr char kBacklightDir[] = "/sys/class/backlight";
constexpr int kBacklightId = 0;
// Never write 0 while the panel is on: the framework turns the display off through the
// composer, and a zero level here would only leave a lit-but-black panel state.
constexpr int kMinBrightness = 2;

int rgbToBrightness(int32_t color) {
    int r = (color >> 16) & 0xff, g = (color >> 8) & 0xff, b = color & 0xff;
    return (77 * r + 150 * g + 29 * b) >> 8;
}

}  // namespace

Lights::Lights() {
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
    LOG(INFO) << "backlight: " << (mBrightnessPath.empty() ? "none" : mBrightnessPath)
              << " max " << mMaxBrightness;
}

ndk::ScopedAStatus Lights::setLightState(int32_t id, const HwLightState& state) {
    if (id != kBacklightId || mBrightnessPath.empty()) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }
    int level = rgbToBrightness(state.color);
    int value = level * mMaxBrightness / 255;
    if (level > 0 && value < kMinBrightness) value = kMinBrightness;
    if (!::android::base::WriteStringToFile(std::to_string(value), mBrightnessPath)) {
        PLOG(ERROR) << "write " << mBrightnessPath;
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Lights::getLights(std::vector<HwLight>* lights) {
    if (!mBrightnessPath.empty()) {
        HwLight l;
        l.id = kBacklightId;
        l.ordinal = 0;
        l.type = LightType::BACKLIGHT;
        lights->push_back(l);
    }
    return ndk::ScopedAStatus::ok();
}

}  // namespace aidl::android::hardware::light
