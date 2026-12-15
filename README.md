# OrangeFox Recovery for Pantech VEGA Secret UP (ef60) on mainline Linux 7

Device tree to build [OrangeFox Recovery](https://gitlab.com/OrangeFox) for the Pantech VEGA Secret UP
(IM-A900S/K/L, codename ef60, Qualcomm MSM8974, ARM32, 2 GB, 1080×1920) that runs the
Lunaris AOSP 3.14 (Android 16) ROM with the mainline Linux 7.3.6 kernel and the upstream DRM/MSM
display driver.

## Sources

| What | Where | Branch | Commit |
|---|---|---|---|
| OrangeFox manifest | https://gitlab.com/OrangeFox/Manifest.git | `fox_16.0` | 57c0eb5f (2026-11-28) |
| AOSP base | android.googlesource.com | `android-16.0.0_r1` | (manifest) |
| OrangeFox recovery | https://gitlab.com/OrangeFox/bootable/Recovery | `fox_16.0` | 39d5a53 (2026-12-11) |
| OrangeFox vendor | https://gitlab.com/OrangeFox/vendor/recovery | `main` | 1998cfca (2026-11-12) |
| OrangeFox system/vold | https://gitlab.com/OrangeFox/system/vold | `fox_16.0` | 2e185f26 |
| OrangeFox system/core | https://gitlab.com/OrangeFox/system/core | `fox_16.0` | 566bd814 |
| Kernel (prebuilt) | https://github.com/abyssobject/android_kernel_pantech_ef60 | `Lunaris-AOSP-3.14/7.x` | cdf26558 (same source as 1d71d34b0, `prebuilt/VERSION`) |

`manifest/fox_16.0-pinned.xml` has every project at the revision this tree was built and tested
with (`repo manifest -r`).

The kernel is the prebuilt of the ROM (`prebuilt/zImage`, `prebuilt/dt.img`), built from the
commit in `prebuilt/VERSION`. It is not rebuilt here.

## Build

A Linux machine with the usual AOSP build packages, `repo`, about 120 GB of free space.

```sh
tools/sync.sh ~/fox                      # sources at the pinned revisions
mkdir -p ~/fox/device/pantech
cp -r . ~/fox/device/pantech/ef60        # or a link
tools/build.sh ~/fox                     # applies patches/, builds the recovery
```

`tools/build.sh` runs `tools/apply-patches.sh` (git am of `patches/<project>/*.patch`, skips the
ones already applied), then:

```sh
source build/envsetup.sh
export FOX_BUILD_DEVICE=ef60 ALLOW_MISSING_DEPENDENCIES=true
lunch twrp_ef60-bp2a-eng
m recoveryimage
```

The result is `out/target/product/ef60/recovery.img` and the OrangeFox installer zip next to it.

## Image format

The Pantech boot loader (LK) wants a boot image header v0 with a QCDT device tree block
(`tools/mkqcdtboot.py`), page size 2048, kernel at 0x8000, ramdisk at 0x02000000, tags at
0x01e00000. It loads the ramdisk at 0x02000000 whatever the header says, and the frame buffer with
the boot logo starts at 0x03200000: the compressed ramdisk must not exceed 18 MiB
(`EF60_RAMDISK_MAX_SIZE`, checked by `mkbootimg.mk`). The ramdisk is compressed with zstd level 19,
32 MiB window, long distance matching (`zstd` of external/zstd). The recovery partition is 32 MiB.

## Patches

See the commit message of each patch for the reason.

<!-- table filled in after the hardware tests -->

## Install

<!-- filled in after the hardware tests -->
