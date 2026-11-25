/*
 * ef60-btaddr: give the WCNSS Bluetooth controller its public address.
 *
 * btqcomsmd marks hci0 HCI_QUIRK_USE_BDADDR_PROPERTY; without a
 * "local-bd-address" filled in by the bootloader (the Pantech LK does not),
 * the controller stays *unconfigured*, so it never shows up in the mgmt
 * index list and the AOSP Bluetooth HAL waits for it forever.
 *
 * The stock address lives in /mnt/vendor/persist/.bt_nv.bin (Qualcomm NV
 * item: tag 0x01, 0x00, length 0x06, then the address little-endian). The
 * file is only read. If it is missing, a stable locally administered
 * address is derived from ro.serialno.
 *
 * It waits for hci0, then sends MGMT_OP_SET_PUBLIC_ADDRESS to index 0; the
 * kernel then re-announces the controller as configured (Index Added).
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/system_properties.h>
#include <unistd.h>

#define BTPROTO_HCI 1
#define HCI_CHANNEL_CONTROL 3
#define MGMT_OP_SET_PUBLIC_ADDRESS 0x0039
#define MGMT_EV_CMD_COMPLETE 0x0001
#define MGMT_EV_CMD_STATUS 0x0002

struct sockaddr_hci {
    sa_family_t hci_family;
    unsigned short hci_dev;
    unsigned short hci_channel;
};

static void klog(const char *msg) {
    int fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    if (fd >= 0) {
        dprintf(fd, "<6>ef60-btaddr: %s\n", msg);
        close(fd);
    }
    fprintf(stderr, "ef60-btaddr: %s\n", msg);
}

static int read_nv(uint8_t addr[6]) {
    uint8_t buf[16];
    int fd = open("/mnt/vendor/persist/.bt_nv.bin", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n = read(fd, buf, sizeof(buf));
    close(fd);
    if (n < 9 || buf[0] != 0x01 || buf[2] != 0x06) return -1;
    memcpy(addr, buf + 3, 6); /* already little-endian, as mgmt expects */
    int zero = 1;
    for (int i = 0; i < 6; i++) zero &= addr[i] == 0;
    return zero ? -1 : 0;
}

static void derive_from_serial(uint8_t addr[6]) {
    char serial[PROP_VALUE_MAX] = "ef60";
    __system_property_get("ro.serialno", serial);
    uint32_t h1 = 2166136261u, h2 = 0x9747b28cu;
    for (const char *p = serial; *p; p++) {
        h1 = (h1 ^ (uint8_t)*p) * 16777619u;
        h2 = (h2 ^ (uint8_t)*p) * 0x5bd1e995u;
    }
    addr[0] = h1; addr[1] = h1 >> 8; addr[2] = h1 >> 16; addr[3] = h1 >> 24;
    addr[4] = h2;
    /* MSB (addr[5]): locally administered, unicast */
    addr[5] = (uint8_t)((h2 >> 8) & 0xfc) | 0x02;
}

int main(void) {
    uint8_t addr[6];
    char msg[128];

    for (int i = 0; i < 60 && access("/sys/class/bluetooth/hci0", F_OK) != 0; i++) sleep(1);
    if (access("/sys/class/bluetooth/hci0", F_OK) != 0) {
        klog("hci0 did not appear");
        return 1;
    }

    if (read_nv(addr) == 0) {
        klog("using the stock address from persist/.bt_nv.bin");
    } else {
        derive_from_serial(addr);
        klog("no persist address, derived one from ro.serialno");
    }

    int fd = socket(PF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, BTPROTO_HCI);
    if (fd < 0) { klog("socket failed"); return 1; }
    struct sockaddr_hci sa = { .hci_family = AF_BLUETOOTH, .hci_dev = 0xffff,
                               .hci_channel = HCI_CHANNEL_CONTROL };
    if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        snprintf(msg, sizeof(msg), "bind failed: %s", strerror(errno));
        klog(msg);
        return 1;
    }

    uint8_t cmd[6 + 6] = { MGMT_OP_SET_PUBLIC_ADDRESS & 0xff, MGMT_OP_SET_PUBLIC_ADDRESS >> 8,
                           0x00, 0x00, /* index 0 */ 6, 0 };
    memcpy(cmd + 6, addr, 6);
    if (write(fd, cmd, sizeof(cmd)) != (ssize_t)sizeof(cmd)) {
        klog("write failed");
        return 1;
    }

    struct pollfd p = { .fd = fd, .events = POLLIN };
    for (int tries = 0; tries < 20 && poll(&p, 1, 1000) > 0; tries++) {
        uint8_t ev[64];
        ssize_t n = read(fd, ev, sizeof(ev));
        if (n < 9) continue;
        uint16_t code = ev[0] | ev[1] << 8;
        uint16_t op = ev[6] | ev[7] << 8;
        if ((code == MGMT_EV_CMD_COMPLETE || code == MGMT_EV_CMD_STATUS) &&
            op == MGMT_OP_SET_PUBLIC_ADDRESS) {
            snprintf(msg, sizeof(msg), "set %02X:%02X:%02X:%02X:%02X:%02X status %u",
                     addr[5], addr[4], addr[3], addr[2], addr[1], addr[0], ev[8]);
            klog(msg);
            close(fd);
            return ev[8] == 0 ? 0 : 1;
        }
    }
    klog("no reply to SET_PUBLIC_ADDRESS");
    close(fd);
    return 1;
}
