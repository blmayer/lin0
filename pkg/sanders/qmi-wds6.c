/* Data session for one line of /etc/modem. Addresses go through modem-addr. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/if_link.h>
#include <linux/netlink.h>
#include <linux/qrtr.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <grp.h>
#include <pwd.h>
#include <sys/wait.h>
#include <unistd.h>
#include "qmi-hook.h"
#include "qmi-sms.h"
#include "panel-log.h"

#define QMI_REQUEST  0
#define QMI_RESPONSE 2
#define WDS_START    0x0020
#define WDS_LIST     0x002a
#define WDS_SETTINGS 0x002b
#define WDS_GET      0x002d
#define WDS_PKT_STATUS 0x0022
#define WDS_FAMILY   0x004d
#define WDS_BIND_MUX 0x00a2
#define WDS_BIND_SUB 0x00af
#define WDA_SET_FMT  0x0020
#define DPM_OPEN     0x0020
#define IP_IPV6      6
#define EP_EMBEDDED  4
#define AGG_QMAP     5	/* basic 4-byte MAP, IPA 2.6L */
#define AGG_QMAPV3   7
#define LINK_RAW_IP  2

static char apn[64];
static char rmnet_name[32];
static char cfg_parent[32];
static char cfg_user[32];
static char before_user[160];
static char sms_dir[256];
static int mux_id;
static int cfg_family;
static uint32_t cfg_sub = 1;

/* Address this run put on rmnet0, so the holder can swap it when the
 * network hands out a new one.
 */
static uint8_t cur_addr[16];
static int cur_prefix;

struct qmi_hdr {
	uint8_t type;
	uint16_t txn;
	uint16_t msg;
	uint16_t len;
} __attribute__((packed));

struct ep_info {
	uint32_t type;
	uint32_t iface;
} __attribute__((packed));

static uint32_t ld32(const void *p)
{
	uint32_t v;
	memcpy(&v, p, 4);
	return v;
}

static uint16_t ru16(const uint8_t *p)
{
	return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t ru32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
		((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static const char *qmi_error(uint16_t e)
{
	switch (e) {
	case 0: return "none";
	case 1: return "malformed";
	case 10: return "invalid-profile";
	case 14: return "call-failed";
	case 16: return "not-provisioned";
	case 17: return "missing-arg";
	case 19: return "arg-too-long";
	case 25: return "device-unsupported";
	case 26: return "no-effect";
	case 70: return "invalid-operation";
	case 90: return "incompatible-state";
	default: return "unknown";
	}
}

static const char *pdp_name(uint8_t t)
{
	switch (t) {
	case 0: return "ipv4";
	case 1: return "ppp";
	case 2: return "ipv6";
	case 3: return "ipv4v6";
	default: return "other";
	}
}

static void set_timeout(int sock, int sec)
{
	struct timeval tv;
	tv.tv_sec = sec;
	tv.tv_usec = 0;
	setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
}

static int lookup(int sock, uint32_t want, uint32_t *node, uint32_t *port,
		  const char *name)
{
	struct sockaddr_qrtr sq;
	struct qrtr_ctrl_pkt pkt;
	socklen_t sl = sizeof(sq);
	uint8_t buf[4096];
	int found = 0;

	set_timeout(sock, 1);
	if (getsockname(sock, (void *)&sq, &sl) || sq.sq_family != AF_QIPCRTR)
		return -1;
	memset(&pkt, 0, sizeof(pkt));
	pkt.cmd = QRTR_TYPE_NEW_LOOKUP;
	sq.sq_port = QRTR_PORT_CTRL;
	if (sendto(sock, &pkt, sizeof(pkt), 0, (void *)&sq, sizeof(sq)) < 0)
		return -1;
	for (;;) {
		struct sockaddr_qrtr from;
		socklen_t fl = sizeof(from);
		int n = recvfrom(sock, buf, sizeof(buf), 0, (void *)&from, &fl);
		uint32_t service, instance;
		if (n < 0)
			break;
		if (from.sq_port != QRTR_PORT_CTRL || n < (int)sizeof(pkt))
			continue;
		memcpy(&pkt, buf, sizeof(pkt));
		if (ld32(&pkt.cmd) != QRTR_TYPE_NEW_SERVER)
			continue;
		service = ld32(&pkt.server.service);
		instance = ld32(&pkt.server.instance) >> 8;
		if (!service && !instance &&
		    !ld32(&pkt.server.node) && !ld32(&pkt.server.port))
			break;
		if (service == want && !found) {
			*node = ld32(&pkt.server.node);
			*port = ld32(&pkt.server.port);
			found = 1;
			printf("%s at node %u port %u\n", name, *node, *port);
			fflush(stdout);
		}
	}
	return found ? 0 : -1;
}

static int transact(int sock, uint32_t node, uint32_t port, uint16_t txn,
		    uint16_t msg, const uint8_t *body, int body_len,
		    uint8_t *out, int out_cap)
{
	uint8_t buf[512];
	struct qmi_hdr hdr;
	struct sockaddr_qrtr sq;
	int i;

	if (sizeof(hdr) + body_len > sizeof(buf))
		return -1;
	memset(&hdr, 0, sizeof(hdr));
	hdr.type = QMI_REQUEST;
	hdr.txn = txn;
	hdr.msg = msg;
	hdr.len = (uint16_t)body_len;
	memcpy(buf, &hdr, sizeof(hdr));
	if (body_len)
		memcpy(buf + sizeof(hdr), body, body_len);
	memset(&sq, 0, sizeof(sq));
	sq.sq_family = AF_QIPCRTR;
	sq.sq_node = node;
	sq.sq_port = port;
	if (sendto(sock, buf, sizeof(hdr) + body_len, 0, (void *)&sq, sizeof(sq)) < 0)
		return -1;
	for (i = 0; i < 20; i++) {
		struct sockaddr_qrtr from;
		socklen_t fl = sizeof(from);
		struct qmi_hdr rh;
		int n = recvfrom(sock, out, out_cap, 0, (void *)&from, &fl);
		if (n < 0)
			return -1;
		if (from.sq_node != node || from.sq_port != port || n < (int)sizeof(rh))
			continue;
		memcpy(&rh, out, sizeof(rh));
		if (rh.type == QMI_RESPONSE && rh.txn == txn && rh.msg == msg)
			return n;
	}
	return -1;
}

static int put_tlv(uint8_t *dst, uint8_t type, const void *v, int n)
{
	dst[0] = type;
	dst[1] = (uint8_t)(n & 0xff);
	dst[2] = (uint8_t)((n >> 8) & 0xff);
	if (n)
		memcpy(dst + 3, v, n);
	return 3 + n;
}

static int put_u8(uint8_t *dst, uint8_t type, uint8_t v)
{
	return put_tlv(dst, type, &v, 1);
}

static int put_u32(uint8_t *dst, uint8_t type, uint32_t v)
{
	return put_tlv(dst, type, &v, 4);
}

static int result_of(const uint8_t *buf, int n, uint16_t *err)
{
	const uint8_t *p, *end;
	*err = 0;
	if (n < (int)sizeof(struct qmi_hdr))
		return -1;
	p = buf + sizeof(struct qmi_hdr);
	end = buf + n;
	while (p + 3 <= end) {
		uint8_t type = p[0];
		uint16_t ln = ru16(p + 1);
		p += 3;
		if (p + ln > end)
			return -1;
		if (type == 0x02 && ln >= 4) {
			if (ru16(p) == 0)
				return 0;
			*err = ru16(p + 2);
			return 1;
		}
		p += ln;
	}
	return -1;
}

static void print_ipv6(const char *name, const uint8_t *p, int n)
{
	int i;
	printf("  %s:", name);
	for (i = 0; i < 16 && i < n; i += 2)
		printf("%s%02x%02x", i ? ":" : " ", p[i], p[i + 1]);
	if (n >= 17)
		printf("/%u", p[16]);
	printf("\n");
}

static void print_tlvs(const uint8_t *buf, int n)
{
	const uint8_t *p, *end;
	p = buf + sizeof(struct qmi_hdr);
	end = buf + n;
	while (p + 3 <= end) {
		uint8_t type = p[0];
		uint16_t ln = ru16(p + 1);
		uint16_t i;
		p += 3;
		if (p + ln > end)
			break;
		if (type == 0x02) {
			p += ln;
			continue;
		}
		if (type == 0x01 && ln >= 4) {
			printf("  packet-data-handle: %u\n", ru32(p));
			p += ln;
			continue;
		}
		if (type == 0x10 && ln >= 2)
			printf("  call-end-reason: %u\n", ru16(p));
		if (type == 0x11 && ln >= 4) {
			printf("  verbose-call-end: type %u reason %u\n",
			       ru16(p), ru16(p + 2));
			p += ln;
			continue;
		}
		if ((type == 0x25 || type == 0x26 || type == 0x27 || type == 0x28) &&
		    ln >= 16) {
			const char *name = "ipv6";
			if (type == 0x25) name = "address";
			if (type == 0x26) name = "gateway";
			if (type == 0x27) name = "dns1";
			if (type == 0x28) name = "dns2";
			print_ipv6(name, p, ln);
			p += ln;
			continue;
		}
		printf("  tlv 0x%02x:", type);
		for (i = 0; i < ln && i < 32; i++)
			printf(" %02x", p[i]);
		printf("\n");
		p += ln;
	}
}

/* 0 success, >0 QMI error, -1 no usable response. */
static int say(const char *what, const uint8_t *buf, int n)
{
	uint16_t err = 0;
	int rc;
	if (n < 0) {
		printf("%s: no response\n", what);
		fflush(stdout);
		return -1;
	}
	rc = result_of(buf, n, &err);
	if (rc == 0)
		printf("%s: success\n", what);
	else if (rc == 1)
		printf("%s: failed, %s (%u)\n", what, qmi_error(err), err);
	else
		printf("%s: no result\n", what);
	print_tlvs(buf, n);
	fflush(stdout);
	if (rc == 0)
		return 0;
	if (rc == 1)
		return err ? (int)err : -1;
	return -1;
}

static int read_u32_file(const char *path, uint32_t *out)
{
	FILE *f = fopen(path, "r");
	unsigned v;
	if (!f)
		return -1;
	if (fscanf(f, "%u", &v) != 1) {
		fclose(f);
		return -1;
	}
	fclose(f);
	*out = v;
	return 0;
}

static int call(int sock, uint32_t node, uint32_t port, uint16_t *txn,
		uint16_t msg, const uint8_t *body, int n, uint8_t *reply,
		int cap, int timeout, const char *what)
{
	int rn;
	set_timeout(sock, timeout);
	rn = transact(sock, node, port, (*txn)++, msg, body, n, reply, cap);
	return say(what, reply, rn);
}

static void walk_profiles(int sock, uint32_t node, uint32_t port, uint16_t *txn,
			  uint8_t *best)
{
	uint8_t body[64];
	uint8_t reply[1024];
	uint8_t indexes[16];
	int nindex = 0;
	int n, rn, i;
	uint8_t ptype = 0;
	uint8_t exact = 0;
	uint8_t fallback = 0;
	const uint8_t *p, *end;

	*best = 0;
	n = put_u8(body, 0x10, ptype);
	set_timeout(sock, 8);
	rn = transact(sock, node, port, (*txn)++, WDS_LIST, body, n, reply, sizeof(reply));
	if (say("profile-list 3gpp", reply, rn) != 0)
		return;
	p = reply + sizeof(struct qmi_hdr);
	end = reply + rn;
	while (p + 3 <= end) {
		uint8_t type = p[0];
		uint16_t ln = ru16(p + 1);
		const uint8_t *v, *vend;
		p += 3;
		if (p + ln > end)
			break;
		v = p;
		vend = p + ln;
		p += ln;
		if (type != 0x01 || ln < 1)
			continue;
		{
			uint8_t count = v[0];
			const uint8_t *q = v + 1;
			int k;
			for (k = 0; k < count && q + 2 <= vend && nindex < 16; k++) {
				uint8_t pt = q[0];
				uint8_t idx = q[1];
				q += 2;
				printf("  profile type %u index %u", pt, idx);
				if (q < vend && *q) {
					printf(" name %.*s", (int)(vend - q), (const char *)q);
					while (q < vend && *q)
						q++;
				}
				if (q < vend && *q == 0)
					q++;
				printf("\n");
				indexes[nindex++] = idx;
			}
		}
	}
	fflush(stdout);
	for (i = 0; i < nindex; i++) {
		uint8_t id[2];
		const uint8_t *s;
		char apn_got[64];
		int pdp = -1;
		apn_got[0] = 0;
		id[0] = 0;
		id[1] = indexes[i];
		n = put_tlv(body, 0x01, id, 2);
		set_timeout(sock, 8);
		rn = transact(sock, node, port, (*txn)++, WDS_SETTINGS, body, n,
			      reply, sizeof(reply));
		uint16_t perr = 0;
		if (rn < 0 || result_of(reply, rn, &perr) != 0) {
			printf("  profile %u settings unavailable\n", indexes[i]);
			continue;
		}
		s = reply + sizeof(struct qmi_hdr);
		end = reply + rn;
		while (s + 3 <= end) {
			uint8_t type = s[0];
			uint16_t ln = ru16(s + 1);
			s += 3;
			if (s + ln > end)
				break;
			if (type == 0x11 && ln >= 1)
				pdp = s[0];
			if (type == 0x14 && ln > 0 && ln < sizeof(apn_got)) {
				memcpy(apn_got, s, ln);
				apn_got[ln] = 0;
				if (apn_got[ln - 1] == 0)
					apn_got[ln - 1] = 0;
			}
			s += ln;
		}
		printf("  profile %u pdp %s apn %s\n", indexes[i],
		       pdp < 0 ? "?" : pdp_name((uint8_t)pdp),
		       apn_got[0] ? apn_got : "(empty)");
		if ((pdp == 2 || pdp == 3) && apn_got[0] && !strcmp(apn_got, apn))
			exact = indexes[i];
		else if ((pdp == 2 || pdp == 3) && !apn_got[0] && !fallback)
			fallback = indexes[i];
	}
	*best = exact ? exact : fallback;
	if (*best)
		printf("using profile %u for ipv6\n", *best);
	else
		printf("no ipv6-capable profile; start uses the apn string\n");
	fflush(stdout);
}

static int addr_fd = -1;

/* One line to modem-addr, which is root. Reply is "ok" or "err". */
static int root_line(const char *line)
{
	char buf[128];
	int n = 0, c;

	if (addr_fd < 0) {
		struct sockaddr_un sa;

		addr_fd = socket(AF_UNIX, SOCK_STREAM, 0);
		if (addr_fd < 0)
			return -1;
		memset(&sa, 0, sizeof(sa));
		sa.sun_family = AF_UNIX;
		snprintf(sa.sun_path, sizeof(sa.sun_path), "/run/modem-addr.sock");
		if (connect(addr_fd, (void *)&sa, sizeof(sa))) {
			close(addr_fd);
			addr_fd = -1;
			return -1;
		}
	}
	if (write(addr_fd, line, strlen(line)) < 0 || write(addr_fd, "\n", 1) != 1) {
		close(addr_fd);
		addr_fd = -1;
		return -1;
	}
	while (n < (int)sizeof(buf) - 1) {
		c = (int)read(addr_fd, buf + n, 1);
		if (c <= 0)
			break;
		if (buf[n] == '\n')
			break;
		n += c;
	}
	buf[n] = 0;
	return strncmp(buf, "ok", 2) ? -1 : 0;
}

static int put_u32_raw(uint8_t *d, uint32_t v)
{
	memcpy(d, &v, 4);
	return 4;
}

/* QMI IDL strings are a uint8 length plus bytes, without a trailing NUL. */
static int put_qstr(uint8_t *d, const char *s)
{
	int n = (int)strlen(s);
	d[0] = (uint8_t)n;
	memcpy(d + 1, s, (size_t)n);
	return 1 + n;
}

static int dpm_hw_only(uint8_t *body, uint32_t iface, uint32_t rx, uint32_t tx)
{
	uint8_t elem[32];
	int e = 0;

	/* dpm_hw_data_port_info: ep_id, consumer_pipe_num, producer_pipe_num.
	 * Downstream rmnet_ipa RMNET_IOCTL_GET_EP_PAIR gives consumer =
	 * APPS_LAN_WAN_PROD (tx, 4) and producer = APPS_WAN_CONS (rx, 5).
	 * This used to send rx first, the pipes swapped.
	 */
	elem[e++] = 1;
	e += put_u32_raw(elem + e, EP_EMBEDDED);
	e += put_u32_raw(elem + e, iface);
	e += put_u32_raw(elem + e, tx);
	e += put_u32_raw(elem + e, rx);
	return put_tlv(body, 0x11, elem, e);
}

/* Stock tabasco netmgr opens the IPA port through DPM before WDS. */
static int dpm_open_body(uint8_t *body, uint32_t iface, uint32_t rx, uint32_t tx)
{
	uint8_t elem[80];
	int n = 0;
	int e;

	e = 0;
	elem[e++] = 1;
	e += put_qstr(elem + e, rmnet_name);
	e += put_u32_raw(elem + e, EP_EMBEDDED);
	e += put_u32_raw(elem + e, iface);
	n += put_tlv(body + n, 0x10, elem, e);

	n += dpm_hw_only(body + n, iface, rx, tx);

	e = 0;
	elem[e++] = 1;
	e += put_u32_raw(elem + e, EP_EMBEDDED);
	e += put_u32_raw(elem + e, mux_id);
	e += put_qstr(elem + e, "rmnet_data0");
	n += put_tlv(body + n, 0x12, elem, e);
	return n;
}

static int link_del(const char *name)
{
	char cmd[64];

	snprintf(cmd, sizeof(cmd), "down %s", name);
	return root_line(cmd);
}

static int rmnet_add(void)
{
	char cmd[96];

	if (if_nametoindex(rmnet_name)) {
		if (link_del(rmnet_name))
			printf("del %s failed\n", rmnet_name);
		else
			printf("deleted old %s\n", rmnet_name);
	}
	snprintf(cmd, sizeof(cmd), "link %s %s %d", rmnet_name, cfg_parent, mux_id);
	if (root_line(cmd)) {
		printf("add %s mux %d failed\n", rmnet_name, mux_id);
		return -1;
	}
	printf("added %s on %s mux %d\n", rmnet_name, cfg_parent, mux_id);
	return 0;
}

static int link_up(const char *name)
{
	char cmd[64];

	snprintf(cmd, sizeof(cmd), "up %s", name);
	if (root_line(cmd)) {
		printf("link up %s failed\n", name);
		return -1;
	}
	printf("%s up\n", name);
	return 0;
}

static void format_ipv6(char *dst, int cap, const uint8_t a[16]);

static int addr_add(unsigned ifindex, const uint8_t addr[16], int prefix)
{
	char cmd[96], ip[64];

	(void)ifindex;
	format_ipv6(ip, sizeof(ip), addr);
	snprintf(cmd, sizeof(cmd), "addr %s %s/%d", rmnet_name, ip, prefix);
	if (root_line(cmd)) {
		printf("addr add failed\n");
		return -1;
	}
	print_ipv6("assigned", addr, 17);
	return 0;
}

static int addr_del(unsigned ifindex, const uint8_t addr[16], int prefix)
{
	char cmd[96], ip[64];

	(void)ifindex;
	format_ipv6(ip, sizeof(ip), addr);
	snprintf(cmd, sizeof(cmd), "addr-del %s %s/%d", rmnet_name, ip, prefix);
	return root_line(cmd);
}

static int route_add(unsigned ifindex, const uint8_t gw[16])
{
	char cmd[96], ip[64];
	int i, any = 0;

	(void)ifindex;
	for (i = 0; i < 16; i++)
		any |= gw[i];
	if (!any)
		return 0;
	format_ipv6(ip, sizeof(ip), gw);
	snprintf(cmd, sizeof(cmd), "route %s %s", rmnet_name, ip);
	if (root_line(cmd)) {
		printf("default route failed\n");
		return -1;
	}
	print_ipv6("default via", gw, 16);
	return 0;
}

static void show_addrs(void)
{
	FILE *f = fopen("/proc/net/if_inet6", "r");
	char line[256];
	if (!f)
		return;
	printf("if_inet6:\n");
	while (fgets(line, sizeof(line), f))
		fputs(line, stdout);
	fclose(f);
	fflush(stdout);
}

static void format_ipv6(char *dst, int cap, const uint8_t a[16])
{
	snprintf(dst, cap,
		 "%02x%02x:%02x%02x:%02x%02x:%02x%02x:"
		 "%02x%02x:%02x%02x:%02x%02x:%02x%02x",
		 (unsigned)a[0], (unsigned)a[1], (unsigned)a[2],
		 (unsigned)a[3], (unsigned)a[4], (unsigned)a[5],
		 (unsigned)a[6], (unsigned)a[7], (unsigned)a[8],
		 (unsigned)a[9], (unsigned)a[10], (unsigned)a[11],
		 (unsigned)a[12], (unsigned)a[13], (unsigned)a[14],
		 (unsigned)a[15]);
}

static int addr_any(const uint8_t a[16])
{
	int i, any = 0;
	for (i = 0; i < 16; i++)
		any |= a[i];
	return !any;
}

static void write_resolv(const uint8_t dns[][16], int n)
{
	char cmd[160];
	int i, used = 0;

	snprintf(cmd, sizeof(cmd), "dns");
	for (i = 0; i < n; i++) {
		char ip[64];
		if (addr_any(dns[i]))
			continue;
		format_ipv6(ip, sizeof(ip), dns[i]);
		snprintf(cmd + strlen(cmd), sizeof(cmd) - strlen(cmd), " %s", ip);
		printf("dns %s\n", ip);
		used = 1;
	}
	if (used && root_line(cmd))
		printf("resolv.conf failed\n");
}

static int take_ipv6(const uint8_t *buf, int n, int fresh)
{
	const uint8_t *p, *end;
	uint8_t addr[16], gw[16], dns[2][16];
	int prefix = 64;
	int have_addr = 0, have_gw = 0, ndns = 0;
	unsigned ifindex;

	memset(addr, 0, sizeof(addr));
	memset(gw, 0, sizeof(gw));
	memset(dns, 0, sizeof(dns));
	p = buf + sizeof(struct qmi_hdr);
	end = buf + n;
	while (p + 3 <= end) {
		uint8_t type = p[0];
		uint16_t ln = ru16(p + 1);
		p += 3;
		if (p + ln > end)
			break;
		if (type == 0x25 && ln >= 16) {
			memcpy(addr, p, 16);
			if (ln >= 17 && p[16] >= 1 && p[16] <= 128)
				prefix = p[16];
			have_addr = 1;
		}
		if (type == 0x26 && ln >= 16) {
			memcpy(gw, p, 16);
			have_gw = 1;
		}
		if ((type == 0x27 || type == 0x28) && ln >= 16 && ndns < 2)
			memcpy(dns[ndns++], p, 16);
		p += ln;
	}
	if (!fresh) {
		/* Holder re-check. The carrier can hand out a new address
		 * inside the same prefix; DNS publishes the whole address. */
		ifindex = if_nametoindex(rmnet_name);
		if (!have_addr || !ifindex)
			return 0;
		if (prefix == cur_prefix && memcmp(addr, cur_addr, 16) == 0)
			return 0;
		/* The kernel rejects the default route while the device is down. */
		link_up(cfg_parent);
		link_up(rmnet_name);
		if (!addr_any(cur_addr))
			addr_del(ifindex, cur_addr, cur_prefix);
		addr_add(ifindex, addr, prefix);
		memcpy(cur_addr, addr, 16);
		cur_prefix = prefix;
		if (have_gw)
			route_add(ifindex, gw);
		write_resolv(dns, ndns);
		return 1;
	}
	write_resolv(dns, ndns);
	if (have_addr) {
		char ip[64];
		format_ipv6(ip, sizeof(ip), addr);
		printf("addr %s/%d\n", ip, prefix);
		fflush(stdout);
	}
	if (have_gw) {
		char ip[64];
		format_ipv6(ip, sizeof(ip), gw);
		printf("gw %s\n", ip);
		fflush(stdout);
	}
	if (rmnet_add())
		return -1;
	/* QMI_HOLD=1 leaves rmnet0 down so the kernel does not transmit
	 * until a later command. Bringing it up here was followed by a
	 * reset with no TX log.
	 */
	if (getenv("QMI_HOLD")) {
		printf("hold: rmnet0 left down\n");
		show_addrs();
		return 0;
	}
	/* Routes from router advertisements, but no SLAAC address: the
	 * modem's address (set below, swapped by the holder when the
	 * prefix moves) is the only one, so the panel and DNS agree. */
	{
		char cmd[64];
		snprintf(cmd, sizeof(cmd), "sys %s accept_ra 2", rmnet_name);
		root_line(cmd);
		snprintf(cmd, sizeof(cmd), "sys %s autoconf 0", rmnet_name);
		root_line(cmd);
	}
	/* Parent must be up or rmnet_ipa0 counts every packet as tx_dropped. */
	if (link_up(cfg_parent))
		return -1;
	if (link_up(rmnet_name))
		return -1;
	ifindex = if_nametoindex(rmnet_name);
	if (have_addr) {
		addr_add(ifindex, addr, prefix);
		memcpy(cur_addr, addr, 16);
		cur_prefix = prefix;
		printf("  prefix %d\n", prefix);
	}
	if (have_gw)
		route_add(ifindex, gw);
	show_addrs();
	return 0;
}

#define WDS_PKT_STATS 0x0024

/* Modem-side packet counters for this client's bearer, rewritten in
 * /var/log/wds-stats.txt every 5 s (one line, so it never grows). tx is uplink the modem received
 * from the AP and sent, rx is downlink from the network.
 */
/* Also hands back the modem's tx_ok/rx_ok (-1 when not reported), which
 * the holder's stall check uses. */
static void log_stats(int sock, uint32_t node, uint32_t port, uint16_t txn,
		      long *tx_ok, long *rx_ok)
{
	static const struct { uint8_t t; const char *name; } f[] = {
		{ 0x10, "tx_ok" }, { 0x11, "rx_ok" }, { 0x12, "tx_err" },
		{ 0x13, "rx_err" }, { 0x1d, "tx_drop" }, { 0x1e, "rx_drop" },
	};
	uint8_t body[16], reply[512];
	const uint8_t *p, *end;
	FILE *out;
	int n, i;

	*tx_ok = *rx_ok = -1;
	n = put_u32(body, 0x01, 0x3ff);
	set_timeout(sock, 3);
	n = transact(sock, node, port, txn, WDS_PKT_STATS, body, n,
		     reply, sizeof(reply));
	out = fopen("/run/modem/stats", "w");
	if (!out)
		return;
	{
		FILE *u = fopen("/proc/uptime", "r");
		char up[32] = "?";
		if (u) {
			if (fscanf(u, "%31s", up) != 1)
				up[0] = 0;
			fclose(u);
		}
		fprintf(out, "%s", up);
	}
	if (n <= (int)sizeof(struct qmi_hdr)) {
		fprintf(out, " no-reply\n");
		fclose(out);
		return;
	}
	p = reply + sizeof(struct qmi_hdr);
	end = reply + n;
	while (p + 3 <= end) {
		uint8_t t = p[0];
		uint16_t ln = ru16(p + 1);
		p += 3;
		if (p + ln > end)
			break;
		/* 0xffffffff is the modem's "not counted", not an error count. */
		for (i = 0; i < (int)(sizeof(f) / sizeof(f[0])); i++)
			if (f[i].t == t && ln >= 4 && ru32(p) != 0xffffffffu)
				fprintf(out, " %s %u", f[i].name, ru32(p));
		if (t == 0x10 && ln >= 4 && ru32(p) != 0xffffffffu)
			*tx_ok = (long)ru32(p);
		if (t == 0x11 && ln >= 4 && ru32(p) != 0xffffffffu)
			*rx_ok = (long)ru32(p);
		if ((t == 0x19 || t == 0x1a) && ln >= 8)
			fprintf(out, " %s %u", t == 0x19 ? "tx_bytes" : "rx_bytes",
				ru32(p));
		p += ln;
	}
	fprintf(out, "\n");
	fclose(out);
}

static long link_tx_packets(void)
{
	char path[128];
	long v = -1;
	FILE *f;

	snprintf(path, sizeof(path), "/sys/class/net/%s/statistics/tx_packets",
		 rmnet_name);
	f = fopen(path, "r");
	if (f) {
		if (fscanf(f, "%ld", &v) != 1)
			v = -1;
		fclose(f);
	}
	return v;
}

static void event(const char *ind, const char *hook, const char *msg)
{
	FILE *f;
	FILE *u;
	char up[32] = "?";
	int hc = qmi_hook(ind, msg, 0);

	/* The indication hook can stop the named hook. Absent counts as go. */
	if (hc == -1 || hc == 0)
		hc = qmi_hook(hook, msg, 0);
	f = fopen("/run/modem/events", "a");
	if (!f)
		return;
	u = fopen("/proc/uptime", "r");
	if (u) {
		if (fscanf(u, "%31s", up) != 1)
			up[0] = 0;
		fclose(u);
	}
	fprintf(f, "%s %s", up, msg);
	if (hc == -2)
		fprintf(f, " (hook timeout)");
	else if (hc >= 0)
		fprintf(f, " (hook %d)", hc);
	fprintf(f, "\n");
	fclose(f);
	{
		char line[192];

		if (hc == -2)
			snprintf(line, sizeof(line), "%s (hook timeout)", msg);
		else if (hc >= 0)
			snprintf(line, sizeof(line), "%s (hook %d)", msg, hc);
		else
			snprintf(line, sizeof(line), "%s", msg);
		panel_log("modem", line);
	}
}

/* WDS Get Packet Service Status: TLV 0x01 is the connection status
 * (1 disconnected, 2 connected, 3 suspended, 4 authenticating) and a
 * reconfiguration-required flag. Returns the status, or -1 with no
 * answer.
 */
static int pkt_status(int sock, uint32_t node, uint32_t port, uint16_t txn,
		      int *reconf)
{
	uint8_t reply[256];
	const uint8_t *p, *end;
	uint16_t err;
	int n;

	set_timeout(sock, 3);
	n = transact(sock, node, port, txn, WDS_PKT_STATUS, NULL, 0,
		     reply, sizeof(reply));
	if (n <= (int)sizeof(struct qmi_hdr) || result_of(reply, n, &err) != 0)
		return -1;
	p = reply + sizeof(struct qmi_hdr);
	end = reply + n;
	while (p + 3 <= end) {
		uint8_t t = p[0];
		uint16_t ln = ru16(p + 1);
		p += 3;
		if (p + ln > end)
			break;
		if (t == 0x01 && ln >= 1) {
			*reconf = ln >= 2 && p[1];
			return p[0];
		}
		p += ln;
	}
	return -1;
}

/* The forked holder keeps the WDS client (the call lives as long as
 * this socket) and watches it: it exits when the network drops the
 * call or the modem stops answering, so ipa-session can dial again,
 * and swaps the rmnet0 address when the network hands out a new one.
 */
static void hold_client(int sock, uint32_t node, uint32_t port, uint16_t txn)
{
	pid_t pid = fork();
	FILE *f;
	int down = 0, silent = 0, tick = 0;
	/* Stall check: a "connected" call can stop carrying traffic. Over each
	 * 3-minute window, end the call if the AP sent packets that never
	 * reached the modem, or the modem sent packets and got nothing back.
	 * An idle link moves none of the counters, so it never trips this. */
	enum { STALL_TICKS = 36, STALL_MIN = 10 };
	long w_ap = -1, w_tx = -1, w_rx = -1;
	int w_start = 0;

	if (pid < 0) {
		printf("fork: %s\n", strerror(errno));
		printf("session ends when this process exits\n");
		return;
	}
	if (pid > 0) {
		printf("wds client held by pid %d\n", (int)pid);
		f = fopen("/run/modem/pid", "w");
		if (f) {
			fprintf(f, "%d\n", (int)pid);
			fclose(f);
		}
		close(sock);
		fflush(stdout);
		return;
	}
	setsid();
	signal(SIGHUP, SIG_IGN);
	signal(SIGINT, SIG_IGN);
	close(0);
	close(1);
	close(2);
	/* stdio on /dev/null: helpers still printf. */
	if (open("/dev/null", O_RDWR) == 0) {
		dup2(0, 1);
		dup2(0, 2);
	}
	sms_setup(sms_dir);
	event("wds", "call-up", "call up");
	for (;; tick++) {
		int reconf = 0;
		int st = pkt_status(sock, node, port, txn++, &reconf);

		if (st < 0) {
			if (++silent >= 6) {
				event("wds", "call-down", "modem not answering, ending call");
				break;
			}
		} else {
			silent = 0;
		}
		if (st == 1 || st == 3) {
			if (++down >= 2) {
				event("wds", "call-down", st == 1 ? "network disconnected the call" :
				      "call suspended, ending it");
				break;
			}
		} else if (st == 2) {
			down = 0;
		}
		if (st == 2 && (reconf || tick % 12 == 0)) {
			uint8_t body[16], reply[1024];
			int n = put_u32(body, 0x10, 0x0000ffff);
			set_timeout(sock, 5);
			n = transact(sock, node, port, txn++, WDS_GET, body, n,
				     reply, sizeof(reply));
			if (n > (int)sizeof(struct qmi_hdr) &&
			    take_ipv6(reply, n, 0) == 1)
				event("wds", "ip-changed", "new address from the network");
		}
		{
			long tx_ok, rx_ok, ap = link_tx_packets();
			char msg[160];

			log_stats(sock, node, port, txn++, &tx_ok, &rx_ok);
			if (st != 2 || ap < 0 || tx_ok < 0 || rx_ok < 0) {
				w_ap = -1;
			} else if (w_ap < 0) {
				w_ap = ap;
				w_tx = tx_ok;
				w_rx = rx_ok;
				w_start = tick;
			} else if (tick - w_start >= STALL_TICKS) {
				if (ap - w_ap >= STALL_MIN && tx_ok == w_tx) {
					snprintf(msg, sizeof(msg), "stalled: %ld packets "
						 "sent, none reached the modem", ap - w_ap);
					event("wds", "stalled", msg);
					break;
				}
				if (tx_ok - w_tx >= STALL_MIN && rx_ok == w_rx) {
					snprintf(msg, sizeof(msg), "stalled: modem sent "
						 "%ld packets, got nothing back", tx_ok - w_tx);
					event("wds", "stalled", msg);
					break;
				}
				w_ap = -1; /* start the next window */
			}
		}
		sms_poll(5000);
	}
	/* Leave nothing that looks connected. */
	link_del(rmnet_name);
	unlink("/run/modem/pid");
	_exit(1);
}

static int config_word(char **p, char **out)
{
	while (**p == ' ' || **p == '\t')
		(*p)++;
	if (!**p || **p == '\n' || **p == '#')
		return 0;
	*out = *p;
	while (**p && **p != ' ' && **p != '\t' && **p != '\n' && **p != '#')
		(*p)++;
	if (**p) {
		**p = 0;
		(*p)++;
	}
	return 1;
}

static int load_config(void)
{
	FILE *f;
	char line[256];
	int got = 0;

	f = fopen("/etc/modem", "r");
	if (!f) {
		fprintf(stderr, "modem: open /etc/modem: %s\n", strerror(errno));
		return -1;
	}
	while (fgets(line, sizeof(line), f)) {
		char *p = line, *w[16];
		int n = 0, i;

		if (line[0] == '#' || line[0] == '\n')
			continue;
		while (n < 16 && config_word(&p, &w[n]))
			n++;
		if (n < 2)
			continue;
		if (!strcmp(w[0], "user")) {
			snprintf(cfg_user, sizeof(cfg_user), "%s", w[1]);
		} else if (!strcmp(w[0], "before-user")) {
			before_user[0] = 0;
			for (i = 1; i < n; i++) {
				size_t len = strlen(before_user);
				int wr = snprintf(before_user + len,
						  sizeof(before_user) - len,
						  "%s%s", len ? " " : "", w[i]);
				if (wr < 0 || (size_t)wr >= sizeof(before_user) - len)
					break;
			}
		} else if (!strcmp(w[0], "apn")) {
			if (got) {
				fprintf(stderr, "modem: only the first apn line is started\n");
				continue;
			}
			snprintf(apn, sizeof(apn), "%s", w[1]);
			for (i = 2; i + 1 < n; i += 2) {
				if (!strcmp(w[i], "family"))
					cfg_family = atoi(w[i + 1]);
				else if (!strcmp(w[i], "iface"))
					snprintf(rmnet_name, sizeof(rmnet_name), "%s", w[i + 1]);
				else if (!strcmp(w[i], "mux"))
					mux_id = atoi(w[i + 1]);
				else if (!strcmp(w[i], "parent"))
					snprintf(cfg_parent, sizeof(cfg_parent), "%s", w[i + 1]);
				else if (!strcmp(w[i], "sub"))
					cfg_sub = strcmp(w[i + 1], "secondary") ? 1 : 2;
			}
			got = 1;
		}
	}
	fclose(f);
	if (!cfg_user[0] || !got || !rmnet_name[0] || !cfg_parent[0] || mux_id <= 0) {
		fprintf(stderr, "modem: /etc/modem needs user, and apn with iface, mux, parent\n");
		return -1;
	}
	if (cfg_family != 6) {
		fprintf(stderr, "modem: only family 6 is implemented\n");
		return -1;
	}
	return 0;
}

/* Root until the address is up and the before-user hook has run.
 * The binary is /bin/modem, owned by root. */
static int drop_user(void)
{
	struct passwd *pw;
	uid_t uid = geteuid();

	pw = getpwnam(cfg_user);
	if (!pw || pw->pw_uid == 0)
		return -1;
	snprintf(sms_dir, sizeof(sms_dir), "%s/.local/share/sms", pw->pw_dir);
	setenv("HOME", pw->pw_dir, 1);
	setenv("USER", pw->pw_name, 1);
	setenv("LOGNAME", pw->pw_name, 1);
	if (uid == pw->pw_uid)
		return 0;
	if (uid != 0 || initgroups(pw->pw_name, pw->pw_gid) ||
	    setgid(pw->pw_gid) || setuid(pw->pw_uid)) {
		fprintf(stderr, "modem: cannot become %s\n", cfg_user);
		return -1;
	}
	return 0;
}

/* /etc/modem: before-user COMMAND. The call is up, we are still root. */
static void run_before_user(void)
{
	pid_t pid;
	int st;

	if (!before_user[0])
		return;
	if (geteuid() != 0) {
		printf("before-user skipped, not root\n");
		return;
	}
	printf("before-user: %s\n", before_user);
	fflush(stdout);
	pid = fork();
	if (pid < 0) {
		printf("before-user fork: %s\n", strerror(errno));
		return;
	}
	if (pid == 0) {
		execl("/bin/sh", "sh", "-c", before_user, (char *)NULL);
		_exit(127);
	}
	while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
		;
	if (WIFEXITED(st))
		printf("before-user exit %d\n", WEXITSTATUS(st));
	else
		printf("before-user did not exit\n");
}

int main(void)
{
	uint32_t wds_node = 0, wds_port = 0, wda_node = 0, wda_port = 0;
	uint32_t dpm_node = 0, dpm_port = 0;
	uint32_t rx = 5, tx = 4, iface = 0, opened = 0, agg = 0;
	uint32_t candidates[4];
	int nc = 0, c, dpm_ok = 0;
	uint8_t body[256];
	uint8_t reply[1024];
	uint8_t best = 0;
	uint8_t family = IP_IPV6;
	uint16_t txn = 1;
	int sock, n, rc, bound = 0;
	struct ep_info ep;

	setvbuf(stdout, NULL, _IOLBF, 0);
	if (load_config())
		return 1;
	if (geteuid() != 0) {
		fprintf(stderr, "modem: must be started as root\n");
		return 1;
	}
	family = (uint8_t)cfg_family;
	if (getenv("QMI_AGG"))
		agg = (uint32_t)strtoul(getenv("QMI_AGG"), NULL, 0);
	printf("ipv6-only apn %s mux %u\n", apn, mux_id);
	{
		char ep[96];
		snprintf(ep, sizeof(ep), "/sys/class/net/%s/device/modem/rx_endpoint_id", cfg_parent);
		if (!read_u32_file(ep, &rx))
			printf("rx endpoint %u\n", rx);
		snprintf(ep, sizeof(ep), "/sys/class/net/%s/device/modem/tx_endpoint_id", cfg_parent);
		if (!read_u32_file(ep, &tx))
			printf("tx endpoint %u\n", tx);
	}
	candidates[nc++] = 1;
	if (tx != 1)
		candidates[nc++] = tx;
	if (rx != 1 && rx != tx)
		candidates[nc++] = rx;

	sock = socket(AF_QIPCRTR, SOCK_DGRAM, 0);
	if (sock < 0) {
		perror("socket");
		return 1;
	}
	if (lookup(sock, 1, &wds_node, &wds_port, "wds")) {
		fprintf(stderr, "WDS service 1 not found\n");
		return 1;
	}
	if (lookup(sock, 26, &wda_node, &wda_port, "wda"))
		printf("wda service 26 not found\n");
	if (lookup(sock, 47, &dpm_node, &dpm_port, "dpm"))
		printf("dpm service 47 not found\n");

	walk_profiles(sock, wds_node, wds_port, &txn, &best);

	if (dpm_port && !getenv("QMI_NODPM")) {
		for (c = 0; c < nc && !dpm_ok; c++) {
			char label[64];
			iface = candidates[c];
			/* ModemManager (mm-port-qmi.c dpm_open_port), which
			 * carries data on msm8953 with ipa2-lite, sends only the
			 * hardware data port. QMI_DPM_FULL=1 adds the control
			 * and software data ports stock netmgr sends.
			 */
			if (getenv("QMI_DPM_FULL"))
				n = dpm_open_body(body, iface, rx, tx);
			else
				n = dpm_hw_only(body, iface, rx, tx);
			snprintf(label, sizeof(label),
				 "dpm-open-port iface %u modem-rx %u modem-tx %u", iface, tx, rx);
			rc = call(sock, dpm_node, dpm_port, &txn, DPM_OPEN,
				  body, n, reply, sizeof(reply), 8, label);
			if (rc == 19) {
				n = dpm_hw_only(body, iface, rx, tx);
				snprintf(label, sizeof(label),
					 "dpm-open-hw iface %u modem-rx %u modem-tx %u", iface, tx, rx);
				rc = call(sock, dpm_node, dpm_port, &txn, DPM_OPEN,
					  body, n, reply, sizeof(reply), 8, label);
			}
			if (rc == 0 || rc == 26) {
				dpm_ok = 1;
				opened = iface;
			}
		}
	}
	if (dpm_ok) {
		candidates[0] = opened;
		nc = 1;
	}

	for (c = 0; c < nc && !bound; c++) {
		char label[80];
		iface = candidates[c];
		ep.type = EP_EMBEDDED;
		ep.iface = iface;
		if (wda_port && !getenv("QMI_NOFMT")) {
			n = 0;
			n += put_u8(body + n, 0x10, 0);
			n += put_u32(body + n, 0x11, LINK_RAW_IP);
			/* Aggregation off. QMAP and QMAP v3 both made the
			 * modem reset the SoC a few seconds after the bearer.
			 */
			/* QMI_AGG=5 selects QMAP for uplink and downlink,
			 * as stock rmnet over IPA uses. Default 0 (none).
			 */
			n += put_u32(body + n, 0x12, agg);
			n += put_u32(body + n, 0x13, agg);
			if (agg) {
				/* ModemManager's defaults: downlink aggregation
				 * max datagrams 32 and max size 32768. Without
				 * them this modem reports 1 datagram / 63 bytes.
				 */
				n += put_u32(body + n, 0x15, 32);
				n += put_u32(body + n, 0x16, 32768);
			}
			n += put_tlv(body + n, 0x17, &ep, sizeof(ep));
			snprintf(label, sizeof(label),
				 "set-data-format raw-ip aggregation %u iface %u",
				 agg, iface);
			call(sock, wda_node, wda_port, &txn, WDA_SET_FMT,
			     body, n, reply, sizeof(reply), 8, label);
		}
		n = 0;
		n += put_tlv(body + n, 0x10, &ep, sizeof(ep));
		n += put_u8(body + n, 0x11, mux_id);
		snprintf(label, sizeof(label),
			 "bind-mux embedded iface %u mux %u", iface, mux_id);
		rc = call(sock, wds_node, wds_port, &txn, WDS_BIND_MUX,
			  body, n, reply, sizeof(reply), 8, label);
		if (rc == 17) {
			n += put_u32(body + n, 0x13, 1);
			snprintf(label, sizeof(label),
				 "bind-mux embedded iface %u mux %u tethered",
				 iface, mux_id);
			rc = call(sock, wds_node, wds_port, &txn, WDS_BIND_MUX,
				  body, n, reply, sizeof(reply), 8, label);
		}
		if (rc == 0 || rc == 26)
			bound = 1;
	}
	if (!bound)
		printf("bind-mux failed on every endpoint; starting anyway\n");

	/* Bind this WDS client to the primary SIM subscription. The
	 * msm8953 QRTR setups that carry data (vintage_net_qmi on FP3+) do
	 * this before Start Network; best effort, older firmware lacks it.
	 */
	n = put_u32(body, 0x01, cfg_sub);
	call(sock, wds_node, wds_port, &txn, WDS_BIND_SUB, body, n,
	     reply, sizeof(reply), 8, cfg_sub == 2 ?
	     "bind-subscription secondary" : "bind-subscription primary");

	n = put_u8(body, 0x01, family);
	call(sock, wds_node, wds_port, &txn, WDS_FAMILY, body, n,
	     reply, sizeof(reply), 8, "set-ip-family ipv6");

	n = 0;
	n += put_tlv(body + n, 0x14, apn, (int)strlen(apn) + 1);
	n += put_u8(body + n, 0x19, family);
	if (best)
		n += put_u8(body + n, 0x31, best);
	rc = call(sock, wds_node, wds_port, &txn, WDS_START, body, n,
		  reply, sizeof(reply), 40, "start-network ipv6");
	if (rc != 0 && best) {
		n = 0;
		n += put_u8(body + n, 0x19, family);
		n += put_u8(body + n, 0x31, best);
		rc = call(sock, wds_node, wds_port, &txn, WDS_START, body, n,
			  reply, sizeof(reply), 40, "start-network ipv6 profile");
	}
	if (rc != 0)
		return 1;

	{
		uint32_t mask = 0x0000ffff;
		int gn;
		uint8_t saved[1024];
		n = put_u32(body, 0x10, mask);
		set_timeout(sock, 8);
		gn = transact(sock, wds_node, wds_port, txn++, WDS_GET, body, n,
			      reply, sizeof(reply));
		if (say("current-settings", reply, gn) == 0 && gn > 0) {
			memcpy(saved, reply, (size_t)gn);
			take_ipv6(saved, gn, 1);
		}
	}
	run_before_user();
	if (drop_user())
		return 1;
	hold_client(sock, wds_node, wds_port, txn);
	return 0;
}
