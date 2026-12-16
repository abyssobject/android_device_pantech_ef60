#
# Copyright (C) 2026 The LineageOS Project
# SPDX-License-Identifier: Apache-2.0
#
# Boot / recovery images for the Pantech (CAF) LK: an AOSP header-v0 image with the QCDT
# device-tree block appended and its size stored in the CAF dt_size header slot. AOSP mkbootimg
# can no longer do that, so the image is built without the DT and then converted by
# tools/mkqcdtboot.py. The kernel and dt.img are the prebuilts in device/pantech/ef60-kernel
# (taken from a verified release boot image by scripts/sync_prebuilt_kernel.sh).

EF60_QCDT_TOOL := device/pantech/ef60/tools/mkqcdtboot.py
EF60_DT_IMAGE := device/pantech/ef60/prebuilt/dt.img

# The kernel must be a prerequisite: INTERNAL_BOOTIMAGE_FILES does not name it. Without it the
# image could be packed before the new prebuilt kernel was copied to $(PRODUCT_OUT)/kernel
# (2026-12-03: boot.img 15:40:54.87 with the previous kernel, kernel copied 15:40:55.08).
$(INSTALLED_BOOTIMAGE_TARGET): $(MKBOOTIMG) $(call bootimage-to-kernel,$(INSTALLED_BOOTIMAGE_TARGET)) $(INTERNAL_BOOTIMAGE_FILES) $(EF60_DT_IMAGE) $(EF60_QCDT_TOOL)
	$(call pretty,"Target boot image (QCDT): $@")
	$(MKBOOTIMG) --kernel $(call bootimage-to-kernel,$@) $(INTERNAL_BOOTIMAGE_ARGS) $(INTERNAL_MKBOOTIMG_VERSION_ARGS) $(BOARD_MKBOOTIMG_ARGS) --output $@.nodt
	prebuilts/build-tools/path/linux-x86/python3 $(EF60_QCDT_TOOL) $@.nodt $(EF60_DT_IMAGE) $@
	rm -f $@.nodt
	$(call assert-max-image-size,$@,$(BOARD_BOOTIMAGE_PARTITION_SIZE))

# The build system can only do gzip (too large for the partition), lz4 (larger) and lzma. The kernel
# needs 14 s to unpack lzma, and shows nothing until it is done: the display driver waits for it.
# zstd of external/zstd (host module "zstd"): level 22 (--ultra) with a 32 MiB window (--long=25, it
# also caps the window of level 22) and long distance matching. The kernel allocates the window with
# vmalloc() and frees it after unpacking (32 MB of the 240 MB vmalloc area); the level does not
# change the unpacking time. The checksum is on by default.
EF60_ZSTD := $(HOST_OUT_EXECUTABLES)/zstd
EF60_RECOVERY_RAMDISK := $(PRODUCT_OUT)/ramdisk-recovery.zst
EF60_CPIOSTRIP := device/pantech/ef60/tools/cpiostrip.py
EF60_CHECK_NEEDED := device/pantech/ef60/tools/check-needed.py
$(EF60_RECOVERY_RAMDISK): $(recovery_uncompressed_ramdisk) $(EF60_ZSTD) $(EF60_CPIOSTRIP) $(EF60_CHECK_NEEDED)
	prebuilts/build-tools/path/linux-x86/python3 $(EF60_CPIOSTRIP) $(LLVM_STRIP) $< $@.cpio
	prebuilts/build-tools/path/linux-x86/python3 $(EF60_CHECK_NEEDED) $@.cpio || { rm -f $@.cpio; exit 1; }
	$(EF60_ZSTD) -q -f --ultra -22 --long=25 --single-thread $@.cpio -o $@
	rm -f $@.cpio
	$(call assert-max-image-size,$@,$(EF60_RAMDISK_MAX_SIZE))

$(INSTALLED_RECOVERYIMAGE_TARGET): $(MKBOOTIMG) $(filter-out $(recovery_ramdisk),$(recoveryimage-deps)) $(EF60_RECOVERY_RAMDISK) $(EF60_DT_IMAGE) $(EF60_QCDT_TOOL)
	$(call pretty,"Target recovery image (QCDT): $@")
	$(MKBOOTIMG) $(patsubst $(recovery_ramdisk),$(EF60_RECOVERY_RAMDISK),$(INTERNAL_RECOVERYIMAGE_ARGS)) $(INTERNAL_MKBOOTIMG_VERSION_ARGS) $(BOARD_MKBOOTIMG_ARGS) --output $@.nodt
	prebuilts/build-tools/path/linux-x86/python3 $(EF60_QCDT_TOOL) $@.nodt $(EF60_DT_IMAGE) $@
	rm -f $@.nodt
	$(call assert-max-image-size,$@,$(BOARD_RECOVERYIMAGE_PARTITION_SIZE))
