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
| OrangeFox vendor | https://gitlab.com/OrangeFox/vendor/recovery | `main` | 1998cfca (2026-11-12), plus `patches/vendor/recovery` |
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

### Independent rebuild (checked 2026-12-17)

These steps were run from a fresh clone of this branch (f585c87) into a new source directory:
`tools/sync.sh` fetched all 415 projects of the pinned manifest at depth 1, `tools/build.sh`
applied the 73 patches (63 recovery, 7 vold, 1 core, 1 f2fs-tools, 1 vendor/recovery) and built
the image (ramdisk 18709566 bytes). Every project tree is identical to the sources of the release
build, the ramdisk has the same 3988 files, and the image booted on the phone (data decrypted, no
`E:` in the log). The files that differ only carry the build path, the build date, the ELF build
id, and the commit id of the patched `bootable/recovery` in the version string ("dev" in
`fox.cfg`), which git am gives a new committer date.

Two faults of the tree were found this way and fixed: the second `repo init` of `tools/sync.sh`
dropped `--depth=1`, so every project was fetched with its whole history; `tools/sync.sh` and
`tools/build.sh` were not executable.

## Image format

The Pantech boot loader (LK) wants a boot image header v0 with a QCDT device tree block
(`tools/mkqcdtboot.py`), page size 2048, kernel at 0x8000, ramdisk at 0x02000000, tags at
0x01e00000. It loads the ramdisk at 0x02000000 whatever the header says, and the frame buffer with
the boot logo starts at 0x03200000: the compressed ramdisk must not exceed 18 MiB
(`EF60_RAMDISK_MAX_SIZE`, checked by `mkbootimg.mk`). The ramdisk is compressed with zstd level 22 (--ultra),
32 MiB window, long distance matching (`zstd` of external/zstd). The recovery partition is 32 MiB.

## Patches

See the commit message of each patch for the reason. Most come from the ef60 TWRP 14.1 tree
(android_device_pantech_ef60-twrp-linux7) and were applied again on the OrangeFox code; 0026–0028
of bootable/recovery are new for OrangeFox.

| Project | Patch | What |
|---|---|---|
| bootable/recovery | 0001 | Format Data keeps the file system (EXT4/F2FS), F2FS format fixed |
| bootable/recovery | 0002 | libtar: read the stored fscrypt policy with its own version |
| bootable/recovery | 0003 | no full disk encryption path in Decrypt_Data (FBE device) |
| bootable/recovery | 0004 | clock from an offset file in seconds (`TW_RTC_OFFSET_FILE`) |
| bootable/recovery | 0005 | abx: 64 bit values on 32 bit devices |
| bootable/recovery | 0006 | openrecoveryscript: a string that exists for restore |
| bootable/recovery | 0007 | drop the restorecon digests in a factory reset |
| bootable/recovery | 0008 | libtar: extended headers with binary data |
| bootable/recovery | 0009 | keep /data decrypted when it is mounted again |
| bootable/recovery | 0010 | do not lose the log of the recovery |
| bootable/recovery | 0011–0013 | names and digests of subpartitions, restore digest check |
| bootable/recovery | 0014 | purge the encryption keys in Format Data |
| bootable/recovery | 0015 | no fixed delay in Set_Crypto_Type |
| bootable/recovery | 0016 | vibrate through input force feedback (pm8941 vibrator) |
| bootable/recovery | 0017 | keep the command FIFO between the start page and the main page |
| bootable/recovery | 0018 | MTP: adb back when the MTP server dies |
| bootable/recovery | 0019 | do not lose a tap on the same pixel |
| bootable/recovery | 0020–0021 | console redraw and frame wait without spinning |
| bootable/recovery | 0022 | do not lose a twrp command that follows another |
| bootable/recovery | 0023 | ignore the touch screen while the screen is off |
| bootable/recovery | 0024–0025 | MTP free space and storage after an operation |
| bootable/recovery | 0026 | DRM: one plane, no zpos on upstream DRM (mdp5), fbdev if the first commit fails |
| bootable/recovery | 0027 | hold and repeat: no read of an event that was not received |
| bootable/recovery | 0028 | fox FIFO: finish a command in the GUI loop, foxin set up before foxout closes |
| bootable/recovery | 0029 | theme: a font with the Korean and Japanese glyphs |
| bootable/recovery | 0030 | libadbd and libadbd_services are not installed in the recovery (ramdisk size) |
| bootable/recovery | 0031 | theme: wqy-microhei subset, the ramdisk stays under 18 MiB |
| bootable/recovery | 0032 | DRM: no plane commit while the screen is blanked (`Atomic commit failed ret=-22` loop) |
| bootable/recovery | 0033 | the file system of /data after FBE decryption (F2FS shown as ext4, backups named `data.ext4.win`) |
| bootable/recovery | 0034 | `fox restore` verifies the digests unless told not to (the setting was inverted) |
| bootable/recovery | 0035 | `fox internal go` stays on the page it goes to |
| bootable/recovery | 0036 | `fox wipe`: `cache` is /cache, `dalvik` and `internal` as the wipe page |
| bootable/recovery | 0037 | ORS / `fox sideload`: no second install of the closed FUSE package, MTP stopped and restored |
| bootable/recovery | 0038 | a restart of the recovery service keeps the corrected clock (was put back to the build date) |
| bootable/recovery | 0039 | `twrp xset` from a threaded action (file manager checksums hung on "Calculating..."), no lost fox request while an action thread ends |
| bootable/recovery | 0040 | build: the relink packages depend on the files they copy (an incremental build kept old libraries in the ramdisk) |
| bootable/recovery | 0041 | the language of the settings is loaded before the system_readonly page |
| bootable/recovery | 0042 | MTP events from one thread (a large adb push to /sdcard piled up event threads, the MTP server aborted and took adb down) |
| bootable/recovery | 0043 | the output of a twrp command done in the GUI loop (xset, changepage, reloadtheme, dumpstrings) is closed at once: the checksum page waited for `twrp xset` until the action ended |
| bootable/recovery | 0044 | the 10 Korean strings ko_KR.xml lacked (menu groups, Partitions Management, style names, KB) |
| bootable/recovery | 0045 | the title of the Other page uses its translated string |
| bootable/recovery | 0046 | mtp: the declaration of the removed doSendEvent is dropped |
| bootable/recovery | 0047 | fixContexts: each label is looked up with the file's own type (lstat), not an uninitialised `struct stat` |
| bootable/recovery | 0048 | the GUI's input devices are opened close-on-exec: updaters, scripts and the terminal no longer inherit them |
| bootable/recovery | 0049 | an AROMA updater (AromaFM, AROMA installers) gets the display: recovery drops DRM master and stops committing while it runs, takes master back and sets the pipeline up again after it; the DRM fd is close-on-exec. Before, AROMA drew to the fbdev emulation the stopped recovery kept off the screen: AromaFM was a black screen |
| bootable/recovery | 0050 | the keys and touches made in the program that had the display are not acted on by the GUI afterwards (AROMA stops recovery, which then read them all: an odd number of power key presses in AROMA turned the screen off and locked it); the screen timeout does not run meanwhile |
| bootable/recovery | 0051 | `Fox_Property_Set` sets the value without the quotes of a shell command line and uses resetprop by fork/exec for a read-only property that has a value: ro.build.fingerprint, version.release/incremental of the ROM were not set or set with quotes |
| bootable/recovery | 0052 | GUI values put into a theme shell command (`cmd`, `terminalcommand`, `ftls`, `cmdf`) are quoted for the place they are put in, an inserted value is not searched again for `%name%`: the file manager failed on or hit the wrong file for names with `'`, `"`, `$`, `` ` ``, `\`, `%`; batch commands are built with `%%name%%`, no 1024 byte buffer |
| bootable/recovery | 0053 | orscmd (`twrp`): a command over 1023 bytes is refused with a message instead of overflowing the buffer |
| bootable/recovery | 0054 | file names quoted for the shell in the sparse image flash, pigz -l and openaes; a failed simg2img is reported as a failed flash |
| bootable/recovery | 0055 | the console lines of a file manager action and of the post-restore encryption warning end with a newline (the next message was appended to them) |
| bootable/recovery | 0056 | theme: inputs and underlines that start at `col1_x_caption` end inside the screen (`input_caption_w`, `input_caption_backup_w`): the end of a long name while renaming and of SHA-256/SHA-512 on the checksum page could not be seen |
| bootable/recovery | 0057 | a file name without a dot has no extension (`TWFunc::File_Extension`): a text file named `zz` opened the "Unpack archive" page, files named `zip` or `img` the install or flash page, with the icon of that type |
| bootable/recovery | 0058 | theme: the access, modify and change times of the file Information page are read with `stat -c`; the busybox `ls -e` it used is refused by the toybox of fox_16.0 and the values were empty |
| bootable/recovery | 0059 | Fix Contexts keeps the MLS level Android 16 gives the files in `/data/media` (the per-app categories such as `c218,c256` were removed): a file is relabeled only when its type differs, failures are counted and reported, a failed `selabel_open` is an error |
| bootable/recovery | 0060 | vfat is mounted with `utf8`, as vold does: the kernel default is `iso8859-1` and Korean names on a FAT card showed as `??` and could not be opened |
| bootable/recovery | 0061 | minuitwrp: a character the theme font lacks is drawn with `wqy-microhei.ttf` from the same folder (Korean file names were blank in the file manager) |
| bootable/recovery | 0062 | the ORS and fox command FIFOs and the screen stream writer are opened close-on-exec: the FUSE daemon of `mount.ntfs` kept `orsout` open and `twrp mount` of an NTFS card never returned |
| bootable/recovery | 0063 | a partition with no block device (card or stick taken out) is not mounted: the mount helper of its last file system ran on the missing node at each partition update (`ntfs-3g: Failed to access volume`) |
| vendor/recovery | 0001 | foxstart.sh `get_ROM`: the incremental and release versions are read again for each ROM property file (`ttmp3` typo, a stale value from the previous file) |
| system/vold | 0001–0007 | FBE decryption in the recovery: password token, directories, no user 0 bind mount or keys, keystore2 wait, binder threads, no locksettings.db |
| system/core | 0001 | init: reboot to recovery without a misc partition |
| external/f2fs-tools | 0001 | mkfs.f2fs: discard in steps, no secure discard |

## SELinux

The recovery is enforcing. `sepolicy/private` adds what this device needs: `recovery.te` (the
recovery domain), `file.te`, `genfs_contexts` (the battery and charger power supplies are
`sysfs_batteryinfo`, read by `charger -r`) and `charger.te` (`charger -r` runs the health loop and
arms a CLOCK_BOOTTIME_ALARM timer, as hal_health_server does).

One denial stays and is harmless: `firmware_load` for the kernel when the msm DRM driver asks for
the Adreno firmware (`qcom/a330_pm4.fw`). The recovery draws through KMS only and ships no GPU
firmware; the request fails with ENOENT first and the Android policy does not define this newer
kernel permission.

## Boot device link

`recovery/root/init.recovery.ef60.rc` links `/dev/block/bootdevice` to
`/dev/block/platform/${ro.boot.boot_devices}`. OrangeFox (`foxstart.sh`) mounts the system from
`/dev/block/bootdevice/by-name/system` to identify the ROM; a Qualcomm init makes that link from
`androidboot.bootdevice`, which the mainline kernel command line of ef60 does not have.

## Install

The build writes `OrangeFox-R12.0_linux7-Unofficial-ef60.img` and `.zip` to
`out/target/product/ef60/`. The recovery partition is 32 MiB; the image is a boot image v0 with a
QCDT (`--dt`), the ramdisk must stay at or under 18874368 bytes (the bootloader loads it into a
fixed window).

1. Keep a copy of the recovery that is installed now:
   `adb shell dd if=/dev/block/by-name/recovery of=/sdcard/recovery-old.img`.
2. Try the image from RAM first, nothing is written: `fastboot boot OrangeFox-...img`.
3. Install from the running OrangeFox (or any recovery): put the OrangeFox ZIP on the internal
   storage (not in /tmp) and install it from the Files page, or `twrp install /sdcard/....zip`.
   The ZIP writes only the recovery partition, puts the Fox files (Magisk, addons) in
   `/sdcard/Fox/FoxFiles`, resets the Fox settings and reboots to the recovery.
   `fastboot flash recovery OrangeFox-...img` writes the same partition.

Lunaris does not write the recovery partition back: `install-recovery.sh` is on the system
partition but no init service runs it, and `persist.vendor.recovery_update` is false.

The OrangeFox ZIP is signed with the AOSP test key. The recovery trusts three keys
(`PRODUCT_EXTRA_RECOVERY_KEYS`: the ef60 release key, LineageOS, the test key), so ZIP signature
verification accepts the OrangeFox ZIP and the Lunaris ROM ZIP.

## Tested on the device (2026-12-16)

RAM boot first, then the recovery partition written by the OrangeFox ZIP (read back, SHA-256 equal
to the image). Display, touch, keys, brightness and screen timeout (no failed commit while blanked),
battery and temperature, ADB, MTP (with a 1.1 GB adb push at the same time), sideload, ZIP install
with and without signature verification (unsigned ZIP refused), Lunaris ROM update from the
recovery (data, accounts, apps and Google apps kept, Android boots), wipe cache (F2FS kept),
backup and restore with digests (a damaged backup is refused), file manager (copy, rename,
permissions, delete, checksums), terminal, log copy, Korean UI, clock, reboot to system, recovery
and bootloader. Format data, factory reset, file system change (EXT4/F2FS), repair and resize ran
on loop images only, never on the real /data.

microSD and OTG paths (2026-12-17) with a card image on a loop device given the nodes of a card
(`mmcblk1`, `mmcblk1p1`) or a USB stick (`sda`, `sda1`): mount (vfat, exFAT, EXT4, F2FS, NTFS),
Korean file names, file system change in the GUI through all of them, repair (fsck.fat,
fsck.exfat), backup to the card and to the stick with digests, the MTP storage added, taking the
card out. Fix Contexts on the real /data (only the files with a wrong type relabeled).

Not tested: a real microSD card and a real OTG device (card detect, USB host switch and VBUS),
vibration strength (tests kept silent), unplugging the cable, use over many hours, scripts other
than Latin, Hangul and CJK, Magisk and Fox addons.
