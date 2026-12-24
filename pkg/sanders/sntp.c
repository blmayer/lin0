/* Set the clock from an NTP server (one SNTP query, RFC 4330).
 *
 *   tcc -B/lib/tcc -I/include -O2 -o /bin/sntp sntp.c
 *   sntp                 try time.google.com, time.cloudflare.com, pool.ntp.org
 *   sntp HOST...         try these instead
 *   sntp -n HOST         print the offset only, do not set the clock
 *
 * Sanders has no RTC: it boots at 1970 and every TLS certificate looks
 * expired until this has run. The mobile network is IPv6-only, so all
 * address families from getaddrinfo() are tried.
 */
#include <netdb.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include "panel-log.h"

#define NTP_UNIX_DELTA 2208988800u /* 1900-01-01 to 1970-01-01, seconds */

static uint32_t rd32(const unsigned char *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 |
	       (uint32_t)p[2] << 8 | p[3];
}

/* NTP timestamp (32.32 fixed point since 1900) to Unix microseconds. */
static int64_t ntp_us(const unsigned char *p)
{
	int64_t sec = (int64_t)rd32(p) - NTP_UNIX_DELTA;
	int64_t frac = rd32(p + 4);

	/* Era 0 ends in 2036; after that the seconds field wraps. */
	if (sec < 0)
		sec += (int64_t)1 << 32;
	return sec * 1000000 + (frac * 1000000 >> 32);
}

static int64_t now_us(void)
{
	struct timeval tv;

	gettimeofday(&tv, NULL);
	return (int64_t)tv.tv_sec * 1000000 + tv.tv_usec;
}

/* One query; on success stores the clock offset in *off (microseconds). */
static int query(const struct addrinfo *ai, int64_t *off)
{
	unsigned char pkt[48];
	struct pollfd pfd;
	int64_t t1, t2, t3, t4;
	int fd, n;

	fd = socket(ai->ai_family, SOCK_DGRAM, 0);
	if (fd < 0)
		return -1;
	if (connect(fd, ai->ai_addr, ai->ai_addrlen) < 0)
		goto fail;
	memset(pkt, 0, sizeof(pkt));
	pkt[0] = 0x23; /* LI 0, version 4, mode 3 (client) */
	t1 = now_us();
	if (send(fd, pkt, sizeof(pkt), 0) != (ssize_t)sizeof(pkt))
		goto fail;
	pfd.fd = fd;
	pfd.events = POLLIN;
	if (poll(&pfd, 1, 3000) != 1)
		goto fail;
	n = (int)recv(fd, pkt, sizeof(pkt), 0);
	t4 = now_us();
	close(fd);
	if (n < 48 || (pkt[0] & 7) != 4 || pkt[1] == 0 || pkt[1] > 15)
		return -1; /* not a server reply, or kiss-o'-death (stratum 0) */
	t2 = ntp_us(pkt + 32);
	t3 = ntp_us(pkt + 40);
	*off = ((t2 - t1) + (t3 - t4)) / 2;
	return 0;
fail:
	close(fd);
	return -1;
}

int main(int argc, char **argv)
{
	static char *def[] = { "time.google.com", "time.cloudflare.com",
			       "pool.ntp.org", NULL };
	char **hosts = def;
	int dry = 0;

	if (argc > 1 && !strcmp(argv[1], "-n")) {
		dry = 1;
		argv++;
		argc--;
	}
	if (argc > 1)
		hosts = argv + 1;

	for (; *hosts; hosts++) {
		struct addrinfo hints, *res, *ai;
		int64_t off;

		memset(&hints, 0, sizeof(hints));
		hints.ai_socktype = SOCK_DGRAM;
		if (getaddrinfo(*hosts, "123", &hints, &res)) {
			fprintf(stderr, "sntp: %s: lookup failed\n", *hosts);
			continue;
		}
		for (ai = res; ai; ai = ai->ai_next) {
			struct timeval tv;
			int64_t t;
			char when[64];
			time_t s;

			if (query(ai, &off))
				continue;
			freeaddrinfo(res);
			if (dry) {
				printf("%s offset %.3f s\n", *hosts, off / 1e6);
				return 0;
			}
			t = now_us() + off;
			tv.tv_sec = (time_t)(t / 1000000);
			tv.tv_usec = (suseconds_t)(t % 1000000);
			if (settimeofday(&tv, NULL)) {
				perror("sntp: settimeofday");
				return 1;
			}
			s = tv.tv_sec;
			strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S UTC",
				 gmtime(&s));
			{
				char line[160];

				snprintf(line, sizeof(line), "%s: %s (moved %.3f s)",
					 *hosts, when, off / 1e6);
				printf("[sntp] %s\n", line);
				panel_log("sntp", line);
			}
			return 0;
		}
		freeaddrinfo(res);
		fprintf(stderr, "[sntp] %s: no answer\n", *hosts);
		panel_log("sntp", "no answer");
	}
	return 1;
}
