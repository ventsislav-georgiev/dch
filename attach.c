/*
    dtach - A simple program that emulates the detach feature of screen.
    Copyright (C) 2004-2016 Ned T. Crigler

    This program is free software; you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation; either version 2 of the License, or
    (at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with this program.  If not, see <http://www.gnu.org/licenses/>.
*/
#include "dtach.h"
#include "ring.h"
#include <poll.h>
#include <strings.h>

#ifndef VDISABLE
#ifdef _POSIX_VDISABLE
#define VDISABLE _POSIX_VDISABLE
#else
#define VDISABLE 0377
#endif
#endif

/*
** The current terminal settings. After coming back from a suspend, we
** restore this.
*/
static struct termios cur_term;
/* 1 if the window size changed */
static int win_changed;
/* SIGUSR1 → clean detach. Set by handler, checked in main loop. */
static volatile sig_atomic_t want_detach;
/* SIGUSR2 → force a redraw (MSG_REDRAW). Set by handler, checked in main loop. */
static volatile sig_atomic_t want_redraw;
/* SIGURG → re-attach (MSG_ATTACH + MSG_REDRAW). Set by handler, checked in
** main loop. */
static volatile sig_atomic_t want_rearm;
/* SIGXFSZ → the view is up (MSG_DETACH len 1). Set by handler, checked in
** main loop. */
static volatile sig_atomic_t want_view;
/* SIGCONT → raw mode back (QA 1.59.0 LOW-V9): a stop the client did not make
** itself (bg then fg, a ^Z while it starts, a kill -TSTP) leaves the
** terminal in the shell's modes. Set by handler, checked in the loops. */
static volatile sig_atomic_t want_cont;
/* on_sigcont writes a byte here: a SIGCONT after a SIGSTOP does not end
** the select it stopped in (macOS), the fg left the shell's cooked modes
** on, and no key would wake it (QA 1.65.0 LOW-V26) */
static int cont_pipe[2] = {-1, -1};
volatile sig_atomic_t tty_conts;
/* The terminal a raw mode is on, -1 while none is, and the modes a SIGTSTP
** puts back on it first (QA 1.63.0 MED-V14): the attach's (term_raw arms
** it, restore_term disarms it once its own restore is done, LOW-V22) or
** the picker's (tty_stop_arm, LOW-V24). */
static volatile sig_atomic_t stop_fd = -1;
static const struct termios *volatile stop_term;

/* fd off first, on last: a SIGTSTP in between sees no tty, never a tty
** with the other one's modes or none */
void
tty_stop_arm(int fd, const struct termios *t)
{
	stop_fd = -1;
	stop_term = t;
	if (t)
		stop_fd = fd;
}

/*
** Restore terminal + reset modes inner program may have left on (mouse
** tracking, bracketed paste, alt-screen, cursor hide, no-wrap). dtach itself
** never touches these, but vim/fzf/less inside the session do — without this
** the parent shell ends up with mouse codes printing on movement and stdin
** still in raw mode. Pop alt-screen LAST in case the child enabled it; inline
** programs remain on the primary screen so native terminal scrollback works.
*/
#define TERM_RESET "\033[?25h" \
	"\033[?1000l\033[?1002l\033[?1003l\033[?1006l\033[?1015l" \
	"\033[?1004l" \
	"\033[?2004l\033[?7h" \
	"\033[<8u" \
	"\033[>4;0m" \
	"\033[?1049l" \
	"\033[<8u"

static pid_t term_pid;	/* the client: attach_main's process */

/* The terminal was handed a program status report (OSC 7501, #939): whoever
** resets it takes the status off too, or it says "blocked" after a detach. */
#define PS_CLEAR "\033]7501;state=clear\033\\"
static volatile sig_atomic_t ps_shown;
static size_t ps_at;	/* bytes of a report's start matched, over reads */

/* Notes a report in the master's stream. '!' and '?' start no report: the
** program's query, masked or not. */
static void
ps_scan(const unsigned char *b, size_t n)
{
	static const char q[] = "\033]7501;";
	const unsigned char *e = b + n;

	for (; b < e && !ps_shown; b++)
	{
		if (!ps_at && !(b = memchr(b, '\033', (size_t)(e - b))))
			return;
		if (ps_at == sizeof q - 1)
		{
			ps_shown = *b != '!' && *b != '?';
			ps_at = 0;
		}
		else
			ps_at = *b == (unsigned char)q[ps_at] ? ps_at + 1
			                                      : *b == '\033';
	}
}

static void
ps_unshow(void)
{
	if (ps_shown)
		fputs(PS_CLEAR, stdout);
	ps_shown = 0;
	ps_at = 0;
}

/* #591: output held back because it may be the start of the master's
** handover (switch_hold); restore_term puts it out if none came. */
static unsigned char swhold[sizeof DCH_SWITCH_OSC + DCH_SWKEY_LEN + 512];
static size_t swhold_n;
static long long swhold_t;	/* mono_us when swhold was filled */
/* The master writes its handover in one go, so a real one's parts arrive
** microseconds apart: held bytes that wait longer were never one (#591). */
#define SWITCH_HOLD_MS	25

static void
restore_term(void)
{
	/* a fork of the client that exit()s (a query child of the X-ray view,
	** on a master that died under it) is not the client: the terminal
	** stays the view's */
	if (getpid() != term_pid)
		return;
	if (swhold_n)
	{
		ssize_t r = write(1, swhold, swhold_n);

		(void)r;
		swhold_n = 0;
	}
	/* disarmed after: a SIGTSTP that cuts the drain short (a terminal
	** reading nothing) puts these modes on itself (QA 1.65.0 LOW-V22) */
	dch_trace("client restore");
	tcsetattr(0, TCSADRAIN, &orig_term);
	stop_fd = -1;

	/* \e[?25h cursor on; \e[?100[0236]l + \e[?101[56]l mouse tracking off;
	** \e[?1004l focus-event reporting off; \e[?2004l bracketed paste off;
	** \e[?7h auto-wrap on; \e[<u pop the kitty keyboard protocol; \e[>4;0m
	** turn off xterm modifyOtherKeys. TUIs (Claude Code etc.) enable these
	** and only reset them on a clean exit — on a detach the child keeps
	** running, so without this the bare shell the user returns to emits
	** CSI-u / `;N~` garbage for shifted keys (modifyOtherKeys) and `[I`/`[O`
	** on focus changes (1004). This mirrors Claude Code's own teardown
	** (App.tsx: DISABLE_MODIFY_OTHER_KEYS, DISABLE_KITTY_KEYBOARD, focus
	** off, bracketed-paste off). \e[?1049l leave alt-screen and restore
	** primary. The master replays whatever the child set to the next client
	** that attaches, so reattach keeps the inner app's modes.
	**
	** The kitty pop runs twice, once on each side of the alt-screen exit:
	** Ghostty (and kitty) keep one flag stack PER SCREEN and do not copy it
	** on 1049h/l. A push that landed on the primary screen (the master's
	** re-arm, an inline app) is invisible to a pop issued from the alt
	** screen, and vice versa — with a single pop the bare shell came back
	** with ctrl-d typing `0;5u`. \e[<8u rather than \e[<u: Ghostty's stack
	** is 8 deep and a pop of >= 8 empties it outright, so nested pushes
	** (a TUI launched from inside the session) can't leave a level behind. */
	fputs(TERM_RESET, stdout);
	ps_unshow();
	fflush(stdout);
}

int attach_sock = -1;
int attach_end_back;
char attach_to[512];

/* #591: this attach's secret (MSG_SWITCH), "" when it cannot switch, and the
** last bytes the master sent: where its handover of a picker's choice made
** inside the session ends up. */
static char swkey[DCH_SWKEY_LEN + 1];
static unsigned char swtail[sizeof DCH_SWITCH_OSC + DCH_SWKEY_LEN +
                            sizeof attach_to];
static size_t swtail_n;

/* Does the tail t[0..n) end in the master's handover, DCH_SWITCH_OSC key ;
** name BEL, with this key? Its length, the name (no control bytes, shorter
** than cap) in name; 0 when not. Pure, for the fuzzer: the bytes are the
** session's output, and without the key nothing it prints is a handover. */
static size_t
switch_tail(const unsigned char *t, size_t n, const char *key, char *name,
            size_t cap)
{
	size_t pl = sizeof DCH_SWITCH_OSC - 1, kl = strlen(key), e, i, j;

	if (!kl || n < 2 || t[n - 1] != '\a')
		return 0;
	/* back over the printable run before the BEL to the prefix's ESC */
	for (e = i = n - 1; i > 0 && t[i - 1] >= 0x20 && t[i - 1] != 0x7f; i--)
		;
	if (i == 0 || e - i < pl + kl + 1 ||
	    memcmp(t + i - 1, DCH_SWITCH_OSC, pl) != 0 ||
	    memcmp(t + i - 1 + pl, key, kl) != 0 || t[i - 1 + pl + kl] != ';')
		return 0;
	j = i - 1 + pl + kl + 1;
	if (e - j >= cap)
		return 0;
	memcpy(name, t + j, e - j);
	name[e - j] = '\0';
	return n - (i - 1);
}

/* How many trailing bytes of b[0..n) could still become a handover with this
** key: from an ESC, every byte matches DCH_SWITCH_OSC key ; then printable
** name bytes, no BEL yet, and short enough to fit swtail. 0 when none. Pure,
** for the fuzzer: these bytes are held back, not written, until it is clear. */
static size_t
switch_hold(const unsigned char *b, size_t n, const char *key)
{
	size_t pl = sizeof DCH_SWITCH_OSC - 1, kl = strlen(key), i, j, m;

	for (i = n >= sizeof swtail ? n - sizeof swtail + 1 : 0; i < n; i++)
	{
		if (b[i] != 033)
			continue;
		m = n - i;
		for (j = 0; j < m && j < pl + kl + 1; j++)
		{
			unsigned char want = j < pl ? (unsigned char)DCH_SWITCH_OSC[j] :
			                     j < pl + kl ? (unsigned char)key[j - pl] : ';';

			if (b[i + j] != want)
				break;
		}
		if (j < m && j < pl + kl + 1)
			continue;
		for (; j < m && b[i + j] >= 0x20 && b[i + j] != 0x7f; j++)
			;
		if (j == m)
			return m;
	}
	return 0;
}

/* Keep the stream's last sizeof swtail bytes. */
static void
swtail_add(const unsigned char *b, size_t n)
{
	size_t drop;

	if (n >= sizeof swtail)
	{
		b += n - sizeof swtail;
		n = sizeof swtail;
	}
	if (swtail_n + n > sizeof swtail)
	{
		drop = swtail_n + n - sizeof swtail;
		memmove(swtail, swtail + drop, swtail_n - drop);
		swtail_n -= drop;
	}
	memcpy(swtail + swtail_n, b, n);
	swtail_n += n;
}

/* One read of the master's stream, in a keyed attach: comb gets the held
** bytes then buf's. A handover at its end: its length, and *emit what goes
** out before it. Else 0, *emit the bytes to write, and a trailing start of a
** split handover is held in swhold. The read loop's step, for the fuzzer. */
static size_t
switch_step(const unsigned char *buf, size_t len, unsigned char *comb,
            size_t *emit)
{
	size_t h, total, keep;

	/* held bytes first: they are the stream's older end */
	memcpy(comb, swhold, swhold_n);
	memcpy(comb + swhold_n, buf, len);
	total = swhold_n + len;
	swhold_n = 0;
	swtail_add(buf, len);
	h = switch_tail(swtail, swtail_n, swkey, attach_to, sizeof attach_to);
	if (h)
	{
		*emit = total > h ? total - h : 0;	/* its start went out: timer */
		return h;
	}
	/* a split handover's start waits for the next read */
	keep = switch_hold(swtail, swtail_n, swkey);
	if (keep > total)
		keep = total;
	memcpy(swhold, comb + total - keep, keep);
	swhold_n = keep;
	*emit = total - keep;
	return 0;
}
const char *(*attach_lost)(int *code);
int (*attach_detached)(void);
int (*attach_xray)(void);
int attach_drop_o;
static long long drop_till;	/* mono_us; 0: o's repeats not dropped */

/* A remote attach's socket closed: when the link (not the session) ended,
** say why on a restored terminal and exit with the hook's code. */
static void
lost(void)
{
	int code = 1;
	const char *why = attach_lost(&code);

	if (why)
	{
		restore_term();
		fprintf(stderr, "%s\n", why);
		exit(code);
	}
}

/* Connects to a unix domain socket; EAGAIN: a stuck master's full
** backlog, waited for 500 ms (#269) */
static int
connect_socket(char *name)
{
	int s = control_connect_path(name);

	if (s < 0)
	{
		int e = errno;

		/* ECONNREFUSED is also returned for regular files, so make
		** sure we are trying to connect to a socket. */
		if (e == ECONNREFUSED)
		{
			struct stat st;

			if (stat(name, &st) < 0)
				return -1;
			/* a successful stat may still change errno */
			errno = (!S_ISSOCK(st.st_mode) || S_ISREG(st.st_mode))
				? ENOTSOCK : e;
		}
		return -1;
	}
	return s;
}

/* Signal — silent exit. Upstream printed "[detached]"/"[got signal N -
** dying]" banners; we suppress them so the parent shell prompt reappears
** clean. Async-signal-safe, so no exit(): its atexit handlers (restore_term,
** client_pidfile_unlink, done here by hand) ran restore_term's stdio
** and a TCSADRAIN that blocks forever while nobody reads the terminal, as
** after a hangup (#029). A hung-up terminal gets no reset sequence; a live
** one gets it by write(), and its modes back at once (TCSANOW). The X-ray
** overlay's view (#187) goes first, waited for: its own restore would put
** back the raw mode after ours, and an orphan would keep the terminal. */
static volatile pid_t xray_pid;

static RETSIGTYPE
die(int sig)
{
	if (xray_pid > 0 && kill(xray_pid, SIGTERM) == 0)
		while (waitpid(xray_pid, NULL, 0) < 0 && errno == EINTR)
			;
	if (sig != SIGHUP)
		(void)!write(1, TERM_RESET, sizeof TERM_RESET - 1);
	if (sig != SIGHUP && ps_shown)
		(void)!write(1, PS_CLEAR, sizeof PS_CLEAR - 1);
	tcsetattr(0, TCSANOW, &orig_term);
	client_pidfile_unlink();
	_exit(0);
}

/* SIGUSR1 → request clean detach. Used when Ctrl-\ is unreachable (some
** terminal hosts bind it). Send via `dch -d <name>` or `kill -USR1 <pid>`. */
static RETSIGTYPE
on_sigusr1(ATTRIBUTE_UNUSED int sig)
{
	signal(SIGUSR1, on_sigusr1);
	want_detach = 1;
}

/* Window size change. */
static RETSIGTYPE
win_change(ATTRIBUTE_UNUSED int sig)
{
	signal(SIGWINCH, win_change);
	win_changed = 1;
}

/* SIGUSR2 → force a full redraw of the inner program without reattaching.
** Sends MSG_REDRAW(REDRAW_WINCH) so the master raises SIGWINCH at the program
** unconditionally (even when the size is unchanged), making it repaint. Used by
** hosts (DchTerm) to recover after a local relayout — e.g. the soft keyboard
** showing/hiding — where no byte stream change would otherwise repaint. */
static RETSIGTYPE
on_sigusr2(ATTRIBUTE_UNUSED int sig)
{
	signal(SIGUSR2, on_sigusr2);
	want_redraw = 1;
}

/* SIGURG → re-attach on the same connection: MSG_ATTACH makes the master
** re-arm the session's modes (mouse, bracketed paste, 1049, kitty flags),
** then MSG_REDRAW repaints. dch serve sends it to its pty client on a
** remote 0x07 (#189): the remote X-ray view reset those modes on the
** user's terminal. SIGURG because its default is ignore: an older client
** drops it. */
static RETSIGTYPE
on_sigurg(ATTRIBUTE_UNUSED int sig)
{
	signal(SIGURG, on_sigurg);
	want_rearm = 1;
}

/* SIGXFSZ → tell the master the view is up over this attach: it answers
** the program's start-up queries as with no client (#311), the output to
** it stops; the next SIGURG's MSG_ATTACH ends it. dch serve sends it to its
** pty client on a remote 0x35 (#339). SIGXFSZ because every dch ignores
** it (an older client drops it) and none of ours writes a file that a size
** limit could stop. The pipe wakes a select it just missed. */
static RETSIGTYPE
on_sigxfsz(ATTRIBUTE_UNUSED int sig)
{
	int e = errno;

	signal(SIGXFSZ, on_sigxfsz);
	want_view = 1;
	if (cont_pipe[1] >= 0)
		(void)!write(cont_pipe[1], "", 1);
	errno = e;
}

static RETSIGTYPE
on_sigcont(ATTRIBUTE_UNUSED int sig)
{
	int e = errno;

	signal(SIGCONT, on_sigcont);
	want_cont = 1;
	tty_conts++;
	if (cont_pipe[1] >= 0)
		(void)!write(cont_pipe[1], "", 1);
	errno = e;
}

/* SIGTSTP: a stop the client did not make itself (a ^Z while it starts, a
** kill -TSTP) puts the shell's modes back first, as the suspend key's
** restore_term does: dash, unlike bash and zsh, sets none of its own on a
** job's stop and reads its next line raw (QA 1.63.0 MED-V14). TCSANOW: a
** drain waits on a terminal that reads nothing. Not from the background,
** where the tcsetattr would stop on SIGTTOU and set them after the fg.
** Then the default stop; the SIGCONT that ends it sets raw mode again
** through want_cont. None if a SIGCONT came since the handler began (#410):
** a kill -TSTP of the whole job reaches the view's child too, the shell
** waits for the client's stop alone and its fg may come first on a busy
** machine; the kernel drops a pending stop on a SIGCONT, the raise here
** would stop the view for good. SIGCONT is held over the handler (#416):
** one that lands before the snapshot of tty_conts stays pending, and the
** sigpending check sees it. shortcut: a SIGCONT posted between that check
** and raise()'s kill still loses the stop (the raise's SIGTSTP discards the
** pending SIGCONT, POSIX); closing it needs a kernel "stop unless
** continued", which there is none of. */
static RETSIGTYPE
on_sigtstp(ATTRIBUTE_UNUSED int sig)
{
	int e = errno, fd = stop_fd;
	const struct termios *t = stop_term;
	sig_atomic_t c = tty_conts;
	struct sigaction dfl, own;
	sigset_t ss;

	if (fd >= 0 && t && tcgetpgrp(fd) == getpgrp())
		tcsetattr(fd, TCSANOW, t);
	memset(&dfl, 0, sizeof dfl);
	dfl.sa_handler = SIG_DFL;
	sigemptyset(&dfl.sa_mask);
	sigaction(SIGTSTP, &dfl, &own);
	sigemptyset(&ss);
	sigaddset(&ss, SIGTSTP);
	sigprocmask(SIG_UNBLOCK, &ss, NULL);
	if (sigpending(&ss) == 0 && !sigismember(&ss, SIGCONT) &&
	    tty_conts == c)
		raise(SIGTSTP);
	sigaction(SIGTSTP, &own, NULL);
	errno = e;
}

void
tty_stop_handlers(void)
{
	struct sigaction sa;
	int k;

	if (cont_pipe[0] < 0 && pipe(cont_pipe) == 0)
		for (k = 0; k < 2; k++)
		{
			fcntl(cont_pipe[k], F_SETFL, O_NONBLOCK);
			fcntl(cont_pipe[k], F_SETFD, FD_CLOEXEC);
		}
	signal(SIGCONT, on_sigcont);
	memset(&sa, 0, sizeof sa);
	sa.sa_handler = on_sigtstp;
	sigemptyset(&sa.sa_mask);
	sigaddset(&sa.sa_mask, SIGCONT);	/* #416, see on_sigtstp */
	sa.sa_flags = SA_RESTART;
	sigaction(SIGTSTP, &sa, NULL);
}

int
tty_continued(void)
{
	if (!want_cont)
		return 0;
	want_cont = 0;
	return 1;
}

/* Puts the attach's raw mode on the terminal (LOW-V9). A stop inside the
** tcsetattr returns EINTR on the fg (macOS); a SIGCONT during or after it
** means the shell had the terminal meanwhile: set it again. From the
** background the tcsetattr stops on SIGTTOU (SIG_DFL, attach_main) until
** the fg, as any tty program's does: the shell's modes stay until then.
** SIGTSTP waits until it is done (QA 1.60.0 LOW-V1): a stop inside it is
** reported to the shell, which puts its modes on, and the tcsetattr then
** ends (XNU, once the drain wakes) and puts raw mode over them on a shell
** that sets none of its own (bash --noediting). Held, the stop comes after
** the raw set, on_sigtstp puts the shell's modes back, and the fg's
** SIGCONT sets raw again through want_cont. */
static void
term_raw(void)
{
	sigset_t ss, os;
	int r;

	sigemptyset(&ss);
	sigaddset(&ss, SIGTSTP);
	sigprocmask(SIG_BLOCK, &ss, &os);
	do
	{
		want_cont = 0;
		r = tcsetattr(0, TCSADRAIN, &cur_term);
	} while ((r < 0 && errno == EINTR) || want_cont);
	tty_stop_arm(0, &orig_term);
	sigprocmask(SIG_SETMASK, &os, NULL);
}

static int detach_end;	/* where the last press counted ends (#187) */

/* Counts detach-key presses in a keyboard buffer. Scans the WHOLE buffer
** (upstream only checked buf[0], which loses the keypress if it arrives
** bundled with other bytes — common when the terminal sends a burst, or when
** the user types fast after pasted input).
**
** Two forms are counted:
**   - the raw control byte (Ctrl-\ == 0x1c);
**   - the Kitty keyboard protocol report. When the inner program turns on
**     progressive keyboard enhancement (it emits ESC[>...u — Claude Code,
**     recent nvim, etc. do this), the terminal stops sending the detach char
**     as a control byte and reports it as
**         CSI <codepoint> ; <modifiers>[:<event>] [; <text>] u
**     where <codepoint> is the BASE key, not the control code (Ctrl-\ is
**     reported as '\' == 0x5c, NOT 0x1c). Recover the base codepoint by
**     undoing the control mask (Ctrl+X == X & 0x1f, so base ==
**     detach_char | 0x40). Only event type 1 (press) counts: once the inner
**     app asks for repeat (2) and release (3) events, counting those would
**     turn a single keypress into two hits. */
static int
detach_hits(struct packet *pkt)
{
	const unsigned char *p, *end = pkt->u.buf + pkt->len;
	int hits = 0;

	if (detach_char == -1)
		return 0;

	/* Two hits is all the caller can act on, and every scan below runs on
	** each keystroke — including multi-kilobyte pastes — so stop at two and
	** let memchr do the walking. */
	p = pkt->u.buf;
	while (hits < 2 && (p = memchr(p, detach_char, end - p)) != NULL)
	{
		hits++;
		p++;
		detach_end = (int)(p - pkt->u.buf);
	}
	if (hits < 2 && detach_char < 0x20)
	{
		char want[8];
		int wlen = snprintf(want, sizeof want, "\033[%d;",
			detach_char | 0x40);

		p = pkt->u.buf;
		while (hits < 2 && (p = memchr(p, '\033', end - p)) != NULL)
		{
			const unsigned char *q;
			int ev = 1, field = 0, closed = 0;

			if (end - p < wlen || memcmp(p, want, wlen) != 0)
			{
				p++;
				continue;
			}
			/* Sitting on the <modifiers> field now. */
			for (q = p + wlen; q < end; q++)
			{
				unsigned char b = *q;

				if (b == 'u')
				{
					closed = 1;
					break;
				}
				if (b == ':')
				{
					if (field == 0)
					{
						field = 1;	/* <event> */
						ev = 0;
					}
					continue;
				}
				if (b == ';')
				{
					field = 2;	/* trailing params */
					continue;
				}
				if (b < '0' || b > '9')
					break;
				if (field == 1)
					ev = ev < 1000 ? ev * 10 + (b - '0') : ev;
			}
			if (closed && ev == 1)
			{
				hits++;
				detach_end = (int)(q + 1 - pkt->u.buf);
			}
			p++;
		}
	}
	return hits;
}

/* How long a single detach press waits for a second one before it commits to
** its own action (detaching, unless detach_key = switch). Long enough for a
** comfortable double-tap, short enough that a plain detach still feels
** instant — but "comfortable" is a property of the person typing, so
** DCH_DOUBLE_TAP_MS overrides it. 0 disables the double press entirely and
** makes the single press act at once. */
#define DETACH_DOUBLE_MS	300

/* Monotonic "now", so an NTP step mid-window can neither fire the detach early
** nor strand it. Falls back to the wall clock only where CLOCK_MONOTONIC is
** absent. */
static void
now_us(struct timeval *tv)
{
#ifdef CLOCK_MONOTONIC
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0)
	{
		tv->tv_sec = ts.tv_sec;
		tv->tv_usec = ts.tv_nsec / 1000;
		return;
	}
#endif
	gettimeofday(tv, NULL);
}

static long
detach_double_us(void)
{
	static long us = -1;

	if (us < 0)
	{
		const char *e = getenv("DCH_DOUBLE_TAP_MS");
		char *tail;
		long ms = DETACH_DOUBLE_MS;

		if (e && *e)
		{
			long v = strtol(e, &tail, 10);

			if (*tail == '\0' && v >= 0 && v <= 5000)
				ms = v;
		}
		us = ms * 1000L;
	}
	return us;
}

/* Size follows focus (#100). Two clients can share one session (a terminal
** and an app pane); the one the user focuses should own the pty size. So the
** client turns on focus reporting (DEC 1004) on its own terminal, and a
** focus-in (ESC [ I) re-sends this window's size as a MSG_WINCH. The master
** sets it with TIOCSWINSZ, which compares against the pty's CURRENT size, so
** a size the other client changed is taken back even though this window's
** size never moved. The reports themselves reach the inner program only while
** it has 1004 on (Claude Code does); otherwise they are swallowed.
** DCH_FOCUS_RESIZE=0, or focus_resize = false in the config, turns all of it
** off: no 1004 from the client, nothing intercepted. */
int dch_attach_passive;		/* dch -a --passive (#566) */
static int focus_on;		/* this attach turned 1004 on */
static int inner_focus;		/* the inner program has 1004 on */
static int fo_st, fo_val, fo_hit;	/* focus_scan's parser state */
static unsigned char fpend[2];	/* a trailing ESC / ESC [ held back */
static int fpend_n;
static long long fpend_t;	/* when the held prefix came in (mono_us) */
static unsigned char dq[PKT_MAX];	/* keys a cut-off Esc's gap delays */
static int dq_n;
static long long dq_at;		/* when dq goes out */

/* ponytail: a held ESC waits this long for the rest of a split report — the
** lone Esc key pays it as latency (tmux's escape-time, same trade). Only a
** read that ENDS in ESC or ESC [ waits; a kitty-keyboard Esc (CSI 27 u) never
** does. 50 ms (#117): a loaded host or an ssh hop can space a report's halves
** well past the 5 ms #107 had, and the report then leaked in as typed text.
** A key typed inside the hold no longer needs a short one: the Esc goes out
** at once, the key after the gap it had (focus_filter), so the program never
** reads the two as one Meta-key. 50 ms is the hold before #107, whose only
** complaint was that merge. */
#define FOCUS_HOLD_MS	50

static long long
mono_us(void)
{
	struct timeval tv;

	now_us(&tv);
	return tv.tv_sec * 1000000LL + tv.tv_usec;
}

/* The view's o (#331): a held o repeats 225 ms to 1.8 s after the press, past
** the view's 100 ms pause, into the attach it opened. Leading o bytes are
** dropped while each comes within 700 ms of the attach start or of the last
** dropped one; any other byte, or an o after a longer gap, ends it for good
** and goes on with the rest. Returns what is kept, moved to b's front.
** A repeat delay past about 0.8 s (the window's end) types its o's: a
** longer window would drop more o's typed on purpose (QA 1.66.0 LOW-A2). */
static ssize_t
drop_o(unsigned char *b, ssize_t n)
{
	long long now = mono_us();
	ssize_t i = 0;

	if (now > drop_till)
		drop_till = 0;
	while (drop_till && i < n && b[i] == 'o')
		i++;
	if (i < n)
		drop_till = 0;
	else if (drop_till)
		drop_till = now + 700000;
	memmove(b, b + i, (size_t)(n - i));
	return n - i;
}

static int
focus_wanted(void)
{
	const char *e = getenv("DCH_FOCUS_RESIZE");
	char v[16];

	/* the env var takes the config's off words too (#107) */
	if (!(e && *e) && dch_config_get("focus_resize", v, sizeof v))
		e = v;
	return !(e && (!strcasecmp(e, "false") || !strcmp(e, "0") ||
	               !strcasecmp(e, "no") || !strcasecmp(e, "off")));
}

/* Track the inner program's own 1004 in the session's output, a byte at a
** time so a sequence split across reads still counts: CSI ? Pm h/l with 1004
** anywhere in Pm, and RIS (ESC c), which resets it. 1 when the outer
** terminal's 1004 was just turned off by it and has to be turned back on. */
static int
focus_scan(const unsigned char *b, ssize_t n)
{
	ssize_t i;
	int rearm = 0;

	for (i = 0; i < n; i++)
	{
		unsigned char c = b[i];

		if (fo_st == 1)		/* ESC */
		{
			fo_st = c == '[' ? 2 : 0;
			if (c == 'c')
			{
				inner_focus = 0;
				rearm = 1;
			}
		}
		else if (fo_st == 2)	/* ESC [ */
		{
			fo_st = c == '?' ? 3 : 0;
			fo_val = fo_hit = 0;
		}
		else if (fo_st == 3)	/* ESC [ ? Pm */
		{
			if (c >= '0' && c <= '9')
			{
				fo_val = fo_val < 100000 ? fo_val * 10 + (c - '0')
				                         : fo_val;
				continue;
			}
			fo_hit |= fo_val == 1004;
			fo_val = 0;
			if (c == ';')
				continue;
			if ((c == 'h' || c == 'l') && fo_hit)
			{
				inner_focus = c == 'h';
				rearm |= c == 'l';
			}
			fo_st = 0;
		}
		if (fo_st == 0 && c == '\033')
			fo_st = 1;
	}
	return rearm;
}

/* Take the outer terminal's focus reports out of a keyboard read of len
** bytes in b (room for 2 more): put back what the last read held, note a
** focus-in in *in, keep a report only while the inner program wants them,
** and hold a trailing ESC or ESC [ that may begin one (unless flush). Every
** other byte stays, in order. The new length: what goes out now; what has to
** wait is moved to dq. */
static int
focus_filter(unsigned char *b, int len, int *in, int flush)
{
	long long now = mono_us(), gap = now - fpend_t;
	int i, o = 0, cut = 0;

	if (fpend_n)
	{
		/* A held lone ESC the read does not continue with '[' was the
		** Esc key: it goes out now as its own packet, and what follows
		** it the gap it had later, so the program reads the two apart,
		** not as Meta-<key> (#107, #117). A held ESC [ goes out with
		** the byte after it, as today: a CSI the link split (an arrow
		** key over ssh) stays one sequence. */
		cut = fpend_n == 1 && len && b[0] != '[';
		memmove(b + fpend_n, b, len);
		memcpy(b, fpend, fpend_n);
		len += fpend_n;
		fpend_n = 0;
	}
	for (i = 0; i < len; i++)
	{
		if (b[i] == '\033' && i + 2 < len && b[i + 1] == '[' &&
		    (b[i + 2] == 'I' || b[i + 2] == 'O'))
		{
			*in |= b[i + 2] == 'I';
			if (inner_focus)
			{
				b[o++] = b[i];
				b[o++] = b[i + 1];
				b[o++] = b[i + 2];
			}
			i += 2;
			continue;
		}
		if (!flush && b[i] == '\033' &&
		    (i + 1 == len || (i + 2 == len && b[i + 1] == '[')))
		{
			fpend_n = len - i;
			memcpy(fpend, b + i, fpend_n);
			fpend_t = now;
			dch_trace("client focus hold n=%d", fpend_n);	/* #634 */
			break;
		}
		b[o++] = b[i];
	}
	/* The delay line: past the cut, or all of it behind keys already
	** waiting (order first). shortcut: what joins a waiting dq goes out
	** in one packet with it, so Esc + key typed again inside that gap
	** can merge; a per-chunk queue if anyone types that fast. */
	if (dq_n)
		cut = 0;
	else if (!cut)
		return o;
	if (o > cut)
	{
		if (!dq_n)
			dq_at = now + gap;
		memcpy(dq + dq_n, b + cut, o - cut);
		dq_n += o - cut;
		o = cut;
	}
	return o;
}

/* process_kbd return values. */
#define KBD_OK		0
#define KBD_DETACH	1	/* one detach-key press */
#define KBD_SWITCH	2	/* two presses (detach_key_done says what each does) */

/* What the detach key's presses mean: one detaches and two open the picker,
** or with detach_key = switch (#082), read once per attach, the other way
** round. Detaching exits; the picker returns ATTACH_SWITCH to the caller,
** the same way from either. */
static int detach_swap;

static int
detach_key_done(int s, int twice)
{
	if (twice == detach_swap)
		exit(0);
	dch_trace("client switch requested");
	restore_term();
	close(s);
	return ATTACH_SWITCH;
}

/* The X-ray chord's second key (#187): is the first key in b[0..n) a plain
** x press? The byte, or its kitty report CSI 120 [; 1 [:1]] [; text] u, the
** Caps and Num Lock bits allowed. Kitty key releases before it (the detach
** key's own, with event types on) are skipped. 1: an x; -1: b holds key
** releases and nothing else; 0: anything else. */
static int
xray_x(const unsigned char *b, int n)
{
	int i = 0;

	while (i < n)
	{
		long key = -1, mod = 1, ev = 1, v = -1;
		int fld = 0, sub = 0, j;

		if (b[i] == 'x')
			return 1;
		if (n - i < 3 || b[i] != '\033' || b[i + 1] != '[')
			return 0;
		for (j = i + 2; ; j++)
		{
			unsigned char c;

			if (j == n)
				return 0;
			c = b[j];
			if (c >= '0' && c <= '9')
			{
				v = v < 0 ? c - '0'
				  : v < 100000 ? v * 10 + (c - '0') : v;
				continue;
			}
			if (c != ';' && c != ':' && c != 'u')
				return 0;
			if (v >= 0 && fld == 0 && sub == 0)
				key = v;
			else if (v >= 0 && fld == 1 && sub == 0)
				mod = v;
			else if (v >= 0 && fld == 1 && sub == 1)
				ev = v;
			v = -1;
			if (c == 'u')
				break;
			if (c == ':')
				sub++;
			else
			{
				fld++;
				sub = 0;
			}
		}
		if (ev != 3)
			return key == 'x' && ev == 1 && ((mod - 1) & ~0xc0L) == 0;
		i = j + 1;
	}
	return n > 0 ? -1 : 0;
}

/* The X-ray overlay (#187): the view over this attach, which is never
** retired. The terminal is handed to the view as a detach leaves it (the
** session's modes off, the main screen) and the view runs in a child, the
** host's attach_xray. The master keeps this client attached meanwhile and
** sends it nothing (#311); what it sent before is read and dropped here,
** as is all of an older master's output, so its queue never fills. On the way
** back, the two frames an attach starts with: the master re-arms the
** session's modes and repaints its screen from the mirror, so what came in
** while the view was up is on screen (dch-lite: a SIGWINCH, as on any
** re-attach). A remote attach (#189): s is the relay's, which keeps the one
** attach connection and turns the redraw into the host's 0x05 and 0x07 (the
** program repaints on its SIGWINCH); the view's queries dial their own ctl
** connections. A pipe the child holds tells its end; its children hold it
** too, so a wait with a timeout covers one that outlives it. */
static void
xray_overlay(int s)
{
	struct packet pkt;
	unsigned char buf[BUFSIZE];
	int p[2], live = 1, st = 0;
	pid_t pid = -1;

	dch_trace("client x-ray overlay");
	fputs(TERM_RESET, stdout);
	ps_unshow();
	fflush(stdout);
	/* a remote attach (#231): the relay drops the host's output from here
	** to the MSG_ATTACH below, as for a suspend (the host never sees it),
	** so nothing it passed late lands on the screen the view returns to;
	** a local one (#311): len 1 keeps it attached on the master, which
	** sends it nothing and has the mirror answer the program's queries;
	** len 1 to the relay too: only the view's becomes a 0x35 (#339) */
	memset(&pkt, 0, sizeof pkt);
	pkt.type = MSG_DETACH;
	pkt.len = 1;
	write_packet_or_fail(s, &pkt);
	if (pipe(p) < 0)
		p[0] = -1;
	else
	{
		sigset_t ss, os;

		/* blocked over the fork: die() must not run in the child before
		** its resets, and one for the client finds xray_pid set */
		sigemptyset(&ss);
		sigaddset(&ss, SIGHUP);
		sigaddset(&ss, SIGTERM);
		sigaddset(&ss, SIGINT);
		sigaddset(&ss, SIGQUIT);
		sigprocmask(SIG_BLOCK, &ss, &os);
		if ((pid = fork()) == 0)
		{
			signal(SIGHUP, SIG_DFL);
			signal(SIGTERM, SIG_DFL);
			signal(SIGINT, SIG_DFL);
			signal(SIGQUIT, SIG_DFL);
			signal(SIGCONT, SIG_DFL);
			sigprocmask(SIG_SETMASK, &os, NULL);
			close(s);
			close(p[0]);
			_exit(attach_xray());
		}
		xray_pid = pid;
		sigprocmask(SIG_SETMASK, &os, NULL);
		close(p[1]);
	}
	while (pid > 0)
	{
		struct timeval tv = {1, 0};
		fd_set rs;
		int n;

		FD_ZERO(&rs);
		FD_SET(p[0], &rs);
		if (live)
			FD_SET(s, &rs);
		n = select((s > p[0] ? s : p[0]) + 1, &rs, NULL, NULL, &tv);
		/* stopped and continued under the view: its raw mode is this
		** one (picker_raw_on clears bits cur_term has clear already) */
		if (want_cont)
			term_raw();
		if (n > 0 && live && FD_ISSET(s, &rs))
		{
			ssize_t r = read(s, buf, sizeof buf);

			/* the session ended: the loop's read says so after;
			** a remote dch -d (#217) leaves as a local one does */
			if (r == 0 || (r < 0 && errno != EINTR))
			{
				live = 0;
				if (!r && attach_detached && attach_detached())
					want_detach = 1;
			}
		}
		if (n > 0 && FD_ISSET(p[0], &rs) && read(p[0], buf, 1) == 0)
		{
			while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
				;
			break;
		}
		if (waitpid(pid, &st, WNOHANG) != 0)
			break;
		/* dch -d (SIGUSR1): the view goes first, as in die(), then
		** the client leaves as the main loop does */
		if (want_detach)
		{
			kill(pid, SIGTERM);
			while (waitpid(pid, NULL, 0) < 0 && errno == EINTR)
				;
			xray_pid = 0;
			exit(0);
		}
	}
	xray_pid = 0;
	if (p[0] >= 0)
		close(p[0]);
	if (WIFEXITED(st) && WEXITSTATUS(st) == ATTACH_XRAY_OPENED)
		drop_till = mono_us() + 700000;	/* left with o (#331) */
	term_raw();
	inner_focus = fo_st = fpend_n = dq_n = 0;
	if (focus_on)
		write_buf_or_fail(1, "\033[?1004h", 8);
	/* what the relay passed before it read the MSG_DETACH (#231) */
	while (live && attach_detached)
	{
		ssize_t r = recv(s, buf, sizeof buf, MSG_DONTWAIT);

		if (r == 0)
			live = 0;
		if (r <= 0)
			break;
	}
	if (!live)	/* nothing to attach to: the loop sees the end */
		return;
	memset(&pkt, 0, sizeof pkt);
	pkt.type = MSG_ATTACH;
	write_packet_or_fail(s, &pkt);
	pkt.type = MSG_REDRAW;
	pkt.len = redraw_method == REDRAW_UNSPEC ? REDRAW_WINCH : redraw_method;
	ioctl(0, TIOCGWINSZ, &pkt.u.ws);
	write_packet_or_fail(s, &pkt);
}

/* Handles input from the keyboard. Returns one of KBD_*; on anything but
** KBD_OK the buffer is swallowed rather than forwarded. */
static int
process_kbd(int s, struct packet *pkt)
{
	int i, hits;

	/* Suspend? Scan whole buffer — VMIN=1 usually delivers VSUSP as buf[0],
	** but bracketed/pasted input or fast typing can bundle it with other
	** bytes. Same class of bug as the detach_char scan below. */
	int suspend_hit = 0;
	if (!no_suspend && cur_term.c_cc[VSUSP] != VDISABLE)
	{
		for (i = 0; i < pkt->len; i++)
		{
			if (pkt->u.buf[i] == cur_term.c_cc[VSUSP])
			{
				suspend_hit = 1;
				break;
			}
		}
	}
	if (suspend_hit)
	{
		/* Tell the master that we are suspending. pkt is the PUSH
		** buffer and its len still holds the last keystroke count.
		** Neither DETACH nor ATTACH carries a payload, and masters now
		** read len as the payload size for types they do not know, so
		** leave nothing behind for one to misread. */
		pkt->type = MSG_DETACH;
		pkt->len = 0;
		write_packet_or_fail(s, pkt);

		/* And suspend... on the terminal a detach leaves (#211): the
		** shell must not get the session's alt screen, mouse or focus
		** reports, bracketed paste or kitty keys. The MSG_ATTACH below
		** has the master re-arm them. */
		restore_term();
		kill(getpid(), SIGTSTP);
		term_raw();	/* bg: stops on SIGTTOU here until the fg */
		if (focus_on)
			write_buf_or_fail(1, "\033[?1004h", 8);
		/* What the master sent before it read the MSG_DETACH was for
		** the screen the reset left: drop it, the redraw repaints. */
		{
			unsigned char junk[BUFSIZE];
			ssize_t r;

			while ((r = recv(s, junk, sizeof junk, MSG_DONTWAIT)) > 0)
				;
			/* it ended meanwhile (ECONNRESET: see the main loop's
			** read): the loop sees the end */
			if (r == 0 || (r < 0 && errno == ECONNRESET))
				return KBD_OK;
		}

		/* Tell the master that we are returning. */
		pkt->type = MSG_ATTACH;
		pkt->len = 0;
		write_packet_or_fail(s, pkt);

		/* We would like a redraw, too. Ask for WINCH explicitly so even
		** an older master (whose UNSPEC default was CTRL_L) never types
		** a stray ^L into the program. */
		pkt->type = MSG_REDRAW;
		pkt->len = redraw_method == REDRAW_UNSPEC ? REDRAW_WINCH : redraw_method;
		ioctl(0, TIOCGWINSZ, &pkt->u.ws);
		write_packet_or_fail(s, pkt);
		return KBD_OK;
	}
	/* Detach key. Two presses in one burst (key repeat, or a fast
	** double-tap that arrives in a single read) mean "switch session". */
	hits = detach_hits(pkt);
	if (hits >= 2)
		return KBD_SWITCH;
	if (hits == 1)
		return KBD_DETACH;

	/* Force-redraw bookkeeping: if user pressed Ctrl-L, master will echo
	** it back and the pty will redraw — but mark the window as changed so
	** our next iteration also nudges WINSZ in case the terminal resized
	** silently. */
	for (i = 0; i < pkt->len; i++)
	{
		if (pkt->u.buf[i] == '\f')
		{
			win_changed = 1;
			break;
		}
	}

	/* Push it out. */
	write_packet_or_fail(s, pkt);
	return KBD_OK;
}

int
attach_main(int noerror)
{
	struct packet pkt;
	unsigned char buf[BUFSIZE];
	fd_set readfds;
	int s;
	int detach_pending = 0;
	int cont_redraw = 0;	/* a SIGCONT's repaint, out once s is drained */
	struct timeval detach_at = {0, 0};

	/* Attempt to open the socket. Don't display an error if noerror is
	** set. */
	s = attach_sock >= 0 ? attach_sock : connect_socket(sockname);
	if (s < 0 && errno == ENAMETOOLONG)
	{
		char *slash = strrchr(sockname, '/');

		/* Try to shorten the socket's path name by using chdir. */
		if (slash)
		{
			int dirfd = open(".", O_RDONLY);

			if (dirfd >= 0)
			{
				*slash = '\0';
				if (chdir(sockname) >= 0)
				{
					s = connect_socket(slash + 1);
					if (s >= 0 && fchdir(dirfd) < 0)
					{
						close(s);
						s = -1;
					}
				}
				*slash = '/';
				close(dirfd);
			}
		}
	}
	if (s < 0)
	{
		if (!noerror)
			printf("%s: %s: %s\n", progname, sockname,
			       strerror(errno));
		return 1;
	}

	/* The current terminal settings are equal to the original terminal
	** settings at this point. */
	cur_term = orig_term;
	term_pid = getpid();
	{
		char v[16];

		detach_swap = dch_config_get("detach_key", v, sizeof v) &&
		              !strcmp(v, "switch");
	}

	/* Set a trap to restore the terminal when we die. Once only: a session
	** switch re-enters attach_main in the same process, and atexit slots
	** are a finite resource. */
	{
		static int trapped;

		if (!trapped)
		{
			trapped = 1;
			atexit(restore_term);
		}
	}

	/* Set some signals. */
	signal(SIGPIPE, SIG_IGN);
	signal(SIGXFSZ, on_sigxfsz);
	signal(SIGHUP, die);
	signal(SIGTERM, die);
	signal(SIGINT, die);
	signal(SIGQUIT, die);
	signal(SIGWINCH, win_change);
	signal(SIGUSR1, on_sigusr1);
	signal(SIGUSR2, on_sigusr2);
	signal(SIGURG, on_sigurg);
	tty_stop_handlers();
	signal(SIGTTOU, SIG_DFL);	/* term_raw never sets modes from the bg */

	/* Set raw mode. */
	cur_term.c_iflag &= ~(IGNBRK|BRKINT|PARMRK|ISTRIP|INLCR|IGNCR|ICRNL);
	cur_term.c_iflag &= ~(IXON|IXOFF);
	cur_term.c_oflag &= ~(OPOST);
	cur_term.c_lflag &= ~(ECHO|ECHONL|ICANON|ISIG|IEXTEN);
	cur_term.c_cflag &= ~(CSIZE|PARENB);
	cur_term.c_cflag |= CS8;
	cur_term.c_cc[VLNEXT] = VDISABLE;
	cur_term.c_cc[VMIN] = 1;
	cur_term.c_cc[VTIME] = 0;
	term_raw();

	/* Focus reporting on, before the attach: the master's mode re-arm
	** (ESC[?1004h when the inner program has it) arrives in the replay
	** and focus_scan picks it up from there, so it starts off. */
	focus_on = focus_wanted();
	inner_focus = fo_st = fpend_n = dq_n = 0;
	if (focus_on)
		write_buf_or_fail(1, "\033[?1004h", 8);

	/* Tell the master that we want to attach. len asks for that many
	** rows of scrollback above the replayed screen (#101); the frame has
	** no payload whatever len says, and a master before it ignores len. */
	memset(&pkt, 0, sizeof(struct packet));
	pkt.type = MSG_ATTACH;
	pkt.len = (unsigned short)dch_replay_scrollback();
	write_packet_or_fail(s, &pkt);
	/* #566: passive before the sizing frame below, so that never applies;
	** a master before it skips the frame. shortcut: local only, a remote
	** attach attaches active; upgrade when Prosper hides remote ones. */
	if (dch_attach_passive && attach_sock < 0)
	{
		pkt.type = MSG_PASSIVE;
		pkt.len = 1;
		pkt.u.buf[0] = 1;
		write_packet_or_fail(s, &pkt);
	}
	/* #591: an attach that can switch sessions takes a picker's choice
	** made inside its session, behind a secret only it and the master
	** know: never printed, new each attach. Not -E (no detach key: dch
	** serve's and Prosper's clients), not passive, not remote. */
	swkey[0] = '\0';
	swtail_n = 0;
	swhold_n = 0;
	/* no real randomness (#596): no key, so this attach is never switched */
	if (detach_char >= 0 && !dch_attach_passive && attach_sock < 0 &&
	    ring_secret_hex(swkey) == 0)
	{
		pkt.type = MSG_SWITCH;
		pkt.len = DCH_SWKEY_LEN;
		memcpy(pkt.u.buf, swkey, DCH_SWKEY_LEN);
		write_packet_or_fail(s, &pkt);
	}

	/* We would like a redraw, too. WINCH when unspecified — see the
	** resume path above; a ^L redraw double-types into modern TUIs. */
	pkt.type = MSG_REDRAW;
	pkt.len = redraw_method == REDRAW_UNSPEC ? REDRAW_WINCH : redraw_method;
	ioctl(0, TIOCGWINSZ, &pkt.u.ws);
	write_packet_or_fail(s, &pkt);
	dch_trace("client attached fd=%d sock=%s", s,
	          attach_sock >= 0 ? "(remote)" : sockname);
	drop_till = attach_drop_o ? mono_us() + 700000 : 0;	/* #331 */
	attach_drop_o = 0;

	/* Wait for things to happen */
	while (1)
	{
		int n, in, flush = 0, dq_due = 0;
		long wait_us = -1;
		struct timeval tv, *tvp = NULL;

		/* SIGUSR1 detach — main-loop check avoids exit() inside the
		** signal handler. */
		if (want_detach)
			exit(0);

		/* One detach press seen: hold it for a beat so a second press
		** can turn it into a session switch instead. A real deadline,
		** not a select timeout — a chatty session would otherwise keep
		** waking us and the press would never land. */
		if (detach_pending)
		{
			struct timeval now;
			long us;

			now_us(&now);
			us = (detach_at.tv_sec - now.tv_sec) * 1000000L
			   + (detach_at.tv_usec - now.tv_usec);
			/* Window expired: one press, unless a key is already
			** waiting. dch cannot tell when a byte arrived; what is
			** readable when it gets to look counts as inside the
			** window (#259: a client stopped or descheduled past it).
			** The select below only polls and reads it. A full delay
			** line would not read it: one press, as before. */
			if (us <= 0)
			{
				struct pollfd p = { 0, POLLIN, 0 };

				if (dq_n > (int)sizeof(dq) - 3 ||
				    poll(&p, 1, 0) != 1 || !(p.revents & POLLIN))
					return detach_key_done(s, 0);
				us = 0;
			}
			wait_us = us;
		}
		/* A held ESC prefix: wake when it is due to go out as typed;
		** delayed keys: wake when their gap is up. Timers, so pty
		** output never waits on them. */
		/* held handover bytes no read completed in time go out */
		if (swhold_n)
		{
			long long d = swhold_t + SWITCH_HOLD_MS * 1000LL -
			              mono_us();

			if (d <= 0)
			{
				write_buf_or_fail(1, swhold, swhold_n);
				swhold_n = 0;
			}
			else if (wait_us < 0 || d < wait_us)
				wait_us = (long)d;
		}
		if (fpend_n || dq_n)
		{
			long long now = mono_us(), us = LLONG_MAX, d;

			if (fpend_n)
			{
				d = fpend_t + FOCUS_HOLD_MS * 1000LL - now;
				flush = d <= 0;
				us = d;
			}
			if (dq_n)
			{
				d = dq_at - now;
				dq_due = d <= 0;
				us = d < us ? d : us;
			}
			if (us < 0)
				us = 0;
			if (wait_us < 0 || us < wait_us)
				wait_us = us;
		}
		/* Continued after a stop it did not make (LOW-V9): raw mode back,
		** then a repaint over what the shell wrote meanwhile. No
		** MSG_ATTACH: nothing was reset, so nothing is re-armed. The
		** repaint waits for a poll that finds s drained: a master that
		** dropped the client while it was stopped left its output (on
		** Linux more than one read) and then the end in s, read before
		** a redraw is written to the closed socket (EPIPE, exit 1, no
		** picker). A quiet session's redraw goes out at the first poll.
		** After the timers, which would set their own wait. A SIGCONT
		** landing between this check and the select, or ending a SIGSTOP
		** inside it, wakes it through cont_pipe (LOW-V26). */
		if (want_cont)
		{
			term_raw();
			cont_redraw = 1;
		}
		if (cont_redraw)
			wait_us = 0;
		if (wait_us >= 0)
		{
			tv.tv_sec = wait_us / 1000000;
			tv.tv_usec = wait_us % 1000000;
			tvp = &tv;
		}

		FD_ZERO(&readfds);
		/* a full delay line reads no more keys until it goes out */
		if (dq_n <= (int)sizeof(dq) - 3)
			FD_SET(0, &readfds);
		FD_SET(s, &readfds);
		if (cont_pipe[0] >= 0)
			FD_SET(cont_pipe[0], &readfds);
		n = select((s > cont_pipe[0] ? s : cont_pipe[0]) + 1, &readfds,
		           NULL, NULL, tvp);
		if (n < 0 && errno != EINTR && errno != EAGAIN)
			exit(1);
		if (n > 0 && cont_pipe[0] >= 0 &&
		    FD_ISSET(cont_pipe[0], &readfds))
		{
			while (read(cont_pipe[0], buf, sizeof buf) > 0)
				;
			n--;	/* want_cont, set with it, is the next turn's */
		}
		if (cont_redraw && (n == 0 || (n > 0 && !FD_ISSET(s, &readfds))))
		{
			cont_redraw = 0;
			want_redraw = 1;
		}

		/* Pty activity */
		if (n > 0 && FD_ISSET(s, &readfds))
		{
			ssize_t len = read(s, buf, sizeof(buf)), olen;
			unsigned char comb[sizeof swhold + BUFSIZE], *out;

			if (len <= 0 && attach_lost)
				lost();
			/* Linux: a master that ended with our keys unread in its
			** socket (a SIGKILL) gives one ECONNRESET, then EOF. That is
			** the session's end, as the EOF is on macOS (#271). */
			if (len == 0 || (len < 0 && errno == ECONNRESET))
			{
				dch_trace("client exit: master closed socket%s",
				          len ? " (ECONNRESET)" : "");
				if (attach_end_back && attach_sock < 0)
				{
					restore_term();
					close(s);
					return ATTACH_ENDED;
				}
				exit(0);
			}
			else if (len < 0)
			{
				dch_trace("client exit: read(s) errno=%d", errno);
				exit(1);
			}
			ps_scan(buf, (size_t)len);
			/* The master's handover is its last output (#591):
			** what came before it goes out, then attach_to. */
			out = buf;
			olen = len;
			if (swkey[0])
			{
				size_t emit;

				if (switch_step(buf, (size_t)len, comb, &emit))
				{
					if (emit)
						write_buf_or_fail(1, comb, emit);
					dch_trace("client switch handed: %s",
					          attach_to);
					restore_term();
					close(s);
					return ATTACH_TO;
				}
				swhold_t = mono_us();
				out = comb;
				olen = (ssize_t)emit;
			}
			/* Send the data to the terminal. The inner program
			** turning its 1004 off turns ours off too: back on. */
			if (olen > 0)
				write_buf_or_fail(1, out, olen);
			if (focus_on && olen > 0 && focus_scan(out, olen))
				write_buf_or_fail(1, "\033[?1004h", 8);
			n--;
		}
		/* stdin activity, or a held ESC prefix that nothing completed
		** (flush: it was due before this select, and no byte came), or
		** delayed keys whose time came (first: they are older; stdin
		** stays readable for the next turn). Not after a SIGCONT: the
		** shell's cooked modes are on and the read would wait for an
		** Enter, though select said readable (LOW-V26): raw mode first. */
		in = n > 0 && FD_ISSET(0, &readfds) && !dq_due && !want_cont;
		if (in || (flush && fpend_n) || dq_due)
		{
			ssize_t len = 0;
			int focus_in = 0;

			pkt.type = MSG_PUSH;
			if (dq_due)
			{
				memcpy(pkt.u.buf, dq, dq_n);
				len = dq_n;
				dq_n = 0;
			}
			else
			{
				if (in)
				{
					/* room for a held prefix, and for dq */
					len = read(0, pkt.u.buf, sizeof(pkt.u.buf) -
					           (focus_on ? 2 + dq_n : 0));
					if (len <= 0)
						exit(1);
					n--;
				}
				if (focus_on)
				{
					len = focus_filter(pkt.u.buf, len, &focus_in,
					                   !in);
					win_changed |= focus_in;
					/* all of it a report, held or delayed: no
					** keystroke now, so the detach window stays
					** as it was */
					if (len == 0)
						goto keys_done;
				}
			}

			dch_trace("client push len=%zd in=%d flush=%d dq=%d "
			          "held=%d", len, in, flush, dq_due, fpend_n);
			if (drop_till && (len = drop_o(pkt.u.buf, len)) == 0)
				goto keys_done;
			pkt.len = len;
			if (detach_pending)
			{
				int x = xray_x(pkt.u.buf, (int)len);

				/* key releases only (kitty event types: the
				** detach key's own, in a read of its own) are no
				** key: the window stays open */
				if (x < 0)
					goto keys_done;
				/* The X-ray chord (#187; over a remote attach too,
				** #189): x the next key in the window. The read is
				** the chord's, swallowed whole: what follows the x
				** in it (its own release, the rest of a paste) was
				** typed before the view was drawn, so it reaches
				** neither. */
				if (x && attach_xray)
				{
					detach_pending = 0;
					xray_overlay(s);
					goto keys_done;
				}
			}
			int k = process_kbd(s, &pkt);
			long w = detach_double_us();

			/* Two presses — one burst, or one inside the window the
			** first press opened. */
			if (k == KBD_SWITCH || (k == KBD_DETACH && detach_pending))
				return detach_key_done(s, 1);
			if (k == KBD_DETACH)
			{
				if (w == 0)	/* no double press: one, at once */
					return detach_key_done(s, 0);
				/* the chord in one burst: x after the press */
				if (attach_xray &&
				    xray_x(pkt.u.buf + detach_end,
				           (int)len - detach_end) > 0)
				{
					xray_overlay(s);
					goto keys_done;
				}
				detach_pending = 1;
				now_us(&detach_at);
				detach_at.tv_usec += w;
				detach_at.tv_sec += detach_at.tv_usec / 1000000;
				detach_at.tv_usec %= 1000000;
			}
			/* Anything else ends the window: the first press stands
			** on its own. */
			else if (detach_pending)
				return detach_key_done(s, 0);
		}
keys_done:

		/* Window size changed? */
		if (win_changed)
		{
			win_changed = 0;

			pkt.type = MSG_WINCH;
			ioctl(0, TIOCGWINSZ, &pkt.u.ws);
			write_packet_or_fail(s, &pkt);
		}

		/* The view is up (SIGXFSZ, #339): before a re-arm, the order a
		** 0x35 then a 0x07 came in. Not to the relay (a remote attach):
		** only its own overlay holds the host's output there. */
		if (want_view)
		{
			want_view = 0;
			if (!attach_detached)
			{
				pkt.type = MSG_DETACH;
				pkt.len = 1;
				write_packet_or_fail(s, &pkt);
			}
		}

		/* Redraw requested (SIGUSR2)? Force the program to repaint via an
		** unconditional WINCH at the master, regardless of size change. */
		if (want_redraw || want_rearm)
		{
			/* SIGURG: re-arm the modes first, the redraw repaints */
			if (want_rearm)
			{
				pkt.type = MSG_ATTACH;
				pkt.len = 0;
				write_packet_or_fail(s, &pkt);
			}
			want_redraw = want_rearm = 0;

			pkt.type = MSG_REDRAW;
			pkt.len = REDRAW_WINCH;
			ioctl(0, TIOCGWINSZ, &pkt.u.ws);
			write_packet_or_fail(s, &pkt);
		}
	}
	return 0;
}

int
push_main(void)
{
	struct packet pkt;
	int s;

	/* Attempt to open the socket. */
	s = connect_socket(sockname);
	if (s < 0 && errno == ENAMETOOLONG)
	{
		char *slash = strrchr(sockname, '/');

		/* Try to shorten the socket's path name by using chdir. */
		if (slash)
		{
			int dirfd = open(".", O_RDONLY);

			if (dirfd >= 0)
			{
				*slash = '\0';
				if (chdir(sockname) >= 0)
				{
					s = connect_socket(slash + 1);
					if (s >= 0 && fchdir(dirfd) < 0)
					{
						close(s);
						s = -1;
					}
				}
				*slash = '/';
				close(dirfd);
			}
		}
	}
	if (s < 0)
	{
		printf("%s: %s: %s\n", progname, sockname, strerror(errno));
		return 1;
	}

	/* Set some signals. */
	signal(SIGPIPE, SIG_IGN);

	/* Push the contents of standard input to the socket. */
	pkt.type = MSG_PUSH;
	for (;;)
	{
		ssize_t len;

		len = read(0, pkt.u.buf, sizeof(pkt.u.buf));

		if (len == 0)
			return 0;
		else if (len < 0)
		{
			printf("%s: %s: %s\n", progname, sockname,
			       strerror(errno));
			return 1;
		}

		pkt.len = len;
		write_packet_or_fail(s, &pkt);
	}
}
