#!/system/bin/sh
# ef60 one-shot guard for unattended tests of RAM-booted kernels (userdebug only).
# A test script on the PC writes the number of seconds into /data/local/tmp/ef60-adbguard right
# before "fastboot boot <test image>". On the next boot this script removes the file first (so
# it can only ever fire once) and, if no USB host has the gadget configured with adbd running
# after that time, reboots: a normal reboot starts the kernel in the boot partition again.
# Without the file it does nothing.
F=/data/local/tmp/ef60-adbguard
[ -f $F ] || exit 0
T=$(cat $F)
rm -f $F
sync
case "$T" in ''|*[!0-9]*) T=240 ;; esac
[ "$T" -lt 60 ] && T=60
k() { echo "<3>ef60-adbguard: $*" > /dev/kmsg; }
k "armed for $T s ($(uname -v))"
sleep $T
udc="$(cat /sys/class/udc/*/state 2>/dev/null | head -n 1)"
if [ "$udc" = "configured" ] && [ "$(getprop init.svc.adbd)" = "running" ]; then
	k "adb host attached (udc=$udc), nothing to do"
	exit 0
fi
k "no adb host after $T s (udc=$udc adbd=$(getprop init.svc.adbd) usb=$(getprop sys.usb.state)) - rebooting to the installed kernel"
sync
sleep 1
reboot
