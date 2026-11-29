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

#include <errno.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <thread>

namespace aidl::android::hardware::usb::gadget {

using ::android::base::GetProperty;
using ::android::base::ReadFileToString;
using ::android::base::SetProperty;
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

// A FunctionFS instance can be bound once its user space side has written the descriptors.
//  - adb: adbd reports that in sys.usb.ffs.ready (its FunctionFS root is mounted 0500 for
//    shell only, so the endpoint files cannot be looked at from here - doing that anyway made
//    the first version of this HAL see "not ready" forever and re-enumerate in a loop);
//  - mtp/ptp (mounted rmode=0770, group mtp): the endpoint files exist next to ep0.
bool ffsReady(const char* name) {
    if (!strcmp(name, "adb")) return GetProperty("sys.usb.ffs.ready", "0") == "1";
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
    LOG(INFO) << "udc " << mUdc << ", bound at start: " << describe(mCurrentFunctions);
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
        // adbd owns /dev/usb-ffs/adb; make sure it runs (init starts it only for its own
        // sys.usb.config=adb setup).
        if (GetProperty("init.svc.adbd", "") != "running") SetProperty("ctl.start", "adbd");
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
        mApplied = true;
    } else {
        mCurrentFunctions = functions;
        mApplied = false;
        if (!unbind()) {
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
        WriteStringToFile("\n", udcFile);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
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
