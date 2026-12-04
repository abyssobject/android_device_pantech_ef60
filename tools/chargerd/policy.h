/*
 * ef60-chargerd policy: which SMB347 state (kernel attribute ef60_charge_mode) for which
 * power source and temperatures. Pure functions, no I/O: also compiled on the PC by
 * scripts/dev/chargerd_test.sh.
 *
 * Everything here is taken from the Pantech vendor kernel (kernel_pantech_msm8x74):
 *   - battery temperature zones with hysteresis: smb347_charger_pantech.c
 *     therm_boundary_min/max/init and is_temp_state_changed()
 *   - state per zone and cable: smb349_current_jeita()
 *   - SoC temperature limit (tsens sensor 2, on above 53 degC, off below 48 degC):
 *     t_sensor_value() / smb349_t_sense_limit()
 *   - the charger type from BC1.2 detection in the USB PHY: CDP and DCP are a wall charger
 *     (PANTECH_AC), SDP is USB: qpnp-charger.c:1563-1591. The kernel's HS PHY driver does the
 *     detection (charger_type attribute, kernel phy-qcom-usb-hs.c).
 *   - a source that has not been enumerated by a USB host 90 s after it was attached is a
 *     wall charger: qpnp-charger.c check_abnormal_worker() (chargers that BC1.2 reads as SDP,
 *     e.g. with D+/D- open; only with persist.vendor.ef60.charger.ac=1, because a PC that is
 *     asleep does not enumerate either)
 */
#ifndef EF60_CHARGERD_POLICY_H
#define EF60_CHARGERD_POLICY_H

#include <stdbool.h>
#include <string.h>

enum zone { ZONE_COLD, ZONE_COOL, ZONE_NORMAL, ZONE_WARM, ZONE_HOT, ZONE_MAX, ZONE_UNKNOWN = ZONE_MAX };
enum cable { CABLE_NONE, CABLE_USB, CABLE_AC };
/* BC1.2 result of the USB PHY ("none", "unknown" or no attribute = PORT_UNKNOWN) */
enum port { PORT_UNKNOWN, PORT_SDP, PORT_CDP, PORT_DCP };

static inline enum port port_parse(const char *s) {
    if (!strcmp(s, "sdp")) return PORT_SDP;
    if (!strcmp(s, "cdp")) return PORT_CDP;
    if (!strcmp(s, "dcp")) return PORT_DCP;
    return PORT_UNKNOWN;
}

/* a charging port by BC1.2: allowed to draw the wall charger current */
static inline bool port_is_charger(enum port p) { return p == PORT_CDP || p == PORT_DCP; }

/* tenths of a degree Celsius */
static const int zone_min[ZONE_MAX] = { -2000, -80, 20, 400, 550 };
static const int zone_max[ZONE_MAX] = { -50, 50, 430, 580, 2000 };
static const int zone_init[ZONE_MAX] = { -2000, -80, 20, 430, 580 };

/* is_temp_state_changed(): returns the new zone (the old one when nothing changes) */
static inline int zone_next(int zone, int temp) {
    int index = zone;
    if (zone == ZONE_UNKNOWN) {
        for (index--; index > -1; index--)
            if (temp > zone_init[index]) break;
    } else if (temp < zone_min[zone]) {
        for (index--; index > -1; index--)
            if (temp < zone_max[index] && temp >= zone_min[index]) break;
    } else if (temp >= zone_max[zone]) {
        for (index++; index < ZONE_MAX; index++)
            if (temp < zone_max[index] && temp >= zone_min[index]) break;
    } else {
        return zone;
    }
    return (index >= 0 && index < ZONE_MAX) ? index : zone;
}

/* SoC limit, milli degrees Celsius */
#define TSENS_ON_MC 53000
#define TSENS_OFF_MC 48000
static inline bool tsens_next(bool limited, int soc_mc) {
    if (soc_mc > TSENS_ON_MC) return true;
    if (limited && soc_mc < TSENS_OFF_MC) return false;
    return limited;
}

/* Seconds without enumeration after which an attached source counts as a wall charger. */
#define AC_AFTER_SEC 90

/* USB device controller states in which a host is (or was) talking to the phone. */
static inline bool udc_host_seen(const char *state) {
    return !strcmp(state, "default") || !strcmp(state, "addressed") ||
           !strcmp(state, "configured") || !strcmp(state, "suspended");
}

struct cable_state {
    bool online;        /* power source present */
    bool host_seen;     /* a USB host talked to us since it was attached */
    long attached_at;   /* seconds (monotonic) */
};

static inline void cable_update(struct cable_state *c, bool online, const char *udc, long now) {
    if (online && !c->online) {
        c->attached_at = now;
        c->host_seen = false;
    }
    c->online = online;
    if (!online) c->host_seen = false;
    else if (udc_host_seen(udc)) c->host_seen = true;
}

static inline enum cable cable_kind(const struct cable_state *c, long now, enum port port) {
    if (!c->online) return CABLE_NONE;
    if (port_is_charger(port)) return CABLE_AC;
    if (c->host_seen) return CABLE_USB;
    return (now - c->attached_at >= AC_AFTER_SEC) ? CABLE_AC : CABLE_USB;
}

/*
 * smb349_current_jeita(): the kernel state for a cable and zone.
 * ac_allowed = false keeps a wall charger in the USB 500 mA state: see ac_states_allowed().
 */
static inline const char *mode_for(enum cable cable, int zone, bool tsens_limited, bool ac_allowed) {
    if (cable == CABLE_NONE) return "usb500";
    if (zone == ZONE_COLD || zone == ZONE_HOT) return "off";
    if (cable == CABLE_USB || !ac_allowed) return "usb500";
    if (zone == ZONE_COOL || zone == ZONE_WARM) return "ac-limited";
    return tsens_limited ? "ac-tsens" : "ac-normal";
}

static inline bool is_ac_mode(const char *mode) { return !strncmp(mode, "ac-", 3); }

/*
 * The wall charger states: always for a charging port found by BC1.2 (as stock), for the 90 s
 * rule only with persist.vendor.ef60.charger.ac=1.
 */
static inline bool ac_states_allowed(enum port port, bool prop_ac) {
    return port_is_charger(port) || prop_ac;
}

#endif
