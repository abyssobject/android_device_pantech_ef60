#
# OrangeFox build settings for ef60 (read by build/envsetup.sh)
#
FDEVICE="ef60"

if [ "$FOX_BUILD_DEVICE" = "$FDEVICE" ] || [ "$1" = "$FDEVICE" ]; then
	export FOX_BUILD_DEVICE="$FDEVICE"
	export FOX_VARIANT="linux7"
	export FOX_BUILD_TYPE="Unofficial"
	export OF_MAINTAINER="abyssobject"
	export FOX_TARGET_DEVICES="ef60,ef60s,ef61k,ef62l"
	# Tools the OrangeFox UI uses (ARM32 builds of vendor/recovery/prebuilt/arm): bash for the
	# terminal and the scripts, xz/lzma for "extract" of the file manager.
	# Not included, all off by default in OrangeFox, because the ramdisk may not exceed 18 MiB
	# (README, "Image format"): the GNU tar, sed, grep and date and the zstd and lz4 programs (the UI
	# does not use them, toybox has tar, sed, grep and date) and FOX_ENABLE_APP_MANAGER: it only
	# adds aapt (0.6 MB compressed), which nothing of the fox_16.0 recovery runs (no app manager
	# page in its theme).
	export FOX_USE_BASH_SHELL=1
	export FOX_ASH_IS_BASH=1
	export FOX_USE_XZ_UTILS=1
	export FOX_USE_UPDATED_MAGISKBOOT=1
fi
