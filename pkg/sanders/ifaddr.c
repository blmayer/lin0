/* Print an interface's first address as addr/prefix.
 *
 *   tcc -B/lib/tcc -o /bin/ifaddr ifaddr.c
 *   ifaddr wlan0 4     -> 192.168.1.20/24
 *   ifaddr rmnet0 6    -> 2804:18:...:a6a5/64   (link-local skipped)
 *
 * toybox ip fails with "Invalid link" on every listing once an rmnet
 * link exists (it rejects the raw-IP link type), so panel-status uses
 * this instead. getifaddrs() does not care about the link type.
 */
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>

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

int main(int argc, char **argv)
{
	struct ifaddrs *ifa, *a;
	int fam;
	char buf[INET6_ADDRSTRLEN];
	int rc = 1;

	if (argc != 3 || (strcmp(argv[2], "4") && strcmp(argv[2], "6"))) {
		fprintf(stderr, "usage: ifaddr IFACE 4|6\n");
		return 2;
	}
	fam = argv[2][0] == '4' ? AF_INET : AF_INET6;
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
