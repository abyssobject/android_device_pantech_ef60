#!/system/bin/sh
# ef60 bring-up boot watchdog (no UART on this phone).
# - from $1 s (default 180): every 60 s decide whether boot is progressing
#     progressing = zygote, system_server, odsign/odrefresh/dex2oat (first-boot compilation)
#                   or apexd activation is running
#   stuck = none of them for 2 consecutive checks, or 1800 s total
# On a stuck boot: dump properties, processes and task stacks to the kernel log (kept in
# pstore/ramoops), then crash the kernel on purpose; panic=10 restarts into the bootloader
# so the log is collected unattended.
T=${1:-180}
k() { echo "<3>ef60-bootwatch: $*" > /dev/kmsg; }

# The stock LK starts a cable power-on at a low battery (<= 4 %) with androidboot.mode=charger.
# That boot never completes by design (init runs only the charger class): crashing it after a
# few minutes would restart the phone - into Android at a battery LK just refused to boot at.
if [ "$(getprop ro.bootmode)" = "charger" ]; then
	k "charger boot (ro.bootmode=charger): no boot completion expected, not watching"
	exit 0
fi

sleep $T

waited=$T
idle=0
loop=0
lastz=""
while [ "$(getprop sys.boot_completed)" != "1" ]; do
	busy=""
	for p in system_server zygote odsign odrefresh dex2oat32 dex2oat apexd; do
		[ -n "$(pidof $p)" ] && busy="$busy $p"
	done
	# crash loop: zygote pid changes between checks while system_server never stays up
	z="$(pidof zygote)"
	if [ -n "$lastz" ] && [ "$z" != "$lastz" ] && [ -z "$(pidof odrefresh dex2oat32 dex2oat)" ]; then
		loop=$((loop + 1))
	else
		loop=0
	fi
	lastz="$z"
	if [ -n "$busy" ]; then
		idle=0
		k "boot in progress (${waited}s):$busy zygote=$z loop=$loop"
	else
		idle=$((idle + 1))
		k "no boot activity (${waited}s), idle checks=$idle"
	fi
	[ $idle -ge 2 ] && break
	[ $loop -ge 3 ] && { k "zygote restart loop detected"; break; }
	[ $waited -ge 1800 ] && break
	sleep 60
	waited=$((waited + 60))
done
[ "$(getprop sys.boot_completed)" = "1" ] && { k "boot completed after ~${waited}s"; exit 0; }
# ADB really attached to a host (UDC configured): leave the device running so the host can
# collect logs itself. sys.usb.state alone is set even when no host ever enumerated us.
udc="$(cat /sys/class/udc/*/state 2>/dev/null | head -n 1)"
k "usb: adbd=$(getprop init.svc.adbd) sys.usb.state=$(getprop sys.usb.state) udc=$udc"
[ "$(getprop init.svc.adbd)" = "running" ] && [ "$udc" = "configured" ] && \
	{ k "boot not completed but adb is attached - not crashing"; exit 0; }

k "boot not completed after ${waited}s - dumping state"
logcat -d -b crash 2>/dev/null | tail -n 150 | while read -r l; do k "crash $l"; done
logcat -d -b main,system -v brief '*:W' 2>/dev/null | tail -n 250 | while read -r l; do k "lc $l"; done
k "init.svc: $(getprop | grep -E 'init.svc\.' | tr '\n' ' ' | cut -c1-900)"
getprop | while read -r l; do k "prop $l"; done
ps -A -o PID,PPID,S,WCHAN:24,NAME 2>/dev/null | while read -r l; do k "ps $l"; done
echo w > /proc/sysrq-trigger
sleep 2
echo t > /proc/sysrq-trigger
sleep 3
sync
k "crashing kernel to restart (panic=10)"
echo c > /proc/sysrq-trigger
