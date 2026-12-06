#!/vendor/bin/sh
# Dynamic vibration (audio/dynvib.c): the audio HAL (user audioserver, not in the input group)
# drives the PM8941 vibrator input device. Give audioserver that one node: owner audioserver,
# group input as before (vibrator HAL, InputReader), mode 0660. The event number follows probe
# order, so the node is found by the device name.
for d in /sys/class/input/input*; do
    [ "$(cat "$d/name" 2>/dev/null)" = "pm8xxx_vib_ffmemless" ] || continue
    for e in "$d"/event*; do
        [ -e "$e" ] || continue
        n=/dev/input/${e##*/}
        chown audioserver:input "$n" && chmod 0660 "$n" &&
            log -t ef60-vibnode "$n (${d##*/}): owner audioserver for dynamic vibration"
        exit 0
    done
done
log -p e -t ef60-vibnode "pm8xxx_vib_ffmemless input device not found"
exit 1
