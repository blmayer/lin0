/* Kernel printk and syslog, appended to /var/log/panel.log.
 * musl syslog() writes /dev/console when /dev/log does not exist,
 * and those lines paint over the status screen.
 *
 *   tcc -B/lib/tcc -I/include -O2 -o /bin/panel-klog panel-klog.c
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include "panel-log.h"

#define LOG_PATH "/dev/log"

static void silence(void)
{
	int fd;

	fd = open("/sys/module/printk/parameters/ignore_loglevel", O_WRONLY);
	if (fd >= 0) {
		if (write(fd, "0\n", 2) < 0)
			;
		close(fd);
	}
	/* console_loglevel 1: only an emergency reaches tty0 */
	fd = open("/proc/sys/kernel/printk", O_WRONLY);
	if (fd >= 0) {
		if (write(fd, "1\n", 2) < 0)
			;
		close(fd);
	}
}

static void strip(char *s)
{
	char *r, *w;

	for (r = w = s; *r; r++) {
		if (*r >= 32 && *r != 127)
			*w++ = *r;
	}
	*w = 0;
}

static int claim(void)
{
	FILE *f;
	int pid = 0;

	f = fopen("/run/panel-klog.pid", "r");
	if (f) {
		if (fscanf(f, "%d", &pid) != 1)
			pid = 0;
		fclose(f);
		if (pid > 1 && kill(pid, 0) == 0)
			return -1;
	}
	f = fopen("/run/panel-klog.pid", "w");
	if (!f)
		return -1;
	fprintf(f, "%d\n", (int)getpid());
	fclose(f);
	return 0;
}

/* /dev/kmsg: "pri,seq,timestamp,flags;message". pri >= 8 is userspace. */
static void on_kern(char *buf)
{
	char *msg;
	int pri;

	pri = atoi(buf);
	if (pri >= 8)
		return;
	msg = strchr(buf, ';');
	if (!msg || msg[1] == 0 || msg[1] == ' ')
		return;
	msg++;
	strip(msg);
	if (msg[0])
		panel_log("kern", msg);
}

/* musl: "<pri>Mmm dd hh:mm:ss ident[pid]: message" */
static void on_sys(char *buf)
{
	char *p = buf, *name, *msg, *br;

	strip(buf);
	if (*p == '<') {
		p = strchr(p, '>');
		if (!p)
			return;
		p++;
	}
	name = (strlen(p) > 16 && p[3] == ' ' && p[6] == ' ') ? p + 16 : p;
	msg = strstr(name, ": ");
	if (!msg) {
		if (name[0])
			panel_log("syslog", name);
		return;
	}
	*msg = 0;
	msg += 2;
	br = strchr(name, '[');
	if (br)
		*br = 0;
	if (!name[0])
		name = "syslog";
	if (msg[0])
		panel_log(name, msg);
}

int main(void)
{
	int kfd, sfd, n;
	struct sockaddr_un sa;
	struct pollfd pfd[2];
	char buf[1024];

	signal(SIGHUP, SIG_IGN);
	if (claim())
		return 0;
	silence();

	unlink(LOG_PATH);
	sfd = socket(AF_UNIX, SOCK_DGRAM, 0);
	if (sfd < 0)
		return 1;
	memset(&sa, 0, sizeof(sa));
	sa.sun_family = AF_UNIX;
	snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", LOG_PATH);
	if (bind(sfd, (void *)&sa, sizeof(sa)) || chmod(LOG_PATH, 0666))
		return 1;

	kfd = open("/dev/kmsg", O_RDONLY | O_NONBLOCK);
	if (kfd >= 0)
		lseek(kfd, 0, SEEK_END);

	pfd[0].fd = sfd;
	pfd[0].events = POLLIN;
	pfd[1].fd = kfd;
	pfd[1].events = POLLIN;
	for (;;) {
		n = poll(pfd, kfd >= 0 ? 2 : 1, -1);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return 1;
		}
		if (pfd[0].revents & POLLIN) {
			n = (int)recv(sfd, buf, sizeof(buf) - 1, 0);
			if (n > 0) {
				buf[n] = 0;
				on_sys(buf);
			}
		}
		if (kfd >= 0 && (pfd[1].revents & POLLIN)) {
			n = (int)read(kfd, buf, sizeof(buf) - 1);
			if (n > 0) {
				buf[n] = 0;
				on_kern(buf);
			} else if (n < 0 && errno == EPIPE)
				continue;
		}
	}
}
