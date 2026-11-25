#!/system/bin/sh
# ef60 bring-up boot watchdog (no UART on this phone):
# if Android has not finished booting after $1 seconds (default 420), dump the
# blocked/all task stacks, the process list and the properties to the kernel log
# (kept in pstore/ramoops), then crash the kernel on purpose. With panic=10 the
# phone restarts into the bootloader so the log can be collected unattended.
T=${1:-420}
# early SELinux diagnostics (once, after ueventd/property service are up)
sleep 15
/vendor/bin/ef60-sediag
sleep $((T - 15))
[ "$(getprop sys.boot_completed)" = "1" ] && exit 0

k() { echo "<3>ef60-bootwatch: $*" > /dev/kmsg; }
k "boot not completed after ${T}s - dumping state"
k "init.svc: $(getprop | grep -E 'init.svc\.' | tr '\n' ' ' | cut -c1-900)"
getprop | while read -r l; do k "prop $l"; done
ps -A -o PID,PPID,S,WCHAN:24,NAME 2>/dev/null | while read -r l; do k "ps $l"; done
echo w > /proc/sysrq-trigger
sleep 2
echo t > /proc/sysrq-trigger
sleep 3
k "crashing kernel to restart (panic=10)"
echo c > /proc/sysrq-trigger
