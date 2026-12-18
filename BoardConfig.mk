#
# Copyright (C) 2026 The LineageOS Project
# SPDX-License-Identifier: Apache-2.0
#
# Pantech VEGA Secret UP (IM-A900S/K/L, ef60) — LineageOS 23.2 on mainline Linux 7.x
#

DEVICE_PATH := device/pantech/ef60

# MSM8974 platform
include device/pantech/msm8974-common/BoardConfigCommon.mk

# Kernel: mainline Linux 7.3 in kernel/pantech/ef60 (branch ef60-l7-audio), packed as a prebuilt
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

# Kernel and QCDT dt.img are prebuilts taken from a verified release image, kept in the kernel
# repository (see kernel/pantech/ef60/prebuilt/VERSION); msm8974-common/mkbootimg.mk packs them.
TARGET_PREBUILT_KERNEL := kernel/pantech/ef60/prebuilt/zImage
BOARD_QCDT_IMAGE := kernel/pantech/ef60/prebuilt/dt.img
# The build system wants the configuration named as soon as kernel/pantech/ef60 holds a source
# tree; with TARGET_FORCE_PREBUILT_KERNEL it does not compile it (prebuilt/build-kernel.sh does).
TARGET_KERNEL_CONFIG := qcom_defconfig ef60_android.config ef60_size.config ef60_audio.config
TARGET_FORCE_PREBUILT_KERNEL := true

# Partitions (stock layout — NOT modified)
BOARD_FLASH_BLOCK_SIZE := 131072
BOARD_BOOTIMAGE_PARTITION_SIZE := 33554432
BOARD_RECOVERYIMAGE_PARTITION_SIZE := 33554432
BOARD_CACHEIMAGE_PARTITION_SIZE := 209715200
BOARD_CACHEIMAGE_FILE_SYSTEM_TYPE := ext4
BOARD_PERSISTIMAGE_PARTITION_SIZE := 33554432
BOARD_SYSTEMIMAGE_PARTITION_SIZE := 2566914048
BOARD_SYSTEMIMAGE_FILE_SYSTEM_TYPE := ext4
# The stock /system holds 2448 MB. Most of a ROM's /system is dex stored uncompressed in the APKs
# because the apps are preopted, while most apps are preopted only to "verify" (odex ~1 MB beside
# up to 56 MB of dex: these apps are built without R8). Those apps gain nothing at runtime from
# preopt: the device verifies them once at first boot. Do not preopt them, and keep the dex of
# privileged apps that are not preopted compressed, which frees ~350 MB (room for a GApps package:
# LiteGapps core alone needs ~260 MB on /system/product). The apps compiled at build time
# (SystemUI, Settings, Launcher3QuickStep ...) and the boot-time persistent ones (TeleService,
# NetworkStack, providers ...) stay preopted. Every module named here is built by RisingOS
# Revived (out/target/product/ef60/module-info.json). Needs patches/build/soong 0002 (Soong
# stores the dex of these modules compressed).
DONT_UNCOMPRESS_PRIV_APPS_DEXS := true
DEXPREOPT_DISABLED_MODULES += \
    AxSandbox \
    OmniJaws \
    OmniStyle \
    AxQuickLook \
    LunarisLockStyles \
    ThemePicker \
    Seedvault \
    Dialer \
    AppDataBackup \
    DeviceDiagnostics \
    CredentialManager \
    messaging \
    Contacts \
    Aperture \
    DocumentsUI \
    EmergencyInfo \
    Etar \
    Updater \
    LineageSetupWizard \
    PackageInstaller \
    ImsServiceEntitlement \
    StorageManager \
    BatteryStatsViewer \
    LMOFreeformSidebar \
    DeskClock \
    LineageParts \
    ManagedProvisioning \
    AvatarPicker
# /data = the "Data" partition (fstab.ef60): 8625569280 bytes (blockdev) on the 16 GB unit. The old
# value (26534215680) came from the community ef60 trees and matched no partition of this unit.
BOARD_USERDATAIMAGE_PARTITION_SIZE := 8625569280

# Recovery
TARGET_RECOVERY_FSTAB := $(DEVICE_PATH)/rootdir/etc/fstab.ef60
# DSI DCS backlight of the mainline panel driver (max_brightness 216)
TARGET_RECOVERY_UI_BRIGHTNESS_FILE := /sys/class/backlight/fd922800.dsi.0/brightness
TARGET_RECOVERY_UI_MAX_BRIGHTNESS_FILE := /sys/class/backlight/fd922800.dsi.0/max_brightness

# Properties
TARGET_SYSTEM_PROP += $(DEVICE_PATH)/system.prop
TARGET_VENDOR_PROP += $(DEVICE_PATH)/vendor.prop

# Lineage health HAL: charging control in LIMIT mode on the smb347 thresholds (device.mk)
$(call soong_config_set_bool,lineage_health,charging_control_supports_toggle,false)
$(call soong_config_set_bool,lineage_health,charging_control_supports_bypass,false)
$(call soong_config_set_bool,lineage_health,charging_control_supports_limit,true)
$(call soong_config_set,lineage_health,charging_control_limit_start_path,/sys/class/power_supply/smb347-usb/charge_control_start_threshold)
$(call soong_config_set,lineage_health,charging_control_limit_stop_path,/sys/class/power_supply/smb347-usb/charge_control_end_threshold)

# packages/apps/FaceUnlock (not installed here, TARGET_FACE_UNLOCK_SUPPORTED := false): its native
# libraries do not exist on a 32-bit target (patches/packages/apps/FaceUnlock)
$(call soong_config_set_bool,faceunlock,target_is_32_bit_only,true)

# SELinux
BOARD_VENDOR_SEPOLICY_DIRS += $(DEVICE_PATH)/sepolicy/vendor

# OTA
TARGET_OTA_ASSERT_DEVICE := ef60,ef60s,ef61k,ef62l,IM-A900S,IM-A900K,IM-A900L

# Display
TARGET_SCREEN_DENSITY := 480
