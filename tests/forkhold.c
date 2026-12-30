/* forkhold: a preload shim for tests/master_fork_sig_test.py (#984). With
** $DCH_FORKHOLD=<dir>, fork ("fork") and forkpty ("pty") keep
**   the child   inside the call while <dir>/hold.<kind> is there
**   the parent  inside the call while <dir>/hold-parent.<kind> is there
** for up to 30 s; the child says so in <dir>/<kind>.<ppid>.<pid>, the parent
** in <dir>/parent.<kind>.<pid>. A program started with the shim writes what
** it was given into <dir>/sig.<pid>: the blocked, then the ignored signals.
** macOS: DYLD_INSERT_LIBRARIES; else LD_PRELOAD. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>
#ifdef __APPLE__
#include <util.h>
#else
#include <dlfcn.h>
#include <pty.h>
#endif

static void
put(const char *path, const char *s)
{
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);

	if (fd < 0)
		return;
	(void)!write(fd, s, strlen(s));
	close(fd);
}

static pid_t
held(pid_t pid, const char *kind)
{
	const char *d = getenv("DCH_FORKHOLD");
	char hold[1024], me[1024];
	int n;

	if (!d || pid < 0)
		return pid;
	snprintf(hold, sizeof hold, "%s/hold%s.%s", d, pid ? "-parent" : "",
	         kind);
	if (access(hold, F_OK) != 0)
		return pid;
	if (pid)
		snprintf(me, sizeof me, "%s/parent.%s.%ld", d, kind,
		         (long)getpid());
	else
		snprintf(me, sizeof me, "%s/%s.%ld.%ld", d, kind,
		         (long)getppid(), (long)getpid());
	put(me, "");
	for (n = 0; n < 3000 && access(hold, F_OK) == 0; n++)
		usleep(10000);
	return pid;
}

__attribute__((constructor)) static void
given(void)
{
	static const struct { int no; const char *name; } sig[] = {
		{ SIGHUP, "HUP" }, { SIGINT, "INT" }, { SIGQUIT, "QUIT" },
		{ SIGPIPE, "PIPE" }, { SIGALRM, "ALRM" }, { SIGTERM, "TERM" },
		{ SIGUSR1, "USR1" }, { SIGUSR2, "USR2" }, { SIGCHLD, "CHLD" },
		{ SIGTSTP, "TSTP" }, { SIGTTIN, "TTIN" }, { SIGTTOU, "TTOU" },
		{ SIGXFSZ, "XFSZ" }, { SIGWINCH, "WINCH" },
	};
	const char *d = getenv("DCH_FORKHOLD");
	char p[1024], s[512] = "blocked";
	struct sigaction sa;
	sigset_t m;
	size_t i;

	if (!d || sigprocmask(SIG_BLOCK, NULL, &m) != 0)
		return;
	for (i = 0; i < sizeof sig / sizeof *sig; i++)
		if (sigismember(&m, sig[i].no) == 1)
			strcat(strcat(s, " "), sig[i].name);
	strcat(s, "; ignored");
	for (i = 0; i < sizeof sig / sizeof *sig; i++)
		if (sigaction(sig[i].no, NULL, &sa) == 0 &&
		    sa.sa_handler == SIG_IGN)
			strcat(strcat(s, " "), sig[i].name);
	snprintf(p, sizeof p, "%s/sig.%ld", d, (long)getpid());
	put(p, s);
}

#ifdef __APPLE__
static pid_t
my_fork(void)
{
	return held(fork(), "fork");
}

static pid_t
my_forkpty(int *m, char *name, struct termios *t, struct winsize *w)
{
	return held(forkpty(m, name, t, w), "pty");
}

__attribute__((used, section("__DATA,__interpose")))
static const struct { const void *with, *orig; } forkhold_ip[] = {
	{ (const void *)my_fork, (const void *)fork },
	{ (const void *)my_forkpty, (const void *)forkpty },
};
#else
pid_t
fork(void)
{
	pid_t (*real)(void);

	*(void **)&real = dlsym(RTLD_NEXT, "fork");
	return held(real(), "fork");
}

pid_t
forkpty(int *m, char *name, const struct termios *t, const struct winsize *w)
{
	pid_t (*real)(int *, char *, const struct termios *,
	              const struct winsize *);

	*(void **)&real = dlsym(RTLD_NEXT, "forkpty");
	return held(real(m, name, t, w), "pty");
}
#endif
