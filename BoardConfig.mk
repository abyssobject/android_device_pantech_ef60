#
# Copyright (C) 2026 The LineageOS Project
# SPDX-License-Identifier: Apache-2.0
#
# Pantech VEGA Secret UP (IM-A900S/K/L, ef60) — LineageOS 23.2 on mainline Linux 7.x
#

DEVICE_PATH := device/pantech/ef60

# Architecture (MSM8974, Krait, 32-bit only)
TARGET_ARCH := arm
TARGET_ARCH_VARIANT := armv7-a-neon
TARGET_CPU_ABI := armeabi-v7a
TARGET_CPU_ABI2 := armeabi
TARGET_CPU_VARIANT := krait
TARGET_CPU_VARIANT_RUNTIME := krait

TARGET_BOARD_PLATFORM := msm8974
TARGET_BOOTLOADER_BOARD_NAME := MSM8974
TARGET_NO_BOOTLOADER := true

BUILD_BROKEN_DUP_RULES := true
BUILD_BROKEN_ELF_PREBUILT_PRODUCT_COPY_FILES := true

# Kernel: mainline Linux 7.3 in kernel/pantech/ef60 (branch ef60-l7-audio), packed as a prebuilt
BOARD_KERNEL_BASE := 0x00000000
BOARD_KERNEL_PAGESIZE := 2048
BOARD_KERNEL_IMAGE_NAME := zImage
# Layout of the verified release images (scripts/mk_diag_boot.sh): the size-reduced kernel ends
# at ~16 MB and the relocated zImage below 0x01e00000 (checked at every kernel build by
# scripts/kbuild_small.sh), so the DT goes to 0x01e00000 and the ramdisk to 0x02000000.
BOARD_MKBOOTIMG_ARGS := --kernel_offset 0x00008000 --ramdisk_offset 0x02000000 --tags_offset 0x01e00000
# The Pantech LK reads only the 512 byte cmdline field of the boot header (not extra_cmdline):
# everything past byte 511 is dropped without a word. Until 2026-12-04 the line had grown to
# ~560 bytes and lost "ef60_krait_cpufreq.max_khz=2265600 ef60_krait_cpufreq.cx_turbo=1" - the
# CPUs ran at 960 MHz at most (status bar frames 32 ms). scripts/build_rom_zip.sh now refuses a
# boot.img whose command line does not fit. "androidboot.hardware=ef60" comes from the kernel
# itself (CONFIG_CMDLINE, CONFIG_CMDLINE_EXTEND) and is not repeated here. No console=: the UART
# is not connected on retail units and the kernel has no serial console (kernel 2502421df).
BOARD_KERNEL_CMDLINE := androidboot.boot_devices=soc/f9824900.mmc
BOARD_KERNEL_CMDLINE += androidboot.usbcontroller=ci_hdrc.0
# (firmware_class.path: set by init.ef60.rc "on init"; /vendor is not mounted before that anyway)
BOARD_KERNEL_CMDLINE += printk.devkmsg=on loop.max_part=7
# Venus probes before its firmware is reachable; without this its failed probe keeps mmcc from
# sync_state and the GPU then starts on a never-collapsed oxili GDSC and the SoC resets (11-30)
BOARD_KERNEL_CMDLINE += fw_devlink.sync_state=timeout
BOARD_KERNEL_CMDLINE += androidboot.init_fatal_reboot_target=recovery
# System sleep is "deep" with the RPM told (kernel 295df4bb6): the secondary cores go offline, the
# last core and the L2 take their "pc" SPM sequences, the vMPM is handed to the RPM, which then
# applies the sleep set and reaches vdd_min (qcom_stats vmin counts; 0 before). deep_l2=2 selects
# that. Alarms come from the PMIC RTC through the MPM; deep_wake_s=900 adds an MPM timer as a safety
# net (a sleep never lasts longer than 15 minutes) for as long as the wake-up by power key, cable and
# incoming call has not been seen by a person - 0 leaves the timer out.
# Back to the former behaviour at run time: echo s2idle > /sys/power/mem_sleep.
# 12-03 07:15: with deep as the default the phone left USB after a reboot and did not come back
# until it was restarted by hand (cause not confirmed; the init/HAL race over the USB gadget found
# then is fixed, the USB async wake-up goes through the MPM since kernel a89d81f2a). s2idle was the
# default since. 12-07: deep is the default again - with kernel a72ef7881 the RPM reaches vdd_min in
# it (the bus clocks no longer keep their boot handoff vote in the sleep set), s2idle never tells
# the RPM. The 15 min MPM safety timer stays until wake-up by power key/cable has been seen in use.
BOARD_KERNEL_CMDLINE += mem_sleep_default=deep cpuidle_qcom_spm.deep_l2=2 cpuidle_qcom_spm.deep_wake_s=900
# SELinux is enforcing since 2026-11-29 (four RAM boot trials without the permissive argument:
# docs/PROJECT_STATUS.md). For a bring-up experiment add androidboot.selinux=permissive to a
# test boot image (scripts/mk_diag_boot.sh), not here.
# Same arguments as the verified release images (gpu60..): diagnostics buffer, panic reboot,
# VDD_GFX corner vote, GPU hang dump, Krait CPUFreq (stock table values only).
BOARD_KERNEL_CMDLINE += log_buf_len=2M panic=10 softlockup_panic=1
BOARD_KERNEL_CMDLINE += ef60_gx_vote.auto_ms=8000 msm.hang_debug=1
BOARD_KERNEL_CMDLINE += ef60_krait_cpufreq.enable=1 ef60_krait_cpufreq.volt=1
BOARD_KERNEL_CMDLINE += ef60_krait_cpufreq.max_khz=2265600 ef60_krait_cpufreq.cx_turbo=1
# DRM GPU scheduler policy FAIR (2; the kernel default is FIFO, 1). The policy is part of mainline
# 7.3, read once at boot. Measured 2026-12-10 with the ring kept full by ten clients: a client
# with short jobs waits 28 ms in the scheduler queue instead of 82 ms (docs/GPU_SCHEDULER.md).
# The whole line is 500 bytes; LK passes 511 (scripts/dev/cmdline_len.sh).
BOARD_KERNEL_CMDLINE += gpu_sched.sched_policy=2

# Pantech LK (CAF) takes the device tree from a QCDT block (dt_size in the boot header).
# AOSP mkbootimg cannot write that, so mkbootimg.mk builds the image and converts it with
# tools/mkqcdtboot.py. Kernel and dt.img are prebuilts taken from a verified release image,
# kept in the kernel repository (see kernel/pantech/ef60/prebuilt/VERSION).
TARGET_PREBUILT_KERNEL := kernel/pantech/ef60/prebuilt/zImage
# The build system wants the configuration named as soon as kernel/pantech/ef60 holds a source
# tree; with TARGET_FORCE_PREBUILT_KERNEL it does not compile it (prebuilt/build-kernel.sh does).
TARGET_KERNEL_CONFIG := qcom_defconfig ef60_android.config ef60_size.config ef60_audio.config
TARGET_FORCE_PREBUILT_KERNEL := true
BOARD_CUSTOM_BOOTIMG_MK := $(DEVICE_PATH)/mkbootimg.mk
BOARD_CUSTOM_BOOTIMG := true

# Graphics: Adreno 330 via DRM/MSM + Mesa freedreno + minigbm + drm_hwcomposer
BOARD_GPU_DRIVERS := freedreno
BOARD_MESA3D_USES_MESON_BUILD := true
# softpipe: CPU fallback while the Adreno 330 has no IOMMU on Linux 7 (no msm8974 GPU SMMU support
# upstream); selected with vendor.mesa.android.no.kms.swrast=true (device.mk). No LLVM on Android.
BOARD_MESA3D_GALLIUM_DRIVERS := freedreno softpipe
BOARD_MESA3D_FORCE_SOFTPIPE := true
BOARD_MESA3D_BUILD_LIBGBM := true
TARGET_SCREEN_DENSITY := 480

# /metadata mount point (aconfigd flag storage, apexd, odsign, PackageWatchdog). There is no metadata
# partition in the stock layout, so init.ef60.metadata.rc bind-mounts /cache/metadata there.
BOARD_USES_METADATA_PARTITION := true

# /firmware: mount point for the stock modem (vfat) partition holding the ADSP/WCNSS/modem
# images; /vendor/firmware/* symlinks point into it (firmware/Android.bp)
BOARD_ROOT_EXTRA_FOLDERS := firmware

# Partitions (stock layout — NOT modified)
BOARD_FLASH_BLOCK_SIZE := 131072
BOARD_BOOTIMAGE_PARTITION_SIZE := 33554432
BOARD_RECOVERYIMAGE_PARTITION_SIZE := 33554432
BOARD_CACHEIMAGE_PARTITION_SIZE := 209715200
BOARD_CACHEIMAGE_FILE_SYSTEM_TYPE := ext4
BOARD_PERSISTIMAGE_PARTITION_SIZE := 33554432
BOARD_SYSTEMIMAGE_PARTITION_SIZE := 2566914048
BOARD_SYSTEMIMAGE_FILE_SYSTEM_TYPE := ext4
# /data = the "Data" partition (fstab.ef60): 8625569280 bytes (blockdev) on the 16 GB unit. The old
# value (26534215680) came from the community ef60 trees and matched no partition of this unit.
BOARD_USERDATAIMAGE_PARTITION_SIZE := 8625569280
TARGET_COPY_OUT_VENDOR := system/vendor
TARGET_USERIMAGES_USE_EXT4 := true
TARGET_USERIMAGES_USE_F2FS := true

# Recovery
TARGET_RECOVERY_FSTAB := $(DEVICE_PATH)/rootdir/etc/fstab.ef60
TARGET_RECOVERY_PIXEL_FORMAT := RGBX_8888
# DSI DCS backlight of the mainline panel driver (max_brightness 216)
TARGET_RECOVERY_UI_BRIGHTNESS_FILE := /sys/class/backlight/fd922800.dsi.0/brightness
TARGET_RECOVERY_UI_MAX_BRIGHTNESS_FILE := /sys/class/backlight/fd922800.dsi.0/max_brightness

# Properties
TARGET_SYSTEM_PROP += $(DEVICE_PATH)/system.prop
TARGET_VENDOR_PROP += $(DEVICE_PATH)/vendor.prop

# VINTF: mainline kernel lacks ACK-only configs (ASHMEM, QUOTA2, ...)
DEVICE_MANIFEST_FILE := $(DEVICE_PATH)/manifest.xml
DEVICE_FRAMEWORK_COMPATIBILITY_MATRIX_FILE += $(DEVICE_PATH)/framework_compatibility_matrix.xml

DEVICE_MATRIX_FILE := $(DEVICE_PATH)/compatibility_matrix.xml

# Wi-Fi (wcn36xx, nl80211, no vendor HAL)
BOARD_HOSTAPD_DRIVER := NL80211
BOARD_WPA_SUPPLICANT_DRIVER := NL80211
# Driver commands of the Wi-Fi service (setCountryCode -> COUNTRY xx): without a private
# library wpa_supplicant has no handler and every command fails (wpa_supplicant_8_lib/).
BOARD_WPA_SUPPLICANT_PRIVATE_LIB := lib_driver_cmd_ef60
WPA_SUPPLICANT_VERSION := VER_0_8_X
# install the AIDL supplicant init service (otherwise servicemanager retries it forever)
WIFI_HIDL_UNIFIED_SUPPLICANT_SERVICE_RC_ENTRY := true

# Lineage health HAL: charging control in LIMIT mode on the smb347 thresholds (device.mk)
$(call soong_config_set_bool,lineage_health,charging_control_supports_toggle,false)
$(call soong_config_set_bool,lineage_health,charging_control_supports_bypass,false)
$(call soong_config_set_bool,lineage_health,charging_control_supports_limit,true)
$(call soong_config_set,lineage_health,charging_control_limit_start_path,/sys/class/power_supply/smb347-usb/charge_control_start_threshold)
$(call soong_config_set,lineage_health,charging_control_limit_stop_path,/sys/class/power_supply/smb347-usb/charge_control_end_threshold)

# SELinux
BOARD_VENDOR_SEPOLICY_DIRS += $(DEVICE_PATH)/sepolicy/vendor

# OTA (non-A/B device; Android 16 defaults AB_OTA_UPDATER to true)
AB_OTA_UPDATER := false
TARGET_OTA_ASSERT_DEVICE := ef60,ef60s,ef61k,ef62l,IM-A900S,IM-A900K,IM-A900L

# Security patch (vendor = this build)
VENDOR_SECURITY_PATCH := $(PLATFORM_SECURITY_PATCH)
