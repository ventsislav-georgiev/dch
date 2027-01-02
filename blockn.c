/* `dch --block nudge`: one line to the session a block stands beside, when
** something waits in the block and nobody took it (block.h). */
#include "dtach.h"
#include "bridge.h"
#include "rframe.h"
#include "block.h"

#include <signal.h>

#define NUDGE_MAX 1000000
#define NUDGE_S 4	/* the whole run, however slow the other side */

static void
nudge_late(int sig)
{
	static const char m[] = "dch: nudge: no answer in time\n";

	(void)sig;
	if (write(STDERR_FILENO, m, sizeof m - 1) < 0)
		_exit(1);
	_exit(1);
}

/* 1 to NUDGE_MAX, digits alone, no 0 in front; else 0. */
static long
nudge_count(const char *s)
{
	size_t n = strspn(s, "0123456789");
	long v;

	if (!n || s[n] || s[0] == '0')
		return 0;
	v = strtol(s, NULL, 10);	/* LONG_MAX when too long */
	return v <= NUDGE_MAX ? v : 0;
}

/* `nudge <session> <id> <n>`: one message into the inbox of the Claude in
** that session. Of the block it says the id and the count, never a content or
** a title, and it speaks as the block, never as the operator. 0 sent, 1 an
** error, 2 usage, 3 no Claude there to take it; the last two did nothing. */
int
block_nudge_main(int argc, char **argv)
{
	char text[400], from[BLOCK_ID_MAX + 8], sid[64];
	struct sigaction sa;
	long n, pid;
	int k;

	if (argc != 4 || !name_ok(argv[1]) || !block_id_ok(argv[2]) ||
	    !(n = nudge_count(argv[3])))
	{
		fputs("dch: usage: dch --block nudge <session> <id> <n>\n",
		      stderr);
		return 2;
	}
	memset(&sa, 0, sizeof sa);
	sa.sa_handler = nudge_late;
	sigemptyset(&sa.sa_mask);
	sigaction(SIGALRM, &sa, NULL);
	signal(SIGPIPE, SIG_IGN);	/* an inbox that hangs up is an error */
	alarm(NUDGE_S);
	k = dch_session_claude(argv[1], &pid, sid, sizeof sid);
	if (k > 0)
	{
		snprintf(from, sizeof from, "block %s", argv[2]);
		snprintf(text, sizeof text, "Block %s has %ld new %s for you. "
		         "Read them with: dch --block wait %s. What the block is "
		         "and how to answer in it: dch --block describe %s. How an "
		         "agent uses blocks: dch --block skill.", argv[2], n,
		         n == 1 ? "entry" : "entries", argv[2], argv[2]);
		k = dch_bridge_notify(pid, sid, from, text, 1);
		alarm(0);
		if (k == 0)
			return 0;
		k = k == -1 ? 0 : -1;	/* it ended just now, or has no inbox */
	}
	fprintf(stderr, k ? "dch: nudge: could not reach %s\n"
	                  : "dch: nudge: no Claude in %s takes messages\n",
	        argv[1]);
	return k ? 1 : 3;
}
