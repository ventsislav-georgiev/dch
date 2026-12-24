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
*/
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "pathuse.h"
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
		free(p->v), free(p->g);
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

/* Form t, whose bytes s[a, a + l) stand at b[at]: where it starts, or NONE */
static size_t
whole(const struct pat *t, const char *b, size_t n, size_t at, size_t a,
      size_t l)
{
	size_t e = eat(b, n, at + l, t->s + a + l, t->n - a - l), s;

	if (e == NONE || (s = eatback(b, at, t->s, a)) == NONE ||
	    !starts(b, s) || !ends(b, n, e))
		return NONE;
	return s;
}

uint64_t
pu_match(struct pu *p, const char *b, size_t n, size_t lo, size_t hi,
         uint64_t want, size_t *off)
{
	uint64_t got = 0;
	size_t i, s, l, end;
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
			    (s = whole(t, b, n, s, a, l)) == NONE)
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
			    (s = whole(t, b, n, i - 1, t->a, 0)) == NONE ||
			    ((got >> t->f & 1) && off[t->f] >= s))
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

/* The timestamp of the line that holds offset at, "" none; b a buffer */
static int
line_time(struct pu *p, int fd, uint64_t size, uint64_t at, char *b, size_t cap,
          struct pu_hit *h)
{
	struct tsf t = {0};
	uint64_t ls = at;
	size_t n;

	h->ts[0] = '\0';
	while (ls)
	{
		n = ls < cap ? (size_t)ls : cap;
		if (p->stop || get(fd, b, n, ls - n) != (ssize_t)n)
			return -1;
		while (n && b[n - 1] != '\n')
			n--, ls--;
		if (n)
			break;
	}
	for (; ls < size; ls += n)
	{
		n = size - ls < cap ? (size_t)(size - ls) : cap;
		if (p->stop || get(fd, b, n, ls) != (ssize_t)n)
			return -1;
		if (ts_feed(&t, b, n))
			break;
	}
	if (t.done)
		memcpy(h->ts, t.s, sizeof h->ts);
	return 0;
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
pu_file(struct pu *p, int fd, uint64_t size, uint64_t want, uint64_t *found,
        struct pu_hit *hit)
{
	size_t ov = around(p), off[PU_MAX];
	char *b = malloc(BLOCK + 2 * ov + PU_PAD), *lb = NULL;
	uint64_t hi = size, lo, a, e, got;
	int f, rc = b ? 0 : -1;

	*found = 0;
	/* read backward, the system does not read ahead by itself */
	pu_ahead(fd, size, 0);
	for (; !rc && hi && want; hi = lo)
	{
		lo = hi > BLOCK ? hi - BLOCK : 0;
		if (lo > AHEAD - BLOCK)
			advise(fd, lo > AHEAD ? lo - AHEAD : 0, BLOCK);
		a = lo > ov ? lo - ov : 0;
		e = size - hi > ov ? hi + ov : size;
		if (p->stop || get(fd, b, (size_t)(e - a), a) != (ssize_t)(e - a))
		{
			rc = -1;
			break;
		}
		memset(b + (e - a), 0, PU_PAD);
		got = pu_match(p, b, (size_t)(e - a), (size_t)(lo - a),
		               (size_t)(hi - a), want, off);
		if (p->built != want)
			rc = -1;	/* no memory for the table */
		if (got && !lb && !(lb = malloc(1 << 16)))
			rc = -1;
		for (f = 0; !rc && f < PU_MAX; f++)
			if (got >> f & 1)
				rc = line_time(p, fd, size, a + off[f], lb, 1 << 16,
				               &hit[f]);
		if (!rc)
			*found |= got;
		want &= ~got;
	}
	free(b);
	free(lb);
	return rc;
}

int
pu_zst(struct pu *p, int fd, uint64_t want, uint64_t *found,
       struct pu_hit *hit)
{
	size_t ov = around(p), cap = BLOCK + 2 * ov, isz = ZSTD_DStreamInSize();
	size_t off[PU_MAX], n = 0, lo = 0, hi, r = 0, k, l;
	ZSTD_DStream *z = ZSTD_createDStream();
	char *b = malloc(cap + PU_PAD), *ib = malloc(isz);
	/* the start of the line b[0] is on: Codex writes "timestamp" first */
	char head[256];
	size_t headn = 0;
	ZSTD_inBuffer in = {ib, 0, 0};
	uint64_t got;
	int f, eof = 0, bad = !z || !b || !ib || ZSTD_isError(ZSTD_initDStream(z));
	ssize_t rd;

	*found = 0;
	while (!bad)
	{
		while (!bad && !eof && n < cap)
		{
			ZSTD_outBuffer out = {b, cap, n};

			if (in.pos == in.size)
			{
				rd = read(fd, ib, isz);
				if (p->stop || (rd < 0 && errno != EINTR))
					bad = 1;
				else if (rd == 0)
				{
					eof = 1;
					bad = r || !n;	/* cut in a frame, or empty */
				}
				in.size = rd > 0 ? (size_t)rd : 0;
				in.pos = 0;
				if (rd <= 0)
					continue;
			}
			if (ZSTD_isError(r = ZSTD_decompressStream(z, &out, &in)))
				bad = 1;
			n = out.pos;
		}
		memset(b + n, 0, PU_PAD);
		hi = eof || bad ? n : n - ov;
		got = pu_match(p, b, n, lo, hi, want, off);
		if (lo < hi && p->built != want)
			bad = 1;
		*found |= got;
		for (f = 0; f < PU_MAX; f++)
			if (got >> f & 1)
			{
				struct tsf t = {0};

				for (k = off[f]; k && b[k - 1] != '\n'; k--)
					;
				if (k || !headn)
					(void)ts_feed(&t, b + k, n - k);
				else
					(void)ts_feed(&t, head, headn);
				memcpy(hit[f].ts, t.done ? t.s : "", t.done ?
				       sizeof t.s : 1);
			}
		if (eof || bad)
			break;
		/* keep what the next names' starts may need, ov before hi */
		k = hi - ov;
		for (l = k; l && b[l - 1] != '\n'; l--)
			;
		if (l || !headn)
			memcpy(head, b + l, headn = n - l < sizeof head ? n - l
			                            : sizeof head);
		memmove(b, b + k, n - k);
		n -= k;
		lo = hi - k;
	}
	ZSTD_freeDStream(z);
	free(b);
	free(ib);
	return bad ? -1 : 0;
}
