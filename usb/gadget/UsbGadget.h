/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * USB gadget HAL for the ef60 (mainline chipidea UDC, plain configfs gadget "g1" created by
 * init.ef60.usb.rc): ADB, MTP and PTP as FunctionFS functions.
 */

#pragma once

#include <aidl/android/hardware/usb/gadget/BnUsbGadget.h>
#include <aidl/android/hardware/usb/gadget/GadgetFunction.h>
#include <aidl/android/hardware/usb/gadget/IUsbGadgetCallback.h>

#include <mutex>
#include <string>

namespace aidl::android::hardware::usb::gadget {

class UsbGadget : public BnUsbGadget {
  public:
    UsbGadget();

    ::ndk::ScopedAStatus setCurrentUsbFunctions(
            int64_t functions, const std::shared_ptr<IUsbGadgetCallback>& callback,
            int64_t timeoutMs, int64_t transactionId) override;
    ::ndk::ScopedAStatus getCurrentUsbFunctions(
            const std::shared_ptr<IUsbGadgetCallback>& callback, int64_t transactionId) override;
    ::ndk::ScopedAStatus reset(const std::shared_ptr<IUsbGadgetCallback>& callback,
                               int64_t transactionId) override;
    ::ndk::ScopedAStatus getUsbSpeed(const std::shared_ptr<IUsbGadgetCallback>& callback,
                                     int64_t transactionId) override;

  private:
    // What the gadget is bound with right now, read from configfs (init binds "adb" before
    // the framework is up).
    int64_t readBoundFunctions();
    bool unbind();
    bool bind(int64_t functions, int64_t timeoutMs);
    // Binds mWanted again when the kernel has unbound the gadget (FunctionFS closed).
    void monitor();
    void rebindIfUnbound();
    // After an unbind of a gadget that carried adb: waits until adbd has opened its FunctionFS
    // again (it closes and reopens it on every unbind).
    void waitForAdbdReopen(uint32_t serialBefore, int64_t timeoutMs);
    uint32_t adbReadySerial();

    std::mutex mLock;
    std::string mUdc;
    int64_t mCurrentFunctions = 0;
    int64_t mWanted = 0;  // what should be bound whenever the FunctionFS side is ready
    bool mApplied = false;
};

}  // namespace aidl::android::hardware::usb::gadget
