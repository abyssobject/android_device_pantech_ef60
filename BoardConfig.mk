#
# SPDX-License-Identifier: Apache-2.0
#
# Pantech VEGA Secret UP (IM-A900S/K/L, ef60): TWRP on mainline Linux 7.x.
# Hardware values come from the LineageOS 23.2 tree of the device
# (github.com/abyssobject/android_device_pantech_ef60, branch lineage-23.2/7.x).
#
DEVICE_PATH := device/pantech/ef60

# MSM8974, Krait, 32-bit only
TARGET_ARCH := arm
TARGET_ARCH_VARIANT := armv7-a-neon
TARGET_CPU_ABI := armeabi-v7a
TARGET_CPU_ABI2 := armeabi
TARGET_CPU_VARIANT := krait
TARGET_CPU_VARIANT_RUNTIME := krait
TARGET_BOARD_PLATFORM := msm8974
TARGET_BOOTLOADER_BOARD_NAME := MSM8974
TARGET_NO_BOOTLOADER := true
TARGET_SCREEN_DENSITY := 480

# Kernel: the prebuilt of the ROM (prebuilt/VERSION names the source commit)
TARGET_PREBUILT_KERNEL := $(DEVICE_PATH)/prebuilt/zImage
TARGET_FORCE_PREBUILT_KERNEL := true
BOARD_KERNEL_IMAGE_NAME := zImage
BOARD_KERNEL_BASE := 0x00000000
BOARD_KERNEL_PAGESIZE := 2048
# The ROM uses 0x02000000 for its small ramdisk. This one would reach the frame buffer of the boot
# loader (0x03200000-0x05000000) while its logo is on the screen. Behind it there are 43 MB.
BOARD_MKBOOTIMG_ARGS := --kernel_offset 0x00008000 --ramdisk_offset 0x05000000 --tags_offset 0x01e00000
# The same command line as the ROM. The boot loader passes 511 bytes of it, no more.
BOARD_KERNEL_CMDLINE := androidboot.boot_devices=soc/f9824900.mmc
BOARD_KERNEL_CMDLINE += androidboot.usbcontroller=ci_hdrc.0
BOARD_KERNEL_CMDLINE += printk.devkmsg=on loop.max_part=7
BOARD_KERNEL_CMDLINE += fw_devlink.sync_state=timeout
BOARD_KERNEL_CMDLINE += androidboot.init_fatal_reboot_target=recovery
BOARD_KERNEL_CMDLINE += mem_sleep_default=deep cpuidle_qcom_spm.deep_l2=2 cpuidle_qcom_spm.deep_wake_s=900
BOARD_KERNEL_CMDLINE += log_buf_len=2M panic=10 softlockup_panic=1
# The voltage votes must follow the takeover of the display, the CPU clocks must follow the votes (see
# ef60_gx_vote.c and ef60-krait-cpufreq.c). The ROM waits 8 s and 12 s; until then the CPUs stay at
# 960 MHz, all of the start of a recovery. The takeover is at 3.6 s here: votes at 4.3 s, clocks at 4.9 s.
BOARD_KERNEL_CMDLINE += ef60_gx_vote.auto_ms=3500 ef60_krait_cpufreq.start_ms=1000
BOARD_KERNEL_CMDLINE += ef60_krait_cpufreq.enable=1 ef60_krait_cpufreq.volt=1
BOARD_KERNEL_CMDLINE += ef60_krait_cpufreq.max_khz=2265600 ef60_krait_cpufreq.cx_turbo=1

# The Pantech boot loader takes the device tree from a QCDT block (mkbootimg.mk)
BOARD_CUSTOM_BOOTIMG := true
BOARD_CUSTOM_BOOTIMG_MK := $(DEVICE_PATH)/mkbootimg.mk

# Partitions (stock layout)
BOARD_FLASH_BLOCK_SIZE := 131072
BOARD_BOOTIMAGE_PARTITION_SIZE := 33554432
BOARD_RECOVERYIMAGE_PARTITION_SIZE := 33554432
BOARD_CACHEIMAGE_PARTITION_SIZE := 209715200
BOARD_CACHEIMAGE_FILE_SYSTEM_TYPE := ext4
BOARD_SYSTEMIMAGE_PARTITION_SIZE := 2566914048
BOARD_SYSTEMIMAGE_FILE_SYSTEM_TYPE := ext4
BOARD_USERDATAIMAGE_PARTITION_SIZE := 8625569280
# The ROM has no vendor partition (/vendor is a link to /system/vendor). No system image is built here,
# and TWRP installs files into a real /vendor directory of the ramdisk, a link would collide with it.
TARGET_COPY_OUT_VENDOR := vendor
TARGET_USERIMAGES_USE_EXT4 := true
TARGET_USERIMAGES_USE_F2FS := true
AB_OTA_UPDATER := false
TARGET_OTA_ASSERT_DEVICE := ef60,ef60s,ef61k,ef62l,IM-A900S,IM-A900K,IM-A900L

# Recovery
TARGET_RECOVERY_FSTAB := $(DEVICE_PATH)/recovery/root/system/etc/recovery.fstab
TARGET_RECOVERY_PIXEL_FORMAT := RGBX_8888
RECOVERY_SDCARD_ON_DATA := true
BOARD_HAS_NO_SELECT_BUTTON := true
# Empty on purpose: no text images of the AOSP recovery screen (set automatically for xxhdpi). TWRP
# has its own theme, and the Java tool that draws them needs sources the TWRP manifest lacks.
TARGET_RECOVERY_UI_SCREEN_WIDTH :=

# Build
ALLOW_MISSING_DEPENDENCIES := true
BUILD_BROKEN_DUP_RULES := true
BUILD_BROKEN_ELF_PREBUILT_PRODUCT_COPY_FILES := true
BUILD_BROKEN_MISSING_REQUIRED_MODULES := true

# TWRP
TW_THEME := portrait_hdpi
TW_DEVICE_VERSION := ef60
TW_EXTRA_LANGUAGES := true
TW_BRIGHTNESS_PATH := "/sys/class/backlight/fd922800.dsi.0/brightness"
TW_MAX_BRIGHTNESS := 216
TW_DEFAULT_BRIGHTNESS := 108
TW_CUSTOM_CPU_TEMP_PATH := "/sys/class/thermal/thermal_zone5/temp"
TW_CUSTOM_BATTERY_PATH := "/sys/class/power_supply/battery"
# The ROM fstab has two lines (ext4, f2fs) for /data; TWRP would keep the last one only and mount
# f2fs with ext4 options. recovery.fstab holds what TWRP needs.
TW_SKIP_ADDITIONAL_FSTAB := true
TW_NO_EXFAT_FUSE := true
TW_INCLUDE_NTFS_3G := true
# The RTC is a read-only counter. The ROM (ef60-timekeepd) saves the seconds to add to it.
TW_RTC_OFFSET_FILE := /data/vendor/ef60_time/offset
# recovery/root has its own init.recovery.usb.rc (configfs)
TW_EXCLUDE_DEFAULT_USB_INIT := true
TW_USE_TOOLBOX := true
TW_EXCLUDE_APEX := true
TW_EXCLUDE_PYTHON := true
TW_EXCLUDE_LPDUMP := true
TW_EXCLUDE_LPTOOLS := true
# File based encryption (Adiantum, policy v1) with keystore2
TW_INCLUDE_CRYPTO := true
TW_INCLUDE_CRYPTO_FBE := true
TW_USE_FSCRYPT_POLICY := 1
TARGET_RECOVERY_DEVICE_MODULES += \
    ef60.keymint.recovery \
    ef60.gatekeeper.recovery
TW_RECOVERY_ADDITIONAL_RELINK_BINARY_FILES += \
    $(TARGET_OUT_EXECUTABLES)/ef60.keymint.recovery \
    $(TARGET_OUT_EXECUTABLES)/ef60.gatekeeper.recovery
# Libraries of Android 14 that the list of TWRP (bootable/recovery/prebuilt/Android.mk) does not name
TW_RECOVERY_ADDITIONAL_RELINK_LIBRARY_FILES += \
    $(TARGET_OUT_SHARED_LIBRARIES)/android.hardware.boot-V1-ndk.so \
    $(TARGET_OUT_SHARED_LIBRARIES)/android.hardware.confirmationui-V1-ndk.so \
    $(TARGET_OUT_SHARED_LIBRARIES)/android.hardware.gatekeeper-V1-ndk.so \
    $(TARGET_OUT_SHARED_LIBRARIES)/android.hardware.security.keymint-V3-ndk.so \
    $(TARGET_OUT_SHARED_LIBRARIES)/android.hardware.security.rkp-V3-ndk.so \
    $(TARGET_OUT_SHARED_LIBRARIES)/android.security.aaid_aidl-cpp.so \
    $(TARGET_OUT_SHARED_LIBRARIES)/android.system.keystore2-V4-ndk.so \
    $(TARGET_OUT_SHARED_LIBRARIES)/android.system.suspend-V1-ndk.so \
    $(TARGET_OUT_SHARED_LIBRARIES)/libboot_control_client.so \
    $(TARGET_OUT_SHARED_LIBRARIES)/libkeymaster_portable.so \
    $(TARGET_OUT_SHARED_LIBRARIES)/libresetprop.so \
    $(TARGET_OUT_SHARED_LIBRARIES)/libsysutils.so

# SELinux stays enforcing: sepolicy/private/recovery.te lists what TWRP needs. The neverallow rules of the
# platform say that the recovery never writes to /data, which is the purpose of TWRP; they are checks of
# the build for the ROM (CTS), and this tree builds a recovery only.
SYSTEM_EXT_PRIVATE_SEPOLICY_DIRS += $(DEVICE_PATH)/sepolicy/private
SELINUX_IGNORE_NEVERALLOWS := true
