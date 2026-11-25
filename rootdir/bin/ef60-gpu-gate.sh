#!/system/bin/sh
# GPU (freedreno) opt-in with automatic fallback to softpipe.
# persist.vendor.ef60.gpu=1 (default) asks for the GPU. A marker file is created
# before SurfaceFlinger starts and removed when the boot completes. If the marker
# is still there, the previous GPU boot never completed: disable the GPU so this
# and later boots use software rendering, and keep a note for diagnosis.
M=/data/vendor/ef60_gpu_booting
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
if [ -e "$M" ]; then
    setprop persist.vendor.ef60.gpu 0
    echo "$(date) previous GPU boot did not complete" >> /data/vendor/ef60_gpu_fallback.log
    rm -f "$M"
    log -t ef60-gpu "previous GPU boot did not complete -> softpipe from now on"
    exit 0
fi
touch "$M"
setprop vendor.mesa.libgl.always.software false
log -t ef60-gpu "GPU (freedreno) enabled for this boot"
