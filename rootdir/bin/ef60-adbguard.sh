#!/system/bin/sh
# ef60 one-shot guard for unattended tests that may cost the adb connection (userdebug only).
#
# It is always started by init (never from an adb shell: adbd's children die when init restarts
# adbd, which is exactly what happens in USB tests), in two ways:
#   boot     if /data/local/tmp/ef60-adbguard exists at post-fs-data (armed by a PC script before
#            "fastboot boot <test image>" or before a ROM install)
#   runtime  setprop vendor.ef60.adbguard arm   (the same file must exist)
# The file holds:  <seconds> [reboot|recovery]
# It is removed first, so the guard can only fire once. After <seconds> (min 60), if no USB host
# has the gadget configured with adbd running:
#   - /data/local/tmp/ef60-adbguard-undo.sh, if present, is run once (as root) and removed: a test
#     that changed files puts its own "put everything back" commands there;
#   - then "reboot" (default: starts the kernel of the boot partition again) or "reboot recovery"
#     (the installed LineageOS recovery has adb and can reinstall the ROM).
# When adb is fine after the time, the undo script is removed without being run.
F=/data/local/tmp/ef60-adbguard
U=/data/local/tmp/ef60-adbguard-undo.sh
k() { echo "<3>ef60-adbguard: $*" > /dev/kmsg; }
[ -f $F ] || exit 0
read -r T MODE < $F
rm -f $F
sync
case "$T" in ''|*[!0-9]*) T=240 ;; esac
[ "$T" -lt 60 ] && T=60
[ "$MODE" = recovery ] || MODE=reboot
k "armed for $T s, then $MODE ($(uname -v))"
# Stay awake until the check: "sleep" does not advance while the phone is in suspend. The USB
# wakeup source is released when the gadget is unbound (adbd restart, "not attached"), so a
# phone that lost its USB connection could fall asleep and the guard would never fire
# (2026-11-30 18:20: phone gone from the bus after an adbd restart, unreachable for hours).
# The lock expires by itself (timeout in ns) if this script dies.
echo "ef60-adbguard $(( (T + 60) * 1000000000 ))" > /sys/power/wake_lock 2>/dev/null
sleep $T
udc="$(cat /sys/class/udc/*/state 2>/dev/null | head -n 1)"
if [ "$udc" = "configured" ] && [ "$(getprop init.svc.adbd)" = "running" ]; then
	k "adb host attached (udc=$udc), nothing to do"
	echo ef60-adbguard > /sys/power/wake_unlock 2>/dev/null
	rm -f $U
	setprop vendor.ef60.adbguard idle
	exit 0
fi
k "no adb host after $T s (udc=$udc adbd=$(getprop init.svc.adbd) usb=$(getprop sys.usb.state))"
if [ -f $U ]; then
	k "running the undo script"
	/system/bin/sh $U > /dev/kmsg 2>&1
	rm -f $U
fi
sync
sleep 1
if [ "$MODE" = recovery ]; then
	k "rebooting to recovery"
	reboot recovery
else
	k "rebooting to the installed kernel"
	reboot
fi
