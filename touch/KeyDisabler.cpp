/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "KeyDisabler.ef60"

#include "KeyDisabler.h"

#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/strings.h>

namespace aidl {
namespace vendor {
namespace lineage {
namespace touch {

namespace {

/* Home: gpio-keys, KEY_HOME (102) is the only key marked linux,can-disable. The file takes the
 * list of the keys that are off; a write also turns every key not in the list back on. */
constexpr char kGpioKeysDisabled[] = "/sys/devices/platform/gpio-keys/disabled_keys";
constexpr char kHomeKeyCode[] = "102";
/* Back and app switch: the maXTouch key array (T15), 1 = reported, 0 = dropped. */
constexpr char kTouchKeysEnabled[] =
        "/sys/devices/platform/soc/f9924000.i2c/i2c-1/1-004a/keys_enabled";

}  // namespace

ndk::ScopedAStatus KeyDisabler::getEnabled(bool* _aidl_return) {
    std::string touch, home;

    if (!android::base::ReadFileToString(kTouchKeysEnabled, &touch) ||
        !android::base::ReadFileToString(kGpioKeysDisabled, &home)) {
        PLOG(ERROR) << "cannot read the key switches";
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    *_aidl_return = android::base::Trim(touch) == "0" &&
                    android::base::Trim(home) == kHomeKeyCode;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus KeyDisabler::setEnabled(bool enabled) {
    /* An empty list turns Home back on; the kernel wants at least a newline. */
    const bool home = android::base::WriteStringToFile(enabled ? kHomeKeyCode : "\n",
                                                        kGpioKeysDisabled);
    if (!home) PLOG(ERROR) << "cannot write " << kGpioKeysDisabled;
    const bool touch = android::base::WriteStringToFile(enabled ? "0" : "1", kTouchKeysEnabled);
    if (!touch) PLOG(ERROR) << "cannot write " << kTouchKeysEnabled;

    LOG(INFO) << "hardware keys " << (enabled ? "off" : "on") << (home && touch ? "" : " (failed)");
    if (!home || !touch) return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    return ndk::ScopedAStatus::ok();
}

}  // namespace touch
}  // namespace lineage
}  // namespace vendor
}  // namespace aidl
