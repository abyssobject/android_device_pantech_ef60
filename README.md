# device/pantech/ef60 — VEGA Secret UP on LineageOS 23.2 + mainline Linux 7.x

Mainline-kernel Android tree for the Pantech VEGA Secret UP (IM-A900S/K/L).
Unlike the downstream trees (sky-vega-dev-team device_pantech_msm8974-common), it does not use the
msm-3.4 kernel or the KGSL/QMI proprietary blobs:

| Area | Stack |
|---|---|
| Kernel | Linux v7.3.6 + ef60 DTS + R63311 panel (prebuilt from `../ef60-kernel/`, QCDT dt.img) |
| Graphics | DRM/MSM (Adreno 330) + Mesa freedreno + minigbm + drm_hwcomposer |
| Wi-Fi / BT | wcn36xx (nl80211, no vendor HAL) / btqcomsmd + AOSP BT HAL |
| Modem helpers | qrtr-ns, rmtfs, tqftpserv, pd-mapper |
| Keystore | software KeyMint / Gatekeeper |
| Memory | zRAM 2048 MB (lz4) + PSI lmkd |

Layout derived from sky-vega-dev-team/android_device_pantech_ef71 @ lineage-21.0-7.3 (dd47d4c).
Not working yet (no upstream drivers): internal audio (WCD9320), camera, HW video codecs, RIL.
