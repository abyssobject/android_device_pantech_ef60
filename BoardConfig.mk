#
# SPDX-License-Identifier: Apache-2.0
#
# Pantech VEGA Secret UP (IM-A900S/K/L, ef60): OrangeFox Recovery fox_16.0 on mainline Linux 7.x.
# Hardware values come from the Lunaris AOSP 3.14 tree of the device
# (github.com/abyssobject/android_device_pantech_ef60, branch Lunaris-AOSP-3.14/7.x) and from the
# TWRP tree that was tested on the phone (android_device_pantech_ef60-twrp-linux7).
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
# The boot loader puts the ramdisk at 0x02000000, whatever address the header has. The frame buffer with
# its logo is at 0x03200000: a larger ramdisk is written over the picture on the screen, and the kernel
# cannot reserve the frame buffer any more. mkbootimg.mk checks the size.
BOARD_MKBOOTIMG_ARGS := --kernel_offset 0x00008000 --ramdisk_offset 0x02000000 --tags_offset 0x01e00000
EF60_RAMDISK_MAX_SIZE := 18874368
# The same command line as the ROM (voltage, GPU and clock parameters included). The boot loader
# passes 511 bytes of it, no more.
BOARD_KERNEL_CMDLINE := androidboot.boot_devices=soc/f9824900.mmc
BOARD_KERNEL_CMDLINE += androidboot.usbcontroller=ci_hdrc.0
BOARD_KERNEL_CMDLINE += printk.devkmsg=on loop.max_part=7
BOARD_KERNEL_CMDLINE += fw_devlink.sync_state=timeout
BOARD_KERNEL_CMDLINE += androidboot.init_fatal_reboot_target=recovery
BOARD_KERNEL_CMDLINE += mem_sleep_default=deep cpuidle_qcom_spm.deep_l2=2 cpuidle_qcom_spm.deep_wake_s=900
BOARD_KERNEL_CMDLINE += log_buf_len=2M panic=10 softlockup_panic=1
BOARD_KERNEL_CMDLINE += ef60_gx_vote.auto_ms=8000 msm.hang_debug=1
BOARD_KERNEL_CMDLINE += ef60_krait_cpufreq.enable=1 ef60_krait_cpufreq.volt=1
BOARD_KERNEL_CMDLINE += ef60_krait_cpufreq.max_khz=2265600 ef60_krait_cpufreq.cx_turbo=1
BOARD_KERNEL_CMDLINE += gpu_sched.sched_policy=2
# No "twrpfastboot=1": the boot loader passes 511 bytes of the command line and the line above is
# already close to it (an extra word would cut off the last parameter). The flag would also be in the
# image that is started from the recovery partition. The command line stays the one of the ROM.
TW_NO_FASTBOOT_BOOT := true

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
# and the recovery installs files into a real /vendor directory of the ramdisk.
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
# Empty on purpose: no text images of the AOSP recovery screen (set automatically for xxhdpi).
TARGET_RECOVERY_UI_SCREEN_WIDTH :=

# Build
ALLOW_MISSING_DEPENDENCIES := true
BUILD_BROKEN_DUP_RULES := true
BUILD_BROKEN_ELF_PREBUILT_PRODUCT_COPY_FILES := true
BUILD_BROKEN_MISSING_REQUIRED_MODULES := true

# TWRP base of OrangeFox
TW_THEME := portrait_hdpi
TW_DEVICE_VERSION := ef60
TW_EXTRA_LANGUAGES := true
TW_DEFAULT_LANGUAGE := en
TW_BRIGHTNESS_PATH := "/sys/class/backlight/fd922800.dsi.0/brightness"
TW_MAX_BRIGHTNESS := 216
TW_DEFAULT_BRIGHTNESS := 108
TW_CUSTOM_CPU_TEMP_PATH := "/sys/class/thermal/thermal_zone5/temp"
TW_CUSTOM_BATTERY_PATH := "/sys/class/power_supply/battery"
TW_FRAMERATE := 60
# The ROM fstab has two lines (ext4, f2fs) for /data; the recovery would keep the last one only and
# mount f2fs with ext4 options. recovery.fstab holds what the recovery needs.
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
# nothing in the recovery links or loads libxml2 (0.8 MB)
TW_EXCLUDE_LIBXML2 := true
# Libraries that libtar needs (TW_INCLUDE_CRYPTO_FBE) and the list of OrangeFox
# (bootable/recovery/prebuilt/Android.mk) does not name: without them recovery does not start.
# mkbootimg.mk checks that every library the ramdisk needs is in it (tools/check-needed.py).
TW_RECOVERY_ADDITIONAL_RELINK_LIBRARY_FILES += \
    $(TARGET_OUT_SHARED_LIBRARIES)/android.hardware.boot-V1-ndk.so \
    $(TARGET_OUT_SHARED_LIBRARIES)/libboot_control_client.so \
    $(TARGET_OUT_SHARED_LIBRARIES)/libsysutils.so
# File based encryption (Adiantum, policy v1) with keystore2
TW_INCLUDE_CRYPTO := true
TW_INCLUDE_CRYPTO_FBE := true
TW_USE_FSCRYPT_POLICY := 1
TARGET_RECOVERY_DEVICE_MODULES += \
    ef60.keymint.recovery \
    ef60.gatekeeper.recovery
RECOVERY_BINARY_SOURCE_FILES += \
    $(TARGET_OUT_EXECUTABLES)/ef60.keymint.recovery \
    $(TARGET_OUT_EXECUTABLES)/ef60.gatekeeper.recovery

# OrangeFox
OF_MAINTAINER := abyssobject
OF_SCREEN_H := 1920
OF_STATUS_H := 72
OF_STATUS_INDENT_LEFT := 48
OF_STATUS_INDENT_RIGHT := 48
OF_CLOCK_POS := 1
# Uses the same paths as TW_CUSTOM_BATTERY_PATH (no health HAL in this recovery)
OF_USE_LEGACY_BATTERY_SERVICES := 1
# No MIUI: Xiaomi-only OTA and boot-image functions do not apply to this phone
OF_DISABLE_MIUI_SPECIFIC_FEATURES := 1
# Never patch the boot image of the ROM on the first start: its fstab keeps file based encryption
# and the image is a QCDT image the patch tools do not know.
OF_DONT_PATCH_ON_FRESH_INSTALLATION := 1
OF_DONT_PATCH_ENCRYPTED_DEVICE := 1
OF_QUICK_BACKUP_LIST := /boot;/data;
# Sold in Korea only (IM-A900S/K/L): UTC+9 as on the (UTC +9) Tokyo, Seoul item of the time zone
# list, instead of the CET default (the clock was 8 hours behind until a zone was chosen)
OF_DEFAULT_TIMEZONE := JST-9;JSTDT

# SELinux stays enforcing: sepolicy/private/recovery.te lists what the recovery needs. The neverallow
# rules of the platform say that the recovery never writes to /data, which is its purpose; they are
# checks of the build for the ROM (CTS), and this tree builds a recovery only.
SYSTEM_EXT_PRIVATE_SEPOLICY_DIRS += $(DEVICE_PATH)/sepolicy/private
SELINUX_IGNORE_NEVERALLOWS := true
