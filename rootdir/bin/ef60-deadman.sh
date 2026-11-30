#!/system/bin/sh
# ef60 dead-man switch for unattended experiments (userdebug only, started by init:
# setprop vendor.ef60.deadman <new value>).
#
# The adb guard only looks once, N seconds after boot. An experiment can lose adb much later -
# on 2026-12-01 a codec test left the phone with a dead adbd for hours, USB still enumerated, the
# kernel alive, so neither the guard nor the hardware watchdog did anything.
#
# While /data/local/tmp/ef60-deadman exists (content: <limit seconds>, default 300), the PC
# proves it can still reach the phone by touching /data/local/tmp/ef60-keepalive (scripts/
# dev_run.ps1 does that on every call). When the keepalive is older than the limit, the phone
# reboots - into the kernel of the boot partition, where adb works again. Removing the file
# disarms the switch. A wake lock is held while armed: the clock of "sleep" stops in suspend.
F=/data/local/tmp/ef60-deadman
K=/data/local/tmp/ef60-keepalive
k() { echo "<3>ef60-deadman: $*" > /dev/kmsg; }
[ -f $F ] || exit 0
read -r LIMIT < $F
case "$LIMIT" in ''|*[!0-9]*) LIMIT=300 ;; esac
[ "$LIMIT" -lt 120 ] && LIMIT=120
touch $K
k "armed: reboot when the keepalive is older than $LIMIT s ($(uname -v | cut -c1-30))"
echo ef60-deadman > /sys/power/wake_lock 2>/dev/null
while [ -f $F ]; do
	sleep 20
	now=$(date +%s)
	last=$(stat -c %Y $K 2>/dev/null || echo 0)
	if [ $((now - last)) -gt "$LIMIT" ]; then
		k "no keepalive for $((now - last)) s (adbd=$(getprop init.svc.adbd) udc=$(cat /sys/class/udc/*/state 2>/dev/null | head -n 1)) - rebooting"
		rm -f $F
		sync
		sleep 1
		reboot
		sleep 30
		# a reboot that hangs (2026-11-30: USB gadget unbind deadlock): crash the kernel instead
		echo c > /proc/sysrq-trigger
	fi
done
k "disarmed"
echo ef60-deadman > /sys/power/wake_unlock 2>/dev/null
