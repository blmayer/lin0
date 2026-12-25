/* Install and remove the packet interface for one data call.
 *
 * Root listens on /run/modem-addr.sock. The user session sends one
 * line per request and reads "ok" or "err ...". It does not speak QMI.
 *
 *   link IFACE PARENT MUX
 *   up IFACE
 *   down IFACE
 *   addr IFACE ADDR/PREFIX
 *   addr-del IFACE ADDR/PREFIX
 *   route IFACE GATEWAY
 *   dns ADDR [ADDR]
 *   sys IFACE accept_ra|autoconf VALUE
 *
 *   tcc -B/lib/tcc -I/include -O2 -o /bin/modem-addr modem-addr.c
 */
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/if_link.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <pwd.h>
#include <stdint.h>
#include <stdio.h>
#include "panel-log.h"
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define SOCK_PATH "/run/modem-addr.sock"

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
		memcpy(RTA_DATA(rta), data, (size_t)len);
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

static int good_name(const char *s)
{
	int n = 0;

	if (!s || !*s)
		return 0;
	for (; *s; s++, n++) {
		if (n >= IFNAMSIZ - 1)
			return 0;
		if (!isalnum((unsigned char)*s) && *s != '_' && *s != '-' && *s != '.')
			return 0;
	}
	return 1;
}

static int link_up_down(const char *name, int up)
{
	char buf[128];
	struct nlmsghdr *nh;
	struct ifinfomsg *ifi;
	unsigned idx = if_nametoindex(name);
	int fd, rc;

	if (!idx)
		return up ? -1 : 0;
	fd = nl_open();
	if (fd < 0)
		return -1;
	memset(buf, 0, sizeof(buf));
	nh = (struct nlmsghdr *)buf;
	nh->nlmsg_type = up ? RTM_NEWLINK : RTM_DELLINK;
	nh->nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;
	ifi = NLMSG_DATA(nh);
	ifi->ifi_family = AF_UNSPEC;
	ifi->ifi_index = (int)idx;
	if (up) {
		ifi->ifi_flags = IFF_UP;
		ifi->ifi_change = IFF_UP;
	}
	nh->nlmsg_len = NLMSG_LENGTH(sizeof(*ifi));
	rc = send(fd, buf, nh->nlmsg_len, 0);
	if (rc < 0 || nl_ack(fd)) {
		close(fd);
		return -1;
	}
	close(fd);
	return 0;
}

static int link_add(const char *name, const char *parent, int mux)
{
	char buf[512];
	struct nlmsghdr *nh;
	struct ifinfomsg *ifi;
	struct rtattr *linkinfo, *data;
	struct ifla_rmnet_flags flags;
	uint32_t pidx;
	uint16_t mux_id = (uint16_t)mux;
	int fd, off, li, di, rc;
	char ifn[IFNAMSIZ];

	if (!good_name(name) || !good_name(parent) || mux <= 0)
		return -1;
	pidx = if_nametoindex(parent);
	if (!pidx)
		return -1;
	if (if_nametoindex(name) && link_up_down(name, 0))
		return -1;
	fd = nl_open();
	if (fd < 0)
		return -1;
	memset(buf, 0, sizeof(buf));
	nh = (struct nlmsghdr *)buf;
	nh->nlmsg_type = RTM_NEWLINK;
	nh->nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE | NLM_F_EXCL;
	nh->nlmsg_seq = 1;
	ifi = NLMSG_DATA(nh);
	ifi->ifi_family = AF_UNSPEC;
	off = NLMSG_LENGTH(sizeof(*ifi));
	snprintf(ifn, sizeof(ifn), "%s", name);
	off = nl_put(buf, off, (int)sizeof(buf), IFLA_IFNAME, ifn, (int)strlen(ifn) + 1);
	off = nl_put(buf, off, (int)sizeof(buf), IFLA_LINK, &pidx, 4);
	li = off;
	linkinfo = (struct rtattr *)(buf + off);
	linkinfo->rta_type = IFLA_LINKINFO;
	off += RTA_LENGTH(0);
	off = nl_put(buf, off, (int)sizeof(buf), IFLA_INFO_KIND, "rmnet", 6);
	di = off;
	data = (struct rtattr *)(buf + off);
	data->rta_type = IFLA_INFO_DATA;
	off += RTA_LENGTH(0);
	off = nl_put(buf, off, (int)sizeof(buf), IFLA_RMNET_MUX_ID, &mux_id, (int)sizeof(mux_id));
	flags.flags = RMNET_FLAGS_INGRESS_DEAGGREGATION;
	flags.mask = RMNET_FLAGS_INGRESS_DEAGGREGATION;
	off = nl_put(buf, off, (int)sizeof(buf), IFLA_RMNET_FLAGS, &flags, (int)sizeof(flags));
	if (off < 0) {
		close(fd);
		return -1;
	}
	data->rta_len = (unsigned short)(off - di);
	off = di + RTA_ALIGN(data->rta_len);
	linkinfo->rta_len = (unsigned short)(off - li);
	off = li + RTA_ALIGN(linkinfo->rta_len);
	nh->nlmsg_len = (unsigned)off;
	rc = send(fd, buf, (size_t)off, 0);
	if (rc < 0 || nl_ack(fd)) {
		close(fd);
		return -1;
	}
	close(fd);
	return 0;
}

static int parse_addr(const char *text, struct in6_addr *out, int *prefix)
{
	char tmp[80];
	char *sl;

	snprintf(tmp, sizeof(tmp), "%s", text);
	sl = strchr(tmp, '/');
	if (sl) {
		*sl = 0;
		*prefix = atoi(sl + 1);
		if (*prefix < 1 || *prefix > 128)
			return -1;
	} else {
		*prefix = 128;
	}
	return inet_pton(AF_INET6, tmp, out) == 1 ? 0 : -1;
}

static int addr_op(const char *iface, const char *text, int del)
{
	struct in6_addr a;
	char buf[256];
	struct nlmsghdr *nh;
	struct ifaddrmsg *ifa;
	int prefix = 64, fd, off, rc;
	unsigned idx = if_nametoindex(iface);

	if (!idx || parse_addr(text, &a, &prefix))
		return -1;
	fd = nl_open();
	if (fd < 0)
		return -1;
	memset(buf, 0, sizeof(buf));
	nh = (struct nlmsghdr *)buf;
	nh->nlmsg_type = del ? RTM_DELADDR : RTM_NEWADDR;
	nh->nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;
	if (!del)
		nh->nlmsg_flags |= NLM_F_CREATE | NLM_F_REPLACE;
	ifa = NLMSG_DATA(nh);
	ifa->ifa_family = AF_INET6;
	ifa->ifa_prefixlen = (uint8_t)prefix;
	ifa->ifa_index = idx;
	if (!del) {
		ifa->ifa_flags = IFA_F_NODAD;
		ifa->ifa_scope = (a.s6_addr[0] == 0xfe && (a.s6_addr[1] & 0xc0) == 0x80)
			? RT_SCOPE_LINK : RT_SCOPE_UNIVERSE;
	}
	off = NLMSG_LENGTH(sizeof(*ifa));
	off = nl_put(buf, off, (int)sizeof(buf), IFA_LOCAL, &a, 16);
	if (!del)
		off = nl_put(buf, off, (int)sizeof(buf), IFA_ADDRESS, &a, 16);
	nh->nlmsg_len = (unsigned)off;
	rc = send(fd, buf, (size_t)off, 0);
	if (rc < 0 || nl_ack(fd)) {
		close(fd);
		return -1;
	}
	close(fd);
	return 0;
}

/* dst NULL is the default route via gw. Otherwise dst/dst_len is on-link. */
static int nl_route(unsigned idx, const struct in6_addr *dst, int dst_len,
		    const struct in6_addr *gw)
{
	char buf[256];
	struct nlmsghdr *nh;
	struct rtmsg *rt;
	int oif = (int)idx, fd, off, rc;

	fd = nl_open();
	if (fd < 0)
		return -1;
	memset(buf, 0, sizeof(buf));
	nh = (struct nlmsghdr *)buf;
	nh->nlmsg_type = RTM_NEWROUTE;
	nh->nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE | NLM_F_REPLACE;
	rt = NLMSG_DATA(nh);
	rt->rtm_family = AF_INET6;
	rt->rtm_dst_len = (unsigned char)dst_len;
	rt->rtm_table = RT_TABLE_MAIN;
	rt->rtm_protocol = RTPROT_STATIC;
	rt->rtm_scope = RT_SCOPE_UNIVERSE;
	rt->rtm_type = RTN_UNICAST;
	off = NLMSG_LENGTH(sizeof(*rt));
	if (dst)
		off = nl_put(buf, off, (int)sizeof(buf), RTA_DST, dst, 16);
	if (gw)
		off = nl_put(buf, off, (int)sizeof(buf), RTA_GATEWAY, gw, 16);
	off = nl_put(buf, off, (int)sizeof(buf), RTA_OIF, &oif, 4);
	if (off < 0) {
		close(fd);
		errno = EMSGSIZE;
		return -1;
	}
	nh->nlmsg_len = (unsigned)off;
	rc = send(fd, buf, (size_t)off, 0);
	if (rc < 0 || nl_ack(fd)) {
		close(fd);
		return -1;
	}
	close(fd);
	return 0;
}

static int route_add(const char *iface, const char *gwtext)
{
	struct in6_addr gw;
	int prefix = 128;
	unsigned idx = if_nametoindex(iface);
	int linklocal;

	if (!idx || parse_addr(gwtext, &gw, &prefix)) {
		errno = EINVAL;
		return -1;
	}
	/* A global next hop is rejected until it has an on-link route.
	 * Link-local next hops are accepted with only the device. */
	linklocal = gw.s6_addr[0] == 0xfe && (gw.s6_addr[1] & 0xc0) == 0x80;
	if (!linklocal)
		nl_route(idx, &gw, 128, NULL);
	return nl_route(idx, NULL, 0, &gw);
}

static int write_dns(int ntok, char **tok)
{
	char body[256];
	int fd, off = 0, i;

	for (i = 1; i < ntok && off < (int)sizeof(body) - 48; i++) {
		struct in6_addr a;
		char ip[64];
		int prefix;

		if (parse_addr(tok[i], &a, &prefix))
			return -1;
		if (!inet_ntop(AF_INET6, &a, ip, sizeof(ip)))
			return -1;
		off += snprintf(body + off, sizeof(body) - (size_t)off, "nameserver %s\n", ip);
	}
	if (off <= 0)
		return 0;
	fd = open("/etc/resolv.conf", O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0)
		return -1;
	if (write(fd, body, (size_t)off) != off) {
		close(fd);
		return -1;
	}
	close(fd);
	return 0;
}

static int write_sys(const char *iface, const char *key, const char *val)
{
	char path[128];
	int fd;

	if (!good_name(iface))
		return -1;
	if (strcmp(key, "accept_ra") && strcmp(key, "autoconf"))
		return -1;
	snprintf(path, sizeof(path), "/proc/sys/net/ipv6/conf/%s/%s", iface, key);
	fd = open(path, O_WRONLY);
	if (fd < 0)
		return -1;
	if (write(fd, val, strlen(val)) < 0) {
		close(fd);
		return -1;
	}
	close(fd);
	return 0;
}

static int reply(int fd, int rc)
{
	const char *s = rc ? "err\n" : "ok\n";
	return (int)write(fd, s, strlen(s)) < 0 ? -1 : 0;
}

static int one_line(int fd, char *line)
{
	char *tok[8];
	int n = 0, rc = -1;
	char *p = line;

	while (*p && n < 8) {
		while (*p == ' ' || *p == '\t')
			p++;
		if (!*p || *p == '\n')
			break;
		tok[n++] = p;
		while (*p && *p != ' ' && *p != '\t' && *p != '\n')
			p++;
		if (*p) {
			*p = 0;
			p++;
		}
	}
	if (n < 1)
		return reply(fd, -1);
	if (!strcmp(tok[0], "link") && n == 4)
		rc = link_add(tok[1], tok[2], atoi(tok[3]));
	else if (!strcmp(tok[0], "up") && n == 2 && good_name(tok[1]))
		rc = link_up_down(tok[1], 1);
	else if (!strcmp(tok[0], "down") && n == 2 && good_name(tok[1]))
		rc = link_up_down(tok[1], 0);
	else if (!strcmp(tok[0], "addr") && n == 3 && good_name(tok[1]))
		rc = addr_op(tok[1], tok[2], 0);
	else if (!strcmp(tok[0], "addr-del") && n == 3 && good_name(tok[1]))
		rc = addr_op(tok[1], tok[2], 1);
	else if (!strcmp(tok[0], "route") && n == 3 && good_name(tok[1]))
		rc = route_add(tok[1], tok[2]);
	else if (!strcmp(tok[0], "dns") && n >= 2)
		rc = write_dns(n, tok);
	else if (!strcmp(tok[0], "sys") && n == 4)
		rc = write_sys(tok[1], tok[2], tok[3]);
	{
		char msg[96];

		if (rc && errno)
			snprintf(msg, sizeof(msg), "%s -> err: %s", tok[0], strerror(errno));
		else
			snprintf(msg, sizeof(msg), "%s -> %s", tok[0], rc ? "err" : "ok");
		fprintf(stderr, "[addr] %s\n", msg);
		panel_log("addr", msg);
	}
	return reply(fd, rc);
}

static void serve(int fd)
{
	char buf[512];
	int n = 0;

	for (;;) {
		char line[256];
		int c, i;

		while (n < (int)sizeof(buf) && !memchr(buf, '\n', (size_t)n)) {
			c = (int)read(fd, buf + n, sizeof(buf) - (size_t)n);
			if (c <= 0)
				return;
			n += c;
		}
		i = 0;
		while (i < n && buf[i] != '\n')
			i++;
		if (i >= n || i >= (int)sizeof(line))
			return;
		memcpy(line, buf, (size_t)i);
		line[i] = 0;
		n -= i + 1;
		memmove(buf, buf + i + 1, (size_t)n);
		if (one_line(fd, line))
			return;
	}
}

static int socket_user(void)
{
	FILE *f;
	char line[128], user[32];
	struct passwd *pw;

	user[0] = 0;
	f = fopen("/etc/modem", "r");
	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f)) {
		if (strncmp(line, "user ", 5) && strncmp(line, "user\t", 5))
			continue;
		if (sscanf(line + 5, "%31s", user) == 1)
			break;
	}
	fclose(f);
	pw = user[0] ? getpwnam(user) : NULL;
	return pw ? (int)pw->pw_uid : -1;
}

int main(void)
{
	struct sockaddr_un sa;
	int s, uid, one = 1;

	memset(&sa, 0, sizeof(sa));
	sa.sun_family = AF_UNIX;
	snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", SOCK_PATH);
	unlink(SOCK_PATH);
	s = socket(AF_UNIX, SOCK_STREAM, 0);
	if (s < 0) {
		perror("socket");
		return 1;
	}
	if (bind(s, (void *)&sa, sizeof(sa)) || listen(s, 1)) {
		perror(SOCK_PATH);
		return 1;
	}
	uid = socket_user();
	if (uid < 0 || chown(SOCK_PATH, (uid_t)uid, 0) || chmod(SOCK_PATH, 0600)) {
		perror("modem-addr socket owner");
		return 1;
	}
	setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	for (;;) {
		int c = accept(s, NULL, NULL);
		if (c < 0)
			continue;
		serve(c);
		close(c);
	}
}
