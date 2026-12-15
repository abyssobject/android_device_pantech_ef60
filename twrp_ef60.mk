#
# SPDX-License-Identifier: Apache-2.0
#
# OrangeFox Recovery (fox_16.0) for the Pantech VEGA Secret UP (ef60)
#
$(call inherit-product, $(SRC_TARGET_DIR)/product/base.mk)
$(call inherit-product, vendor/twrp/config/common.mk)

# Certificate (public) of the key the ef60 ROM releases (Lunaris AOSP 3.14, LineageOS 23.2) are
# signed with, for "Zip signature verification". The AOSP test key is there by default.
PRODUCT_EXTRA_RECOVERY_KEYS += \
    device/pantech/ef60/security/ef60-releasekey

PRODUCT_DEVICE := ef60
PRODUCT_NAME := twrp_ef60
PRODUCT_BRAND := VEGA
PRODUCT_MODEL := IM-A900
PRODUCT_MANUFACTURER := Pantech
