#!/bin/bash
# Downloads the TWRP 14.1 sources at the exact revisions this tree was built and tested with.
# usage: tools/sync.sh <new source directory>
set -euo pipefail
HERE=$(cd "$(dirname "$0")/.." && pwd)
TOP=${1:?usage: $0 <source directory>}
mkdir -p "$TOP"; cd "$TOP"
repo init --depth=1 -u https://github.com/minimal-manifest-twrp/platform_manifest_twrp_aosp.git -b twrp-14.1
cp "$HERE/manifest/twrp-14.1-pinned.xml" .repo/manifests/ef60-pinned.xml
repo init -m ef60-pinned.xml
repo sync -c -j"${JOBS:-8}" --no-tags --no-clone-bundle --optimized-fetch
