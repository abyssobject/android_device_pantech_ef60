/*
 * ef60-chargerd: charging policy for the SMB347 of the Pantech EF60 (see policy.h for where each
 * rule comes from). The kernel driver offers the vendor's charging states by name
 * (ef60_charge_mode); this daemon picks one from the power source, the battery temperature and
 * the SoC temperature, every two seconds.
 *
 * What it can do to the phone: stop charging when the battery is below -5 or above 58 degC
 * (always), and switch to the high-current states for a wall charger: at once for a charging
 * port found by BC1.2 in the USB PHY (CDP/DCP, as stock), for a source only guessed to be a
 * wall charger (not enumerated for 90 s) only with persist.vendor.ef60.charger.ac=1.
 * If the daemon dies the kernel still returns to the 500 mA state when the charger is removed.
 */
#define LOG_TAG "ef60-chargerd"
#include <errno.h>
#include <fcntl.h>
#include <log/log.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/system_properties.h>
#include <time.h>
#include <unistd.h>

#include "policy.h"

#define MODE_ATTR "/sys/devices/platform/i2c-smb/i2c-0/0-0006/ef60_charge_mode"
#define USB_ONLINE "/sys/class/power_supply/smb347-usb/online"
#define BATT_TEMP "/sys/class/power_supply/battery/temp"
#define UDC_STATE "/sys/class/udc/ci_hdrc.0/state"
/* BC1.2 result of the HS PHY (sdp/cdp/dcp/none/unknown) */
#define PHY_CHARGER_TYPE "/sys/devices/platform/soc/f9a55000.usb/ci_hdrc.0/ci_hdrc.0.ulpi/charger_type"
#define SOC_ZONE_TYPE "modemtx-thermal" /* tsens sensor 2, the one the vendor kernel watches */

static int read_line(const char *path, char *buf, size_t len) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n = read(fd, buf, len - 1);
    close(fd);
    if (n <= 0) return -1;
    buf[n] = 0;
    buf[strcspn(buf, "\n")] = 0;
    return 0;
}

static int read_int(const char *path, int *out) {
    char b[32];
    if (read_line(path, b, sizeof(b)) < 0) return -1;
    *out = atoi(b);
    return 0;
}

static int write_mode(const char *mode) {
    int fd = open(MODE_ATTR, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n = write(fd, mode, strlen(mode));
    close(fd);
    return n == (ssize_t)strlen(mode) ? 0 : -1;
}

static void find_soc_zone(char *path, size_t len) {
    /* by number: /sys/class/thermal itself is a generic sysfs directory this domain may not list */
    path[0] = 0;
    for (int i = 0; i < 32; i++) {
        char p[128], type[64];
        snprintf(p, sizeof(p), "/sys/class/thermal/thermal_zone%d/type", i);
        if (read_line(p, type, sizeof(type)) == 0 && !strcmp(type, SOC_ZONE_TYPE)) {
            snprintf(path, len, "/sys/class/thermal/thermal_zone%d/temp", i);
            break;
        }
    }
}

static bool ac_allowed(void) {
    char v[PROP_VALUE_MAX] = "";
    __system_property_get("persist.vendor.ef60.charger.ac", v);
    return !strcmp(v, "1");
}

static const char *zone_name(int z) {
    static const char *n[] = { "cold", "cool", "normal", "warm", "hot", "unknown" };
    return n[z];
}

int main(void) {
    struct cable_state cable = { 0 };
    int zone = ZONE_UNKNOWN;
    bool tsens_limited = false;
    char current[16] = "";
    char soc_path[128];
    enum cable last_kind = CABLE_NONE;
    bool reported_ac = false;

    find_soc_zone(soc_path, sizeof(soc_path));
    if (access(MODE_ATTR, W_OK) != 0) {
        ALOGE("no %s (kernel without ef60_charge_mode): nothing to do", MODE_ATTR);
        /* stay alive without doing anything: init would only restart us in a loop */
        for (;;) sleep(3600);
    }
    ALOGI("started; SoC zone %s; wall charger states %s", soc_path[0] ? soc_path : "(none)",
          ac_allowed() ? "enabled" : "disabled (report only)");

    for (;;) {
        struct timespec ts;
        clock_gettime(CLOCK_BOOTTIME, &ts);
        int online = 0, temp = 250, soc = 0;
        char udc[32] = "", ptype[16] = "";
        bool have_temp = read_int(BATT_TEMP, &temp) == 0;

        read_int(USB_ONLINE, &online);
        read_line(UDC_STATE, udc, sizeof(udc));
        read_line(PHY_CHARGER_TYPE, ptype, sizeof(ptype));
        if (soc_path[0]) read_int(soc_path, &soc);

        enum port port = port_parse(ptype);
        cable_update(&cable, online == 1, udc, ts.tv_sec);
        enum cable kind = cable_kind(&cable, ts.tv_sec, port);
        /* without a temperature reading keep the zone we had (unknown stays unknown = no change) */
        if (have_temp) zone = zone_next(zone, temp);
        tsens_limited = tsens_next(tsens_limited, soc);
        if (kind != CABLE_AC) tsens_limited = false;

        bool allow = ac_states_allowed(port, ac_allowed());
        const char *want = mode_for(kind, zone == ZONE_UNKNOWN ? ZONE_NORMAL : zone, tsens_limited,
                                    allow);

        if (kind != last_kind) {
            ALOGI("power source: %s (BC1.2 \"%s\", udc \"%s\", battery %d.%d degC zone %s)",
                  kind == CABLE_AC ? "wall charger" : kind == CABLE_USB ? "USB" : "none", ptype,
                  udc, temp / 10, abs(temp % 10), zone_name(zone));
            last_kind = kind;
            reported_ac = false;
        }
        if (kind == CABLE_AC && !allow && !reported_ac) {
            ALOGI("wall charger seen; staying at 500 mA (persist.vendor.ef60.charger.ac is not 1); "
                  "would use %s", mode_for(kind, zone == ZONE_UNKNOWN ? ZONE_NORMAL : zone,
                                           tsens_limited, true));
            reported_ac = true;
        }

        /* With no power source the kernel is already in usb500 and refuses the other states. */
        if (kind != CABLE_NONE && strcmp(want, current)) {
            /* the vendor driver stops charging and leaves the HC input mode between AC states */
            if (is_ac_mode(want) && is_ac_mode(current)) write_mode("pause");
            if (write_mode(want) == 0) {
                ALOGI("charge mode %s -> %s (zone %s, battery %d.%d degC, SoC %d degC%s)",
                      current[0] ? current : "(boot)", want, zone_name(zone), temp / 10,
                      abs(temp % 10), soc / 1000, tsens_limited ? ", SoC limit" : "");
                strlcpy(current, want, sizeof(current));
            } else {
                ALOGE("could not set charge mode %s: %s", want, strerror(errno));
            }
        }
        if (kind == CABLE_NONE) strlcpy(current, "usb500", sizeof(current));

        sleep(kind == CABLE_NONE ? 5 : 2);
    }
}
