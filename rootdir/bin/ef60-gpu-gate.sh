#!/vendor/bin/sh
# GPU (freedreno) opt-in with automatic fallback to softpipe.
# persist.vendor.ef60.gpu=1 (default) asks for the GPU. A marker file is created
# before SurfaceFlinger starts and removed when the boot completes. If the marker
# is still there, the previous GPU boot never completed: disable the GPU so this
# and later boots use software rendering, and keep a note for diagnosis.
M=/data/vendor/ef60_gpu/booting
# Kernel without the Adreno node (safe kernel): stay on softpipe, keep the opt-in untouched
if [ ! -e /sys/bus/platform/devices/fdb00000.gpu/driver ]; then
    rm -f "$M"
    log -t ef60-gpu "no GPU in this kernel, softpipe"
    exit 0
fi
if [ "$(getprop persist.vendor.ef60.gpu)" != "1" ]; then
    log -t ef60-gpu "GPU disabled (persist.vendor.ef60.gpu=$(getprop persist.vendor.ef60.gpu)), softpipe"
    exit 0
fi
# One incomplete boot (battery pulled, user abort) does not prove the GPU is at
# fault: fall back to softpipe only after two incomplete GPU boots in a row.
# The marker holds the kernel build that made it, and only incomplete boots of
# this same kernel count: on 2026-12-07 two RAM boots of an old test kernel that
# could not bring this ROM up at all (nothing to do with the GPU) switched the
# installed system to softpipe for good, and everything became slow.
F=/data/vendor/ef60_gpu/fail
K="$(uname -r) $(uname -v)"
if [ -e "$M" ] && [ "$(cat "$M" 2>/dev/null)" != "$K" ]; then
    echo "$(date) incomplete boot of another kernel ($(cat "$M" 2>/dev/null)) not counted" >> /data/vendor/ef60_gpu/fallback.log
    rm -f "$M" "$F"
fi
if [ -e "$M" ]; then
    n=$(cat "$F" 2>/dev/null)
    n=$(( ${n:-0} + 1 ))
    echo "$(date) previous GPU boot did not complete ($n in a row)" >> /data/vendor/ef60_gpu/fallback.log
    rm -f "$M"
    if [ "$n" -ge 2 ]; then
        setprop persist.vendor.ef60.gpu 0
        rm -f "$F"
        log -t ef60-gpu "$n GPU boots did not complete -> softpipe from now on"
        exit 0
    fi
    echo "$n" > "$F"
    log -t ef60-gpu "previous GPU boot did not complete, trying the GPU once more"
fi
echo "$K" > "$M"
setprop vendor.mesa.libgl.always.software false
log -t ef60-gpu "GPU (freedreno) enabled for this boot"
