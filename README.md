# TWRP for the Pantech VEGA Secret UP (ef60), mainline Linux 7.x

Device tree for TWRP on the IM-A900S, IM-A900K and IM-A900L (MSM8974, arm32). It is for the
LineageOS 23.2 (Android 16) ROM of the device and uses the mainline kernel of that ROM.

**Status:** installed in the recovery partition of an IM-A900L and started from it. Some functions were not
tested. See [Test results](#test-results) before you use it.

| | |
|---|---|
| TWRP | 3.7.1_14, TeamWin `android-14.1`, commit `426b747737e7ce9e9e17da5b4d2ba883f296aec7` |
| Base | minimal manifest `twrp-14.1`, AOSP `android-14.0.0_r67` |
| Product | `twrp_ef60-ap2a-eng` |
| Kernel | prebuilt of the ROM; `prebuilt/VERSION` names the source commit |
| Image | boot header v0 with a QCDT block, at most 32 MiB |

## Build

```
git clone <this repository> tree
tree/tools/sync.sh ~/twrp14
mkdir -p ~/twrp14/device/pantech && cp -a tree ~/twrp14/device/pantech/ef60
JOBS=4 ~/twrp14/device/pantech/ef60/tools/build.sh ~/twrp14
```

The result is `out/target/product/ef60/recovery.img`. `sync.sh` uses the fixed revisions of
`manifest/twrp-14.1-pinned.xml`; `build.sh` applies the patches first.
A second build in a separate directory with an empty `out`, from the same pinned sources (657 projects),
has the same 3628 files. Three of them differ: `prop.default` (build time), `system/bin/recovery` (it
contains the commit id of the patched sources, which moves strings) and the list of checksums.
`sync.sh` was not tested with a download into an empty directory.

`tools/mkzip.sh <source directory> <recovery.img> <output.zip>` packs the image into a zip for TWRP or
the Lineage Recovery. It is signed with the public AOSP test key.

## Patches

| Project | Patch | Purpose |
|---|---|---|
| bootable/recovery | 0001 | Format Data keeps the file system in use (EXT4 or F2FS) |
| | 0002 | names of the AIDL libraries in Android 14 |
| | 0003 | fscrypt policies in backups |
| | 0004 | build the decryption with the vold of Android 14 |
| | 0005 | set the clock from the offset file of the ROM (`TW_RTC_OFFSET_FILE`) |
| | 0006 | vibrator through input force feedback |
| | 0007 | no crash when something is drawn while the screen is off |
| | 0008 | keep the command FIFO between the start page and the main page |
| | 0009 | restore adb when the MTP server dies |
| | 0010 | convert the binary XML files of Android on a 32 bit device |
| | 0011 | title of a restore started from the command line |
| | 0012 | a tap on the same pixel as the last one is not lost |
| | 0013 | no endless redraw of pages with a console (one CPU core, heat) |
| | 0014 | the user interface sleeps between two frames |
| | 0015 | a factory reset drops the restorecon digests, so that Android labels new directories |
| | 0016 | restore of an encrypted /data: extended headers of libtar with binary data |
| | 0017 | add the encryption keys again when /data is mounted again |
| | 0018 | do not lose a `twrp` command that follows another one |
| | 0019 | ignore the touchscreen while the screen is off |
| | 0020 | keep the log after a reboot (`/cache/recovery/last_log.gz`) |
| | 0021 | MTP: tell the PC when the free space changes, no wrong size for a missing path |
| | 0022 | MTP: add the storage again after an operation that unmounted it |
| | 0023 | right name in the log after the restore of a partition group |
| | 0024 | restore: verify the digest of every file of a partition group, not only the first |
| | 0025 | `twrp restore`: verify the digest unless the option M is given |
| | 0026 | Format Data: purge the encryption keys |
| | 0027 | no fixed delays in the decryption |
| external/f2fs-tools | 0001 | fast discard in steps: a format took minutes and the kernel rebooted |
| external/zstd | 0001 | visibility for `tools/zstd`, which compresses the ramdisk |
| system/core | 0001 | reboot to recovery without a misc partition |
| system/vold | 0001 | AIDL Gatekeeper, zero padding of the default password |
| | 0002 | read the Soong variables of TWRP |
| | 0003 | create the directories that init creates (needed after a factory reset), with their SELinux labels |
| | 0004 | no bind mount below /data: it blocked the format and doubled the app data in backups |
| | 0005 | remember the installed keys for 0017 of bootable/recovery |
| | 0006 | wait for keystore2 |
| | 0007 | never create encryption keys: that broke a /data whose first boot was interrupted |
| | 0008 | continue as soon as keystore2 is ready |
| | 0009 | do not create `/data/system/locksettings.db`: Android did not boot with the empty file |
| vendor/twrp | 0001 | export `TW_USE_FSCRYPT_POLICY` to Soong |

vold 0002 and vendor/twrp 0001 belong together. Without them libvold writes a 24 byte (v2) policy
into the 12 byte (v1) structure of libtar, and file backups abort with a corrupted heap.

## Security

- SELinux is enforcing. `sepolicy/private/recovery.te` lists what TWRP needs.
  `SELINUX_IGNORE_NEVERALLOWS` is set, because the platform forbids a recovery to write to /data.
- /data uses file based encryption (Adiantum, policy v1). It is decrypted with keystore2, a software
  KeyMint and a software Gatekeeper. This was tested without a screen lock only.
- Zip signature verification accepts the AOSP test key, the LineageOS key and the release key of the
  ef60 ROM. `security/ef60-releasekey.x509.pem` is the public certificate, not the key.

## Partitions

/data is the partition named `Data` (mmcblk0p28). `userdata` (mmcblk0p27) is not used by the ROM. It is
not offered by TWRP, and neither are persist, modem, fsg and the boot loader.

"IMEI / Serial (EFS)" (rawdata, modemst1, modemst2) and "Phone Info" (phoneinfo) can only be backed up and
restored. They belong to one phone: never restore them on another one, and do not publish the backup. They
are not selected by default for a backup, but **a restore selects everything that the backup contains**:
clear them unless the IMEI is lost. The boot loader writes one 4 KiB block of rawdata at every boot, so two backups of it
are never identical. Check "Enable Digest Verification" when you restore them. The serial number that adb shows is the one of the eMMC chip; it is in no
partition and cannot be lost.

After Format Data TWRP does not create /data/media: the ROM has to create it, with its encryption policy.

TWRP clears the read-only flag of **all** block devices, SD card included, when it starts and around
installations (`Unlock_Block_Partitions()`). `blockdev --setro` does not protect a device from it.

## Start

The boot loader loads the ramdisk at 0x02000000 and ignores the address in the header. Its logo is on the
screen from 0x03200000, so the ramdisk may have 18 MiB at most; the build fails if it is larger. A larger
one is written over the picture and shows up as garbage before TWRP starts.

The ramdisk is compressed with zstd: the kernel shows nothing until it is unpacked, which takes until 2.7 s
after the start of the kernel (15.5 s with lzma). The start page appears at 6.3 s and the main page at 9.8 s.
The command line, with the voltage, GPU and clock parameters, is the one of the ROM.

## Test results

Tested on an IM-A900L. "Image files" means loop devices in RAM in place of the real partitions: the
/data of the test phone holds user data and was never wiped, formatted or restored.

| Function | Result |
|---|---|
| Display, official interface, brightness, screen off and on | works |
| Decryption of /data, no screen lock | works |
| ADB, MTP with Windows | works; a 20 MB file is identical after a copy in both directions |
| Size and free space in Windows (MTP) | equal to the file system, also after writing, deleting and mounting again |
| Clock, battery level, CPU temperature, screenshot | works |
| `twrp` commands while the screen is off, 40 commands in a row | works |
| Touches while the screen is off | ignored, as intended |
| Compressed backup of Boot and Cache, with digests | works; Boot is identical to the partition |
| ADB while the recovery process is stopped or restarts | works |
| Backup and restore of Data and Cache, EXT4 and F2FS (all 4 combinations, image files) | works; contents, modes, owners, labels and links are identical |
| Backup and restore of Boot (image file) | works |
| Wipe Cache, Factory Reset, Format Data (all 4 combinations, image files) | works; the file system in use is kept |
| EXT4/F2FS change (both directions) and repair from the menu, Data and Cache (image files) | works |
| Backup, factory reset, restore and format of an encrypted Data (image file) | works; 124 entries identical, readable after the restore |
| Zip installation | a correctly signed zip is installed; unsigned, modified and foreign ones are refused |
| Image installation, Boot and Recovery (image files) | works |
| Sideload of the ROM zip (image files) | works; the signature is checked and the file system in use is kept |
| Backup and restore of "IMEI / Serial (EFS)" and "Phone Info" | backup of the real data works; restore works on copies (identical), it was not written to the real partitions |
| Damaged backup | refused, the existing data is kept, if "Enable Digest Verification" is checked on the restore page (it is not by default, as in every TWRP) |
| File manager, terminal, log copy, language | works |
| Start from the recovery partition | works |
| Reboot menu: System, Recovery, Bootloader | works |
| Settings after a restart | kept |
| Log after a restart (`/cache/recovery/last_log.gz`) | kept, also after Android was started |
| Discard of 2 GB on the eMMC as in Format Data, with writes to /cache at the same time | the longest write waits 0.24 s; with the secure discard of before 14.75 s for 256 MB (the kernel reboots at 15 s) |
| Format Data of the real /data with the fixed image | not tested |
| /data whose first boot was interrupted (image file) | TWRP creates no encryption keys and no files in /data/system |
| Android after TWRP decrypted /data | starts |
| Power Off | not verified; with a cable connected the boot loader is expected to start the charging mode |
| First start of Android after Factory Reset or Format Data | not tested |
| Decryption with PIN, pattern or password | not tested |
| USB OTG, vibrator, multi-touch | not tested |

### Known issues

- A /data that an older build of this TWRP (before patches 0007 and 0009 of system/vold) opened before Android
  had finished its first boot does not start Android: the keys in `/data/misc/vold/user_keys` are not usable
  by Android, and `/data/system/locksettings.db` is empty and owned by root. Format Data with the current
  build, then start Android. The current build does neither.
- Files that are copied to the internal storage between Format Data and the first start of Android are
  deleted by Android, which creates this directory with its encryption. A zip can be installed from there before.

- A 32 GB microSD card was damaged during the tests (unreadable sectors in both FATs) after about 6 GB
  were written to it. It is not known whether the card, the contacts or the driver of the SD host is
  the cause. Do not rely on microSD for a backup until this is clear.

## Sources

- https://github.com/minimal-manifest-twrp/platform_manifest_twrp_aosp (`twrp-14.1`)
- https://github.com/TeamWin/android_bootable_recovery (`android-14.1`)
- https://github.com/abyssobject/android_device_pantech_ef60 (`lineage-23.2/7.x`)
- https://github.com/abyssobject/device_pantech_msm8974-common (`lineage-23.2/7.x`)
- https://github.com/abyssobject/android_kernel_pantech_ef60 (`lineage-23.2-7.x`)
