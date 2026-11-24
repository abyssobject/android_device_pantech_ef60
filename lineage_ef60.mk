#
# Copyright (C) 2026 The LineageOS Project
# SPDX-License-Identifier: Apache-2.0
#

# 32-bit only device
$(call inherit-product, $(SRC_TARGET_DIR)/product/core_minimal.mk)
$(call inherit-product, $(SRC_TARGET_DIR)/product/full_base_telephony.mk)

$(call inherit-product, device/pantech/ef60/device.mk)
$(call inherit-product, vendor/lineage/config/common_full_phone.mk)

PRODUCT_DEVICE := ef60
PRODUCT_NAME := lineage_ef60
PRODUCT_BRAND := VEGA
PRODUCT_MODEL := IM-A900
PRODUCT_MANUFACTURER := PANTECH

PRODUCT_GMS_CLIENTID_BASE := android-pantech

PRODUCT_BUILD_PROP_OVERRIDES += \
    TARGET_DEVICE=ef60 \
    PRODUCT_NAME=ef60 \
    DeviceName=ef60
