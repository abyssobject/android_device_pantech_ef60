/*
 * Pantech ef60: wpa_supplicant private driver commands for the mainline wcn36xx driver.
 *
 * wpa_supplicant built without BOARD_WPA_SUPPLICANT_PRIVATE_LIB has no driver_cmd handler
 * at all, so every command the Wi-Fi service sends through
 * ISupplicantStaIface (setCountryCode -> "COUNTRY xx") fails with FAILURE_UNKNOWN and the
 * regulatory domain never leaves "00".
 *
 * Only commands that have a meaning with a mainline cfg80211 driver are implemented:
 *   COUNTRY <alpha2>   NL80211_CMD_REQ_SET_REG (user regulatory hint)
 *   MACADDR            current address of the station interface ("Macaddr = xx:..."); the
 *                      Wi-Fi service uses it for WifiInfo and as the factory address
 *                      fallback when there is no vendor HAL
 * Everything else (vendor ioctl commands of out-of-tree drivers: BTCOEXMODE, RXFILTER-*,
 * SETSUSPENDMODE ...) is refused, as before.
 *
 * The file deliberately uses nothing from wpa_supplicant's internal headers: the layout
 * of its driver structures depends on build flags this library does not see.
 */

#define LOG_TAG "wpa_supplicant"

#include <ctype.h>
#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include <net/if.h>
#include <net/if_arp.h>
#include <sys/ioctl.h>
#include <sys/socket.h>

#include <cutils/properties.h>
#include <linux/nl80211.h>
#include <log/log.h>
#include <netlink/genl/ctrl.h>
#include <netlink/genl/genl.h>
#include <netlink/msg.h>
#include <netlink/netlink.h>

struct wpabuf;

static int ef60_set_country(const char *arg)
{
	char alpha2[3];
	struct nl_sock *sk;
	struct nl_msg *msg;
	int id, ret;

	while (*arg == ' ')
		arg++;
	if (!isalnum((unsigned char)arg[0]) || !isalnum((unsigned char)arg[1]) ||
	    (arg[2] != '\0' && arg[2] != ' '))
		return -EINVAL;
	alpha2[0] = toupper((unsigned char)arg[0]);
	alpha2[1] = toupper((unsigned char)arg[1]);
	alpha2[2] = '\0';

	sk = nl_socket_alloc();
	if (!sk)
		return -ENOMEM;
	ret = genl_connect(sk);
	if (ret < 0)
		goto out;
	id = genl_ctrl_resolve(sk, "nl80211");
	if (id < 0) {
		ret = id;
		goto out;
	}
	msg = nlmsg_alloc();
	if (!msg) {
		ret = -ENOMEM;
		goto out;
	}
	if (!genlmsg_put(msg, NL_AUTO_PORT, NL_AUTO_SEQ, id, 0, 0,
			 NL80211_CMD_REQ_SET_REG, 0) ||
	    nla_put_string(msg, NL80211_ATTR_REG_ALPHA2, alpha2) < 0) {
		nlmsg_free(msg);
		ret = -ENOBUFS;
		goto out;
	}
	/* sends, waits for the kernel's ACK or error, frees the message */
	ret = nl_send_sync(sk, msg);
out:
	nl_socket_free(sk);
	if (ret < 0)
		ALOGE("ef60 driver cmd: COUNTRY %s failed: %d", alpha2, ret);
	else
		ALOGI("ef60 driver cmd: regulatory hint %s sent", alpha2);
	return ret < 0 ? -1 : 0;
}

/*
 * The interface is the one station interface of this device (wifi.interface): wcn36xx has
 * no interface combinations, so the supplicant never drives a second one.
 */
static int ef60_get_macaddr(char *buf, size_t buf_len)
{
	char ifname[PROPERTY_VALUE_MAX];
	struct ifreq ifr;
	const unsigned char *a;
	int fd, ret;

	property_get("wifi.interface", ifname, "wlan0");
	fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return -1;
	memset(&ifr, 0, sizeof(ifr));
	strlcpy(ifr.ifr_name, ifname, sizeof(ifr.ifr_name));
	ret = ioctl(fd, SIOCGIFHWADDR, &ifr);
	close(fd);
	if (ret < 0 || ifr.ifr_hwaddr.sa_family != ARPHRD_ETHER) {
		ALOGE("ef60 driver cmd: MACADDR: cannot read the address of %s", ifname);
		return -1;
	}
	a = (const unsigned char *)ifr.ifr_hwaddr.sa_data;
	ret = snprintf(buf, buf_len, "Macaddr = %02x:%02x:%02x:%02x:%02x:%02x\n",
		       a[0], a[1], a[2], a[3], a[4], a[5]);
	if (ret < 0 || (size_t)ret >= buf_len)
		return -1;
	return ret;
}

int wpa_driver_nl80211_driver_cmd(void *priv, char *cmd, char *buf, size_t buf_len)
{
	if (strncasecmp(cmd, "COUNTRY ", 8) == 0)
		return ef60_set_country(cmd + 8);
	if (strcasecmp(cmd, "MACADDR") == 0)
		return ef60_get_macaddr(buf, buf_len);

	ALOGD("ef60 driver cmd: not supported by this driver: %.32s", cmd);
	return -1;
}

/* P2P power save through vendor commands: not available, same answers as the stub build. */

int wpa_driver_set_p2p_noa(void *priv, unsigned char count, int start, int duration)
{
	return 0;
}

int wpa_driver_get_p2p_noa(void *priv, unsigned char *buf, size_t len)
{
	return 0;
}

int wpa_driver_set_p2p_ps(void *priv, int legacy_ps, int opp_ps, int ctwindow)
{
	return -1;
}

int wpa_driver_set_ap_wps_p2p_ie(void *priv, const struct wpabuf *beacon,
				 const struct wpabuf *proberesp,
				 const struct wpabuf *assocresp)
{
	return 0;
}
