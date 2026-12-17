# device/pantech/ef60 — VEGA Secret UP on RisingOS Revived (Android 17) + mainline Linux 7.3

Android device tree for the Pantech VEGA Secret UP (IM-A900S/K/L, MSM8974) on a mainline kernel.
What is not tied to this board - boot image format, graphics, codecs, radio, GNSS, Wi-Fi, Bluetooth,
USB gadget, key store, thermal, fingerprint, the platform part of init and SELinux, and most of the
platform patches - is in `device/pantech/msm8974-common`, which this tree needs.
Unlike the downstream trees (sky-vega-dev-team device_pantech_msm8974-common), it uses neither the
msm-3.4 kernel nor the KGSL/QMI proprietary userspace:

| Area | Stack |
|---|---|
| Kernel | Linux 7.3.6 + ef60 patches (`kernel/pantech/ef60`, prebuilt zImage + QCDT dt.img in its `prebuilt/`) |
| Graphics | DRM/MSM (Adreno 330) + Mesa freedreno + minigbm + drm_hwcomposer |
| Video codecs | Venus (V4L2 stateful) + v4l2_codec2 |
| Camera | CAMSS + IMX135 / S5K6B2YX sensor drivers, camera HAL in `camera/` |
| Audio | QDSP6 (APR/AFE/ASM, q6voice) + WCD9320 |
| Wi-Fi / BT | wcn36xx (nl80211) / btqcomsmd + AOSP BT HAL |
| Modem helpers | qrtr-ns, rmtfs, tqftpserv, pd-mapper; RIL in `radio/` of the common tree |
| Keystore | software KeyMint / Gatekeeper |
| Memory | zRAM (lz4) + PSI lmkd |

Layout derived from sky-vega-dev-team/android_device_pantech_ef71 @ lineage-21.0-7.3 (dd47d4c).

## Repositories

| Path | Contents |
|---|---|
| `device/pantech/ef60` | this tree: what belongs to the ef60 board (audio, camera, sensors, lights, charging, touch, display settings, partitions, kernel command line) |
| `device/pantech/msm8974-common` | the MSM8974 platform part, included by `BoardConfig.mk` and `device.mk` |
| `kernel/pantech/ef60` | Linux 7.3 source (branch `ef60-l7-audio`); `prebuilt/`: zImage + dt.img that the ROM packs, `build-kernel.sh`, `VERSION` (source commit, hashes) |
| `vendor/pantech/ef60` | firmware and the fingerprint matcher; origin of each file in its `proprietary-files.txt` |

## Building

1. RisingOS Revived Android 17 source (branch `seventeen`: android-17.0.0_r1 + lineage-24.0):

       repo init -u https://github.com/RisingOS-Revived/android -b seventeen --git-lfs
       repo sync

2. Extra projects: put this in `.repo/local_manifests/ef60.xml`, then `repo sync` again
   (branch `rising-17` of the three ef60 trees; the kernel is used as its prebuilt zImage + dt.img):

       <manifest>
         <remote name="ef60gh" fetch="https://github.com/abyssobject" />
         <remote name="linux-msm" fetch="https://github.com/linux-msm" />
         <project path="device/pantech/ef60" name="android_device_pantech_ef60" remote="ef60gh" revision="refs/heads/rising-17" />
         <project path="device/pantech/msm8974-common" name="device_pantech_msm8974-common" remote="ef60gh" revision="refs/heads/rising-17" />
         <project path="kernel/pantech/ef60" name="android_kernel_pantech_ef60" remote="ef60gh" revision="refs/heads/Lunaris-AOSP-3.14/7.x" />
         <project path="vendor/pantech/ef60" name="android_vendor_pantech_ef60" remote="ef60gh" revision="refs/heads/rising-17" />
         <project path="external/mesa" name="LineageOS/android_external_mesa" remote="github" revision="refs/heads/lineage-24.0" />
         <project path="external/linux-msm/qrtr" name="qrtr" remote="linux-msm" revision="refs/heads/master" />
         <project path="external/linux-msm/rmtfs" name="rmtfs" remote="linux-msm" revision="refs/heads/master" />
         <project path="external/linux-msm/tqftpserv" name="tqftpserv" remote="linux-msm" revision="refs/heads/master" />
         <project path="external/linux-msm/pd-mapper" name="pd-mapper" remote="linux-msm" revision="refs/heads/master" />
       </manifest>

3. Changes to the platform projects (`patches/<project path>/NNNN-*.patch`, mail format; each one
   says why it is needed; regenerated on Android 17, see the commit "patches: port the platform
   patches to Android 17" for the ones rewritten or dropped):

       device/pantech/ef60/patches/apply-patches.sh --apply

   This applies the patches of `device/pantech/msm8974-common` first, then those of this tree.
   Without `--apply` the script only reports which patches are applied. Run it again after each
   `repo sync` (sync resets the projects).

4. Build:

       source build/envsetup.sh
       lunch lineage_ef60-cp2a-userdebug      # or: riseup ef60 userdebug
       m bacon                                # or: rise b

   Output: `out/target/product/ef60/RisingOS-*-ef60*.zip` (VANILLA: `WITH_GMS := false`). The zip
   does not contain a recovery image; the recovery is installed separately.

## Storage layout (/data)

The 16 GB unit (IM-A900S) has two data partitions in its GPT: `userdata` (mmcblk0p27, 2986 MiB)
and `Data` (mmcblk0p28, 8226 MiB). On the development unit `Data` held an NTFS volume left from a
Windows 10 Mobile image (no MainOS partition, so nothing could boot it). This build mounts
**`Data` as /data** (`rootdir/etc/fstab.ef60`); `userdata` is not used. The partition table is
not changed.

- Clean install: formatting /data in recovery formats `Data` and erases whatever it holds. Back
  it up first (full image, e.g. `adb exec-out` per chunk with hash comparison).
- Updating from an earlier build of this port that used `userdata` (before 2026-12-06): the
  existing /data has to be copied to `Data` before the first boot of this build, with /data
  unmounted (block copy of mmcblk0p27 to mmcblk0p28, `e2fsck -f`, `resize2fs`). Booting this build
  without that gives an unmountable /data; reinstalling the earlier build boots the untouched
  `userdata` again.
- Other storage variants (e.g. a 32 GB unit whose GPT has no `Data` partition) are not covered:
  check `ls /dev/block/by-name` before installing.

## Kernel

The ROM build packs the prebuilt kernel (`mkbootimg.mk` of the common tree: header v0 image with the QCDT block the
Pantech LK expects, made by `tools/mkqcdtboot.py`). To rebuild the prebuilt from source:

    kernel/pantech/ef60/prebuilt/build-kernel.sh

It merges `qcom_defconfig` + `ef60_android.config` + `ef60_size.config` + `ef60_audio.config`,
builds the zImage and `qcom-msm8974-pantech-ef60-cam.dtb`, checks the size limit of the LK load
layout and writes zImage + dt.img (`mkqcdt.py`) into `kernel/pantech/ef60/prebuilt`.
The kernel command line comes from `BoardConfig.mk`; the LK passes only 512 bytes of it.

## Display refresh rate

The panel driver offers two modes: the stock 60 Hz one (preferred: boot, recovery, charger and the
default after a factory reset) and 75 Hz, the same picture timing with a 179.49 MHz pixel clock
(the D-PHY timing table of the device tree is scaled with the link rate). Settings > Display >
"Minimum refresh rate" (LineageOS, shown by `config_show_min_refresh_rate_switch`) chooses between
them. For Android to switch, both modes have to be in one config group
(`ro.vendor.hwc.drm.use_config_groups=1`, drm_hwcomposer patch 0003). A switch is a full modeset
(the screen is black for about half a second), so there is no content-driven switching: the
rate stays where the setting put it, and battery saver falls back to 60 Hz through the framework's
own vote. The frame rate range of an app does not cause a switch either: `config_defaultRefreshRateSwitchingType` is 3 (render frame
rate only, frameworks/base patch 0009), otherwise opening a camera at 75 Hz would go to 60 Hz. `panel_pantech_ef60_r63311.max_hz=60` on the kernel command line removes the 75 Hz mode.
drm_hwcomposer patch 0004 does that modeset directly and waits for it long enough.

The MDP core clock is 240 MHz and goes up to 266.67 or 320 MHz (`mdp_opp_table` in the kernel device
tree) only while a plane needs it: a video scaled down vertically at 75 Hz. The state file of the DRM
debugfs shows the rate each CRTC needs as `core_clk_rate`.

## Static overlays

`overlay-static/` is merged at build time (not an RRO, see `device.mk`), for resources an RRO
cannot replace safely. The SystemUI keyguard bouncer layouts there are the SystemUI files without
the MotionLayout scene (`androidprv:layoutDescription`): with a scene MotionLayout re-solves both
constraint sets on every measure (five solver runs per measure of the PIN pad), which made the
bouncer stutter when it appears. Without a scene it lays out like a ConstraintLayout; ef60 has no
fold postures and the keyguard does not rotate. Regenerate the files after a SystemUI update.
