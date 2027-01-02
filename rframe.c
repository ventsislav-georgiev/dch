/*
** Remote frames, the parts dch serve (serve.c) and the dch client for remote
** hosts (remote.c) share: the frame parser, growable buffers and JSON
** helpers, escaping a peer's text for a terminal, subprocesses with
** timeouts, and the tailscale CLI. See rframe.h. The Windows client (win/,
** #077) builds it too: there win/plat.c has the subprocesses and the
** tailscale lookup.
*/
#ifdef _WIN32
#include "win/win.h"
#else
#include "dtach.h"
#endif
#include "rframe.h"
#include "block.h"

#include <ctype.h>
#include <stdarg.h>
#ifndef _WIN32
#include <poll.h>
#endif
#include <stdint.h>
#include <time.h>
#ifndef _WIN32
#include <unistd.h>
#endif

#define TS_MS 3000		/* each tailscale CLI call */

/* ---- logging and time ------------------------------------------------ */

volatile sig_atomic_t g_stop;

long long
now_ms(void)
{
#ifdef _WIN32
	return (long long)GetTickCount64();
#else
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
#endif
}

/* The UTF-8 sequence at s: its length with the code point in *cp, or 0 when
** it is not one (a stray, overlong or surrogate byte run). */
int
utf8_at(const unsigned char *s, unsigned *cp)
{
	static const unsigned min[] = { 0, 0, 0x80, 0x800, 0x10000 };
	int n = *s < 0x80 ? 1 : *s >= 0xc2 && *s < 0xe0 ? 2
	      : *s >= 0xe0 && *s < 0xf0 ? 3 : *s >= 0xf0 && *s < 0xf5 ? 4 : 0;
	int i;

	*cp = *s;
	if (n < 2)
		return n;
	*cp = *s & (0x7f >> n);
	for (i = 1; i < n; i++)
	{
		if ((s[i] & 0xc0) != 0x80)
			return 0;
		*cp = *cp << 6 | (s[i] & 0x3f);
	}
	return *cp < min[n] || *cp > 0x10ffff ||
	       (*cp >= 0xd800 && *cp < 0xe000) ? 0 : n;
}

/* A code point a terminal acts on: C0, DEL, C1, and the bidi embeddings,
** overrides and isolates (U+202A-U+202E, U+2066-U+2069); also the bidi
** marks (U+200E, U+200F, U+061C) and the line and paragraph separators
** (U+2028, U+2029), which reorder text or cut it into lines (#167). */
int
cp_ctl(unsigned cp)
{
	return cp < 0x20 || (cp >= 0x7f && cp < 0xa0) ||
	       (cp >= 0x202a && cp <= 0x202e) || (cp >= 0x2066 && cp <= 0x2069) ||
	       cp == 0x200e || cp == 0x200f || cp == 0x061c || cp == 0x2028 ||
	       cp == 0x2029;
}

/* s into out[cap] with every control escaped, \xNN for a byte (also one
** that is not UTF-8) and \u{NNNN} for a code point, so that nothing a peer
** sends (a session name, a device id) can drive the operator's terminal. */
void
logsafe(char *out, size_t cap, const char *s)
{
	const unsigned char *p = (const unsigned char *)s;
	size_t o = 0;
	unsigned cp;
	int n;

	while (*p && o + 10 < cap)
	{
		n = utf8_at(p, &cp);
		if (n && !cp_ctl(cp))
		{
			memcpy(out + o, p, n);
			o += n;
		}
		else if (n > 1)
			o += snprintf(out + o, cap - o, "\\u{%04x}", cp);
		else
		{
			o += snprintf(out + o, cap - o, "\\x%02x", *p);
			n = 1;
		}
		p += n;
	}
	out[o] = '\0';
}

/* src into dst[cap], cut to fit. */
void
copy_str(char *dst, size_t cap, const char *src)
{
	size_t n = strlen(src);

	if (n >= cap)
		n = cap - 1;
	memcpy(dst, src, n);
	dst[n] = '\0';
}

/* ---- the frame parser (pure; tests/fuzz/fuzz_serve.c) ---------------- */

/* The frames buffered whole: from a client, the core subset's requests and
** 1.1's ctl (0x30, #118's 0x34 cancel, RF_STDIN), #339's RF_VIEW; from a
** server, the replies a dch client reads (hello, list, exit, error, ok, a
** ctl's exit 0x33).
** Everything else streams (a ctl's output, 0x31 and 0x32, too). */
static int
rf_control(const struct rf_state *st, unsigned int t)
{
	if (st->from_server)
		return t == 0x11 || t == 0x12 || t == 0x13 || t == 0x14 ||
		       t == 0x18 || t == 0x33;
	return (t >= 0x01 && t <= 0x09) || t == 0x2e || t == 0x30 ||
	       t == 0x34 || t == RF_VIEW || t == RF_STDIN;
}

/* The next piece of a peer's byte stream b[0..n): a client's, or with
** st->from_server a server's (the dch client's side). *used is how much of b
** it took. RF_NEED: more bytes first (nothing taken). RF_CLOSE: a length
** over a guard, so the connection closes: from a client RF_GUARD, and
** RF_CTRL_MAX for a frame held whole; from a server the spec's send limit,
** and RF_LIST_MAX for a frame held whole. RF_FRAME: a whole control frame.
** RF_CHUNK: part of a streamed frame (0x10, 0x0a, any type we do not
** serve), possibly empty when only its header was taken. A 0x10 chunk is
** at most `room` bytes, the space its sink has; 0 room is RF_NEED. Pure:
** no I/O, and *st is the only state carried between calls. */
int
rf_parse(struct rf_state *st, const unsigned char *b, size_t n, size_t room,
         struct rf_frame *f, size_t *used)
{
	uint32_t len;

	*used = 0;
	if (st->left)
	{
		size_t k = st->left;

		if (k > n)
			k = n;
		if (st->type == 0x10 && k > room)
			k = room;
		if (!k)
			return RF_NEED;
		f->type = st->type;
		f->data = b;
		f->len = k;
		st->left -= (uint32_t)k;
		f->end = st->left == 0;
		*used = k;
		return RF_CHUNK;
	}
	if (n < RF_HDR)
		return RF_NEED;
	len = (uint32_t)b[1] << 24 | (uint32_t)b[2] << 16 |
	      (uint32_t)b[3] << 8 | (uint32_t)b[4];
	if (len > (st->from_server ? RF_SEND_MAX : RF_GUARD))
		return RF_CLOSE;
	f->type = b[0];
	f->data = b;
	f->len = 0;
	if (rf_control(st, b[0]))
	{
		if (len > (st->from_server ? RF_LIST_MAX : RF_CTRL_MAX))
			return RF_CLOSE;
		if (n - RF_HDR < len)
			return RF_NEED;
		f->data = b + RF_HDR;
		f->len = len;
		f->end = 1;
		*used = RF_HDR + (size_t)len;
		return RF_FRAME;
	}
	st->type = b[0];
	st->left = len;
	f->end = len == 0;
	*used = RF_HDR;
	return RF_CHUNK;
}

/* ---- growable buffers and JSON out ----------------------------------- */

int
sb_room(struct sb *b, size_t k)
{
	size_t want, c;
	char *q;

	if (b->bad)
		return -1;
	if (k > (b->lim ? b->lim : SB_LIMIT) - b->n)
	{
		b->bad = 1;
		return -1;
	}
	want = b->n + k + 1;
	if (want <= b->cap)
		return 0;
	for (c = b->cap ? b->cap : 256; c < want; c *= 2)
		;
	if (!(q = realloc(b->p, c)))
	{
		b->bad = 1;
		return -1;
	}
	b->p = q;
	b->cap = c;
	return 0;
}

void
sb_add(struct sb *b, const void *d, size_t k)
{
	if (sb_room(b, k) < 0)
		return;
	if (k)
		memcpy(b->p + b->n, d, k);
	b->n += k;
	b->p[b->n] = '\0';
}

void
sb_s(struct sb *b, const char *s)
{
	sb_add(b, s, strlen(s));
}

/* s as a JSON string (bytes that are not UTF-8 read as U+FFFD). */
void
sb_q(struct sb *b, const char *s)
{
	size_t k = strlen(s), r;

	if (k > SB_LIMIT / 6 || sb_room(b, k * 6 + 3) < 0)
	{
		b->bad = 1;
		return;
	}
	r = dch_json_quote(b->p + b->n, b->cap - b->n, s);
	if (r == SIZE_MAX)
		b->bad = 1;
	else
		b->n += r;
}

void
sb_ll(struct sb *b, long long v)
{
	char d[24];
	int k = snprintf(d, sizeof d, "%lld", v);

	if (k > 0 && (size_t)k < sizeof d)
		sb_add(b, d, (size_t)k);
}

/* ---- JSON in --------------------------------------------------------- */

/* A JSON integer token into *v: -1 when it is not one (a fraction, an
** exponent, a bool, a string). */
int
tok_int(const struct json_parser *jp, int t, long long *v)
{
	const char *s;
	char *end;

	if (t < 0 || jp->tok[t].kind != JSON_PRIMITIVE)
		return -1;
	s = jp->text + jp->tok[t].start;
	if (*s != '-' && !isdigit((unsigned char)*s))
		return -1;
	errno = 0;
	*v = strtoll(s, &end, 10);
	return errno || end != jp->text + jp->tok[t].end ? -1 : 0;
}

/* Field `key` of object token `obj`: 1 and the value in out / *v, 0 when it
** is absent, -1 when it is the wrong type, too long or duplicated. */
int
jstr(const struct json_parser *jp, int obj, const char *key, char *out,
     size_t cap)
{
	int t = dch_json_field(jp, obj, key);

	if (t == -1)
		return 0;
	return t >= 0 && jp->tok[t].kind == JSON_STRING &&
	       dch_json_decode(jp, t, out, cap) == 0 ? 1 : -1;
}

int
jint(const struct json_parser *jp, int obj, const char *key, long long *v)
{
	int t = dch_json_field(jp, obj, key);

	if (t == -1)
		return 0;
	return tok_int(jp, t, v) == 0 ? 1 : -1;
}

/* Field `key` of `obj` when it is a container of `kind`, else -1. */
int
jcont(const struct json_parser *jp, int obj, const char *key,
      enum json_kind kind)
{
	int t = obj >= 0 ? dch_json_field(jp, obj, key) : -1;

	return t >= 0 && jp->tok[t].kind == kind ? t : -1;
}

/* Whether field `key` of `obj` is there and null. */
int
jnull(const struct json_parser *jp, int obj, const char *key)
{
	int t = dch_json_field(jp, obj, key);

	return t >= 0 && jp->tok[t].kind == JSON_PRIMITIVE &&
	       jp->text[jp->tok[t].start] == 'n';
}

/* Field `key` of `obj` as a JSON boolean: 1, 0, or -1 when it is absent, of
** another type or duplicated. */
int
jbool(const struct json_parser *jp, int obj, const char *key)
{
	int t = dch_json_field(jp, obj, key);

	if (t < 0 || jp->tok[t].kind != JSON_PRIMITIVE)
		return -1;
	return jp->text[jp->tok[t].start] == 't' ? 1 :
	       jp->text[jp->tok[t].start] == 'f' ? 0 : -1;
}

/* s cut to its first `max` code points. */
void
cut_scalars(char *s, size_t max)
{
	size_t k = 0;

	for (; *s; s++)
		if (((unsigned char)*s & 0xc0) != 0x80 && k++ == max)
		{
			*s = '\0';
			return;
		}
}

/* Row obj's "block" (#927) onto b after key, as --ls-json has it: null, or
** its type, title and beside, "" for one not given. Nothing when it is absent
** or of another shape. */
void
sb_block(struct sb *b, const char *key, const struct json_parser *jp, int obj)
{
	/* struct dch_block's sizes */
	char type[33], title[4 * 120 + 1] = "", beside[256] = "";
	int t = jcont(jp, obj, "block", JSON_OBJECT);

	if (jnull(jp, obj, "block"))
	{
		sb_s(b, key);
		sb_s(b, "null");
		return;
	}
	if (t < 0 || jstr(jp, t, "type", type, sizeof type) != 1 || !type[0] ||
	    type[strspn(type, "abcdefghijklmnopqrstuvwxyz0123456789-")] ||
	    jstr(jp, t, "title", title, sizeof title) < 0 ||
	    jstr(jp, t, "beside", beside, sizeof beside) < 0)
		return;
	sb_s(b, key);
	sb_s(b, "{\"type\":");
	sb_q(b, type);
	sb_s(b, ",\"title\":");
	sb_q(b, title);
	sb_s(b, ",\"beside\":");
	sb_q(b, beside);
	sb_s(b, "}");
}

/* Row obj's "state_reason" (#961) onto b after key, cut to its first 200
** code points. Nothing when it is absent, null, "" or of another type. */
void
sb_reason(struct sb *b, const char *key, const struct json_parser *jp, int obj)
{
	int t = dch_json_field(jp, obj, "state_reason");
	size_t cap;
	char *s;

	if (t < 0 || jp->tok[t].kind != JSON_STRING)
		return;
	/* decoded it is no longer than as written: jstr would refuse a text
	** past a fixed buffer, not cut it */
	cap = (size_t)(jp->tok[t].end - jp->tok[t].start) + 1;
	if ((s = malloc(cap)) && dch_json_decode(jp, t, s, cap) == 0 && *s)
	{
		cut_scalars(s, 200);
		sb_s(b, key);
		sb_q(b, s);
	}
	free(s);
}

/* Row obj's "usage" (#965) onto b after key, as --ls-json has it. Nothing
** when it is absent or any of it is of another shape. */
void
sb_usage(struct sb *b, const char *key, const struct json_parser *jp, int obj)
{
	static const char *const num[] = { "input", "output", "cache_read",
	                                   "cache_write", "cache_write_5m",
	                                   "cache_write_1h" };
	int u = jcont(jp, obj, "usage", JSON_OBJECT), m, i, r, n = 0;
	long long win, at, v;
	struct sb o = {0};
	char s[65];

	if (u < 0 || jint(jp, u, "window_s", &win) != 1 || win < 1 ||
	    jint(jp, u, "at", &at) != 1 || at < 0 ||
	    jstr(jp, u, "source", s, sizeof s) != 1 ||
	    (strcmp(s, "claude") && strcmp(s, "codex")) ||
	    (m = jcont(jp, u, "models", JSON_ARRAY)) < 0)
		return;
	sb_s(&o, key);
	sb_s(&o, "{\"window_s\":");
	sb_ll(&o, win);
	sb_s(&o, ",\"at\":");
	sb_ll(&o, at);
	sb_s(&o, ",\"source\":");
	sb_q(&o, s);
	sb_s(&o, ",\"models\":[");
	for (u = m + 1; u < jp->tok[m].next; u = jp->tok[u].next)
	{
		if (jp->tok[u].kind != JSON_OBJECT || n++ == 16 ||
		    jstr(jp, u, "model", s, sizeof s) != 1 || !s[0])
			goto out;
		sb_s(&o, n > 1 ? ",{\"model\":" : "{\"model\":");
		sb_q(&o, s);
		for (i = 0; i < 6; i++)
		{
			if ((r = jint(jp, u, num[i], &v)) < 0 || (r && v < 0) ||
			    (!r && i < 3))
				goto out;
			if (!r)
				continue;
			sb_s(&o, ",\"");
			sb_s(&o, num[i]);
			sb_s(&o, "\":");
			sb_ll(&o, v);
		}
		sb_s(&o, "}");
	}
	sb_s(&o, "]}");
	if (!o.bad)
		sb_add(b, o.p, o.n);
out:
	free(o.p);
}

/* Field `key` of `obj` as a StableNodeID (status Self.ID, whois
** Node.StableID) into out[NODE_ID_MAX]: a non-empty string of ASCII
** letters, digits, '-', '_' or '.'. 1, 0 when absent ("" in out), -1
** otherwise (a number, junk, too long). */
int
jnode(const struct json_parser *jp, int obj, const char *key, char *out)
{
	int r = jstr(jp, obj, key, out, NODE_ID_MAX);

	if (r == 1 && (!*out || out[strspn(out, "abcdefghijklmnopqrstuvwxyz"
	                                   "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
	                                   "0123456789-_.")]))
		r = -1;
	if (r != 1)
		*out = '\0';
	return r;
}

/* Whether object `obj` carries tags: 0 for no Tags key, null or [], else
** 1, and so for anything odd (a duplicate key, a string): fail closed. */
int
has_tags(const struct json_parser *jp, int obj)
{
	int t = dch_json_field(jp, obj, "Tags");

	if (t == -1)
		return 0;
	if (t >= 0 && jp->tok[t].kind == JSON_ARRAY)
		return jp->tok[t].next > t + 1;
	return !(t >= 0 && jp->tok[t].kind == JSON_PRIMITIVE &&
	         jp->tok[t].end - jp->tok[t].start == 4 &&
	         !memcmp(jp->text + jp->tok[t].start, "null", 4));
}

/* `tailscale status --json`: Self.UserID into *uid, Self.ID (the host's
** StableNodeID) into node[NODE_ID_MAX] ("" when absent), *tagged when Self
** has tags (or an odd Tags) or its user is the tagged-devices identity. 0,
** or -1 (also for a duplicate Self or a Self.ID that is not a node id). */
int
status_self(const char *js, long long *uid, char *node, int *tagged)
{
	struct json_parser jp;
	int self, user, rc = -1;
	char key[24], login[256];

	*tagged = 0;
	*node = '\0';
	if (dch_json_parse(&jp, js) == 0 && jp.tok[0].kind == JSON_OBJECT &&
	    (self = jcont(&jp, 0, "Self", JSON_OBJECT)) >= 0 &&
	    jint(&jp, self, "UserID", uid) == 1 &&
	    jnode(&jp, self, "ID", node) >= 0)
	{
		*tagged = has_tags(&jp, self);
		snprintf(key, sizeof key, "%lld", *uid);
		user = jcont(&jp, jcont(&jp, 0, "User", JSON_OBJECT), key,
		             JSON_OBJECT);
		if (user >= 0 &&
		    jstr(&jp, user, "LoginName", login, sizeof login) == 1 &&
		    !strcmp(login, "tagged-devices"))
			*tagged = 1;
		rc = 0;
	}
	dch_json_free(&jp);
	return rc;
}

/* `tailscale whois --json`: UserProfile.ID into *uid, LoginName into login,
** Node.StableID into node[NODE_ID_MAX] ("" when absent), *tagged when the
** node has tags (or an odd Tags) or is the tagged-devices identity. 0, or
** -1 when the document is unusable: no single UserProfile with an integer
** ID, no single Node, a StableID that is not a node id. Node.ID (an int64
** on both control planes) is not used. */
int
whois_user(const char *js, long long *uid, char *node, char *login,
           size_t lcap, int *tagged)
{
	struct json_parser jp;
	int up, nd, rc = -1;

	*tagged = 0;
	*node = '\0';
	login[0] = '\0';
	if (dch_json_parse(&jp, js) == 0 && jp.tok[0].kind == JSON_OBJECT &&
	    (up = jcont(&jp, 0, "UserProfile", JSON_OBJECT)) >= 0 &&
	    jint(&jp, up, "ID", uid) == 1 &&
	    (nd = jcont(&jp, 0, "Node", JSON_OBJECT)) >= 0 &&
	    jnode(&jp, nd, "StableID", node) >= 0)
	{
		if (jstr(&jp, up, "LoginName", login, lcap) != 1)
			login[0] = '\0';
		*tagged = has_tags(&jp, nd) || !strcmp(login, "tagged-devices");
		rc = 0;
	}
	dch_json_free(&jp);
	return rc;
}

/* ---- ctl: the verbs dch serve runs (pure; tests/fuzz) --------------- */

/* A session name dch can be handed as one argv word: UTF-8 with no '/' and
** no control logsafe would escape. The leading '-' is checked apart (it has
** its own spec message). */
int
name_ok(const char *s)
{
	const unsigned char *p = (const unsigned char *)s;
	size_t n = strlen(s);
	unsigned cp;
	int k;

	if (!n || n > NAME_CAP || s[0] == '-')
		return 0;
	for (; *p; p += k)
		if (!(k = utf8_at(p, &cp)) || cp_ctl(cp) || cp == '/')
			return 0;
	return 1;
}

int
text_ok(const char *s, int max)
{
	const unsigned char *p = (const unsigned char *)s;
	unsigned cp;
	int k;

	for (; *p; p += k)
		if (max-- <= 0 || !(k = utf8_at(p, &cp)) || cp_ctl(cp))
			return 0;
	return 1;
}

enum { CN_NONE, CN_ONE, CN_MANY };	/* the session names a verb takes */
enum { CT_NONE, CT_ID, CT_GROUP, CT_PATH,	/* one checked word after the name */
       CT_FILE, CT_DIR,			/* ...or with no session name */
       CT_TEXT, CT_ALIAS, CT_SAY };	/* free text after them */
#define CTL_JSON 8	/* --json, required */
#define CTL_ALL 16	/* --all instead of the names (--forget only) */
#define CTL_AGENTS 512	/* --include-agents, required (--restart, #960) */

/* The allowlist (remote frames 1.1, #114). Each verb's shape is dch's own
** parser's (dch.c main), narrowed: the names right after the verb (CN_ONE)
** or anywhere among the flags (CN_MANY); then only the flags in `opts`;
** then, for CT_TEXT, an optional `--` and free text (--send's words,
** --keys' keys, --spawn's command), for CT_SAY a required `--` and the
** text, or --say-stdin in place of both (#997), for CT_ALIAS exactly one
** word, for CT_ID an agent's or shell's id,
** for CT_GROUP a group name or --auto, for CT_PATH a file, for CT_FILE a
** file's name, for CT_DIR a folder or nothing. --recent takes
** an optional count, --size COLSxROWS, --as a session name, --shell and
** --agent an id. in: the most bytes its "stdin" may have, 0 for a verb that
** reads none; --spawn and --say read them only with --say-stdin (#962,
** #997), a row with
** CTL_STDIN always. Nothing else ever runs. */
static const struct ctl_verb
{
	const char *verb;
	unsigned char names, tail;
	int flags;
	const char *opts;	/* " --a --b ": the flags it takes */
	long in;
} ctl_verbs[] = {
	/* verb         names    tail      flags                 opts, in */
	{ "--read",     CN_ONE,  CT_NONE,  0, " --ansi --recent --cursor ", 0 },
	{ "--send",     CN_ONE,  CT_TEXT,  0, "", 0 },
	{ "--run",      CN_ONE,  CT_TEXT,  CTL_LONG, "", 0 },	/* ag_type, #112 */
	{ "--keys",     CN_ONE,  CT_TEXT,  0, "", 0 },
	{ "--follow",   CN_ONE,  CT_NONE,  CTL_FOREVER, "", 0 },
	{ "--status",   CN_ONE,  CT_NONE,  0, "", 0 },
	{ "-k",         CN_ONE,  CT_NONE,  0, "", 0 },
	{ "-m",         CN_ONE,  CT_ALIAS, 0, "", 0 },
	{ "-d",         CN_ONE,  CT_NONE,  0, "", 0 },
	{ "--spawn",    CN_ONE,  CT_TEXT,  CTL_CREATE,
	                " --size --group --say-stdin --json ", SAY_IN_MAX },
	{ "--history",  CN_NONE, CT_NONE,  CTL_JSON, "", 0 },
	{ "--ls-json",  CN_NONE, CT_NONE,  0, "", 0 },	/* bare, read-only (#778) */
	{ "--revive",   CN_ONE,  CT_NONE,  CTL_CREATE | CTL_LONG | CTL_JSON,
	                " --as --no-message --codex-drop-provider"
	                " --codex-config --model --effort ", 0 },
	{ "--pin",      CN_MANY, CT_NONE,  CTL_JSON, "", 0 },
	{ "--unpin",    CN_MANY, CT_NONE,  CTL_JSON, "", 0 },
	{ "--forget",   CN_MANY, CT_NONE,  CTL_JSON | CTL_ALL, "", 0 },
	{ "--stop",     CN_MANY, CT_NONE,  CTL_LONG | CTL_JSON, "", 0 },
	{ "--say",      CN_ONE,  CT_SAY,   CTL_LONG | CTL_JSON, " --say-stdin ",
	                SAY_IN_MAX },
	/* #960, "ctl-manage" in ops; CTL_CREATE alone gates a row */
	{ "--restart",  CN_ONE,  CT_NONE,  CTL_MANAGE | CTL_CREATE | CTL_LONG |
	                CTL_FINISH | CTL_JSON | CTL_AGENTS, "", 0 },
	{ "--group-set", CN_ONE, CT_GROUP, CTL_MANAGE | CTL_JSON, " --auto ", 0 },
	{ "--stop-shell", CN_ONE, CT_ID,   CTL_MANAGE | CTL_JSON, "", 0 },
	/* long: a cancelled one first puts Claude's view back */
	{ "--view-agent", CN_ONE, CT_ID,   CTL_MANAGE | CTL_LONG | CTL_JSON, "",
	                0 },
	/* #963, "ctl-files" in ops */
	{ "--read-file", CN_ONE, CT_PATH, CTL_FILES | CTL_JSON, "", 0 },
	/* #969, "ctl-tail" in ops: one of the two, with its id */
	{ "--tail",     CN_ONE,  CT_NONE,  CTL_TAIL | CTL_JSON,
	                " --shell --agent ", 0 },
	/* #981, "ctl-interrupt" in ops */
	{ "--interrupt", CN_ONE, CT_NONE,  CTL_INTERRUPT | CTL_JSON, "", 0 },
	/* #967, "ctl-put" in ops: no session, and no host, or this host would
	** dial it with its own identity */
	{ "--put-file", CN_NONE, CT_FILE, CTL_PUT | CTL_STDIN | CTL_LONG |
	                CTL_JSON, "", PUT_MAX },
	/* #987, "ctl-dirs" in ops: no session, and no host, as --put-file */
	{ "--list-dirs", CN_NONE, CT_DIR, CTL_DIRS | CTL_CREATE | CTL_JSON, "",
	                0 },
	/* #979, "ctl-tell" in ops: the text and one LF on stdin */
	{ "--tell",     CN_ONE,  CT_NONE,  CTL_TELL | CTL_STDIN | CTL_JSON,
	                " --id --kind - ", TELL_MAX + 1 },
	/* #975, "ctl-groups" in ops: a client sends them, ctl_groups has
	** their forms; dch serve refuses both (ctl_request) */
	{ "--group-rename", CN_NONE, CT_NONE, CTL_GROUPS | CTL_JSON, "", 0 },
	{ "--group-edit", CN_NONE, CT_NONE, CTL_GROUPS | CTL_JSON, "", 0 },
	/* #1000, "ctl-block" in ops: ctl_block has its forms */
	{ "--block",    CN_NONE, CT_NONE,  CTL_BLOCK, "", BLOCK_PARAMS_MAX },
};

static const struct ctl_verb *
ctl_find(const char *verb)
{
	size_t i;

	for (i = 0; i < sizeof ctl_verbs / sizeof *ctl_verbs; i++)
		if (!strcmp(verb, ctl_verbs[i].verb))
			return &ctl_verbs[i];
	return NULL;
}

int
ctl_known(const char *verb)
{
	return ctl_find(verb) != NULL;
}

int
ctl_codex_cfg_ok(const char *s)
{
	size_t k = strspn(s, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz"
	                     "0123456789_.-");
	const unsigned char *p = (const unsigned char *)s;
	unsigned cp;
	int n;

	/* a leading '-' would reach Codex as an option of its own */
	if (!k || s[k] != '=' || s[0] == '-' || strlen(s) > 1024)
		return 0;
	for (; *p; p += n)
		if (!(n = utf8_at(p, &cp)) || cp_ctl(cp))
			return 0;
	return 1;
}

int
ctl_model_ok(const char *s)
{
	size_t n = 0;

	/* Claude's own lists change: only the shape is checked */
	while (s[n] > ' ' && s[n] < 0x7f)
		n++;
	return n >= 1 && n <= 128 && !s[n] && s[0] != '-';
}

/* Never in a ctl's argv, but in free text: dch's other modes and help, the
** forced forget. */
static int
ctl_never(const char *a)
{
	return !strcmp(a, "--config") || !strcmp(a, "serve") ||
	       !strcmp(a, "-h") || !strcmp(a, "--help") || !strcmp(a, "-f");
}

/* All digits, lo..hi. */
static int
ctl_count(const char *s, long lo, long hi)
{
	size_t k = strspn(s, "0123456789");
	long v;

	if (!k || k > 5 || s[k])
		return 0;
	v = strtol(s, NULL, 10);
	return v >= lo && v <= hi;
}

static int
ctl_size(const char *s)
{
	const char *x = strchr(s, 'x');
	char c[8];

	if (!x || (size_t)(x - s) >= sizeof c)
		return 0;
	memcpy(c, s, (size_t)(x - s));
	c[x - s] = '\0';
	return ctl_count(c, 1, 4096) && ctl_count(x + 1, 1, 4096);
}

static int ctl_no(char *why, size_t cap, const char *fmt, ...)
	__attribute__((format(printf, 3, 4)));

static int
ctl_no(char *why, size_t cap, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(why, cap, fmt, ap);
	va_end(ap);
	return -1;
}

/* An id --ls-json lists (subagents, shells) or "main": 1 to 63 of
** [A-Za-z0-9._-], never a leading '-'. */
static int
ctl_id_ok(const char *s)
{
	size_t n = strspn(s, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz"
	                     "0123456789._-");

	return n >= 1 && n <= 63 && !s[n] && s[0] != '-';
}

/* --read-file's path (#963): 1 to 4096 bytes of UTF-8, no control
** character, never a leading '-' (a file named so is ./-x). */
static int
ctl_path_ok(const char *s)
{
	return s[0] && s[0] != '-' && strlen(s) <= 4096 && text_ok(s, 4096);
}

/* --list-dirs' path (#987): ctl_path_ok's, from "/" or the home folder: the
** host has no folder a relative one could start from. */
static int
ctl_dir_ok(const char *s)
{
	return (s[0] == '/' || (s[0] == '~' && (!s[1] || s[1] == '/'))) &&
	       ctl_path_ok(s);
}

/* --put-file's name (#967): a file's alone, never a path; no control or
** text-direction character. A ':' is one of its bytes, no host's mark. */
int
put_name_ok(const char *s)
{
	return s[0] && s[0] != '-' && strcmp(s, ".") && strcmp(s, "..") &&
	       !strchr(s, '/') && strlen(s) <= 255 && text_ok(s, 255);
}

/* A session name in a ctl: 0, or -1 with why. */
static int
ctl_name(const char *s, char *why, size_t cap)
{
	if (s[0] == '-')
		return ctl_never(s) || !strcmp(s, "--all")
		       ? ctl_no(why, cap, "%.60s is not allowed", s)
		       : ctl_no(why, cap, "%s", DASH_MSG);
	if (!name_ok(s) || ctl_never(s))
		return ctl_no(why, cap, "invalid session name");
	return 0;
}

int
xray_scope_ok(const char *s)
{
	return !strcmp(s, "session") || !strcmp(s, "project") ||
	       !strcmp(s, "all");
}

int
xray_anchor_ok(const char *s)
{
	size_t n = strspn(s, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz"
	                     "0123456789:_.-");

	return n >= 1 && n <= 128 && !s[n];
}

/* --search's text (#297): 2 to 200 bytes of UTF-8 with no control
** character (cp_ctl's), so one line a client typed. */
int
xray_search_ok(const char *s)
{
	const unsigned char *p = (const unsigned char *)s;
	size_t n = strlen(s);
	unsigned cp;
	int k;

	if (n < 2 || n > 200)
		return 0;
	for (; *p; p += k)
		if (!(k = utf8_at(p, &cp)) || cp_ctl(cp))
			return 0;
	return 1;
}

/* --answer's qid (#692): 1 to 32 of [A-Za-z0-9._-], never a leading '-'
** (it is the answer_command's last argv word). */
int
xray_qid_ok(const char *s)
{
	size_t n = strspn(s, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz"
	                     "0123456789._-");

	return n >= 1 && n <= 32 && !s[n] && s[0] != '-';
}

/* --notify's session (#693): the asker rule, 1 to 64 of [A-Za-z0-9._-],
** never a leading '-'. */
int
xray_notify_ok(const char *s)
{
	size_t n = strspn(s, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz"
	                     "0123456789._-");

	return n >= 1 && n <= 64 && !s[n] && s[0] != '-';
}

/* --answer's text (#692) and --tell's (#979): 1 to max bytes of UTF-8, no
** C0, DEL or C1 but LF and tab, not all blank: several lines allowed. */
static int
lines_ok(const char *s, size_t max)
{
	const unsigned char *p = (const unsigned char *)s;
	size_t n = strlen(s);
	unsigned cp;
	int k;

	int blank = 1;

	if (n < 1 || n > max)
		return 0;
	for (; *p; p += k)
	{
		if (!(k = utf8_at(p, &cp)) || (cp < 0x20 && cp != '\n' &&
		    cp != '\t') || (cp >= 0x7f && cp < 0xa0))
			return 0;
		if (cp != ' ' && cp != '\n' && cp != '\t')
			blank = 0;
	}
	return !blank;
}

int
xray_answer_ok(const char *s)
{
	return lines_ok(s, XRAY_ANSWER_MAX);
}

int
tell_text_ok(const char *s)
{
	return lines_ok(s, TELL_MAX);
}

int
xray_budget(const char *s)
{
	int k, v = 0;

	/* digits only, no strtoul: no sign, no 0x, no wrap */
	for (k = 0; s[k] >= '0' && s[k] <= '9'; k++)
		if ((v = v * 10 + s[k] - '0') > 1000)
			v = 1000;
	return !s[k] && k && v >= 50 && v <= 300 ? v : -1;
}

/* --since's time (#516) as epoch seconds, now for the relative forms; -1
** for anything else: epoch seconds (1 to 12 digits), <N>m, <N>h or <N>d
** (N 1 to 6 digits) before now (0 at the earliest), or ISO 8601 UTC YYYY-MM-DDTHH:MM:SSZ. */
long long
xray_since(const char *s, long long now)
{
	static const char iso[] = "9999-99-99T99:99:99Z";
	static const int mdays[] = { 31, 29, 31, 30, 31, 30, 31, 31, 30, 31, 30,
	                             31 };
	int v[6] = { 0 }, k, i, j;
	long long n = 0, y, m, days;

	for (k = 0; s[k] >= '0' && s[k] <= '9' && k < 13; k++)
		n = n * 10 + s[k] - '0';
	if (k && k <= 12 && !s[k])
		return n;
	if (k && k <= 6 && s[k] && strchr("mhd", s[k]) && !s[k + 1])
	{
		n *= s[k] == 'm' ? 60 : s[k] == 'h' ? 3600 : 86400;
		return n < now ? now - n : 0;
	}
	/* the ISO shape: a digit where it has '9', else its own byte */
	if (strlen(s) != sizeof iso - 1)
		return -1;
	for (i = 0, j = 0; iso[i]; i++)
		if (iso[i] == '9' && s[i] >= '0' && s[i] <= '9')
			v[j] = v[j] * 10 + s[i] - '0';
		else if (iso[i] == '9' || s[i] != iso[i])
			return -1;
		else
			j += j < 5;
	if (v[0] < 1970 || v[1] < 1 || v[1] > 12 || v[2] < 1 ||
	    v[2] > mdays[v[1] - 1] || (v[1] == 2 && v[2] == 29 &&
	    (v[0] % 4 || (v[0] % 100 == 0 && v[0] % 400))) || v[3] > 23 ||
	    v[4] > 59 || v[5] > 59)
		return -1;
	/* days since 1970-01-01 (Howard Hinnant's days_from_civil) */
	y = v[0] - (v[1] <= 2);
	m = v[1] > 2 ? v[1] - 3 : v[1] + 9;
	days = 365 * y + y / 4 - y / 100 + y / 400 + (153 * m + 2) / 5 + v[2] -
	       1 - 719468;
	return days * 86400 + v[3] * 3600 + v[4] * 60 + v[5];
}

/* --xray (spec #832 v3.2.1 4.4): the name right after the verb, then 3.1's
** flags in any order, each once: --json, required (the view is the
** client's own, as --requests is); one of --follow, --ref <text>,
** --search <text> (#297), --chapter <anchor>, --tasks (#319), --memory
** (#322), --questions (#652), --schedules (#685), --since <time> (#516),
** --prompts and --refs with --limit <n> (#767),
** --answer <qid> <text> (#692: the client's "-" read and put in its place;
** qid CK_VALUE, the text CK_TEXT, both checked here; with it --notify
** <session>, CK_VALUE, #693) and --clear, but
** --follow takes --tasks,
** --memory (#446) and --schedules (#686);
** --scope with --ref or --search (#501), --full
** and --budget-ms only with --ref, as --no-github (#518). A value is the next element even when it
** starts with '-'. --ref's and --search's text and the anchor are CK_TEXT
** (an anchor may hold ':'), --since's time too (#516). The --ref
** text's byte and grammar rules are xray.c's, which the Windows client does
** not build: dch serve checks them (ctl_request), the dch client before
** it sends. --follow has no timeout and no cap. */
static int
ctl_xray(int argc, char *const argv[], unsigned char *kind, char *why,
         size_t cap)
{
	static const char *const opt[] = { "--json", "--follow", "--clear",
	                                   "--full", "--ref", "--chapter",
	                                   "--scope", "--budget-ms", "--search",
	                                   "--tasks", "--memory", "--since",
	                                   "--no-github", "--questions",
	                                   "--schedules", "--answer", "--notify",
	                                   "--prompts", "--refs", "--limit",
	                                   "--recent" };
	enum { X_JSON = 1, X_FOLLOW = 2, X_CLEAR = 4, X_FULL = 8, X_REF = 16,
	       X_CHAPTER = 32, X_SCOPE = 64, X_BUDGET = 128, X_SEARCH = 256,
	       X_TASKS = 512, X_MEMORY = 1024, X_SINCE = 2048,
	       X_NOGH = 4096, X_QUESTIONS = 8192, X_SCHEDULES = 16384,
	       X_ANSWER = 32768, X_NOTIFY = 65536, X_PROMPTS = 1u << 17,
	       X_REFS = 1u << 18, X_LIMIT = 1u << 19, X_RECENT = 1u << 20 };
	const char *val[12] = { NULL }, *qid = NULL, *text = NULL, *tell = NULL;
	unsigned seen = 0, k, one;
	int i;

	if (ctl_name(argv[1], why, cap) < 0)
		return -1;
	kind[0] = CK_VERB;
	kind[1] = CK_NAME;
	for (i = 2; i < argc; i++)
	{
		const char *a = argv[i];

		for (k = 0; k < 21 && strcmp(a, opt[k]); k++)
			;
		if (k == 21)
			return ctl_never(a) || !strcmp(a, "--all")
			       ? ctl_no(why, cap, "%.60s is not allowed", a)
			       : a[0] == '-'
			       ? ctl_no(why, cap, "%.60s is not allowed with --xray",
			                a)
			       : ctl_no(why, cap, "unexpected %.60s after --xray", a);
		if (seen & 1u << k)
			return ctl_no(why, cap, "%s twice", opt[k]);
		seen |= 1u << k;
		kind[i] = CK_FLAG;
		if ((k >= 4 && k <= 8) || k == 11)
		{
			if (++i >= argc)
				return ctl_no(why, cap, "%s needs a value", opt[k]);
			val[k] = argv[i];
			/* --since's ISO time holds ':', as an anchor may */
			kind[i] = k == 6 || k == 7 ? CK_VALUE : CK_TEXT;
		}
		else if (k == 15)
		{
			if (i + 2 >= argc)
				return ctl_no(why, cap, "--answer needs a qid and a text");
			qid = argv[++i];
			kind[i] = CK_VALUE;
			text = argv[++i];
			kind[i] = CK_TEXT;
		}
		else if (k == 16 || k == 19)
		{
			if (++i >= argc)
				return ctl_no(why, cap, "%s needs a value", opt[k]);
			if (k == 19)
			{
				kind[i] = CK_VALUE;	/* the host's dch checks it */
				continue;
			}
			tell = argv[i];
			kind[i] = CK_VALUE;
		}
	}
	one = seen & (X_FOLLOW | X_CLEAR | X_REF | X_CHAPTER | X_SEARCH |
	              X_TASKS | X_MEMORY | X_SINCE | X_QUESTIONS | X_SCHEDULES |
	              X_ANSWER | X_PROMPTS | X_REFS);
	if (seen & X_FOLLOW)	/* the stream carries them (#446, #686) */
		one &= ~(unsigned)(X_TASKS | X_MEMORY | X_SCHEDULES);
	if (!(seen & X_JSON))
		return ctl_no(why, cap, "--xray needs --json (the view is "
		              "client-side only)");
	/* the local wording (#529): --since names itself */
	if (seen & X_SINCE && (one & (one - 1) ||
	                       seen & (X_SCOPE | X_FULL | X_BUDGET)))
		return ctl_no(why, cap, "--since takes --json only");
	if (one & (one - 1))
		return ctl_no(why, cap, "--ref, --search, --tasks, --memory, "
		              "--questions, --follow, --chapter, --clear, "
		              "--prompts, --refs, --schedules and --since "
		              "exclude each other");
	if (seen & X_LIMIT && !(seen & (X_PROMPTS | X_REFS)))
		return ctl_no(why, cap, "--limit comes with --prompts or --refs");
	/* --scope goes with --search too (#498, #501) */
	if (seen & (X_FULL | X_BUDGET) && !(seen & X_REF))
		return ctl_no(why, cap, "--scope, --full and --budget-ms come "
		              "with --ref");
	if (seen & X_NOGH && !(seen & X_REF))
		return ctl_no(why, cap, "--no-github comes with --ref");
	if (seen & X_SCOPE && !(seen & (X_REF | X_SEARCH)))
		return ctl_no(why, cap, "--scope, --full and --budget-ms come "
		              "with --ref");
	if (val[5] && !xray_anchor_ok(val[5]))
		return ctl_no(why, cap, "bad anchor");
	if (val[6] && !xray_scope_ok(val[6]))
		return ctl_no(why, cap, "bad scope");
	if (val[7] && xray_budget(val[7]) < 0)
		return ctl_no(why, cap, "bad budget");
	if (val[8] && !xray_search_ok(val[8]))
		return ctl_no(why, cap, "bad search: 2 to 200 bytes, no control "
		              "character");
	if (val[11] && xray_since(val[11], 0) < 0)
		return ctl_no(why, cap, XRAY_SINCE_BAD);
	/* the client checked them; an older or a forged one may not have */
	if (qid && !xray_qid_ok(qid))
		return ctl_no(why, cap, XRAY_QID_BAD);
	if (text && !xray_answer_ok(text))
		return ctl_no(why, cap, XRAY_ANSWER_BAD);
	if (tell && !qid)
		return ctl_no(why, cap, "--notify comes with --answer");
	if (tell && !xray_notify_ok(tell))
		return ctl_no(why, cap, XRAY_NOTIFY_BAD);
	/* the snapshot alone or --follow, with the blocks it takes (#982) */
	if (seen & X_RECENT && one & ~(unsigned)X_FOLLOW)
		return ctl_no(why, cap, "--recent takes --json and --follow only");
	return (seen & X_FOLLOW ? CTL_FOREVER | CTL_NOCAP : 0) |
	       (seen & X_RECENT ? CTL_RECENT : 0);
}

/* --group-rename <old> <new> --json; --group-edit <name> and --add, --delete,
** --pattern <regex> or --color <c>, then --json (#975): these forms exactly.
** A group is no session, so nothing here is a CK_NAME; the regex is as it
** is, "" and "-qa" too. */
static int
ctl_groups(int argc, char *const argv[], unsigned char *kind, char *why,
           size_t cap)
{
	int edit = !strcmp(argv[0], "--group-edit"), i;
	const char *op = edit && argc > 2 ? argv[2] : "";
	int pat = !strcmp(op, "--pattern"), col = !strcmp(op, "--color");

	if (argc != 4 + (pat || col) || strcmp(argv[argc - 1], "--json") ||
	    (edit && !pat && !col && strcmp(op, "--add") &&
	     strcmp(op, "--delete")))
		return ctl_no(why, cap, "%s takes %s, and --json last", argv[0],
		              edit ? "a group name and one of --add, --delete, "
		              "--pattern <regex> and --color <#rrggbb|none>"
		              : "a group's name and its new one");
	for (i = 1; i <= 2 - edit; i++)
	{
		if (!argv[i][0] || argv[i][0] == '-' || strlen(argv[i]) > 32 ||
		    strchr(argv[i], '=') || !text_ok(argv[i], 32))
			return ctl_no(why, cap, "a group name is 1 to 32 bytes of "
			              "UTF-8, no '=', no control characters, no "
			              "leading '-'");
		kind[i] = CK_TEXT;
	}
	if (pat && (strlen(argv[3]) > 512 || !text_ok(argv[3], 512)))
		return ctl_no(why, cap, "--pattern wants at most 512 bytes of "
		              "UTF-8, no control characters");
	if (col && strcmp(argv[3], "none") &&
	    (argv[3][0] != '#' || strlen(argv[3]) != 7 ||
	     strspn(argv[3] + 1, "0123456789abcdefABCDEF") != 6))
		return ctl_no(why, cap, "--color wants #rrggbb or none");
	if (edit)
		kind[2] = CK_FLAG;
	if (pat || col)
		kind[3] = CK_TEXT;
	kind[argc - 1] = CK_FLAG;
	return CTL_GROUPS;
}

#define DIRS_BAD "%s takes --json and at most one path: /..., ~ or ~/..., 1 " \
                 "to 4096 bytes, no control characters"

/* ---- --block (#1000, block.h): a block's verbs ------------------------- */

int
ctl_num(const char *s, long long lo, long long hi, long long *v)
{
	size_t n = strspn(s, "0123456789");

	if (!n || n > 18 || s[n])
		return 0;
	*v = strtoll(s, NULL, 10);
	return *v >= lo && *v <= hi;
}

int
block_id_ok(const char *id)
{
	size_t n = strspn(id, "abcdefghijklmnopqrstuvwxyz0123456789_-");

	return n && n <= BLOCK_ID_MAX && !id[n] && id[0] != '_' && id[0] != '-';
}

int
block_name_ok(const char *s, int at)
{
	size_t n = strspn(s, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz"
	                  "0123456789._-@");

	return n && n <= BLOCK_NAME_MAX && !s[n] && (at || !strchr(s, '@'));
}

int
block_method_ok(const char *s)
{
	return s[0] >= 'a' && s[0] <= 'z' && block_name_ok(s, 0) &&
	       strspn(s, "abcdefghijklmnopqrstuvwxyz0123456789_.-") ==
	       strlen(s);
}

int
block_type_ok(const char *s)
{
	size_t n = strspn(s, "abcdefghijklmnopqrstuvwxyz0123456789-");

	return n && n <= 32 && !s[n] && s[0] != '-';
}

long long
block_link(const char *s)
{
	long long n;

	return strspn(s, "0123456789abcdef") == 32 && s[32] == '.' &&
	       ctl_num(s + 33, 1, LLONG_MAX, &n) ? n : 0;
}

/* The words of a --block as they go over the wire: the verb, its id (new's
** type), call's and act's method, "-" when params follow as stdin's bytes,
** then options, each once. wait has its --timeout always, 1 to
** BLOCK_LINK_S: a client chains them, each with its --link. What an unknown
** word says is in no message (serve logs them): it may be params. The checked
** words are CK_TEXT, as "serve" is a fine id. */
static int
ctl_block(int argc, char *const argv[], unsigned char *kind, char *why,
          size_t cap)
{
	enum { O_RID = 1, O_REV = 2, O_INST = 4, O_AS = 8, O_TMO = 16,
	       O_SINCE = 32, O_BESIDE = 64, O_TITLE = 128, O_LINK = 256 };
	static const char *const opt[] = { "--request-id", "--if-rev",
	                                   "--instance", "--as", "--timeout",
	                                   "--since", "--beside", "--title",
	                                   "--link" };
	static const struct
	{
		const char *verb;
		int words, params, opts, flags;
	} bv[] = {
		{ "list", 0, 0, 0, 0 },
		{ "describe", 1, 0, 0, 0 },
		{ "call", 2, 1, O_RID | O_REV | O_INST | O_AS | O_TMO, CTL_LONG },
		{ "act", 2, 1, O_RID | O_REV | O_INST | O_AS | O_TMO,
		  CTL_LONG | CTL_BLOCK_ACT },
		{ "wait", 1, 0, O_SINCE | O_INST | O_AS | O_TMO | O_LINK, 0 },
		{ "close", 1, 0, O_INST, 0 },
		{ "new", 1, 1, O_BESIDE | O_TITLE, CTL_CREATE },
	};
	size_t b, k;
	long long v;
	int i, had = 0, in = 0;

	for (b = 0; b < sizeof bv / sizeof *bv; b++)
		if (!strcmp(argv[1], bv[b].verb))
			break;
	if (b == sizeof bv / sizeof *bv)
		return ctl_no(why, cap, "--block takes list, describe, call, "
		              "act, wait, close or new on another host");
	if (argc < 2 + bv[b].words)
		return ctl_no(why, cap, "--block %s needs %s", bv[b].verb,
		              bv[b].words == 2 ? "an id and a method"
		              : bv[b].params ? "a type" : "an id");
	kind[1] = CK_FLAG;
	if (bv[b].words && (bv[b].flags & CTL_CREATE ? !block_type_ok(argv[2])
	                                             : !block_id_ok(argv[2])))
		return ctl_no(why, cap, bv[b].flags & CTL_CREATE
		              ? "bad type: 1 to 32 of a-z 0-9 -" : "bad block id: "
		              "1 to 48 of a-z 0-9 _ -, the first no _ or -");
	if (bv[b].words == 2 && !block_method_ok(argv[3]))
		return ctl_no(why, cap, "bad method: 1 to 64 of a-z 0-9 _ . -, "
		              "the first a letter");
	for (i = 2; i < 2 + bv[b].words; i++)
		kind[i] = CK_TEXT;
	if (bv[b].params && i < argc && !strcmp(argv[i], "-"))
	{
		kind[i++] = CK_FLAG;
		in = 1;
	}
	for (; i < argc; i++)
	{
		for (k = 0; k < sizeof opt / sizeof *opt; k++)
			if (bv[b].opts & 1 << k && !strcmp(argv[i], opt[k]))
				break;
		if (k == sizeof opt / sizeof *opt)
			return ctl_no(why, cap, "--block %s has a word it does "
			              "not take", bv[b].verb);
		if (had & 1 << k)
			return ctl_no(why, cap, "%s twice", opt[k]);
		had |= 1 << k;
		kind[i] = CK_FLAG;
		if (++i >= argc)
			return ctl_no(why, cap, "%s needs a value", opt[k]);
		kind[i] = CK_TEXT;
		switch (1 << k)
		{
		case O_REV:
		case O_SINCE:
			if (!ctl_num(argv[i], 0, LLONG_MAX, &v))
				return ctl_no(why, cap, "%s wants a number", opt[k]);
			break;
		case O_TMO:
			if (!ctl_num(argv[i], 1, bv[b].params ? 600
			                         : BLOCK_LINK_S, &v))
				return ctl_no(why, cap, "--timeout wants 1 to %d "
				              "seconds", bv[b].params ? 600
				              : BLOCK_LINK_S);
			break;
		case O_LINK:
			if (!block_link(argv[i]))
				return ctl_no(why, cap, "--link is not <32 hex>.<n>");
			break;
		case O_BESIDE:
			if (!strcmp(argv[i], "-"))
				break;	/* none: no name, and never one */
			if (ctl_name(argv[i], why, cap) < 0)
				return -1;
			kind[i] = CK_NAME;	/* no ':': serve.c's relay guard */
			break;
		case O_TITLE:
			if (!text_ok(argv[i], 120))
				return ctl_no(why, cap, "--title takes at most 120 "
				              "characters, no control characters");
			break;
		default:
			if (!block_name_ok(argv[i], 1 << k == O_AS) ||
			    (1 << k == O_INST && strchr(argv[i], '.')))
				return ctl_no(why, cap, "%s wants 1 to 64 of A-Z a-z "
				              "0-9 _ -%s", opt[k], 1 << k == O_AS
				              ? " . @" : 1 << k == O_RID ? " ." : "");
		}
	}
	if (had & O_SINCE && !(had & O_INST))
		return ctl_no(why, cap, "--since needs --instance");
	if (!strcmp(bv[b].verb, "wait") && !(had & O_TMO))
		return ctl_no(why, cap, "--block wait needs --timeout here");
	return CTL_BLOCK | bv[b].flags | (in ? CTL_STDIN : 0);
}

/* ctl_check but for its N */
static int
ctl_argv(int argc, char *const argv[], unsigned char *kind, char *why,
         size_t cap)
{
	const struct ctl_verb *v;
	int i = 1, names = 0, json = 0, all = 0, dd = 0, cxn = 0, grp = 0;
	int sayin = 0;		/* --say-stdin */
	int model = 0;		/* 1 --model, 2 --effort */
	int agents = 0, words = 0;	/* --include-agents; the id, group or --auto */

	/* --ls-json alone is the one verb that takes nothing (#778) */
	if (argc < 2 && (argc < 1 || strcmp(argv[0], "--ls-json")))
		return ctl_no(why, cap, "a ctl request takes a verb and a "
		              "session name");
	if (argc > CTL_ARGV_MAX)
		return ctl_no(why, cap, "too many arguments");
	memset(kind, 0, (size_t)argc);
	if (!strcmp(argv[0], "--xray"))
		return ctl_xray(argc, argv, kind, why, cap);
	if (!(v = ctl_find(argv[0])))
		return ctl_no(why, cap, "%.60s is not allowed", argv[0]);
	kind[0] = CK_VERB;
	if (v->flags & CTL_GROUPS)
		return ctl_groups(argc, argv, kind, why, cap);
	if (v->flags & CTL_BLOCK)
		return ctl_block(argc, argv, kind, why, cap);
	if (v->names == CN_ONE && v->tail != CT_SAY)
	{
		if (ctl_name(argv[1], why, cap) < 0)
			return -1;
		kind[i++] = CK_NAME;
		names = 1;
	}
	if (v->tail == CT_ALIAS)
	{
		if (argc != 3)
			return ctl_no(why, cap, "%s takes a session name and an "
			              "alias", v->verb);
		kind[2] = CK_TEXT;
		return v->flags & (CTL_CREATE | CTL_LONG | CTL_FOREVER);
	}
	for (; i < argc; i++)
	{
		const char *a = argv[i];
		char sp[80];

		if (v->tail >= CT_TEXT && !strcmp(a, "--"))
		{
			kind[i++] = CK_FLAG;
			dd = 1;
			break;
		}
		/* dch's parser: "", "-" or a word start the command */
		if (v->tail == CT_TEXT && (a[0] != '-' || !a[1]))
			break;
		if ((v->flags & CTL_JSON && !strcmp(a, "--json")) ||
		    (v->flags & CTL_ALL && !strcmp(a, "--all")))
		{
			*(a[2] == 'j' ? &json : &all) = 1;
			kind[i] = CK_FLAG;
			continue;
		}
		if (v->flags & CTL_AGENTS && !strcmp(a, "--include-agents"))
		{
			agents = 1;
			kind[i] = CK_FLAG;
			continue;
		}
		/* the group itself: the host's dch checks it by its config */
		if (v->tail == CT_PATH && a[0] != '-')
		{
			if (!ctl_path_ok(a))
				return ctl_no(why, cap, "%s wants a path of 1 to 4096 "
				              "bytes, no control characters", v->verb);
			words++;
			kind[i] = CK_TEXT;
			continue;
		}
		/* whatever it is: serve logs a refusal, and no name of a file */
		if (v->tail == CT_FILE)
		{
			if (!put_name_ok(a) || ++words > 1)
				return ctl_no(why, cap, "%s wants one file name of 1 "
				              "to 255 bytes, no '/', no control "
				              "characters, no leading '-', and --json",
				              v->verb);
			kind[i] = CK_TEXT;
			continue;
		}
		/* the same: no part of a path in the log */
		if (v->tail == CT_DIR)
		{
			if (!ctl_dir_ok(a) || ++words > 1)
				return ctl_no(why, cap, DIRS_BAD, v->verb);
			kind[i] = CK_TEXT;
			continue;
		}
		if ((v->tail == CT_ID || v->tail == CT_GROUP) && a[0] != '-')
		{
			if (v->tail == CT_ID ? !ctl_id_ok(a)
			                     : !a[0] || !text_ok(a, NAME_CAP))
				return ctl_no(why, cap, v->tail == CT_ID ? "%s wants an "
				              "id as --ls-json lists it" : "%s wants a "
				              "group name", v->verb);
			words++;
			kind[i] = CK_TEXT;
			continue;
		}
		if ((v->names == CN_MANY || v->tail == CT_SAY) && a[0] &&
		    a[0] != '-')
		{
			if (ctl_name(a, why, cap) < 0)
				return -1;
			kind[i] = CK_NAME;
			names++;
			continue;
		}
		snprintf(sp, sizeof sp, " %.70s ", a);
		/* a text put here by mistake: in no message, and serve logs them */
		if (v->flags & CTL_TELL && (a[0] != '-' || !strstr(v->opts, sp)))
			return ctl_no(why, cap, "%s takes no other word: the text "
			              "goes on stdin", v->verb);
		if (a[0] != '-' || strchr(a, ' ') || !strstr(v->opts, sp))
			return ctl_never(a) || !strcmp(a, "--all")
			       ? ctl_no(why, cap, "%.60s is not allowed", a)
			       : a[0] == '-'
			       ? ctl_no(why, cap, "%.60s is not allowed with %s",
			                a, v->verb)
			       : ctl_no(why, cap, "unexpected %.60s after %s", a,
			                v->verb);
		kind[i] = CK_FLAG;
		if (!strcmp(a, "--recent") && i + 1 < argc &&
		    argv[i + 1][0] >= '0' && argv[i + 1][0] <= '9')
		{
			if (!ctl_count(argv[++i], 1, 65535))
				return ctl_no(why, cap, "--recent wants 1..65535 "
				              "lines");
			kind[i] = CK_VALUE;
		}
		else if (!strcmp(a, "--auto"))
			words++;
		else if (!strcmp(a, "--shell") || !strcmp(a, "--agent"))
		{
			if (++i >= argc || !ctl_id_ok(argv[i]))
				return ctl_no(why, cap, "%s wants an id as --ls-json "
				              "lists it", a);
			words++;
			kind[i] = CK_TEXT;
		}
		else if (!strcmp(a, "-"))	/* --tell's: the text on stdin */
			words |= 1;
		else if (!strcmp(a, "--id") || !strcmp(a, "--kind"))
		{
			if (++i >= argc || !xray_qid_ok(argv[i]))
				return ctl_no(why, cap, "%s wants 1 to 32 of A-Z a-z "
				              "0-9 . _ -, not starting with -", a);
			words |= a[2] == 'i' ? 2 : 4;
			kind[i] = CK_VALUE;
		}
		else if (!strcmp(a, "--say-stdin"))
			sayin = 1;
		else if (!strcmp(a, "--json"))
			json = 1;	/* --spawn's; CTL_JSON verbs: above */
		else if (!strcmp(a, "--size"))
		{
			if (++i >= argc || !ctl_size(argv[i]))
				return ctl_no(why, cap, "--size wants COLSxROWS");
			kind[i] = CK_VALUE;
		}
		else if (!strcmp(a, "--group"))
		{
			/* the host's dch checks it against its config (#723) */
			if (++i >= argc || !argv[i][0] || grp++)
				return ctl_no(why, cap, "--group wants one group name");
			kind[i] = CK_TEXT;
		}
		else if (!strcmp(a, "--codex-config"))
		{
			if (++i >= argc || !ctl_codex_cfg_ok(argv[i]) || ++cxn > 16)
				return ctl_no(why, cap, "--codex-config wants at most "
				              "16 K=V, K of [A-Za-z0-9_.-], 1024 bytes, "
				              "no control characters");
			kind[i] = CK_TEXT;	/* a URL has ':'; see serve.c's relay guard */
		}
		else if (!strcmp(a, "--model") || !strcmp(a, "--effort"))
		{
			int bit = a[2] == 'm' ? 1 : 2;

			if (model & bit)
				return ctl_no(why, cap, "%s twice", a);
			model |= bit;
			if (++i >= argc || !ctl_model_ok(argv[i]))
				return ctl_no(why, cap, "%s wants one word of at most "
				              "128 printable characters, not starting "
				              "with -", a);
			/* a ':' is the model's own, no host's: serve.c's relay guard */
			kind[i] = CK_TEXT;
		}
		else if (!strcmp(a, "--as"))
		{
			if (++i >= argc)
				return ctl_no(why, cap, "--as needs a session "
				              "name");
			if (ctl_name(argv[i], why, cap) < 0)
				return -1;
			kind[i] = CK_VALUE;
		}
	}
	for (; i < argc; i++)
		kind[i] = CK_TEXT;	/* the loop ends here only for text */
	if (v->tail == CT_SAY && sayin == dd)
		return ctl_no(why, cap, dd ? "%s takes its text after -- or with "
		              "--say-stdin, not both"
		              : "%s needs -- before its text", v->verb);
	if (v->tail == CT_SAY && names != 1)
		return ctl_no(why, cap, "%s takes one session name", v->verb);
	if (v->names == CN_MANY && !!names == all)
		return ctl_no(why, cap, "%s takes session names%s", v->verb,
		              v->flags & CTL_ALL ? ", or --all" : "");
	if ((v->tail == CT_ID || v->tail == CT_GROUP) && words != 1)
		return ctl_no(why, cap, v->tail == CT_ID ? "%s takes a session "
		              "name and one id" : "%s takes a session name and one "
		              "group, or --auto", v->verb);
	if (v->tail == CT_PATH && words != 1)
		return ctl_no(why, cap, "%s takes a session name and one path",
		              v->verb);
	if (v->tail == CT_FILE && (words != 1 || argc != 3))
		return ctl_no(why, cap, "%s takes one file name and one --json",
		              v->verb);
	if (v->tail == CT_DIR && argc != 2 + words)	/* --json, once */
		return ctl_no(why, cap, DIRS_BAD, v->verb);
	if (v->flags & CTL_TAIL && words != 1)
		return ctl_no(why, cap, "%s takes a session name and one of "
		              "--shell <id> and --agent <id>", v->verb);
	if (v->flags & CTL_TELL && (words != 7 || !json || argc != 8))
		return ctl_no(why, cap, "%s takes a session name, --id <id>, "
		              "--kind <kind>, - and --json, each once", v->verb);
	if (v->flags & CTL_AGENTS && !agents)
		return ctl_no(why, cap, "%s needs --include-agents", v->verb);
	if (v->flags & CTL_JSON && !json)
		return ctl_no(why, cap, "%s needs --json", v->verb);
	if ((v->flags & (CTL_MANAGE | CTL_FILES) && argc > 4) ||
	    (v->flags & CTL_TAIL && argc > 5) ||
	    (v->flags & CTL_INTERRUPT && argc > 3))	/* --json twice */
		return ctl_no(why, cap, "%s has a word too many", v->verb);
	if (!(v->flags & CTL_JSON) && json != sayin)
		return ctl_no(why, cap, "%s takes --say-stdin and --json together",
		              v->verb);
	return (v->flags & (CTL_CREATE | CTL_LONG | CTL_FOREVER | CTL_MANAGE |
	                    CTL_FINISH | CTL_FILES | CTL_TAIL | CTL_PUT | CTL_TELL |
	                    CTL_STDIN | CTL_INTERRUPT | CTL_DIRS)) |
	       (grp ? CTL_GROUP : 0) | (sayin ? CTL_STDIN | CTL_LONG : 0) |
	       (sayin && v->tail == CT_SAY ? CTL_SAYIN : 0) | (model ? CTL_MODEL : 0);
}

int
ctl_check(int argc, char *const argv[], long long nin, unsigned char *kind,
          char *why, size_t cap)
{
	int fl = ctl_argv(argc, argv, kind, why, cap);
	const struct ctl_verb *v = fl >= 0 && fl & CTL_STDIN ? ctl_find(argv[0])
	                                                      : NULL;
	long max = v ? v->in : 0;

	if (fl < 0 || nin == CTL_IN_LATER)
		return fl;
	if (!max)
		return nin == CTL_IN_NONE ? fl
		       : ctl_no(why, cap, "%.60s takes no stdin", argv[0]);
	if (nin < 1 || nin > max)
		return ctl_no(why, cap, "%s wants \"stdin\" with 1 to %ld bytes",
		              argv[0], max);
	return fl;
}

/* ---- a text dch types: --say's, --say-stdin's (#962) and others' ------ */

/* A text as dch types it, cleaned in place, never longer (#970): CR LF and a
** lone CR become LF, every other control character but LF and tab goes, so
** no ESC[201~ in it ends the paste early. C1 goes as UTF-8 and as a raw byte
** outside a good character, which an 8-bit terminal reads as CSI; so what is
** left on both sides of a removed one never makes a C1 either. The rest
** stays byte for byte, broken UTF-8 too. Returns the length. */
size_t
say_clean(char *t)
{
	const unsigned char *p = (const unsigned char *)t;
	char *o = t;
	unsigned cp;
	int k;

	for (; *p; p += k)
	{
		if (!(k = utf8_at(p, &cp)))
			cp = *p, k = 1;
		if (cp == '\r' && p[1] == '\n')
			continue;	/* its LF comes next */
		if (cp == '\r')
			*o++ = '\n';
		else if (cp == '\n' || cp == '\t' ||
		         (cp >= 0x20 && (cp < 0x7f || cp >= 0xa0)))
			memmove(o, p, (size_t)k), o += k;
	}
	*o = '\0';
	return (size_t)(o - t);
}

/* t past the blanks it starts with, all that JavaScript's trim() takes: an
** agent may strip them from what is submitted (#973) */
const char *
say_lead(const char *t)
{
	unsigned cp;
	int k;

	for (; *t && (k = utf8_at((const unsigned char *)t, &cp)); t += k)
		if (cp != ' ' && cp != '\t' && cp != '\r' && cp != '\n' &&
		    cp != 0xa0 && cp != 0x1680 && (cp < 0x2000 || cp > 0x200a) &&
		    cp != 0x2028 && cp != 0x2029 && cp != 0x202f &&
		    cp != 0x205f && cp != 0x3000 && cp != 0xfeff)
			break;
	return t;
}

/* --say's rule for a text that says nothing: ' ' when it is blank, '/' or
** '!' for that alone (it would open the slash menu or bash mode), else 0. */
int
say_empty(const char *t)
{
	if (!*say_lead(t))
		return ' ';
	return (t[0] == '!' || t[0] == '/') && !t[1 + strspn(t + 1, " ")]
	       ? t[0] : 0;
}

/* The cleaned b's length without one LF at its end (a shell pipe adds one). */
size_t
say_in_cut(const char *b, size_t n)
{
	return n && b[n - 1] == '\n' ? n - 1 : n;
}

/* Stdin to its end, cleaned: its *n bytes, malloc'd with a NUL after them,
** or NULL with why it is no text to say. *raw: how many bytes came in, when
** asked. */
char *
say_in_read(size_t *n, size_t *raw, const char **why)
{
	char *b = malloc(SAY_IN_MAX + 2), c;
	const unsigned char *p = (const unsigned char *)b;
	unsigned cp;
	size_t e;
	int k;

	*why = "out of memory";
	if (!b)
		return NULL;
#ifdef _WIN32
	_setmode(_fileno(stdin), _O_BINARY);
#endif
	*n = fread(b, 1, SAY_IN_MAX + 1, stdin);
	b[*n] = '\0';
	*why = ferror(stdin) ? "stdin could not be read"
	       : *n > SAY_IN_MAX ? "the text is over 262144 bytes"
	       : strlen(b) != *n ? "the text holds a NUL byte" : NULL;
	for (; !*why && *p; p += k)
		if (!(k = utf8_at(p, &cp)))
			*why = "the text is not UTF-8";
	if (!*why)
	{
		if (raw)
			*raw = *n;
		*n = say_clean(b);
		e = say_in_cut(b, *n);
		c = b[e];
		b[e] = '\0';
		if ((k = say_empty(b)))
			*why = k == ' ' ? "there is no text on stdin"
			       : k == '/' ? "a bare / is no command"
			                  : "a bare ! is no command";
		b[e] = c;
	}
	if (!*why)
		return b;
	free(b);
	return NULL;
}

/* ---- --put-image's and --put-file's stdin (#951, #967) ---------------- */

/* stdin into b[cap]: the bytes read, cap when there may be more, or -1
** with errno. */
ssize_t
put_stdin(unsigned char *b, size_t cap)
{
	size_t n = 0;
	ssize_t k;

#ifdef _WIN32
	_setmode(0, _O_BINARY);
#endif
	while (n < cap)
		if ((k = read(0, b + n, cap - n)) > 0)
			n += (size_t)k;
		else if (!k)
			break;
		else if (errno != EINTR)
			return -1;
	return (ssize_t)n;
}

int
put_words(int argc, char **argv, char *av[4], const char **host)
{
	char *w[2] = { NULL, NULL };
	int i, n = 0, json = 0;

	for (i = 1; i < argc; i++)
		if (!strcmp(argv[i], "--json"))
			json++;
		else if (n < 2)
			w[n++] = argv[i];
		else
			return -1;
	if (json != 1 || !n || !put_name_ok(w[n - 1]) ||
	    (n == 2 && (!w[0][0] || w[0][0] == '-' || strchr(w[0], ':'))))
		return -1;
	*host = n == 2 ? w[0] : NULL;
	av[0] = argv[0];
	av[1] = w[n - 1];
	av[2] = "--json";
	av[3] = NULL;
	return 0;
}

int
put_no(const char *code, const char *msg)
{
	struct sb o = {0};

	sb_s(&o, "{\"schema\":1,\"ok\":false,\"code\":");
	sb_q(&o, code);
	sb_s(&o, ",\"message\":");
	sb_q(&o, msg);
	sb_s(&o, "}\n");
	if (!o.bad)
		(void)fwrite(o.p, 1, o.n, stdout);
	(void)fflush(stdout);
	free(o.p);
	return 1;
}

unsigned char *
put_in_read(size_t *n, const char *len)
{
	unsigned char *b = malloc((size_t)PUT_MAX + 1);
	ssize_t k = b ? put_stdin(b, (size_t)PUT_MAX + 1) : -1;
	char have[32];

	snprintf(have, sizeof have, "%lld", (long long)k);
	*n = (size_t)k;
	if (k < 0)
		(void)put_no("error", b ? "stdin could not be read"
		                        : "out of memory");
	else if (len && strcmp(have, len) != 0)
		(void)put_no("cut", "The transfer was cut short");
	else if (!k)
		(void)put_no("empty", "Nothing on stdin");
	else if (k > (ssize_t)PUT_MAX)
		(void)put_no("too_large", "Over 32 MiB");
	else
		return b;
	free(b);
	return NULL;
}

/* ---- --tell's stdin (#979) -------------------------------------------- */

char *
tell_read(char b[TELL_MAX + 2], size_t *raw, int ms)
{
	size_t n;
#ifdef _WIN32
	ssize_t k = put_stdin((unsigned char *)b, TELL_MAX + 2);

	(void)ms;	/* no poll on a pipe there */
	if (k < 0 || k > TELL_MAX + 1 || memchr(b, '\0', (size_t)k))
		return NULL;
	b[k] = '\0';
#else
	if (isatty(STDIN_FILENO) ||
	    !ctl_text_readn(STDIN_FILENO, b, TELL_MAX + 1, ms))
		return NULL;
#endif
	*raw = n = strlen(b);
	if (n && b[n - 1] == '\n')	/* echo's, a heredoc's */
		b[n - 1] = '\0';
	return tell_text_ok(b) ? b : NULL;
}

/* ---- subprocesses ---------------------------------------------------- */

#ifndef _WIN32	/* win/plat.c: CreateProcess; cloexec/nonblock on sockets */
int
cloexec(int fd)
{
	return fcntl(fd, F_SETFD, FD_CLOEXEC);
}

int
nonblock(int fd)
{
	int fl = fcntl(fd, F_GETFL, 0);

	return fl < 0 ? -1 : fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

int
pipe_ce(int p[2])
{
	if (pipe(p) < 0)
		return -1;
	cloexec(p[0]);
	cloexec(p[1]);
	return 0;
}

/* In a forked child, just before execv: default signal dispositions (execve
** keeps SIG_IGN, and SIGPIPE is ignored here), nothing blocked, and no fd
** but 0-2. Every fd we open is close-on-exec too; this is the second net. */
void
exec_prep(void)
{
	static const int sigs[] = { SIGPIPE, SIGCHLD, SIGINT, SIGTERM, SIGHUP };
	struct sigaction sa;
	sigset_t none;
	long fd, max = sysconf(_SC_OPEN_MAX);
	size_t i;

	memset(&sa, 0, sizeof sa);
	sa.sa_handler = SIG_DFL;
	sigemptyset(&sa.sa_mask);
	for (i = 0; i < sizeof sigs / sizeof *sigs; i++)
		sigaction(sigs[i], &sa, NULL);
	sigemptyset(&none);
	sigprocmask(SIG_SETMASK, &none, NULL);
	/* ponytail: a 4096 cap on the sweep; CLOEXEC covers ours past it */
	if (max < 0 || max > 4096)
		max = 4096;
	for (fd = 3; fd < max; fd++)
		close((int)fd);
}

/* --search's or --ref's text as dch serve hands it to its ctl child, on
** stdin with "-" in the argv (LOW-XN1): fd read to its end into b, at most
** 256 bytes (--ref's limit, the larger of the two) and no NUL; b, or NULL
** (overlong, a NUL, a read error, or no end within ms of the start: a
** writer that never closes cannot hang dch, LOW-SI1). A non-blocking fd
** waits in poll (LOW-SI2). The flag's own rules come after. */
char *
ctl_text_read(int fd, char b[257], int ms)
{
	return ctl_text_readn(fd, b, 256, ms);
}

/* ctl_text_read's rules for up to max bytes into b[max + 1] (--answer's
** text, #692) */
char *
ctl_text_readn(int fd, char *b, size_t max, int ms)
{
	struct pollfd p = { .fd = fd, .events = POLLIN };
	long long end = now_ms() + ms;
	size_t n = 0;
	ssize_t r;
	int left;

	while (n < max + 1)
	{
		if ((left = (int)(end - now_ms())) <= 0)
			return NULL;
		if ((r = poll(&p, 1, left)) < 0 && errno != EINTR)
			return NULL;
		if (r <= 0)
			continue;
		if ((r = read(fd, b + n, max + 1 - n)) == 0)
			break;
		if (r > 0)
			n += (size_t)r;
		else if (errno != EINTR && errno != EAGAIN)
			return NULL;
	}
	if (n > max || memchr(b, '\0', n))
		return NULL;
	b[n] = '\0';
	return b;
}

/* Run argv (argv[0] an absolute path; no shell) with stdin on /dev/null.
** Its stdout goes to *out (malloc'd, NUL-terminated, *outn bytes, at most
** cap) when out is set, else /dev/null; its stderr to err[errcap] when err
** is set, else /dev/null. Past timeout_ms or cap it is SIGKILLed and
** reaped. The wait status, or -1 when it could not run, timed out or
** overflowed. A dch run here is about this machine only: serve hands it a
** peer's name, and host:name would act on another host as us (#972). */
int
rf_run(char *const argv[], char **out, size_t *outn, size_t cap, char *err,
    size_t errcap, int timeout_ms)
{
	int po[2] = { -1, -1 }, pe[2] = { -1, -1 }, st = -1, bad = 0;
	size_t on = 0, en = 0;
	long long end = now_ms() + timeout_ms;
	char *ob = NULL;
	pid_t pid;
	pid_t w;

	if (out)
	{
		*out = NULL;
		if (!(ob = malloc(cap + 1)) || pipe_ce(po) < 0)
			goto fail;
	}
	if (err && (errcap < 2 || pipe_ce(pe) < 0))
		goto fail;
	if ((pid = fork()) < 0)
		goto fail;
	if (pid == 0)
	{
		int nul = open("/dev/null", O_RDWR);

		if (nul < 0)
			_exit(127);
		dup2(nul, 0);
		dup2(out ? po[1] : nul, 1);
		dup2(err ? pe[1] : nul, 2);
		setenv("DCH_NO_REMOTE", "1", 1);
		exec_prep();
		execv(argv[0], argv);
		_exit(127);
	}
	if (po[1] >= 0)
		close(po[1]);
	if (pe[1] >= 0)
		close(pe[1]);
	po[1] = pe[1] = -1;
	while ((po[0] >= 0 || pe[0] >= 0) && !bad)
	{
		struct pollfd pf[2];
		int np = 0, left = (int)(end - now_ms()), j;

		if (left <= 0 || g_stop)
		{
			bad = 1;
			break;
		}
		if (po[0] >= 0)
			pf[np++] = (struct pollfd){ po[0], POLLIN, 0 };
		if (pe[0] >= 0)
			pf[np++] = (struct pollfd){ pe[0], POLLIN, 0 };
		if (poll(pf, (nfds_t)np, left) < 0)
		{
			if (errno == EINTR)
				continue;
			bad = 1;
			break;
		}
		for (j = 0; j < np; j++)
		{
			char junk[512];
			int isout = pf[j].fd == po[0];
			ssize_t r;

			if (!pf[j].revents)
				continue;
			if (isout)
				r = ob && on < cap ? read(po[0], ob + on, cap - on)
				                   : read(po[0], junk, 1);
			else
				r = err && en < errcap - 1
				        ? read(pe[0], err + en, errcap - 1 - en)
				        : read(pe[0], junk, sizeof junk);
			if (r < 0 && (errno == EINTR || errno == EAGAIN))
				continue;
			if (r <= 0)
			{
				close(pf[j].fd);
				*(isout ? &po[0] : &pe[0]) = -1;
			}
			else if (isout && on >= cap)
				bad = 1;	/* over the cap */
			else if (isout)
				on += (size_t)r;
			else if (en < errcap - 1)
				en += (size_t)r;
		}
	}
	if (bad)
		kill(pid, SIGKILL);
	while ((w = waitpid(pid, &st, WNOHANG)) == 0 ||
	       (w < 0 && errno == EINTR))
	{
		if (w == 0 && (now_ms() >= end || g_stop))
		{
			kill(pid, SIGKILL);
			while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
				;
			bad = 1;
			break;
		}
		poll(NULL, 0, 5);
	}
	if (w < 0)
		bad = 1;
fail:
	if (po[0] >= 0)
		close(po[0]);
	if (po[1] >= 0)
		close(po[1]);
	if (pe[0] >= 0)
		close(pe[0]);
	if (pe[1] >= 0)
		close(pe[1]);
	if (err)
		err[errcap ? (en < errcap ? en : errcap - 1) : 0] = '\0';
	if (bad || st < 0)
	{
		free(ob);
		return -1;
	}
	if (out)
	{
		ob[on] = '\0';
		*out = ob;
		if (outn)
			*outn = on;
	}
	return st;
}
#endif

/* ---- tailscale ------------------------------------------------------- */

char g_ts[PATH_MAX];	/* the tailscale CLI; "" when not found */

/* Each tailscale call's deadline; DCH_TS_MS=<ms> lowers it (tests only).
** Read once at dch's start (main) and unset, so no child sees it;
** serve unsets it too, in case it is started by other means. */
int
ts_ms(void)
{
	static int ms;
	const char *e;

	if (!ms)
	{
		e = getenv("DCH_TS_MS");
		ms = e && atoi(e) > 0 && atoi(e) < TS_MS ? atoi(e) : TS_MS;
	}
	return ms;
}

/* `tailscale <a...>` exiting 0, stdout into *out (malloc'd): 0; -2 when it
** gave no answer in ts_ms() (killed), else -1. */
int
ts_run(char *a1, char *a2, char *a3, char *a4, char **out, size_t cap)
{
	char *av[] = { g_ts, a1, a2, a3, a4, NULL };
	long long t0 = now_ms();
	int st;

	*out = NULL;
	if (!g_ts[0])
		return -1;
	st = rf_run(av, out, NULL, cap, NULL, 0, ts_ms());
	if (st < 0 || !WIFEXITED(st) || WEXITSTATUS(st) != 0)
	{
		free(*out);
		*out = NULL;
		return st < 0 && now_ms() - t0 >= ts_ms() ? -2 : -1;
	}
	return 0;
}

/* The tailscale CLI into g_ts: the first absolute PATH entry holding one,
** else a fixed install location (on macOS the CLI is often only a shell
** alias for the app's binary). An empty or relative PATH entry is skipped:
** it names whatever directory dch serve was started from, and this binary
** decides every peer. win/plat.c has the Windows one. */
#ifndef _WIN32
void
ts_find(void)
{
	static const char app[] =
		"/Applications/Tailscale.app/Contents/MacOS/Tailscale";
	char path[4096];
	const char *e = getenv("PATH"), *d, *c;
	size_t o = 0, l;
	struct stat st;

	for (d = e; d && *d; d = c ? c + 1 : NULL)
	{
		c = strchr(d, ':');
		l = c ? (size_t)(c - d) : strlen(d);
		if (d[0] == '/' && o + l + 2 < sizeof path)
		{
			memcpy(path + o, d, l);
			o += l;
			path[o++] = ':';
		}
	}
	copy_str(path + o, sizeof path - o,
	         "/usr/bin:/usr/local/bin:/opt/homebrew/bin");
	if (path_lookup("tailscale", path, "/", g_ts, sizeof g_ts) < 0 &&
	    stat(app, &st) == 0 && S_ISREG(st.st_mode) && access(app, X_OK) == 0)
		copy_str(g_ts, sizeof g_ts, app);
}
#endif
