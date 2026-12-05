/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "usb-gadget-ef60"

#include "UsbGadget.h"

#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/properties.h>
#include <android-base/strings.h>
#include <wakelock/wakelock.h>

#include <errno.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/system_properties.h>
#include <unistd.h>

#include <chrono>
#include <optional>
#include <thread>

namespace aidl::android::hardware::usb::gadget {

using ::android::base::GetBoolProperty;
using ::android::base::GetProperty;
using ::android::base::WaitForPropertyCreation;
using ::android::base::ReadFileToString;
using ::android::base::Trim;
using ::android::base::WriteStringToFile;
using ::ndk::ScopedAStatus;

namespace {

constexpr char kGadget[] = "/config/usb_gadget/g1/";
constexpr char kConfig[] = "/config/usb_gadget/g1/configs/b.1/";
constexpr int kMaxLinks = 4;

// Functions this gadget can provide. Everything else is refused.
constexpr int64_t kSupported = GadgetFunction::ADB | GadgetFunction::MTP | GadgetFunction::PTP;

bool exists(const std::string& path) {
    struct stat st;
    return lstat(path.c_str(), &st) == 0;
}

std::string functionLink(int index) {
    return std::string(kConfig) + "f" + std::to_string(index);
}

// adbd's sys.usb.ffs.ready as copied by init (init.ef60.usb.rc): vendor processes may not read
// the platform property (ffs_control_prop, neverallow in system/sepolicy property.te). init
// copies every set, also an unchanged "1", so the copy's serial changes whenever adbd's does.
constexpr char kAdbReady[] = "vendor.usb.ffs.ready";

// A FunctionFS instance can be bound once its user space side has written the descriptors.
//  - adb: adbd reports that in sys.usb.ffs.ready (its FunctionFS root is mounted 0500 for
//    shell only, so the endpoint files cannot be looked at from here - doing that anyway made
//    the first version of this HAL see "not ready" forever and re-enumerate in a loop);
//  - mtp/ptp (mounted rmode=0770, group mtp): the endpoint files exist next to ep0.
bool ffsReady(const char* name) {
    if (!strcmp(name, "adb")) return GetProperty(kAdbReady, "0") == "1";
    return exists(std::string("/dev/usb-ffs/") + name + "/ep1");
}

bool waitFor(const char* name, int64_t timeoutMs) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (!ffsReady(name)) {
        if (std::chrono::steady_clock::now() >= end) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return true;
}

const char* productId(int64_t functions) {
    const bool adb = functions & GadgetFunction::ADB;
    if (functions & GadgetFunction::MTP) return adb ? "0x4ee2" : "0x4ee1";
    if (functions & GadgetFunction::PTP) return adb ? "0x4ee6" : "0x4ee5";
    return "0x4ee7";  // adb
}

// Held from the unbind until the new gadget is bound. With the gadget unbound the kernel keeps
// the phone awake for 5 s only (udc core: "not attached"); a switch waits for adbd to reopen its
// FunctionFS (up to 1.5 s) and for the framework's mtp/ptp files (up to the caller's timeout),
// which can take longer. Without the lock the phone could suspend half way: with the RPM sleep
// (mem_sleep deep, deep_l2=2) only the MPM's interrupts wake it, and every short wake-up
// (an alarm) suspends again before the bind is done - the phone stays off the host (the
// adb -> mtp+adb switch of 2026-12-03 07:16:23: arrival and removal in the same second, then
// nothing). After the bind the kernel takes over (pull-up: 3 s; addressed/configured: held).
// (WakeLock can be neither copied nor moved: return the prvalue so the copy is elided.)
std::optional<::android::wakelock::WakeLock> transitionLock() {
    return ::android::wakelock::WakeLock::tryGet("usb-gadget-ef60");
}

std::string describe(int64_t functions) {
    std::string s;
    if (functions & GadgetFunction::MTP) s += "mtp_";
    if (functions & GadgetFunction::PTP) s += "ptp_";
    if (functions & GadgetFunction::ADB) s += "adb_";
    if (s.empty()) return "none";
    s.pop_back();
    return s;
}

}  // namespace

UsbGadget::UsbGadget() {
    mUdc = GetProperty("vendor.usb.controller", GetProperty("sys.usb.controller", "ci_hdrc.0"));
    mCurrentFunctions = readBoundFunctions();
    mApplied = mCurrentFunctions != 0;
    // Debuggable builds: adb before the framework is up (and when it never comes up).
    mWanted = mCurrentFunctions;
    if (!mWanted && GetBoolProperty("ro.debuggable", false)) mWanted = GadgetFunction::ADB;
    LOG(INFO) << "udc " << mUdc << ", bound at start: " << describe(mCurrentFunctions)
              << ", wanted: " << describe(mWanted);
    std::thread([this] { monitor(); }).detach();
}

// This HAL is the only owner of the gadget (sys.usb.configfs=2: the init.usb.configfs.rc
// actions do not run). Until 2026-12-03 init owned it too (configfs=1): every time adbd
// reported its FunctionFS ready, init linked ffs.adb and wrote the UDC name, also in the
// middle of a function switch made here - 1354 failed init commands in the logs, and a
// switch could end with nothing bound (phone gone from the host at the adb -> mtp+adb
// switch of 2026-12-03 07:16:23, no gadget until a restart).
//
// What init did have right: the kernel unbinds the whole gadget when a FunctionFS instance
// is closed (adbd restarted or stopped), and somebody has to bind it again once the
// descriptors are back. That is done here, driven by the property adbd sets - an event,
// not a timer (the same job as MonitorFfs in the AOSP reference HAL).
void UsbGadget::monitor() {
    WaitForPropertyCreation(kAdbReady);
    const prop_info* pi = __system_property_find(kAdbReady);
    if (!pi) {
        LOG(ERROR) << kAdbReady << " not found, no rebind after an adbd restart";
        return;
    }
    uint32_t serial = 0;
    for (;;) {
        {
            std::lock_guard<std::mutex> lock(mLock);
            rebindIfUnbound();
        }
        __system_property_wait(pi, serial, &serial, nullptr);
    }
}

void UsbGadget::rebindIfUnbound() {
    if (!mWanted || readBoundFunctions() != 0) return;
    if ((mWanted & GadgetFunction::ADB) && !ffsReady("adb")) return;
    LOG(INFO) << "gadget not bound, wanted " << describe(mWanted) << ": binding";
    const auto wl = transitionLock();
    unbind();
    if (bind(mWanted, 3000)) {
        mCurrentFunctions = mWanted;
        mApplied = true;
        return;
    }
    unbind();
    if ((mWanted & GadgetFunction::ADB) && mWanted != GadgetFunction::ADB &&
        bind(GadgetFunction::ADB, 3000)) {
        LOG(WARNING) << "bound adb only";
        mCurrentFunctions = GadgetFunction::ADB;
    }
}

// adbd answers FUNCTIONFS_UNBIND by closing its FunctionFS files and opening them again
// (packages/modules/adb/daemon/usb.cpp: the monitor thread ends, the connection object is
// destroyed and a new one opens ep0 and writes the descriptors, then sets sys.usb.ffs.ready
// again). A gadget bound before that close is unbound by the kernel when the close comes:
// on 2026-12-03 every function switch enumerated twice (bound here at once, dropped by the
// kernel 0.2 s later, bound again by monitor()). So after an unbind the bind waits for adbd's
// next "ready" - the property's serial changes even though the value stays "1".
uint32_t UsbGadget::adbReadySerial() {
    const prop_info* pi = __system_property_find(kAdbReady);
    return pi ? __system_property_serial(pi) : 0;
}

void UsbGadget::waitForAdbdReopen(uint32_t serialBefore, int64_t timeoutMs) {
    const prop_info* pi = __system_property_find(kAdbReady);
    if (!pi) return;
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    uint32_t serial = serialBefore;
    for (;;) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                end - std::chrono::steady_clock::now()).count();
        if (left <= 0) {
            LOG(WARNING) << "adbd did not reopen its FunctionFS within " << timeoutMs << " ms";
            return;
        }
        struct timespec ts = {static_cast<time_t>(left / 1000),
                              static_cast<long>((left % 1000) * 1000000L)};
        uint32_t now = serial;
        if (!__system_property_wait(pi, serial, &now, &ts)) continue;  // timed out: loop ends above
        serial = now;
        if (ffsReady("adb")) return;  // "1" written again (a "0" in between is init, adbd stopped)
    }
}

int64_t UsbGadget::readBoundFunctions() {
    std::string udc;
    if (!ReadFileToString(std::string(kGadget) + "UDC", &udc) || Trim(udc).empty()) return 0;
    int64_t functions = 0;
    for (int i = 1; i <= kMaxLinks; i++) {
        char target[256];
        ssize_t n = readlink(functionLink(i).c_str(), target, sizeof(target) - 1);
        if (n <= 0) continue;
        target[n] = 0;
        const std::string t(target);
        if (t.find("ffs.adb") != std::string::npos) functions |= GadgetFunction::ADB;
        if (t.find("ffs.mtp") != std::string::npos) functions |= GadgetFunction::MTP;
        if (t.find("ffs.ptp") != std::string::npos) functions |= GadgetFunction::PTP;
    }
    return functions;
}

bool UsbGadget::unbind() {
    // An empty write unbinds the gadget from the UDC ("none" is what init writes; both are
    // accepted). Unbinding an unbound gadget fails with ENODEV, which is fine.
    WriteStringToFile("\n", std::string(kGadget) + "UDC");
    for (int i = 1; i <= kMaxLinks; i++) {
        const std::string link = functionLink(i);
        if (exists(link) && unlink(link.c_str()) != 0) {
            PLOG(ERROR) << "unlink " << link;
            return false;
        }
    }
    return true;
}

bool UsbGadget::bind(int64_t functions, int64_t timeoutMs) {
    if (timeoutMs <= 0) timeoutMs = 2000;

    if (functions & GadgetFunction::ADB) {
        // adbd owns /dev/usb-ffs/adb. It is started by init (debuggable builds, at boot) or
        // by the framework's adb service; a vendor process may not start it.
        if (!waitFor("adb", timeoutMs)) {
            LOG(ERROR) << "adb: FunctionFS not ready";
            return false;
        }
    }
    // The framework's USB device manager opens the mtp/ptp FunctionFS control files itself.
    if ((functions & GadgetFunction::MTP) && !waitFor("mtp", timeoutMs)) {
        LOG(ERROR) << "mtp: FunctionFS not ready";
        return false;
    }
    if ((functions & GadgetFunction::PTP) && !waitFor("ptp", timeoutMs)) {
        LOG(ERROR) << "ptp: FunctionFS not ready";
        return false;
    }

    WriteStringToFile(productId(functions), std::string(kGadget) + "idProduct");
    WriteStringToFile(describe(functions), std::string(kConfig) + "strings/0x409/configuration");

    int index = 1;
    auto link = [&](const char* function) {
        const std::string target = std::string(kGadget) + "functions/" + function;
        if (symlink(target.c_str(), functionLink(index).c_str()) != 0) {
            PLOG(ERROR) << "symlink " << target;
            return false;
        }
        index++;
        return true;
    };
    if ((functions & GadgetFunction::MTP) && !link("ffs.mtp")) return false;
    if ((functions & GadgetFunction::PTP) && !link("ffs.ptp")) return false;
    if ((functions & GadgetFunction::ADB) && !link("ffs.adb")) return false;

    // After an unbind adbd closes its FunctionFS files and opens them again; until it has
    // written the descriptors again the bind is refused (and sys.usb.ffs.ready may still show
    // the old "1" for a moment). Retry for the rest of the time allowed.
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    const std::string udcFile = std::string(kGadget) + "UDC";
    for (;;) {
        if (WriteStringToFile(mUdc, udcFile)) return true;
        const int err = errno;
        if (std::chrono::steady_clock::now() >= end) {
            LOG(ERROR) << "bind to " << mUdc << ": " << strerror(err);
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
}

ScopedAStatus UsbGadget::setCurrentUsbFunctions(int64_t functions,
                                                const std::shared_ptr<IUsbGadgetCallback>& callback,
                                                int64_t timeoutMs, int64_t transactionId) {
    std::lock_guard<std::mutex> lock(mLock);
    Status status = Status::SUCCESS;

    LOG(INFO) << "setCurrentUsbFunctions 0x" << std::hex << functions << std::dec << " ("
              << describe(functions & kSupported) << "), bound: "
              << describe(readBoundFunctions());

    if (functions & ~kSupported) {
        // Not provided by this gadget (rndis, midi, accessory, ncm, uvc...): leave the current
        // configuration - and with it a working adb connection - untouched.
        LOG(WARNING) << "unsupported functions requested, configuration unchanged";
        status = Status::CONFIGURATION_NOT_SUPPORTED;
    } else if (functions == readBoundFunctions() && functions != 0) {
        // Already bound like that (e.g. "adb" set up by init before the framework started):
        // do not drop the connection for nothing.
        mCurrentFunctions = functions;
        mWanted = functions;
        mApplied = true;
    } else {
        const auto wl = transitionLock();
        mCurrentFunctions = functions;
        mWanted = functions;
        mApplied = false;
        // adb was bound and stays in the configuration: adbd will reopen its FunctionFS
        const bool adbCycle = (readBoundFunctions() & GadgetFunction::ADB) &&
                              (functions & GadgetFunction::ADB);
        const uint32_t serial = adbReadySerial();
        const bool unbound = unbind();
        if (unbound && adbCycle) waitForAdbdReopen(serial, 1500);
        if (!unbound) {
            status = Status::ERROR;
        } else if (functions == 0) {
            mApplied = true;
        } else if (bind(functions, timeoutMs)) {
            mApplied = true;
        } else {
            status = Status::ERROR;
            // Do not leave the phone without any gadget: fall back to adb alone when it was
            // part of the request and its FunctionFS is up.
            unbind();
            if ((functions & GadgetFunction::ADB) && bind(GadgetFunction::ADB, 1000)) {
                LOG(WARNING) << "fell back to adb only";
                mCurrentFunctions = GadgetFunction::ADB;
            }
            // Nothing bound (adbd still writing its descriptors again after the unbind):
            // monitor() binds what is wanted as soon as adbd reports ready.
        }
    }

    if (callback) {
        ScopedAStatus ret = callback->setCurrentUsbFunctionsCb(functions, status, transactionId);
        if (!ret.isOk()) LOG(ERROR) << "setCurrentUsbFunctionsCb: " << ret.getDescription();
    }
    return ScopedAStatus::ok();
}

ScopedAStatus UsbGadget::getCurrentUsbFunctions(const std::shared_ptr<IUsbGadgetCallback>& callback,
                                                int64_t transactionId) {
    if (!callback) return ScopedAStatus::fromExceptionCode(EX_NULL_POINTER);
    std::lock_guard<std::mutex> lock(mLock);
    ScopedAStatus ret = callback->getCurrentUsbFunctionsCb(
            mCurrentFunctions,
            mApplied ? Status::FUNCTIONS_APPLIED : Status::FUNCTIONS_NOT_APPLIED, transactionId);
    if (!ret.isOk()) LOG(ERROR) << "getCurrentUsbFunctionsCb: " << ret.getDescription();
    return ScopedAStatus::ok();
}

ScopedAStatus UsbGadget::reset(const std::shared_ptr<IUsbGadgetCallback>& callback,
                               int64_t transactionId) {
    std::lock_guard<std::mutex> lock(mLock);
    // Re-enumerate: unbind and bind the same configuration again.
    Status status = Status::SUCCESS;
    const int64_t functions = readBoundFunctions();
    std::string udcFile = std::string(kGadget) + "UDC";
    if (functions != 0) {
        const auto wl = transitionLock();
        const uint32_t serial = adbReadySerial();
        WriteStringToFile("\n", udcFile);
        if (functions & GadgetFunction::ADB) {
            waitForAdbdReopen(serial, 1500);
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        if (!WriteStringToFile(mUdc, udcFile)) {
            PLOG(ERROR) << "reset: bind to " << mUdc;
            status = Status::ERROR;
        }
    }
    if (callback) callback->resetCb(status, transactionId);
    return ScopedAStatus::ok();
}

ScopedAStatus UsbGadget::getUsbSpeed(const std::shared_ptr<IUsbGadgetCallback>& callback,
                                     int64_t transactionId) {
    UsbSpeed speed = UsbSpeed::UNKNOWN;
    std::string s;
    if (ReadFileToString("/sys/class/udc/" + mUdc + "/current_speed", &s)) {
        s = Trim(s);
        if (s == "low-speed") speed = UsbSpeed::LOWSPEED;
        else if (s == "full-speed") speed = UsbSpeed::FULLSPEED;
        else if (s == "high-speed") speed = UsbSpeed::HIGHSPEED;
        else if (s == "super-speed") speed = UsbSpeed::SUPERSPEED;
    }
    if (callback) callback->getUsbSpeedCb(speed, transactionId);
    return ScopedAStatus::ok();
}

}  // namespace aidl::android::hardware::usb::gadget
