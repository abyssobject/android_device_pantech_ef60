// ef60 bring-up: call libselinux exactly like init's property service does and log the
// return value / errno, plus the intermediate libselinux steps, to /dev/kmsg.
#include <errno.h>
#include <fcntl.h>
#include <selinux/selinux.h>
#include <selinux/avc.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int kmsg = -1;
static void k(const char* fmt, ...) {
    char buf[600];
    int n = snprintf(buf, sizeof(buf), "<3>ef60-secheck: ");
    va_list ap;
    va_start(ap, fmt);
    n += vsnprintf(buf + n, sizeof(buf) - n, fmt, ap);
    va_end(ap);
    if (n > (int)sizeof(buf) - 2) n = sizeof(buf) - 2;
    buf[n++] = '\n';
    if (write(kmsg >= 0 ? kmsg : 2, buf, n) < 0) {}
}

static int log_cb(int type, const char* fmt, ...) {
    char buf[500];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    k("libselinux[%d]: %s", type, buf);
    return 0;
}

static void check(const char* s, const char* t) {
    errno = 0;
    int rc = selinux_check_access(s, t, "property_service", "set", nullptr);
    k("selinux_check_access(%s, %s, property_service, set) = %d errno=%d (%s)", s, t, rc, errno,
      strerror(errno));
    struct av_decision avd = {};
    security_class_t c = string_to_security_class("property_service");
    access_vector_t p = string_to_av_perm(c, "set");
    errno = 0;
    int r2 = security_compute_av_flags_raw(s, t, c, p, &avd);
    k("  compute_av_flags_raw class=%u perm=%x -> %d errno=%d allowed=%x decided=%x flags=%x", c, p, r2,
      errno, avd.allowed, avd.decided, avd.flags);
}

int main() {
    kmsg = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    union selinux_callback cb;
    cb.func_log = log_cb;
    selinux_set_callback(SELINUX_CB_LOG, cb);
    k("is_selinux_enabled=%d getenforce=%d deny_unknown=%d mnt=%s", is_selinux_enabled(),
      security_getenforce(), security_deny_unknown(), selinux_mnt ? selinux_mnt : "(null)");
    check("u:r:ueventd:s0", "u:object_r:cold_boot_done_prop:s0");
    check("u:r:init:s0", "u:object_r:init_service_status_private_prop:s0");
    check("u:r:shell:s0", "u:object_r:cold_boot_done_prop:s0");
    return 0;
}
