#
# Copyright (C) 2026 The LineageOS Project
# SPDX-License-Identifier: Apache-2.0
#

# 32-bit only device
$(call inherit-product, $(SRC_TARGET_DIR)/product/core_minimal.mk)
$(call inherit-product, $(SRC_TARGET_DIR)/product/full_base_telephony.mk)

$(call inherit-product, device/pantech/ef60/device.mk)
$(call inherit-product, vendor/lineage/config/common_full_phone.mk)

# Bring-up: vendor/lineage/config/common.mk makes userdebug non-debuggable, which forces
# SELinux enforcing (ALLOW_PERMISSIVE_SELINUX=0) and disables adb root. Set here (top-level
# product) so it wins over the inherited value. Revert once the mainline sepolicy is complete.
# Must be empty: soong_extra_config's add_json_bool treats any non-empty value (even "false") as true.
PRODUCT_NOT_DEBUGGABLE_IN_USERDEBUG :=

PRODUCT_DEVICE := ef60
PRODUCT_NAME := lineage_ef60
PRODUCT_BRAND := VEGA
PRODUCT_MODEL := IM-A900
PRODUCT_MANUFACTURER := PANTECH

PRODUCT_GMS_CLIENTID_BASE := android-pantech

PRODUCT_BUILD_PROP_OVERRIDES += \
    DeviceName=ef60 \
    DeviceProduct=ef60
