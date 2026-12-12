#!/bin/bash
# Applies the changes to LineageOS 23.2 projects: the common ones of the Pantech MSM8974 phones
# (device/pantech/msm8974-common/patches), then those that only ef60 needs (this directory).
#   device/pantech/ef60/patches/apply-patches.sh           report: applied / MISSING per patch
#   device/pantech/ef60/patches/apply-patches.sh --apply   apply the missing ones in order
P=$(cd "$(dirname "$0")" && pwd)
exec "$P/../../msm8974-common/patches/apply-patches.sh" --with "$P" "$@"
