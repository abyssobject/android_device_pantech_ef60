#!/bin/bash
# Builds recovery.img. This tree must be at <source directory>/device/pantech/ef60.
# usage: tools/build.sh <source directory>      (JOBS=4 for a machine with 12 GB of memory)
set -eo pipefail
TOP=$(cd "${1:?usage: $0 <source directory>}" && pwd)
[ -f "$TOP/device/pantech/ef60/BoardConfig.mk" ] || { echo "device/pantech/ef60 is missing" >&2; exit 1; }
"$TOP/device/pantech/ef60/tools/apply-patches.sh" "$TOP"
cd "$TOP"
export ALLOW_MISSING_DEPENDENCIES=true
source build/envsetup.sh
lunch twrp_ef60-ap2a-eng
m -j"${JOBS:-$(nproc)}" recoveryimage
sha256sum "$TOP/out/target/product/ef60/recovery.img"
