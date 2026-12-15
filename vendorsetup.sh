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
	# the tools of a full OrangeFox (ARM32 builds of vendor/recovery/prebuilt/arm)
	export FOX_USE_BASH_SHELL=1
	export FOX_ASH_IS_BASH=1
	export FOX_USE_NANO_EDITOR=1
	export FOX_USE_TAR_BINARY=1
	export FOX_USE_SED_BINARY=1
	export FOX_USE_GREP_BINARY=1
	export FOX_USE_ZSTD_BINARY=1
	export FOX_USE_LZ4_BINARY=1
	export FOX_USE_XZ_UTILS=1
	export FOX_USE_DATE_BINARY=1
	export FOX_ENABLE_APP_MANAGER=1
	export FOX_USE_UPDATED_MAGISKBOOT=1
fi
