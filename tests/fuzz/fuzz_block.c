/* libFuzzer target: the two line readers of `dch --block provide` with the
** state behind them (#998), blockd.c, and no socket: a caller is a struct conn
** without an fd, whose answer stays in its buffer.
**
** Input: byte 0, bit 0 set: the first line is the provider's hello as it
** stands; else a hello of ours, bits 1 and 2 its visible and remote. Then lines
** up to '\n', the first byte of each picks:
**   '0'..'7'  a caller's line, in session 1 to 3 by it, or in none
**   '8'       the time of everything that waits has come
**   '9'       one caller that waits goes away
**   else      a line of the provider, this byte its first
** After each: an answer is one line of JSON with nothing in it that moves a
** terminal; so is what the provider gets; the limits hold; who may not see
** the block gets not_found; a reader has one waiter, a session eight.
*/
#include "../../blockd.c"
#include <stdint.h>

int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n);

#define MUST(x) do { if (!(x)) { \
	fprintf(stderr, "invariant at line %d\n", __LINE__); abort(); } } while (0)

static void
reset(void)
{
	int i;

	for (i = 0; i < CONNS; i++)
		conn_free(&h.c[i]);
	for (i = 0; i < CALLS + KEPT; i++)
		free(h.call[i].out);
	for (i = 0; i < h.nev; i++)
	{
		free(h.ev[i].by);
		free(h.ev[i].js);
	}
	free(h.about);
	free(h.state);
	free(h.methods);
	free(h.closed);
	free(h.holder);
	free(h.to.p);
	memset(&h, 0, sizeof h);
	for (i = 0; i < CONNS; i++)
		h.c[i].fd = -1;
	h.rev = h.shown = h.lfd = -1;
	h.ten = 10000;
	strcpy(h.id, "fuzz-1");
}

/* s[0..n) is lines of JSON objects */
static void
lines(char *s, size_t n, int clean)
{
	struct json_parser p;
	size_t i, l, k;

	MUST(!n || s[n - 1] == '\n');
	for (i = 0; i < n; i += l + 1)
	{
		l = (size_t)((char *)memchr(s + i, '\n', n - i) - (s + i));
		for (k = i; clean && k < i + l; k++)
			MUST((unsigned char)s[k] >= 0x20 && s[k] != 0x7f &&
			     !((unsigned char)s[k] == 0xc2 &&
			       (unsigned char)s[k + 1] < 0xa0));
		s[i + l] = '\0';
		MUST(dch_json_parse(&p, s + i) == 0 && p.tok[0].kind == JSON_OBJECT);
		dch_json_free(&p);
	}
}

static void
check(void)
{
	size_t bytes = 0;
	int i, k, n;

	for (i = 0; i < CONNS; i++)
	{
		struct conn *c = &h.c[i];

		MUST(c->st != C_READ);
		if (c->st == C_OUT)
		{
			MUST(c->out.n <= BLOCK_REPLY_MAX);
			if (!visible(&c->who) && !c->no && !c->seq)
				MUST(strstr(c->out.p, "\"not_found\""));
			lines(c->out.p, c->out.n, 1);
			if (c->deliver)
				delivered(c->reader, c->deliver);
			conn_free(c);
		}
		if (c->st == C_FREE)
			continue;
		MUST(visible(&c->who));
		for (k = n = 0; k < CONNS && c->st == C_WAIT; k++)
			if (h.c[k].st == C_WAIT)
			{
				n += who_is(&h.c[k].who, &c->who);
				MUST(k == i || strcmp(h.c[k].reader, c->reader));
			}
		MUST(n <= WAITERS);
		/* who waits is known to the provider, and is not forgotten */
		for (k = n = 0; k < h.nrd && c->st == C_WAIT; k++)
			n += h.rd[k].on && !strcmp(h.rd[k].name, c->reader);
		MUST(n == (c->st == C_WAIT));
	}
	/* twice, 2 s apart: nobody stays one who waits */
	for (i = 0; i < h.nrd; i++)
		h.rd[i].off_at = 0;
	(void)waiting_due(1);
	(void)waiting_due(1 + h.ten);
	for (i = 0; i < h.nrd; i++)
		MUST(h.rd[i].on == waiting(h.rd[i].name));
	lines(h.to.p, h.to.n, 0);
	h.to.n = h.off = 0;
	for (i = 0; i < h.nev; i++)
	{
		MUST(h.ev[i].n > (i ? h.ev[i - 1].n : h.trimmed));
		bytes += h.ev[i].len;
	}
	MUST(bytes == h.evbytes && h.nev <= EVENTS && h.nrd <= READERS);
	MUST(h.nev < 2 || bytes <= EVENT_BYTES);
	for (i = n = 0; i < CALLS + KEPT; i++)
		n += under_way(&h.call[i]);
	MUST(n <= CALLS);
}

int
LLVMFuzzerTestOneInput(const uint8_t *d, size_t n)
{
	static const char *const ours[] = { "all", "session" };
	char buf[700];
	const uint8_t *nl;
	int i, first = 1, own;
	size_t l;

	if (!n)
		return 0;
	reset();
	own = d[0] & 1;
	if (!own)
	{
		snprintf(buf, sizeof buf, "{\"v\":1,\"hello\":{\"type\":\"t\","
		         "\"instance\":\"i\",\"rev\":1,\"visible\":\"%s\","
		         "\"remote\":%s,\"sessions\":[{\"pid\":1,\"start_us\":5000000}"
		         ",{\"pid\":2,\"start_us\":9000000}],\"methods\":["
		         "{\"name\":\"r\",\"effect\":\"read\"},{\"name\":\"w\","
		         "\"effect\":\"write\"},{\"name\":\"o\"}],\"events\":[{\"n\":1,"
		         "\"kind\":\"k\"}],\"acks\":{\"s1\":1}}}",
		         ours[d[0] >> 1 & 1], d[0] & 4 ? "true" : "false");
		MUST(!hello_line(buf, strlen(buf)));
	}
	for (d++, n--; n; d += l, n -= l)
	{
		char *s;
		struct conn *c = NULL;

		nl = memchr(d, '\n', n);
		l = nl ? (size_t)(nl - d) : n;
		/* exactly its bytes and a NUL: ASan sees a read past it */
		if (!(s = malloc(l + 1)))
			break;
		memcpy(s, d, l);
		s[l] = '\0';
		if (own && first)
		{
			if (hello_line(s, l))
			{
				free(s);
				break;
			}
		}
		else if (l && s[0] >= '0' && s[0] <= '7')
		{
			for (i = 0; i < CONNS && !c; i++)
				if (h.c[i].st == C_FREE)
					c = &h.c[i];
			if (c)
			{
				c->st = C_READ;
				c->pid = 7;
				if ((s[0] & 3) != 0)
				{
					c->who.kind = W_MASTER;
					c->who.pid = s[0] & 3;
					c->who.start = c->who.pid * 4000000 + 1000000;
					snprintf(c->session, sizeof c->session, "s%ld",
					         c->who.pid);
				}
				caller_line(c, s + 1, l - 1);
			}
		}
		else if (l && s[0] == '8')
		{
			h.told = 1;	/* never a real wake from here */
			(void)on_time(now_ms() + 90000000);
			h.accept_at = 0;
		}
		else if (l && s[0] == '9')
		{
			for (i = 0; i < CONNS; i++)
				if (h.c[i].st != C_FREE)
				{
					conn_left(&h.c[i]);
					break;
				}
		}
		else
			(void)provider_line(s, l);
		first = 0;
		free(s);
		check();
		if (nl)
			l++;
	}
	reset();
	return 0;
}
