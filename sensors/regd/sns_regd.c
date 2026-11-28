// SPDX-License-Identifier: GPL-2.0
/*
 * ef60-sns-regd: sensor registry service (SNS_REG2, QMI service 271 version 2, instance 0) for the
 * ADSP sensor code, over AF_QIPCRTR.
 *
 * The ADSP reads its sensor configuration and calibration from this service once after it boots
 * and gives up if nobody answers, so this daemon is started at post-fs-data (before the remote
 * processors are started) and stays. On the stock ROM the proprietary sensors.qcom daemon served
 * the registry from /persist/sensors/sns.reg.
 *
 * Registry image (13056 bytes, layout in sns_reg_layout.h):
 *   working copy  /data/vendor/sensors/sns.reg            (the only file ever written)
 *   seeded from   /mnt/vendor/persist/sensors/sns.reg     (read-only, if it can be read)
 *   or else from  /vendor/etc/sensors/sns.reg             (copy of the stock registry)
 * Writes from the ADSP go to the in-memory image and to the working copy (temporary file +
 * rename). Nothing under /persist or /mnt/vendor/persist is ever opened for writing.
 *
 * Message layouts (group read confirmed on the device; the rest follows the usual sensors QMI
 * convention and is confirmed only as far as the ADSP accepts the answers):
 *   0x0001 version       resp: 0x02 {result u8, err u8}, 0x03 interface version u32, 0x04 max msg id u16
 *   0x0002 single read   req: 0x01 item id u16        resp: 0x02, 0x03 item id, 0x04 {len u8, data}
 *   0x0003 single write  req: 0x01 item id, 0x02 {len u8, data}    resp: 0x02
 *   0x0004 group read    req: 0x01 group id u16       resp: 0x02, 0x03 group id, 0x04 {len u16, data}
 *   0x0005 group write   req: 0x01 group id, 0x02 {len u16, data}  resp: 0x02
 * QMI framing: {type u8 (0 request, 2 response), txn u16, msg id u16, length u16}, then TLVs
 * {type u8, len u16, value}, little endian.
 */
#define LOG_TAG "ef60-sns-regd"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/stat.h>

#include <linux/qrtr.h>
#include <log/log.h>

#include "sns_reg_layout.h"

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

#define REG_WORK "/data/vendor/sensors/sns.reg"
#define REG_WORK_TMP "/data/vendor/sensors/sns.reg.tmp"
#define REG_PERSIST "/mnt/vendor/persist/sensors/sns.reg" /* read-only source */
#define REG_DEFAULT "/vendor/etc/sensors/sns.reg" /* read-only source */

#define SNS_REG_SERVICE 271
#define SNS_REG_INSTANCE 2 /* QRTR instance = version (2) | instance (0) << 8 */

#define QMI_HDR 7
#define MAX_DATA 600 /* largest group is 256 bytes */

static uint8_t reg[SNS_REG_FILE_SIZE];

static int reg_load(const char *path)
{
	uint8_t buf[SNS_REG_FILE_SIZE + 1];
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	ssize_t n;

	if (fd < 0)
		return -1;
	n = read(fd, buf, sizeof(buf));
	close(fd);
	if (n != SNS_REG_FILE_SIZE) {
		ALOGW("%s: %zd bytes, expected %d; not used", path, n, SNS_REG_FILE_SIZE);
		return -1;
	}
	memcpy(reg, buf, SNS_REG_FILE_SIZE);
	return 0;
}

/* Store the in-memory image in the working copy: temporary file, fsync, rename. */
static void reg_save(void)
{
	int fd = open(REG_WORK_TMP, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0660);

	if (fd < 0) {
		ALOGE("cannot create %s: %s (registry kept in memory only)", REG_WORK_TMP, strerror(errno));
		return;
	}
	if (write(fd, reg, sizeof(reg)) != (ssize_t)sizeof(reg) || fsync(fd) < 0) {
		ALOGE("cannot write %s: %s", REG_WORK_TMP, strerror(errno));
		close(fd);
		unlink(REG_WORK_TMP);
		return;
	}
	close(fd);
	if (rename(REG_WORK_TMP, REG_WORK) < 0) {
		ALOGE("cannot rename %s: %s", REG_WORK_TMP, strerror(errno));
		unlink(REG_WORK_TMP);
	}
}

static int reg_init(void)
{
	if (!reg_load(REG_WORK)) {
		ALOGI("registry: working copy %s", REG_WORK);
		return 0;
	}
	if (!reg_load(REG_PERSIST)) {
		ALOGI("registry: seeding %s from %s", REG_WORK, REG_PERSIST);
	} else if (!reg_load(REG_DEFAULT)) {
		ALOGI("registry: seeding %s from %s", REG_WORK, REG_DEFAULT);
	} else {
		ALOGE("no usable registry image (%s, %s, %s)", REG_WORK, REG_PERSIST, REG_DEFAULT);
		return -1;
	}
	reg_save();
	return 0;
}

/* Find TLV `type` in a QMI body; returns the value pointer and its length, or NULL. */
static const uint8_t *tlv_find(const uint8_t *p, int n, int type, int *len)
{
	for (int o = 0; o + 3 <= n;) {
		int l = p[o + 1] | (p[o + 2] << 8);

		if (o + 3 + l > n)
			return NULL;
		if (p[o] == type) {
			*len = l;
			return p + o + 3;
		}
		o += 3 + l;
	}
	return NULL;
}

static int put_tlv(uint8_t *b, int type, const void *v, int len)
{
	b[0] = type;
	b[1] = len & 0xff;
	b[2] = len >> 8;
	memcpy(b + 3, v, len);
	return 3 + len;
}

/* Result TLV 0x02: {result u8 (0 ok, 1 failure), error u8}. */
static int put_result(uint8_t *b, int err)
{
	uint8_t r[2] = { err ? 1 : 0, err };

	return put_tlv(b, 0x02, r, 2);
}

/* Build the response body for one request; returns the body length. */
static int handle(int msg, const uint8_t *body, int blen, uint8_t *out)
{
	uint8_t tmp[MAX_DATA];
	const uint8_t *v, *d;
	unsigned int id = 0, i, size;
	int l = 0, dl, o = 0;

	v = tlv_find(body, blen, 0x01, &l);
	if (v && l >= 2)
		id = v[0] | (v[1] << 8);
	else
		v = NULL;

	switch (msg) {
	case 0x0001: { /* version, as the ADSP services answer it */
		static const uint8_t ver[4] = { 2, 0, 0, 0 }, max_id[2] = { 5, 0 };

		ALOGI("version request");
		o += put_result(out + o, 0);
		o += put_tlv(out + o, 0x03, ver, 4);
		o += put_tlv(out + o, 0x04, max_id, 2);
		return o;
	}
	case 0x0004: /* group read */
	case 0x0005: /* group write */
		for (i = 0; i < ARRAY_SIZE(sns_reg_groups); i++)
			if (sns_reg_groups[i].id == id)
				break;
		if (!v || i == ARRAY_SIZE(sns_reg_groups)) {
			ALOGW("group %s %u: unknown group", msg == 4 ? "read" : "write", id);
			return put_result(out, 3);
		}
		size = sns_reg_groups[i].size;
		if (size + 2 > MAX_DATA || sns_reg_groups[i].offset + size > sizeof(reg))
			return put_result(out, 3);
		if (msg == 0x0005) {
			d = tlv_find(body, blen, 0x02, &l);
			dl = d && l >= 2 ? d[0] | (d[1] << 8) : -1;
			if (dl < 0 || dl > l - 2 || dl > (int)size) {
				ALOGW("group write %u: bad length %d", id, dl);
				return put_result(out, 3);
			}
			if (memcmp(reg + sns_reg_groups[i].offset, d + 2, dl)) {
				memcpy(reg + sns_reg_groups[i].offset, d + 2, dl);
				reg_save();
			}
			ALOGI("group write %u: %d bytes", id, dl);
			return put_result(out, 0);
		}
		ALOGI("group read %u: %u bytes", id, size);
		o += put_result(out + o, 0);
		o += put_tlv(out + o, 0x03, v, 2);
		tmp[0] = size & 0xff;
		tmp[1] = size >> 8;
		memcpy(tmp + 2, reg + sns_reg_groups[i].offset, size);
		o += put_tlv(out + o, 0x04, tmp, 2 + size);
		return o;
	case 0x0002: /* single read */
	case 0x0003: /* single write */
		for (i = 0; i < ARRAY_SIZE(sns_reg_items); i++)
			if (sns_reg_items[i].id == id)
				break;
		if (!v || i == ARRAY_SIZE(sns_reg_items) || !sns_reg_items[i].size) {
			ALOGW("item %s %u: unknown item", msg == 2 ? "read" : "write", id);
			return put_result(out, 3);
		}
		size = sns_reg_items[i].size;
		if (size > 255 || sns_reg_items[i].offset + size > sizeof(reg))
			return put_result(out, 3);
		if (msg == 0x0003) {
			d = tlv_find(body, blen, 0x02, &l);
			if (!d || l < 1 || d[0] > l - 1 || d[0] != size) {
				ALOGW("item write %u: bad length", id);
				return put_result(out, 3);
			}
			if (memcmp(reg + sns_reg_items[i].offset, d + 1, size)) {
				memcpy(reg + sns_reg_items[i].offset, d + 1, size);
				reg_save();
			}
			ALOGI("item write %u: %u bytes", id, size);
			return put_result(out, 0);
		}
		ALOGI("item read %u: %u bytes", id, size);
		o += put_result(out + o, 0);
		o += put_tlv(out + o, 0x03, v, 2);
		tmp[0] = size;
		memcpy(tmp + 1, reg + sns_reg_items[i].offset, size);
		o += put_tlv(out + o, 0x04, tmp, 1 + size);
		return o;
	default:
		ALOGW("message 0x%04x (%d bytes) not handled", msg, blen);
		return put_result(out, 2);
	}
}

int main(void)
{
	struct sockaddr_qrtr sq, ctl, from;
	struct qrtr_ctrl_pkt pkt;
	uint8_t in[2048], out[QMI_HDR + MAX_DATA + 64];
	socklen_t sl = sizeof(sq);
	int fd, n;

	umask(007);
	if (reg_init() < 0)
		return 1;

	fd = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (fd < 0 || getsockname(fd, (struct sockaddr *)&sq, &sl) < 0) {
		ALOGE("AF_QIPCRTR socket: %s", strerror(errno));
		return 1;
	}
	/* Announce the service to the QRTR name service (no capability needed: the socket keeps its
	 * ephemeral port; only binding a port below QRTR_MIN_EPH_SOCKET requires CAP_NET_ADMIN). */
	ctl = sq;
	ctl.sq_port = QRTR_PORT_CTRL;
	memset(&pkt, 0, sizeof(pkt));
	pkt.cmd = QRTR_TYPE_NEW_SERVER;
	pkt.server.service = SNS_REG_SERVICE;
	pkt.server.instance = SNS_REG_INSTANCE;
	pkt.server.node = sq.sq_node;
	pkt.server.port = sq.sq_port;
	if (sendto(fd, &pkt, sizeof(pkt), 0, (struct sockaddr *)&ctl, sizeof(ctl)) < 0) {
		ALOGE("announcing service %d: %s", SNS_REG_SERVICE, strerror(errno));
		return 1;
	}
	ALOGI("service %d v2 announced on node %u port %u", SNS_REG_SERVICE, sq.sq_node, sq.sq_port);

	for (;;) {
		struct pollfd pfd = { fd, POLLIN, 0 };
		int msg, blen, o;

		if (poll(&pfd, 1, -1) < 0) {
			if (errno == EINTR)
				continue;
			ALOGE("poll: %s", strerror(errno));
			return 1;
		}
		sl = sizeof(from);
		n = recvfrom(fd, in, sizeof(in), 0, (struct sockaddr *)&from, &sl);
		if (n < 0) {
			if (errno == EINTR || errno == EAGAIN || errno == ENETRESET)
				continue;
			/* init restarts the service, which announces it again */
			ALOGE("recvfrom: %s", strerror(errno));
			return 1;
		}
		/* control packets (client/server notifications) and non-requests are ignored */
		if (n < QMI_HDR || from.sq_port == QRTR_PORT_CTRL || in[0] != 0)
			continue;
		msg = in[3] | (in[4] << 8);
		blen = in[5] | (in[6] << 8);
		if (blen > n - QMI_HDR)
			blen = n - QMI_HDR;

		o = handle(msg, in + QMI_HDR, blen, out + QMI_HDR);
		out[0] = 2; /* response */
		out[1] = in[1];
		out[2] = in[2];
		out[3] = in[3];
		out[4] = in[4];
		out[5] = o & 0xff;
		out[6] = o >> 8;
		if (sendto(fd, out, QMI_HDR + o, 0, (struct sockaddr *)&from, sizeof(from)) < 0)
			ALOGE("response to node %u port %u: %s", from.sq_node, from.sq_port, strerror(errno));
	}
}
