#!/system/bin/sh
# ef60 bring-up boot watchdog (no UART on this phone).
# - 15 s after early-init: run the SELinux diagnostic once (results go to the kernel log)
# - at $1 s (default 180): if zygote is not running the boot is stuck early -> dump & restart
#   if zygote is running a (slow) first boot is in progress -> keep waiting up to 900 s
# On a stuck boot: dump properties, processes and task stacks to the kernel log (kept in
# pstore/ramoops), then crash the kernel on purpose; panic=10 restarts into the bootloader
# so the log is collected unattended.
T=${1:-180}
k() { echo "<3>ef60-bootwatch: $*" > /dev/kmsg; }

sleep 15
/vendor/bin/ef60-sediag
/vendor/bin/ef60-secheck
k "setprop test: $(setprop debug.ef60.bw 1 2>&1; echo rc=$?) value=[$(getprop debug.ef60.bw)]"
k "init mounts: $(grep -E 'selinuxfs|proc |sysfs' /proc/1/mounts | tr '\n' ';')"
k "init ctx: $(cat /proc/1/attr/current) ueventd ctx: $(cat /proc/$(pidof ueventd)/attr/current 2>&1)"
sleep $((T - 15))

waited=$T
while [ "$(getprop sys.boot_completed)" != "1" ]; do
	if [ -z "$(pidof zygote)" ] || [ $waited -ge 900 ]; then
		break
	fi
	k "zygote running, boot in progress (${waited}s) - waiting"
	sleep 60
	waited=$((waited + 60))
done
[ "$(getprop sys.boot_completed)" = "1" ] && { k "boot completed"; exit 0; }

k "boot not completed after ${waited}s - dumping state"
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
