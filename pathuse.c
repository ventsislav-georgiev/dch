/*
** Which of up to 64 folders a transcript names, and on which line last
** (dch --path-use, #944).
**
** The search: each written form of a folder ("/tmp/x", "~/x") has an anchor,
** a run of plain letters in one of its components, which no JSON or shell
** escape changes. All anchors are looked for at once: with m bytes of each
** (the shortest one's length, at most 16), any place an anchor stands holds
** exactly one q-byte gram at every (m - q + 1)th offset of the text, so only
** those offsets are tested, against one small table. A gram that is in it
** has the whole form compared around it, escapes allowed for, then what
** stands before and after: "/tmp/x" is not in "/tmp/xy" or "/foo/tmp/x".
** Where the text does not say, it matches: a false trace keeps a folder, a
** missed one can lose it.
**
** Named or listed (#945): the line a place is on is read as JSON, once, and
** the parts of it that hold a tool's output and the like (the closed list
** below) become spans. A place in one is "listed", any other "named", and so
** is each on a line that cannot be read. A listed one does not end the search:
** older text may name the folder.
*/
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "pathuse.h"
#include "bridge.h"
#include "vendor/zstd/zstd.h"

#define NONE ((size_t)-1)

enum { HBITS = 15, ANCHOR = 16, CTX = 256, BLOCK = 1 << 20,
       AHEAD = 8 * BLOCK };

struct pat
{
	char *s;
	size_t n, a, al;	/* the anchor: s[a, a + al) */
	int f;
};

struct gram
{
	uint32_t g;
	int pat, off, next;	/* off: the gram's place from the anchor's start */
};

struct span;

struct pu
{
	struct pat *v;
	int n;
	size_t longest;
	volatile int stop;
	/* the table for the folders of `built` */
	uint64_t built;
	size_t m, q, step;
	struct gram *g;
	int ng, slow;		/* slow: a form with no anchor is wanted */
	unsigned char tab[1 << HBITS];
	int head[1 << HBITS];
	/* the file being read (fd -1: a stream) and its block's place; mid: the
	** block's first line began before it, start its text (a stream's) */
	int fd, mid, bad;
	char *b;
	size_t bn;
	uint64_t size, base;
	char start[256];
	size_t headn;
	/* the line last looked at: [ls, le), its time, its spans */
	uint64_t ls, le;
	char ts[40];
	struct span *sp;
	int nsp, spcap;
	/* what was found: snap, st by snapshots, last: the line of got.l */
	struct pu_found got;
	uint64_t snap, last[PU_MAX];
	struct pu_hit st[PU_MAX];
};

struct pu *
pu_new(void)
{
	return calloc(1, sizeof(struct pu));
}

void
pu_free(struct pu *p)
{
	int i;

	for (i = 0; p && i < p->n; i++)
		free(p->v[i].s);
	if (p)
		free(p->v), free(p->g), free(p->sp);
	free(p);
}

void
pu_stop(struct pu *p)
{
	p->stop = 1;
}

int
pu_inside(const char *path, const char *dir)
{
	size_t n = strlen(dir);

	return !strncmp(path, dir, n) && (!path[n] || path[n] == '/');
}

static int
plain(int c)
{
	return isalnum((unsigned char)c) || c == '_' || c == '.' || c == '-';
}

/* The anchor: the last run of 3 bytes, its '/' counted ("/w1", not the
** "/tmp" that stands everywhere). al 0: none, and a is the last '/'. */
static void
anchor(struct pat *t)
{
	size_t i, j;

	t->a = (size_t)(strrchr(t->s, '/') - t->s);
	t->al = 0;
	for (i = 0; i < t->n; i = j > i ? j : i + 1)
	{
		for (j = i + (t->s[i] == '/'); j < t->n && plain(t->s[j]); j++)
			;
		if (j - i >= 3)
			t->al = j - i, t->a = i;
	}
}

int
pu_add(struct pu *p, int f, const char *form)
{
	struct pat *nv;
	int i;

	for (i = 0; i < p->n; i++)
		if (p->v[i].f == f && !strcmp(p->v[i].s, form))
			return 0;
	if (!(nv = realloc(p->v, (size_t)(p->n + 1) * sizeof *nv)))
		return -1;
	p->v = nv;
	if (!(nv[p->n].s = strdup(form)))
		return -1;
	nv[p->n].n = strlen(form);
	nv[p->n].f = f;
	anchor(&nv[p->n]);
	if (nv[p->n].n > p->longest)
		p->longest = nv[p->n].n;
	p->n++;
	p->built = 0;
	return 0;
}

static uint32_t
load(const char *b, size_t q)
{
	const unsigned char *u = (const unsigned char *)b;
	uint32_t g = (uint32_t)u[0] | (uint32_t)u[1] << 8 | (uint32_t)u[2] << 16 |
	             (uint32_t)u[3] << 24;

	return q == 4 ? g : g & 0xffffff;
}

static unsigned
hash(uint32_t g)
{
	return (g * 0x9e3779b1u) >> (32 - HBITS);
}

static int
build(struct pu *p, uint64_t want)
{
	size_t k;
	int i, ng = 0, sl;

	p->m = ANCHOR;
	p->slow = 0;
	for (i = 0; i < p->n; i++)
		if (!(want >> p->v[i].f & 1))
			continue;
		else if (!p->v[i].al)
			p->slow = 1;
		else if (p->v[i].al < p->m)
			p->m = p->v[i].al;
	p->q = p->m >= 6 ? 4 : 3;
	p->step = p->m - p->q + 1;
	memset(p->tab, 0, sizeof p->tab);
	free(p->g);
	p->built = 0;
	p->ng = 0;
	if (!(p->g = malloc(((size_t)p->n * (p->step + 4) + 1) * sizeof *p->g)))
		return -1;
	for (i = 0; i < p->n; i++)
		for (k = 0; (want >> p->v[i].f & 1) && p->v[i].al && k < p->step; k++)
		{
			char b[4] = "";
			/* its "/", a quote after it, or the "\u002f" it is */
			const char *c = "/\"'fF";
			unsigned h;

			/* the anchor's last m bytes: names differ at their ends */
			memcpy(b, p->v[i].s + p->v[i].a + p->v[i].al - p->m + k, p->q);
			for (sl = b[0] == '/'; *c; c++)
			{
				struct gram *g = &p->g[ng];

				if (sl)
					b[0] = *c;
				g->g = load(b, p->q);
				g->pat = i;
				g->off = (int)k;
				h = hash(g->g);
				g->next = p->tab[h] ? p->head[h] : -1;
				p->tab[h] = 1;
				p->head[h] = ng++;
				if (!sl)
					break;
			}
		}
	p->ng = ng;
	p->built = want;
	return 0;
}

/* The character at b[0, n) into *cp, its length: 1 with cp 0xfffd for a byte
** that is not UTF-8. */
static size_t
u8(const char *b, size_t n, uint32_t *cp)
{
	const unsigned char *u = (const unsigned char *)b;
	size_t l = u[0] < 0x80 ? 1 : u[0] >= 0xf0 ? 4 : u[0] >= 0xe0 ? 3
	           : u[0] >= 0xc2 ? 2 : 0, i;

	*cp = l == 1 ? u[0] : l ? u[0] & (0x7fu >> l) : 0xfffd;
	for (i = 1; i < l; i++)
	{
		if (i >= n || (u[i] & 0xc0) != 0x80)
			l = 0;
		else
			*cp = *cp << 6 | (u[i] & 0x3f);
	}
	if (!l)
		*cp = 0xfffd;
	return l ? l : 1;
}

/* 4 hex digits at b, -1 not */
static long
hex4(const char *b)
{
	long v = 0;
	int i;

	for (i = 0; i < 4; i++)
		if (!isxdigit((unsigned char)b[i]))
			return -1;
		else
			v = v * 16 + (isdigit((unsigned char)b[i]) ? b[i] - '0'
			              : (b[i] | 32) - 'a' + 10);
	return v;
}

/* The letter JSON escapes control character c with, 0 none */
static int
ctl(int c)
{
	return c == '\n' ? 'n' : c == '\t' ? 't' : c == '\r' ? 'r'
	       : c == '\b' ? 'b' : c == '\f' ? 'f' : 0;
}

/* A letter of some script, so part of a name, not a sign beside one (an
** arrow, a quote, a box or prompt glyph)? */
static int
wordly(uint32_t c)
{
	if (c < 0x80)
		return isalnum((int)c) != 0;
	return !(c < 0xc0 || c == 0xd7 || c == 0xf7 || (c >= 0x2000 && c < 0x2c00) ||
	         (c >= 0x2e00 && c < 0x2e80) || (c >= 0x3000 && c < 0x3040) ||
	         (c >= 0xd800 && c < 0xf900) || (c >= 0xfe00 && c < 0xfe10) ||
	         (c >= 0xff00 && c < 0xff10) || c == 0xfffd || c >= 0x10000);
}

static int
quote(int c)
{
	return c == '"' || c == '\'';
}

/* The '/' at b[at], maybe escaped: its end, or NONE */
static size_t
slash(const char *b, size_t n, size_t at)
{
	size_t q = at;

	while (q < n && b[q] == '\\')
		q++;
	if (q < n && b[q] == '/')
		return q + 1;
	return q > at && n - q >= 5 && b[q] == 'u' && hex4(b + q + 1) == '/'
	       ? q + 5 : NONE;
}

/* The '/' that ends at b[at]: its start, the escapes before it left, or
** NONE */
static size_t
slashback(const char *b, size_t at)
{
	if (at && b[at - 1] == '/')
		return at - 1;
	return at >= 6 && b[at - 6] == '\\' && b[at - 5] == 'u' &&
	       hex4(b + at - 4) == '/' ? at - 5 : NONE;
}

/* A shell quote at b[at], maybe escaped: its end, or at */
static size_t
skipq(const char *b, size_t n, size_t at)
{
	size_t q = at;

	while (q < n && b[q] == '\\')
		q++;
	return q < n && quote(b[q]) ? q + 1 : at;
}

static size_t
unesc(const char *b, size_t at)
{
	while (at && b[at - 1] == '\\')
		at--;
	return at;
}

static size_t
skipqback(const char *b, size_t at)
{
	return at && quote(b[at - 1]) ? unesc(b, at - 1) : at;
}

/* A form's '/' is any run of "/" and "/./", and a quote may end or begin
** beside each: "$HOME"/x, /tmp/"a dir". From b[at]: the end of all that, or
** NONE. q: the name after it starts with no quote of its own. */
static size_t
gap(const char *b, size_t n, size_t at, int q)
{
	size_t s = slash(b, n, skipq(b, n, at)), top = at + CTX, e;

	if (s == NONE)
		return NONE;
	do
	{
		at = s;
		e = q ? skipq(b, n, at) : at;
		if ((s = slash(b, n, e)) == NONE && e < n && b[e] == '.')
			s = slash(b, n, e + 1);
	}
	while (s != NONE && s < top);
	return e;
}

/* The same backward, from b[at], where a '/' starts: q, the name before it
** ends with no quote of its own */
static size_t
gapback(const char *b, size_t at, int q)
{
	size_t low = at > CTX ? at - CTX : 0, e, s;

	for (;; at = unesc(b, s))
	{
		e = q ? skipqback(b, at) : at;
		if ((s = slashback(b, e)) == NONE && e && b[e - 1] == '.')
			s = slashback(b, e - 1);
		if (s == NONE || s < low)
			return e;
	}
}

/* s[0, sn) read at b[at], where any character may be escaped as in JSON, in
** JSON inside JSON, or in a shell word: the end of it, or NONE. A letter
** after a '\' is an escape's own ("\n"), never the path's. */
static size_t
eat(const char *b, size_t n, size_t at, const char *s, size_t sn)
{
	size_t k = 0, l;
	uint32_t cp, u;
	int bs;

	while (k < sn)
	{
		if (s[k] == '/')
		{
			k++;
			if ((at = gap(b, n, at, k == sn || (!quote(s[k]) &&
			    s[k] != '\\'))) == NONE)
				return NONE;
			continue;
		}
		if (s[k] == '\\')
		{
			if (at >= n || b[at] != '\\')
				return NONE;
			while (at < n && b[at] == '\\')
				at++;
			while (k < sn && s[k] == '\\')
				k++;
			if (k == sn)
				return at;
			bs = 0;
		}
		else
			for (bs = 0; at < n && b[at] == '\\'; at++)
				bs = 1;
		if (at >= n)
			return NONE;
		if (b[at] == s[k] && !(bs && isalnum((unsigned char)s[k])))
		{
			at++, k++;
			continue;
		}
		if (!bs)
			return NONE;
		if (ctl(s[k]) && b[at] == ctl(s[k]))
		{
			at++, k++;
			continue;
		}
		l = u8(s + k, sn - k, &cp);
		u = cp >= 0x10000 ? 0xd7c0 + (cp >> 10) : cp;
		if (b[at] != 'u' || n - at < 5 || hex4(b + at + 1) != (long)u)
			return NONE;
		at += 5;
		if (cp >= 0x10000)
		{
			while (at < n && b[at] == '\\')
				at++;
			if (at >= n || n - at < 5 || b[at] != 'u' ||
			    hex4(b + at + 1) != (long)(0xdc00 | (cp & 0x3ff)))
				return NONE;
			at += 5;
		}
		k += l;
	}
	return at;
}

/* s[0, k) read backward, up to b[at], where s[k] stands: its start, with the
** escapes before it, or NONE. */
static size_t
eatback(const char *b, size_t at, const char *s, size_t k)
{
	int c = (unsigned char)s[k], esc = 0;	/* esc: read as \uXXXX, \n */
	size_t j;
	uint32_t cp;

	if (k && c == '/' && s[k - 1] != '\\')
		at = gapback(b, unesc(b, at), !quote(s[k - 1]));
	for (;;)
	{
		/* the escape before the character just read */
		if (k && s[k - 1] == '\\')
		{
			if (!at || b[at - 1] != '\\')
				return NONE;
			while (k && s[k - 1] == '\\')
				k--;
		}
		else if (at && b[at - 1] == '\\' && !esc && isalnum(c))
			return NONE;
		at = unesc(b, at);
		if (!k)
			return at;
		if (!at)
			return NONE;
		if (s[k - 1] == '/')
		{
			if ((at = slashback(b, skipqback(b, at))) ==
			    NONE)
				return NONE;
			c = '/';
			esc = 0;
			/* the one the form starts with: starts() reads on */
			if (--k && s[k - 1] != '\\')
				at = gapback(b, unesc(b, at), !quote(s[k - 1]));
			continue;
		}
		c = (unsigned char)s[k - 1];
		esc = 0;
		if ((unsigned char)b[at - 1] == c)
		{
			at--, k--;
			continue;
		}
		esc = 1;
		if (at >= 2 && b[at - 2] == '\\' && ctl(c) && b[at - 1] == ctl(c))
		{
			at--, k--;
			continue;
		}
		for (j = k - 1; j && k - j < 4 && ((unsigned char)s[j] & 0xc0) == 0x80;
		     j--)
			;
		if (u8(s + j, k - j, &cp) != k - j)
			return NONE;
		if (cp >= 0x10000)
		{
			if (at < 6 || b[at - 5] != 'u' || b[at - 6] != '\\' ||
			    hex4(b + at - 4) != (long)(0xdc00 | (cp & 0x3ff)))
				return NONE;
			for (at -= 5; at && b[at - 1] == '\\'; at--)
				;
			cp = 0xd7c0 + (cp >> 10);
		}
		if (at < 6 || b[at - 5] != 'u' || b[at - 6] != '\\' ||
		    hex4(b + at - 4) != (long)cp)
			return NONE;
		at -= 5;
		k = j;
	}
}

/* Is what ends at b[at] a URL's "scheme://host", and a path after it a local
** one ("file://localhost", "vscode://file")? run: a "//" comes after it */
static int
url(const char *b, size_t at, int run)
{
	size_t h = at, s;

	while (h && at - h < CTX && plain(b[h - 1]))
		h--;
	if ((s = slashback(b, h)) == NONE ||
	    (s = slashback(b, unesc(b, s))) == NONE)
		return 0;
	s = unesc(b, s);
	return s && b[s - 1] == ':' &&
	       (run || (s > 4 && !memcmp(b + s - 5, "file", 4)) ||
	        (at - h == 4 && !memcmp(b + h, "file", 4)) ||
	        (at - h == 9 && !memcmp(b + h, "localhost", 9)));
}

/* May a path start at b[at], or is that inside a longer one ("/foo" or "foo"
** before it)? */
static int
starts(const char *b, size_t at)
{
	size_t t, l, i, dots = 0, top = at;
	const char *w;
	uint32_t cp;
	int run = 0, high = 0;

	/* more of its first '/': "file:///tmp/x", "/./tmp/x" */
	for (; top - at < CTX; at = unesc(b, t))
		if ((t = slashback(b, at)) != NONE)
			run = 1;
		else if (!at || b[at - 1] != '.' ||
		         (t = slashback(b, at - 1)) == NONE)
			break;
	if (!at || url(b, at, run))
		return 1;
	if ((unsigned char)b[at - 1] >= 0x80)
	{
		for (i = 1; i < 4 && i < at &&
		     ((unsigned char)b[at - i] & 0xc0) == 0x80; i++)
			;
		(void)u8(b + at - i, i, &cp);
		if (!wordly(cp))
			return 1;
		high = 1;
	}
	for (t = at; t && at - t < CTX && (plain(b[t - 1]) || b[t - 1] == '~' ||
	     b[t - 1] == '/' || (unsigned char)b[t - 1] >= 0x80); t--)
		;
	w = b + t;
	l = at - t;
	if (l && t && b[t - 1] == '\\')
	{
		/* an escape's letter: "\n/tmp/x"; "\nfoo/tmp/x" has foo */
		if (strchr("nrtbf", *w))
			w++, l--;
		else if (*w == 'u' && l >= 5 && hex4(w + 1) >= 0)
			w += 5, l -= 5;
	}
	if (!l || *w == '-')	/* a flag: -I/tmp/x */
		return 1;
	if (l == 1 && (*w == 'a' || *w == 'b'))	/* diff --git a/tmp/x b/tmp/x */
		return 1;
	/* text of a script that puts no space before a path, or "host//tmp/x" */
	if ((high || run) && !memchr(w, '/', l))
		return 1;
	/* a terminal sequence's end: ESC [ 1 ; 36 m, ESC [ K, ESC [ 200 ~ */
	for (i = 0; i < l && isdigit((unsigned char)w[i]); i++)
		;
	if (i == l - 1 && (isalpha((unsigned char)w[i]) || (i && w[i] == '~')) &&
	    t && (b[t - 1] == '[' || (i && (b[t - 1] == ';' || b[t - 1] == '?'))))
		return 1;
	/* a letter or a '/': the end of a longer path */
	for (i = 0; i < l; i++)
		if (w[i] == '.')
			dots++;
		else if (w[i] != '_' && w[i] != '-')
			return 0;
	return dots != l || dots > 2;	/* not "./tmp/x", "../tmp/x" */
}

/* Does the path that ends at b[at] end there, or go on inside the folder? */
static int
ends(const char *b, size_t n, size_t at)
{
	size_t q = at;
	uint32_t cp;
	long u;
	int dots = 1;

	/* "/tmp/x." ends a sentence, "/tmp/x.old" and "/tmp/x-2" are others */
	for (; q < n && q - at < CTX && (b[q] == '.' || b[q] == '-' ||
	     b[q] == '_'); q++)
		dots &= b[q] == '.';
	if (q >= n)
		return 1;
	if (b[q] == '\\')
	{
		while (q < n && b[q] == '\\')
			q++;
		if (n - q < 5 || b[q] != 'u' || (u = hex4(b + q + 1)) < 0)
			return 1;
		cp = (uint32_t)u;
	}
	else
		(void)u8(b + q, n - q, &cp);
	/* a letter of another script right after it: the name's or the text's
	** next word, some put no space there */
	return !wordly(cp) || (dots && cp >= 0x80);
}

/* Form t, whose bytes s[a, a + l) stand at b[at]: where it starts, or NONE;
** its end into *end */
static size_t
whole(const struct pat *t, const char *b, size_t n, size_t at, size_t a,
      size_t l, size_t *end)
{
	size_t e = eat(b, n, at + l, t->s + a + l, t->n - a - l), s;

	if (e == NONE || (s = eatback(b, at, t->s, a)) == NONE ||
	    !starts(b, s) || !ends(b, n, e))
		return NONE;
	*end = e;
	return s;
}

uint64_t
pu_match(struct pu *p, const char *b, size_t n, size_t lo, size_t hi,
         uint64_t want, size_t *off, pu_place *ok, void *arg)
{
	uint64_t got = 0;
	size_t i, s, l, e, end;
	int k;

	if (hi > n)
		hi = n;
	if (lo >= hi || !want || (p->built != want && build(p, want) < 0))
		return 0;
	end = hi + p->step - 1 < n ? hi + p->step - 1 : n;
	/* i + 1: the place tested, from the end backward */
	for (i = p->ng ? end : 0; i > lo; i = i > p->step ? i - p->step : 0)
	{
		uint32_t g = load(b + i - 1, p->q);
		unsigned h = hash(g);

		if (!p->tab[h])
			continue;
		for (k = p->head[h]; k >= 0; k = p->g[k].next)
		{
			const struct pat *t = &p->v[p->g[k].pat];
			size_t o = (size_t)p->g[k].off, a = t->a + t->al - p->m;

			if (p->g[k].g != g || i - 1 < o || (got >> t->f & 1))
				continue;
			s = i - 1 - o;
			l = p->m;
			/* its first byte is any of these: eatback reads them */
			if (t->s[a] == '/' && n - s >= l)
			{
				if (!b[s] || !strchr("/\"'fF", b[s]))
					continue;
				s++, a++, l--;
			}
			if (n - s < l || memcmp(b + s, t->s + a, l) ||
			    (s = whole(t, b, n, s, a, l, &e)) == NONE ||
			    (ok && !ok(arg, t->f, s, e)))
				continue;
			got |= 1ull << t->f;
			off[t->f] = s;
			if (got == want)
				return got;
		}
	}
	for (i = p->slow ? hi : 0; i > lo; i--)
		for (k = 0; b[i - 1] == '/' && k < p->n; k++)
		{
			const struct pat *t = &p->v[k];

			if (t->al || !(want >> t->f & 1) ||
			    (s = whole(t, b, n, i - 1, t->a, 0, &e)) == NONE ||
			    ((got >> t->f & 1) && off[t->f] >= s) ||
			    (ok && !ok(arg, t->f, s, e)))
				continue;
			got |= 1ull << t->f;
			off[t->f] = s;
		}
	return got;
}

/* The "timestamp" of a JSON line's own object, fed in pieces */
struct tsf
{
	int depth, str, esc, key, val, done;
	size_t n;
	char s[40];
};

/* 1 when the line ended or its timestamp is in t->s (done) */
static int
ts_feed(struct tsf *t, const char *b, size_t n)
{
	size_t i;

	for (i = 0; i < n; i++)
	{
		char c = b[i];

		if (c == '\n')
			return 1;
		if (t->str)
		{
			if (t->esc)
				t->esc = 0;
			else if (c == '\\')
				t->esc = 1;
			else if (c == '"')
			{
				t->str = 0;
				t->s[t->n < sizeof t->s ? t->n : 0] = '\0';
				if (t->depth == 1 && t->val)
					return t->done = 1;
				t->key = t->depth == 1 && !strcmp(t->s, "timestamp");
				continue;
			}
			if (t->n < sizeof t->s)
				t->s[t->n++] = c;	/* full: too long, reads "" */
			continue;
		}
		if (c == '"')
			t->str = 1, t->n = 0;
		else if (c == ':')
			t->val = t->key && t->depth == 1, t->key = 0;
		else if (c == '{' || c == '[')
			t->depth++, t->val = t->key = 0;
		else if (c == '}' || c == ']')
			t->depth--;
		else if (c == ',')
			t->val = t->key = 0;
	}
	return 0;
}

static ssize_t
get(int fd, char *b, size_t n, uint64_t at)
{
	size_t got = 0;
	ssize_t r;

	while (got < n)
		if ((r = pread(fd, b + got, n - got, (off_t)(at + got))) > 0)
			got += (size_t)r;
		else if (r == 0 || errno != EINTR)
			break;
	return (ssize_t)got;
}

/* One line's text at a time is read as JSON; a longer one is not */
enum { LINEMAX = 16 << 20 };

/* What stands as "listed": this closed list and nothing else. A place in no
** span of the line's is "named": a kind not known here, a line that is no
** JSON. A kind is on it only when the words and the actions it holds, if any,
** also stand in a line of their own. (A Claude's tool results: prints().) */
static const struct { const char *line, *kind, *field; } listed[] = {
	/* the request as sent, a message a line, no time: calls (also as the
	** model wrote them, then in deferred_tools_record's toolInputCopies),
	** results, text and attachments from the lines before it */
	{ "api-request-blob", NULL, NULL },
	/* a hook's command line (from the settings) and what it printed */
	{ "attachment", "hook_success", NULL },
	{ "attachment", "hook_additional_context", NULL },
	{ "attachment", "hook_cancelled", NULL },
	{ "attachment", "hook_non_blocking_error", NULL },
	{ "attachment", "async_hook_response", NULL },
	/* the skills', agents', tools' and MCP servers' own descriptions */
	{ "attachment", "invoked_skills", NULL },
	{ "attachment", "skill_listing", NULL },
	{ "attachment", "agent_listing_delta", NULL },
	{ "attachment", "deferred_tools_delta", NULL },
	{ "attachment", "mcp_instructions_delta", NULL },
	/* the text of a file; its name counts */
	{ "attachment", "file", "content" },
	{ "attachment", "edited_text_file", "snippet" },
	/* Codex: what a call printed, and its copy in the finished item */
	{ "response_item", "function_call_output", "output" },
	{ "response_item", "custom_tool_call_output", "output" },
	{ "event_msg", "CommandExecution", "aggregated_output" },
	{ "event_msg", "FileChange", "stdout" },
	{ "event_msg", "FileChange", "stderr" },
	{ "event_msg", "McpToolCall", "result" },
	{ "event_msg", "McpToolCall", "error" },
};

/* Output with one of these anywhere in it holds the person's own words, too.
** (As written, escapes too.) The last one is a Codex's answers. */
static const char *const said[] = {
	"he user said:", "he user edited", "\\\"answers\\\":" };

/* SNAP: named, but by a list that is written again and again; ts is when */
enum { NAMED, LISTED, SNAP };

struct span
{
	size_t s, e;	/* in the line */
	int way;
	char ts[40];
};

/* o's value of key; -1: o is no object, or it has none or two */
static int
field(const struct json_parser *j, int o, const char *key)
{
	return o < 0 || j->tok[o].kind != JSON_OBJECT ? -1 :
	       dch_json_field(j, o, key);
}

static int
is(const struct json_parser *j, int t, const char *s)
{
	size_t n = strlen(s);

	return t >= 0 && j->tok[t].kind == JSON_STRING &&
	       (size_t)(j->tok[t].end - j->tok[t].start) == n &&
	       !memcmp(j->text + j->tok[t].start, s, n);
}

/* Is one of said[] in string t? */
static int
words(const struct json_parser *j, int t)
{
	const char *b, *e, *c;
	size_t k, n;

	if (t < 0 || j->tok[t].kind != JSON_STRING)
		return 0;
	e = j->text + j->tok[t].end;
	for (k = 0; k < sizeof said / sizeof *said; k++)
		for (n = strlen(said[k]), b = j->text + j->tok[t].start;
		     (size_t)(e - b) >= n &&
		     (c = memchr(b, said[k][0], (size_t)(e - b) - n + 1)); b = c + 1)
			if (!memcmp(c, said[k], n))
				return 1;
	return 0;
}

/* From token a's start to token b's end: way. A later span wins. No memory:
** the line has none, all of it is named. */
static void
span(struct pu *p, const struct json_parser *j, int a, int b, int way)
{
	struct span *v;

	if (a < 0 || b < 0 || p->nsp < 0)
		return;
	if (p->nsp == p->spcap)
	{
		int cap = p->spcap ? p->spcap * 2 : 16;

		if (!(v = realloc(p->sp, (size_t)cap * sizeof *v)))
		{
			p->nsp = -1;
			return;
		}
		p->sp = v;
		p->spcap = cap;
	}
	v = &p->sp[p->nsp++];
	v->s = (size_t)j->tok[a].start;
	v->e = (size_t)j->tok[b].end;
	v->way = way;
	v->ts[0] = '\0';
}

/* Tool output t: a string, blocks of text, or an object of parts */
static void
output(struct pu *p, const struct json_parser *j, int t)
{
	int i, x;

	span(p, j, t, t, LISTED);
	if (t < 0)
		return;
	for (i = t; i < j->tok[t].next; i = i == t ? t + 1 : j->tok[i].next)
	{
		x = j->tok[i].kind == JSON_OBJECT ? field(j, i, "text") : i;
		if (words(j, x))
			span(p, j, x, x, NAMED);
	}
}

/* Is the copy of a Claude's tool result that of a tool that only prints? Known
** by its parts: a shell command (stdout; one that failed is a string), a file
** read (file), a search (filenames), an edit or a write (structuredPatch) the
** person did not change before they allowed it. */
static int
prints(const struct json_parser *j, int r)
{
	static const char *const part[] = { "stdout", "file", "filenames",
	                                    "structuredPatch" };
	static const char failed[] = "Error: Exit code ";
	size_t k;
	int i;

	if (r >= 0 && j->tok[r].kind == JSON_STRING)
		return (size_t)(j->tok[r].end - j->tok[r].start) >= sizeof failed &&
		       !memcmp(j->text + j->tok[r].start, failed, sizeof failed - 1);
	i = field(j, r, "userModified");
	if (i >= 0 && j->text[j->tok[i].start] != 'f')
		return 0;
	for (k = 0; k < sizeof part / sizeof *part; k++)
		if (field(j, r, part[k]) >= 0)
			return 1;
	return 0;
}

/* A Claude's "user" line with one tool result, and toolUseResult, the same
** once more in parts. The other tools' are named: an answer, a refusal, a
** plan, another agent's message, what no tool of today returns. So are text,
** prompts and everything else in the line. */
static void
claude(struct pu *p, const struct json_parser *j)
{
	int c = field(j, field(j, 0, "message"), "content"), i, n = 0, t = -1,
	    r = field(j, 0, "toolUseResult");

	if (c < 0 || j->tok[c].kind != JSON_ARRAY || !prints(j, r))
		return;
	for (i = c + 1; i < j->tok[c].next; i = j->tok[i].next)
		if (is(j, field(j, i, "type"), "tool_result"))
			t = i, n++;
	if (n != 1)
		return;
	output(p, j, field(j, t, "content"));
	output(p, j, r);
}

/* A "file-history-snapshot" line lists again, with no time of its own, every
** file edited so far: named, at the time of that file's backup. (Mostly a copy
** of the edits, but not of one a shell command made in a file it named by a
** variable.) */
static void
snapshot(struct pu *p, const struct json_parser *j)
{
	int o = field(j, field(j, 0, "snapshot"), "trackedFileBackups"), i, t;

	if (o < 0 || j->tok[o].kind != JSON_OBJECT)
		return;
	for (i = o + 1; i < j->tok[o].next; i = j->tok[i + 1].next)
	{
		span(p, j, i, i + 1, SNAP);
		t = field(j, i + 1, "backupTime");
		if (t >= 0 && p->nsp > 0 && dch_json_decode(j, t,
		    p->sp[p->nsp - 1].ts, sizeof p->sp->ts) < 0)
			p->sp[p->nsp - 1].ts[0] = '\0';
	}
}

/* The spans of the line s[0, n), s[n] is ours to change */
static void
spans(struct pu *p, char *s, size_t n)
{
	struct json_parser j;
	int ty, o, kind;
	char c = s[n];
	size_t k;

	p->nsp = 0;
	if (n >= LINEMAX)
		return;
	s[n] = '\0';
	if (dch_json_parse(&j, s) == 0 && j.len == n)
	{
		ty = field(&j, 0, "type");
		if (is(&j, ty, "user"))
			claude(p, &j);
		else if (is(&j, ty, "file-history-snapshot"))
			snapshot(p, &j);
		o = field(&j, 0, is(&j, ty, "attachment") ? "attachment"
		          : "payload");
		if (is(&j, field(&j, o, "type"), "item_completed"))
			o = field(&j, o, "item");
		kind = field(&j, o, "type");
		for (k = 0; k < sizeof listed / sizeof *listed; k++)
		{
			if (!is(&j, ty, listed[k].line) ||
			    (listed[k].kind && !is(&j, kind, listed[k].kind)))
				continue;
			if (listed[k].field)
				output(p, &j, field(&j, o, listed[k].field));
			else
				span(p, &j, listed[k].kind ? o : 0,
				     listed[k].kind ? o : 0, LISTED);
		}
	}
	dch_json_free(&j);
	s[n] = c;
	if (p->nsp < 0)
		p->nsp = 0;
}

/* The line b[at] is on, b the block at p->base of a file or a stream: its
** place, time and spans, into p. Kept: the next place is often on it too.
** -1: it could not be read. */
static int
line_at(struct pu *p, char *b, size_t n, size_t at)
{
	struct tsf t = {0};
	size_t s = at, e, k;
	const char *nl;
	uint64_t ls;
	char *lb;
	int full, rc = -1;

	if (p->ls <= p->base + at && p->base + at < p->le)
		return 0;
	while (s && b[s - 1] != '\n')
		s--;
	nl = memchr(b + at, '\n', n - at);
	e = nl ? (size_t)(nl - b) : n;
	full = (s || !p->mid) && (nl || p->base + n == p->size);
	p->nsp = 0;
	p->ts[0] = '\0';
	if (full || p->fd < 0)
	{
		/* a stream's that is longer than its window: all of it is named,
		** its time stood at its start */
		if (full)
			spans(p, b + s, e - s);
		if (s || !p->mid)
			(void)ts_feed(&t, b + s, e - s);
		else
			(void)ts_feed(&t, p->start, p->headn);
		p->ls = p->base + s;
		p->le = p->base + e;
		if (t.done)
			memcpy(p->ts, t.s, sizeof p->ts);
		return 0;
	}
	/* a file's that the block does not hold whole */
	if (!(lb = malloc(LINEMAX + 1)))
		return -1;
	lb[0] = '\0';
	for (ls = p->base + s; !s && ls; )
	{
		k = ls < LINEMAX ? (size_t)ls : LINEMAX;
		k = k < 1 << 16 ? k : 1 << 16;
		if (p->stop || get(p->fd, lb, k, ls - k) != (ssize_t)k)
			goto out;
		for (; k && lb[k - 1] != '\n'; k--)
			ls--;
		if (k)
			break;
	}
	p->ls = ls;
	for (p->le = ls; p->le < p->size; p->le += k)
	{
		size_t have = p->le - ls < LINEMAX ? (size_t)(p->le - ls) : 0;

		/* its start is kept, up to LINEMAX; then each piece goes over
		** the start, for its time and its end alone */
		k = LINEMAX - have < 1 << 16 ? LINEMAX - have : 1 << 16;
		if (p->size - p->le < k)
			k = (size_t)(p->size - p->le);
		if (p->stop || get(p->fd, lb + have, k, p->le) != (ssize_t)k)
			goto out;
		nl = memchr(lb + have, '\n', k);
		e = nl ? (size_t)(nl - (lb + have)) : k;
		if (!t.done)
			(void)ts_feed(&t, lb + have, e);
		if (nl)
		{
			p->le += e;
			break;
		}
	}
	if (p->le - ls < LINEMAX)
		spans(p, lb, (size_t)(p->le - ls));
	if (t.done)
		memcpy(p->ts, t.s, sizeof p->ts);
	rc = 0;
out:
	if (rc)
		p->ls = p->le = 0;
	free(lb);
	return rc;
}

/* pu_match found folder f at p->b[s, e): 1, no older place of it is wanted */
static int
place(void *arg, int f, size_t s, size_t e)
{
	struct pu *p = arg;
	const struct span *v = NULL;
	uint64_t bit = 1ull << f;
	size_t a;
	int i;

	if (p->bad || line_at(p, p->b, p->bn, s) < 0)
		return p->bad = 1;
	a = (size_t)(p->base + s - p->ls);
	for (i = 0; i < p->nsp; i++)
		if (p->sp[i].s <= a && a + (e - s) <= p->sp[i].e)
			v = &p->sp[i];
	if (v && v->way == LISTED)
	{
		/* a file is read backward, a stream forward: the last line's */
		if (!(p->got.listed & bit) || p->ls > p->last[f])
		{
			memcpy(p->got.l[f].ts, p->ts, sizeof p->ts);
			p->last[f] = p->ls;
		}
		p->got.listed |= bit;
		return 0;
	}
	if (v && v->way == SNAP)
	{
		if (!(p->snap & bit) || strcmp(v->ts, p->st[f].ts) > 0)
			memcpy(p->st[f].ts, v->ts, sizeof v->ts);
		p->snap |= bit;
		return 0;
	}
	memcpy(p->got.n[f].ts, p->ts, sizeof p->ts);
	p->got.named |= bit;
	return 1;
}

/* A new file (fd -1: a stream) for p */
static void
begin(struct pu *p, int fd, uint64_t size)
{
	p->fd = fd;
	p->size = size;
	p->base = p->ls = p->le = p->snap = 0;
	p->got.named = p->got.listed = 0;
	p->bad = p->mid = 0;
	memset(p->last, 0, sizeof p->last);
}

/* What it named, the snapshots' word with it: the newer time */
static void
result(struct pu *p, struct pu_found *r)
{
	int f;

	*r = p->got;
	for (f = 0; f < PU_MAX; f++)
		if (p->snap >> f & 1 && (!(r->named >> f & 1) ||
		    (r->n[f].ts[0] && strcmp(p->st[f].ts, r->n[f].ts) > 0)))
			r->n[f] = p->st[f];
	r->named |= p->snap;
}

/* What a name at a block's edge needs of its neighbours: the longest form
** with every byte escaped, and what stands around it */
static size_t
around(const struct pu *p)
{
	return p->longest * 12 + 4 * CTX;
}

/* fd's bytes [at, at + n), n at most AHEAD, will be read soon */
static void
advise(int fd, uint64_t at, uint64_t n)
{
#ifdef __APPLE__
	struct radvisory a = { (off_t)at, (int)n };

	(void)fcntl(fd, F_RDADVISE, &a);
#elif defined(POSIX_FADV_WILLNEED)
	(void)posix_fadvise(fd, (off_t)at, (off_t)n, POSIX_FADV_WILLNEED);
#else
	(void)fd, (void)at, (void)n;
#endif
}

void
pu_ahead(int fd, uint64_t size, int head)
{
	uint64_t n = size < AHEAD ? size : AHEAD;

	advise(fd, head ? 0 : size - n, n);
}

int
pu_file(struct pu *p, int fd, uint64_t size, uint64_t want,
        struct pu_found *r)
{
	size_t ov = around(p), off[PU_MAX];
	char *b = malloc(BLOCK + 2 * ov + PU_PAD);
	uint64_t hi = size, lo, a, e, got;

	begin(p, fd, size);
	p->bad = !b;
	/* read backward, the system does not read ahead by itself */
	pu_ahead(fd, size, 0);
	for (; !p->bad && hi && want; hi = lo)
	{
		lo = hi > BLOCK ? hi - BLOCK : 0;
		if (lo > AHEAD - BLOCK)
			advise(fd, lo > AHEAD ? lo - AHEAD : 0, BLOCK);
		a = lo > ov ? lo - ov : 0;
		e = size - hi > ov ? hi + ov : size;
		if (p->stop || get(fd, b, (size_t)(e - a), a) != (ssize_t)(e - a))
		{
			p->bad = 1;
			break;
		}
		memset(b + (e - a), 0, PU_PAD);
		p->b = b;
		p->bn = (size_t)(e - a);
		p->base = a;
		p->mid = a > 0;
		got = pu_match(p, b, p->bn, (size_t)(lo - a), (size_t)(hi - a),
		               want, off, place, p);
		if (p->built != want)
			p->bad = 1;	/* no memory for the table */
		want &= ~got;
	}
	free(b);
	result(p, r);
	return p->bad ? -1 : 0;
}

int
pu_zst(struct pu *p, int fd, uint64_t want, struct pu_found *r)
{
	size_t ov = around(p), cap = BLOCK + 2 * ov, isz = ZSTD_DStreamInSize();
	size_t off[PU_MAX], n = 0, lo = 0, hi, z = 0, k, l;
	ZSTD_DStream *d = ZSTD_createDStream();
	char *b = malloc(cap + PU_PAD), *ib = malloc(isz), *nb;
	ZSTD_inBuffer in = {ib, 0, 0};
	int eof = 0;
	ssize_t rd;

	begin(p, -1, UINT64_MAX);
	p->bad = !d || !b || !ib || ZSTD_isError(ZSTD_initDStream(d));
	while (!p->bad)
	{
		int cut = 0;	/* the stream is broken: what came is searched */

		while (!cut && !eof && n < cap)
		{
			ZSTD_outBuffer out = {b, cap, n};

			if (in.pos == in.size)
			{
				rd = read(fd, ib, isz);
				if (p->stop || (rd < 0 && errno != EINTR))
					cut = 1;
				else if (rd == 0)
				{
					eof = 1;
					cut = z || !n;	/* cut in a frame, or empty */
				}
				in.size = rd > 0 ? (size_t)rd : 0;
				in.pos = 0;
				if (rd <= 0)
					continue;
			}
			if (ZSTD_isError(z = ZSTD_decompressStream(d, &out, &in)))
				cut = 1;
			n = out.pos;
		}
		memset(b + n, 0, PU_PAD);
		/* whole lines; one longer than the window makes it wider, up to
		** LINEMAX: then its parts, each with what is around them */
		for (hi = n; hi > lo && b[hi - 1] != '\n'; hi--)
			;
		if (eof || cut)
			hi = n;
		else if (hi == lo && cap < LINEMAX)
		{
			if (!(nb = realloc(b, 2 * cap + PU_PAD)))
			{
				p->bad = 1;
				break;
			}
			b = nb;
			cap *= 2;
			continue;
		}
		else if (hi == lo)
			hi = n - ov;
		p->b = b;
		p->bn = n;
		if (eof && !cut)
			p->size = p->base + n;
		(void)pu_match(p, b, n, lo, hi, want, off, place, p);
		if (cut || (lo < hi && p->built != want))
			p->bad = 1;
		if (eof || p->bad)
			break;
		/* a line that goes on: its start, for its time, and ov before hi */
		k = b[hi - 1] == '\n' ? hi : hi - ov;
		for (l = k; l && b[l - 1] != '\n'; l--)
			;
		if (k < hi && (l || !p->mid))
			memcpy(p->start, b + l, p->headn = n - l < sizeof p->start ?
			       n - l : sizeof p->start);
		p->mid = k < hi && (l < k || p->mid);
		memmove(b, b + k, n - k);
		n -= k;
		lo = hi - k;
		p->base += k;
	}
	ZSTD_freeDStream(d);
	free(b);
	free(ib);
	result(p, r);
	return p->bad ? -1 : 0;
}

/* ---- where a conversation worked (#946) ------------------------------- */

/* No cwd in the first FAR bytes: it is not looked for any further */
enum { WHERE = 1 << 16, FAR = 64 << 20 };

/* A Claude's lines that are no message: titles, switches, bookkeeping (those
** xray.c passes over, too). A file of only these has nothing to go back to:
** what is said, done or attached stands in a user, assistant, system or
** attachment line. A prompt that a queue-operation holds was not sent yet. */
static const char *const quiet[] = {
	"queue-operation", "atis-latch", "last-prompt", "mode",
	"permission-mode", "ai-title", "custom-title", "agent-name",
	"api-request", "api-request-blob", "api-request-shape",
	"file-history-snapshot", "file-history-delta", "cost-state",
	"bridge-session", "session-owner", "pr-link", "frame-link", "tools-used",
	"artifact-autoreact-ledger", "artifact-comment-monitor", "summary" };

/* Object o's folder under key: its string, -1 none, -2 there but no use: twice,
** no string, no whole path */
static int
own(const struct json_parser *j, int o, const char *key, char w[PATH_MAX])
{
	int t = field(j, o, key), k;

	if (t >= 0)
		return j->tok[t].kind == JSON_STRING &&
		       dch_json_decode(j, t, w, PATH_MAX) >= 0 && w[0] == '/' &&
		       !strstr(w, "/..") ? t : -2;
	for (k = 0; o >= 0 && k < j->ntok; k++)
		if (j->tok[k].parent == o && is(j, k, key))
			return -2;
	return -1;
}

/* The own folder of the line s[0, n), s[n] ours to change, into cwd: 1; 0 it
** is one that needs none, -1 it has none and may be a message, -2 it is
** broken: no JSON, or what it says is no folder. moved, unless NULL or known:
** its relocatedCwd */
static int
line_cwd(char *s, size_t n, int codex, char cwd[PATH_MAX], char *moved)
{
	struct json_parser j;
	char c = s[n], w[PATH_MAX];
	int t, rc = -2;
	size_t k;

	if (!n)
		return 0;
	s[n] = '\0';
	if (dch_json_parse(&j, s) == 0 && j.len == n)
	{
		t = field(&j, 0, "type");
		rc = -1;
		if (codex && !is(&j, t, "session_meta") && !is(&j, t, "turn_context"))
			rc = 0;
		for (k = 0; !codex && k < sizeof quiet / sizeof *quiet; k++)
			if (is(&j, t, quiet[k]))
				rc = 0;
		if (!codex || rc)
		{
			t = own(&j, codex ? field(&j, 0, "payload") : 0, "cwd", w);
			if (t >= 0)
				strcpy(cwd, w);
			rc = t >= 0 ? 1 : t == -2 ? -2 : rc;
		}
		if (!codex && moved && !moved[0])
		{
			t = own(&j, 0, "relocatedCwd", w);
			if (t >= 0)
				strcpy(moved, w);
			else if (t == -2)
				rc = -2;
		}
	}
	dch_json_free(&j);
	s[n] = c;
	return rc;
}

/* May the line s[0, n) say where a Codex works now? Or is it one cut with the
** next one after it: each starts so, and in a string the quotes are escaped */
static int
turn(const char *s, size_t n)
{
	static const char w[] = "\"turn_context\"", x[] = "\"timestamp\"";
	const char *b = s, *e = s + n;

	for (; (size_t)(e - s) >= sizeof w - 1 &&
	     (s = memchr(s, '"', (size_t)(e - s) - sizeof w + 2)); s++)
		if (!memcmp(s, w, sizeof w - 1) ||
		    (s > b + 1 && s[-1] == '{' && !memcmp(s, x, sizeof x - 1)))
			return 1;
	return 0;
}

/* Is the line s[0, n) cut, or damaged? What is seen without reading it all as
** JSON: a Codex's other lines are many and long */
static int
broken(const char *s, size_t n)
{
	while (n && strchr(" \t\r", s[n - 1]) && s[n - 1])
		n--;
	while (n && strchr(" \t\r", *s) && *s)
		s++, n--;
	return n && (*s != '{' || s[n - 1] != '}' || memchr(s, '\0', n));
}

static void
line_time(const char *s, size_t n, struct pu_where *w)
{
	struct tsf t = {0};

	(void)ts_feed(&t, s, n);
	if (t.done && t.s[0])
		memcpy(w->ts, t.s, sizeof w->ts);
}

/* More room for a line that *b, of *cap bytes and one, does not hold: 0; -1
** it is over LINEMAX, or no memory */
static int
wider(char **b, size_t *cap)
{
	char *nb;

	if (*cap >= LINEMAX || !(nb = realloc(*b, *cap * 4 + 1)))
		return -1;
	*b = nb;
	*cap *= 4;
	return 0;
}

int
pu_where(struct pu *p, int fd, uint64_t size, int codex, struct pu_where *w)
{
	size_t cap = WHERE, n, s, e, k;
	char *b = malloc(cap + 1), *nl;
	int rc = 0, got = 0, last = 0, r;
	uint64_t at, end;

	memset(w, 0, sizeof *w);
	for (at = 0; b && !got && at < size; at += s)
	{
		n = size - at < cap ? (size_t)(size - at) : cap;
		if (p->stop || at >= FAR || get(fd, b, n, at) != (ssize_t)n)
			goto bad;
		for (s = 0; !got && s < n; s = e + 1)
		{
			nl = memchr(b + s, '\n', n - s);
			if (!nl && at + n < size)
				break;
			e = nl ? (size_t)(nl - b) : n;
			if ((r = line_cwd(b + s, e - s, codex, w->first, NULL)) == 1)
				got = 1;
			else if (r)
				rc = -1;
			w->odd |= r == -2;
		}
		if (!s && wider(&b, &cap) < 0)
			goto bad;
	}
	if (!b)
		goto bad;
	if (!got)
	{
		free(b);
		return codex ? -1 : rc;
	}
	strcpy(w->last, w->first);
	for (end = size; end && !last; )
	{
		n = end < cap ? (size_t)end : cap;
		at = end - n;
		if (p->stop || get(fd, b, n, at) != (ssize_t)n)
		{
			w->part = 1;
			break;
		}
		/* its first whole line; the end of the one before is no line */
		nl = at ? memchr(b, '\n', n) : NULL;
		s = nl ? (size_t)(nl - b) + 1 : 0;
		if (at && (!nl || s == n))
		{
			if (!wider(&b, &cap))
				continue;
			w->part = 1;
			break;
		}
		for (e = n; e > s && !(last && w->ts[0]); e = k)
		{
			size_t f = b[e - 1] == '\n' ? e - 1 : e;

			for (k = f; k > s && b[k - 1] != '\n'; k--)
				;
			if (!w->ts[0])
				line_time(b + k, f - k, w);
			if (last)
				continue;
			r = !codex || turn(b + k, f - k)
			    ? line_cwd(b + k, f - k, codex, w->last, w->moved)
			    : broken(b + k, f - k) ? -2 : 0;
			last = r == 1;
			w->odd |= r == -2;
		}
		end = at + s;
	}
	free(b);
	return 1;
bad:
	free(b);
	return -1;
}

int
pu_where_zst(struct pu *p, int fd, struct pu_where *w)
{
	size_t cap = WHERE, isz = ZSTD_DStreamInSize(), n = 0, s, e, z = 0;
	ZSTD_DStream *d = ZSTD_createDStream();
	char *b = malloc(cap + 1), *ib = malloc(isz), *nl;
	ZSTD_inBuffer in = {ib, 0, 0};
	int got = 0, eof = 0, over = 0, odd = 0, r,
	    bad = !d || !b || !ib || ZSTD_isError(ZSTD_initDStream(d));
	ssize_t rd;

	memset(w, 0, sizeof *w);
	while (!bad && !eof)
	{
		ZSTD_outBuffer out = {b, cap, n};

		/* what b had no room for keeps a byte of the input unread */
		if (in.pos == in.size)
		{
			while ((rd = read(fd, ib, isz)) < 0 && errno == EINTR)
				;
			in.size = rd > 0 ? (size_t)rd : 0;
			in.pos = 0;
			eof = !rd;
			bad = rd < 0 || p->stop;
		}
		if (!eof && !bad)
		{
			bad = ZSTD_isError(z = ZSTD_decompressStream(d, &out, &in));
			n = out.pos;
		}
		for (s = 0; s < n; s = e + 1)
		{
			nl = memchr(b + s, '\n', n - s);
			if (!nl && !eof)
				break;
			e = nl ? (size_t)(nl - b) : n;
			if (!over)
				line_time(b + s, e - s, w);
			r = over ? 0 : !got || turn(b + s, e - s)
			    ? line_cwd(b + s, e - s, 1, w->last, NULL)
			    : broken(b + s, e - s) ? -2 : 0;
			if (r == 1 && !got++)
			{
				strcpy(w->first, w->last);
				w->odd = odd;
			}
			/* one between the first and the last says nothing new */
			odd = r != 1 && (odd || r == -2);
			over = 0;
		}
		s = s < n ? s : n;
		memmove(b, b + s, n -= s);
		/* a line with no room is passed over */
		if (n == cap && wider(&b, &cap) < 0)
			over = w->part = 1, n = 0;
	}
	/* broken, cut in a frame, or not read to its end */
	w->part |= bad || z;
	w->odd |= odd;
	ZSTD_freeDStream(d);
	free(ib);
	free(b);
	return got ? 1 : -1;
}
