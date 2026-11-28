// Vibrator HAL for ef60: force-feedback rumble on the PM8941 vibrator input device (mainline kernel).
#define LOG_TAG "vibrator-ef60"

#include "Vibrator.h"

#include <android-base/logging.h>
#include <dirent.h>
#include <fcntl.h>
#include <linux/input.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <string>

namespace aidl::android::hardware::vibrator {

// The motor is on the PM8941 vibrator output (mainline pm8xxx-vibrator, qcom,pm8916-vib). The
// vendor tree also describes an ISA1200, but that chip does not answer on this phone (11-28).
static const char kInputName[] = "pm8xxx_vib_ffmemless";
static const int32_t kMaxMs = 15000;  // stock qcom,vib-timeout-ms

static ndk::ScopedAStatus unsupported() {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

Vibrator::Vibrator() {
    std::lock_guard<std::mutex> l(mLock);
    openDevice();
}

Vibrator::~Vibrator() {
    if (mFd >= 0) close(mFd);
}

bool Vibrator::openDevice() {
    if (mFd >= 0) return true;
    DIR* dir = opendir("/dev/input");
    if (!dir) return false;
    struct dirent* de;
    while ((de = readdir(dir)) != nullptr) {
        if (strncmp(de->d_name, "event", 5) != 0) continue;
        std::string path = std::string("/dev/input/") + de->d_name;
        int fd = open(path.c_str(), O_RDWR | O_CLOEXEC);
        if (fd < 0) continue;
        char name[80] = {0};
        if (ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name) >= 0 && !strcmp(name, kInputName)) {
            mFd = fd;
            LOG(INFO) << "using " << path;
            break;
        }
        close(fd);
    }
    closedir(dir);
    if (mFd < 0) LOG(ERROR) << "input device " << kInputName << " not found";
    return mFd >= 0;
}

void Vibrator::stop() {
    if (mFd < 0 || mEffectId < 0) return;
    struct input_event ev = {};
    ev.type = EV_FF;
    ev.code = mEffectId;
    ev.value = 0;
    if (write(mFd, &ev, sizeof(ev)) != sizeof(ev)) PLOG(ERROR) << "stop";
}

bool Vibrator::play(int32_t ms) {
    if (!openDevice()) return false;
    if (ms > kMaxMs) ms = kMaxMs;
    struct ff_effect ff = {};
    ff.type = FF_RUMBLE;
    ff.id = mEffectId;
    ff.u.rumble.strong_magnitude = 0xffff;
    ff.replay.length = ms;
    if (ioctl(mFd, EVIOCSFF, &ff) < 0) {
        PLOG(ERROR) << "EVIOCSFF";
        return false;
    }
    mEffectId = ff.id;
    struct input_event ev = {};
    ev.type = EV_FF;
    ev.code = mEffectId;
    ev.value = 1;
    if (write(mFd, &ev, sizeof(ev)) != sizeof(ev)) {
        PLOG(ERROR) << "play";
        return false;
    }
    return true;
}

ndk::ScopedAStatus Vibrator::getCapabilities(int32_t* _aidl_return) {
    *_aidl_return = 0;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::off() {
    std::lock_guard<std::mutex> l(mLock);
    stop();
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::on(int32_t timeoutMs,
                                const std::shared_ptr<IVibratorCallback>& callback) {
    if (callback) return unsupported();
    if (timeoutMs <= 0) return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    std::lock_guard<std::mutex> l(mLock);
    if (!play(timeoutMs)) return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::perform(Effect effect, EffectStrength strength,
                                     const std::shared_ptr<IVibratorCallback>& callback,
                                     int32_t* _aidl_return) {
    if (callback) return unsupported();
    int32_t ms;
    switch (effect) {
        case Effect::TICK:
        case Effect::TEXTURE_TICK:
            ms = 10;
            break;
        case Effect::CLICK:
            ms = 20;
            break;
        case Effect::HEAVY_CLICK:
            ms = 30;
            break;
        default:
            return unsupported();
    }
    if (strength == EffectStrength::LIGHT) ms = ms * 2 / 3;
    if (strength == EffectStrength::STRONG) ms = ms * 3 / 2;
    std::lock_guard<std::mutex> l(mLock);
    if (!play(ms)) return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    *_aidl_return = ms;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getSupportedEffects(std::vector<Effect>* _aidl_return) {
    *_aidl_return = {Effect::TICK, Effect::TEXTURE_TICK, Effect::CLICK, Effect::HEAVY_CLICK};
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::performVendorEffect(const VendorEffect&,
                                                 const std::shared_ptr<IVibratorCallback>&) {
    return unsupported();
}
ndk::ScopedAStatus Vibrator::setAmplitude(float) { return unsupported(); }
ndk::ScopedAStatus Vibrator::setExternalControl(bool) { return unsupported(); }
ndk::ScopedAStatus Vibrator::getCompositionDelayMax(int32_t*) { return unsupported(); }
ndk::ScopedAStatus Vibrator::getCompositionSizeMax(int32_t*) { return unsupported(); }
ndk::ScopedAStatus Vibrator::getSupportedPrimitives(std::vector<CompositePrimitive>*) {
    return unsupported();
}
ndk::ScopedAStatus Vibrator::getPrimitiveDuration(CompositePrimitive, int32_t*) {
    return unsupported();
}
ndk::ScopedAStatus Vibrator::compose(const std::vector<CompositeEffect>&,
                                     const std::shared_ptr<IVibratorCallback>&) {
    return unsupported();
}
ndk::ScopedAStatus Vibrator::getSupportedAlwaysOnEffects(std::vector<Effect>*) {
    return unsupported();
}
ndk::ScopedAStatus Vibrator::alwaysOnEnable(int32_t, Effect, EffectStrength) {
    return unsupported();
}
ndk::ScopedAStatus Vibrator::alwaysOnDisable(int32_t) { return unsupported(); }
ndk::ScopedAStatus Vibrator::getResonantFrequency(float*) { return unsupported(); }
ndk::ScopedAStatus Vibrator::getQFactor(float*) { return unsupported(); }
ndk::ScopedAStatus Vibrator::getFrequencyResolution(float*) { return unsupported(); }
ndk::ScopedAStatus Vibrator::getFrequencyMinimum(float*) { return unsupported(); }
ndk::ScopedAStatus Vibrator::getBandwidthAmplitudeMap(std::vector<float>*) {
    return unsupported();
}
ndk::ScopedAStatus Vibrator::getPwlePrimitiveDurationMax(int32_t*) { return unsupported(); }
ndk::ScopedAStatus Vibrator::getPwleCompositionSizeMax(int32_t*) { return unsupported(); }
ndk::ScopedAStatus Vibrator::getSupportedBraking(std::vector<Braking>*) { return unsupported(); }
ndk::ScopedAStatus Vibrator::composePwle(const std::vector<PrimitivePwle>&,
                                         const std::shared_ptr<IVibratorCallback>&) {
    return unsupported();
}
ndk::ScopedAStatus Vibrator::getFrequencyToOutputAccelerationMap(
        std::vector<FrequencyAccelerationMapEntry>*) {
    return unsupported();
}
ndk::ScopedAStatus Vibrator::getPwleV2PrimitiveDurationMaxMillis(int32_t*) {
    return unsupported();
}
ndk::ScopedAStatus Vibrator::getPwleV2PrimitiveDurationMinMillis(int32_t*) {
    return unsupported();
}
ndk::ScopedAStatus Vibrator::getPwleV2CompositionSizeMax(int32_t*) { return unsupported(); }
ndk::ScopedAStatus Vibrator::composePwleV2(const CompositePwleV2&,
                                           const std::shared_ptr<IVibratorCallback>&) {
    return unsupported();
}

}  // namespace aidl::android::hardware::vibrator
