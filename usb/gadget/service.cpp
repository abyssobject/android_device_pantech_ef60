/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "usb-gadget-ef60"

#include "UsbGadget.h"

#include <android-base/logging.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>

using aidl::android::hardware::usb::gadget::UsbGadget;

int main() {
    ABinderProcess_setThreadPoolMaxThreadCount(0);
    std::shared_ptr<UsbGadget> gadget = ndk::SharedRefBase::make<UsbGadget>();
    const std::string instance = std::string(UsbGadget::descriptor) + "/default";
    binder_status_t status = AServiceManager_addService(gadget->asBinder().get(), instance.c_str());
    CHECK_EQ(status, STATUS_OK);
    ABinderProcess_joinThreadPool();
    return 1;
}
