/* Forward TCP ports to local ones, so servers can run without root.
 *
 *   tcc -B/lib/tcc -I/include -O2 -o /bin/portfwd portfwd.c
 *   portfwd [-u USER] 443:2000 [PORT:TO ...]
 *
 * Listens on [::]:PORT (IPv4 too), connects each client to [::1]:TO and
 * copies bytes both ways. With -u it binds the ports as root and then
 * runs as USER. The bytes are passed through untouched (TLS included),
 * so the server on TO sees the client as ::1.
 *
 * The sanders kernel has no REDIRECT target (CONFIG_NFT_REDIR and
 * CONFIG_NETFILTER_XT_TARGET_REDIRECT are off) and the phone has no
 * nft/iptables, hence a userspace relay.
 */
#include <errno.h>
#include <grp.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#define MAXFWD 8

static int listen_on(int port)
{
	struct sockaddr_in6 a;
	int fd, on = 1, off = 0;

	fd = socket(AF_INET6, SOCK_STREAM, 0);
	if (fd < 0)
		return -1;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
	setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &off, sizeof(off));
	memset(&a, 0, sizeof(a));
	a.sin6_family = AF_INET6;
	a.sin6_port = htons(port);
	a.sin6_addr = in6addr_any;
	if (bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0 ||
	    listen(fd, 64) < 0) {
		close(fd);
		return -1;
	}
	return fd;
}

static int connect_local(int port)
{
	struct sockaddr_in6 a;
	int fd;

	fd = socket(AF_INET6, SOCK_STREAM, 0);
	if (fd < 0)
		return -1;
	memset(&a, 0, sizeof(a));
	a.sin6_family = AF_INET6;
	a.sin6_port = htons(port);
	a.sin6_addr = in6addr_loopback;
	if (connect(fd, (struct sockaddr *)&a, sizeof(a)) < 0) {
		close(fd);
		return -1;
	}
	return fd;
}

/* Copy both ways until both directions have ended. Runs in a child. */
static void relay(int c, int s)
{
	struct pollfd p[2];
	int open_in = 1, open_out = 1; /* c->s, s->c */
	char buf[16384];

	while (open_in || open_out) {
		int i, n;

		p[0].fd = open_in ? c : -1;
		p[0].events = POLLIN;
		p[1].fd = open_out ? s : -1;
		p[1].events = POLLIN;
		/* Idle connections are dropped after 10 minutes. */
		n = poll(p, 2, 600000);
		if (n <= 0)
			break;
		for (i = 0; i < 2; i++) {
			int from = i ? s : c, to = i ? c : s;
			ssize_t r, w, done;

			if (!(p[i].revents & (POLLIN | POLLHUP | POLLERR)))
				continue;
			r = read(from, buf, sizeof(buf));
			if (r <= 0) {
				shutdown(to, SHUT_WR);
				if (i)
					open_out = 0;
				else
					open_in = 0;
				continue;
			}
			for (done = 0; done < r; done += w) {
				w = write(to, buf + done, (size_t)(r - done));
				if (w <= 0)
					_exit(0);
			}
		}
	}
	_exit(0);
}

int main(int argc, char **argv)
{
	int lfd[MAXFWD], to[MAXFWD], n = 0, i;
	const char *user = NULL;
	struct pollfd p[MAXFWD];

	if (argc > 2 && !strcmp(argv[1], "-u")) {
		user = argv[2];
		argv += 2;
		argc -= 2;
	}
	if (argc < 2) {
		fprintf(stderr, "usage: portfwd [-u USER] PORT:TO ...\n");
		return 2;
	}
	for (i = 1; i < argc && n < MAXFWD; i++) {
		int from, dst;

		if (sscanf(argv[i], "%d:%d", &from, &dst) != 2 ||
		    from <= 0 || from > 65535 || dst <= 0 || dst > 65535) {
			fprintf(stderr, "portfwd: bad %s\n", argv[i]);
			return 2;
		}
		lfd[n] = listen_on(from);
		if (lfd[n] < 0) {
			fprintf(stderr, "portfwd: port %d: %s\n", from,
				strerror(errno));
			return 1;
		}
		to[n] = dst;
		p[n].fd = lfd[n];
		p[n].events = POLLIN;
		printf("portfwd: %d -> [::1]:%d\n", from, dst);
		n++;
	}
	if (user) {
		struct passwd *pw = getpwnam(user);

		if (!pw || setgroups(0, NULL) || setgid(pw->pw_gid) ||
		    setuid(pw->pw_uid)) {
			fprintf(stderr, "portfwd: cannot become %s\n", user);
			return 1;
		}
	}
	fflush(stdout);
	signal(SIGCHLD, SIG_IGN); /* children are reaped by the kernel */
	signal(SIGPIPE, SIG_IGN);

	for (;;) {
		if (poll(p, (nfds_t)n, -1) < 0) {
			if (errno == EINTR)
				continue;
			perror("portfwd: poll");
			return 1;
		}
		for (i = 0; i < n; i++) {
			int c, s, on = 1;

			if (!(p[i].revents & POLLIN))
				continue;
			c = accept(lfd[i], NULL, NULL);
			if (c < 0)
				continue;
			switch (fork()) {
			case 0:
				for (int j = 0; j < n; j++)
					close(lfd[j]);
				/* Never hang on the local side (lo down, server gone). */
				signal(SIGALRM, SIG_DFL);
				alarm(10);
				s = connect_local(to[i]);
				alarm(0);
				if (s < 0)
					_exit(1);
				setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
				setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
				relay(c, s);
				break;
			default:
				close(c);
			}
		}
	}
}
