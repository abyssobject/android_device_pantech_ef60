#
# Copyright (C) 2026 The LineageOS Project
# SPDX-License-Identifier: Apache-2.0
#
# Pantech VEGA Secret UP (ef60) — mainline Linux 7.x userspace
# Structure follows sky-vega-dev-team/android_device_pantech_ef71 (lineage-21.0-7.3)
#

LOCAL_PATH := device/pantech/ef60

$(call inherit-product, $(SRC_TARGET_DIR)/product/emulated_storage.mk)
# 2 GB RAM
$(call inherit-product, frameworks/native/build/phone-xhdpi-2048-dalvik-heap.mk)

PRODUCT_SHIPPING_API_LEVEL := 19
# Mainline kernel lacks ACK-only configs (ASHMEM, QUOTA2, UID_SYS_STATS, ...)
PRODUCT_OTA_ENFORCE_VINTF_KERNEL_REQUIREMENTS := false
PRODUCT_CHARACTERISTICS := nosdcard
PRODUCT_AAPT_CONFIG := normal
PRODUCT_AAPT_PREF_CONFIG := xxhdpi
TARGET_SCREEN_HEIGHT := 1920
TARGET_SCREEN_WIDTH := 1080

# Low-RAM friendly runtime defaults (2 GB) — not Go: keep the full SystemUI / M3 Expressive
# MSM8974 is ARMv7-only: let NetBpfLoad run on the pure arm32 Linux 7 kernel (see NetBpfLoad.cpp patch)
PRODUCT_VENDOR_PROPERTIES += \
    ro.ef60.bpf_allow_arm32=true

# bring-up: larger log buffers so early boot logs survive until adb collects them
PRODUCT_VENDOR_PROPERTIES += \
    ro.logd.size=4M

# No GPU yet (Adreno 330 needs an IOMMU that Linux 7 cannot drive on msm8974): Mesa kms_swrast
# (softpipe, CPU) on the msm primary node, which can import gralloc dma-bufs as EGLImages
# (pure swrast cannot: SurfaceFlinger aborts "Failed to create a valid texture").
# = LIBGL_ALWAYS_SOFTWARE; needs the external/mesa platform_android.c msm patch. Remove once freedreno works.
PRODUCT_VENDOR_PROPERTIES += \
    vendor.mesa.libgl.always.software=true

# With CPU rendering the boot animation keeps one core at ~100% (1080x1920 softpipe) for the
# whole boot and starves SurfaceFlinger/system_server. Skip it until the GPU works.
PRODUCT_VENDOR_PROPERTIES += \
    debug.sf.nobootanimation=1

PRODUCT_VENDOR_PROPERTIES += \
    ro.config.avoid_gfx_accel=false \
    ro.lmk.use_minfree_levels=false \
    ro.lmk.use_psi=true \
    ro.lmk.swap_free_low_percentage=10 \
    ro.lmk.thrashing_limit=30 \
    ro.lmk.thrashing_limit_decay=50 \
    ro.lmk.psi_partial_stall_ms=150 \
    ro.lmk.psi_complete_stall_ms=700 \
    ro.lmk.kill_heaviest_task=true \
    ro.lmk.swap_util_max=100

# Permissions
PRODUCT_COPY_FILES += \
    frameworks/native/data/etc/android.hardware.bluetooth.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.bluetooth.xml \
    frameworks/native/data/etc/android.hardware.bluetooth_le.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.bluetooth_le.xml \
    frameworks/native/data/etc/android.hardware.touchscreen.multitouch.jazzhand.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.touchscreen.multitouch.jazzhand.xml \
    frameworks/native/data/etc/android.hardware.usb.accessory.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.usb.accessory.xml \
    frameworks/native/data/etc/android.hardware.usb.host.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.usb.host.xml \
    frameworks/native/data/etc/android.hardware.wifi.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.wifi.xml \
    frameworks/native/data/etc/android.hardware.wifi.direct.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.wifi.direct.xml \
    frameworks/native/data/etc/android.software.midi.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.software.midi.xml \
    frameworks/native/data/etc/android.software.ipsec_tunnels.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.software.ipsec_tunnels.xml

# ---- Graphics: DRM/MSM + Mesa freedreno (a3xx) + minigbm + drm_hwcomposer ----
PRODUCT_PACKAGES += \
    android.hardware.composer.hwc3-service.drm \
    android.hardware.graphics.allocator@4.0-service.minigbm_msm \
    android.hardware.graphics.mapper@4.0-impl.minigbm_msm \
    gralloc.minigbm_msm \
    libEGL_mesa \
    libGLESv1_CM_mesa \
    libGLESv2_mesa \
    libgallium_dri

PRODUCT_VENDOR_PROPERTIES += \
    ro.hardware.egl=mesa \
    ro.hardware.gralloc=minigbm_msm \
    ro.hardware.hwcomposer=drm \
    vendor.minigbm.debug=nocompression \
    ro.opengles.version=196608 \
    ro.surface_flinger.max_frame_buffer_acquired_buffers=3 \
    ro.surface_flinger.running_without_sync_framework=false \
    debug.sf.disable_backpressure=0 \
    debug.renderengine.backend=skiaglthreaded \
    debug.hwui.renderer=skiagl

# CPU (softpipe) composition of a 1080x1920 frame kept SurfaceFlinger's RenderEngine at ~95% of a
# core and the system_server watchdog fired on blocked SurfaceControl transactions. Until the GPU
# works, let SurfaceFlinger and apps draw at half resolution; the MDP pipe scales it to the panel.
PRODUCT_VENDOR_PROPERTIES += \
    ro.surface_flinger.max_graphics_width=540 \
    ro.surface_flinger.max_graphics_height=960

# RenderEngine::primeCache() draws every shader variant once at boot; on softpipe that kept the
# RenderEngine thread at 100% for many minutes and SurfaceFlinger composed nothing (black panel,
# empty screencap). Skip the priming; shaders compile lazily on first use.
PRODUCT_VENDOR_PROPERTIES += \
    service.sf.prime_shader_cache=0

# OpenGL ES 3.0 (Adreno 330 / freedreno a3xx) — no Vulkan (turnip does not support a3xx)
PRODUCT_COPY_FILES += \
    frameworks/native/data/etc/android.hardware.opengles.aep.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.opengles.aep.xml

# ---- Bring-up diagnostics ----
PRODUCT_PACKAGES += ef60-secheck ef60-btaddr

# ---- Health / power / lights / vibrator ----
PRODUCT_PACKAGES += \
    android.hardware.health-service.example \
    android.hardware.health-service.example_recovery \
    android.hardware.power-service.example \
    android.hardware.vibrator-service.example

# ---- Security: software KeyMint / Gatekeeper (no TrustZone apps on mainline) ----
PRODUCT_PACKAGES += \
    android.hardware.security.keymint-service.nonsecure \
    android.hardware.gatekeeper@1.0-service.software

# ---- USB (configfs gadget, mainline ci_hdrc.0) ----
PRODUCT_PACKAGES += \
    android.hardware.usb-service.example \
    android.hardware.usb.gadget-service.example

# ---- Bluetooth (WCNSS BT via btqcomsmd → HCI socket) ----
PRODUCT_PACKAGES += \
    android.hardware.bluetooth-service.default

# ---- Wi-Fi (wcn36xx, nl80211; AOSP Wi-Fi HAL with the generic nl80211 legacy HAL) ----
PRODUCT_PACKAGES += \
    android.hardware.wifi-service \
    hostapd \
    libwpa_client \
    wpa_supplicant
PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/configs/wifi/wpa_supplicant.conf:$(TARGET_COPY_OUT_VENDOR)/etc/wifi/wpa_supplicant.conf \
    $(LOCAL_PATH)/configs/wifi/wpa_supplicant_overlay.conf:$(TARGET_COPY_OUT_VENDOR)/etc/wifi/wpa_supplicant_overlay.conf \
    $(LOCAL_PATH)/configs/wifi/p2p_supplicant_overlay.conf:$(TARGET_COPY_OUT_VENDOR)/etc/wifi/p2p_supplicant_overlay.conf
PRODUCT_VENDOR_PROPERTIES += \
    wifi.interface=wlan0

# ---- Modem support daemons (mainline remoteproc/QRTR) ----
PRODUCT_PACKAGES += \
    qrtr-cfg \
    qrtr-lookup \
    rmtfs \
    tqftpserv

# ---- Audio: AOSP default HAL (r_submix / USB / BT). Primary output needs a WCD9320 driver (TODO) ----
PRODUCT_PACKAGES += \
    android.hardware.audio.service \
    android.hardware.audio@7.1-impl \
    android.hardware.audio.effect@7.0-impl \
    audio.r_submix.default \
    audio.usb.default \
    audio.bluetooth.default \
    android.hardware.bluetooth.audio-impl
PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/configs/audio/audio_policy_configuration.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio_policy_configuration.xml \
    frameworks/av/services/audiopolicy/config/audio_policy_volumes.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio_policy_volumes.xml \
    frameworks/av/services/audiopolicy/config/default_volume_tables.xml:$(TARGET_COPY_OUT_VENDOR)/etc/default_volume_tables.xml \
    frameworks/av/services/audiopolicy/config/r_submix_audio_policy_configuration.xml:$(TARGET_COPY_OUT_VENDOR)/etc/r_submix_audio_policy_configuration.xml \
    frameworks/av/services/audiopolicy/config/usb_audio_policy_configuration.xml:$(TARGET_COPY_OUT_VENDOR)/etc/usb_audio_policy_configuration.xml \
    frameworks/av/services/audiopolicy/config/bluetooth_audio_policy_configuration_7_0.xml:$(TARGET_COPY_OUT_VENDOR)/etc/bluetooth_audio_policy_configuration_7_0.xml

# ---- Media: software Codec2 only (msm8974 Venus is not supported upstream) ----
PRODUCT_COPY_FILES += \
    frameworks/av/media/libstagefright/data/media_codecs_google_c2.xml:$(TARGET_COPY_OUT_VENDOR)/etc/media_codecs_google_c2.xml \
    frameworks/av/media/libstagefright/data/media_codecs_google_c2_audio.xml:$(TARGET_COPY_OUT_VENDOR)/etc/media_codecs_google_c2_audio.xml \
    frameworks/av/media/libstagefright/data/media_codecs_google_c2_video.xml:$(TARGET_COPY_OUT_VENDOR)/etc/media_codecs_google_c2_video.xml \
    $(LOCAL_PATH)/configs/media/media_codecs.xml:$(TARGET_COPY_OUT_VENDOR)/etc/media_codecs.xml \
    $(LOCAL_PATH)/configs/media/media_profiles_V1_0.xml:$(TARGET_COPY_OUT_VENDOR)/etc/media_profiles_V1_0.xml

# ---- Init / fstab / ueventd ----
PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/rootdir/bin/ef60-bootwatch.sh:$(TARGET_COPY_OUT_VENDOR)/bin/ef60-bootwatch.sh \
    $(LOCAL_PATH)/rootdir/bin/ef60-sediag:$(TARGET_COPY_OUT_VENDOR)/bin/ef60-sediag \
    $(LOCAL_PATH)/rootdir/bin/ef60-rproc.sh:$(TARGET_COPY_OUT_VENDOR)/bin/ef60-rproc.sh \
    $(LOCAL_PATH)/rootdir/etc/fstab.ef60:$(TARGET_COPY_OUT_VENDOR)/etc/fstab.ef60 \
    $(LOCAL_PATH)/rootdir/etc/fstab.ef60:$(TARGET_COPY_OUT_RAMDISK)/fstab.ef60 \
    $(LOCAL_PATH)/rootdir/etc/init.ef60.rc:$(TARGET_COPY_OUT_VENDOR)/etc/init/hw/init.ef60.rc \
    $(LOCAL_PATH)/rootdir/etc/init.ef60.usb.rc:$(TARGET_COPY_OUT_VENDOR)/etc/init/hw/init.ef60.usb.rc \
    $(LOCAL_PATH)/rootdir/etc/ueventd.ef60.rc:$(TARGET_COPY_OUT_VENDOR)/etc/ueventd.rc \
    system/core/libprocessgroup/profiles/cgroups.json:$(TARGET_COPY_OUT_VENDOR)/etc/cgroups.json \
    system/core/libprocessgroup/profiles/task_profiles.json:$(TARGET_COPY_OUT_VENDOR)/etc/task_profiles.json

# Keylayouts
PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/keylayout/gpio-keys.kl:$(TARGET_COPY_OUT_VENDOR)/usr/keylayout/gpio-keys.kl \
    $(LOCAL_PATH)/keylayout/pm8941_pwrkey.kl:$(TARGET_COPY_OUT_VENDOR)/usr/keylayout/pm8941_pwrkey.kl \
    $(LOCAL_PATH)/keylayout/Atmel_maXTouch_Touchscreen.idc:$(TARGET_COPY_OUT_VENDOR)/usr/idc/Atmel_maXTouch_Touchscreen.idc

# Overlays
DEVICE_PACKAGE_OVERLAYS += $(LOCAL_PATH)/overlay
PRODUCT_ENFORCE_RRO_TARGETS := *

# Soong namespaces
PRODUCT_SOONG_NAMESPACES += \
    $(LOCAL_PATH)

# Firmware (modem/wcnss/adsp/a330 microcode) from the stock firmware partitions / vendor_pantech
$(call inherit-product-if-exists, vendor/pantech/ef60-mainline/ef60-mainline-vendor.mk)

# /vendor/firmware/{adsp,wcnss,modem,mba}.* -> /firmware/image/* (stock modem partition)
include device/pantech/ef60/firmware/firmware.mk
