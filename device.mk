#
# Copyright (C) 2026 The LineageOS Project
# SPDX-License-Identifier: Apache-2.0
#
# Pantech VEGA Secret UP (ef60) — mainline Linux 7.x userspace
# Structure follows sky-vega-dev-team/android_device_pantech_ef71 (lineage-21.0-7.3)
#

LOCAL_PATH := device/pantech/ef60

# MSM8974 platform
$(call inherit-product, device/pantech/msm8974-common/msm8974.mk)

# Low-RAM friendly runtime defaults (2 GB) — not Go: keep the full SystemUI / M3 Expressive
# 2 GB RAM
$(call inherit-product, frameworks/native/build/phone-xhdpi-2048-dalvik-heap.mk)
# That file raises ART's 64 MB limit of the JIT cache to 128 MB. A process maps the limit three times
# (data, code, writable code view) and the zygote's copy of it as well: 384 MB of the 3 GB a 32-bit
# process has, with less than 1 MB of it in use. system_server was left without room for a mapping
# of 64 MB. Keep ART's own limit.
PRODUCT_PRODUCT_PROPERTIES += dalvik.vm.jitmaxsize=64m

PRODUCT_CHARACTERISTICS := nosdcard
PRODUCT_AAPT_CONFIG := normal
PRODUCT_AAPT_PREF_CONFIG := xxhdpi
TARGET_SCREEN_HEIGHT := 1920
TARGET_SCREEN_WIDTH := 1080

# Low memory killer (2 GB RAM)
PRODUCT_VENDOR_PROPERTIES += \
    ro.lmk.use_minfree_levels=false \
    ro.lmk.use_psi=true \
    ro.lmk.swap_free_low_percentage=10 \
    ro.lmk.thrashing_limit=30 \
    ro.lmk.thrashing_limit_decay=50 \
    ro.lmk.psi_partial_stall_ms=150 \
    ro.lmk.psi_complete_stall_ms=700 \
    ro.lmk.swap_util_max=100
# vendor/rising sets "ro.lmk.kill_heaviest_task?=false" as a product property and /product is
# read after /vendor, so as a vendor property this value never took effect (getprop: false).
PRODUCT_PRODUCT_PROPERTIES += \
    ro.lmk.kill_heaviest_task=true

# lmkd's kill of cached apps on "free pages below the high watermark" alone (kill reason
# LOW_MEM) is off. lmkd compares the free pages with the sum of the zones' high watermarks plus
# their lowmem_reserve protection; with HighMem that protection of the Normal zone is 40 MB, so
# the limit is 95 MB while kswapd keeps about 55 MB free. Measured (2026-12-10): free memory was
# below that limit with kswapd not scanning at all and 740 MB of file cache, and every pressure
# event killed two or three cached processes (6 in 30 idle minutes, "Low on memory" reports
# with no cached process left). The kills on thrashing, low swap, direct reclaim and stalls are
# unchanged.
PRODUCT_VENDOR_PROPERTIES += \
    ro.lmk.lowmem_min_oom_score=1001

# The zram compression ratio lmkd counts with. With zram the free swap lmkd looks at is
# min(SwapFree, (free pages + inactive file pages) * ratio) - the swap that the free RAM can
# still hold - and "swap is low" is that being under swap_free_low_percentage (10 %) of the swap
# size. The default ratio is 1, i.e. no compression: with the 2048 MB zram "swap is low" was
# "less than 210 MB of free RAM and inactive file cache", and lmkd then kills everything above
# the perceptible apps. Measured 2026-12-21, 19 apps opened in turn, twice: up to 11 kills with
# "watermark is breached and swap is low (202796kB < 209712kB)" while 1.4 GB of the swap were
# free, among them the apps opened a minute earlier (cold starts of 1.0-1.3 s instead of 0.3 s).
# The ratio measured on this phone (zram mm_stat, orig_data_size / mem_used_total, lz4) was
# 2.80 to 3.15 in nine samples; 2.8 does not promise more than was measured. Three runs each:
# 11, 9 and 1 kills before, 1 each ("device is not responding") with the ratio told, memory stall
# time (PSI some 12.4-14.1 s against 14.2-14.4 s) and slow frames in the same range.
PRODUCT_VENDOR_PROPERTIES += \
    ro.lmk.swap_compression_ratio=28 \
    ro.lmk.swap_compression_ratio_div=10

# ---- Health / power / lights / vibrator ----
PRODUCT_PACKAGES += \
    android.hardware.health-service.ef60 \
    android.hardware.health-service.example_recovery \
    android.hardware.power-service.ef60

# LineageOS charging control (Settings > Battery > Charging control): the Lineage health HAL in
# LIMIT mode on the smb347 charge_control_{start,end}_threshold properties. The kernel stops
# charging itself (CMD_A charge enable) when the battery reaches the end threshold and resumes
# below the start threshold. Not a bypass: with charging off the phone runs from the battery
# (the SMB347 has no separate system path), so no BYPASS mode and the framework keeps its
# 10 % recharge margin. No toggle node (the default toggle paths do not exist here and the
# default HAL would wait for them forever). Build configuration: BoardConfig.mk.
PRODUCT_PACKAGES += vendor.lineage.health-service.default

# Offline charging screen of the vendor health HAL (--charger): it loads its battery images from
# /vendor/etc/res/images/default/charger/, which only these modules install.
PRODUCT_PACKAGES += charger_res_images_vendor

# Dynamic vibration: the audio HAL (audio/dynvib.c) turns the bass of media into vibration; this
# app tells it when media is playing and at which level, and adds its page to Settings > Sound.
PRODUCT_PACKAGES += \
    Ef60DynamicVibration \
    Ef60StereoSpeaker

# Sound case (the stock back cover with a piezo speaker): the popup, the setting and the audio
# switch of the stock firmware (SoundCase/). Detection: kernel switch + framework observer
# (patches/frameworks/base), routing: audio HAL ("piezo_spk").
PRODUCT_PACKAGES += \
    Ef60SoundCase

# ---- Sensors (accelerometer, gyroscope, magnetometer, proximity, light behind the ADSP):
#      registry service for the ADSP (sensors/regd) + AIDL HAL talking QMI over QRTR (sensors/hal) ----
PRODUCT_PACKAGES += \
    ef60-sns-regd \
    ef60-sns.reg \
    android.hardware.sensors-service.ef60
PRODUCT_COPY_FILES += \
    frameworks/native/data/etc/android.hardware.sensor.accelerometer.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.sensor.accelerometer.xml \
    frameworks/native/data/etc/android.hardware.sensor.gyroscope.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.sensor.gyroscope.xml \
    frameworks/native/data/etc/android.hardware.sensor.compass.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.sensor.compass.xml \
    frameworks/native/data/etc/android.hardware.sensor.proximity.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.sensor.proximity.xml \
    frameworks/native/data/etc/android.hardware.sensor.light.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.sensor.light.xml

# ---- Lights (backlight only, /sys/class/backlight) ----
PRODUCT_PACKAGES += \
    android.hardware.light-service.ef60

# ---- Camera: AIDL provider HAL on the mainline qcom-camss driver (camera/): rear IMX135 and
#      front S5K6B2YX as RAW10, debayered on the CPU. The rear camera has autofocus (WV560
#      actuator) and the camera light (PM8941 flash LED, torch mode): the flash-autofocus
#      feature file declares android.hardware.camera.flash - without it SystemUI offers no
#      Flashlight tile, whatever the HAL says - and android.hardware.camera.autofocus. ----
PRODUCT_PACKAGES += \
    android.hardware.camera.provider.ef60
PRODUCT_COPY_FILES += \
    frameworks/native/data/etc/android.hardware.camera.flash-autofocus.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.camera.flash-autofocus.xml \
    frameworks/native/data/etc/android.hardware.camera.front.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.camera.front.xml

# ---- Init / fstab / ueventd ----
PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/rootdir/bin/ef60-vibnode.sh:$(TARGET_COPY_OUT_VENDOR)/bin/ef60-vibnode.sh \
    $(LOCAL_PATH)/rootdir/etc/fstab.ef60:$(TARGET_COPY_OUT_VENDOR)/etc/fstab.ef60 \
    $(LOCAL_PATH)/rootdir/etc/fstab.ef60:$(TARGET_COPY_OUT_RAMDISK)/fstab.ef60 \
    $(LOCAL_PATH)/rootdir/etc/init.ef60.rc:$(TARGET_COPY_OUT_VENDOR)/etc/init/hw/init.ef60.rc \
    $(LOCAL_PATH)/rootdir/etc/init.ef60.usb.rc:$(TARGET_COPY_OUT_VENDOR)/etc/init/hw/init.ef60.usb.rc \
    $(LOCAL_PATH)/rootdir/etc/init.recovery.ef60.rc:$(TARGET_COPY_OUT_RECOVERY)/root/init.recovery.ef60.rc

# Keylayouts
PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/keylayout/gpio-keys.kl:$(TARGET_COPY_OUT_VENDOR)/usr/keylayout/gpio-keys.kl \
    $(LOCAL_PATH)/keylayout/Atmel_maXTouch_Touchscreen.kl:$(TARGET_COPY_OUT_VENDOR)/usr/keylayout/Atmel_maXTouch_Touchscreen.kl \
    $(LOCAL_PATH)/keylayout/Atmel_maXTouch_Touchscreen.idc:$(TARGET_COPY_OUT_VENDOR)/usr/idc/Atmel_maXTouch_Touchscreen.idc

# Overlays
DEVICE_PACKAGE_OVERLAYS += $(LOCAL_PATH)/overlay

# Default wallpaper at the size of this panel (see its Android.bp)
PRODUCT_PACKAGES += \
    Ef60UpdaterOverlay \
    Ef60WallpaperOverlay

# Soong namespaces
PRODUCT_SOONG_NAMESPACES += \
    $(LOCAL_PATH)

# Firmware (modem/wcnss/adsp/a330 microcode) from the stock firmware partitions / vendor_pantech
# Required: without it the Adreno 330 microcode and the Venus firmware are missing from the image
# and the GPU and the video codecs fail at run time, so a missing vendor tree must fail the build.
$(call inherit-product, vendor/pantech/ef60/ef60-mainline-vendor.mk)

# /vendor/firmware/{adsp,wcnss,modem,mba}.* -> /firmware/image/* (stock modem partition)
include device/pantech/ef60/firmware/firmware.mk

# Developer builds: device/pantech/ef60-dev (hooks for unattended testing, test tools) is not part
# of the public sources; without it nothing is included.
-include device/pantech/ef60-dev/ef60-dev.mk

# LineageOS touch HAL (IKeyDisabler): the stock "Enable on-screen nav bar" switch of
# Settings > System > Buttons turns the hardware keys (Home, Back, App switch) off
PRODUCT_PACKAGES += vendor.lineage.touch-service.ef60

# ---- Charging policy daemon (SMB347 charger, tools/chargerd) ----
PRODUCT_PACKAGES += ef60-chargerd

# ---- Audio: primary HAL (audio/, tinyalsa on the card "ef60") and Bluetooth wrapper ----
PRODUCT_PACKAGES += \
    audio.primary.ef60 \
    audio.bluetooth.ef60
PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/configs/audio/audio_policy_configuration.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio_policy_configuration.xml

# ---- Media profiles (camera recording sizes) ----
PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/configs/media/media_profiles_V1_0.xml:$(TARGET_COPY_OUT_VENDOR)/etc/media_profiles_V1_0.xml

# ---- NFC: stock RF/clock configuration of the PN547 on this board ----
PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/configs/nfc/libnfc-nxp.conf:$(TARGET_COPY_OUT_VENDOR)/etc/libnfc-nxp.conf \
    $(LOCAL_PATH)/configs/nfc/libnfc-nci.conf:$(TARGET_COPY_OUT_VENDOR)/etc/libnfc-nci.conf
