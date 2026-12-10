/* Print an interface's first address as addr/prefix.
 *
 *   tcc -B/lib/tcc -o /bin/ifaddr ifaddr.c
 *   ifaddr wlan0 4     -> 192.168.1.20/24
 *   ifaddr rmnet0 6    -> 2804:18:...:a6a5/64   (link-local skipped)
 *
 * toybox ip fails with "Invalid link" on every listing once an rmnet
 * link exists (it rejects the raw-IP link type), so panel-status uses
 * this instead. getifaddrs() does not care about the link type.
 *
 *   ifaddr -w 60 rmnet0 6
 *
 * waits until an address of that family is added to or removed from
 * the interface (rtnetlink event, no polling), or until 60 s pass,
 * then prints the address as above. update-dns.sh uses it to update
 * DNS right after a redial. Events that come in a burst (old address
 * gone, new one added) are let settle for 2 s first.
 */
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <poll.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static int prefix_len(const unsigned char *m, int n)
{
	int i, bits = 0;

	for (i = 0; i < n; i++) {
		unsigned char b = m[i];
		while (b & 0x80) {
			bits++;
			b <<= 1;
		}
		if (m[i] != 0xff)
			break;
	}
	return bits;
}

/* 1 if buf holds an address event of family fam on interface name. */
static int is_change(const char *buf, int len, int fam, const char *name)
{
	const struct nlmsghdr *h;
	char ifn[IF_NAMESIZE];

	for (h = (const struct nlmsghdr *)buf; NLMSG_OK(h, len);
	     h = NLMSG_NEXT(h, len)) {
		const struct ifaddrmsg *m = NLMSG_DATA(h);

		if (h->nlmsg_type != RTM_NEWADDR && h->nlmsg_type != RTM_DELADDR)
			continue;
		if (m->ifa_family != fam)
			continue;
		/* The link may already be gone (the call ended): count that. */
		if (!if_indextoname(m->ifa_index, ifn) || !strcmp(ifn, name))
			return 1;
	}
	return 0;
}

/* Block until an address change on name, or secs seconds. */
static void wait_change(const char *name, int fam, int secs)
{
	struct sockaddr_nl sa;
	struct pollfd p;
	char buf[8192];
	time_t end = time(NULL) + secs;
	int fd, seen = 0;

	fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
	if (fd < 0) {
		perror("netlink");
		sleep(secs);
		return;
	}
	memset(&sa, 0, sizeof(sa));
	sa.nl_family = AF_NETLINK;
	sa.nl_groups = fam == AF_INET ? RTMGRP_IPV4_IFADDR : RTMGRP_IPV6_IFADDR;
	if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		perror("netlink bind");
		close(fd);
		sleep(secs);
		return;
	}
	p.fd = fd;
	p.events = POLLIN;
	for (;;) {
		int left = (int)(end - time(NULL)), n;

		if (seen)
			left = 2; /* settle: stop once 2 s pass without events */
		if (left <= 0 || poll(&p, 1, left * 1000) <= 0)
			break;
		n = (int)recv(fd, buf, sizeof(buf), 0);
		if (n > 0 && is_change(buf, n, fam, name))
			seen = 1;
	}
	close(fd);
}

int main(int argc, char **argv)
{
	struct ifaddrs *ifa, *a;
	int fam;
	char buf[INET6_ADDRSTRLEN];
	int rc = 1;

	int wait = 0;

	if (argc == 5 && !strcmp(argv[1], "-w")) {
		wait = atoi(argv[2]);
		argv += 2;
		argc -= 2;
	}
	if (argc != 3 || (strcmp(argv[2], "4") && strcmp(argv[2], "6"))) {
		fprintf(stderr, "usage: ifaddr [-w SECS] IFACE 4|6\n");
		return 2;
	}
	fam = argv[2][0] == '4' ? AF_INET : AF_INET6;
	if (wait > 0)
		wait_change(argv[1], fam, wait);
	if (getifaddrs(&ifa) < 0) {
		perror("getifaddrs");
		return 1;
	}
	for (a = ifa; a; a = a->ifa_next) {
		if (!a->ifa_addr || a->ifa_addr->sa_family != fam)
			continue;
		if (strcmp(a->ifa_name, argv[1]))
			continue;
		if (fam == AF_INET) {
			struct sockaddr_in *s = (struct sockaddr_in *)a->ifa_addr;
			struct sockaddr_in *m = (struct sockaddr_in *)a->ifa_netmask;
			inet_ntop(AF_INET, &s->sin_addr, buf, sizeof(buf));
			printf("%s/%d\n", buf,
			       m ? prefix_len((unsigned char *)&m->sin_addr, 4) : 32);
		} else {
			struct sockaddr_in6 *s = (struct sockaddr_in6 *)a->ifa_addr;
			struct sockaddr_in6 *m = (struct sockaddr_in6 *)a->ifa_netmask;
			if (IN6_IS_ADDR_LINKLOCAL(&s->sin6_addr))
				continue;
			inet_ntop(AF_INET6, &s->sin6_addr, buf, sizeof(buf));
			printf("%s/%d\n", buf,
			       m ? prefix_len((unsigned char *)&m->sin6_addr, 16) : 128);
		}
		rc = 0;
		break;
	}
	freeifaddrs(ifa);
	return rc;
}
