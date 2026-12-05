#!/vendor/bin/sh
# Start the ADSP and WCNSS remote processors by device address, never by index.
# The remoteproc numbering follows probe order and changes between boots; writing
# remoteproc1/2 blindly started the modem (q6v5-mss @fc880000) on some boots, which
# then crash-looped in rproc recovery at ~50% CPU. The modem stays off until a
# combined mba.mbn is available.
for d in /sys/class/remoteproc/remoteproc*; do
    [ -e "$d/state" ] || continue
    p=$(readlink -f "$d")
    case "$p" in
        *fc880000.remoteproc*) continue ;;
    esac
    if [ "$(cat "$d/state")" = "offline" ]; then
        echo start > "$d/state"
        log -t ef60-rproc "started $(cat "$d/name") ($p)"
    fi
done
