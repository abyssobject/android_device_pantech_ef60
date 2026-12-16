#
# Copyright (C) 2026 The LineageOS Project
# SPDX-License-Identifier: Apache-2.0
#

# 32-bit only device
$(call inherit-product, $(SRC_TARGET_DIR)/product/core_minimal.mk)
$(call inherit-product, $(SRC_TARGET_DIR)/product/full_base_telephony.mk)

# No sound card on the mainline kernel yet (WCD9320 + q6): AudioFX crash-loops on a
# NullPointerException at every boot (11-28). Leave it out until audio works.
TARGET_EXCLUDES_AUDIOFX := true

# RisingOS Revived (vendor/rising/config, read while common_full_phone.mk is inherited below)
# Design capacity of the specification sheet (the same value as battery.capacity in power_profile.xml)
RISING_BATTERY_CAPACITY := 3150
RISING_MAINTAINER := abyssobject
PRODUCT_BUILD_PROP_OVERRIDES += \
    RisingChipset="Snapdragon 800 (MSM8974)" \
    RisingMaintainer="abyssobject"
# VANILLA build (no Google apps built in; see README, RisingOS Revived)
WITH_GMS := false

# ROM feature flags read by vendor/lineage (Lunaris and RisingOS Revived share them)
# Face unlock: its native libraries exist for arm64 only, ef60 is a 32-bit device
TARGET_FACE_UNLOCK_SUPPORTED := false
# Window blur: several full-screen passes per frame, too expensive for the Adreno 330
TARGET_ENABLE_BLUR := false
# 720p boot animation: less decoding and fill during the boot
TARGET_BOOT_ANIMATION_RES := 720
# Panel modes (README.md, Display refresh rate)
TARGET_SUPPORTED_REFRESH_RATES := 60,75

$(call inherit-product, device/pantech/ef60/device.mk)
$(call inherit-product, vendor/lineage/config/common_full_phone.mk)

# userdebug builds are not debuggable (LineageOS default, vendor/lineage/config/common.mk).
# Development builds (device/pantech/ef60-dev, not part of the public sources) override product
# variables that only the top-level product can set; without that directory nothing is included.
-include device/pantech/ef60-dev/ef60-dev-product.mk

# Release keys: Bluetooth.apk is signed with the key in this directory, and SELinux gives it the
# bluetooth domain by its certificate (plat_mac_permissions.xml). build/make takes that certificate
# from the AOSP test keys unless it is told otherwise; the app then cannot start at all.
ifneq ($(wildcard vendor/lineage-priv/keys/bluetooth.x509.pem),)
PRODUCT_MAINLINE_BLUETOOTH_SEPOLICY_DEV_CERTIFICATES := vendor/lineage-priv/keys
endif

PRODUCT_DEVICE := ef60
PRODUCT_NAME := lineage_ef60
PRODUCT_BRAND := VEGA
PRODUCT_MODEL := IM-A900
PRODUCT_MANUFACTURER := PANTECH

PRODUCT_GMS_CLIENTID_BASE := android-pantech

PRODUCT_BUILD_PROP_OVERRIDES += \
    DeviceName=ef60 \
    DeviceProduct=ef60
