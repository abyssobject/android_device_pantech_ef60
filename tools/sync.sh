#!/bin/bash
# Downloads the OrangeFox fox_16.0 sources at the exact revisions this tree was built and tested with
# (manifest/fox_16.0-pinned.xml, made with "repo manifest -r" from the official manifest
# https://gitlab.com/OrangeFox/Manifest.git, branch fox_16.0).
# usage: tools/sync.sh <new source directory>
set -euo pipefail
HERE=$(cd "$(dirname "$0")/.." && pwd)
TOP=${1:?usage: $0 <source directory>}
mkdir -p "$TOP"; cd "$TOP"
repo init --depth=1 --manifest-depth=1 -u https://gitlab.com/OrangeFox/Manifest.git -b fox_16.0
cp "$HERE/manifest/fox_16.0-pinned.xml" .repo/manifests/ef60-pinned.xml
# --depth=1 again: a repo init without it clears the depth of the first one, and every project is
# then fetched with its whole history (tens of GB more)
repo init --depth=1 -m ef60-pinned.xml
repo sync -c -j"${JOBS:-8}" --no-tags --no-clone-bundle --optimized-fetch
