/* Hooks for the modem session and for SMS. /etc/modem names the account
 * ("user NAME"); the hook runs as that user, from
 * $HOME/.config/qmi/hooks/<event>. Same shape as a
 * git hook: the file name is the event, the argument is the detail.
 * bg = 0 waits (a stuck hook would stall the call watchdog; 120 s).
 * bg = 1 starts it and returns, so a long SMS hook does not sit on the
 * modem socket. */
#ifndef QMI_HOOK_H
#define QMI_HOOK_H
#include <errno.h>
#include <grp.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static volatile sig_atomic_t qmi_hook_alarmed;
static pid_t qmi_hook_bg[8];

static void qmi_reap(void)
{
	int i, st;

	for (i = 0; i < 8; i++) {
		if (qmi_hook_bg[i] > 0 && waitpid(qmi_hook_bg[i], &st, WNOHANG) != 0)
			qmi_hook_bg[i] = 0;
	}
}

static void qmi_hook_on_alarm(int sig)
{
	(void)sig;
	qmi_hook_alarmed = 1;
}

static int qmi_user_name(char *out, int cap)
{
	FILE *f;
	char line[128];

	f = fopen("/etc/modem", "r");
	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f)) {
		char *p = line, *e;

		if (*p == '#' || *p == '\n')
			continue;
		if (strncmp(p, "user", 4) || (p[4] != ' ' && p[4] != '\t'))
			continue;
		p += 5;
		while (*p == ' ' || *p == '\t')
			p++;
		for (e = p; *e && *e != ' ' && *e != '\t' && *e != '\n' && *e != '#'; e++)
			;
		*e = 0;
		if (!*p || snprintf(out, (size_t)cap, "%s", p) >= cap) {
			fclose(f);
			return -1;
		}
		fclose(f);
		return 0;
	}
	fclose(f);
	return -1;
}

/* Exit status, -1 if there is no hook, -2 if a waited hook hits 120 s.
 * A background hook returns 0 once it has been started. */
static int qmi_hook(const char *name, const char *msg, int bg)
{
	char path[256], home[128], user[32], shell[64];
	char ehome[160], euser[48], elogname[48], eshell[80], exdg[160];
	char eevent[48], eiface[48];
	char *envp[9], *argv[3];
	struct passwd *pw;
	struct stat sb;
	char who[32];
	uid_t uid;
	gid_t gid;
	pid_t pid;
	int st, fd;

	if (qmi_user_name(who, (int)sizeof(who)))
		return -1;
	pw = getpwnam(who);
	if (!pw || pw->pw_uid == 0 || !pw->pw_dir || !pw->pw_dir[0])
		return -1;
	uid = pw->pw_uid;
	gid = pw->pw_gid;
	if (snprintf(home, sizeof(home), "%s", pw->pw_dir) >= (int)sizeof(home) ||
	    snprintf(user, sizeof(user), "%s", pw->pw_name) >= (int)sizeof(user))
		return -1;
	if (snprintf(shell, sizeof(shell), "%s",
		     pw->pw_shell && pw->pw_shell[0] ? pw->pw_shell : "/bin/sh")
	    >= (int)sizeof(shell))
		return -1;
	if (snprintf(path, sizeof(path), "%s/.config/qmi/hooks/%s", home, name)
	    >= (int)sizeof(path))
		return -1;
	if (stat(path, &sb) || !S_ISREG(sb.st_mode) || !(sb.st_mode & 0111))
		return -1;
	snprintf(ehome, sizeof(ehome), "HOME=%s", home);
	snprintf(euser, sizeof(euser), "USER=%s", user);
	snprintf(elogname, sizeof(elogname), "LOGNAME=%s", user);
	snprintf(eshell, sizeof(eshell), "SHELL=%s", shell);
	snprintf(exdg, sizeof(exdg), "XDG_CONFIG_HOME=%s/.config", home);
	snprintf(eevent, sizeof(eevent), "MODEM_EVENT=%s", name);
	snprintf(eiface, sizeof(eiface), "MODEM_IFACE=rmnet0");
	envp[0] = "PATH=/bin";
	envp[1] = ehome;
	envp[2] = euser;
	envp[3] = elogname;
	envp[4] = eshell;
	envp[5] = exdg;
	envp[6] = eevent;
	envp[7] = eiface;
	envp[8] = NULL;
	argv[0] = path;
	argv[1] = (char *)msg;
	argv[2] = NULL;
	qmi_reap();
	pid = fork();
	if (pid < 0)
		return -1;
	if (pid == 0) {
		setpgid(0, 0);
		signal(SIGHUP, SIG_DFL);
		signal(SIGINT, SIG_DFL);
		signal(SIGALRM, SIG_DFL);
		signal(SIGCHLD, SIG_DFL);
		for (fd = 3; fd < 64; fd++)
			close(fd);
		/* qmi-wds6 is root and must become the user. qmi-sms already
		 * is that user: initgroups/setuid fail then, and the hook
		 * would exit before it ran. */
		if (geteuid() == 0) {
			if (initgroups(user, gid) || setgid(gid) || setuid(uid) ||
			    geteuid() == 0)
				_exit(127);
		} else if (geteuid() != uid) {
			_exit(127);
		}
		for (fd = 3; fd < 64; fd++)
			close(fd);
		chdir(home);
		execve(path, argv, envp);
		_exit(127);
	}
	if (bg) {
		int i;

		for (i = 0; i < 8; i++) {
			if (!qmi_hook_bg[i]) {
				qmi_hook_bg[i] = pid;
				break;
			}
		}
		return 0;
	}
	setpgid(pid, pid);
	qmi_hook_alarmed = 0;
	signal(SIGALRM, qmi_hook_on_alarm);
	alarm(120);
	for (;;) {
		if (waitpid(pid, &st, 0) == pid)
			break;
		if (errno != EINTR || qmi_hook_alarmed) {
			kill(-pid, SIGKILL);
			waitpid(pid, &st, 0);
			alarm(0);
			signal(SIGALRM, SIG_IGN);
			return -2;
		}
	}
	alarm(0);
	signal(SIGALRM, SIG_IGN);
	if (WIFEXITED(st))
		return WEXITSTATUS(st);
	return 1;
}
#endif
