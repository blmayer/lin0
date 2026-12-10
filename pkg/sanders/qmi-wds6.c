/* IPv6-only WDS session on APN zap.vivo.com.br, bound to the IPA port. */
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
#include <unistd.h>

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
#define MUX_ID       1
#define AGG_QMAP     5	/* basic 4-byte MAP, IPA 2.6L */
#define AGG_QMAPV3   7
#define LINK_RAW_IP  2

static const char apn[] = "zap.vivo.com.br";
static const char rmnet_name[] = "rmnet0";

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

static int nl_put(char *buf, int off, int max, int type, const void *data, int len)
{
	struct rtattr *rta;
	int alen = RTA_LENGTH(len);
	if (off < 0 || off + RTA_ALIGN(alen) > max)
		return -1;
	rta = (struct rtattr *)(buf + off);
	rta->rta_type = (unsigned short)type;
	rta->rta_len = (unsigned short)alen;
	if (len)
		memcpy(RTA_DATA(rta), data, len);
	return off + RTA_ALIGN(alen);
}

static int nl_ack(int fd)
{
	char buf[512];
	struct nlmsghdr *nh;
	int n = recv(fd, buf, sizeof(buf), 0);
	if (n < (int)sizeof(*nh))
		return -1;
	nh = (struct nlmsghdr *)buf;
	if (nh->nlmsg_type == NLMSG_ERROR) {
		struct nlmsgerr *err = NLMSG_DATA(nh);
		if (err->error) {
			errno = -err->error;
			return -1;
		}
		return 0;
	}
	return 0;
}

static int nl_open(void)
{
	struct sockaddr_nl sa;
	int fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
	if (fd < 0)
		return -1;
	memset(&sa, 0, sizeof(sa));
	sa.nl_family = AF_NETLINK;
	if (bind(fd, (void *)&sa, sizeof(sa))) {
		close(fd);
		return -1;
	}
	return fd;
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
	e += put_qstr(elem + e, "rmnet0");
	e += put_u32_raw(elem + e, EP_EMBEDDED);
	e += put_u32_raw(elem + e, iface);
	n += put_tlv(body + n, 0x10, elem, e);

	n += dpm_hw_only(body + n, iface, rx, tx);

	e = 0;
	elem[e++] = 1;
	e += put_u32_raw(elem + e, EP_EMBEDDED);
	e += put_u32_raw(elem + e, MUX_ID);
	e += put_qstr(elem + e, "rmnet_data0");
	n += put_tlv(body + n, 0x12, elem, e);
	return n;
}

static int link_del(const char *name)
{
	char buf[128];
	struct nlmsghdr *nh;
	struct ifinfomsg *ifi;
	unsigned idx = if_nametoindex(name);
	int fd, rc;

	if (!idx)
		return 0;
	fd = nl_open();
	if (fd < 0)
		return -1;
	memset(buf, 0, sizeof(buf));
	nh = (struct nlmsghdr *)buf;
	nh->nlmsg_type = RTM_DELLINK;
	nh->nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;
	ifi = NLMSG_DATA(nh);
	ifi->ifi_family = AF_UNSPEC;
	ifi->ifi_index = (int)idx;
	nh->nlmsg_len = NLMSG_LENGTH(sizeof(*ifi));
	rc = send(fd, buf, nh->nlmsg_len, 0);
	if (rc < 0 || nl_ack(fd)) {
		close(fd);
		return -1;
	}
	close(fd);
	return 0;
}

static int rmnet_add(void)
{
	char buf[512];
	struct nlmsghdr *nh;
	struct ifinfomsg *ifi;
	struct rtattr *linkinfo, *data;
	struct ifla_rmnet_flags flags;
	uint32_t parent;
	uint16_t mux = MUX_ID;
	int fd, off, li, di;
	int rc;

	parent = if_nametoindex("rmnet_ipa0");
	if (!parent) {
		printf("rmnet_ipa0: %s\n", strerror(errno));
		return -1;
	}
	if (if_nametoindex(rmnet_name)) {
		/* Left over from an earlier call: drop it with its
		 * addresses and routes, which belong to that call.
		 */
		if (link_del(rmnet_name))
			printf("del %s: %s\n", rmnet_name, strerror(errno));
		else
			printf("deleted old %s\n", rmnet_name);
	}
	fd = nl_open();
	if (fd < 0) {
		printf("netlink: %s\n", strerror(errno));
		return -1;
	}
	memset(buf, 0, sizeof(buf));
	nh = (struct nlmsghdr *)buf;
	nh->nlmsg_type = RTM_NEWLINK;
	nh->nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE | NLM_F_EXCL;
	nh->nlmsg_seq = 1;
	ifi = NLMSG_DATA(nh);
	ifi->ifi_family = AF_UNSPEC;
	off = NLMSG_LENGTH(sizeof(*ifi));
	off = nl_put(buf, off, sizeof(buf), IFLA_IFNAME, rmnet_name, sizeof(rmnet_name));
	off = nl_put(buf, off, sizeof(buf), IFLA_LINK, &parent, 4);
	li = off;
	linkinfo = (struct rtattr *)(buf + off);
	linkinfo->rta_type = IFLA_LINKINFO;
	off += RTA_LENGTH(0);
	off = nl_put(buf, off, sizeof(buf), IFLA_INFO_KIND, "rmnet", 6);
	di = off;
	data = (struct rtattr *)(buf + off);
	data->rta_type = IFLA_INFO_DATA;
	off += RTA_LENGTH(0);
	off = nl_put(buf, off, sizeof(buf), IFLA_RMNET_MUX_ID, &mux, sizeof(mux));
	flags.flags = RMNET_FLAGS_INGRESS_DEAGGREGATION;
	flags.mask = RMNET_FLAGS_INGRESS_DEAGGREGATION;
	off = nl_put(buf, off, sizeof(buf), IFLA_RMNET_FLAGS, &flags, sizeof(flags));
	if (off < 0) {
		printf("rmnet attribute overflow\n");
		close(fd);
		return -1;
	}
	data->rta_len = (unsigned short)(off - di);
	off = di + RTA_ALIGN(data->rta_len);
	linkinfo->rta_len = (unsigned short)(off - li);
	off = li + RTA_ALIGN(linkinfo->rta_len);
	nh->nlmsg_len = (unsigned)off;
	rc = send(fd, buf, off, 0);
	if (rc < 0 || nl_ack(fd)) {
		printf("add %s mux %u: %s\n", rmnet_name, MUX_ID, strerror(errno));
		close(fd);
		return -1;
	}
	close(fd);
	printf("added %s on rmnet_ipa0 mux %u\n", rmnet_name, MUX_ID);
	return 0;
}

static int link_up(const char *name)
{
	char buf[128];
	struct nlmsghdr *nh;
	struct ifinfomsg *ifi;
	int fd, off, rc;
	unsigned ifindex = if_nametoindex(name);

	if (!ifindex)
		return -1;
	fd = nl_open();
	if (fd < 0)
		return -1;
	memset(buf, 0, sizeof(buf));
	nh = (struct nlmsghdr *)buf;
	nh->nlmsg_type = RTM_NEWLINK;
	nh->nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;
	ifi = NLMSG_DATA(nh);
	ifi->ifi_family = AF_UNSPEC;
	ifi->ifi_index = (int)ifindex;
	ifi->ifi_flags = IFF_UP;
	ifi->ifi_change = IFF_UP;
	off = NLMSG_LENGTH(sizeof(*ifi));
	nh->nlmsg_len = (unsigned)off;
	rc = send(fd, buf, off, 0);
	if (rc < 0 || nl_ack(fd)) {
		printf("link up %s: %s\n", name, strerror(errno));
		close(fd);
		return -1;
	}
	close(fd);
	printf("%s up\n", name);
	return 0;
}

static void write_sys(const char *path, const char *val)
{
	int fd = open(path, O_WRONLY);
	if (fd < 0) {
		printf("open %s: %s\n", path, strerror(errno));
		return;
	}
	if (write(fd, val, strlen(val)) < 0)
		printf("write %s: %s\n", path, strerror(errno));
	close(fd);
}

static int addr_add(unsigned ifindex, const uint8_t addr[16], int prefix)
{
	char buf[256];
	struct nlmsghdr *nh;
	struct ifaddrmsg *ifa;
	int fd, off, rc;

	fd = nl_open();
	if (fd < 0)
		return -1;
	memset(buf, 0, sizeof(buf));
	nh = (struct nlmsghdr *)buf;
	nh->nlmsg_type = RTM_NEWADDR;
	nh->nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE | NLM_F_REPLACE;
	ifa = NLMSG_DATA(nh);
	ifa->ifa_family = AF_INET6;
	ifa->ifa_prefixlen = (uint8_t)prefix;
	ifa->ifa_flags = IFA_F_NODAD;
	ifa->ifa_scope = (addr[0] == 0xfe && (addr[1] & 0xc0) == 0x80) ?
		RT_SCOPE_LINK : RT_SCOPE_UNIVERSE;
	ifa->ifa_index = ifindex;
	off = NLMSG_LENGTH(sizeof(*ifa));
	off = nl_put(buf, off, sizeof(buf), IFA_LOCAL, addr, 16);
	off = nl_put(buf, off, sizeof(buf), IFA_ADDRESS, addr, 16);
	nh->nlmsg_len = (unsigned)off;
	rc = send(fd, buf, off, 0);
	if (rc < 0 || nl_ack(fd)) {
		printf("addr add: %s\n", strerror(errno));
		close(fd);
		return -1;
	}
	close(fd);
	print_ipv6("assigned", addr, 17);
	return 0;
}

static int addr_del(unsigned ifindex, const uint8_t addr[16], int prefix)
{
	char buf[256];
	struct nlmsghdr *nh;
	struct ifaddrmsg *ifa;
	int fd, off, rc;

	fd = nl_open();
	if (fd < 0)
		return -1;
	memset(buf, 0, sizeof(buf));
	nh = (struct nlmsghdr *)buf;
	nh->nlmsg_type = RTM_DELADDR;
	nh->nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;
	ifa = NLMSG_DATA(nh);
	ifa->ifa_family = AF_INET6;
	ifa->ifa_prefixlen = (uint8_t)prefix;
	ifa->ifa_index = ifindex;
	off = NLMSG_LENGTH(sizeof(*ifa));
	off = nl_put(buf, off, sizeof(buf), IFA_LOCAL, addr, 16);
	nh->nlmsg_len = (unsigned)off;
	rc = send(fd, buf, off, 0);
	rc = (rc < 0 || nl_ack(fd)) ? -1 : 0;
	close(fd);
	return rc;
}

static int route_add(unsigned ifindex, const uint8_t gw[16])
{
	char buf[256];
	struct nlmsghdr *nh;
	struct rtmsg *rt;
	int fd, off, rc;
	int any = 0;
	int i;

	for (i = 0; i < 16; i++)
		any |= gw[i];
	if (!any)
		return 0;
	fd = nl_open();
	if (fd < 0)
		return -1;
	memset(buf, 0, sizeof(buf));
	nh = (struct nlmsghdr *)buf;
	nh->nlmsg_type = RTM_NEWROUTE;
	nh->nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE | NLM_F_REPLACE;
	rt = NLMSG_DATA(nh);
	rt->rtm_family = AF_INET6;
	rt->rtm_table = RT_TABLE_MAIN;
	rt->rtm_protocol = RTPROT_STATIC;
	rt->rtm_scope = RT_SCOPE_UNIVERSE;
	rt->rtm_type = RTN_UNICAST;
	off = NLMSG_LENGTH(sizeof(*rt));
	off = nl_put(buf, off, sizeof(buf), RTA_GATEWAY, gw, 16);
	off = nl_put(buf, off, sizeof(buf), RTA_OIF, &ifindex, 4);
	nh->nlmsg_len = (unsigned)off;
	rc = send(fd, buf, off, 0);
	if (rc < 0 || nl_ack(fd)) {
		printf("default route: %s\n", strerror(errno));
		close(fd);
		return -1;
	}
	close(fd);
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
	char body[256];
	int fd, off = 0, i;

	for (i = 0; i < n; i++) {
		char ip[64];
		if (addr_any(dns[i]))
			continue;
		format_ipv6(ip, sizeof(ip), dns[i]);
		off += snprintf(body + off, sizeof(body) - off,
				"nameserver %s\n", ip);
		printf("dns %s\n", ip);
	}
	if (!off)
		return;
	fd = open("/etc/resolv.conf", O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0) {
		printf("resolv.conf: %s\n", strerror(errno));
		return;
	}
	if (write(fd, body, off) != off)
		printf("resolv.conf write: %s\n", strerror(errno));
	close(fd);
}

static int same_prefix(const uint8_t *a, const uint8_t *b, int bits)
{
	int i;

	for (i = 0; bits > 0; i++, bits -= 8) {
		uint8_t m = bits >= 8 ? 0xff : (uint8_t)(0xff << (8 - bits));
		if ((a[i] ^ b[i]) & m)
			return 0;
	}
	return 1;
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
		/* Holder re-check: only act when the prefix moved. */
		ifindex = if_nametoindex(rmnet_name);
		if (!have_addr || !ifindex)
			return 0;
		/* The modem makes up a new interface ID on every query; the
		 * network routes the whole prefix, so only that counts. */
		if (prefix == cur_prefix && same_prefix(addr, cur_addr, prefix))
			return 0;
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
	write_sys("/proc/sys/net/ipv6/conf/rmnet0/accept_ra", "2");
	write_sys("/proc/sys/net/ipv6/conf/rmnet0/autoconf", "0");
	/* Parent must be up or rmnet_ipa0 counts every packet as tx_dropped. */
	if (link_up("rmnet_ipa0"))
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
	out = fopen("/var/log/wds-stats.txt", "w");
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

static void event(const char *msg)
{
	FILE *f = fopen("/var/log/wds6-events.txt", "a");
	FILE *u;
	char up[32] = "?";

	if (!f)
		return;
	u = fopen("/proc/uptime", "r");
	if (u) {
		if (fscanf(u, "%31s", up) != 1)
			up[0] = 0;
		fclose(u);
	}
	fprintf(f, "%s %s\n", up, msg);
	fclose(f);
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
 * and swaps the rmnet0 address when the network hands out a new prefix.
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
		f = fopen("/run/qmi-wds6.pid", "w");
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
	event("call up");
	for (;; tick++) {
		int reconf = 0;
		int st = pkt_status(sock, node, port, txn++, &reconf);

		if (st < 0) {
			if (++silent >= 6) {
				event("modem not answering, ending call");
				break;
			}
		} else {
			silent = 0;
		}
		if (st == 1 || st == 3) {
			if (++down >= 2) {
				event(st == 1 ? "network disconnected the call" :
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
				event("new prefix from the network");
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
					event(msg);
					break;
				}
				if (tx_ok - w_tx >= STALL_MIN && rx_ok == w_rx) {
					snprintf(msg, sizeof(msg), "stalled: modem sent "
						 "%ld packets, got nothing back", tx_ok - w_tx);
					event(msg);
					break;
				}
				w_ap = -1; /* start the next window */
			}
		}
		sleep(5);
	}
	/* Leave nothing that looks connected. */
	link_del(rmnet_name);
	unlink("/run/qmi-wds6.pid");
	_exit(1);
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
	if (getenv("QMI_AGG"))
		agg = (uint32_t)strtoul(getenv("QMI_AGG"), NULL, 0);
	printf("ipv6-only apn %s mux %u\n", apn, MUX_ID);
	if (!read_u32_file("/sys/class/net/rmnet_ipa0/device/modem/rx_endpoint_id", &rx))
		printf("rx endpoint %u\n", rx);
	if (!read_u32_file("/sys/class/net/rmnet_ipa0/device/modem/tx_endpoint_id", &tx))
		printf("tx endpoint %u\n", tx);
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
		n += put_u8(body + n, 0x11, MUX_ID);
		snprintf(label, sizeof(label),
			 "bind-mux embedded iface %u mux %u", iface, MUX_ID);
		rc = call(sock, wds_node, wds_port, &txn, WDS_BIND_MUX,
			  body, n, reply, sizeof(reply), 8, label);
		if (rc == 17) {
			n += put_u32(body + n, 0x13, 1);
			snprintf(label, sizeof(label),
				 "bind-mux embedded iface %u mux %u tethered",
				 iface, MUX_ID);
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
	n = put_u32(body, 0x01, 1);
	call(sock, wds_node, wds_port, &txn, WDS_BIND_SUB, body, n,
	     reply, sizeof(reply), 8, "bind-subscription primary");

	n = put_u8(body, 0x01, family);
	call(sock, wds_node, wds_port, &txn, WDS_FAMILY, body, n,
	     reply, sizeof(reply), 8, "set-ip-family ipv6");

	n = 0;
	n += put_tlv(body + n, 0x14, apn, (int)sizeof(apn));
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
	hold_client(sock, wds_node, wds_port, txn);
	return 0;
}
