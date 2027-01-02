/* `dch --block provide`: a provider's helper, which owns the block's socket
** (block.h). One process, one poll loop, no thread. The provider talks JSON
** lines with it on stdin and stdout; a caller sends one line on the socket and
** gets one back. Nothing here waits for either: every fd of a caller and
** stdout are nonblocking, and every wait has its own time in on_time(). With
** nothing under way there is none, and poll() sleeps until somebody speaks. */
#include "dtach.h"
#include "block.h"
#include "rframe.h"

#include <poll.h>
#include <sys/file.h>

#define CONNS 64		/* callers at one time */
#define CALLS 32		/* calls under way */
#define KEPT 256		/* answered or given up, for a retry */
#define KEPT_BYTES (4u << 20)
#define EVENTS 1000
#define EVENT_BYTES (4u << 20)
#define BATCH 100		/* events of one line of the provider */
#define WAIT_EVENTS 100		/* of one answer */
#define WAIT_BYTES (1u << 20)
#define METHODS 128
#define ABOUT_MAX 8192
#define SESSIONS 256
#define READERS 1024		/* past it the one unused longest is forgotten */
#define WAITERS 8		/* of one session */
#define UNSENT_MAX (8u << 20)	/* to the provider: then calls are busy */
#define BAD_LINES 20
#define LINE_MAX_IN BLOCK_REPLY_MAX	/* one line of the provider */
#define STALL_MS 30000		/* a caller that takes no byte of its answer */
#define LINGER_MS 2000
#define ID_SECS 3600		/* an id this folder gave out is not given again */
#define READER_CAP (256 + BLOCK_NAME_MAX + 8)
#define RID_CAP (BLOCK_NAME_MAX + 1)

/* Who calls: a session is its master process, never its name. */
enum { W_NONE, W_REMOTE, W_MASTER };
struct who
{
	int kind;
	long pid;
	long long start;
};

enum { C_FREE, C_READ, C_WAIT, C_CALL, C_CLOSE, C_OUT, C_LINGER };
struct conn
{
	int st, fd;
	struct sb in, out;
	size_t off;		/* of out, sent */
	long long due;		/* now_ms, 0 none */
	long pid;
	long long start, since, no, seq;
	char session[256], reader[READER_CAP], rid[RID_CAP];
	struct who who;
	int shared, linger;
	long long deliver;	/* the last event in out, 0 none */
};

struct call
{
	long long no, due;	/* no 0: free; due: after it, not under way */
	size_t at;		/* where its line starts, as h.queued counts */
	int keep, act, done, late, gone;
	struct who who;
	char reader[READER_CAP], rid[RID_CAP], method[RID_CAP], params[65];
	char *out;		/* the answer's line */
	size_t n;
};

struct event
{
	long long n;
	char *js;
	size_t len;
	char *by;		/* the reader that made it, NULL: not said */
	int wake, given;	/* given: a reader has had it */
};

struct method
{
	char name[RID_CAP];
	const char *effect;
};

struct reader
{
	char name[READER_CAP];
	long long ack, given, used;	/* ack -1: none yet */
	char chain[33];		/* its newest wait's, "-" of none, "" no wait yet */
	int on;			/* the provider heard that it waits */
	long long off_at;	/* nobody waits: when it hears that too */
};

static struct
{
	char dir[1024], id[BLOCK_ID_MAX + 1], instance[RID_CAP];
	struct dch_block b;
	char session[256];
	char *about, *state, *methods, *closed;	/* JSON; closed NULL: open */
	char *holder;				/* in state; NULL none */
	struct method m[METHODS];
	int nm, only, remote, shown;		/* shown -1: not said */
	struct who who[SESSIONS];
	int nwho;
	long long rev;				/* -1: none */
	struct event ev[EVENTS + 1];
	int nev;
	size_t evbytes;
	long long last, trimmed;	/* the newest number, the newest trimmed */
	struct reader rd[READERS];
	int nrd;
	long long tick;
	struct conn c[CONNS];
	struct call call[CALLS + KEPT];
	long long no;
	long long close_no, close_due, end_due;	/* end_due: after a yes */
	size_t close_at;
	int close_gone;
	struct sb in, to;	/* from the provider, to it */
	size_t scan, off;	/* of in, looked at; of to, sent */
	size_t queued, sent;	/* bytes of to, ever */
	int skip, bad, ready, over;
	int lfd, sig[2];
	struct stat sock;
	char path[PATH_MAX];
	long long wake_due, wake_n, woke;	/* wake_n: the event it is for */
	int told;		/* 1: no wake until a wait; 2: until sessions change */
	pid_t nudge;		/* the run that tells */
	long long asked, tried;	/* the newest event then; of one that failed */
	long long hello_due, accept_at;
	long long ten;		/* the contract's 10 s, in ms */
	const char *code;	/* of a hello that failed */
} h;

static volatile sig_atomic_t stop;

static void
on_sig(int s)
{
	int e = errno;

	(void)s;
	stop = 1;
	(void)!write(h.sig[1], "", 1);
	errno = e;
}

/* ---- JSON ------------------------------------------------------------- */

/* Token t as it was written; null for none. */
static void
sb_tok(struct sb *b, const struct json_parser *jp, int t)
{
	int q;

	if (t < 0)
	{
		sb_s(b, "null");
		return;
	}
	q = jp->tok[t].kind == JSON_STRING;
	sb_add(b, jp->text + jp->tok[t].start - q,
	       (size_t)(jp->tok[t].end - jp->tok[t].start + 2 * q));
}

/* One line for a caller: what moves a terminal or turns its text around goes
** as \u.... (json_quote's set). Only blanks between tokens can be below 0x20
** in JSON that parsed. */
static void
sb_clean(struct sb *b, const char *s, size_t n)
{
	const unsigned char *u = (const unsigned char *)s;
	size_t i, from = 0, l;
	unsigned cp;
	char e[8];

	for (i = 0; i < n; i += l)
	{
		l = 1;
		if (u[i] >= 0x20 && u[i] < 0x7f)
			continue;
		cp = u[i];
		if (u[i] >= 0x80 && !(l = dch_utf8_len(u + i, n - i)))
		{
			b->bad = 1;
			return;
		}
		if (l == 2)
			cp = (u[i] & 31u) << 6 | (u[i + 1] & 63u);
		else if (l == 3)
			cp = (u[i] & 15u) << 12 | (u[i + 1] & 63u) << 6 |
			     (u[i + 2] & 63u);
		if (!(cp < 0xa0 || cp == 0x61c || cp == 0x200e || cp == 0x200f ||
		      (cp >= 0x2028 && cp <= 0x202e) ||
		      (cp >= 0x2066 && cp <= 0x2069)))
			continue;
		sb_add(b, s + from, i - from);
		from = i + l;
		if (cp < 0x20)
			sb_s(b, " ");
		else
		{
			snprintf(e, sizeof e, "\\u%04x", cp);
			sb_s(b, e);
		}
	}
	sb_add(b, s + from, n - from);
}

/* b as its callers get it, so that its size is the one they see; b->bad when
** that is over lim. */
static void
sb_final(struct sb *b, size_t lim)
{
	struct sb o = { 0 };

	o.lim = lim;
	if (!b->bad)
		sb_clean(&o, b->p, b->n);
	o.bad |= b->bad;
	free(b->p);
	*b = o;
}

/* [a-z_]{1,32} */
static int
code_ok(const char *s)
{
	size_t n = strspn(s, "abcdefghijklmnopqrstuvwxyz_");

	return n && n <= 32 && !s[n];
}

static int
instance_ok(const char *s)
{
	return block_name_ok(s, 0) && !strchr(s, '.');
}

static void
random_id(char out[33])
{
	unsigned char r[16];
	int i;

	if (dch_random_bytes(r, sizeof r) != 0)
	{
		long long t = now_ms();	/* no secret: only not the same twice */

		memset(r, 0, sizeof r);
		memcpy(r, &t, sizeof t);
		t = (long long)getpid() << 20 ^ ++h.tick;
		memcpy(r + 8, &t, sizeof t);
	}
	for (i = 0; i < 16; i++)
		snprintf(out + 2 * i, 3, "%02x", r[i]);
}

/* ---- the provider's side ---------------------------------------------- */

/* One line to the provider; the loop sends it. */
static void
tell(const struct sb *l)
{
	if (l->bad)
		return;
	if (h.off && h.off >= h.to.n / 2)
	{
		memmove(h.to.p, h.to.p + h.off, h.to.n - h.off);
		h.to.n -= h.off;
		h.off = 0;
	}
	sb_add(&h.to, l->p, l->n);
	sb_add(&h.to, "\n", 1);
	h.queued += l->n + 1;
}

/* {"<key>":<no>} */
static void
tell_no(const char *key, long long no)
{
	struct sb b = { 0 };

	sb_s(&b, "{\"");
	sb_s(&b, key);
	sb_s(&b, "\":");
	sb_ll(&b, no);
	sb_s(&b, "}");
	tell(&b);
	free(b.p);
}

/* {"<key>":{"reader":"..","n":<n>}} */
static void
tell_reader(const char *key, const char *reader, long long n)
{
	struct sb b = { 0 };

	sb_s(&b, "{\"");
	sb_s(&b, key);
	sb_s(&b, "\":{\"reader\":");
	sb_q(&b, reader);
	sb_s(&b, ",\"n\":");
	sb_ll(&b, n);
	sb_s(&b, "}}");
	tell(&b);
	free(b.p);
}

/* ---- answers ---------------------------------------------------------- */

static void
conn_free(struct conn *c)
{
	if (c->fd >= 0)
		close(c->fd);
	free(c->in.p);
	free(c->out.p);
	memset(c, 0, sizeof *c);
	c->fd = -1;
}

/* Does a wait of this reader stand? */
static int
waiting(const char *reader)
{
	int i;

	for (i = 0; i < CONNS; i++)
		if (h.c[i].st == C_WAIT && !strcmp(h.c[i].reader, reader))
			return 1;
	return 0;
}

/* {"waiting":{"reader":"..","on":..}}, when the provider does not know it. */
static void
tell_waiting(struct reader *r, int on)
{
	struct sb b = { 0 };

	r->off_at = 0;
	if (r->on == on)
		return;
	r->on = on;
	sb_s(&b, "{\"waiting\":{\"reader\":");
	sb_q(&b, r->name);
	sb_s(&b, on ? ",\"on\":true}}" : ",\"on\":false}}");
	tell(&b);
	free(b.p);
}

/* However a wait ended, its reader is looked at here, before the next poll:
** nobody waits for 2 s, and the provider hears it. Returns the next time one
** is due, 0 for none. */
static long long
waiting_due(long long now)
{
	long long next = 0;
	int i;

	for (i = 0; i < h.nrd; i++)
	{
		struct reader *r = &h.rd[i];

		if (!r->on)
			continue;
		if (waiting(r->name))
			r->off_at = 0;
		else if (!r->off_at)
			r->off_at = now + h.ten / 5;
		else if (now >= r->off_at)
			tell_waiting(r, 0);
		if (r->off_at && (!next || r->off_at < next))
			next = r->off_at;
	}
	return next;
}

static struct reader *
reader_of(const char *name)
{
	struct reader *old = NULL;
	int i;

	for (i = 0; i < h.nrd; i++)
	{
		if (!strcmp(h.rd[i].name, name))
		{
			h.rd[i].used = ++h.tick;
			return &h.rd[i];
		}
		/* who waits is not forgotten; that is at most CONNS of them */
		if ((!old || h.rd[i].used < old->used) &&
		    !(h.rd[i].on && waiting(h.rd[i].name)))
			old = &h.rd[i];
	}
	if (h.nrd < READERS || !old)
		old = &h.rd[h.nrd < READERS ? h.nrd++ : 0];
	tell_waiting(old, 0);
	copy_str(old->name, sizeof old->name, name);
	old->ack = -1;
	old->given = 0;
	old->chain[0] = 0;
	old->used = ++h.tick;
	return old;
}

/* Did this reader make the event? Then its waits pass it over. */
static int
own(const struct event *e, const char *reader)
{
	return e->by && !strcmp(e->by, reader);
}

/* This reader has had what is there up to n, but what it made itself. */
static void
gave(const char *reader, long long n)
{
	int i;

	for (i = 0; i < h.nev && h.ev[i].n <= n; i++)
		if (!own(&h.ev[i], reader))
		{
			h.ev[i].given = 1;
			if (h.ev[i].n == h.wake_n)
				h.wake_due = 0;	/* another has its own time */
		}
}

/* A `wait` gave its reader everything up to n. */
static void
delivered(const char *reader, long long n)
{
	struct reader *r = reader_of(reader);

	if (n > r->given)
	{
		r->given = n;
		tell_reader("delivered", reader, n);
	}
	gave(reader, n);
}

/* Sends what it can of c's answer; the whole of it ends c. */
static void
conn_flush(struct conn *c)
{
	while (c->fd >= 0 && c->off < c->out.n)
	{
		ssize_t k = write(c->fd, c->out.p + c->off, c->out.n - c->off);

		if (k < 0 && errno == EINTR)
			continue;
		if (k < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
			return;
		if (k <= 0)
		{
			conn_free(c);
			return;
		}
		c->off += (size_t)k;
		c->due = now_ms() + STALL_MS;
	}
	if (c->fd < 0)
		return;		/* the fuzz target's */
	if (c->deliver)
		delivered(c->reader, c->deliver);
	if (!c->linger)
	{
		conn_free(c);
		return;
	}
	/* a caller still in its write hears the answer, not a broken pipe */
	shutdown(c->fd, SHUT_WR);
	c->st = C_LINGER;
	c->due = now_ms() + LINGER_MS;
}

/* The line s[0..n) is c's answer. */
static void
answer(struct conn *c, const char *s, size_t n)
{
	static const char big[] = "{\"error\":{\"code\":\"too_big\",\"message\":"
	                          "\"the answer is over 4 MiB\"}}";

	free(c->in.p);
	memset(&c->in, 0, sizeof c->in);
	c->st = C_OUT;
	c->due = now_ms() + STALL_MS;
	c->out.lim = BLOCK_REPLY_MAX;
	if (s)
		sb_clean(&c->out, s, n);
	sb_s(&c->out, "\n");
	if (!s || c->out.bad)
	{
		free(c->out.p);
		memset(&c->out, 0, sizeof c->out);
		c->deliver = 0;
		sb_s(&c->out, big);
		sb_s(&c->out, "\n");
	}
	conn_flush(c);
}

static void
answer_sb(struct conn *c, struct sb *b)
{
	answer(c, b->bad ? NULL : b->p, b->n);
	free(b->p);
}

/* {"error":{..}} onto b; more: further members, each after a comma. */
static void
sb_error(struct sb *b, const char *code, const char *msg, const char *more)
{
	sb_s(b, "{\"error\":{\"code\":\"");
	sb_s(b, code);
	sb_s(b, "\",\"message\":");
	sb_q(b, msg);
	sb_s(b, more);
	sb_s(b, "}}");
}

static void
fail_more(struct conn *c, const char *code, const char *msg, const char *more)
{
	struct sb b = { 0 };

	c->deliver = 0;
	sb_error(&b, code, msg, more);
	answer_sb(c, &b);
}

static void
fail(struct conn *c, const char *code, const char *msg)
{
	fail_more(c, code, msg, "");
}

static void
fail_unknown(struct conn *c, const char *msg)
{
	char m[RID_CAP + 32];

	snprintf(m, sizeof m, ",\"request_id\":\"%s\"", c->rid);
	fail_more(c, "unknown", msg, m);
}

/* ,"rev":<n>} or }, the end of a {"result":.. */
static void
sb_rev(struct sb *b, long long rev)
{
	if (rev >= 0)
	{
		sb_s(b, ",\"rev\":");
		sb_ll(b, rev);
	}
	sb_s(b, "}");
}

/* ---- who sees it ------------------------------------------------------ */

static int
who_is(const struct who *a, const struct who *b)
{
	long long d = a->start - b->start;

	return a->kind == b->kind &&
	       (a->kind != W_MASTER ||
	        (a->pid == b->pid && d <= DCH_START_SLOP && -d <= DCH_START_SLOP));
}

static int
visible(const struct who *w)
{
	int i;

	if (w->kind == W_REMOTE)
		return h.remote;
	if (!h.only)
		return 1;
	for (i = 0; i < h.nwho && w->kind == W_MASTER; i++)
		if (who_is(w, &h.who[i]))
			return 1;
	return 0;
}

static void
not_found(struct conn *c)
{
	fail(c, "not_found", "no such block");
}

/* An answer to a caller whose line was not read, so that whether it came over
** a host is not known: nothing of the block to one who may not see it. */
static void
fail_blind(struct conn *c, const char *code, const char *msg)
{
	if (visible(&c->who))
		fail(c, code, msg);
	else
		not_found(c);
}

/* ---- calls ------------------------------------------------------------ */

static int
callers(int st, long long no)
{
	int i, n = 0;

	for (i = 0; i < CONNS; i++)
		n += h.c[i].st == st && h.c[i].no == no;
	return n;
}

static struct call *
call_no(long long no)
{
	int i;

	for (i = 0; i < CALLS + KEPT; i++)
		if (h.call[i].no && h.call[i].no == no)
			return &h.call[i];
	return NULL;
}

static int
under_way(const struct call *k)
{
	return k->no && !k->done &&
	       (now_ms() < k->due || callers(C_CALL, k->no));
}

static void
call_free(struct call *k)
{
	free(k->out);
	memset(k, 0, sizeof *k);
}

/* The kept answers within KEPT and KEPT_BYTES, oldest out first, the newest
** always stays. A call given up is kept too: it may have happened. */
static void
kept_trim(void)
{
	for (;;)
	{
		struct call *old = NULL;
		size_t bytes = 0;
		int i, n = 0;

		for (i = 0; i < CALLS + KEPT; i++)
		{
			struct call *k = &h.call[i];

			if (!k->no || under_way(k))
				continue;
			if (!k->keep)
			{
				call_free(k);
				continue;
			}
			n++;
			bytes += k->n;
			if (!old || k->no < old->no)
				old = k;
		}
		if (!old || n < 2 || (n <= KEPT && bytes <= KEPT_BYTES))
			return;
		call_free(old);
	}
}

/* c waits no more for its call or close: it was told `unknown` (late), or it
** left. The provider hears it once, of the last one. */
static void
caller_out(int st, long long no, int late)
{
	struct call *k;

	if (callers(st, no))
		return;
	if (st == C_CLOSE)
	{
		if (!no || no != h.close_no || h.end_due || h.close_gone)
			return;
		h.close_gone = 1;
		tell_no(late ? "late" : "gone", no);
		return;
	}
	if (!(k = call_no(no)) || k->done || (late ? k->late : k->gone))
		return;
	if (late)
		k->late = 1;
	else
		k->gone = 1;
	tell_no(late ? "late" : "gone", no);
}

/* The caller went away, or is dropped. */
static void
conn_left(struct conn *c)
{
	int st = c->st;
	long long no = c->no;

	conn_free(c);
	if (st == C_CALL || st == C_CLOSE)
		caller_out(st, no, 0);
}

/* Its answer does not come: it may have happened. */
static void
conn_unknown(struct conn *c, const char *msg)
{
	int st = c->st;
	long long no = c->no;

	fail_unknown(c, msg);
	caller_out(st, no, 1);
}

/* ,"caller":{..} */
static void
sb_caller(struct sb *b, const struct conn *c, const char *claimed)
{
	sb_s(b, ",\"caller\":{\"session\":");
	sb_q(b, c->who.kind == W_MASTER ? c->session : "");
	sb_s(b, ",\"claimed\":");
	sb_q(b, c->who.kind == W_MASTER && !strcmp(c->session, claimed) ? ""
	        : claimed);
	sb_s(b, ",\"pid\":");
	sb_ll(b, c->pid);
	sb_s(b, ",\"start_us\":");
	sb_ll(b, c->start);
	sb_s(b, ",\"master\":");
	if (c->who.kind == W_MASTER)
	{
		sb_s(b, "{\"pid\":");
		sb_ll(b, c->who.pid);
		sb_s(b, ",\"start_us\":");
		sb_ll(b, c->who.start);
		sb_s(b, "}");
	}
	else
		sb_s(b, "null");
	sb_s(b, ",\"reader\":");
	sb_q(b, c->reader);
	sb_s(b, c->who.kind == W_REMOTE ? ",\"remote\":true"
	        : ",\"remote\":false");
	if (c->shared && c->who.kind != W_REMOTE)
		sb_s(b, ",\"shared\":true");
	sb_s(b, "}");
}

/* A caller's line of a call or an act. */
static void
do_call(struct conn *c, const struct json_parser *jp, int act, long long ms,
        const char *claimed)
{
	char name[RID_CAP], params[65], m[80];
	struct call *k, *kept = NULL, *slot = NULL;
	const struct method *me = NULL;
	struct sb b = { 0 }, p = { 0 };
	long long want = -1, now = now_ms();
	int t, r, i, n = 0;

	if (jstr(jp, 0, "method", name, sizeof name) != 1 || !block_method_ok(name))
	{
		fail(c, "bad_request", "method: [a-z][a-z0-9_.-]{0,63}");
		return;
	}
	if ((r = jint(jp, 0, "if_rev", &want)) < 0 || (r && want < 0))
	{
		fail(c, "bad_request", "if_rev is a number from 0");
		return;
	}
	t = dch_json_field(jp, 0, "params");
	if (t != -1 && (t < 0 || jp->tok[t].kind != JSON_OBJECT))
	{
		fail(c, "bad_request", "params is one JSON object");
		return;
	}
	if (t >= 0 && jp->tok[t].end - jp->tok[t].start > BLOCK_PARAMS_MAX)
	{
		fail(c, "too_big", "params are over 256 KiB");
		return;
	}
	if (t >= 0)
		sb_tok(&p, jp, t);
	else
		sb_s(&p, "{}");
	if (p.bad)
	{
		free(p.p);
		fail(c, "busy", "out of memory");
		return;
	}
	dch_sha256_hex(p.p, p.n, params);

	kept_trim();
	for (i = 0; i < CALLS + KEPT; i++)
	{
		k = &h.call[i];
		if (!k->no)
			slot = k;
		else
		{
			n += under_way(k);
			if (k->keep && who_is(&k->who, &c->who) &&
			    (k->who.kind == W_MASTER ||
			     !strcmp(k->reader, c->reader)) &&
			    !strcmp(k->rid, c->rid))
				kept = k;
		}
	}
	if (kept && kept->act == act && !strcmp(kept->method, name) &&
	    !strcmp(kept->params, params))
	{
		free(p.p);
		if (kept->done)
		{
			answer(c, kept->out, kept->n);
			return;
		}
		c->st = C_CALL;
		c->no = kept->no;
		c->due = now + ms;
		return;
	}
	for (i = 0; i < h.nm; i++)
		if (!strcmp(h.m[i].name, name))
			me = &h.m[i];
	if (!me)
		fail(c, "method_not_found", "no such method");
	else if (act != !strcmp(me->effect, "outside"))
	{
		snprintf(m, sizeof m, ",\"effect\":\"%s\"", me->effect);
		fail_more(c, "wrong_effect", act ? "use call for this method"
		          : "use act for this method", m);
	}
	else if (kept)
		fail(c, "bad_request",
		     "this request id was used for something else");
	else if (want >= 0 && want != h.rev)
	{
		m[0] = '\0';
		if (h.rev >= 0)
			snprintf(m, sizeof m, ",\"rev\":%lld", h.rev);
		fail_more(c, "conflict", "the block has another rev", m);
	}
	else if (h.end_due)
		fail(c, "gone", "the block is ending; nothing was sent");
	else if (n >= CALLS)
		fail(c, "busy", "32 calls are under way");
	else if (h.to.n - h.off >= UNSENT_MAX)
		fail(c, "busy", "the provider does not read");
	else if (!slot)
		fail(c, "busy", "too many calls");	/* kept_trim left one */
	else
	{
		sb_s(&b, "{\"call\":");
		sb_ll(&b, h.no + 1);
		sb_s(&b, ",\"method\":\"");
		sb_s(&b, name);
		sb_s(&b, "\",\"effect\":\"");
		sb_s(&b, me->effect);
		sb_s(&b, "\",\"params\":");
		sb_add(&b, p.p, p.n);
		sb_s(&b, ",\"request_id\":\"");
		sb_s(&b, c->rid);
		sb_s(&b, "\"");
		if (want >= 0)
		{
			sb_s(&b, ",\"if_rev\":");
			sb_ll(&b, want);
		}
		sb_caller(&b, c, claimed);
		sb_s(&b, ",\"timeout_ms\":");
		sb_ll(&b, ms);
		sb_s(&b, "}");
		if (b.bad)
			fail(c, "busy", "out of memory");
		else
		{
			slot->no = ++h.no;
			slot->due = now + ms;
			slot->at = h.queued;
			slot->keep = strcmp(me->effect, "read") != 0;
			slot->act = act;
			slot->who = c->who;
			memcpy(slot->reader, c->reader, sizeof slot->reader);
			memcpy(slot->rid, c->rid, sizeof slot->rid);
			memcpy(slot->method, name, sizeof slot->method);
			memcpy(slot->params, params, sizeof slot->params);
			tell(&b);
			c->st = C_CALL;
			c->no = slot->no;
			c->due = slot->due;
		}
		free(b.p);
	}
	free(p.p);
}

/* ---- events and waits ------------------------------------------------- */

/* ,"first_event":..,"last_event":.. */
static void
sb_ends(struct sb *b)
{
	sb_s(b, ",\"first_event\":");
	sb_ll(b, h.nev ? h.ev[0].n : 0);
	sb_s(b, ",\"last_event\":");
	sb_ll(b, h.last);
}

/* c's events when there are any: 1 when it has its answer. */
static int
wait_serve(struct conn *c)
{
	long long since = c->since < 0 ? h.trimmed : c->since;
	struct sb b = { 0 };
	size_t bytes = 0;
	int i, k = 0;

	if (h.closed)
		return 0;
	if (since < h.trimmed)
	{
		sb_ends(&b);
		sb_add(&b, "", 1);
		fail_more(c, "gap", "events after this number are gone: read the "
		          "state again, then wait from last_event",
		          b.bad ? "" : b.p);
		free(b.p);
		return 1;
	}
	for (i = 0; i < h.nev && h.ev[i].n <= since; i++)
		;
	/* its own alone: passed, so that they can be trimmed while it waits */
	for (; i < h.nev && own(&h.ev[i], c->reader); i++)
		if (c->since >= 0)
			c->since = h.ev[i].n;
	if (i == h.nev)
		return 0;
	sb_s(&b, "{\"result\":{\"instance\":\"");
	sb_s(&b, h.instance);
	sb_s(&b, "\",\"events\":[");
	for (; i < h.nev; since = h.ev[i++].n)
	{
		if (own(&h.ev[i], c->reader))
			continue;
		if (k == WAIT_EVENTS ||
		    (k && bytes + h.ev[i].len > WAIT_BYTES))
			break;
		if (k++)
			sb_s(&b, ",");
		sb_add(&b, h.ev[i].js, h.ev[i].len);
		bytes += h.ev[i].len;
		c->deliver = h.ev[i].n;
	}
	sb_s(&b, "],\"last\":");
	sb_ll(&b, since);	/* what it made itself counts as passed */
	sb_s(&b, i < h.nev ? ",\"more\":true}" : ",\"more\":false}");
	sb_rev(&b, h.rev);
	answer_sb(c, &b);
	return 1;
}

static void
serve_waits(void)
{
	int i;

	for (i = 0; i < CONNS; i++)
		if (h.c[i].st == C_WAIT)
			(void)wait_serve(&h.c[i]);
}

static void
do_wait(struct conn *c, const struct json_parser *jp, long long ms)
{
	struct reader *r;
	struct conn *old = NULL;
	long long since = 0, nth = 0;
	char link[64] = "-";
	int i, s, n = 0;

	if ((s = jint(jp, 0, "since", &since)) < 0 || (s && since < 0))
	{
		fail(c, "bad_request", "since is a number from 0");
		return;
	}
	if (s && dch_json_field(jp, 0, "instance") < 0)
	{
		fail(c, "bad_request", "since needs the instance it is from");
		return;
	}
	if (since > h.last)
	{
		fail(c, "bad_request", "since is after the last event");
		return;
	}
	if ((i = jstr(jp, 0, "link", link, sizeof link)) != 0 &&
	    (i < 0 || !(nth = block_link(link))))
	{
		fail(c, "bad_request", "link is not <32 hex>.<n>");
		return;
	}
	link[32] = 0;		/* the chain alone */
	r = reader_of(c->reader);
	if (nth > 1 && r->chain[0] && strcmp(r->chain, link) != 0)
	{
		fail(c, "superseded", "a newer wait of this reader took over: "
		     "do not start another");
		return;
	}
	if (s && since > r->ack)
	{
		r->ack = since;
		gave(c->reader, since);	/* also what it read by a describe */
		if (since)
			tell_reader("read", c->reader, since);
	}
	if (h.end_due)
	{
		fail(c, "gone", "the block is ending");
		return;
	}
	h.told = 0;	/* also when it is closed: tell them once it is not */
	h.tried = 0;
	if (h.closed && nth < 2)	/* a later link is a wait that is there */
	{
		struct sb b = { 0 };

		sb_s(&b, "{\"error\":");
		sb_s(&b, h.closed);
		sb_s(&b, "}");
		answer_sb(c, &b);
		return;
	}
	memcpy(r->chain, link, sizeof r->chain);
	for (i = 0; i < CONNS; i++)
		if (h.c[i].st == C_WAIT && !strcmp(h.c[i].reader, c->reader))
			fail(&h.c[i], "superseded", "a newer wait of this reader took "
			     "over: do not start another");
	for (i = 0; i < CONNS; i++)
		if (h.c[i].st == C_WAIT && who_is(&h.c[i].who, &c->who))
		{
			n++;
			if (!old || h.c[i].seq < old->seq)
				old = &h.c[i];
		}
	if (old && n >= WAITERS)
		fail(old, "superseded", "8 newer waits of this session took over: "
		     "do not start another");
	c->st = C_WAIT;
	c->seq = ++h.tick;
	c->since = s ? since : r->ack;
	c->due = ms ? now_ms() + ms : 0;
	if (!wait_serve(c))
		tell_waiting(r, 1);
}

static void
ev_trim(void)
{
	int k = 0;

	while (h.nev - k > EVENTS || (h.nev - k > 1 && h.evbytes > EVENT_BYTES))
	{
		h.trimmed = h.ev[k].n;
		h.evbytes -= h.ev[k].len;
		free(h.ev[k].by);
		free(h.ev[k++].js);
	}
	h.nev -= k;
	if (k)
		memmove(h.ev, h.ev + k, (size_t)h.nev * sizeof *h.ev);
}

/* A reader as a wait has it: <session> or - or remote:<as>, then /<as>. */
static int
reader_ok(const char *s)
{
	char a[READER_CAP], *as;

	copy_str(a, sizeof a, s);
	if ((as = strchr(a, '/')))
		*as++ = '\0';
	return (name_ok(a) || !strcmp(a, "-")) && (!as || block_name_ok(as, 1));
}

/* A provider saves its events, also one that these refused. */
static const char ev_big[] = "an event over 4 MiB";
static const char ev_by[] = "by is a reader, as in the caller of a call";

/* Object t as the event *e after number last; nothing of the block changes. */
static const char *
ev_make(const struct json_parser *jp, int t, long long last, struct event *e)
{
	long long n, at = (long long)time(NULL);
	char kind[RID_CAP], by[READER_CAP];
	struct sb b = { 0 };
	int r;

	if (jp->tok[t].kind != JSON_OBJECT || jint(jp, t, "n", &n) != 1 ||
	    n <= last || n > (1LL << 53))
		return "an event needs an n above the last one";
	if (jstr(jp, t, "kind", kind, sizeof kind) != 1 || !block_name_ok(kind, 0))
		return "an event needs a kind: 1 to 64 of A-Z a-z 0-9 . _ -";
	if (jint(jp, t, "at", &at) < 0 || dch_json_field(jp, t, "data") == -2)
		return "a bad at or data of an event";
	r = jnull(jp, t, "by") ? 0 : jstr(jp, t, "by", by, sizeof by);
	if (r < 0 || (r && !reader_ok(by)))
		return ev_by;
	sb_s(&b, "{\"n\":");
	sb_ll(&b, n);
	sb_s(&b, ",\"kind\":\"");
	sb_s(&b, kind);
	sb_s(&b, "\",\"at\":");
	sb_ll(&b, at);
	sb_s(&b, ",\"data\":");
	sb_tok(&b, jp, dch_json_field(jp, t, "data"));
	sb_s(&b, "}");
	sb_final(&b, BLOCK_RESULT_MAX);
	if (b.bad)
	{
		free(b.p);
		return ev_big;
	}
	memset(e, 0, sizeof *e);
	if (r && !(e->by = strdup(by)))
	{
		free(b.p);
		return "out of memory";
	}
	e->n = n;
	e->js = b.p;
	e->len = b.n;
	e->wake = jbool(jp, t, "wake") == 1;
	return NULL;
}

/* e onto the end: it is the block's now. */
static void
ev_put(const struct event *e)
{
	h.ev[h.nev++] = *e;
	h.last = e->n;
	h.evbytes += e->len;
	ev_trim();
}

/* ---- one line of a caller --------------------------------------------- */

static void
do_describe(struct conn *c)
{
	struct sb b = { 0 };

	sb_s(&b, "{\"result\":{\"id\":\"");
	sb_s(&b, h.id);
	sb_s(&b, "\",\"type\":\"");
	sb_s(&b, h.b.type);
	sb_s(&b, "\",\"title\":");
	sb_q(&b, h.b.title);
	sb_s(&b, ",\"about\":");
	sb_s(&b, h.about);
	sb_s(&b, ",\"instance\":\"");
	sb_s(&b, h.instance);
	sb_s(&b, "\",\"beside\":");
	sb_q(&b, h.b.beside);
	sb_s(&b, ",\"session\":");
	sb_q(&b, h.session);
	sb_s(&b, ",\"provider_pid\":");
	sb_ll(&b, (long long)getppid());
	sb_s(&b, h.shown < 0 ? ",\"shown\":null" : h.shown ? ",\"shown\":true"
	         : ",\"shown\":false");
	sb_s(&b, ",\"holder\":");
	sb_s(&b, h.holder ? h.holder : "null");
	sb_s(&b, h.closed ? ",\"closed_for_reads\":" : ",\"state\":");
	sb_s(&b, h.closed ? h.closed : h.state);
	sb_s(&b, ",\"methods\":");
	sb_s(&b, h.methods);
	sb_ends(&b);
	sb_s(&b, "}");
	sb_rev(&b, h.rev);
	answer_sb(c, &b);
}

static void
do_close(struct conn *c, const char *claimed)
{
	struct sb b = { 0 };

	if (!h.close_no)
	{
		h.close_no = ++h.no;
		h.close_due = now_ms() + h.ten;
		h.close_gone = 0;
		h.close_at = h.queued;
		sb_s(&b, "{\"close\":");
		sb_ll(&b, h.close_no);
		sb_caller(&b, c, claimed);
		sb_s(&b, "}");
		tell(&b);
		free(b.p);
	}
	c->st = C_CLOSE;
	c->no = h.close_no;
	c->due = 0;		/* close_due or end_due */
}

/* s[0..n) and a NUL: the one line of c. c has its answer, or waits. */
static void
caller_line(struct conn *c, const char *s, size_t n)
{
	static const char *const ops[] = { "describe", "call", "act", "wait",
	                                   "close" };
	struct json_parser jp;
	char op[16], as[RID_CAP], inst[RID_CAP], claimed[256], hex[33], m[32];
	long long v = 0, ms = 0;
	int o = -1, i, r, ra, ri, rt, call;

	if (n > BLOCK_REQ_MAX || memchr(s, '\0', n) ||
	    dch_json_parse(&jp, s) != 0 || jp.tok[0].kind != JSON_OBJECT)
	{
		if (n <= BLOCK_REQ_MAX && !memchr(s, '\0', n))
			dch_json_free(&jp);
		c->linger = n > BLOCK_REQ_MAX;
		fail_blind(c, n > BLOCK_REQ_MAX ? "too_big" : "bad_request",
		           n > BLOCK_REQ_MAX ? "the request is over 260 KiB"
		           : "the request is not one line of JSON");
		return;
	}
	ra = jstr(&jp, 0, "as", as, sizeof as);
	if (jbool(&jp, 0, "remote") == 1)
	{
		c->who.kind = W_REMOTE;
		snprintf(c->reader, sizeof c->reader, "remote:%s",
		         ra == 1 ? as : "-");
	}
	else
		snprintf(c->reader, sizeof c->reader, "%s%s%s",
		         c->who.kind == W_MASTER ? c->session : "-",
		         ra == 1 ? "/" : "", ra == 1 ? as : "");
	if (!visible(&c->who))
	{
		dch_json_free(&jp);
		not_found(c);
		return;
	}
	if (jstr(&jp, 0, "op", op, sizeof op) == 1)
		for (i = 0; i < 5; i++)
			if (!strcmp(op, ops[i]))
				o = i;
	call = o == 1 || o == 2;
	r = jstr(&jp, 0, "request_id", c->rid, sizeof c->rid);
	ri = jstr(&jp, 0, "instance", inst, sizeof inst);
	rt = jint(&jp, 0, "timeout_ms", &ms);
	if (jstr(&jp, 0, "claimed", claimed, sizeof claimed) != 1)
		claimed[0] = '\0';
	if (jint(&jp, 0, "v", &v) != 1 || v != BLOCK_V)
	{
		snprintf(m, sizeof m, ",\"v\":%d", BLOCK_V);
		fail_more(c, "bad_request", "this block speaks version 1", m);
	}
	else if (o < 0)
		fail(c, "bad_request", "op: describe, call, act, wait or close");
	else if (ra < 0 || (ra && !block_name_ok(as, 1)))
		fail(c, "bad_request", "as: 1 to 64 of A-Z a-z 0-9 . _ @ -");
	else if (r < 0 || (r && !block_name_ok(c->rid, 0)))
		fail(c, "bad_request", "request_id: 1 to 64 of A-Z a-z 0-9 . _ -");
	else if (ri < 0 || (ri && !instance_ok(inst)))
		fail(c, "bad_request", "instance: 1 to 64 of A-Z a-z 0-9 _ -");
	else if (rt < 0 || (rt && (ms < 1 || ms > (call ? 600000 : 86400000))))
		fail(c, "bad_request", call ? "timeout_ms: 1 to 600000"
		     : "timeout_ms: 1 to 86400000");
	else if (ri && strcmp(inst, h.instance) != 0)
	{
		char q[RID_CAP + 32];

		snprintf(q, sizeof q, ",\"instance\":\"%s\"", h.instance);
		fail_more(c, "instance", "the block of this id is another one now",
		          q);
	}
	else
	{
		if (!r)
		{
			random_id(hex);
			memcpy(c->rid, hex, sizeof hex);
		}
		if (o == 0)
			do_describe(c);
		else if (call)
			do_call(c, &jp, o == 2, rt ? ms : 30000, claimed);
		else if (o == 3)
			do_wait(c, &jp, ms);
		else
			do_close(c, claimed);
	}
	dch_json_free(&jp);
}

/* ---- one line of the provider ----------------------------------------- */

static int
set_str(char **to, struct sb *b)
{
	if (b->bad || !b->p)
	{
		free(b->p);
		return -1;
	}
	free(*to);
	*to = b->p;
	return 0;
}

static const char *
set_state(const struct json_parser *jp, int o)
{
	int t = dch_json_field(jp, o, "state"), f;
	struct sb b = { 0 }, w = { 0 };

	if (t != -1 && (t < 0 || jp->tok[t].kind != JSON_OBJECT))
		return "state is an object";
	f = t >= 0 ? jcont(jp, t, "holder", JSON_OBJECT) : -1;
	if (f >= 0)
		sb_tok(&w, jp, f);
	sb_tok(&b, jp, t);
	if (w.bad || set_str(&h.state, &b) < 0)
	{
		free(w.p);
		return "out of memory";
	}
	free(h.holder);
	h.holder = w.p;
	return NULL;
}

static const char *
set_rev(const struct json_parser *jp, int o)
{
	long long v;
	int r = jint(jp, o, "rev", &v);

	if (r < 0 || (r && v < 0))
		return "rev is a number from 0";
	if (r)
		h.rev = v;
	return NULL;
}

/* The about of object o as JSON onto b: 0, or -1. */
static int
sb_about(struct sb *b, const struct json_parser *jp, int o)
{
	char *s = malloc(ABOUT_MAX + 1);
	int r = s ? jstr(jp, o, "about", s, ABOUT_MAX + 1) : -1;

	if (r >= 0)
		sb_q(b, r ? s : "");
	free(s);
	return r < 0 || b->bad ? -1 : 0;
}

static const char *
set_methods(const struct json_parser *jp, int o)
{
	static const char *const eff[] = { "read", "write", "outside" };
	static struct method m[METHODS];
	int t = dch_json_field(jp, o, "methods"), i, k, n = 0;
	const char *why = NULL;
	struct sb b = { 0 };
	char e[16];

	if (t != -1 && (t < 0 || jp->tok[t].kind != JSON_ARRAY))
		return "methods is a list";
	sb_s(&b, "[");
	for (i = t + 1; t >= 0 && i < jp->tok[t].next && !why; i = jp->tok[i].next)
	{
		int p = dch_json_field(jp, i, "params");

		if (n == METHODS)
			why = "more than 128 methods";
		else if (jstr(jp, i, "name", m[n].name, sizeof m[n].name) != 1 ||
		         !block_method_ok(m[n].name))
			why = "a method's name is [a-z][a-z0-9_.-]{0,63}";
		else if (p == -2)
			why = "params twice in a method";
		for (k = 0; !why && k < n; k++)
			if (!strcmp(m[k].name, m[n].name))
				why = "two methods of one name";
		if (why)
			break;
		m[n].effect = eff[2];
		if (jstr(jp, i, "effect", e, sizeof e) == 1)
			for (k = 0; k < 3; k++)
				if (!strcmp(e, eff[k]))
					m[n].effect = eff[k];
		sb_s(&b, n ? ",{\"name\":\"" : "{\"name\":\"");
		sb_s(&b, m[n].name);
		sb_s(&b, "\",\"effect\":\"");
		sb_s(&b, m[n].effect);
		sb_s(&b, "\",\"about\":");
		if (sb_about(&b, jp, i) < 0)
			why = "a method's about is a string of at most 8 KiB";
		sb_s(&b, ",\"params\":");
		sb_tok(&b, jp, p);
		sb_s(&b, "}");
		n++;
	}
	sb_s(&b, "]");
	if (why || set_str(&h.methods, &b) < 0)
	{
		if (why)
			free(b.p);
		return why ? why : "out of memory";
	}
	memcpy(h.m, m, sizeof h.m);
	h.nm = n;
	return NULL;
}

static const char *
set_sessions(const struct json_parser *jp, int o)
{
	static struct who w[SESSIONS];
	int t = dch_json_field(jp, o, "sessions"), i, n = 0;
	long long pid, start;

	if (t != -1 && (t < 0 || jp->tok[t].kind != JSON_ARRAY))
		return "sessions is a list";
	for (i = t + 1; t >= 0 && i < jp->tok[t].next; i = jp->tok[i].next)
	{
		if (n == SESSIONS)
			return "more than 256 sessions";
		if (jp->tok[i].kind != JSON_OBJECT ||
		    jint(jp, i, "pid", &pid) != 1 || pid < 1 || pid > INT_MAX ||
		    jint(jp, i, "start_us", &start) != 1 || start < 1)
			return "a session needs pid and start_us";
		w[n].kind = W_MASTER;
		w[n].pid = (long)pid;
		w[n++].start = start;
	}
	memcpy(h.who, w, sizeof h.who);
	h.nwho = n;
	return NULL;
}

/* Who may not see the block any more gets nothing of it. */
static void
sessions_changed(void)
{
	int i;

	for (i = 0; i < CONNS; i++)
	{
		struct conn *c = &h.c[i];

		if (c->st < C_WAIT || c->st > C_CLOSE || visible(&c->who))
			continue;
		if (c->st == C_WAIT)
			fail(c, "gone", "the block is not there for this session "
			     "any more");
		else
			conn_unknown(c, "the block is not there for this session any "
			             "more");
	}
	if (h.told == 2)
		h.told = 0;
}

static const char *
set_title(const struct json_parser *jp, int o)
{
	struct dch_block b = h.b;

	if (jstr(jp, o, "title", b.title, sizeof b.title) != 1 ||
	    dch_block_bad(&b))
		return "a title has at most 120 characters, no control characters";
	h.b = b;
	return NULL;
}

/* {"code":"..","message":"..",..}, an error a provider gives. */
static int
error_ok(const struct json_parser *jp, int t)
{
	char code[33];

	return t >= 0 && jp->tok[t].kind == JSON_OBJECT &&
	       jstr(jp, t, "code", code, sizeof code) == 1 && code_ok(code) &&
	       dch_json_field(jp, t, "message") >= 0;
}

static const char *
set_closed(const struct json_parser *jp)
{
	int t = dch_json_field(jp, 0, "closed_for_reads");
	struct sb b = { 0 };

	if (jnull(jp, 0, "closed_for_reads"))
	{
		free(h.closed);
		h.closed = NULL;
		serve_waits();
		return NULL;
	}
	if (!error_ok(jp, t))
		return "closed_for_reads is null or an error with code and message";
	sb_tok(&b, jp, t);
	return set_str(&h.closed, &b) < 0 ? "out of memory" : NULL;
}

/* {"reply":<no>,..} */
static const char *
provider_reply(const struct json_parser *jp)
{
	int r = dch_json_field(jp, 0, "result"), e = dch_json_field(jp, 0, "error");
	int ok = r >= 0 && e == -1, i;
	const char *why = NULL;
	struct sb b = { 0 };
	struct call *k;
	long long no;

	if (jint(jp, 0, "reply", &no) != 1)
		return "reply is a call's number";
	if (!ok && !(r == -1 && error_ok(jp, e)))
		why = "a reply has a result, or an error with code and message";
	if (no == h.close_no && no && !h.end_due)
	{
		if (why)
			return why;	/* no yes and no no: it may still come */
		if (ok)
		{
			/* they hear it when the block is gone */
			h.end_due = now_ms() + h.ten;
			return NULL;
		}
		sb_s(&b, "{\"error\":");
		sb_tok(&b, jp, e);
		sb_s(&b, "}");
		for (i = 0; i < CONNS; i++)
			if (h.c[i].st == C_CLOSE)
				answer(&h.c[i], b.bad ? NULL : b.p, b.n);
		free(b.p);
		h.close_no = 0;
		return NULL;
	}
	if (!(k = call_no(no)) || k->done)
		return NULL;
	if (!why)
		why = set_rev(jp, 0);
	if (why)
	{
		char m[RID_CAP + 32];

		snprintf(m, sizeof m, ",\"request_id\":\"%s\"", k->rid);
		sb_error(&b, "unknown", "the provider's answer cannot be read", m);
	}
	else
	{
		sb_s(&b, ok ? "{\"result\":" : "{\"error\":");
		sb_tok(&b, jp, ok ? r : e);
		if (ok)
			sb_rev(&b, h.rev);
		else
			sb_s(&b, "}");
		sb_final(&b, BLOCK_REPLY_MAX - 1);
		if (b.bad || (ok && jp->tok[r].end - jp->tok[r].start >
		              BLOCK_RESULT_MAX))
		{
			free(b.p);
			memset(&b, 0, sizeof b);
			sb_error(&b, "too_big", ok ? "it was done, its result is over "
			         "4 MiB" : "its error is over 4 MiB", "");
		}
	}
	k->done = 1;
	for (i = 0; i < CONNS; i++)
		if (h.c[i].st == C_CALL && h.c[i].no == no)
			answer(&h.c[i], b.bad ? NULL : b.p, b.n);
	if (k->keep && !b.bad)
	{
		k->out = b.p;
		k->n = b.n;
	}
	else
	{
		free(b.p);
		call_free(k);
	}
	kept_trim();
	return why;
}

/* hello, object o: NULL, or what is wrong with it, h.code then its code. */
static const char *
hello(const struct json_parser *jp, int o)
{
	struct sb b = { 0 };
	const char *why;
	char see[16];
	long long top = 0;
	int t, i, r;

	h.code = "bad_request";
	if (jstr(jp, o, "type", h.b.type, sizeof h.b.type) < 0 ||
	    jstr(jp, o, "title", h.b.title, sizeof h.b.title) < 0 ||
	    jstr(jp, o, "beside", h.b.beside, sizeof h.b.beside) < 0)
		return "a bad type, title or beside";
	if (dch_block_bad(&h.b))
		return "type: 1 to 32 of a-z 0-9 -; title: at most 120 characters, "
		       "no control characters; beside: a session's name";
	if (jstr(jp, o, "session", h.session, sizeof h.session) < 0 ||
	    (h.session[0] && !name_ok(h.session)))
		return "session is a session's name";
	if (sb_about(&b, jp, o) < 0 || set_str(&h.about, &b) < 0)
		return "about is a string of at most 8 KiB";
	r = jstr(jp, o, "instance", h.instance, sizeof h.instance);
	if (r < 0 || (r && !instance_ok(h.instance)))
		return "instance: 1 to 64 of A-Z a-z 0-9 _ -";
	if (!r)
		random_id(h.instance);
	r = jstr(jp, o, "visible", see, sizeof see);
	if (r < 0 || (r && strcmp(see, "all") != 0 && strcmp(see, "session") != 0))
		return "visible is all or session";
	h.only = r && !strcmp(see, "session");
	h.remote = !h.only;
	if (dch_json_field(jp, o, "remote") != -1 &&
	    (h.remote = jbool(jp, o, "remote")) < 0)
		return "remote is true or false";
	if ((why = set_rev(jp, o)) || (why = set_state(jp, o)) ||
	    (why = set_methods(jp, o)) || (why = set_sessions(jp, o)))
		return why;
	t = dch_json_field(jp, o, "events");
	if (t != -1 && (t < 0 || jp->tok[t].kind != JSON_ARRAY))
		return "events is a list";
	for (i = t + 1; t >= 0 && i < jp->tok[t].next; i = jp->tok[i].next)
	{
		struct event e;

		why = ev_make(jp, i, h.last, &e);
		if (why == ev_big || why == ev_by)
		{
			fprintf(stderr, "dch: block: a saved event is left out: %s\n",
			        why);
			continue;
		}
		if (why)
			return why;
		ev_put(&e);
		/* the provider keeps from n on: what was before is trimmed */
		if (h.nev == 1 && !h.trimmed)
			h.trimmed = h.last - 1;
	}
	t = dch_json_field(jp, o, "acks");
	if (t != -1 && (t < 0 || jp->tok[t].kind != JSON_OBJECT))
		return "acks is an object";
	for (i = t + 1; t >= 0 && i < jp->tok[t].next; i = jp->tok[i + 1].next)
	{
		char name[READER_CAP];
		struct reader *rd;
		long long n;

		if (dch_json_decode(jp, i, name, sizeof name) != 0 || !name[0] ||
		    tok_int(jp, i + 1, &n) < 0 || n < 0 || n > (1LL << 53))
			return "acks are numbers by reader";
		rd = reader_of(name);
		rd->ack = rd->given = n;
		gave(name, n);
		if (n > top)
			top = n;
	}
	/* read to there, and the events up to it are not all kept: numbers go on
	 * after it, and who is behind hears gap */
	if (top > h.last)
	{
		while (h.nev)
		{
			free(h.ev[--h.nev].by);
			free(h.ev[h.nev].js);
		}
		h.evbytes = 0;
		h.last = h.trimmed = top;
	}
	return NULL;
}

static const char *
event_line(const struct json_parser *jp)
{
	struct event e;
	const char *why = ev_make(jp, dch_json_field(jp, 0, "event"), h.last, &e);

	if (why)
		return why;
	ev_put(&e);
	serve_waits();
	return NULL;
}

/* {"events":[..]}: all of them before any wait is answered, or none. */
static const char *
events_line(const struct json_parser *jp)
{
	static struct event e[BATCH];
	int t = dch_json_field(jp, 0, "events"), i, k, n = 0;
	const char *why = NULL;

	if (jp->tok[t].kind != JSON_ARRAY || jp->tok[t].next == t + 1)
		return "events is a list of 1 to 100 events";
	for (i = t + 1; i < jp->tok[t].next && !why; i = jp->tok[i].next)
		if (n == BATCH)
			why = "more than 100 events in one line";
		else if (!(why = ev_make(jp, i, n ? e[n - 1].n : h.last, &e[n])))
			n++;
	for (k = 0; k < n; k++)
		if (why)
		{
			free(e[k].by);
			free(e[k].js);
		}
		else
			ev_put(&e[k]);
	if (!why)
		serve_waits();
	return why;
}

/* One line of the provider after its hello: NULL, or what is wrong. */
static const char *
provider_line(const char *s, size_t n)
{
	static const char *const keys[] = { "reply", "event", "state", "title",
		"shown", "methods", "sessions", "closed_for_reads", "events" };
	const char *why = "not one of the lines a provider sends";
	struct json_parser jp;
	int k, key = -1, many = 0;

	if (memchr(s, '\0', n))
		return "a NUL byte";
	if (dch_json_parse(&jp, s) != 0 || jp.tok[0].kind != JSON_OBJECT)
	{
		dch_json_free(&jp);
		return "not a JSON object";
	}
	for (k = 0; k < 9; k++)
		if (dch_json_field(&jp, 0, keys[k]) != -1)
		{
			many += key >= 0 || dch_json_field(&jp, 0, keys[k]) < 0;
			key = k;
		}
	if (many)
		why = "two things in one line";
	else if (key == 0)
		why = provider_reply(&jp);
	else if (key == 1)
		why = event_line(&jp);
	else if (key == 2)
	{
		if (!(why = set_rev(&jp, 0)))
			why = set_state(&jp, 0);
	}
	else if (key == 3)
		why = set_title(&jp, 0);
	else if (key == 4)
	{
		if (jbool(&jp, 0, "shown") < 0)
			why = "shown is true or false";
		else
		{
			h.shown = jbool(&jp, 0, "shown");
			why = NULL;
		}
	}
	else if (key == 5)
		why = set_methods(&jp, 0);
	else if (key == 6)
	{
		if (!(why = set_sessions(&jp, 0)))
			sessions_changed();
	}
	else if (key == 7)
		why = set_closed(&jp);
	else if (key == 8)
		why = events_line(&jp);
	dch_json_free(&jp);
	return why;
}

/* The provider's first line: NULL, or why there is no block. */
static const char *
hello_line(const char *s, size_t n)
{
	const char *why = "the first line is {\"v\":1,\"hello\":{..}}";
	struct json_parser jp;
	long long v;
	int o;

	h.code = "bad_request";
	if (n > BLOCK_RESULT_MAX)
	{
		h.code = "too_big";
		return "the first line is over 4 MiB";
	}
	if (memchr(s, '\0', n))
		return why;
	if (dch_json_parse(&jp, s) == 0 &&
	    (o = jcont(&jp, 0, "hello", JSON_OBJECT)) >= 0)
	{
		if (jint(&jp, 0, "v", &v) != 1 || v != BLOCK_V)
			why = "this dch speaks version 1";
		else
			why = hello(&jp, o);
	}
	dch_json_free(&jp);
	return why;
}

/* ---- the folder ------------------------------------------------------- */

int
block_lock(const char *dir, int ms)
{
	char p[PATH_MAX];
	long long end = now_ms() + ms;
	int fd;

	if (snprintf(p, sizeof p, "%s/.ids", dir) >= (int)sizeof p ||
	    (fd = open(p, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600)) < 0)
		return -1;
	while (flock(fd, LOCK_EX | LOCK_NB) != 0)
	{
		if ((errno != EWOULDBLOCK && errno != EINTR) || now_ms() >= end)
		{
			close(fd);
			return -1;
		}
		(void)poll(NULL, 0, 20);
	}
	return fd;
}

void
block_ids(int fd, struct sb *b)
{
	static char buf[1 << 20];
	long long now = (long long)time(NULL), t;
	ssize_t n = pread(fd, buf, sizeof buf - 1, 0);
	char *s, *e, *nl;

	if (n <= 0)
		return;
	buf[n] = '\0';
	for (s = buf; (nl = strchr(s, '\n')); s = nl + 1)
	{
		*nl = '\0';
		t = strtoll(s, &e, 10);
		if (e == s || *e != ' ' || !block_id_ok(e + 1) ||
		    t > now + ID_SECS || t < now - ID_SECS)
			continue;
		sb_add(b, s, (size_t)(nl - s));
		sb_s(b, "\n");
	}
}

int
block_ids_has(const struct sb *b, const char *id)
{
	char k[BLOCK_ID_MAX + 3];

	snprintf(k, sizeof k, " %s\n", id);
	return b->p && strstr(b->p, k) != NULL;
}

/* h.path free for a new socket, a dead helper's removed: 0; 1 when it is
** taken. With the lock. */
static int
path_taken(void)
{
	struct stat st;

	if (snprintf(h.path, sizeof h.path, "%s/%s", h.dir, h.id) >=
	    (int)sizeof h.path)
		return 1;
	if (lstat(h.path, &st) != 0)
		return errno != ENOENT;
	if (!S_ISSOCK(st.st_mode) || st.st_uid != geteuid() ||
	    !sock_dead(h.path))
		return 1;
	return unlink(h.path) != 0;
}

/* The socket, ready for callers under its id: NULL, or why not. want: the
** id, or NULL for <type>-<n>. */
static const char *
offer(const char *want)
{
	const char *why = NULL;
	struct sockaddr_un un;
	struct sb ids = { 0 };
	char tmp[PATH_MAX], line[BLOCK_ID_MAX + 32];
	int lock, n;

	h.code = "bad_request";
	if (want && !block_id_ok(want))
		return "an id is [a-z0-9][a-z0-9_-]{0,47}";
	if (!want && !block_id_ok(h.b.type))
		return "a type that starts with - makes no id";
	h.code = "refused";
	if (block_dir(h.dir, sizeof h.dir, 1) < 0)
		return "the blocks' folder is not this user's alone";
	if ((lock = block_lock(h.dir, 5000)) < 0)
		return "the blocks' folder is locked";
	block_ids(lock, &ids);
	if (want)
	{
		copy_str(h.id, sizeof h.id, want);
		if (path_taken())
		{
			h.code = "exists";
			why = "this id is taken";
		}
	}
	else
		for (n = 1; ; n++)
		{
			snprintf(h.id, sizeof h.id, "%s-%d", h.b.type, n);
			if (!block_ids_has(&ids, h.id) && !path_taken())
				break;
			if (n == 99999)
			{
				h.code = "exists";
				why = "no free id";
				break;
			}
		}
	memset(&un, 0, sizeof un);
	un.sun_family = AF_UNIX;
	if (!why && (snprintf(tmp, sizeof tmp, "%s/.new-%ld", h.dir,
	                      (long)getpid()) >= (int)sizeof un.sun_path ||
	             strlen(h.path) >= sizeof un.sun_path))
		why = "the folder's path is too long for a socket";
	if (!why)
	{
		strcpy(un.sun_path, tmp);
		(void)unlink(tmp);
		if ((h.lfd = socket(AF_UNIX, SOCK_STREAM, 0)) < 0 ||
		    cloexec(h.lfd) < 0 || nonblock(h.lfd) < 0 ||
		    bind(h.lfd, (struct sockaddr *)&un, sizeof un) < 0 ||
		    listen(h.lfd, 128) < 0 || lstat(tmp, &h.sock) < 0 ||
		    rename(tmp, h.path) < 0)
		{
			why = "the socket cannot be made";
			(void)unlink(tmp);
		}
	}
	if (!why)
	{
		snprintf(line, sizeof line, "%lld %s\n", (long long)time(NULL), h.id);
		sb_s(&ids, line);
		/* a write that fails only forgets which ids were used */
		if (!ids.bad && ftruncate(lock, 0) == 0)
			(void)!pwrite(lock, ids.p, ids.n, 0);
	}
	free(ids.p);
	close(lock);
	return why;
}

/* The socket goes, if it is still ours. */
static void
unoffer(void)
{
	struct stat st;
	int lock = block_lock(h.dir, 1000);

	if (lstat(h.path, &st) == 0 && st.st_ino == h.sock.st_ino &&
	    st.st_dev == h.sock.st_dev)
		(void)unlink(h.path);
	if (lock >= 0)
		close(lock);
}

/* ---- the pointer ------------------------------------------------------ */

/* No reader has had it, and the session beside did not make it. An agent in
** that session with a name of its own (<session>/<as>) is another one. */
static int
for_beside(const struct event *e)
{
	return !e->given && !own(e, h.b.beside);
}

/* May the session beside be told? With visible: session only when its live
** master is one of them. */
static int
wake_ok(void)
{
	char name[256];
	long long start;
	long pid;
	int i, sh;

	if (!h.only)
		return 1;
	for (i = 0; i < h.nwho; i++)
		if (dch_caller_of(h.who[i].pid, name, sizeof name, &pid, &start,
		                  &sh) == 0 && !strcmp(name, h.b.beside))
		{
			struct who w = { W_MASTER, pid, start };

			if (who_is(&w, &h.who[i]))
				return 1;
		}
	return 0;
}

/* The nudge ended with s. Nobody was told when that is not 0: the next event
** with wake tries again, and not these. */
static void
nudged(int s)
{
	h.nudge = 0;
	if (s == 0 || h.told != 1)
		return;
	h.told = 0;
	h.tried = h.asked;
}

static void
wake(void)
{
	char n[24], verb[] = "--block", nudge[] = "nudge";
	char *av[] = { dch_exe, verb, nudge, h.b.beside, h.id, n, NULL };
	int i, k = 0, fd;

	h.wake_due = 0;
	for (i = 0; i < h.nev; i++)
		k += for_beside(&h.ev[i]);
	if (!k)
		return;		/* the one it was for is trimmed by now */
	h.told = 2;
	if (!wake_ok())
		return;
	snprintf(n, sizeof n, "%d", k);
	h.told = 1;
	h.asked = h.last;
	h.woke = now_ms();
	if ((h.nudge = fork()) < 0)
		nudged(-1);
	if (h.nudge == 0)
	{
		if ((fd = open("/dev/null", O_RDWR)) < 0 || dup2(fd, 0) < 0 ||
		    dup2(fd, 1) < 0 || dup2(fd, 2) < 0)
			_exit(127);
		exec_prep();
		execv(dch_exe, av);
		_exit(127);
	}
}

/* The time of the next wake, when an event waits for one. */
static void
wake_arm(long long now)
{
	int i;

	if (!h.b.beside[0] || h.b.beside[0] == '-' || h.told || h.closed ||
	    h.nudge)
	{
		h.wake_due = 0;
		return;
	}
	if (h.wake_due)
		return;
	for (i = 0; i < h.nev; i++)
		if (h.ev[i].wake && h.ev[i].n > h.tried &&
		    for_beside(&h.ev[i]))
		{
			h.wake_n = h.ev[i].n;
			h.wake_due = now + h.ten;
			if (h.woke && h.wake_due < h.woke + 6 * h.ten)
				h.wake_due = h.woke + 6 * h.ten;
			return;
		}
}

/* ---- the loop --------------------------------------------------------- */

static void
sooner(long long *at, long long due)
{
	if (due && (!*at || due < *at))
		*at = due;
}

/* What is due by now; when the next thing is, 0 for nothing. */
static long long
on_time(long long now)
{
	long long next = 0;
	pid_t pid;
	int i;

	if (h.close_no && !h.end_due && now >= h.close_due)
	{
		for (i = 0; i < CONNS; i++)
			if (h.c[i].st == C_CLOSE)
				conn_unknown(&h.c[i], "the provider did not answer; the "
				             "block stays");
		h.close_no = 0;
	}
	for (i = 0; i < CONNS; i++)
	{
		struct conn *c = &h.c[i];

		if (c->st == C_FREE || !c->due)
			continue;
		if (now >= c->due)
		{
			if (c->st == C_WAIT)
				fail(c, "timeout", "nothing came");
			else if (c->st == C_CALL)
				conn_unknown(c, "no answer in time: it may have happened");
			else
				conn_free(c);
		}
		if (c->st != C_FREE)
			sooner(&next, c->due);
	}
	sooner(&next, waiting_due(now));
	if (h.close_no)
		sooner(&next, h.end_due ? h.end_due : h.close_due);
	if (!h.ready)
		sooner(&next, h.hello_due);
	if (h.accept_at <= now)
		h.accept_at = 0;
	sooner(&next, h.accept_at);
	if (h.nudge && (pid = waitpid(h.nudge, &i, WNOHANG)) != 0 &&
	    !(pid < 0 && errno == EINTR))
		nudged(pid < 0 ? -1 : i);
	wake_arm(now);
	if (h.wake_due && now >= h.wake_due)
		wake();
	sooner(&next, h.wake_due);
	if (h.nudge)
		sooner(&next, now + 100);	/* it takes 4 s at most */
	return next;
}

static int
peer_is_user(int fd)
{
#ifdef SO_PEERCRED
	/* struct ucred needs _GNU_SOURCE; its ABI is { pid, uid, gid }. */
	unsigned int cr[3];
	socklen_t l = sizeof cr;

	return getsockopt(fd, SOL_SOCKET, SO_PEERCRED, cr, &l) == 0 &&
	       cr[1] == (unsigned int)geteuid();
#else
	uid_t u;
	gid_t gr;

	return getpeereid(fd, &u, &gr) == 0 && u == geteuid();
#endif
}

/* Who c is, once: a pid can be another process's later. */
static void
conn_who(struct conn *c)
{
	struct timespec ts;
	long mpid;
	long long mstart;

	clock_gettime(CLOCK_REALTIME, &ts);
	c->pid = fd_peer_pid(c->fd);
	c->start = dch_start_us(c->pid);
	if (!c->start || c->start > (long long)ts.tv_sec * 1000000 +
	    ts.tv_nsec / 1000 + DCH_START_SLOP)
	{
		c->start = 0;
		return;
	}
	if (dch_caller_of(c->pid, c->session, sizeof c->session, &mpid, &mstart,
	                  &c->shared) == 0)
	{
		c->who.kind = W_MASTER;
		c->who.pid = mpid;
		c->who.start = mstart;
	}
}

static void
on_accept(void)
{
	int fd, i, k;

	for (k = 0; k < CONNS; k++)
	{
		struct conn extra, *c = NULL;

		if ((fd = accept(h.lfd, NULL, NULL)) < 0)
		{
			/* no fd left: not again at once, or this spins */
			if (errno == EMFILE || errno == ENFILE || errno == ENOBUFS ||
			    errno == ENOMEM)
				h.accept_at = now_ms() + 100;
			if (errno == ECONNABORTED || errno == EINTR)
				continue;
			return;
		}
		if (cloexec(fd) < 0 || nonblock(fd) < 0 || !peer_is_user(fd))
		{
			close(fd);
			continue;
		}
		for (i = 0; i < CONNS && !c; i++)
			if (h.c[i].st == C_FREE)
				c = &h.c[i];
		if (!c)
		{
			c = &extra;
			memset(c, 0, sizeof *c);
		}
		c->fd = fd;
		c->st = C_READ;
		c->due = now_ms() + h.ten;
		conn_who(c);
		if (c == &extra)
		{
			fail_blind(c, "busy", "64 callers are connected");
			if (c->st != C_FREE)
				conn_free(c);
		}
	}
}

static void
on_conn(struct conn *c, short ev)
{
	static char buf[65536];
	ssize_t k;
	size_t n;
	char *nl;

	if (ev & POLLOUT)
	{
		conn_flush(c);
		if (c->st == C_FREE)
			return;
	}
	if (!(ev & (POLLIN | POLLHUP | POLLERR | POLLNVAL)))
		return;
	k = read(c->fd, buf, sizeof buf);
	if (k < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
		return;
	if (k <= 0)
	{
		conn_left(c);
		return;
	}
	if (c->st != C_READ)
		return;		/* more than its one line: nobody asked */
	nl = memchr(buf, '\n', (size_t)k);
	n = nl ? (size_t)(nl - buf) : (size_t)k;
	c->in.lim = BLOCK_REQ_MAX + sizeof buf;
	sb_add(&c->in, buf, n);
	if (c->in.bad)
		conn_left(c);
	else if (nl || c->in.n > BLOCK_REQ_MAX)
	{
		struct sb in = c->in;

		memset(&c->in, 0, sizeof c->in);
		caller_line(c, in.p, in.n);
		free(in.p);
	}
}

static void
bad_line(const char *why)
{
	h.bad++;
	fprintf(stderr, "dch: block %s: a line of the provider is skipped: %s\n",
	        h.id, why);
}

/* The whole lines in h.in: 0, or -1 when that is the end. */
static int
provider_lines(const char *want)
{
	size_t at = 0;
	char *nl;

	while (h.in.n > h.scan &&
	       (nl = memchr(h.in.p + h.scan, '\n', h.in.n - h.scan)))
	{
		char *s = h.in.p + at;
		size_t n = (size_t)(nl - s);
		const char *why;

		*nl = '\0';
		at = h.scan = (size_t)(nl - h.in.p) + 1;
		if (!h.ready)
		{
			if ((why = hello_line(s, n)) || (why = offer(want)))
			{
				struct sb b = { 0 };

				sb_error(&b, h.code, why, "");
				tell(&b);
				free(b.p);
				return -1;
			}
			else
			{
				struct sb b = { 0 };

				h.ready = 1;
				sb_s(&b, "{\"ready\":{\"v\":1,\"id\":\"");
				sb_s(&b, h.id);
				sb_s(&b, "\",\"instance\":\"");
				sb_s(&b, h.instance);
				/* what a provider can use that 1.321.0 had not */
				sb_s(&b, "\",\"can\":[\"events\",\"by\",\"waiting\"]}}");
				tell(&b);
				free(b.p);
			}
			continue;
		}
		if (h.skip || n > LINE_MAX_IN)
			why = "over 4 MiB";
		else
			why = provider_line(s, n);
		h.skip = 0;
		if (!why)
			h.bad = 0;
		else
			bad_line(why);
		if (h.bad >= BAD_LINES)
			return -1;
	}
	if (at)
	{
		memmove(h.in.p, h.in.p + at, h.in.n - at);
		h.in.n -= at;
	}
	h.scan = h.in.n;
	if (h.in.n > LINE_MAX_IN)
	{
		if (!h.ready)
		{
			struct sb b = { 0 };

			sb_error(&b, "too_big", "the first line is over 4 MiB", "");
			tell(&b);
			free(b.p);
			return -1;
		}
		h.skip = 1;
		h.in.n = h.scan = 0;
	}
	return 0;
}

/* What the provider takes now; -1 when it takes nothing any more. */
static int
to_flush(void)
{
	while (h.off < h.to.n)
	{
		ssize_t k = write(1, h.to.p + h.off, h.to.n - h.off);

		if (k < 0 && errno == EINTR)
			continue;
		if (k < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
			return 0;
		if (k <= 0)
			return -1;
		h.off += (size_t)k;
		h.sent += (size_t)k;
	}
	h.off = h.to.n = 0;
	return h.to.bad ? -1 : 0;
}

/* The block is gone: everybody who waits hears it, for 2 s at most. */
static void
the_end(void)
{
	long long end = now_ms() + 2000;
	int i, n;

	unoffer();
	on_accept();
	close(h.lfd);
	h.lfd = -1;
	for (i = 0; i < CONNS; i++)
	{
		struct conn *c = &h.c[i];
		struct call *k;

		if (c->st == C_READ)
			fail_blind(c, "gone", "the block ended; nothing was sent");
		else if (c->st == C_WAIT)
			fail(c, "gone", "the block ended");
		else if (c->st == C_CLOSE)
		{
			struct sb b = { 0 };

			sb_s(&b, "{\"result\":{\"closed\":true}");
			sb_rev(&b, h.rev);
			answer_sb(c, &b);
		}
		else if (c->st == C_CALL)
		{
			k = call_no(c->no);
			if (k && h.sent <= k->at)
				fail(c, "not_delivered", "the block ended before its "
				     "provider got this");
			else
				fail_unknown(c, "the block ended: it may have happened");
		}
	}
	for (;;)
	{
		struct pollfd p[CONNS];
		struct conn *of[CONNS];
		long long left = end - now_ms();

		for (i = n = 0; i < CONNS; i++)
			if (h.c[i].st == C_OUT)
			{
				p[n].fd = h.c[i].fd;
				p[n].events = POLLOUT | POLLIN;
				p[n].revents = 0;
				of[n++] = &h.c[i];
			}
		if (!n || left <= 0)
			return;
		if (poll(p, (nfds_t)n, (int)left) < 0 && errno != EINTR)
			return;
		for (i = 0; i < n; i++)
			if (p[i].revents)
				on_conn(of[i], p[i].revents);
	}
}

static int
provide_loop(const char *want)
{
	static char buf[262144];

	for (;;)
	{
		struct pollfd p[CONNS + 4];
		struct conn *of[CONNS + 4];
		long long now = now_ms(), next = on_time(now), left;
		int i, n = 0;
		ssize_t k;

		if (stop || (h.end_due && now >= h.end_due))
			return 0;
		if (!h.ready && now >= h.hello_due)
		{
			struct sb b = { 0 };

			sb_error(&b, "timeout", "no hello in 10 s", "");
			tell(&b);
			free(b.p);
			return 1;
		}
		if (to_flush() < 0)
			return h.ready ? 0 : 1;
		memset(p, 0, sizeof p);
		p[n].fd = 0;
		p[n++].events = POLLIN;
		p[n].fd = h.sig[0];
		p[n++].events = POLLIN;
		p[n].fd = h.off < h.to.n ? 1 : -1;
		p[n++].events = POLLOUT;
		p[n].fd = h.accept_at ? -1 : h.lfd;
		p[n++].events = POLLIN;
		for (i = 0; i < CONNS; i++)
			if (h.c[i].st != C_FREE)
			{
				p[n].fd = h.c[i].fd;
				p[n].events = h.c[i].st == C_OUT ? POLLIN | POLLOUT
				              : POLLIN;
				of[n++] = &h.c[i];
			}
		left = next ? next - now : -1;
		if (next && left < 0)
			left = 0;
		if (left > INT_MAX)
			left = INT_MAX;
		if (poll(p, (nfds_t)n, (int)left) < 0)
		{
			if (errno == EINTR)
				continue;
			return 1;
		}
		/* who left first, so that no event is given to nobody */
		for (i = 4; i < n; i++)
			if (p[i].revents)
				on_conn(of[i], p[i].revents);
		if (p[0].revents)
		{
			k = read(0, buf, sizeof buf);
			if (k == 0 || (k < 0 && errno != EINTR && errno != EAGAIN))
			{
				if (h.ready)
					return 0;
				fputs("{\"error\":{\"code\":\"bad_request\",\"message\":"
				      "\"the provider ended before its first line\"}}\n",
				      stdout);
				return 1;
			}
			if (k > 0)
				sb_add(&h.in, buf, (size_t)k);
			if (h.in.bad || provider_lines(want) < 0)
				return 1;
		}
		if (p[3].revents && h.lfd >= 0)
			on_accept();
	}
}

int
block_provide_main(int argc, char **argv)
{
	static const int sigs[] = { SIGTERM, SIGINT, SIGHUP };
	const char *want = argc > 1 ? argv[1] : getenv("DCH_BLOCK_ID"), *e;
	struct sigaction sa;
	int i, rc, fl;
	char *end;

	if (argc > 2)
	{
		puts("{\"error\":{\"code\":\"bad_request\",\"message\":"
		     "\"usage: dch --block provide [<id>]\"}}");
		return 2;
	}
	if (argc < 2 && want && !*want)
		want = NULL;
	umask(077);
	h.lfd = h.sig[0] = h.sig[1] = -1;
	for (i = 0; i < CONNS; i++)
		h.c[i].fd = -1;
	h.rev = h.shown = -1;
	h.in.lim = LINE_MAX_IN + 2 * 262144;
	h.ten = 10000;
	/* only tests set it: the contract's 10 s, in ms */
	if ((e = getenv("DCH_BLOCK_TEN_MS")) && *e)
	{
		long v = strtol(e, &end, 10);

		if (!*end && v >= 50 && v <= 10000)
			h.ten = v;
	}
	h.hello_due = now_ms() + h.ten;
	if (pipe_ce(h.sig) < 0 || nonblock(h.sig[0]) < 0 ||
	    nonblock(h.sig[1]) < 0)
		return 1;
	memset(&sa, 0, sizeof sa);
	sigemptyset(&sa.sa_mask);
	sa.sa_handler = on_sig;
	for (i = 0; i < 3; i++)
		sigaction(sigs[i], &sa, NULL);
	sa.sa_handler = SIG_IGN;
	sigaction(SIGPIPE, &sa, NULL);
	sa.sa_handler = SIG_DFL;	/* ignored, it would hide how the nudge ended */
	sigaction(SIGCHLD, &sa, NULL);
	fl = fcntl(1, F_GETFL, 0);
	if (fl >= 0)
		(void)fcntl(1, F_SETFL, fl | O_NONBLOCK);
	rc = provide_loop(want);
	if (h.ready)
		the_end();
	(void)to_flush();
	if (fl >= 0)
		(void)fcntl(1, F_SETFL, fl);	/* it may be somebody's terminal */
	return rc;
}
