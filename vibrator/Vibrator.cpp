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

#include <time.h>

#include <string>

namespace aidl::android::hardware::vibrator {

// The motor is on the PM8941 vibrator output (mainline pm8xxx-vibrator, qcom,pm8916-vib). The
// vendor tree also describes an ISA1200, but that chip does not answer on this phone (11-28).
static const char kInputName[] = "pm8xxx_vib_ffmemless";
static const int32_t kMaxMs = 15000;  // stock qcom,vib-timeout-ms

static int64_t nowMs() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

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

bool Vibrator::play(int32_t ms, float amplitude) {
    if (!openDevice()) return false;
    if (ms > kMaxMs) ms = kMaxMs;
    struct ff_effect ff = {};
    ff.type = FF_RUMBLE;
    ff.id = mEffectId;
    // pm8xxx-vibrator: speed = strong_magnitude >> 8 (0 = off), drive voltage = 1200 mV +
    // 2000 mV * speed / 255, written in 100 mV steps to a 5-bit field (PM8941: 1.2 .. 3.1 V,
    // 3.1 V = stock qcom,vib-vtg-level-mV). Speed 255 gives 3200 mV = step 32, which a kernel
    // without the clamp in pm8xxx_work_handler writes as 0: speed 254 is the 3.1 V step.
    int32_t mag = (int32_t)(amplitude * 0xfeff + 0.5f);
    if (mag < 0x0100) mag = 0x0100;
    if (mag > 0xfeff) mag = 0xfeff;
    ff.u.rumble.strong_magnitude = mag;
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
    *_aidl_return = IVibrator::CAP_AMPLITUDE_CONTROL;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::off() {
    std::lock_guard<std::mutex> l(mLock);
    mEndMs = 0;
    stop();
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::on(int32_t timeoutMs,
                                const std::shared_ptr<IVibratorCallback>& callback) {
    if (callback) return unsupported();
    if (timeoutMs <= 0) return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    std::lock_guard<std::mutex> l(mLock);
    mAmplitude = 1.0f;
    if (!play(timeoutMs, mAmplitude)) {
        mEndMs = 0;
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    mEndMs = nowMs() + (timeoutMs > kMaxMs ? kMaxMs : timeoutMs);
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
    mEndMs = 0;
    if (!play(ms, 1.0f)) return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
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
ndk::ScopedAStatus Vibrator::setAmplitude(float amplitude) {
    if (!(amplitude > 0.0f) || amplitude > 1.0f) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    std::lock_guard<std::mutex> l(mLock);
    mAmplitude = amplitude;
    // Uploading a playing ff-memless effect again restarts its length: give it the time that
    // is left of the on() call, not the whole duration.
    int64_t left = mEndMs - nowMs();
    if (left > 0 && !play((int32_t)left, mAmplitude)) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    return ndk::ScopedAStatus::ok();
}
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
