/*
 * xray.c - the X-ray engine's one-shot half (#120, XR1b). See xray.h.
 *
 * Claude chapters follow Prosper's TranscriptDecoder, TranscriptAssembler and
 * TranscriptVerbosity.turns() rule for rule (spec 5.3, 9.3 parity): the same
 * key aliases, the same hidden noise, the same prompt/step/image split, the
 * same tool pairing (256 open calls) and sidechain threads. Only what decides
 * a chapter's start, kind, title, offset and error is kept; block bodies are
 * never built, except one chapter's entries for --chapter (#156), clipped.
 */
#include <config.h>

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <spawn.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "bridge.h"
#include "ring.h"
#include "xray.h"

void dch_trace(const char *fmt, ...)
#if defined(__GNUC__) || defined(__clang__)
	__attribute__((format(printf, 1, 2)))
#endif
	;

unsigned long xr_seam_opened, xr_seam_refused;
struct xr_limits xr_lim = {XR_HEAD_RANGE, XR_TAIL_RANGE, XR_CHUNK, XR_LINE_MAX,
                           XR_OUT_MAX, XR_FILES, XR_BYTES, XR_WALL_MS,
                           XR_CWD_BACK};
int xr_noclock;
int xr_noskip;
unsigned long xr_skipped;

/* ---- UTF-8 and Unicode classes ----------------------------------------- */

/* The scalar at s (n > 0 bytes left); invalid bytes are one U+FFFD each. */
static uint32_t
u8_next(const unsigned char *s, size_t n, size_t *adv)
{
	size_t l = dch_utf8_len(s, n);
	uint32_t c;

	if (!l)
	{
		*adv = 1;
		return 0xfffd;
	}
	*adv = l;
	if (l == 1)
		return s[0];
	c = s[0] & (l == 2 ? 0x1f : l == 3 ? 0x0f : 0x07);
	for (size_t k = 1; k < l; k++)
		c = c << 6 | (s[k] & 0x3f);
	return c;
}

/* Bytes of a continuation scalar at s (a combining mark U+0300-036F, ZWJ,
** VS16, a skin tone), else 0: a cut never starts on one (#488). */
size_t
xr_u8_cont(const char *s, size_t n)
{
	size_t a;
	uint32_t c;

	if (!n)
		return 0;
	c = u8_next((const unsigned char *)s, n, &a);
	return (c >= 0x300 && c <= 0x36f) || c == 0x200d ||
	       (c >= 0xfe00 && c <= 0xfe0f) ||
	       (c >= 0x1ab0 && c <= 0x1aff) || (c >= 0x1dc0 && c <= 0x1dff) ||
	       (c >= 0x20d0 && c <= 0x20ff) || (c >= 0xfe20 && c <= 0xfe2f) ||
	       (c >= 0x1f3fb && c <= 0x1f3ff) ? a : 0;
}

static int
xr_ri(const char *p)
{
	return !memcmp(p, "\xf0\x9f\x87", 3) && (unsigned char)p[3] >= 0xa6 &&
	       (unsigned char)p[3] <= 0xbf;
}

/* 4 when the regional indicator at l+lo (before l+s) is the second of a
** pair: an odd run of them precedes it, so a cut there would re-pair the
** flags (#495); else 0 */
size_t
xr_ri2(const char *l, size_t lo, size_t s)
{
	size_t i = lo;
	int odd = 0;

	if (lo + 4 > s || !xr_ri(l + lo))
		return 0;
	for (; i >= 4 && xr_ri(l + i - 4); i -= 4)
		odd ^= 1;
	return odd ? 4 : 0;
}

static size_t
u8_put(char *o, uint32_t c)
{
	if (c < 0x80)
		return (void)(o[0] = (char)c), 1;
	if (c < 0x800)
	{
		o[0] = (char)(0xc0 | c >> 6);
		o[1] = (char)(0x80 | (c & 63));
		return 2;
	}
	if (c < 0x10000)
	{
		o[0] = (char)(0xe0 | c >> 12);
		o[1] = (char)(0x80 | (c >> 6 & 63));
		o[2] = (char)(0x80 | (c & 63));
		return 3;
	}
	o[0] = (char)(0xf0 | c >> 18);
	o[1] = (char)(0x80 | (c >> 12 & 63));
	o[2] = (char)(0x80 | (c >> 6 & 63));
	o[3] = (char)(0x80 | (c & 63));
	return 4;
}

/* Unicode White_Space: Swift's Character.isWhitespace and Foundation's
** .whitespacesAndNewlines agree on it. */
static int
u_space(uint32_t c)
{
	return (c >= 0x09 && c <= 0x0d) || c == 0x20 || c == 0x85 ||
	       c == 0xa0 || c == 0x1680 || (c >= 0x2000 && c <= 0x200a) ||
	       c == 0x2028 || c == 0x2029 || c == 0x202f || c == 0x205f ||
	       c == 0x3000;
}

/* Character.isNewline */
static int
u_newline(uint32_t c)
{
	return (c >= 0x0a && c <= 0x0d) || c == 0x85 || c == 0x2028 ||
	       c == 0x2029;
}

static int
blank(const char *s, size_t n)
{
	size_t i, a;

	for (i = 0; i < n; i += a)
		if (!u_space(u8_next((const unsigned char *)s + i, n - i, &a)))
			return 0;
	return 1;
}

static size_t
scalars(const char *s, size_t n)
{
	size_t i, a, k = 0;

	for (i = 0; i < n; i += a, k++)
		(void)u8_next((const unsigned char *)s + i, n - i, &a);
	return k;
}

/* Trim White_Space from both ends of s[0..*n): the new start. */
static const char *
trim(const char *s, size_t *n)
{
	size_t i = 0, a, e = *n, last = 0;

	while (i < *n && u_space(u8_next((const unsigned char *)s + i, *n - i,
	                                 &a)))
		i += a;
	for (size_t j = i; j < e; j += a)
		if (!u_space(u8_next((const unsigned char *)s + j, e - j, &a)))
			last = j + a;
	*n = last > i ? last - i : 0;
	return s + i;
}

#define XR_WHOLE ((size_t)1 << (sizeof(size_t) * 8 - 1))

/* n | XR_WHOLE: the whole text, newlines collapsed too (a slash command's
** "/name args"); else the first line holding a non-blank scalar. */
void
xr_title(const char *s, size_t n, char *out, size_t outsz)
{
	const unsigned char *u = (const unsigned char *)s;
	size_t i, a, o = 0, k = 0, ls = 0, le;
	int gap = 0, found = 0;
	uint32_t c;

	if (outsz < XR_TITLE_MAX * 4 + 1)
	{
		if (outsz)
			out[0] = '\0';
		return;
	}
	if (n & XR_WHOLE)
	{
		n &= ~XR_WHOLE;
		le = n;
		found = 1;
	}
	else
		for (i = 0, le = n; i <= n; i += a)
		{
			if (i == n)
			{
				c = '\n';
				a = 1;
			}
			else
				c = u8_next(u + i, n - i, &a);
			if (!u_newline(c))
				continue;
			if (!blank(s + ls, i - ls))
			{
				le = i;
				found = 1;
				break;
			}
			ls = i + a;
		}
	if (!found)
		ls = le = 0;
	for (i = ls; i < le && k < XR_TITLE_MAX; i += a)
	{
		c = u8_next(u + i, le - i, &a);
		if (u_space(c))
		{
			gap = 1;
			continue;
		}
		if (gap && o)
		{
			out[o++] = ' ';
			if (++k == XR_TITLE_MAX)
				break;
		}
		gap = 0;
		o += u8_put(out + o, c ? c : 0xfffd);
		k++;
	}
	if (k == XR_TITLE_MAX)
	{
		/* the cap must not end on a ZWJ (nor a selector after it) */
		if (o >= 3 && !memcmp(out + o - 3, "\xef\xb8", 2) &&
		    (unsigned char)out[o - 1] >= 0x80 &&
		    (unsigned char)out[o - 1] <= 0x8f &&
		    o >= 6 && !memcmp(out + o - 6, "\xe2\x80\x8d", 3))
			o -= 3;
		if (o >= 3 && !memcmp(out + o - 3, "\xe2\x80\x8d", 3))
			o -= 3;
	}
	out[o] = '\0';
}

/* ---- refs: the grammar (v2.1 2.2-2.5; #135, XR2a) ---------------------- */

#include "xray_uni.h"

const char *const xr_shape_name[] = { "ticket", "issue", "pull", "commit",
                                      "file", "url", "term" };

#define A_DIG(c) ((c) >= '0' && (c) <= '9')
#define A_UP(c) ((c) >= 'A' && (c) <= 'Z')
#define A_LO(c) ((c) >= 'a' && (c) <= 'z')
#define A_AL(c) (A_UP(c) || A_LO(c))
#define A_ALNUM(c) (A_AL(c) || A_DIG(c))
#define A_HEX(c) (A_DIG(c) || ((c) >= 'a' && (c) <= 'f'))

/* \p{L}, \p{N} or '_': the boundary class, (?<![\p{L}\p{N}_]) and
** (?![\p{L}\p{N}_]) (v2.1 2.2; QA F1.4: `#831é` is no `#831`). */
static int
u_word(uint32_t c)
{
	size_t lo = 0, hi = sizeof xr_uni_ln / sizeof xr_uni_ln[0];

	if (c < 0x80)
		return A_ALNUM(c) || c == '_';
	while (lo < hi)
	{
		size_t mid = (lo + hi) / 2;

		if (c < xr_uni_ln[mid][0])
			hi = mid;
		else if (c > xr_uni_ln[mid][1])
			lo = mid + 1;
		else
			return 1;
	}
	return 0;
}

/* The scalar ending at i (0 at the start); U+FFFD when the bytes before i
** are no whole scalar. */
static uint32_t
prev_scalar(const char *s, size_t i)
{
	size_t k, a;
	uint32_t c;

	if (!i)
		return 0;
	k = i - 1;
	while (k > 0 && i - k < 4 && ((unsigned char)s[k] & 0xc0) == 0x80)
		k--;
	c = u8_next((const unsigned char *)s + k, i - k, &a);
	return k + a == i ? c : 0xfffd;
}

static int
after_ok(const char *s, size_t n, size_t e)
{
	size_t a;

	return e >= n || !u_word(u8_next((const unsigned char *)s + e, n - e, &a));
}

/* The first `cap` scalars of s[0..n): their byte length (R3: scalars, never
** bytes or graphemes). */
static size_t
clip(const char *s, size_t n, size_t cap)
{
	size_t i = 0, a, k = 0;

	while (i < n && k < cap)
	{
		(void)u8_next((const unsigned char *)s + i, n - i, &a);
		i += a;
		k++;
	}
	return i;
}

enum { RU = 1, RR = 2, RF = 4, RT = 8, Rr = 16, RS = 32, RH = 64, RW = 128 };
#define R_PROSE (RU | RR | RF | RT | Rr | RS | RH)
#define R_CODE (RU | RR | RF | RS)		/* tool fields, code spans */
#define R_ANCHOR (RR | RT | Rr | RH)		/* definition anchors (2.4) */
#define R_D3 (RU | RR | RT | Rr | RH)		/* D3: no file, no commit */

static int
span_key(struct xr_span *sp, int shape, const char *t, size_t tl, int lower)
{
	size_t pl = strlen(xr_shape_name[shape]), k;

	if (!tl || tl > XR_KEY_MAX)
		return 0;
	memcpy(sp->key, xr_shape_name[shape], pl);
	sp->key[pl] = ':';
	for (k = 0; k < tl; k++)
		sp->key[pl + 1 + k] = lower && A_UP((unsigned char)t[k])
		                      ? (char)(t[k] + 32) : t[k];
	sp->key[pl + 1 + tl] = '\0';
	sp->shape = shape;
	return 1;
}

const char *
xr_span_text(const struct xr_span *sp)
{
	return sp->key + strlen(xr_shape_name[sp->shape]) + 1;
}

/* A GitHub owner or repo name: [A-Za-z0-9._-], not "." or "..". */
static int
gh_name(const char *s, size_t n, size_t max)
{
	size_t k;

	if (!n || n > max || (n == 1 && s[0] == '.') ||
	    (n == 2 && s[0] == '.' && s[1] == '.'))
		return 0;
	for (k = 0; k < n; k++)
		if (!A_ALNUM((unsigned char)s[k]) && s[k] != '-' && s[k] != '_' &&
		    s[k] != '.')
			return 0;
	return 1;
}

/* U's kind (v2.1 2.3), validated like DchSessionMeta.PR.pullURL: exactly
** https://github.com/<o>/<r>/(pull|issues)/<1-9 digits> is a pull,
** .../commit/<7-40 lowercase hex> a commit; anything else a url. */
static void
url_kind(const char *s, size_t n, struct xr_span *sp)
{
	static const char gh[] = "https://github.com/";
	const char *p[4];
	size_t pl[4], k, j = sizeof gh - 1, np = 0, d;
	char t[200];

	if (n > j && !memcmp(s, gh, j))
	{
		while (np < 4)
		{
			p[np] = s + j;
			for (k = j; k < n && s[k] != '/'; k++)
				;
			pl[np++] = k - j;
			if (k >= n)
				break;
			j = k + 1;
		}
		if (np == 4 && p[3] + pl[3] == s + n && gh_name(p[0], pl[0], 39) &&
		    gh_name(p[1], pl[1], 100))
		{
			for (d = 0; d < pl[3] && A_DIG((unsigned char)p[3][d]); d++)
				;
			if (((pl[2] == 4 && !memcmp(p[2], "pull", 4)) ||
			     (pl[2] == 6 && !memcmp(p[2], "issues", 6))) &&
			    d == pl[3] && d >= 1 && d <= 9)
			{
				k = (size_t)snprintf(t, sizeof t, "%.*s/%.*s#%.*s",
				                     (int)pl[0], p[0], (int)pl[1], p[1],
				                     (int)pl[3], p[3]);
				(void)span_key(sp, XR_PULL, t, k, 1);
				return;
			}
			for (d = 0; d < pl[3] && A_HEX((unsigned char)p[3][d]); d++)
				;
			if (pl[2] == 6 && !memcmp(p[2], "commit", 6) && d == pl[3] &&
			    d >= 7 && d <= 40)
			{
				(void)span_key(sp, XR_COMMIT, p[3], 7, 0);
				memcpy(sp->full, p[3], d);
				sp->full[d] = '\0';
				return;
			}
		}
	}
	(void)span_key(sp, XR_URL, s, n, 0);
}

/* #515: URL text u as a fetch matches it, into o[XR_KEY_MAX + 1]: scheme
** and host lower-cased, no fragment, a trailing slash none. *host: the
** host's offset in o (past any user info), its length the return. */
static size_t
url_norm(const char *u, char *o, size_t *host)
{
	size_t n = strcspn(u, "#"), k, h, a;
	const char *p = strstr(u, "://");

	if (n > XR_KEY_MAX)
		n = XR_KEY_MAX;
	h = p && (size_t)(p - u) < n ? (size_t)(p - u) + 3 : 0;
	a = h + strcspn(u + h, "/?#");
	if (a > n)
		a = n;
	for (k = 0; k < n; k++)
		o[k] = k < a && A_UP((unsigned char)u[k]) ? (char)(u[k] + 32) : u[k];
	if (n && o[n - 1] == '/' && !memchr(o, '?', n))	/* the path's, not the query's */
		n--;
	o[n] = '\0';
	for (*host = h, k = h; k < a; k++)
		if (o[k] == '@')
			*host = k + 1;
	return a > *host ? a - *host : 0;
}

/* U: http(s)://, then anything but space, controls and <>"'`{}|\^; a
** trailing .,;:!? and an unbalanced ) or ] trimmed. */
static size_t
r_url(const char *s, size_t n, size_t i, struct xr_span *sp)
{
	size_t j, e, k, a;
	int o, c;

	sp->full[0] = '\0';	/* inline_run calls this directly (#147) */
	if (n - i >= 8 && !strncasecmp(s + i, "https://", 8))
		j = i + 8;
	else if (n - i >= 7 && !strncasecmp(s + i, "http://", 7))
		j = i + 7;
	else
		return 0;
	for (e = j; e < n; e += a)
	{
		unsigned char b = (unsigned char)s[e];
		uint32_t u;

		if (e - i > XR_KEY_MAX)
			return 0;
		if (b < 0x80)
		{
			if (b <= 0x20 || b == 0x7f || strchr("<>\"'`{}|\\^", b))
				break;
			a = 1;
			continue;
		}
		u = u8_next((const unsigned char *)s + e, n - e, &a);
		if (u_space(u) || u == 0xfffd || u < 0xa0 || u == 0x200b ||
		    (u >= 0x200e && u <= 0x200f) || (u >= 0x202a && u <= 0x202e) ||
		    (u >= 0x2066 && u <= 0x2069))
			break;
	}
	for (;;)
	{
		if (e > j && strchr(".,;:!?", s[e - 1]))
		{
			e--;
			continue;
		}
		if (e > j && (s[e - 1] == ')' || s[e - 1] == ']'))
		{
			char cl = s[e - 1], op = cl == ')' ? '(' : '[';

			for (k = i, o = c = 0; k < e; k++)
				o += s[k] == op, c += s[k] == cl;
			if (c > o)
			{
				e--;
				continue;
			}
		}
		break;
	}
	if (e == j || e - i > XR_KEY_MAX || !A_ALNUM((unsigned char)s[j]) ||
	    !after_ok(s, n, e))
		return 0;
	url_kind(s + i, e - i, sp);
	return e;
}

/* r's stoplist (v3.2.2 Q3), case-insensitive: glue words and standards. */
static int
r_stop(const char *s, size_t k)
{
	static const char *const stop[] = {
		"issue", "issues", "pull", "pulls", "item", "items", "step",
		"steps", "page", "pages", "line", "lines", "test", "tests", "case",
		"cases", "task", "tasks", "note", "notes", "part", "parts", "entry",
		"round", "phase", "build", "ticket", "number", "version", "link",
		"repo", "pkcs",
	};
	size_t m;

	for (m = 0; m < sizeof stop / sizeof stop[0]; m++)
		if (strlen(stop[m]) == k && !strncasecmp(stop[m], s, k))
			return 1;
	return 0;
}

/* R (owner) and r (no owner): {repo}#{n}. r's repo (v3.2.2 Q3): 3+ chars,
** a letter first, a letter or digit last, not in the stoplist. */
static size_t
r_repo(const char *s, size_t n, size_t i, uint32_t prev, int owner,
       struct xr_span *sp)
{
	size_t j = i, k, d;

	/* both forms: not after \w (the caller's boundary) or / . - */
	if (prev == '/' || prev == '.' || prev == '-')
		return 0;
	if (owner)
	{
		for (k = 0; j < n && k < 40 && (A_ALNUM((unsigned char)s[j]) ||
		                                s[j] == '-'); j++)
			k++;
		if (k < 1 || k > 39 || j >= n || s[j] != '/')
			return 0;
		j++;
	}
	else if (!A_AL((unsigned char)s[i]))
		return 0;
	for (k = 0; j < n && k <= 100 && (A_ALNUM((unsigned char)s[j]) ||
	                                  s[j] == '_' || s[j] == '.' ||
	                                  s[j] == '-'); j++)
		k++;
	if (k < 1 || k > 100 || j >= n || s[j] != '#' ||
	    (!owner && (k < 3 || !A_ALNUM((unsigned char)s[j - 1]) ||
	                r_stop(s + i, k))))
		return 0;
	for (d = 0, j++; j < n && d < 8 && A_DIG((unsigned char)s[j]); j++)
		d++;
	if (d < 1 || d > 7 || !after_ok(s, n, j) ||
	    !span_key(sp, owner ? XR_PULL : XR_ISSUE, s + i, j - i, 1))
		return 0;
	return j;
}

static int
path_c(unsigned char c)
{
	return A_ALNUM(c) || c == '_' || c == '.' || c == '-' || c == '/' ||
	       c == '~' || c == '+' || c == '@';
}

/* :line, :line:col (col 0: without) or #L<line>; the end, 0 for none. */
static size_t
line_sfx(const char *s, size_t n, size_t e, int col)
{
	size_t j = e, d, k;

	if (j < n && s[j] == ':')
	{
		for (d = 0, j++; j < n && d < 8 && A_DIG((unsigned char)s[j]); j++)
			d++;
		if (d < 1 || d > 7)
			return 0;
		if (col && j + 1 < n && s[j] == ':' && A_DIG((unsigned char)s[j + 1]))
		{
			for (d = 0, k = j + 1; k < n && d < 8 &&
			     A_DIG((unsigned char)s[k]); k++)
				d++;
			if (d <= 7)
				j = k;
		}
		return j;
	}
	if (j + 2 < n && s[j] == '#' && s[j + 1] == 'L' &&
	    A_DIG((unsigned char)s[j + 2]))
	{
		for (d = 0, j += 2; j < n && d < 8 && A_DIG((unsigned char)s[j]); j++)
			d++;
		return d <= 7 ? j : 0;
	}
	return 0;
}

/* Lexically absolute (2.5): "." and ".." and "//" folded, a relative path
** joined to cwd when that is absolute; "~/" kept, ".." at "~" dropped (Q4).
** 0 when it does not fit, or for "~user": no path (Q4). */
static size_t
path_norm(const char *p, size_t pl, const char *cwd, char *out, size_t outsz)
{
	char src[XR_PATH_MAX + XR_KEY_MAX + 4];
	size_t sl, k, cs, o = 0, nst = 0, st[XR_PATH_MAX / 2 + XR_KEY_MAX / 2 + 4];
	int root = p[0] == '/' ? 1 : p[0] == '~' ? 2 : 0;

	if (root == 2 && pl > 1 && p[1] != '/')
		return 0;

	if (!root && cwd && cwd[0] == '/' && strlen(cwd) <= XR_PATH_MAX)
	{
		sl = (size_t)snprintf(src, sizeof src, "%s/%.*s", cwd, (int)pl, p);
		root = 1;
	}
	else
		sl = (size_t)snprintf(src, sizeof src, "%.*s",
		                      (int)(pl - (root == 2)), p + (root == 2));
	if (sl >= sizeof src)
		return 0;
	for (k = 0; k <= sl; k = cs + 1)
	{
		size_t cl;

		for (cs = k; cs < sl && src[cs] != '/'; cs++)
			;
		cl = cs - k;
		if (!cl || (cl == 1 && src[k] == '.'))
			continue;
		if (cl == 2 && src[k] == '.' && src[k + 1] == '.')
		{
			if (nst && !(src[st[nst - 1]] == '.' &&
			             src[st[nst - 1] + 1] == '.' &&
			             (st[nst - 1] + 2 == sl ||
			              src[st[nst - 1] + 2] == '/')))
			{
				nst--;
				continue;
			}
			if (root)
				continue;	/* above the root: stays there */
		}
		st[nst++] = k;
	}
	if (root == 2)
		out[o++] = '~';
	for (k = 0; k < nst; k++)
	{
		size_t cl = strcspn(src + st[k], "/");

		if (o + cl + 2 >= outsz)
			return 0;
		if (root || k)
			out[o++] = '/';
		memcpy(out + o, src + st[k], cl);
		o += cl;
	}
	if (!o)
		out[o++] = root == 1 ? '/' : '.';
	out[o] = '\0';
	return o;
}

/* F: {path}, its line optional in prose and required in code and for a
** bare Name.ext. Not 1/2, and/or, 2026/11/09, Node.js, e.g., v1.2.3. */
static size_t
r_path(const char *s, size_t n, size_t i, uint32_t prev, int code,
       const char *cwd, struct xr_span *sp)
{
	size_t j = i, e, k, ls = 0, comps = 0, x, a, sfx, pl;
	unsigned char c = (unsigned char)s[i];
	int ext = 0, bare;
	char norm[XR_KEY_MAX + 1];

	if (prev == '/' || prev == '.' || prev == '-' || prev == '~' ||
	    prev == '+' || prev == '@' || c == '-' || c == '+' || c == '@' ||
	    (c == '~' && (i + 1 >= n || s[i + 1] != '/')))
		return 0;
	while (j < n)
	{
		unsigned char b = (unsigned char)s[j];

		if (j - i > XR_KEY_MAX)
			return 0;
		if (b < 0x80)
		{
			if (!path_c(b))
				break;
			j++;
		}
		else if (u_word(u8_next((const unsigned char *)s + j, n - j, &a)))
			j += a;
		else
			break;
	}
	for (e = j; e > i && s[e - 1] == '.'; e--)
		;
	if (e == i)
		return 0;
	bare = 1;
	ls = i;		/* the last component's start */
	for (k = x = i; k <= e; k++)
		if (k == e || s[k] == '/')
		{
			comps += k > x;
			if (k < e)
			{
				bare = 0;
				ls = k + 1;
			}
			x = k + 1;
		}
	comps -= s[i] == '~';	/* "~" names no part */
	/* the extension: 1-10 alnum after the last component's last dot, from
	** a letter, with a name before it */
	for (x = e; x > ls && s[x - 1] != '.'; x--)
		;
	if (x > ls + 1 && e - x >= 1 && e - x <= 10 && A_AL((unsigned char)s[x]))
	{
		ext = 1;
		for (k = x; k < e; k++)
			if (!A_ALNUM((unsigned char)s[k]))
				ext = 0;
	}
	/* bare or relative: an extension; absolute or ~/: that or 2 parts */
	if ((bare || !(s[i] == '/' || s[i] == '~')) ? !ext : (!ext && comps < 2))
		return 0;
	sfx = e == j ? line_sfx(s, n, e, 1) : 0;
	if (sfx && !after_ok(s, n, sfx))
		sfx = line_sfx(s, n, e, 0);
	if (sfx && !after_ok(s, n, sfx))
		sfx = 0;
	if (!sfx && (code || bare || !after_ok(s, n, e)))
		return 0;
	if (!(pl = path_norm(s + i, e - i, cwd, norm, sizeof norm)) ||
	    !span_key(sp, XR_FILE, norm, pl, 0))
		return 0;
	return sfx ? sfx : e;
}

static const char *const t_stop[] = {
	"UTF", "ISO", "SHA", "MD", "RFC", "CVE", "TLS", "SSL", "HTTP", "IPV",
	"AES", "RSA", "GPT", "PEP", "ES", "ECMA", "WCAG", "ARM", "X86", "COVID",
	"PM", "AM", 0
};

/* T: {KEY}-{n}, KEY [A-Z][A-Z0-9]{1,9} past the stoplist, n 1-6 digits. */
static size_t
r_ticket(const char *s, size_t n, size_t i, struct xr_span *sp)
{
	size_t j = i + 1, d, k;

	if (!A_UP((unsigned char)s[i]))
		return 0;
	while (j < n && j - i < 11 && (A_UP((unsigned char)s[j]) ||
	                               A_DIG((unsigned char)s[j])))
		j++;
	if (j - i < 2 || j - i > 10 || j >= n || s[j] != '-')
		return 0;
	for (k = 0; t_stop[k]; k++)
		if (strlen(t_stop[k]) == j - i && !memcmp(t_stop[k], s + i, j - i))
			return 0;
	for (d = 0, j++; j < n && d < 7 && A_DIG((unsigned char)s[j]); j++)
		d++;
	if (d < 1 || d > 6 || !after_ok(s, n, j) ||
	    !span_key(sp, XR_TICKET, s + i, j - i, 0))
		return 0;
	return j;
}

/* S: 7-40 lowercase hex, a letter and a digit; not after # 0x -, not before
** - or \w. */
static size_t
r_sha(const char *s, size_t n, size_t i, uint32_t prev, struct xr_span *sp)
{
	size_t j = i;
	int let = 0, dig = 0;

	if (prev == '#' || prev == '-')
		return 0;
	for (; j < n && j - i <= 40 && A_HEX((unsigned char)s[j]); j++)
		if (A_DIG((unsigned char)s[j]))
			dig = 1;
		else
			let = 1;
	if (j - i < 7 || j - i > 40 || !let || !dig ||
	    (j < n && s[j] == '-') || !after_ok(s, n, j) ||
	    !span_key(sp, XR_COMMIT, s + i, 7, 0))
		return 0;
	memcpy(sp->full, s + i, j - i);
	sp->full[j - i] = '\0';
	return j;
}

/* H: #{n}, n 2-6 digits; not after \w & # /, not before \w -. */
static size_t
r_hash(const char *s, size_t n, size_t i, uint32_t prev, struct xr_span *sp)
{
	size_t j = i + 1, d;

	if (s[i] != '#' || prev == '&' || prev == '#' || prev == '/')
		return 0;
	for (d = 0; j < n && d < 7 && A_DIG((unsigned char)s[j]); j++)
		d++;
	if (d < 2 || d > 6 || (j < n && s[j] == '-') || !after_ok(s, n, j) ||
	    !span_key(sp, XR_ISSUE, s + i, j - i, 0))
		return 0;
	return j;
}

/* W (#458): a CONST_CASE or snake_case identifier of 2+ parts and 4-64
** bytes (ERR_LEDGER_SKEW, test_retry_timeout); never a path's or an email's
** part: not after / . - @, not before / @ or .x (a name.ext). */
static size_t
r_term(const char *s, size_t n, size_t i, uint32_t prev, struct xr_span *sp)
{
	size_t j;
	int up = 0, lo = 0, parts = 1;

	if (!A_AL((unsigned char)s[i]) || prev == '/' || prev == '.' ||
	    prev == '-' || prev == '@')
		return 0;
	for (j = i; j < n && j - i <= 64 && (A_ALNUM((unsigned char)s[j]) ||
	                                      s[j] == '_'); j++)
		if (s[j] == '_')
		{
			if (s[j - 1] == '_')
				return 0;
			parts++;
		}
		else
		{
			up |= A_UP((unsigned char)s[j]);
			lo |= A_LO((unsigned char)s[j]);
		}
	if (s[j - 1] == '_' || parts < 2 || j - i < 4 || j - i > 64 ||
	    (up && lo) || !after_ok(s, n, j) ||
	    (j < n && (s[j] == '/' || s[j] == '@' ||
	               (s[j] == '.' && j + 1 < n &&
	                A_ALNUM((unsigned char)s[j + 1])))) ||
	    !span_key(sp, XR_TERM, s + i, j - i, 0))
		return 0;
	return j;
}

static size_t try_rules(const char *s, size_t n, size_t i, uint32_t prev,
                        int rules, int code, const char *cwd,
                        struct xr_span *sp);

/* #460: i opens a sentence, a line, a list item, a heading, a quote or a
** table cell: past blanks, quotes, brackets and emphasis there is the text's
** start, a line break or . ! ? : ; |, or only a bullet back to the line's
** start. */
static int
sent_start(const char *s, size_t i)
{
	size_t k = i;

	while (k && s[k - 1] && strchr(" \t*_\"'([", s[k - 1]))
		k--;
	if (!k || strchr("\n\r.!?:;|", s[k - 1]))
		return 1;
	if (!strchr("-+>#)", s[k - 1]))
		return 0;
	while (k && s[k - 1] && strchr(" \t-+*>#.)0123456789", s[k - 1]))
		k--;
	return !k || s[k - 1] == '\n' || s[k - 1] == '\r';
}

/* s[a, b) is one of the words in v, case-insensitive */
static int
word_in(const char *const *v, const char *s, size_t a, size_t b, int icase)
{
	for (; *v; v++)
		if (strlen(*v) == b - a &&
		    !(icase ? strncasecmp(*v, s + a, b - a)
		            : strncmp(*v, s + a, b - a)))
			return 1;
	return 0;
}

/* N (#460): a capitalised word of 3-32 ASCII letters, its second lowercase
** (an acronym, API JSON PR CI HTTP PRs, never is), not at a sentence start,
** not part of an identifier, path, call, label, count or Title Case run,
** not in the stoplist (an -ing or -ed word: ix_shown, #628). */
static size_t
r_name(const char *s, size_t n, size_t i, uint32_t prev, struct xr_span *sp)
{
	/* capitalised mid-line though no name: words after a sentence break the
	** scan cannot see, days and months, pronouns, keys and UI words, booleans */
	static const char *const stop[] = {
		"The", "This", "That", "These", "Those", "Then", "There", "Here",
		"When", "What", "Why", "How", "Where", "Which", "Who", "And", "But",
		"For", "Not", "Yes", "Also", "Note", "See", "Now", "Its", "Our",
		"You", "Your", "She", "Her", "His", "They", "Their", "Some", "All",
		"Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday",
		"Sunday", "January", "February", "March", "April", "May", "June",
		"July", "August", "September", "October", "November", "December",
		"Enter", "Return", "Tab", "Esc", "Escape", "Ctrl", "Control",
		"Shift", "Cmd", "Command", "Alt", "Option", "Space", "Backspace",
		"Delete", "Home", "End", "Left", "Right", "Down",
		"True", "False", "None", "Null", "Next", "New", "MiB", "KiB",
		"GiB",
		/* #624: generic UI and heading words */
		"Preferences", "Trash", "Intent", NULL};
	size_t j = i + 1, k;

	/* the second letter lowercase: no acronym, nor its plural (PRs) */
	if (!A_UP((unsigned char)s[i]) || i + 1 >= n ||
	    !A_LO((unsigned char)s[i + 1]) || prev == '/' || prev == '.' ||
	    prev == '-' || prev == '@' || prev == '$')
		return 0;
	while (j < n && j - i <= 32 && A_AL((unsigned char)s[j]))
		j++;
	if (j - i < 3 || j - i > 32 || !after_ok(s, n, j) ||
	    (j + 1 < n && (s[j] == '-' || s[j] == '.' || s[j] == '/' ||
	                   s[j] == '@') && A_ALNUM((unsigned char)s[j + 1])) ||
	    /* a call, a label (Step:), a count or date (Step 3, Nov 25) */
	    (j < n && (s[j] == '(' || s[j] == ':')) ||
	    (j + 1 < n && s[j] == ' ' && A_DIG((unsigned char)s[j + 1])) ||
	    /* Claude Code's [Image #81] placeholder, a numbered Step #3 */
	    (j + 2 < n && s[j] == ' ' && s[j + 1] == '#' &&
	     A_DIG((unsigned char)s[j + 2])) ||
	    word_in(stop, s, i, j, 0) || sent_start(s, i))
		return 0;
	/* Title Case (a heading, a UI label, "Claude Code"): a capitalised
	** word (Upper, lower) beside it, past one blank, that is no stopword;
	** an identifier (ERR_X) is no such word */
	if (j + 2 < n && s[j] == ' ' && A_UP((unsigned char)s[j + 1]) &&
	    A_LO((unsigned char)s[j + 2]))
		return 0;
	if (i >= 3 && s[i - 1] == ' ' && A_LO((unsigned char)s[i - 2]))
	{
		for (k = i - 2; k && A_AL((unsigned char)s[k - 1]); k--)
			;
		if (A_UP((unsigned char)s[k]) && A_LO((unsigned char)s[k + 1]) &&
		    (!k || !u_word((unsigned char)s[k - 1])) &&
		    !word_in(stop, s, k, i - 1, 0))
			return 0;
	}
	if (!span_key(sp, XR_TERM, s + i, j - i, 0))
		return 0;
	return j;
}

/* B (#460): **a phrase** of 1-4 words and 2-40 bytes of printable ASCII
** with a letter, on one line, ending in a letter or digit; not a label (a
** colon or a dash after it, or the line's end), not stopwords only, not a
** single capitalised word (N's), holding no other ref. Keyed lowercase
** (recurrence ignores case); full keeps the spelling. The end past the
** closing **, the span its text. */
static size_t
r_bold(const char *s, size_t n, size_t i, uint32_t prev, const char *cwd,
       struct xr_span *sp)
{
	/* emphasis, not a name: one-word stresses Claude bolds all the time */
	static const char *const stop[] = {
		"a", "an", "the", "and", "or", "but", "not", "no", "nor", "is",
		"are", "was", "be", "do", "does", "did", "it", "this", "that",
		"these", "those", "to", "of", "in", "on", "at", "by", "for", "with",
		"from", "as", "if", "then", "only", "all", "any", "both", "each",
		"every", "never", "always", "must", "should", "will", "can",
		"cannot", "before", "after", "now", "new", "one", "same", "also",
		"yes", "very", "more", "most", "less", "why", "what", "how", "when",
		"where", "which", "who", "done", "fixed", "here", "there", "first",
		"last", "next", "still", "just", "nothing", "exactly", "without",
		"really", NULL};
	size_t a = i + 2, d, k, w, q;
	int words = 1, al = 0, allstop = 1;
	struct xr_span o;

	if (i + 4 >= n || s[i + 1] != '*' || prev == '*' || s[a] == ' ' ||
	    s[a] == '*')
		return 0;
	for (d = a; d < n && d - a <= 40 && s[d] != '*'; d++)
	{
		if ((unsigned char)s[d] < ' ' || (unsigned char)s[d] >= 0x7f ||
		    s[d] == '`' || s[d] == '[' || (s[d] == ' ' && s[d - 1] == ' '))
			return 0;
		words += s[d] == ' ';
		al |= A_AL((unsigned char)s[d]);
	}
	if (d + 1 >= n || s[d] != '*' || s[d + 1] != '*' || d - a < 2 ||
	    d - a > 40 || !al || words > 4 ||
	    !A_ALNUM((unsigned char)s[d - 1]) ||
	    (d + 2 < n && s[d + 2] == '*'))
		return 0;
	/* a label: **Why:** **Next** — text, **Why**: a line of its own */
	for (k = d + 2; k < n && (s[k] == ' ' || s[k] == '\t'); k++)
		;
	for (w = i; w && (s[w - 1] == ' ' || s[w - 1] == '\t'); w--)
		;
	/* #628: the line's end refuses only a bold that is the whole line */
	if (k >= n || s[k] == '\n' || s[k] == '\r')
	{
		if (!w || s[w - 1] == '\n' || s[w - 1] == '\r')
			return 0;
	}
	else if (s[k] == ':' ||
	    (s[k] == '-' && k + 1 < n && s[k + 1] == ' ') ||
	    (k + 2 < n && !memcmp(s + k, "\xe2\x80", 2) &&
	     ((unsigned char)s[k + 2] == 0x93 || (unsigned char)s[k + 2] == 0x94)))
		return 0;
	for (k = a; k < d; k = w + 1)
	{
		for (w = k; w < d && s[w] != ' '; w++)
			;
		if (!word_in(stop, s, k, w, 1))
			allstop = 0;
		/* #624: a version (**v2.176.0-beta.1**, **1.5x**) or a count
		** (**3 tries**); #628: **V8 isolates**, **2FA setup** and
		** **phase 2 rollout** stay */
		for (q = k + ((s[k] | 0x20) == 'v'); q < w && A_DIG((unsigned char)s[q]);
		     q++)
			;
		if ((q > k + ((s[k] | 0x20) == 'v') && q + 1 < w && s[q] == '.' &&
		     A_DIG((unsigned char)s[q + 1])) ||
		    (k == a && q == w && A_DIG((unsigned char)s[k])))
			return 0;
	}
	if (allstop || (words == 1 && A_UP((unsigned char)s[a])))
		return 0;
	/* a ref inside (**PAY-219 rollout**, **DCH_TAG**) stays its own */
	for (k = a; k < d; k++)
	{
		uint32_t p = k == a ? '*' : (unsigned char)s[k - 1];

		if (!u_word(p) && (try_rules(s, d, k, p, R_PROSE, 0, cwd, &o) ||
		                   r_term(s, d, k, p, &o)))
			return 0;
	}
	if (!span_key(sp, XR_TERM, s + a, d - a, 1))
		return 0;
	memcpy(sp->full, s + a, d - a);
	sp->full[d - a] = '\0';
	return d + 2;
}

/* The first rule (U, R, F, T, r, S, H, W, N, B) matching at i: the span's
** end, 0 for none. The caller has checked the boundary before i. */
static size_t
try_rules(const char *s, size_t n, size_t i, uint32_t prev, int rules,
          int code, const char *cwd, struct xr_span *sp)
{
	unsigned char c = (unsigned char)s[i];
	size_t e = 0;

	sp->full[0] = '\0';
	if ((rules & RU) && (c == 'h' || c == 'H') && (e = r_url(s, n, i, sp)))
		sp->rule = 'U';
	else if ((rules & RR) && (A_ALNUM(c) || c == '-') &&
	         (e = r_repo(s, n, i, prev, 1, sp)))
		sp->rule = 'R';
	else if ((rules & RF) && (path_c(c) || c >= 0x80) &&
	         (e = r_path(s, n, i, prev, code, cwd, sp)))
		sp->rule = 'F';
	else if ((rules & RT) && (e = r_ticket(s, n, i, sp)))
		sp->rule = 'T';
	else if ((rules & Rr) && A_AL(c) && (e = r_repo(s, n, i, prev, 0, sp)))
		sp->rule = 'r';
	else if ((rules & RS) && A_HEX(c) && (e = r_sha(s, n, i, prev, sp)))
		sp->rule = 'S';
	else if ((rules & RH) && c == '#' && (e = r_hash(s, n, i, prev, sp)))
		sp->rule = 'H';
	else if ((rules & RW) && A_AL(c) && (e = r_term(s, n, i, prev, sp)))
		sp->rule = 'W';
	else if ((rules & RW) && A_UP(c) && (e = r_name(s, n, i, prev, sp)))
		sp->rule = 'N';
	else if ((rules & RW) && c == '*' &&
	         (e = r_bold(s, n, i, prev, cwd, sp)))
		sp->rule = 'B';
	if (e)
	{
		/* a bold phrase's span is its text, inside the asterisks */
		sp->s = sp->rule == 'B' ? i + 2 : i;
		sp->e = sp->rule == 'B' ? e - 2 : e;
	}
	return e;
}

struct gscan
{
	const char *s;
	const char *cwd;
	xr_span_fn fn;
	void *ctx;
	size_t count;
	int stop;
	int terms;	/* RW or 0: prose's terms (#458) */
	/* #460: set, no rule runs: each lowercase prose word to wfn (#641:
	** code 1 for a code span's) */
	void (*wfn)(void *ctx, const char *w, size_t l, int code);
	void *wctx;
	size_t n, hs, he;	/* s's length; g_harness's block [hs, he) */
};

static const char *find(const char *s, size_t n, const char *needle,
                        size_t from);

/* #460: p lies in a <system-reminder> block, the harness's text (its tool
** lists, hook context) a prompt or compact summary carries; queries rise */
static int
g_harness(struct gscan *g, size_t p)
{
	const char *b, *e;

	while (p >= g->he)
	{
		if (!(b = find(g->s, g->n, "<system-reminder>", g->he)))
		{
			g->hs = g->he = (size_t)-1;
			break;
		}
		g->hs = (size_t)(b - g->s);
		e = find(g->s, g->n, "</system-reminder>", g->hs);
		g->he = e ? (size_t)(e - g->s) + 18 : g->n;
	}
	return p >= g->hs && p < g->he;
}

static void
g_emit(struct gscan *g, const struct xr_span *sp)
{
	/* names and bold are the conversation's own: none from harness text */
	if ((sp->rule == 'N' || sp->rule == 'B') && g_harness(g, sp->s))
		return;
	g->count++;
	if (g->fn && g->fn(g->ctx, sp))
		g->stop = 1;
}

/* #942: past the ASCII bytes of s[i, b) no rule can start on, most of a
** text: the rest of a word, a plain lowercase word, a blank or mark no rule
** knows. i when try_rules must look. A new rule or a new first byte of one
** belongs here too. */
static size_t
no_rule(const char *s, size_t i, size_t b, uint32_t prev)
{
	unsigned char c = (unsigned char)s[i];
	size_t j = i;

	if (u_word(prev))
	{
		while (j < b && (A_ALNUM((unsigned char)s[j]) || s[j] == '_'))
			j++;
		return j;
	}
	if (!A_LO(c))
		return c >= 0x80 || path_c(c) || c == '#' || c == '*' ? i : i + 1;
	while (j < b && A_LO((unsigned char)s[j]))
		j++;
	/* more of a path or an identifier, repo#n, https: */
	if (j < b && ((unsigned char)s[j] >= 0x80 || path_c((unsigned char)s[j]) ||
	              s[j] == '#' || s[j] == ':'))
		return i;
	return j;
}

/* Greedy by start, then rule order (v2.1 2.3): a span accepted at i hides
** every candidate starting inside it. whole: a code span, where only U may
** match short of the whole trimmed run. */
static void
scan_run(struct gscan *g, size_t a, size_t b, int rules, int code, int whole)
{
	const char *s = g->s;
	uint32_t prev = prev_scalar(s, a), c;
	size_t i = a, adv;
	struct xr_span sp;

	while (g->wfn && i < b)
	{
		size_t j = i;

		/* a word of 3-32 lowercase letters, alone: no path's, host's,
		** identifier's or flag's part */
		while (j < b && A_LO((unsigned char)s[j]))
			j++;
		if (j - i >= 3 && j - i <= 32 && !u_word(prev) && prev != '/' &&
		    prev != '.' && prev != '-' && prev != '$' && after_ok(s, b, j) &&
		    /* #628: **word** is said bold, not plain */
		    !(prev == '*' && j < b && s[j] == '*') &&
		    !(j + 1 < b && strchr("-./@", s[j]) &&
		      A_ALNUM((unsigned char)s[j + 1])))
			g->wfn(g->wctx, s + i, j - i, 0);
		if (j > i)
		{
			prev = (unsigned char)s[j - 1];
			i = j;
			continue;
		}
		prev = u8_next((const unsigned char *)s + i, b - i, &adv);
		i += adv;
	}
	if (g->wfn)
		return;
	while (i < b && !g->stop)
	{
		size_t j = no_rule(s, i, b, prev);

		if (j > i)
		{
			prev = (unsigned char)s[j - 1];
			i = j;
			continue;
		}
		c = u8_next((const unsigned char *)s + i, b - i, &adv);
		if (!u_word(prev) && try_rules(s, b, i, prev, rules, code, g->cwd,
		                               &sp))
		{
			if (!whole || sp.rule == 'U' || (sp.s == a && sp.e == b))
				g_emit(g, &sp);
			prev = prev_scalar(s, sp.e);
			i = sp.e;
			continue;
		}
		prev = c;
		i += adv;
	}
}

/* A fence line (CommonMark): up to 3 spaces, then 3+ backticks or tildes. */
static int
fence_open(const char *s, size_t n, size_t ls, char *fc, size_t *fl)
{
	size_t i = ls, k = 0;

	while (i < n && s[i] == ' ' && k < 3)
		i++, k++;
	if (i >= n || (s[i] != '`' && s[i] != '~'))
		return 0;
	*fc = s[i];
	for (k = 0; i < n && s[i] == *fc; i++)
		k++;
	if (k < 3)
		return 0;
	if (*fc == '`')
		for (; i < n && s[i] != '\n'; i++)
			if (s[i] == '`')
				return 0;
	*fl = k;
	return 1;
}

static int
fence_close(const char *s, size_t n, size_t ls, char fc, size_t fl)
{
	size_t i = ls, k = 0;

	while (i < n && s[i] == ' ' && k < 3)
		i++, k++;
	for (k = 0; i < n && s[i] == fc; i++)
		k++;
	if (k < fl)
		return 0;
	while (i < n && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r'))
		i++;
	return i >= n || s[i] == '\n';
}

static size_t
line_end(const char *s, size_t n, size_t i)
{
	const char *nl = memchr(s + i, '\n', n - i);

	return nl ? (size_t)(nl - s) : n;
}

/* A code span's whole trimmed text s[a, b) as a term (#458): 2-64 bytes of
** printable ASCII, no blank, a letter, 2+ parts (a byte not a letter or
** digit, or a lower-upper hump), an identifier 4+ bytes, no "://", and no
** other ref kind in prose (`#412`, `src/a.c` stay theirs). Not a flag
** (-v, --json), K=V (RETRY_MAX=3), call (parseN(), f(x)) or bare filename
** (README.md, docker-compose.yml: a known extension): code, not a name (#473). 1 with *sp. */
static int
code_noterm(const char *s, size_t a, size_t b)
{
	static const char *const fext[] = {
		"md", "txt", "rst", "json", "jsonc", "yml", "yaml", "toml", "ini",
		"cfg", "conf", "lock", "c", "h", "cc", "cpp", "hpp", "m",
		"mm", "go", "rs", "py", "pyi", "rb", "java", "kt", "swift", "ts",
		"tsx", "js", "jsx", "mjs", "cjs", "css", "scss", "html", "htm",
		"xml", "sql", "sh", "zsh", "bash", "fish", "ps1", "bat", "cmd",
		"gradle", "mk", "cmake", "proto", "graphql", "csv", "tsv", "log",
		"png", "jpg", "jpeg", "gif", "svg", "pdf", "zip", "gz", "tgz",
		"tar", "plist"};
	size_t k = a, d;

	if (s[a] == '-')
		return 1;
	while (k < b && (A_ALNUM((unsigned char)s[k]) || s[k] == '_'))
		k++;
	if (k > a && A_AL((unsigned char)s[a]) && k < b && s[k] == '=')
		return 1;
	/* a call: f(x), fs.readFile(), Foo::bar() */
	if (s[b - 1] == ')')
		for (d = a + 1; d < b; d++)
			if (s[d] == '(' && (A_ALNUM((unsigned char)s[d - 1]) ||
			                    s[d - 1] == '_'))
				return 1;
	/* a bare filename: [A-Za-z0-9_.-]+ whose last dot's extension is a
	** known file one (shortcut: fixed list, extend when QA finds a miss) */
	for (d = a; d < b; d++)
		if (!A_ALNUM((unsigned char)s[d]) && s[d] != '_' && s[d] != '.' &&
		    s[d] != '-')
			return 0;
	/* a dotfile: .env, .gitignore (.NET, with capitals, stays a name) */
	if (s[a] == '.')
	{
		for (d = a + 1; d < b && !A_UP((unsigned char)s[d]); d++)
			;
		if (d == b && b - a > 1)
			return 1;
	}
	for (d = b; d > a && s[d - 1] != '.'; d--)
		;
	if (d > a + 1)
		for (k = 0; k < sizeof fext / sizeof *fext; k++)
			if (strlen(fext[k]) == b - d && !strncasecmp(s + d, fext[k], b - d))
				return 1;
	return 0;
}

static int
code_term(const char *s, size_t a, size_t b, const char *cwd,
          struct xr_span *sp)
{
	size_t k;
	int al = 0, parts = 0, id = 1;
	struct xr_span o;

	if (b - a < 2 || b - a > 64 || code_noterm(s, a, b))
		return 0;
	for (k = a; k < b; k++)
	{
		unsigned char c = (unsigned char)s[k];

		if (c <= ' ' || c >= 0x7f || c == '`' ||
		    (c == ':' && b - k > 2 && s[k + 1] == '/' &&
		     s[k + 2] == '/'))
			return 0;
		al |= A_AL(c);
		if (!A_ALNUM(c))
			parts = 1, id &= c == '_';
		else if (k > a && A_LO((unsigned char)s[k - 1]) && A_UP(c))
			parts = 1;
	}
	if (!al || !parts || (id && b - a < 4) ||
	    (!u_word(prev_scalar(s, a)) &&
	     try_rules(s, b, a, prev_scalar(s, a), R_PROSE, 0, cwd, &o) == b) ||
	    !span_key(sp, XR_TERM, s + a, b - a, 0))
		return 0;
	sp->s = a;
	sp->e = b;
	sp->rule = 'W';
	sp->full[0] = '\0';
	return 1;
}

/* #641: each run of 3-32 lowercase letters of code s[0, n) that no letter,
** digit or _ touches, nor a - before it (a flag's, --required), to fn, as
** code (`ripgrep`, /usr/bin/ripgrep). #643: nor a run after ! or = (CSS's
** !important, --mode=mandatory) or before a / (a path's directory: only its
** last component is code) */
static void
code_words(const char *s, size_t n,
           void (*fn)(void *ctx, const char *w, size_t l, int code), void *ctx)
{
	size_t i = 0, j;

	while (i < n)
	{
		for (j = i; j < n && A_LO((unsigned char)s[j]); j++)
			;
		if (j - i >= 3 && j - i <= 32 &&
		    (!i || (!A_ALNUM((unsigned char)s[i - 1]) &&
		            !strchr("_-!=", s[i - 1]))) &&
		    (j == n || (!A_ALNUM((unsigned char)s[j]) &&
		                !strchr("_/", s[j]))))
			fn(ctx, s + i, j - i, 1);
		i = j > i ? j : i + 1;
	}
}

/* A code span's content: nothing when it holds a newline (2.4), else a term
** (with terms) or the whole-span rules on its trimmed text; to wfn its
** words. */
static void
code_span(struct gscan *g, size_t a, size_t b)
{
	size_t n = b - a, ts;
	const char *t;
	struct xr_span sp;

	if (memchr(g->s + a, '\n', n))
		return;
	if (g->wfn)
	{
		code_words(g->s + a, n, g->wfn, g->wctx);
		return;
	}
	t = trim(g->s + a, &n);
	ts = (size_t)(t - g->s);
	if (n && g->terms && code_term(g->s, ts, ts + n, g->cwd, &sp))
		g_emit(g, &sp);
	else if (n)
		scan_run(g, ts, ts + n, R_CODE, 1, 1);
}

/* [label](url) at i in [i, b): 1 with the label's end m and the ')' at q. */
static int
md_link(const char *s, size_t i, size_t b, size_t *m, size_t *q)
{
	size_t k;

	for (k = i + 1; k < b && k - i < 4096 && s[k] != ']'; k++)
		if (s[k] == '[' || s[k] == '\n')
			return 0;
	if (k + 1 >= b || s[k] != ']' || s[k + 1] != '(')
		return 0;
	*m = k;
	for (k += 2; k < b && k - *m < XR_KEY_MAX + 4 && s[k] != ')'; k++)
		if ((unsigned char)s[k] <= ' ')
			return 0;
	if (k >= b || s[k] != ')')
		return 0;
	*q = k;
	return 1;
}

/* Inline code spans and (Markdown) links over the prose run [a, b). */
static void
inline_run(struct gscan *g, size_t a, size_t b, int md)
{
	const char *s = g->s;
	size_t i = a, seg = a, k, j, r, m, q;

	while (i < b && !g->stop)
	{
		if (s[i] == '`')
		{
			for (k = 0; i + k < b && s[i + k] == '`'; k++)
				;
			for (j = i + k; j < b; j += r ? r : 1)
			{
				for (r = 0; j + r < b && s[j + r] == '`'; r++)
					;
				if (r == k)
					break;
			}
			if (j < b)
			{
				scan_run(g, seg, i, R_PROSE | g->terms, 0, 0);
				code_span(g, i + k, j);
				i = seg = j + k;
			}
			else
				i += k;	/* no closer: literal backticks */
			continue;
		}
		if (md && s[i] == '[' && md_link(s, i, b, &m, &q))
		{
			struct xr_span sp;

			scan_run(g, seg, i, R_PROSE | g->terms, 0, 0);
			/* already linked: no span in the label; the URL is a url
			** span on the label's range (2.3) */
			if (!g->stop && r_url(s, q, m + 2, &sp) == q)
			{
				sp.rule = 'U';
				sp.s = i + 1;
				sp.e = m;
				g_emit(g, &sp);
			}
			i = seg = q + 1;
			continue;
		}
		i++;
	}
	if (!g->stop)
		scan_run(g, seg, b, R_PROSE | g->terms, 0, 0);
}

static void sh_code(const char *c, size_t cl,
                    void (*fn)(void *ctx, const char *w, size_t l, int code),
                    void *ctx);

/* #643: with wfn, a fence's body [a, b) of info string sh, bash, shell or
** zsh is a script's words as code; console: its "$ " lines only (the rest
** is output). Another fence's words stay unread. */
static void
fence_words(struct gscan *g, size_t ls, size_t a, size_t b)
{
	const char *s = g->s, *t;
	size_t i = ls, e, le;
	int con;

	while (i < a && (s[i] == ' ' || s[i] == '`' || s[i] == '~'))
		i++;
	for (e = i; e < a && s[e] != ' ' && s[e] != '\t' && s[e] != '\n' &&
	     s[e] != '\r'; e++)
		;
	t = s + i;
	/* #645: the info word ends at a blank or the line end, so sh-foo is no sh */
	con = (e - i == 7 && !memcmp(t, "console", 7)) ||
	      (e - i == 13 && !memcmp(t, "shell-session", 13)) ||
	      (e - i == 10 && !memcmp(t, "sh-session", 10));
	if (!con && !(e - i == 2 && !memcmp(t, "sh", 2)) &&
	    !(e - i == 3 && !memcmp(t, "zsh", 3)) &&
	    !(e - i == 4 && !memcmp(t, "bash", 4)) &&
	    !(e - i == 5 && !memcmp(t, "shell", 5)))
		return;
	if (!con)
	{
		sh_code(s + a, b - a, g->wfn, g->wctx);
		return;
	}
	for (i = a; i < b; i = le + 1)
	{
		for (le = i; le < b && s[le] != '\n'; le++)
			;
		if (le - i > 2 && s[i] == '$' && s[i + 1] == ' ')
			sh_code(s + i + 2, le - i - 2, g->wfn, g->wctx);
	}
}

/* Plain or Markdown prose: fences (an unclosed one makes the rest code),
** then inline spans (v2.1 2.4, v1 4.3's small scanner). */
static void
scan_prose(struct gscan *g, size_t n, int md)
{
	const char *s = g->s;
	size_t ls = 0, ps = 0, fl;
	char fc;

	while (ls < n && !g->stop)
	{
		size_t le = line_end(s, n, ls);

		if (fence_open(s, n, ls, &fc, &fl))
		{
			size_t k = le < n ? le + 1 : n;

			inline_run(g, ps, ls, md);
			while (k < n && !fence_close(s, n, k, fc, fl))
			{
				size_t ke = line_end(s, n, k);

				k = ke < n ? ke + 1 : n;
			}
			if (g->wfn)
				fence_words(g, ls, le < n ? le + 1 : n, k);
			if (k >= n)
				return;
			le = line_end(s, n, k);
			ls = ps = le < n ? le + 1 : n;
			continue;
		}
		ls = le < n ? le + 1 : n;
	}
	if (!g->stop)
		inline_run(g, ps, n, md);
}

static size_t
grammar(const char *s, size_t n, int mode, int rules, const char *cwd,
        xr_span_fn fn, void *ctx)
{
	struct gscan g = { s, cwd, fn, ctx, 0, 0, rules & RW, NULL, NULL,
	                   n, 0, 0 };

	if (mode == XR_PROSE || mode == XR_MD)
		scan_prose(&g, n, mode == XR_MD);
	else
		scan_run(&g, 0, n, rules, mode == XR_CODE, 0);
	return g.count;
}

/* #460: each lowercase word of the prose s[0, n) (md: Markdown) to fn */
static void
prose_words(const char *s, size_t n, int md,
            void (*fn)(void *ctx, const char *w, size_t l, int code),
            void *ctx)
{
	struct gscan g = { s, NULL, NULL, NULL, 0, 0, 0, fn, ctx, n, 0, 0 };

	scan_prose(&g, n, md);
}

size_t
xr_grammar(const char *s, size_t n, int mode, const char *cwd, xr_span_fn fn,
           void *ctx)
{
	int w = mode & XR_TERMS ? RW : 0;

	mode &= ~XR_TERMS;
	return grammar(s, n, mode, (mode == XR_CODE ? R_CODE : R_PROSE) | w, cwd,
	               fn, ctx);
}

/* The span at exactly i under `rules` (prose: no code scan), 1 with *sp. */
static int
anchor_at(const char *s, size_t n, size_t i, int rules, const char *cwd,
          struct xr_span *sp)
{
	return i < n && !u_word(prev_scalar(s, i)) &&
	       try_rules(s, n, i, prev_scalar(s, i), rules, 0, cwd, sp) != 0;
}

size_t
xr_ctl_at(const char *s, size_t n)
{
	size_t a;
	uint32_t c = u8_next((const unsigned char *)s, n, &a);

	/* the card's list (picker.c pk_txtto, pk_bidi) */
	return c < 0x20 || (c >= 0x7f && c <= 0x9f) || c == 0x061c ||
	       c == 0x200e || c == 0x200f || (c >= 0x2028 && c <= 0x202e) ||
	       (c >= 0x2066 && c <= 0x2069) ? a : 0;
}

int
xr_ref_ok(const char *text)
{
	size_t n = strlen(text), i, a;

	if (!n || n > 256)
		return 0;
	for (i = 0; i < n; i += a)
	{
		uint32_t c;

		if (!(a = dch_utf8_len((const unsigned char *)text + i, n - i)))
			return 0;
		c = u8_next((const unsigned char *)text + i, n - i, &a);
		/* 3.1's list, not xr_ctl_at's: U+061C is no bidi control there */
		if (c < 0x20 || (c >= 0x7f && c <= 0x9f) || c == 0x200e ||
		    c == 0x200f || (c >= 0x202a && c <= 0x202e) ||
		    (c >= 0x2066 && c <= 0x2069))
			return 0;
	}
	return 1;
}

struct one_span
{
	struct xr_span sp;
	int n;
};

static int
one_span(void *ctx, const struct xr_span *sp)
{
	struct one_span *o = ctx;

	if (!o->n++)
		o->sp = *sp;
	return o->n > 1;
}

int
xr_ref_parse(const char *text, const char *cwd, struct xr_span *out)
{
	size_t n = strlen(text);
	const char *t = trim(text, &n);
	struct one_span o;

	o.n = 0;
	/* a term's own key, as the X-ray view sends it (name, bold phrase: no
	** grammar rule reads them bare): term:<text>, text without outer blanks */
	if (n > 5 && n - 5 < XR_KEY_MAX && !strncmp(t, "term:", 5) &&
	    t[5] != ' ' && t[5] != '\t')
	{
		memset(out, 0, sizeof *out);
		out->e = n;
		out->shape = XR_TERM;
		out->rule = 'W';
		memcpy(out->key, t, n);
		return 1;
	}
	/* the trimmed text as its own string: boundaries end where it does */
	{
		char *c = malloc(n + 1);

		if (!c)
			return 0;
		memcpy(c, t, n);
		c[n] = '\0';
		grammar(c, n, XR_PROSE, R_PROSE | RW, cwd, one_span, &o);
		free(c);
	}
	/* a term only a code span makes is asked for in its backticks:
	** `fooBar`, `--ref` (#458) */
	if (o.n == 1 && o.sp.shape == XR_TERM && o.sp.s == 1 &&
	    o.sp.e + 1 == n && t[0] == '`' && t[n - 1] == '`')
		o.sp.s = 0, o.sp.e = n;
	if (o.n != 1 || o.sp.s != 0 || o.sp.e != n)
		return 0;
	*out = o.sp;
	return 1;
}

void
xr_ref_written(const char *text, char *out, size_t cap)
{
	size_t n = strlen(text);
	const char *t = trim(text, &n);

	if (cap)
		snprintf(out, cap, "%.*s", (int)(n < cap ? n : cap - 1), t);
}

/* ---- identity ----------------------------------------------------------- */

int
xr_id_shaped(const char *s)
{
	int k;

	if (s[0] != 'm')
		return 0;
	for (k = 1; k <= 16; k++)
		if (!((s[k] >= '0' && s[k] <= '9') || (s[k] >= 'a' && s[k] <= 'f')))
			return 0;
	return s[17] == '\0';
}

int
xr_label_id_shaped(const char *s, size_t n)
{
	char b[18];

	while (n && (*s == ' ' || (*s >= '\t' && *s <= '\r')))
		s++, n--;
	while (n && (s[n - 1] == ' ' || (s[n - 1] >= '\t' && s[n - 1] <= '\r')))
		n--;
	if (n != 17)
		return 0;
	/* any case (QA 1.45.1 LOW-1): on a case-insensitive file system the
	** name's socket also answers to the id */
	for (n = 0; n < 17; n++)
		b[n] = (char)tolower((unsigned char)s[n]);
	b[17] = '\0';
	return xr_id_shaped(b);
}

int
xr_uuid_form(const char *s)
{
	int k;

	for (k = 0; k < 36; k++)
		if (!((s[k] >= '0' && s[k] <= '9') || (s[k] >= 'a' && s[k] <= 'f') ||
		      s[k] == '-'))
			return 0;
	return s[36] == '\0';
}

int
xr_uuid_shaped(const char *s)
{
	int k;

	for (k = 0; k < 36; k++)
		if (k == 8 || k == 13 || k == 18 || k == 23 ? s[k] != '-'
		    : !isxdigit((unsigned char)s[k]))
			return 0;
	return s[36] == '\0';
}

int
xr_record_form(const char *s)
{
	size_t n = strlen(s);

	return n > 5 && strcmp(s + n - 5, ".json") == 0 && !strchr(s, '/') &&
	       !strstr(s, "..");
}

/* ---- the seam ------------------------------------------------------------ */

int
xr_seam_open(const char *path, const struct stat *want)
{
	struct stat st;
	int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);

	if (fd < 0)
	{
		int e = errno;

		xr_seam_refused++;
		dch_trace("xray seam: refused (open errno %d)", e);
		errno = e;
		return -1;
	}
	if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode) ||
	    st.st_dev != want->st_dev || st.st_ino != want->st_ino)
	{
		close(fd);
		xr_seam_refused++;
		dch_trace("xray seam: refused (not the file looked up)");
		errno = 0;	/* swapped, not unreadable */
		return -1;
	}
#ifdef F_NOCACHE
	(void)fcntl(fd, F_NOCACHE, 1);
#elif defined(POSIX_FADV_DONTNEED)
	(void)posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
#endif
	xr_seam_opened++;
	dch_trace("xray seam: open ino=%llx", (unsigned long long)st.st_ino);
	return fd;
}

int
xr_config_ok(const char *cfg)
{
	size_t n = strlen(cfg);
	const char *p;

	if (cfg[0] != '/' || n > XR_PATH_MAX)
		return 0;
	for (p = cfg; (p = strstr(p, "..")); p += 2)
		if ((p == cfg || p[-1] == '/') && (p[2] == '/' || p[2] == '\0'))
			return 0;
	return 1;
}

/* xr_claude_lookup_keep's batch: on, and the one <cfg>/projects listed
** (kdir) with its real dirs' names (kn of them; kn -1 not listed). */
static int klk_on, klk_n = -1;
static char klk_dir[XR_PATH_MAX + 16], **klk_v;

void
xr_claude_lookup_keep(int on)
{
	while (klk_n > 0)
		free(klk_v[--klk_n]);
	free(klk_v);
	klk_v = NULL;
	klk_n = -1;
	klk_on = on;
}

/* <dir>'s next real project dir (not ".", "..", nor a symlink): the batch's
** list when kept, else readdir and an lstat. NULL at the end. */
static const char *
klk_next(const char *dir, DIR *d, int *i)
{
	char p[XR_PATH_MAX + 400];
	struct dirent *de;
	struct stat s;

	if (!d)
		return *i < klk_n ? klk_v[(*i)++] : NULL;
	/* the project dir is lstat'ed too: a symlinked one is not
	** followed (QA 1.44 LOW-7) */
	while ((de = readdir(d)))
		if (strcmp(de->d_name, ".") && strcmp(de->d_name, "..") &&
		    snprintf(p, sizeof p, "%s/%s", dir, de->d_name)
		    < (int)sizeof p && lstat(p, &s) == 0 && S_ISDIR(s.st_mode))
			return de->d_name;
	return NULL;
}

int
xr_claude_lookup(const char *cfg, const char *sid, char *path, size_t pathsz,
                 struct stat *st, char *project, size_t projectsz)
{
	char dir[XR_PATH_MAX + 16], p[XR_PATH_MAX + 400];
	const char *nm;
	struct stat s;
	DIR *d = NULL;
	int hits = 0, i = 0;

	if (!xr_config_ok(cfg) || !xr_uuid_shaped(sid) ||
	    snprintf(dir, sizeof dir, "%s/projects", cfg) >= (int)sizeof dir)
		return -1;
	if (klk_on && (klk_n < 0 || strcmp(klk_dir, dir)))
	{
		/* a batch's first lookup in dir: its real dirs, listed once */
		xr_claude_lookup_keep(1);
		if ((d = opendir(dir)))
		{
			char **nv;

			klk_n = 0;
			snprintf(klk_dir, sizeof klk_dir, "%s", dir);
			while ((nm = klk_next(dir, d, &i)))
			{
				if (!(nv = realloc(klk_v, (size_t)(klk_n + 1) *
				                   sizeof *nv)) ||
				    !((klk_v = nv)[klk_n] = strdup(nm)))
				{
					xr_claude_lookup_keep(1);	/* none */
					break;
				}
				klk_n++;
			}
			closedir(d);
			d = NULL;
			i = 0;
		}
	}
	if (!klk_on || klk_n < 0 || strcmp(klk_dir, dir))
	{
		if (klk_on)
			xr_claude_lookup_keep(1);	/* not listed: as unbatched */
		if (!(d = opendir(dir)))
			return -1;
	}
	while (hits < 2 && (nm = klk_next(dir, d, &i)))
	{
		if (snprintf(p, sizeof p, "%s/%s/%s.jsonl", dir, nm, sid)
		    >= (int)sizeof p ||
		    lstat(p, &s) < 0 || !S_ISREG(s.st_mode))
			continue;
		if (hits++ == 0 &&
		    (snprintf(path, pathsz, "%s", p) >= (int)pathsz ||
		     snprintf(project, projectsz, "%s", nm)
		     >= (int)projectsz))
			hits = 2;	/* cut short: no path beats a wrong one */
		*st = s;
	}
	if (d)
		closedir(d);
	if (hits != 1 && projectsz)
		project[0] = '\0';	/* ambiguous: no one hit's dir */
	dch_trace("xray lookup: %d hit%s", hits, hits == 1 ? "" : "s");
	return hits == 1 ? 0 : -1;
}

/* A subdir of dfd, never through a symlink; -1 none. */
static DIR *
cx_dir(int dfd, const char *name)
{
	/* dirfd() failing is -1; openat would only say EBADF, the analyzer
	** wants it not passed at all */
	int fd = dfd == -1 ? -1 : openat(dfd, name, O_RDONLY | O_DIRECTORY |
	                                 O_NOFOLLOW | O_CLOEXEC);
	DIR *d = fd >= 0 ? fdopendir(fd) : NULL;

	if (fd >= 0 && !d)
		close(fd);
	return d;
}

/* d's entries named by exactly w digits, as a bitmap (names only: no stat,
** and a bound by construction: 10^w names at most). */
static void
cx_names(DIR *d, size_t w, unsigned char *bits)
{
	struct dirent *de;
	size_t k;
	unsigned v;

	while ((de = readdir(d)))
	{
		for (k = 0, v = 0; k < w && isdigit((unsigned char)de->d_name[k]);
		     k++)
			v = v * 10 + (unsigned)(de->d_name[k] - '0');
		if (k == w && !de->d_name[w])
			bits[v / 8] |= (unsigned char)(1u << (v % 8));
	}
}

#define CX_HAS(b, v) ((b)[(v) / 8] & (1u << ((v) % 8)))

/* name's stem length (up to ".jsonl", then nothing or ".zst") when the stem
** ends "-<tid>" or "-<tid>_<rollout-id>" (Codex's reverted threads); else 0 */
static size_t
cx_stem(const char *name, const char *tid, size_t tl)
{
	size_t n = strlen(name), p;

	if (n > 4 && !strcmp(name + n - 4, ".zst"))
		n -= 4;
	if (n < tl + 8 || strncmp(name + n - 6, ".jsonl", 6))
		return 0;
	n -= 6;
	for (p = 1; p + tl <= n; p++)
		if (name[p - 1] == '-' && !memcmp(name + p, tid, tl) &&
		    (p + tl == n || (name[p + tl] == '_' && p + tl + 1 < n)))
			return n;
	return 0;
}

/* A .zst whose plain .jsonl is beside it (stem length n): Codex reads the
** plain one first, and so does X-ray (the pair is one hit, never two) */
static int
cx_plain(int dfd, const char *zst, size_t n)
{
	char plain[NAME_MAX + 1];
	struct stat s;

	return snprintf(plain, sizeof plain, "%.*s.jsonl", (int)n, zst) <
	       (int)sizeof plain && fstatat(dfd, plain, &s, AT_SYMLINK_NOFOLLOW) == 0
	       && S_ISREG(s.st_mode);
}

int
xr_codex_lookup(const char *home, const char *tid, char *path, size_t pathsz,
                struct stat *st)
{
	char dir[XR_PATH_MAX + 16], ys[12], ms[12], ds[12];
	unsigned char yb[10000 / 8 + 1] = {0};
	DIR *sd, *yd, *md, *dd;
	struct dirent *de;
	struct stat s;
	int y, m, day, days = 0, ups = 0, hits = 0, bad = 0, tie = 0, plains = 0,
	    rid, brid = 0;
	size_t tl = strlen(tid);

	if (!xr_config_ok(home) || !xr_uuid_shaped(tid) ||
	    snprintf(dir, sizeof dir, "%s/sessions", home) >= (int)sizeof dir ||
	    !(sd = cx_dir(AT_FDCWD, dir)))
		return -1;
	cx_names(sd, 4, yb);
	/* year and month dirs opened count too, against a bound of their own:
	** empty ones open no day dir (QA 1.55.0 LOW-11) */
	for (y = 9999; y >= 0 && days < XR_CODEX_DAYS && ups < XR_CODEX_DAYS &&
	     !bad; y--)
	{
		unsigned char mb[13] = {0};

		snprintf(ys, sizeof ys, "%04d", y);
		if (!CX_HAS(yb, (unsigned)y) || !(yd = cx_dir(dirfd(sd), ys)))
			continue;
		ups++;
		cx_names(yd, 2, mb);
		for (m = 99; m >= 0 && days < XR_CODEX_DAYS && ups < XR_CODEX_DAYS &&
		     !bad; m--)
		{
			unsigned char db[13] = {0};

			snprintf(ms, sizeof ms, "%02d", m);
			if (!CX_HAS(mb, (unsigned)m) || !(md = cx_dir(dirfd(yd), ms)))
				continue;
			ups++;
			cx_names(md, 2, db);
			for (day = 99; day >= 0 && days < XR_CODEX_DAYS && !bad;
			     day--)
			{
				snprintf(ds, sizeof ds, "%02d", day);
				if (!CX_HAS(db, (unsigned)day) ||
				    !(dd = cx_dir(dirfd(md), ds)))
					continue;
				days++;
				/* "<any>-<tid>[_<rollout-id>].jsonl[.zst]" (#656), a regular
				** file, not a link; ours and not group- or world-writable,
				** as a snapshot (QA 1.55.0 NIT-6) */
				while ((de = readdir(dd)) && !bad)
				{
					size_t n = cx_stem(de->d_name, tid, tl);
					int dfd = dirfd(dd);

					/* dfd < 0: dirfd() failing, as in cx_dir */
					if (!n || dfd < 0 ||
					    (de->d_name[n + 6] && cx_plain(dfd, de->d_name, n)) ||
					    fstatat(dfd, de->d_name, &s,
					            AT_SYMLINK_NOFOLLOW) < 0 ||
					    !S_ISREG(s.st_mode) || s.st_uid != getuid() ||
					    (s.st_mode & 022))
						continue;
					/* a reverted thread keeps its original beside each
					** revert's _<rid> file, all this thread (LOW-WP1): the
					** newest is the one Codex writes, a _<rid> one on a
					** tie. Two originals, or two _<rid> files of the same
					** second, stay ambiguous: no path beats a wrong one */
					rid = memcmp(de->d_name + n - tl, tid, tl) != 0;
					hits++;
					if (!rid && plains++)
						bad = 1;
					if (hits > 1 && (s.st_mtime < st->st_mtime ||
					    (s.st_mtime == st->st_mtime && (!rid || brid))))
					{
						tie |= s.st_mtime == st->st_mtime && rid;
						continue;
					}
					if (snprintf(path, pathsz, "%s/%s/%s/%s/%s", dir, ys,
					             ms, ds, de->d_name) >= (int)pathsz)
						bad = 1;	/* cut short: no path */
					*st = s;
					brid = rid;
					tie = 0;
				}
				closedir(dd);
			}
			closedir(md);
		}
		closedir(yd);
	}
	closedir(sd);
	dch_trace("xray codex lookup: %d hit%s, %d day dirs%s", hits,
	          hits == 1 ? "" : "s", days, tie ? ", ambiguous" : "");
	return hits && !bad && !tie ? 0 : -1;
}

/* ---- chapters ------------------------------------------------------------ */

/* Every chapter's summary until an auto one gets its own (malloc'd). */
static char nosum[1];

/* A slot past n holds no summary of its own: only sh_orphan drops one, and a
** shell chapter never has one. */
void
xr_chapters_free(struct xr_chapters *c)
{
	size_t i;

	for (i = 0; c->v && i < c->n; i++)
	{
		struct xr_chapter *x = &c->v[(c->start + i) % XR_CHAPTERS];

		if (x->summary != nosum)
			free(x->summary);
		free(x->response);
		free(x->tools);
		free(x->peer);
		free(x->tell);
		free(x->reply);
		free(x->reply_summary);
	}
	free(c->v);
	memset(c, 0, sizeof *c);
}

const struct xr_chapter *
xr_chapter_at(const struct xr_chapters *c, size_t i)
{
	return i < c->n ? &c->v[(c->start + i) % XR_CHAPTERS] : NULL;
}

/* x gives up its response, reply (#978) and reply_summary (#994) texts, off
** resheld. */
static void
ch_unheld(struct xr_chapters *c, struct xr_chapter *x)
{
	if (x->response)
		c->resheld -= strlen(x->response) + 1;
	if (x->reply)
		c->resheld -= strlen(x->reply) + 1;
	if (x->reply_summary)
		c->resheld -= strlen(x->reply_summary) + 1;
	free(x->response);
	free(x->reply);
	free(x->reply_summary);
	x->response = x->reply = x->reply_summary = NULL;
}

/* A new newest chapter, the oldest going past XR_CHAPTERS; NULL without
** memory. */
static struct xr_chapter *
ch_push(struct xr_chapters *c)
{
	struct xr_chapter *x;

	if (!c->v && !(c->v = calloc(XR_CHAPTERS, sizeof *c->v)))
		return NULL;
	if (c->n == XR_CHAPTERS)
	{
		x = &c->v[c->start];
		c->start = (c->start + 1) % XR_CHAPTERS;
	}
	else
		x = &c->v[(c->start + c->n++) % XR_CHAPTERS];
	c->total++;
	if (x->summary && x->summary != nosum)
	{
		c->sumheld -= strlen(x->summary) + 1;	/* the dropped oldest's */
		free(x->summary);
	}
	ch_unheld(c, x);
	free(x->tools);
	free(x->peer);
	free(x->tell);
	memset(x, 0, sizeof *x);
	x->at = -1;
	x->kind = "prompt";
	x->summary = nosum;
	return x;
}

/* Chapter number `ord` (0-based over every one started), if still held. */
static struct xr_chapter *
ch_ord(struct xr_chapters *c, uint64_t ord)
{
	uint64_t first = c->total - c->n;

	if (ord < first || ord >= c->total)
		return NULL;
	return &c->v[(c->start + (size_t)(ord - first)) % XR_CHAPTERS];
}

/* ---- JSON over dch's tokenizer --------------------------------------------- */

static int
j_null(const struct json_parser *p, int t)
{
	return p->tok[t].kind == JSON_PRIMITIVE &&
	       p->tok[t].end - p->tok[t].start == 4 &&
	       !memcmp(p->text + p->tok[t].start, "null", 4);
}

/* A string token decoded, lone surrogates and \u0000 as U+FFFD; malloc'd,
** NUL-terminated, *n its length. NULL for a non-string. */
static char *
j_str(const struct json_parser *p, int t, size_t *n)
{
	const char *s;
	char *o;
	size_t k = 0;
	int i, e;

	if (t < 0 || p->tok[t].kind != JSON_STRING)
		return NULL;
	s = p->text;
	i = p->tok[t].start;
	e = p->tok[t].end;
	if (!(o = malloc((size_t)(e - i) + 1)))
		return NULL;
	while (i < e)
	{
		uint32_t c = (unsigned char)s[i], lo;

		if (c != '\\')
		{
			/* the piece up to the next escape, whole (#942) */
			const char *b = p->tok[t].esc
			                ? memchr(s + i, '\\', (size_t)(e - i)) : NULL;
			size_t l = b ? (size_t)(b - (s + i)) : (size_t)(e - i);

			memcpy(o + k, s + i, l);
			k += l;
			i += (int)l;
			continue;
		}
		c = (unsigned char)s[i + 1];
		i += 2;
		switch (c)
		{
		case 'b': o[k++] = '\b'; continue;
		case 'f': o[k++] = '\f'; continue;
		case 'n': o[k++] = '\n'; continue;
		case 'r': o[k++] = '\r'; continue;
		case 't': o[k++] = '\t'; continue;
		case 'u': break;
		default: o[k++] = (char)c; continue;
		}
		c = (uint32_t)strtoul((char[5]){ s[i], s[i + 1], s[i + 2], s[i + 3],
		                                 0 }, NULL, 16);
		i += 4;
		if (c >= 0xd800 && c <= 0xdbff && i + 6 <= e && s[i] == '\\' &&
		    s[i + 1] == 'u' &&
		    (lo = (uint32_t)strtoul((char[5]){ s[i + 2], s[i + 3],
		                                       s[i + 4], s[i + 5], 0 },
		                            NULL, 16)) >= 0xdc00 && lo <= 0xdfff)
		{
			c = 0x10000 + ((c - 0xd800) << 10) + (lo - 0xdc00);
			i += 6;
		}
		else if ((c >= 0xd800 && c <= 0xdfff) || c == 0)
			c = 0xfffd;
		/* an escape is 6 bytes, its UTF-8 at most 4 (a pair: 12 -> 4) */
		k += u8_put(o + k, c);
	}
	o[k] = '\0';
	*n = k;
	return o;
}

/* The value of `key` in object `obj`, the last one when repeated (as a
** dictionary keeps it); -1 when absent. */
static int
j_field(const struct json_parser *p, int obj, const char *key)
{
	size_t kl = strlen(key), n;
	int found = -1, i;

	if (obj < 0 || p->tok[obj].kind != JSON_OBJECT)
		return -1;
	for (i = obj + 1; i < p->tok[obj].next && i + 1 < p->ntok;
	     i = p->tok[i + 1].next)
	{
		const struct json_token *t = &p->tok[i];

		if ((size_t)(t->end - t->start) == kl &&
		    !memcmp(p->text + t->start, key, kl))
			found = i + 1;
		else if (t->esc)
		{
			char *d = j_str(p, i, &n);

			if (d && n == kl && !memcmp(d, key, kl))
				found = i + 1;
			free(d);
		}
	}
	return found;
}

/* TranscriptKeys.get: the first alias whose value is not null. */
static int
j_get(const struct json_parser *p, int obj, const char *const *alias)
{
	int v;

	for (; *alias; alias++)
		if ((v = j_field(p, obj, *alias)) >= 0 && !j_null(p, v))
			return v;
	return -1;
}

static const char *const A_TYPE[] = { "type", "entryType", "entry_type", 0 };
static const char *const A_SIDE[] = { "isSidechain", "is_sidechain", 0 };
static const char *const A_AGENT[] = { "agentId", "agent_id", 0 };
static const char *const A_META[] = { "isMeta", "is_meta", 0 };
static const char *const A_SUMMARY[] = { "isCompactSummary",
                                         "is_compact_summary", 0 };
static const char *const A_TUID[] = { "tool_use_id", "toolUseId",
                                      "tool_use_ID", 0 };
static const char *const A_ERR[] = { "is_error", "isError", 0 };
static const char *const A_SUB[] = { "subtype", "sub_type", 0 };
static const char *const A_CWD[] = { "cwd", "workingDirectory",
                                     "working_directory", 0 };
static const char *const A_MESSAGE[] = { "message", 0 };
static const char *const A_STOP[] = { "stop_reason", 0 };
static const char *const A_CONTENT[] = { "content", 0 };
static const char *const A_TEXT[] = { "text", 0 };
static const char *const A_THINK[] = { "thinking", 0 };
static const char *const A_THINKDISP[] = { "thinkingDisplay", 0 };
static const char *const A_ID[] = { "id", 0 };
static const char *const A_NAME[] = { "name", 0 };
static const char *const A_INPUT[] = { "input", 0 };
static const char *const A_PATTERN[] = { "pattern", 0 };
static const char *const A_ATTACH[] = { "attachment", 0 };
static const char *const A_PROMPT[] = { "prompt", 0 };
static const char *const A_TS[] = { "timestamp", 0 };
static const char *const A_ORIGIN[] = { "origin", 0 };
static const char *const A_KIND[] = { "kind", 0 };
static const char *const A_CMODE[] = { "commandMode", 0 };
static const char *const A_BODY[] = { "body", 0 };

/* K.str: a string value or NULL (malloc'd). */
static char *
k_str(const struct json_parser *p, int obj, const char *const *alias,
      size_t *n)
{
	size_t ignored;

	return j_str(p, j_get(p, obj, alias), n ? n : &ignored);
}

static int
k_obj(const struct json_parser *p, int obj, const char *const *alias)
{
	int v = j_get(p, obj, alias);

	return v >= 0 && p->tok[v].kind == JSON_OBJECT ? v : -1;
}

/* K.bool: a JSON Bool, as NSNumber bridges it (true, or the number 1). */
static int
k_bool(const struct json_parser *p, int obj, const char *const *alias)
{
	int v = j_get(p, obj, alias);
	const char *s;
	int n;

	if (v < 0 || p->tok[v].kind != JSON_PRIMITIVE)
		return 0;
	s = p->text + p->tok[v].start;
	n = p->tok[v].end - p->tok[v].start;
	if (n == 4 && !memcmp(s, "true", 4))
		return 1;
	return s[0] != 'f' && s[0] != 'n' && strtod(s, NULL) == 1.0;
}

static int
k_streq(const struct json_parser *p, int obj, const char *const *alias,
        const char *want)
{
	char *s = k_str(p, obj, alias, NULL);
	int r = s && !strcmp(s, want);

	free(s);
	return r;
}

/* sscanf's %<w>d, which iso_time read with before #292 (an sscanf a line
** was 8% of --json): blanks, a sign, then at most w characters of sign and
** digits; NULL without a digit. */
static const char *
iso_num(const char *p, int w, int *v)
{
	int neg = 0, k = 0;

	while (*p && isspace((unsigned char)*p))	/* *p: clang --analyze on glibc */
		p++;
	if (*p == '+' || *p == '-')
		neg = *p++ == '-', w--;
	for (*v = 0; k < w && *p >= '0' && *p <= '9'; k++)
		*v = *v * 10 + *p++ - '0';
	*v = neg ? -*v : *v;
	return k ? p : NULL;
}

/* ISO 8601 "2026-01-02T03:04:05.678Z" (or +hh:mm) to epoch seconds; -1. */
static long long
iso_time(const char *s)
{
	struct tm tm;
	int v[6], k, off = 0, y;
	const char *p = s;

	/* "%4d-%2d-%2dT%2d:%2d:%2d" over exactly 19 bytes */
	for (k = 0; k < 6; k++)
		if (!p || (k && *p++ != "--T::"[k - 1]) ||
		    !(p = iso_num(p, k ? 2 : 4, &v[k])))
			return -1;
	if (p - s != 19)
		return -1;
	if (*p == '.')
		for (p++; *p >= '0' && *p <= '9'; p++)
			;
	if (*p == '+' || *p == '-')
	{
		/* exactly [+-]HH:MM, byte by byte: p += 6 must stay in bounds */
		if (!isdigit((unsigned char)p[1]) || !isdigit((unsigned char)p[2]) ||
		    p[3] != ':' || !isdigit((unsigned char)p[4]) ||
		    !isdigit((unsigned char)p[5]))
			return -1;
		off = (((p[1] - '0') * 10 + p[2] - '0') * 60 +
		       (p[4] - '0') * 10 + p[5] - '0') * 60 * (*p == '-' ? -1 : 1);
		p += 6;
	}
	else if (*p == 'Z')
		p++;
	if (*p || v[1] < 1 || v[1] > 12 || v[2] < 1 || v[2] > 31 || v[3] > 23 ||
	    v[4] > 59 || v[5] > 60)
		return -1;
	if (v[0] < 1970)	/* timegm's own rules (macOS refuses before 1900) */
	{
		memset(&tm, 0, sizeof tm);
		tm.tm_year = v[0] - 1900;
		tm.tm_mon = v[1] - 1;
		tm.tm_mday = v[2];
		tm.tm_hour = v[3];
		tm.tm_min = v[4];
		tm.tm_sec = v[5];
		return (long long)timegm(&tm) - off;
	}
	/* timegm's answer without its 2 us a call (macOS, #292): days since
	** 1970 by Hinnant's days_from_civil, the year counted from March so a
	** leap day comes last; a day or time past its range carries as in
	** timegm */
	y = v[0] - (v[1] <= 2);
	return (365LL * y + y / 4 - y / 100 + y / 400 +
	        (153 * (v[1] > 2 ? v[1] - 3 : v[1] + 9) + 2) / 5 + v[2] - 1 -
	        719468) * 86400 + v[3] * 3600 + v[4] * 60 + v[5] - off;
}

/* ---- Claude: Prosper's text rules ----------------------------------------- */

static const char *
find(const char *s, size_t n, const char *needle, size_t from)
{
	size_t l = strlen(needle);

	for (size_t i = from; i + l <= n; i++)
		if (s[i] == needle[0] && !memcmp(s + i, needle, l))
			return s + i;
	return NULL;
}

/* tag(): the trimmed text between the first <name> and the </name> after. */
static const char *
tag(const char *s, size_t n, const char *name, size_t *len)
{
	char o[64], c[64];
	const char *a, *b;

	snprintf(o, sizeof o, "<%s>", name);
	snprintf(c, sizeof c, "</%s>", name);
	if (!(a = find(s, n, o, 0)))
		return NULL;
	a += strlen(o);
	if (!(b = find(s, n, c, (size_t)(a - s))))
		return NULL;
	*len = (size_t)(b - a);
	return trim(a, len);
}

/* command(): `<command-name>/x</command-name><command-args>…` and nothing
** else. 1 with the title ("/name args") in title[], else 0. */
static int
command(const char *s, size_t n, char *title, size_t titlesz)
{
	const char *t, *name, *args;
	size_t tl = n, nl, al = 0, i, a, k;
	char *buf;

	t = trim(s, &tl);
	if (tl < 9 || memcmp(t, "<command-", 9) ||
	    !(name = tag(t, tl, "command-name", &nl)) || !nl || name[0] != '/' ||
	    scalars(name, nl) > 80)
		return 0;
	for (i = 0; i < nl; i += a)
		if (u_newline(u8_next((const unsigned char *)name + i, nl - i, &a)))
			return 0;
	/* every <(command-[a-z-]+)>…</\1> pair out, the rest blank */
	for (i = 0; i < tl; i += a)
	{
		if (t[i] == '<' && i + 9 < tl && !memcmp(t + i, "<command-", 9))
		{
			char close[96];
			const char *e;

			for (k = i + 9; k < tl && ((t[k] >= 'a' && t[k] <= 'z') ||
			                           t[k] == '-'); k++)
				;
			if (k > i + 9 && k < tl && t[k] == '>' && k - i < 80)
			{
				snprintf(close, sizeof close, "</%.*s>",
				         (int)(k - i - 1), t + i + 1);
				if ((e = find(t, tl, close, k + 1)))
				{
					i = (size_t)(e - t) + strlen(close);
					a = 0;
					continue;
				}
			}
		}
		if (!u_space(u8_next((const unsigned char *)t + i, tl - i, &a)))
			return 0;
	}
	if ((args = tag(t, tl, "command-args", &al)))
	{
		/* prefix(240) */
		for (i = k = 0; i < al && k < 240; i += a, k++)
			(void)u8_next((const unsigned char *)args + i, al - i, &a);
		al = i;
		if (blank(args, al))
			args = NULL;
	}
	if (!(buf = malloc(nl + al + 2)))
		return 0;
	memcpy(buf, name, nl);
	if (args)
	{
		buf[nl] = ' ';
		memcpy(buf + nl + 1, args, al);
	}
	xr_title(buf, (nl + (args ? al + 1 : 0)) | XR_WHOLE, title, titlesz);
	free(buf);
	return 1;
}

/* harness(): `<task-notification>…</task-notification>` and
** `<system-reminder>…</system-reminder>` blocks and nothing else, the text
** Claude Code writes as a user record (#192; only on a record injected()
** says it wrote, LOW-V5). 1 with the first notification's
** <summary>, else its <event>, as a title in sum[] ("" for neither), else 0. */
static int
harness(const char *s, size_t n, char *sum, size_t sumsz)
{
	static const char *const H[] = { "task-notification", "system-reminder" };
	const char *t, *e, *v = NULL;
	size_t tl = n, i, a, k, ol = 0, vl = 0;
	char o[24], c[24];
	int first = 1;

	sum[0] = '\0';
	t = trim(s, &tl);
	if (!tl)
		return 0;
	for (i = 0; i < tl; i += a)
	{
		for (k = 0; k < 2; k++)
		{
			ol = (size_t)snprintf(o, sizeof o, "<%s>", H[k]);
			if (i + ol <= tl && !memcmp(t + i, o, ol))
				break;
		}
		if (k < 2)
		{
			snprintf(c, sizeof c, "</%s>", H[k]);
			if (!(e = find(t, tl, c, i + ol)))
				return 0;
			if (!k && first)
			{
				first = 0;
				if (!(v = tag(t + i + ol, (size_t)(e - t) - i - ol,
				              "summary", &vl)) || !vl)
					v = tag(t + i + ol, (size_t)(e - t) - i - ol, "event",
					        &vl);
				if (v && !vl)
					v = NULL;
			}
			i = (size_t)(e - t) + strlen(c);
			a = 0;
			continue;
		}
		if (!u_space(u8_next((const unsigned char *)t + i, tl - i, &a)))
			return 0;
	}
	if (v)
		xr_title(v, vl | XR_WHOLE, sum, sumsz);
	return 1;
}

/* The title (xr_title) is settled once the first non-blank line has ended or
** holds XR_TITLE_MAX non-blank scalars: each of those is one title scalar. */
static int
settled(const char *o, size_t k, size_t *t, size_t *nb)
{
	size_t a;
	uint32_t c;

	while (*t < k)
	{
		c = u8_next((const unsigned char *)o + *t, k - *t, &a);
		*t += a;
		if (u_newline(c))
		{
			if (*nb)
				return 1;
		}
		else if (!u_space(c) && ++*nb >= XR_TITLE_MAX)
			return 1;
	}
	return 0;
}

/* unwrapPasted: each <pasted_content id="k">\n?…\n?</pasted_content id="k">
** becomes its text; in place (the output never passes the input), the new
** length returned. It stops once the title is settled: an opener with no
** close scans to the end, and only a few fit before that (QA 1.44 MED-3). */
static size_t
unwrap(char *s, size_t n, size_t cap)
{
	static const char open[] = "<pasted_content id=\"";
	char close[96];
	size_t i = 0, k = 0, j, cs, ce, t = 0, nb = 0, a, sc = 0;
	const char *e;
	int miss = 0;

	/* cap 0: until the title is settled; else until cap scalars are out
	** (the refs' clip, 3.1), after at most 16 openers with no closer */
	while (i < n && (cap ? sc < cap : !settled(s, k, &t, &nb)))
	{
		if (s[i] == '<' && i + sizeof open - 1 <= n && miss < 16 &&
		    !memcmp(s + i, open, sizeof open - 1))
		{
			j = i + sizeof open - 1;
			cs = j;
			while (j < n && j - cs < 65 &&
			       (isalnum((unsigned char)s[j]) || s[j] == '_' ||
			        s[j] == '-'))
				j++;
			if (j > cs && j - cs <= 64 && j + 1 < n && s[j] == '"' &&
			    s[j + 1] == '>')
			{
				snprintf(close, sizeof close, "</pasted_content id=\"%.*s\">",
				         (int)(j - cs), s + cs);
				cs = j + 2;
				if (cs < n && s[cs] == '\n')
					cs++;
				if ((e = find(s, n, close, cs)))
				{
					ce = (size_t)(e - s);
					if (ce > cs && s[ce - 1] == '\n')
						ce--;
					memmove(s + k, s + cs, ce - cs);
					if (cap)
						sc += scalars(s + k, ce - cs);
					k += ce - cs;
					i = (size_t)(e - s) + strlen(close);
					continue;
				}
				miss += cap != 0;
			}
		}
		/* a whole scalar, so settled() never sees half of one */
		(void)u8_next((const unsigned char *)s + i, n - i, &a);
		memmove(s + k, s + i, a);
		k += a;
		i += a;
		sc++;
	}
	return k;
}

/* ---- refs: emitting mentions and definitions ------------------------------ */

static void put_or_null(FILE *f, const char *s);
static size_t tokens_max(const char *s, size_t n);

/* s[0..n) less a scalar cut short at its end (bridge.c's dch_utf8_trim,
** kept here so the engine links alone: units, fuzz). */
static size_t
u8_cut(const char *s, size_t n)
{
	size_t k = n, want;
	unsigned char c;

	while (k > 0 && n - k < 3 && ((unsigned char)s[k - 1] & 0xc0) == 0x80)
		k--;
	if (!k || (c = (unsigned char)s[k - 1]) < 0xc0)
		return n;
	want = c >= 0xf0 ? 4 : c >= 0xe0 ? 3 : 2;
	return n - (k - 1) < want ? k - 1 : n;
}

static uint64_t
fnv(const char *s, size_t n)
{
	uint64_t h = 0xcbf29ce484222325ULL;

	while (n--)
		h = (h ^ (unsigned char)*s++) * 0x100000001b3ULL;
	return h;
}

/* A definition's identity (v2.1 6.3): its title, whitespace collapsed and
** case-folded (shortcut: ASCII folding only). */
static uint64_t
title_hash(const char *t)
{
	uint64_t h = 0xcbf29ce484222325ULL;
	const unsigned char *u = (const unsigned char *)t;

	for (; *u; u++)
		h = (h ^ (A_UP(*u) ? *u + 32 : *u)) * 0x100000001b3ULL;
	return h;
}

/* Where a field's mentions go: the sink plus what each hit carries. */
struct remit
{
	int nb;			/* #460: name and bold spans taken, own cap */
	const struct xr_sink *k;
	const char *cwd;
	const char *text;	/* the field scanned */
	uint64_t off;		/* Claude: the line's offset; shell: the seq */
	long long at;
	const char *chapter;
	uint64_t turn;		/* the chapter's prompt number, 0 unknown */
	const char *ttitle;	/* #479: that chapter's title, NULL unknown */
	const char *who, *tool;	/* user, assistant or tool (its name) */
	const char *read;	/* #517: a read-type call's (read_call) */
	uint64_t *ctr;		/* Claude: each mention its own unit */
	uint64_t unit, row;	/* shell: the block and the row */
	int left;		/* spans left in the block, -1 no cap */
	long skip;		/* the scan's oldest spans passed over (recency) */
	/* the field's code spans, for a definition anchor's one mention */
	struct cov { size_t s, e; uint64_t h; } *cov;
	size_t ncov, ccov;
	/* shell: a block's output, its lines' starts and seqs (offset, row) */
	const size_t *lpos;
	const uint64_t *lseq;
	size_t nl;
	/* the last hit's line [cls, cle) in ctext: hits arrive sorted, so a
	** line's bounds are found once, not once per span */
	const char *ctext;
	size_t cls, cle;
};

static void
rm_hit(struct remit *r, const struct xr_span *sp, const char *title,
       const char *passage, const char *rule)
{
	struct xr_hit h;
	struct xr_span c = *sp;
	size_t ls, le, from = 0;

	if (r->ctext == r->text && r->cls <= sp->s && sp->e <= r->cle)
		ls = r->cls, le = r->cle;
	else
	{
		/* text[cle] is the '\n' ending the cached line */
		if (r->ctext == r->text && sp->s > r->cle)
			from = r->cle + 1;
		for (ls = sp->s; ls > from && r->text[ls - 1] != '\n'; ls--)
			;
		for (le = sp->e; r->text[le] && r->text[le] != '\n'; le++)
			;
		r->ctext = r->text;
		r->cls = ls;
		r->cle = le;
	}
	c.s -= ls;
	c.e -= ls;
	memset(&h, 0, sizeof h);
	h.sp = &c;
	h.line = r->text + ls;
	h.ll = le - ls;
	h.off = r->off;
	h.at = r->at;
	h.chapter = r->chapter;
	h.turn = r->turn;
	h.ttitle = r->ttitle;
	h.who = r->who;
	h.tool = r->tool;
	h.read = r->read;
	h.cwd = r->cwd;
	if (title)
	{
		h.title = title;
		h.passage = passage;
		h.rule = rule;
	}
	if (r->ctr)
		h.unit = h.row = ++*r->ctr;
	else
	{
		h.unit = r->unit;
		h.row = r->row;
	}
	if (r->nl)
	{
		size_t lo = 0, hi = r->nl;

		while (hi - lo > 1)
			if (r->lpos[(lo + hi) / 2] <= sp->s)
				lo = (lo + hi) / 2;
			else
				hi = (lo + hi) / 2;
		h.off = h.row = r->lseq[lo];
	}
	r->k->hit(r->k->ctx, &h);
}

static void
cov_add(struct remit *r, const struct xr_span *sp)
{
	if (r->ncov == r->ccov)
	{
		size_t nc = r->ccov ? r->ccov * 2 : 16;
		struct cov *v = realloc(r->cov, nc * sizeof *v);

		if (v)
		{
			r->cov = v;
			r->ccov = nc;
		}
	}
	if (r->ncov < r->ccov)
	{
		r->cov[r->ncov].s = sp->s;
		r->cov[r->ncov].e = sp->e;
		r->cov[r->ncov++].h = fnv(sp->key, strlen(sp->key));
	}
}

/* A span recorded for coverage only (a command scanned again at its result). */
static int
cov_span(void *ctx, const struct xr_span *sp)
{
	cov_add(ctx, sp);
	return 0;
}

/* A file key still relative: seen before any line carried a cwd (LOW-7),
** so no --ref can name it. Dropped, not held: a cwd seen later may not be
** the one it was written in. */
static int
rel_file(const struct xr_span *sp)
{
	const char *t = xr_span_text(sp);

	return sp->shape == XR_FILE && t[0] != '/' && t[0] != '~';
}

static int
rm_span(void *ctx, const struct xr_span *sp)
{
	struct remit *r = ctx;

	if (!r->left)
		return 1;
	if (rel_file(sp))
		return 0;
	/* #460: names and bold never take a machine ref's or identifier's
	** room. shortcut: a block's first XR_SPANS are kept, not its newest;
	** recency first if a block that long shows up */
	if (sp->rule == 'N' || sp->rule == 'B')
	{
		if (r->nb++ < XR_SPANS)
			rm_hit(r, sp, NULL, NULL, NULL);
		return 0;
	}
	if (r->skip > 0)
	{
		r->skip--;
		return 0;
	}
	if (r->left > 0)
		r->left--;
	cov_add(r, sp);
	rm_hit(r, sp, NULL, NULL, NULL);
	return 0;
}

static int
rm_count(void *ctx, const struct xr_span *sp)
{
	if (!rel_file(sp) && sp->rule != 'N' && sp->rule != 'B')
		(*(long *)ctx)++;
	return 0;
}

/* #942: spans held until the scan's end, the newest max of them (a ring) */
struct hold
{
	struct held { size_t at; struct xr_span sp; } *v;
	size_t n, cap, max;	/* n: every one added */
};

struct keep
{
	struct hold ref, name;
	size_t at;		/* the scan's next span's number */
	int oom;
};

static int
hold_add(struct hold *h, const struct xr_span *sp, size_t at)
{
	size_t k = h->n % h->max;

	if (k == h->cap)
	{
		size_t nc = h->cap ? h->cap * 2 : 8;
		struct held *v = realloc(h->v, (nc < h->max ? nc : h->max) * sizeof *v);

		if (!v)
			return -1;
		h->v = v;
		h->cap = nc < h->max ? nc : h->max;
	}
	h->v[k].at = at;
	h->v[k].sp = *sp;
	h->n++;
	return 0;
}

/* What rm_span will take: the newest refs, the first names and bolds */
static int
rm_keep(void *ctx, const struct xr_span *sp)
{
	struct keep *k = ctx;
	int name = sp->rule == 'N' || sp->rule == 'B';

	/* the scan can bring one more after it was told to stop */
	if (k->oom)
		return 1;
	if (rel_file(sp) || (name && k->name.n == k->name.max))
		return 0;
	k->oom = hold_add(name ? &k->name : &k->ref, sp, k->at++) < 0;
	return k->oom;
}

/* The spans held, in the scan's order, to rm_span */
static void
rm_replay(struct remit *r, const struct keep *k)
{
	const struct hold *a = &k->ref, *b = &k->name;
	size_t i = a->n > a->max ? a->n - a->max : 0, j = 0;

	while (i < a->n || j < b->n)
	{
		const struct held *h;

		if (j == b->n || (i < a->n && a->v[i % a->max].at < b->v[j].at))
			h = &a->v[i++ % a->max];
		else
			h = &b->v[j++];
		if (rm_span(r, &h->sp))
			break;
	}
}

/* Every span of text[0..n) in mode to the sink; text NUL-terminated. Past
** left spans the newest are kept (recency first): the scan's spans are held,
** then replayed (#942). Without memory for that, a counting pass finds how
** many oldest to skip. */
static struct xr_index *ix_of(const struct xr_sink *k);
static void ix_hit(void *ctx, const struct xr_hit *h);
static void ix_word(void *ctx, const char *w, size_t l, int code);

static void
rm_scan(struct remit *r, const char *text, size_t n, int mode)
{
	struct keep k = { .ref.max = r->left > 0 ? (size_t)r->left : 0,
	                  .name.max = XR_SPANS };
	long all = 0;

	r->text = text;
	r->ctext = NULL;
	r->ncov = 0;
	r->skip = 0;
	r->nb = 0;
	if (r->left > 0)
		(void)xr_grammar(text, n, mode, r->cwd, rm_keep, &k);
	if (r->left > 0 && !k.oom)
		rm_replay(r, &k);
	else
	{
		if (r->left > 0)
		{
			(void)xr_grammar(text, n, mode, r->cwd, rm_count, &all);
			if (all > r->left)
				r->skip = all - r->left;
		}
		(void)xr_grammar(text, n, mode, r->cwd, rm_span, r);
	}
	free(k.ref.v);
	free(k.name.v);
	/* #460: an index learns the prose's lowercase words: a capitalised
	** word also said lowercase is a common word, no name */
	if ((mode & XR_TERMS) && ix_of(r->k))
		prose_words(text, n, (mode & ~XR_TERMS) == XR_MD, ix_word,
		            ix_of(r->k));
}

/* ---- refs: definitions (v2.1 4.2-4.3) ------------------------------------- */

/* A command's words, unquoted (a small sh reading: '…', "…", \x), with
** their raw byte range; operators (| ; & < > ( ) and an unquoted newline)
** are words of their own. \ newline is a blank, or nothing inside a word;
** a # starting a word is a comment to the line's end; each here-doc's body,
** in order, is skipped to its delimiter line (a trailing CR ignored); a <<
** inside (( )), $(( )), $[ ] or a[ ]= is two < (a shift); in ${…} and
** $[…] an operator or a blank is the word's. hx: a body sh expands ($(…)
** or ` under an unquoted delimiter), or a ${ or $[ left open at a newline or
** the end (it would hide the commands after it); hb/he: the body of the here-doc whose
** delimiter is that word. bq: an unquoted ` is an operator too. */
#define SW_MAX 256	/* one word more marks a command past the cap */
struct sw
{
	char *b;
	size_t n;
	size_t off[SW_MAX + 1], rs[SW_MAX + 1], re[SW_MAX + 1];
	size_t hb[SW_MAX + 1], he[SW_MAX + 1];
	char op[SW_MAX + 1];
	int hx;
};

static int is_assign(const char *s);

/* The word just before a < (no blank between) opens a subscript at a
** command's start, past assignments: a[1<<1]=5 and x=1 a[1<<1]=5 are
** arithmetic, no here-doc (LOW-X5, X10). */
static int
arr_open(const struct sw *w)
{
	const char *p;
	size_t k;

	if (!w->n || w->op[w->n - 1] || w->re[w->n - 1] != w->rs[w->n])
		return 0;
	for (k = w->n - 1; k && !w->op[k - 1] && is_assign(w->b + w->off[k - 1]);
	     k--)
		;
	if (k && !w->op[k - 1])
		return 0;
	p = w->b + w->off[w->n - 1];
	if (!A_AL((unsigned char)*p) && *p != '_')
		return 0;
	while (A_ALNUM((unsigned char)*p) || *p == '_')
		p++;
	return *p == '[' && !strchr(p, ']');
}

static void
shell_words(const char *c, size_t cl, struct sw *w, int bq)
{
	size_t i = 0, o = 0, hd = 0, j, dl, b0, k, dk;
	const char *d, *ops = bq ? "|;&<>()`" : "|;&<>()";
	int bl, dash, uq, ar = 0, an, sx = 0, bd = 0, bk = 0;
	unsigned long ps = 0;	/* open ('s, 1 for a $(: a bit each */

	w->n = 0;
	w->hx = 0;
	if (!(w->b = malloc(cl + SW_MAX + 2)))
		return;	/* a word adds at most its NUL to the bytes it reads */
	while (i < cl && w->n <= SW_MAX)
	{
		for (b0 = i, bl = 0;
		     i < cl && (c[i] == ' ' || c[i] == '\t' || c[i] == '\r' ||
		                (c[i] == '\\' && i + 1 < cl && c[i + 1] == '\n'));
		     i += 1 + (c[i] == '\\'))
			bl |= c[i] == ' ' || c[i] == '\t';
		if (i >= cl)
			break;
		if (c[i] == '#' && (bl || !w->n || (w->op[w->n - 1] && !sx) ||
		                    w->re[w->n - 1] != b0))
		{
			/* a comment: not after a word's CR or \ newline (sh reads
			** that # as the word's) */
			while (i < cl && c[i] != '\n')
				i++;
			continue;
		}
		if (c[i] == '\n')
		{
			/* a newline ends the command, like ';' (one after an operator
			** or at the start does not); each here-doc's body follows it,
			** in the order of their << */
			w->rs[w->n] = i++;
			for (k = hd ? hd - 1 : w->n; k < w->n; k++)
			{
				if (w->op[k] || !w->op[k - 1] ||
				    strcmp(w->b + w->off[k - 1], "<<"))
					continue;
				i += k >= hd && i < cl && c[i] == '\n';	/* a later body */
				/* <<-EOF and <<- EOF (not << -EOF or <<'-EOF') */
				dash = w->re[k - 1] == w->rs[k] && c[w->rs[k]] == '-';
				dk = k + (dash && !w->b[w->off[k] + 1] && k + 1 < w->n &&
				          !w->op[k + 1]);
				d = w->b + w->off[dk] + (dk == k && dash);
				for (j = w->rs[dk];
				     j < w->re[dk] && !strchr("'\"\\", c[j]); j++)
					;
				uq = j == w->re[dk];	/* sh expands the body */
				for (b0 = w->hb[k] = w->he[k] = i, dl = strlen(d); i < cl;
				     i = j + 1)
				{
					w->he[k] = i;	/* the body ends before this line */
					for (; dash && i < cl && c[i] == '\t'; i++)
						;	/* <<- strips leading tabs */
					for (j = i; j < cl && c[j] != '\n'; j++)
						;
					if (j - i - (j > i && c[j - 1] == '\r') == dl &&
					    !memcmp(c + i, d, dl))
					{
						i = j;	/* its own newline follows an operator */
						break;
					}
				}
				if (i > cl)
					i = w->he[k] = cl;	/* no delimiter line: not c[cl] */
				for (; uq && b0 < i; b0++)
					w->hx |= c[b0] == '`' ||
					         (c[b0] == '$' && b0 + 1 < i && c[b0 + 1] == '(');
			}
			hd = ar = sx = 0;
			for (j = i; j < cl && strchr(" \t\r\n", c[j]); j++)
				;
			if (j >= cl)
				break;	/* a trailing newline ends nothing */
			if (!w->n || w->op[w->n - 1])
				continue;
			w->off[w->n] = o;
			w->op[w->n] = 1;
			w->b[o++] = '\n';
			w->b[o++] = '\0';
			w->re[w->n] = w->rs[w->n] + 1;
			w->n++;
			continue;
		}
		w->rs[w->n] = i;
		w->off[w->n] = o;
		w->hb[w->n] = w->he[w->n] = 0;
		w->op[w->n] = strchr(ops, c[i]) != NULL && c[i];
		if (w->op[w->n])
		{
			/* (( and $((: arithmetic, where 1<<2 is no here-doc */
			if (strchr("()", c[i]) && w->n && w->op[w->n - 1] &&
			    w->re[w->n - 1] == i && c[i - 1] == c[i])
				ar += c[i] == '(' ? 1 : -(ar > 0);
			/* a # right after the ) of a $(, $((, <( or >( is the word's
			** (LOW-X4, X10) */
			sx = c[i] == ')' && (ps & 1);
			if (c[i] == ')' || c[i] == '(')
				ps = c[i] == ')' ? ps >> 1 : ps << 1 | (i && w->n &&
				     w->re[w->n - 1] == i && (w->op[w->n - 1] ?
				     strchr("<>", c[i - 1]) && !w->b[w->off[w->n - 1] + 1] :
				     c[i - 1] == '$'));
			w->b[o++] = c[i++];
			if (i < cl && c[i] == c[i - 1] && strchr("&|<>", c[i]) &&
			    (c[i] != '<' || (!ar && !arr_open(w))))
				w->b[o++] = c[i++];
			/* >&, <&, >|, <>, &>, &>>: one redirect operator */
			if (i < cl && strchr("<>", c[i - 1]) &&
			    (c[i] == '&' || (c[i] == '|' && c[i - 1] == '>') ||
			     (c[i] == '>' && c[i - 1] == '<' && o - w->off[w->n] == 1)))
				w->b[o++] = c[i++];
			else if (i < cl && c[i] == '>' && c[i - 1] == '&' &&
			         o - w->off[w->n] == 1)
			{
				w->b[o++] = c[i++];
				if (i < cl && c[i] == '>')
					w->b[o++] = c[i++];
			}
		}
		else
			for (bd = bk = 0; i < cl && c[i] != '\n' && (bd || bk ||
			     (c[i] != ' ' && c[i] != '\t' && c[i] != '\r' &&
			      !strchr(ops, c[i])));)
			{
				char q = c[i];

				/* $'…' and $"…": quotes; in $'…' a \ escapes the next byte
				** (its value is not read) */
				an = q == '$' && i + 1 < cl && c[i + 1] == '\'';
				if (q == '$' && i + 1 < cl && (an || c[i + 1] == '"'))
					q = c[++i];
				if (q == '\'' || q == '"')
				{
					for (i++; i < cl && c[i] != q; i++)
					{
						if ((q == '"' || an) && c[i] == '\\' && i + 1 < cl &&
						    c[++i] == '\n' && !an)
							continue;	/* \ newline: nothing */
						w->b[o++] = c[i];
					}
					i += i < cl;
				}
				else if (q == '\\' && i + 1 < cl)
				{
					if (c[i + 1] != '\n')
						w->b[o++] = c[i + 1];	/* \ newline: nothing */
					i += 2;
				}
				else
				{
					/* ${…}, $[…] open to their } or ] (LOW-X4, X5); $$ is
					** a parameter */
					if (q == '$' && i + 1 < cl && strchr("${[", c[i + 1]) &&
					    c[i + 1])
					{
						bd += c[i + 1] == '{';
						bk += c[i + 1] == '[';
						w->b[o++] = c[i++];
					}
					else if (q == '}' && bd)
						bd--;
					else if (q == ']' && bk)
						bk--;
					w->b[o++] = c[i++];
				}
			}
		w->hx |= bd || bk;
		w->b[o++] = '\0';
		if (!hd && !w->op[w->n] && w->n && w->op[w->n - 1] &&
		    !strcmp(w->b + w->off[w->n - 1], "<<"))
			hd = w->n + 1;	/* the line's first here-doc delimiter word */
		w->re[w->n++] = i;
	}
}

#define SWD(w, k) ((w)->b + (w)->off[k])

static int
is_assign(const char *s)
{
	const char *p = s;

	if (!A_AL((unsigned char)*p) && *p != '_')
		return 0;
	while (A_ALNUM((unsigned char)*p) || *p == '_')
		p++;
	return *p == '=';
}

/* Words that only run the command after them (also by GNU's g name on
** macOS: gtimeout), the letters of their options that take a value (`sudo
** -u root cat`, `sudo -iu root cat`, `xargs -n 1 rg`), the long ones
** (`sudo --user root cat`), and the words they take before it (timeout's
** duration, flock's lock file, chrt's priority, taskset's mask, su's user,
** script's file); -1: they run the rest as one shell line (`eval`,
** `watch`; `flock f -c '…'`, `su u -c '…'`, `script -c '…' f`). */
static const struct { const char *w, *argopt; int pos; const char *argl; }
wraps[] = {
	{ "sudo", "ugCDhprTtUR", 0, " user group close-from chdir host prompt role"
	  " type command-timeout other-user chroot " },
	{ "env", "uSCP", 0, " unset chdir " }, { "command", "", 0, "" },
	{ "xargs", "IJLnPsEdaR", 0, " arg-file delimiter max-args max-procs"
	  " max-chars process-slot-var " },
	{ "nice", "n", 0, " adjustment " }, { "time", "", 0, "" },
	{ "nohup", "", 0, "" }, { "doas", "auC", 0, "" }, { "exec", "a", 0, "" },
	{ "stdbuf", "ioe", 0, " input output error " },
	{ "timeout", "sk", 1, " signal kill-after " }, { "eval", "", -1, "" },
	{ "watch", "nq", -1, " interval equexit " }, { "builtin", "", 0, "" },
	{ "setsid", "", 0, "" }, { "busybox", "", 0, "" },
	{ "flock", "wE", 1, " timeout wait conflict-exit-code " },
	{ "ionice", "cnpPu", 0, " class classdata pid pgid uid " },
	{ "chrt", "DPT", 1, " sched-runtime sched-period sched-deadline " },
	{ "taskset", "", 1, "" },
	{ "su", "cCgGsw", 1, " group supp-group shell whitelist-environment " },
	{ "script", "cEIOBTmo", 1, " log-in log-out log-io log-timing echo"
	  " logging-format output-limit " },
	{ 0, 0, 0, 0 }
};

static const char *base(const char *s);
static int in_list(const char *s, const char *const *v);

/* The first command word of the simple command w[k..e): past env
** assignments, redirects, reserved words and the wraps with their
** options. e when there is none. *line: the words from it on, *line - 1
** bytes into it, are one shell line (`eval …`, `watch …`, `env -S '…'`,
** `env -S'…'`, `env --split-string=…`); negative: that word alone is
** (`su -c '…' u`, `script -c '…' f`, `flock f -c '…'`). *cd: the directory
** `env -C d`, `sudo -D d` or their --chdir run it in ("" when a later one is
** relative; su -, -l, --login: "~"). */
static size_t
cmd_head(const struct sw *w, size_t k, size_t e, int *line, const char **cd)
{
	static const char *const resv[] = { "{", "!", "if", "then", "elif",
	                                    "else", "do", "while", "until",
	                                    "coproc", "function", 0 };
	const char *o, *a, *v, *ll;
	char lb[40], dl;
	size_t j, n;
	int p, sl, again;

	*line = 0;
	*cd = NULL;
	while (k < e)
	{
		o = SWD(w, k);
		if (w->op[k] || (k + 1 < e && w->op[k + 1] && o[0] >= '0' &&
		                 o[0] <= '9' && !o[strspn(o, "0123456789")] &&
		                 w->re[k] == w->rs[k + 1]))
		{
			/* < f cat, 2>/dev/null cat: the redirect and its target */
			k += 1 + !w->op[k];
			k += k < e && !w->op[k];
			continue;
		}
		if (is_assign(o) || in_list(o, resv))
		{
			/* function f { …; }, coproc N { …; }: the name runs nothing */
			k++;
			k += !strcmp(o, "function") ||
			     (!strcmp(o, "coproc") && k + 1 < e && !w->op[k + 1] &&
			      in_list(SWD(w, k + 1), resv));
			continue;
		}
		for (o = base(o), j = 0; wraps[j].w && strcmp(o, wraps[j].w) &&
		     (o[0] != 'g' || strcmp(o + 1, wraps[j].w)); j++)
			;
		if (!wraps[j].w)
			return k;
		k++;
		again = 0;
	opts:
		for (; k < e && (o = SWD(w, k))[0] == '-'; k++)
		{
			if (!strcmp(o, "--"))
			{
				k++;
				break;
			}
			/* su -, -l, --login: in the target's home, as sudo -i */
			if (!strcmp(wraps[j].w, "su") &&
			    (!strcmp(o, "-") || !strcmp(o, "--login") ||
			     (o[1] != '-' &&
			      memchr(o + 1, 'l', strcspn(o + 1, wraps[j].argopt)))))
				*cd = *cd ? "" : "~";
			/* env -S, -iS'…', --split-string[=…]: the rest is a line; su
			** -c, -lc'…', --command[=…] and script's alike: that word */
			sl = !strcmp(wraps[j].w, "env") ? 1 :
			     !strcmp(wraps[j].w, "su") || !strcmp(wraps[j].w, "script") ?
			     -1 : 0;
			ll = sl > 0 ? "--split-string" : "--command";
			n = strlen(ll);
			a = o[1] == '-' ? NULL : o + 1 + strcspn(o + 1, wraps[j].argopt);
			a = !sl ? NULL :
			    !strncmp(o, ll, n) && (!o[n] || o[n] == '=') ? o + n + !!o[n] :
			    a && *a && strchr(sl > 0 ? "S" : "cC", *a) ? a + 1 : NULL;
			if (a && *a)
			{
				*line = sl * (1 + (int)(a - o));
				return k;
			}
			if (a)
			{
				*line = sl * (k + 1 < e);
				return k + 1;
			}
			/* -u root, -iu root (not -uroot); --user root (not --user=) */
			a = o[1] == '-' ? NULL : o + 1 + strcspn(o + 1, wraps[j].argopt);
			/* env -C d, -Cd, --chdir d, --chdir=d; sudo -D d alike; sudo
			** -i, --login: in the target's home (LOW-X9) */
			dl = !strcmp(wraps[j].w, "env") ? 'C' :
			     !strcmp(wraps[j].w, "sudo") ? 'D' : 0;
			v = !dl ? NULL : a && *a == dl ?
			    (a[1] ? a + 1 : k + 1 < e ? SWD(w, k + 1) : NULL) :
			    !strcmp(o, "--chdir") && k + 1 < e ? SWD(w, k + 1) :
			    !strncmp(o, "--chdir=", 8) ? o + 8 :
			    dl == 'D' && (!strcmp(o, "--login") ||
			                  (a && memchr(o + 1, 'i', (size_t)(a - o - 1)))) ?
			    "~" : NULL;
			if (v)
				*cd = *cd && v[0] != '/' ? "" : v;
			if ((a && *a && !a[1]) ||
			    (!a && snprintf(lb, sizeof lb, " %s ", o + 2) < (int)sizeof lb &&
			     strstr(wraps[j].argl, lb)))
				k++;
			/* macOS script -t 0 f (util-linux -t takes none apart) */
			else if (!strcmp(wraps[j].w, "script") && a && !*a &&
			         a[-1] == 't' && k + 1 < e && !w->op[k + 1] &&
			         SWD(w, k + 1)[0] &&
			         !SWD(w, k + 1)[strspn(SWD(w, k + 1), "0123456789")])
				k++;
		}
		for (p = again ? 0 : wraps[j].pos; p > 0 && k < e; p--)
			k++;
		/* su u -lc '…', script f -qc '…': getopt permutes (LOW-X26) */
		if (!again && (!strcmp(wraps[j].w, "su") ||
		               !strcmp(wraps[j].w, "script")) &&
		    k < e && !w->op[k] && SWD(w, k)[0] == '-')
		{
			again = 1;
			goto opts;
		}
		if ((!strcmp(wraps[j].w, "flock") || !strcmp(wraps[j].w, "su") ||
		     !strcmp(wraps[j].w, "script")) && k + 1 < e &&
		    (!strcmp(SWD(w, k), "-c") || !strcmp(SWD(w, k), "--command")))
		{
			*line = -1;	/* flock f -c '…', su u -c '…', script f -c '…' */
			return k + 1;
		}
		if (wraps[j].pos < 0)
		{
			*line = k < e;
			return k;
		}
	}
	return e;
}

static const char *
base(const char *s)
{
	const char *b = strrchr(s, '/');

	return b ? b + 1 : s;
}

static int
in_list(const char *s, const char *const *v)
{
	for (; *v; v++)
		if (!strcmp(s, *v))
			return 1;
	return 0;
}

/* An absolute or ~ path outside cwd (exclusion #1); no cwd: outside. */
static int
outside(const char *p, const char *cwd)
{
	char a[XR_KEY_MAX + 1], b[XR_KEY_MAX + 1], t[XR_PATH_MAX + 8];
	const char *h = getenv("HOME");
	size_t al, bl;

	if (p[0] == '~')
	{
		if (!h || h[0] != '/' || (p[1] && p[1] != '/') ||
		    snprintf(t, sizeof t, "%s%s", h, p + 1) >= (int)sizeof t)
			return 1;
		p = t;
	}
	if (!cwd || cwd[0] != '/' ||
	    !(al = path_norm(p, strlen(p), NULL, a, sizeof a)) ||
	    !(bl = path_norm(cwd, strlen(cwd), NULL, b, sizeof b)))
		return 1;
	if (bl == 1)
		return 0;	/* cwd "/" */
	return !(al >= bl && !memcmp(a, b, bl) && (a[bl] == '\0' || a[bl] == '/'));
}

/* A printed file argument from outside cwd (exclusion #1): one whose value
** only the shell knows ($, `), or a path that leaves cwd once made absolute
** against cur, the directory after any cd (lost: a cd went somewhere
** unknown). With no cwd at all, only a leading .. leaves it. */
static int
arg_outside(const char *a, const char *cur, int lost, const char *cwd)
{
	char n[XR_KEY_MAX + 1];

	if (strpbrk(a, "$`"))
		return 1;
	if (a[0] == '/' || a[0] == '~')
		return outside(a, cwd);
	if (lost || !path_norm(a, strlen(a), cur, n, sizeof n))
		return 1;
	if (n[0] == '/')
		return outside(n, cwd);
	return !strcmp(n, "..") || !strncmp(n, "../", 3);
}

/* Word k opens (1) or closes (-1) a group whose commands share its
** stdin: ( ), { }, if … fi, while|until|for|select … done, case … esac. */
static int
sh_group(const struct sw *w, size_t k)
{
	static const char *const open[] = { "{", "if", "while", "until", "for",
	                                    "select", "case", 0 };
	static const char *const pre[] = { "{", "!", "if", "then", "elif", "else",
	                                   "do", "while", "until", 0 };
	static const char *const shut[] = { "}", "fi", "done", "esac", 0 };
	const char *o = SWD(w, k);

	if (w->op[k])
		return !strcmp(o, "(") - !strcmp(o, ")");
	if (k && (w->op[k - 1] ? strpbrk(SWD(w, k - 1), "<>") != NULL :
	          !in_list(SWD(w, k - 1), pre)))
		return 0;	/* not at a command's start */
	return in_list(o, open) - in_list(o, shut);
}

/* The command whose first word is h, up to e, reads a pipe or a group's <
** on stdin: … | sh, … | (sh), … | { cd d && sh; }, (sh) < f, { sh; } < f;
** not the | of an earlier command (… | tail; sh: NIT-X4). */
static int
sh_fed(const struct sw *w, size_t h, size_t e)
{
	size_t k, j;
	int d, l, g;

	/* back to the operator before it, or before each group it is in */
	for (k = h, d = l = 0; k-- > 0;)
		if ((g = sh_group(w, k)) < 0)
			d++;
		else if (g > 0 && d)
			d--;
		else if (g > 0)
			l = 0;	/* a group it is in: the operator before that */
		else if (!d && !l && w->op[k] && !strpbrk(SWD(w, k), "<>"))
		{
			if (!strcmp(SWD(w, k), "|") ||
			    (!strcmp(SWD(w, k), "&") && k && w->op[k - 1] &&
			     !strcmp(SWD(w, k - 1), "|") && w->re[k - 1] == w->rs[k]))
				return 1;	/* | or |& */
			l = 1;	/* a ; && || & or newline: the group's stdin, if any */
		}
	/* on to each group's closer and its redirects */
	for (k = e, d = 0; k < w->n; k++)
		if (sh_group(w, k) > 0)
			d++;
		else if (sh_group(w, k) < 0 && d)
			d--;
		else if (sh_group(w, k) < 0)
			for (j = k + 1; j < w->n &&
			     (!w->op[j] || strpbrk(SWD(w, j), "<>")); j++)
				if (w->op[j] && strchr(SWD(w, j), '<'))
					return 1;
	return 0;
}

/* X_SUB: found only inside $(…) or backquotes, whose output is the outer
** command's input: D3 (argv) still applies */
enum { X_NONE, X_QUOTE = 1, X_DIFF = 3, X_LIST = 4, X_SUB = 8 };

/* lost after a cd to a from cur (1: somewhere unknown; 2, xargs, kept), the
** directory it went to in db */
static int
cd_to(const char *a, const char *cur, int lost, char *db)
{
	return (lost & 2) | (!a[0] || a[0] == '~' || a[0] == '-' || a[0] == '+' ||
	       strpbrk(a, "$`") ||
	       !path_norm(a, strlen(a), lost ? NULL : cur, db, XR_KEY_MAX + 1) ||
	       db[0] != '/');
}

/* excluded() on cmd run in cur (lost: 1 unknown, 2 under xargs, whose
** files come from its input), depth sh -c levels in. */
static int
excl_in(const char *cmd, size_t cl, const char *cwd, const char *cur,
        int lost, int depth)
{
	static const char *const list[] = { "rg", "grep", "egrep", "fgrep", "ag",
	                                    "ack", "fd", "find", "ls", 0 };
	static const char *const print[] = { "cat", "head", "tail", "bat",
	                                     "less", "awk", "nl", "more", "sed",
	                                     "jq", "tac", "sort", "cut", "zcat",
	                                     "gzcat", "batcat", "glow", "yq",
	                                     "uniq", "rev", "column", "fold",
	                                     "fmt", 0 };
	static const char *const shells[] = { "sh", "bash", "zsh", "dash", "ksh",
	                                      "fish", "ash", "mksh", "csh", "tcsh",
	                                      "yash", "rbash", "posh", 0 };
	static const char *const closers[] = { "done", "fi", "esac", "}", 0 };
	struct sw w;
	char cdb[XR_KEY_MAX + 1], edb[XR_KEY_MAX + 1], q;
	size_t s, e, h, k, sub, i, j, t, end;
	int r = X_NONE, sr = X_NONE, x, skip, line, rd, xa, xw, slost = -1;
	const char *c0, *a, *dir, *scur = NULL;

	shell_words(cmd, cl, &w, 0);
	if (!w.b || w.n > SW_MAX)
	{
		free(w.b);
		return X_LIST;	/* no memory, or words past SW_MAX unseen */
	}
	if (w.hx)
		r = X_LIST;	/* $(…) in a body sh expands, an open ${: not read */
	/* every simple command: split on ; & && | || ( ) and newlines */
	for (s = 0; s < w.n && !r; s = e + 1)
	{
		if (slost >= 0)
		{
			cur = scur;	/* env -C d ran only the command before in d */
			lost = slost;
			slost = -1;
		}
		for (e = s; e < w.n && !(w.op[e] && !strpbrk(SWD(&w, e), "<>"));
		     e++)
			;
		/* $(…) and `…` in quotes or a word run too, <(…) and >(…) in a
		** ${…}: their commands, classified alike (an unquoted $( is split
		** at the ( already) */
		end = e > s ? w.re[e - 1] : 0;
		for (i = e > s ? w.rs[s] : 0, q = 0; i < end && !sr; i++)
			if (cmd[i] == '\\' && q != '\'')
				i++;
			else if (!q && cmd[i] == '$' && i + 1 < end && cmd[i + 1] == '\'')
				q = cmd[i++];	/* $'…': a \ escapes, ' ends it */
			else if ((cmd[i] == '\'' && q != '"') ||
			         (cmd[i] == '"' && (!q || q == '"')))
				q = q ? 0 : cmd[i];
			else if ((!q || q == '"') && (cmd[i] == '`' ||
			         ((cmd[i] == '$' || (!q && (cmd[i] == '<' ||
			                                    cmd[i] == '>'))) &&
			          i + 1 < end && cmd[i + 1] == '(') ||
			         /* bash 5.3's ${ cmd; } and ${| cmd; } (LOW-X10) */
			         (cmd[i] == '$' && i + 2 < end && cmd[i + 1] == '{' &&
			          cmd[i + 2] && strchr(" \t\n|", cmd[i + 2]))))
			{
				t = i + 1 + (cmd[i] != '`');
				for (j = t; cmd[i] == '`' && j < end && cmd[j] != '`';
				     j += 1 + (cmd[j] == '\\'))
					;
				j = cmd[i] != '`' || j > end ? end : j;
				x = depth >= 3 ? X_LIST :
				    excl_in(cmd + t, j - t, cwd, cur, lost, depth + 1);
				sr = x & ~X_SUB;
				i = j;
			}
		/* a < source is a printed file of a printer, of a compound
		** command (done < f, } < f) and with no command ($(< f), < f) */
		for (k = s, rd = 0; k + 1 < e; k++)
			if (w.op[k] && (!strcmp(SWD(&w, k), "<") ||
			                !strcmp(SWD(&w, k), "<>")) && !w.op[k + 1] &&
			    arg_outside(SWD(&w, k + 1), cur, lost, cwd))
				rd = 1;
		h = cmd_head(&w, s, e, &line, &dir);
		/* xargs -a f, -0a f, --arg-file[=]f: f's text is its command's
		** arguments, a printed file, read after an env -C (LOW-X8) */
		for (k = s, xw = 0; k < h && !r; k++)
		{
			a = base(SWD(&w, k));
			if (!strcmp(a + (a[0] == 'g'), "xargs"))
				xw = 1;
			else if (xw && (a = SWD(&w, k))[0] == '-')
			{
				const char *p = a[1] == '-' ? "" :
				                a + 1 + strcspn(a + 1, "IJLnPsEdaR");

				a = *p == 'a' ?
				    (p[1] ? p + 1 : k + 1 < h ? SWD(&w, k + 1) : "") :
				    !strcmp(a, "--arg-file") && k + 1 < h ? SWD(&w, k + 1) :
				    !strncmp(a, "--arg-file=", 11) ? a + 11 : NULL;
				if (a && arg_outside(a, cur, lost | !!dir, cwd))
					r = X_QUOTE;
			}
		}
		if (r)
			continue;
		if (h >= e || in_list(SWD(&w, h), closers))
		{
			r = rd ? X_QUOTE : r;
			continue;
		}
		if (depth && strpbrk(SWD(&w, h), "$`"))
		{
			r = X_LIST;	/* sh -c "$x", eval "$l": unseen (LOW-X8) */
			continue;
		}
		if (dir)
		{
			/* env -C d, sudo -D d: the command runs in d, as after cd */
			scur = cur;
			slost = lost;
			lost = cd_to(dir, cur, lost, edb);
			cur = lost ? NULL : edb;
		}
		for (k = s, xa = lost & 2; k < h; k++)
		{
			a = base(SWD(&w, k));
			if (!strcmp(a + (a[0] == 'g'), "xargs"))
				xa = 2;
		}
		if (line)
		{
			/* eval/watch/env -S: the words from h on, re-read as a line;
			** su/script/flock -c: the one word */
			for (k = h; line > 0 && k + 1 < e; k++)
				w.b[w.off[k + 1] - 1] = ' ';
			a = SWD(&w, h) + (line < 0 ? -line : line) - 1;
			x = depth >= 3 ? X_LIST :
			    excl_in(a, strlen(a), cwd, cur, lost | xa, depth + 1);
			if (x & X_SUB)
				sr = sr ? sr : x & ~X_SUB;
			else
				r = x;
			continue;
		}
		c0 = base(SWD(&w, h));
		c0 += c0[0] == 'g' && (in_list(c0 + 1, list) || in_list(c0 + 1, print));
		if (!strcmp(c0, "cd") || !strcmp(c0, "pushd"))
		{
			/* later relative arguments resolve where cd went */
			for (k = h + 1; k < e && SWD(&w, k)[0] == '-' && SWD(&w, k)[1];
			     k++)
				;
			a = k < e && !w.op[k] ? SWD(&w, k) : "";
			lost = cd_to(a, cur, lost, cdb);
			cur = lost ? NULL : cdb;
			continue;
		}
		if (in_list(c0, shells) || !strcmp(c0, "source") ||
		    !strcmp(c0, "."))
		{
			/* sh -c 'cmd' (or -lc, -ec): its command, classified alike */
			for (k = h + 1, x = -1; k + 1 < e && !w.op[k]; k++)
				if (SWD(&w, k)[0] == '-' && SWD(&w, k)[1] != '-' &&
				    strchr(SWD(&w, k), 'c'))
				{
					/* options may follow -c: the command is the first
					** word past them (and past -- or -; -o takes a value) */
					for (k++; k < e && !w.op[k] && SWD(&w, k)[0] &&
					     strchr("-+", SWD(&w, k)[0]); k++)
						if (!SWD(&w, k)[1] || !strcmp(SWD(&w, k), "--"))
						{
							k++;
							break;
						}
						else
							k += SWD(&w, k)[1] != '-' &&
							     strpbrk(SWD(&w, k), "oO") != NULL;
					x = depth >= 3 || k >= e || w.op[k] ? X_LIST :
					    excl_in(SWD(&w, k), strlen(SWD(&w, k)), cwd,
					            cur, lost | xa, depth + 1);
					break;
				}
			/* no -c: sh reads its script from stdin (LOW-X2): here-doc
			** bodies and here-strings, read alike; from a pipe it is unseen */
			for (k = h + 1, t = x < 0; t && x <= 0 && k + 1 < e; k++)
				if (w.op[k] && !strcmp(SWD(&w, k), "<<") && !w.op[k + 1])
					x = depth >= 3 ? X_LIST :
					    excl_in(cmd + w.hb[k + 1], w.he[k + 1] - w.hb[k + 1],
					            cwd, cur, lost | xa, depth + 1);
				else if (w.op[k] && !strcmp(SWD(&w, k), "<<") &&
				         !strcmp(SWD(&w, k + 1), "<") && k + 2 < e &&
				         !w.op[k + 2])
					x = depth >= 3 ? X_LIST :
					    excl_in(SWD(&w, k + 2), strlen(SWD(&w, k + 2)), cwd,
					            cur, lost | xa, depth + 1);
			if (x < 0)
			{
				/* its script: past options (-o, -O, --rcfile take a value;
				** - and -- end them; -s: stdin's, the words are its args)
				** and redirects (sh 0< f, sh 2>/dev/null x.sh) */
				for (k = h + 1, t = 0; k < e; k++)
				{
					a = SWD(&w, k);
					if (w.op[k] || (k + 1 < e && w.op[k + 1] && a[0] &&
					                !a[strspn(a, "0123456789")] &&
					                w.re[k] == w.rs[k + 1]))
					{
						k += !w.op[k];
						k += k + 1 < e && !w.op[k + 1];
						continue;
					}
					if (!a[0] || !strchr("-+", a[0]))
						break;
					if (!a[1] || !strcmp(a, "--"))
					{
						k++;
						break;
					}
					t |= a[0] == '-' && a[1] != '-' && strchr(a, 's');
					k += (a[1] != '-' && strpbrk(a, "oO")) ||
					     !strcmp(a, "--rcfile") || !strcmp(a, "--init-file");
				}
				a = k < e && !w.op[k] ? SWD(&w, k) : NULL;
				for (k = s; k < e && !(w.op[k] && strchr(SWD(&w, k), '<'));
				     k++)
					;
				/* unseen (LOW-X8): sh < f, bash <(…), source /dev/stdin,
				** … | sh, … |& sh, … | (sh), (sh) < f, a bare sh inside sh
				** -c; a script named reads only its own input (NIT-X4) */
				if ((a && (!strncmp(a, "/dev/", 5) ||
				           !strncmp(a, "/proc/", 6))) ||
				    ((!a || t) && (k < e || (in_list(c0, shells) &&
				                             (depth || sh_fed(&w, h, e))))))
					x = X_LIST;
			}
			if (xa)
				x = X_LIST;	/* xargs -I{} sh -c '{}': the script its input */
			if (x > 0 && (x & X_SUB))
				sr = sr ? sr : x & ~X_SUB;
			else if (x >= 0)
				r = x;
			continue;
		}
		/* git's subcommand: past its global options */
		for (sub = h + 1; sub < e && SWD(&w, sub)[0] == '-'; sub++)
			if (!strcmp(SWD(&w, sub), "-C") || !strcmp(SWD(&w, sub), "-c"))
				sub++;
		if (sub >= e || w.op[sub])
			sub = 0;
		if (in_list(c0, list) ||
		    (!strcmp(c0, "git") && sub && !strcmp(SWD(&w, sub), "grep")))
			r = X_LIST;
		else if (!strcmp(c0, "diff") || !strcmp(c0, "patch") ||
		         (!strcmp(c0, "git") && sub &&
		          (!strcmp(SWD(&w, sub), "diff") ||
		           !strcmp(SWD(&w, sub), "show"))))
			r = X_DIFF;
		else if (!strcmp(c0, "git") && sub && !strcmp(SWD(&w, sub), "log"))
		{
			for (k = sub + 1; k < e; k++)
				if (!strcmp(SWD(&w, k), "-p") || !strcmp(SWD(&w, k), "-u") ||
				    !strcmp(SWD(&w, k), "--patch"))
					r = X_DIFF;
		}
		else
		{
			if (!in_list(c0, print))
				continue;
			if (rd || xa)
				r = X_QUOTE;	/* a < source outside, files from xargs */
			/* the file arguments: not options, not the script or filter
			** of sed, awk, jq or yq, not a > target or a << delimiter; a <
			** source is one */
			skip = !strcmp(c0, "sed") || !strcmp(c0, "awk") ||
			       !strcmp(c0, "jq") || !strcmp(c0, "yq");
			for (k = h + 1; k < e; k++)
			{
				a = SWD(&w, k);
				if (w.op[k])
					k += strchr(a, '>') || !strcmp(a, "<<");
				else if (a[0] == '-' && a[1])
					;
				else if (skip)
					skip = 0;
				else if (arg_outside(a, cur, lost, cwd))
					r = X_QUOTE;
			}
		}
	}
	free(w.b);
	return r ? r : sr ? sr | X_SUB : X_NONE;
}

/* Exclusions #1, #3 and #4 on the paired command (v2.1 4.3), over every
** simple command of it. */
static int
excluded(const char *cmd, size_t cl, const char *cwd)
{
	return excl_in(cmd, cl, cwd, cwd, 0, 0);
}

/* One definition found in a block. */
struct dres
{
	struct xr_span sp;	/* the key; s/e its anchor in out (or cmd) */
	int incmd;
	int ind2;		/* D2: s/e in dsrc.d2out when that is set */
	const char *rule;
	char title[XR_TITLE_MAX * 4 + 1];
	char *passage;
};

struct dset
{
	struct dres *v;
	size_t n, cap;
};

static struct dres *
dpush(struct dset *d)
{
	if (d->n == d->cap)
	{
		size_t nc = d->cap ? d->cap * 2 : 8;
		struct dres *v = realloc(d->v, nc * sizeof *v);

		if (!v)
			return NULL;
		d->v = v;
		d->cap = nc;
	}
	memset(&d->v[d->n], 0, sizeof d->v[d->n]);
	return &d->v[d->n++];
}

static void
dfree(struct dset *d)
{
	size_t k;

	for (k = 0; k < d->n; k++)
		free(d->v[k].passage);
	free(d->v);
	memset(d, 0, sizeof *d);
}

/* A passage: the scalars of s[0..n), at most XR_PASSAGE, malloc'd. */
static char *
passage_of(const char *s, size_t n)
{
	size_t l;
	const char *t = trim(s, &n);
	char *p;

	l = clip(t, n, XR_PASSAGE);
	if (!l || !(p = malloc(l + 1)))
		return NULL;
	memcpy(p, t, l);
	p[l] = '\0';
	return p;
}

/* The id part of a key (D2, D4): n for #n / repo#n / owner/repo#n, the
** whole text for KEY-N. */
static const char *
id_part(const struct xr_span *sp)
{
	const char *t = xr_span_text(sp), *h = strrchr(t, '#');

	return sp->shape == XR_TICKET ? t : h ? h + 1 : t;
}

struct idm
{
	const char *v;
	size_t vl;
	struct xr_span sp;
	int found;
};

static int
idm_span(void *ctx, const struct xr_span *sp)
{
	struct idm *m = ctx;
	const char *ip = id_part(sp);

	if ((sp->shape == XR_TICKET || sp->shape == XR_ISSUE ||
	     sp->shape == XR_PULL) && strlen(ip) == m->vl &&
	    !memcmp(ip, m->v, m->vl))
	{
		m->sp = *sp;
		m->found = 1;
		return 1;
	}
	return 0;
}

/* D2/D4's key for an id value v: a ref on the command line whose id part
** equals it; else #v for digits; else v itself when rule T matches it. */
static int
id_resolve(const char *v, size_t vl, const char *cmd, size_t cl,
           const char *cwd, struct xr_span *sp)
{
	struct idm m = { v, vl, { 0 }, 0 };
	char t[16];
	size_t k;

	if (!vl || vl > 64)
		return 0;
	sp->full[0] = '\0';	/* the r_ticket path sets no full (#147) */
	if (cmd)
		(void)grammar(cmd, cl, XR_PLAIN, R_ANCHOR, cwd, idm_span, &m);
	if (m.found)
	{
		*sp = m.sp;
		return 1;
	}
	for (k = 0; k < vl && A_DIG((unsigned char)v[k]); k++)
		;
	if (k == vl && vl <= 7)
	{
		t[0] = '#';
		memcpy(t + 1, v, vl);
		sp->rule = 'H';
		return span_key(sp, XR_ISSUE, t, vl + 1, 0);
	}
	return r_ticket(v, vl, 0, sp) == vl;
}

/* The output's lines: [ls, le) each, '\r' off, and whether a fence holds it
** (exclusion #2). */
struct olines
{
	size_t n;
	size_t *ls, *le;
	char *fence;
};

static int
olines(const char *s, size_t n, struct olines *o)
{
	size_t k = 0, i = 0, cnt = 1, fl = 0;
	char fc = 0;
	int in = 0;

	for (i = 0; i < n; i++)
		cnt += s[i] == '\n';
	o->ls = malloc(cnt * sizeof *o->ls);
	o->le = malloc(cnt * sizeof *o->le);
	o->fence = malloc(cnt);
	if (!o->ls || !o->le || !o->fence)
		return -1;
	for (i = 0; i <= n && k < cnt; k++)
	{
		size_t e = line_end(s, n, i);

		o->ls[k] = i;
		o->le[k] = e > i && s[e - 1] == '\r' ? e - 1 : e;
		if (in)
		{
			o->fence[k] = 1;
			if (fence_close(s, n, i, fc, fl))
				in = 0;
		}
		else
			o->fence[k] = in = fence_open(s, n, i, &fc, &fl);
		i = e + 1;
	}
	o->n = k;
	return 0;
}

static void
olines_free(struct olines *o)
{
	free(o->ls);
	free(o->le);
	free(o->fence);
}

/* The rest of a heading or a title value as a title. */
static void
title_of(const char *s, size_t n, char *out)
{
	xr_title(s, n | XR_WHOLE, out, XR_TITLE_MAX * 4 + 1);
}

/* s[i..n) starts with p, ASCII case folded */
static int
ci_at(const char *s, size_t n, size_t i, const char *p)
{
	size_t l = strlen(p);

	return n - i >= l && !strncasecmp(s + i, p, l);
}

/* s[i..n) starts with the tag name p and the name ends there: a '>', a '/'
** or a blank follows (#539: `<bodyguard` is no `<body`) */
static int
ci_tag(const char *s, size_t n, size_t i, const char *p)
{
	size_t l = strlen(p);

	return ci_at(s, n, i, p) && n - i > l &&
	       (s[i + l] == '>' || s[i + l] == '/' || s[i + l] == ' ' ||
	        (s[i + l] >= '\t' && s[i + l] <= '\r'));
}

/* #527: [*b, *e) the <title> of s[0..n)'s HTML head, 1; else 0. Only when
** s looks like HTML (a doctype, <html or <head before it, or nothing but
** blanks and tags), never in a comment, <script>, <style> or <svg>, nor
** past </head or <body; an unclosed one is none. */
static int
ft_html(const char *s, size_t n, size_t *b, size_t *e)
{
	static const char *const skip[][2] = {
		{ "<!--", "-->" }, { "<script", "</script" },
		{ "<style", "</style" }, { "<svg", "</svg" } };
	const char *p;
	size_t i, j, k;
	int html = 0, lead = 1;

	for (i = 0; i < n; i++)
	{
		if (s[i] != '<')
		{
			lead &= s[i] == ' ' || (s[i] >= '\t' && s[i] <= '\r');
			continue;
		}
		for (k = 0; k < 4 && !(k ? ci_tag : ci_at)(s, n, i, skip[k][0]);
		     k++)
			;
		if (ci_tag(s, n, i, "</head") || ci_tag(s, n, i, "<body"))
			return 0;
		if (ci_at(s, n, i, "<title>"))
		{
			*b = i + 7;
			j = xr_find(s + *b, n - *b, "</title", 7);
			*e = *b + j;
			return (html || lead) && j != SIZE_MAX;
		}
		html |= ci_at(s, n, i, "<!doctype") || ci_tag(s, n, i, "<html") ||
		        ci_tag(s, n, i, "<head");
		j = k < 4 ? xr_find(s + i, n - i, skip[k][1], strlen(skip[k][1])) : 0;
		if (k == 3 && (p = memchr(s + i, '>', n - i)) && p[-1] == '/')
			j = 0;	/* #564: <svg/> is closed */
		if (j == SIZE_MAX || !(p = memchr(s + i + j, '>', n - i - j)))
			return 0;
		i = (size_t)(p - s);
	}
	return 0;
}

/* #527: [*b, *e) the first "# " heading of markdown s[0..n), outside
** fences (an unclosed one makes the rest code), 1; else 0 */
static int
ft_heading(const char *s, size_t n, size_t *b, size_t *e)
{
	size_t i, fl = 0;
	char fc = 0;
	int in = 0;

	for (i = 0; i < n; i = *e + 1)
	{
		for (*e = i; *e < n && s[*e] != '\n'; ++*e)
			;
		if (in)
			in = !fence_close(s, n, i, fc, fl);
		else if (fence_open(s, n, i, &fc, &fl))
			in = 1;
		else if (*e - i > 2 && s[i] == '#' && s[i + 1] == ' ')
		{
			*b = i + 2;
			return 1;
		}
	}
	return 0;
}

/* #527: s[0..n) a numeric character reference (&#NNN; or &#xHH;) to a
** scalar: its length, *c the scalar; else 0 (it stays literal) */
static size_t
ft_num(const char *s, size_t n, uint32_t *c)
{
	size_t x = n > 2 && (s[2] == 'x' || s[2] == 'X'), i;
	uint32_t v = 0;
	int d;

	if (n < 4 || s[0] != '&' || s[1] != '#')
		return 0;
	for (i = 2 + x; i < n && i < 11; i++)
	{
		d = A_DIG(s[i]) ? s[i] - '0' : x && (s[i] | 32) >= 'a' &&
		    (s[i] | 32) <= 'f' ? (s[i] | 32) - 'a' + 10 : -1;
		if (d < 0)
			break;
		v = v * (x ? 16 : 10) + (uint32_t)d;
	}
	if (i == 2 + x || i >= n || s[i] != ';' || !v || v > 0x10ffff ||
	    (v >= 0xd800 && v <= 0xdfff))
		return 0;
	*c = v;
	return i + 1;
}

/* #515: a fetched page's title: the <title> of s[0..n)'s HTML head
** (ft_html), else, when s is markdown (md: a WebFetch's), its first "# "
** heading outside fences; numeric and common named entities decoded,
** controls, C1 and bidi blanked, U+200B, U+FEFF, U+00AD and tag characters
** dropped (but those after U+1F3F4, a subdivision flag), blanks
** collapsed, cut at XR_FETCH_TITLE bytes on a grapheme (#418). "" for none. shortcut: "<title " with attributes is no title, a
** page writes it bare. */
void
xr_fetch_title(const char *s, size_t n, int md, char *out, size_t outsz)
{
	static const char *const ent[] = { "&amp;", "&lt;", "&gt;", "&quot;",
	                                   "&nbsp;", "&mdash;", "&ndash;",
	                                   "&rsquo;", "&lsquo;", "&ldquo;",
	                                   "&rdquo;", "&hellip;", 0 };
	static const uint32_t ec[] = { '&', '<', '>', '"', 0xa0, 0x2014,
	                               0x2013, 0x2019, 0x2018, 0x201c, 0x201d,
	                               0x2026 };
	size_t b = 0, e = 0, i, a, o = 0, k, l;
	char u[4];
	int gap = 0;
	uint32_t c, prev = 0;

	if (!outsz)
		return;
	out[0] = '\0';
	if (outsz <= XR_FETCH_TITLE || (!ft_html(s, n, &b, &e) &&
	                                (!md || !ft_heading(s, n, &b, &e))))
		return;
	for (i = b; i < e; i += a)
	{
		for (k = 0; ent[k] && (e - i < (l = strlen(ent[k])) ||
		                       memcmp(s + i, ent[k], l)); k++)
			;
		if (ent[k])
		{
			c = ec[k];
			a = l;
		}
		else if (!(a = ft_num(s + i, e - i, &c)))
			c = u8_next((const unsigned char *)s + i, e - i, &a);
		l = u8_put(u, c);
		if (c == 0x200b || c == 0xfeff || c == 0xad ||
		    (c >= 0xe0000 && c <= 0xe007f &&
		     prev != 0x1f3f4 && !(prev >= 0xe0000 && prev < 0xe007f)))
			continue;	/* invisible */
		if (xr_ctl_at(u, l) || u_space(c))
		{
			gap = 1;
			prev = 0;
			continue;
		}
		if (o + (gap && o) + l > XR_FETCH_TITLE)
		{
			/* #564: no flag left without its cancel tag: drop the
			** tag run and its U+1F3F4 */
			for (k = 0; o >= 4; k = 1, o -= 4)
				if ((c = u8_next((const unsigned char *)out + o - 4,
				                 4, &a)) < 0xe0000 || c > 0xe007e)
					break;
			if (k && o >= 4 && !memcmp(out + o - 4, "\xf0\x9f\x8f\xb4", 4))
				o -= 4;
			/* #418: no mark cut off its base, no ZWJ left last */
			for (k = !gap && xr_u8_cont(u, l); k && o; o = a)
			{
				for (a = o - 1; a && ((unsigned char)out[a] & 0xc0) == 0x80;
				     a--)
					;
				k = xr_u8_cont(out + a, o - a) != 0;
			}
			while (o >= 3 && !memcmp(out + o - 3, "\xe2\x80\x8d", 3))
				o -= 3;
			while (o && out[o - 1] == ' ')
				o--;
			/* #541: no flag's first half left alone */
			if (l == 4 && xr_ri(u) && o >= 4 && xr_ri(out + o - 4) &&
			    !xr_ri2(out, o - 4, o))
				o -= 4;
			break;
		}
		if (gap && o)
			out[o++] = ' ';
		gap = 0;
		prev = c;
		memcpy(out + o, u, l);
		o += l;
	}
	out[o] = '\0';
}

/* D1 at line k: `^#{1,6} ` and the ref as the first token. */
static int
d1(const char *s, const struct olines *o, size_t k, const char *cwd,
   struct dres *d)
{
	size_t p = o->ls[k], le = o->le[k], h = 0, e, t, j, got = 0, pl = 0;
	char pb[XR_PASSAGE * 4 + 8];

	while (p < le && s[p] == '#' && h < 7)
		p++, h++;
	if (h < 1 || h > 6 || p >= le || s[p] != ' ' ||
	    !anchor_at(s, le, ++p, R_ANCHOR, cwd, &d->sp))
		return 0;
	e = d->sp.e;
	if (e == le)
		t = le;
	else if (s[e] == ':')
		t = e + 1;
	else if (le - e >= 3 && !memcmp(s + e, " - ", 3))
		t = e + 3;
	else if (le - e >= 5 && !memcmp(s + e, " \xe2\x80\x94 ", 5))
		t = e + 5;
	else if (s[e] == ' ')
		t = e + 1;
	else
		return 0;
	title_of(s + t, le - t, d->title);
	if (!d->title[0])
		return 0;	/* `## #831` alone: an empty title never defines */
	/* the passage: up to 6 following non-blank lines */
	for (j = k + 1; j < o->n && got < 6 && pl < sizeof pb - 8; j++)
	{
		size_t l = o->le[j] - o->ls[j];

		if (o->fence[j] || blank(s + o->ls[j], l))
			continue;
		if (l > sizeof pb - 8 - pl)
			l = sizeof pb - 8 - pl;
		if (pl)
			pb[pl++] = '\n';
		memcpy(pb + pl, s + o->ls[j], l);
		pl += l;
		got++;
	}
	pl = u8_cut(pb, pl);
	d->passage = passage_of(pb, pl);
	d->rule = "D1";
	return 1;
}

/* ^\s*<word>\s*: then the value; its start, or 0. */
static size_t
field_line(const char *s, size_t ls, size_t le, const char *word)
{
	size_t p = ls, wl = strlen(word);

	while (p < le && (s[p] == ' ' || s[p] == '\t'))
		p++;
	if (le - p < wl + 1 || strncasecmp(s + p, word, wl))
		return 0;
	p += wl;
	while (p < le && (s[p] == ' ' || s[p] == '\t') && strcmp(word, "title"))
		p++;
	if (p >= le || s[p] != ':')
		return 0;
	for (p++; p < le && (s[p] == ' ' || s[p] == '\t'); p++)
		;
	return p < le ? p : 0;
}

struct same_shape
{
	int shape;
	const char *key;
	int other;
};

static int
same_shape(void *ctx, const struct xr_span *sp)
{
	struct same_shape *x = ctx;

	if (sp->shape == x->shape && strcmp(sp->key, x->key))
		x->other = 1;
	return x->other;
}

/* D4 at line k: the ref as the line's first token (or a number:/id: line's
** value), and a `title:` line within 3 either way, with no other ref of its
** shape in the window. */
static int
d4(const char *s, const struct olines *o, size_t k, const char *cmd,
   size_t cl, const char *cwd, struct dres *d)
{
	size_t p = o->ls[k], le = o->le[k], v, j, lo, hi, tl = 0, pl = 0, tv = 0;
	char pb[XR_PASSAGE * 4 + 8];
	struct same_shape ss;

	while (p < le && (s[p] == ' ' || s[p] == '\t'))
		p++;
	if (anchor_at(s, le, p, R_ANCHOR, cwd, &d->sp) &&
	    (d->sp.e == le || s[d->sp.e] == ' ' || s[d->sp.e] == '\t' ||
	     s[d->sp.e] == ':'))
		;
	else if ((v = field_line(s, o->ls[k], le, "number")) ||
	         (v = field_line(s, o->ls[k], le, "id")))
	{
		size_t ve = le;

		while (ve > v && (u_space((unsigned char)s[ve - 1]) ||
		                  s[ve - 1] == ','))
			ve--;
		if (ve - v >= 2 && (s[v] == '"' || s[v] == '\'') &&
		    s[ve - 1] == s[v])
			v++, ve--;
		if (!id_resolve(s + v, ve - v, cmd, cl, cwd, &d->sp))
			return 0;
		d->sp.s = v;
		d->sp.e = ve;
	}
	else
		return 0;
	lo = k >= 3 ? k - 3 : 0;
	hi = k + 3 < o->n ? k + 3 : o->n - 1;
	for (j = lo; j <= hi && !tl; j++)
		if (j != k && !o->fence[j] &&
		    (tv = field_line(s, o->ls[j], o->le[j], "title")))
			tl = j + 1;
	if (!tl)
		return 0;
	ss.shape = d->sp.shape;
	ss.key = d->sp.key;
	ss.other = 0;
	for (j = lo; j <= hi && !ss.other; j++)
		(void)grammar(s + o->ls[j], o->le[j] - o->ls[j], XR_PLAIN, R_PROSE,
		              cwd, same_shape, &ss);
	if (ss.other)
		return 0;
	title_of(s + tv, o->le[tl - 1] - tv, d->title);
	for (j = lo; j <= hi && pl < sizeof pb - 8; j++)
	{
		size_t l = o->le[j] - o->ls[j];

		if (j == k || j == tl - 1 || blank(s + o->ls[j], l))
			continue;
		if (l > sizeof pb - 8 - pl)
			l = sizeof pb - 8 - pl;
		if (pl)
			pb[pl++] = '\n';
		memcpy(pb + pl, s + o->ls[j], l);
		pl += l;
	}
	pl = u8_cut(pb, pl);
	d->passage = passage_of(pb, pl);
	d->rule = "D4";
	return 1;
}

struct one_ref
{
	struct xr_span sp;
	int n;			/* distinct keys seen */
};

static int
one_ref(void *ctx, const struct xr_span *sp)
{
	struct one_ref *x = ctx;

	if (!x->n++)
		x->sp = *sp;
	else if (!strcmp(sp->key, x->sp.key))
		x->n--;
	return x->n > 1;
}

/* #534: line [ls, le) a lead-in: at most 120 bytes, naming one ref (not an
** issue, pull or commit, #560: *sp, offsets in s) and ending in ':' (blanks,
** '*' and '_' after it count as the end); the ':''s offset, else 0. */
static size_t
lead_in(const char *s, size_t ls, size_t le, const char *cwd,
        struct xr_span *sp)
{
	struct one_ref x;

	if (le - ls > 120)
		return 0;
	while (le > ls && s[le - 1] && strchr(" \t\r*_", s[le - 1]))
		le--;
	if (le == ls || s[le - 1] != ':')
		return 0;
	x.n = 0;
	(void)grammar(s + ls, le - 1 - ls, XR_PLAIN, R_ANCHOR, cwd, one_ref, &x);
	if (x.n != 1 || x.sp.shape == XR_ISSUE || x.sp.shape == XR_PULL ||
	    x.sp.shape == XR_COMMIT)	/* R_ANCHOR finds none today (#576) */
		return 0;	/* #560: those have real titles (resolve) */
	*sp = x.sp;
	sp->s += ls;
	sp->e += ls;
	return le - 1;
}

/* D5 at line k (#534): a lead-in ("Decision for you (OQ-185):"), its title
** the line up to the ':', its passage the non-blank lines after it, up to
** 6, to a blank line, a heading or the next lead-in; with none no
** definition. The weakest rule: defs_find keeps it only for a key no other
** rule defines. */
static int
d5(const char *s, const struct olines *o, size_t k, const char *cwd,
   struct dres *d)
{
	size_t t = o->ls[k], c, j, h, got = 0, pl = 0;
	char pb[XR_PASSAGE * 4 + 8];
	struct xr_span sp;

	if (!(c = lead_in(s, t, o->le[k], cwd, &d->sp)))
		return 0;
	for (j = k + 1; j < o->n && got < 6 && pl < sizeof pb - 8; j++)
	{
		const char *ln = s + o->ls[j];
		size_t l = o->le[j] - o->ls[j];

		if (o->fence[j])
			continue;
		for (h = 0; h < l && h < 7 && ln[h] == '#'; h++)
			;
		if (blank(ln, l) || (l == 1 && ln[0] == '>') ||
		    (h && h < 7 && h < l && ln[h] == ' ') ||
		    lead_in(s, o->ls[j], o->le[j], cwd, &sp))
			break;
		if (l > 1 && ln[0] == '>' && ln[1] == ' ')
		{
			ln += 2;	/* a quoted body line, as the title (#562) */
			l -= 2;
		}
		if (l > sizeof pb - 8 - pl)
			l = sizeof pb - 8 - pl;
		if (pl)
			pb[pl++] = '\n';
		memcpy(pb + pl, ln, l);
		pl += l;
		got++;
	}
	if (!got)
		return 0;	/* a ':' line with no body after it */
	while (t < c && s[t] && strchr(" \t", s[t]))
		t++;
	/* #562: a quote or list marker is not the title ("> ", "- ", "1. ") */
	if (t + 1 < c && (s[t] == '>' || s[t] == '-') && s[t + 1] == ' ')
		t += 2;
	else
	{
		for (h = t; h < c && A_DIG(s[h]); h++)
			;
		if (h > t && h - t < 10 && h + 1 < c &&
		    (s[h] == '.' || s[h] == ')') && s[h + 1] == ' ')
			t = h + 2;
	}
	while (t < c && s[t] && (s[t] == ' ' || s[t] == '\t' ||
	       (s[t] == '*' && t + 1 < c && s[t + 1] == ' ')))
		t++;		/* a "* " marker after a quote or list one */
	/* #586: a leading run of '*' or '_' is emphasis only with its closing
	** run, the same length, on the line (the colon may sit inside it);
	** the pair goes, else the text stays as written */
	{
		char tb[XR_TITLE_MAX * 4 + 8];
		size_t n, e, le = o->le[k], m = c - t;

		for (h = t; h < c && (s[h] == '*' || s[h] == '_') &&
		     s[h] == s[t]; h++)
			;
		n = h - t;
		for (e = h; n && h < c && s[h] != ' ' && e < le; e = j)
		{
			while (e < le && s[e] != s[t])
				e++;
			for (j = e; j < le && s[j] == s[t]; j++)
				;
			if (e >= le || j - e == n)
				break;
		}
		if (n && h < c && s[h] != ' ' && e < le)
		{
			m = (e < c ? e : c) - h;
			if (m > sizeof tb)
				m = sizeof tb;
			memcpy(tb, s + h, m);
			if (e < c && c - e - n <= sizeof tb - m)
			{
				memcpy(tb + m, s + e + n, c - e - n);
				m += c - e - n;
			}
			title_of(tb, m, d->title);
		}
		else
			title_of(s + t, m, d->title);
	}
	if (!d->title[0])
		return 0;
	pl = u8_cut(pb, pl);
	d->passage = passage_of(pb, pl);
	d->rule = "D5";
	return 1;
}

static const char *const A_IDF[] = { "id", "number", "entry_id", "key", "iid",
                                     0 };
static const char *const A_TITLEF[] = { "title", "heading", "summary", "name",
                                        0 };

/* D2: the trimmed output one JSON object, or an array of at most 200, within
** XR_D2_MAX. */
static void
d2(const char *out, size_t ol, const char *cmd, size_t cl, const char *cwd,
   struct dset *ds)
{
	size_t n = ol, k;
	const char *t = trim(out, &n);
	struct json_parser p;
	char *buf;
	int objs[200], no = 0, i;

	if (!n || n > XR_D2_MAX || (t[0] != '{' && t[0] != '[') ||
	    memchr(t, '\0', n) || !(buf = malloc(n + 1)))
		return;
	memcpy(buf, t, n);
	buf[n] = '\0';
	memset(&p, 0, sizeof p);
	if (tokens_max(buf, n) > XR_LINE_TOKENS || dch_json_parse(&p, buf) < 0)
		goto out;
	if (p.tok[0].kind == JSON_OBJECT)
		objs[no++] = 0;
	else if (p.tok[0].kind == JSON_ARRAY)
		for (i = 1; i < p.tok[0].next; i = p.tok[i].next)
		{
			if (no == 200 || p.tok[i].kind != JSON_OBJECT)
				goto out;
			objs[no++] = i;
		}
	for (k = 0; k < (size_t)no && ds->n < XR_DEFS; k++)
	{
		int iv = -1, tv = -1, bv, a;
		char *v, *ti, *bd;
		size_t vl, tl, bl, x;
		struct dres *d;
		struct xr_span sp;
		const char *rt, *tp;

		for (a = 0; A_IDF[a] && iv < 0; a++)
			if ((iv = j_field(&p, objs[k], A_IDF[a])) >= 0 &&
			    p.tok[iv].kind != JSON_STRING &&
			    p.tok[iv].kind != JSON_PRIMITIVE)
				iv = -1;
		for (a = 0; A_TITLEF[a] && tv < 0; a++)
			if ((tv = j_field(&p, objs[k], A_TITLEF[a])) >= 0)
			{
				size_t l = 0;
				char *s = j_str(&p, tv, &l);

				if (!s || blank(s, l))
					tv = -1;
				free(s);
			}
		if (iv < 0 || tv < 0)
			continue;
		if (p.tok[iv].kind == JSON_STRING)
			v = j_str(&p, iv, &vl);
		else if ((v = malloc((size_t)(p.tok[iv].end - p.tok[iv].start) + 1)))
		{
			vl = (size_t)(p.tok[iv].end - p.tok[iv].start);
			memcpy(v, buf + p.tok[iv].start, vl);
			v[vl] = '\0';
		}
		if (!v)
			continue;
		if (!id_resolve(v, vl, cmd, cl, cwd, &sp) || !(d = dpush(ds)))
		{
			free(v);
			continue;
		}
		free(v);
		d->sp = sp;
		d->sp.s = (size_t)(t - out) + (size_t)p.tok[iv].start;
		d->sp.e = (size_t)(t - out) + (size_t)p.tok[iv].end;
		d->rule = "D2";
		d->ind2 = 1;
		/* the title, leading # markup and the ref itself stripped */
		ti = j_str(&p, tv, &tl);
		tp = ti ? ti : "";
		for (x = 0; tp[x] == '#'; x++)
			;
		if (x && (tp[x] == ' ' || tp[x] == '\t'))
			for (tp += x; *tp == ' ' || *tp == '\t'; tp++)
				;	/* heading markup, then the ref */
		rt = xr_span_text(&sp);
		x = strlen(rt);
		if (!strncasecmp(tp, rt, x) && after_ok(tp, strlen(tp), x))
		{
			tp += x;
			while (*tp == ' ' || *tp == ':' || *tp == '-' || *tp == '\t')
				tp++;
			if (!strncmp(tp, "\xe2\x80\x94", 3))
				for (tp += 3; *tp == ' '; tp++)
					;
		}
		title_of(tp, strlen(tp), d->title);
		free(ti);
		bv = j_field(&p, objs[k], "body");
		if (bv < 0 || p.tok[bv].kind != JSON_STRING)
			bv = j_field(&p, objs[k], "description");
		if (bv >= 0 && (bd = j_str(&p, bv, &bl)))
		{
			d->passage = passage_of(bd, bl);
			free(bd);
		}
	}
out:
	dch_json_free(&p);
	free(buf);
}

/* A block's command and output, as the definition rules read them. */
struct dsrc
{
	const char *out;	/* NUL-terminated */
	size_t ol;
	const char *cmd;	/* NULL: a generic card (no command) */
	size_t cl;
	int bash, failed, noexit, d2ok;
	const char *cwd;
	/* D2's source when out is a clip of it: the whole result (Q5) */
	const char *d2out;	/* NUL-terminated; NULL: out */
	size_t d2l;
};

struct d3m
{
	const struct sw *w;	/* the command's words */
	const char *cmd;
	size_t k;		/* the first word not ending before the last span */
	size_t e;		/* the end of the command it reads (#240) */
	const struct dset *ds;	/* d3_out: ds->v[n0..] were named in a command */
	size_t n0;
	struct xr_span sp;
	int n, multi;
	struct xr_span one[6];
	int cnt[6];
};

static int
d3_cmd(void *ctx, const struct xr_span *sp)
{
	struct d3m *m = ctx;
	const struct sw *w = m->w;
	size_t k = m->k, l = sp->e - sp->s;

	/* R2: only a word that is the ref alone, after no option; one inside a
	** longer word (--body "Fixes #9", --opt=#9, the --title value), after
	** an option (--title #9, -R o/r#9) or in no word (a comment, a here-doc
	** body) neither defines nor counts. An option word with = carries its
	** own value (R2a): --title=T o/r#9 counts */
	for (; k < w->n && w->re[k] < sp->e; k++)
		;	/* spans and words come in order */
	m->k = k;
	if (k >= m->e || w->rs[k] > sp->s || w->op[k] || strlen(SWD(w, k)) != l ||
	    memcmp(SWD(w, k), m->cmd + sp->s, l) ||
	    (k && !w->op[k - 1] && SWD(w, k - 1)[0] == '-' &&
	     !strchr(SWD(w, k - 1), '=')))
		return 0;
	if (!m->n++)
		m->sp = *sp;
	else if (strcmp(m->sp.key, sp->key))
		m->multi = 1;
	return 0;
}

static int
d3_out(void *ctx, const struct xr_span *sp)
{
	struct d3m *m = ctx;
	size_t i;

	/* a ref a titled command named keeps its title and is no candidate */
	for (i = m->n0; i < m->ds->n; i++)
		if (!strcmp(m->ds->v[i].sp.key, sp->key))
			return 0;
	if (!m->cnt[sp->shape]++)
		m->one[sp->shape] = *sp;
	else if (!strcmp(m->one[sp->shape].key, sp->key))
		m->cnt[sp->shape]--;	/* the same key again */
	return 0;
}

/* Word k past gh's repo flag (-R o/r, -Ro/r, -R=o/r, --repo o/r,
** --repo=o/r), the one flag gh takes before or after pr|issue; any other
** word is not skipped, so an unknown flag leaves no create (#229). */
static size_t
gh_repo(const struct sw *w, size_t k)
{
	const char *s;

	if (k >= w->n || w->op[k])
		return k;
	s = SWD(w, k);
	if (!strncmp(s, "--repo=", 7) || (!strncmp(s, "-R", 2) && s[2]))
		return k + 1;
	if ((!strcmp(s, "-R") || !strcmp(s, "--repo")) && k + 1 < w->n &&
	    !w->op[k + 1])
		return k + 2;
	return k;
}

/* The raw word c[i..e) holds a $ or ` sh expands (not in '…', not $'…',
** $"…" or a lone $). */
static int
sh_expands(const char *c, size_t i, size_t e)
{
	char q = 0;

	for (; i < e; i++)
		if (c[i] == '\\' && q != '\'')
			i++;
		else if ((c[i] == '\'' && q != '"') || (c[i] == '"' && q != '\''))
			q = q ? 0 : c[i];
		else if (q != '\'' && (c[i] == '`' || (c[i] == '$' && i + 1 < e &&
		         !strchr("'\" \t", c[i + 1]))))
			return 1;
	return 0;
}

/* D3: --title on a bash command that did not fail. A create command (gh pr
** create|new, gh issue create|new, gh's repo flag allowed after gh or the
** kind) takes its ref from its output only (R1): what it creates has no
** number until it prints one, and its URL names the repo. Each simple
** command's title goes with its own words only (#240): edit o/r#9 --title
** A; create --title B gives the new PR B. The output is the line's, so only
** one titled command left without a ref of its own reads it. */
static void
d3(const struct dsrc *s, struct dset *ds)
{
	static const char *const kind[] = { "pr", "issue", 0 };
	static const char *const verb[] = { "create", "new", 0 };
	static const char *const tverb[] = { "create", "new", "edit", 0 };
	struct sw w;
	struct d3m m;
	const char *val;
	size_t k, j, c, e;
	int cr, gk, no = 0;
	struct dres *d;
	char title[XR_TITLE_MAX * 4 + 1] = "";	/* whole: copied by size */
	char ot[XR_TITLE_MAX * 4 + 1] = "";

	shell_words(s->cmd, s->cl, &w, 1);
	if (!w.b)
		return;
	memset(&m, 0, sizeof m);
	m.w = &w;
	m.cmd = s->cmd;
	m.ds = ds;
	m.n0 = ds->n;
	/* every simple command: split on ; & && | || ( ) ` and newlines */
	for (c = 0; c < w.n; c = e + 1)
	{
		for (e = c; e < w.n && !(w.op[e] && !strpbrk(SWD(&w, e), "<>"));
		     e++)
			;
		/* gh pr|issue create|new|edit: -t is --title too (LOW-X19);
		** on gh pr merge it is the commit subject (LOW-X27) */
		for (gk = 0, k = c; k + 2 < e && !gk; k++)
			gk = !w.op[k] && !strcmp(base(SWD(&w, k)), "gh") &&
			     (j = gh_repo(&w, k + 1)) < e && !w.op[j] &&
			     in_list(SWD(&w, j), kind) &&
			     (j = gh_repo(&w, j + 1)) < e && !w.op[j] &&
			     in_list(SWD(&w, j), tverb);
		/* the last one, as gh's flags take (LOW-X19); none past -- */
		for (val = NULL, k = c; k < e; k++)
			if (w.op[k])
				continue;
			else if (!strcmp(SWD(&w, k), "--"))
				break;
			else if ((!strcmp(SWD(&w, k), "--title") ||
			          (gk && !strcmp(SWD(&w, k), "-t"))) && k + 1 < e &&
			         !w.op[k + 1])
				val = SWD(&w, (j = ++k));
			else if (!strncmp(SWD(&w, k), "--title=", 8))
				val = SWD(&w, (j = k)) + 8;
			else if (gk && !strncmp(SWD(&w, k), "-t", 2))
				val = SWD(&w, (j = k)) + 2 + (SWD(&w, k)[2] == '=');
		/* --title "$T", "`x`", $(x) (a word glued to a ( operator,
		** LOW-X18): none, nor the output's */
		if (val && (sh_expands(s->cmd, w.rs[j], w.re[j]) ||
		            (j + 1 < w.n && w.op[j + 1] && w.re[j] == w.rs[j + 1] &&
		             SWD(&w, j + 1)[0] == '(')))
		{
			no += 2;
			continue;
		}
		if (!val || (title_of(val, strlen(val), title), !title[0]))
			continue;
		for (cr = 0, k = c; k + 2 < e && !cr; k++)
			cr = !w.op[k] && !strcmp(base(SWD(&w, k)), "gh") &&
			     (j = gh_repo(&w, k + 1)) < e && !w.op[j] &&
			     in_list(SWD(&w, j), kind) &&
			     (j = gh_repo(&w, j + 1)) < e && !w.op[j] &&
			     in_list(SWD(&w, j), verb);
		m.k = c;
		m.e = e;
		m.n = m.multi = 0;
		if (!cr)
			(void)grammar(s->cmd, s->cl, XR_PLAIN, R_D3, s->cwd, d3_cmd,
			              &m);
		if (!m.n)
		{
			no++;
			memcpy(ot, title, sizeof ot);
		}
		else if (!m.multi && ds->n < XR_DEFS && (d = dpush(ds)))
		{
			d->sp = m.sp;
			d->incmd = 1;
			d->rule = "D3";
			memcpy(d->title, title, sizeof title);
		}
	}
	free(w.b);
	if (no != 1)
		return;		/* two titles, one output: whose is it */
	(void)grammar(s->out, s->ol, XR_PLAIN, R_D3, s->cwd, d3_out, &m);
	for (k = 0; k < 6; k++)
		if (m.cnt[k] == 1 && ds->n < XR_DEFS && (d = dpush(ds)))
		{
			d->sp = m.one[k];
			d->rule = "D3";
			memcpy(d->title, ot, sizeof ot);
		}
}

/* t into ds, its key into seen; 0 for a 4th distinct key of one shape (#4:
** a listing), t's passage freed */
static int
dkeep(struct dset *ds, struct dres *t, char (*seen)[3][XR_KEY_MAX + 16],
      int *nseen)
{
	struct dres *d;
	int sh = t->sp.shape, i;

	for (i = 0; i < nseen[sh] && strcmp(seen[sh][i], t->sp.key); i++)
		;
	if (i == nseen[sh] && nseen[sh] == 3)
	{
		free(t->passage);
		return 0;
	}
	if (i == nseen[sh])
		memcpy(seen[sh][nseen[sh]++], t->sp.key, sizeof t->sp.key);
	if (ds->n < XR_DEFS && (d = dpush(ds)))
		*d = *t;
	else
		free(t->passage);
	return 1;
}

/* Every definition of one paired block, at most XR_DEFS (v2.1 3.6). D1/D4
** are decided while streaming: a 4th distinct key of one shape is a listing
** (#4) and ends the scan with none, so a block costs O(lines) and at most
** XR_DEFS kept results whatever its size. D5 (#534) is kept aside, under
** its own #4, and added last for the keys no other rule defined. */
static void
defs_find(const struct dsrc *s, struct dset *ds)
{
	struct olines o;
	struct dset ld;
	struct dres *d;
	size_t k, n0, i;
	char seen[6][3][XR_KEY_MAX + 16], lseen[6][3][XR_KEY_MAX + 16];
	int nseen[6] = {0}, nlseen[6] = {0}, x, lnone = 0;

	memset(ds, 0, sizeof *ds);
	memset(&ld, 0, sizeof ld);
	if (s->failed || ((x = s->cmd ? excluded(s->cmd, s->cl, s->cwd) : X_NONE) &&
	                  !(x & X_SUB)))
		return;		/* #5; #1, #3, #4 (only in a $(…): D3 still runs) */
	memset(&o, 0, sizeof o);
	if (!x && olines(s->out, s->ol, &o) == 0)
	{
		for (k = 0; k < o.n; k++)
		{
			struct dres t;

			memset(&t, 0, sizeof t);
			if (o.fence[k])
				continue;	/* #2: nothing in a fence */
			if (d1(s->out, &o, k, s->cwd, &t) ||
			    d4(s->out, &o, k, s->cmd, s->cl, s->cwd, &t))
			{
				if (!dkeep(ds, &t, seen, nseen))
				{
					/* #4: more than 3 distinct D1/D4 keys of one
					** shape; D2 and D3 still apply (ruling Q7) */
					dfree(ds);
					dfree(&ld);
					break;
				}
			}
			else if (!lnone && d5(s->out, &o, k, s->cwd, &t) &&
			         !dkeep(&ld, &t, lseen, nlseen))
			{
				dfree(&ld);
				lnone = 1;
			}
		}
	}
	olines_free(&o);
	if (!x && s->d2ok && ds->n < XR_DEFS)
		d2(s->d2out ? s->d2out : s->out, s->d2out ? s->d2l : s->ol,
		   s->cmd, s->cl, s->cwd, ds);
	if (s->bash && s->cmd && !s->noexit && ds->n < XR_DEFS)
		d3(s, ds);
	/* D5 the weakest: any other rule's definition of its key wins */
	for (n0 = ds->n, k = 0; k < ld.n; k++)
	{
		for (i = 0; i < n0 && (ds->v[i].sp.shape != ld.v[k].sp.shape ||
		                       strcmp(ds->v[i].sp.key, ld.v[k].sp.key)); i++)
			;
		if (i == n0 && ds->n < XR_DEFS && (d = dpush(ds)))
		{
			*d = ld.v[k];
			ld.v[k].passage = NULL;
		}
	}
	dfree(&ld);
}

/* A block's definitions to the sink, each with its anchor as one mention
** unless a code span of the same key already covers it (4.2). out_r and
** cmd_r: the remits the block's output and command were scanned with. */
static void
defs_emit(const struct dsrc *s, struct remit *out_r, struct remit *cmd_r)
{
	struct dset ds;
	size_t k, c;

	defs_find(s, &ds);
	for (k = 0; k < ds.n; k++)
	{
		struct dres *d = &ds.v[k];
		struct remit *r = d->incmd ? cmd_r : out_r;
		uint64_t h = fnv(d->sp.key, strlen(d->sp.key));
		int covered = 0;

		if (!r)
			continue;
		r->text = d->incmd ? s->cmd :
		          d->ind2 && s->d2out ? s->d2out : s->out;
		r->ctext = NULL;
		rm_hit(r, &d->sp, d->title, d->passage ? d->passage : NULL, d->rule);
		for (c = 0; c < r->ncov && !covered; c++)
			covered = r->cov[c].h == h && r->cov[c].s < d->sp.e &&
			          d->sp.s < r->cov[c].e;
		if (!covered)
			rm_hit(r, &d->sp, NULL, NULL, NULL);
	}
	dfree(&ds);
}

/* ---- refs: the index (3.2) ------------------------------------------------- */

struct xr_ent
{
	char *key;
	int shape;
	char full[41];
	uint64_t nunit, lastunit, nrow, lastrow, first;
	uint64_t last;		/* the newest mention's offset (#262) */
	long long lastat;	/* its time (#516 --since), -1 unknown */
	uint64_t lastord;	/* its place in the read: a line's mentions in order */
	uint64_t h;		/* fnv of key: its slot's home */
	uint32_t older, newer;	/* its kind's list, by latest mention: entry
				** + 1, 0 none */
	int ndefs;
	uint64_t defh[XR_DEFS];
	char *title;
	int weak;		/* title from D5 (#534) */
	int room;		/* its room: its shape, or XR_CAND (#460) */
	int solid;		/* a hit by a rule other than N or B (#460) */
	uint64_t nturn, lastturn;	/* turns it is mentioned in (#460) */
	int name;		/* a hit by N, a capitalised name (#624) */
};

/* #460: the room of name and bold terms first seen as such */
#define XR_CAND XR_SHAPES

#define XR_HASH 8192		/* slots, > 2 x XR_KEYS */
#define XR_DROPSET 65536

/* Each kind its own room (#262): pulls, issues and tickets are never pushed
** out by files, commits or URLs. In a full room the ref whose latest
** mention is the oldest goes, counted in dropped_keys. */
static const size_t xr_room[XR_SHAPES + 1] = XR_ROOMS;

struct low
{
	uint64_t h;
	uint64_t n;		/* times said */
	int code;		/* #641: also in a code span, command or path */
};

struct xr_index
{
	struct xr_ent *v;
	size_t n, nk[XR_SHAPES + 1];	/* nk: entries per room */
	/* each room's list ends: entry + 1 */
	uint32_t oldest[XR_SHAPES + 1], newest[XR_SHAPES + 1];
	uint32_t slot[XR_HASH];	/* entry + 1 */
	uint64_t *drop;		/* dropped keys' hashes, open addressing */
	struct low *low;	/* #460: lowercase prose words by their
				** "term:Word" hash, the same way; NULL none */
	size_t nlow, lowcap;	/* lowcap: low's slots, grown to XR_DROPSET */
	uint64_t dropped;
	uint64_t ord;
	uint64_t maxturn;	/* #624: the newest turn a hit came from, or
				** (#637) opened */
	uint64_t homeoff;	/* home's line offset */
	char home[XR_PATH_MAX + 1];	/* #624: the earliest cwd, "" none */
	int per_row;
};

unsigned long xr_index_live;

struct xr_index *
xr_index_new(void)
{
	struct xr_index *x = calloc(1, sizeof *x);

	if (x && !(x->v = calloc(XR_KEYS, sizeof *x->v)))
	{
		free(x);
		return NULL;
	}
	if (x)
		xr_index_live++;
	return x;
}

void
xr_index_free(struct xr_index *x)
{
	size_t k;

	if (!x)
		return;
	for (k = 0; k < x->n; k++)
	{
		free(x->v[k].key);
		free(x->v[k].title);
	}
	free(x->v);
	free(x->drop);
	free(x->low);
	free(x);
	xr_index_live--;
}

void
xr_index_per_row(struct xr_index *x, int per_row)
{
	x->per_row = per_row;
}

size_t
xr_index_keys(const struct xr_index *x)
{
	return x->n;
}

static void
ix_drop(struct xr_index *x, uint64_t h)
{
	size_t i;

	if (!h)
		h = 1;
	if (!x->drop && !(x->drop = calloc(XR_DROPSET, sizeof *x->drop)))
	{
		x->dropped = x->dropped ? x->dropped : 1;	/* a lower bound */
		return;
	}
	for (i = h % XR_DROPSET; x->drop[i]; i = (i + 1) % XR_DROPSET)
		if (x->drop[i] == h)
			return;
	/* the set stops at half load, so a probe stays short: past 32768
	** distinct dropped keys, dropped_keys is a lower bound */
	if (x->dropped < XR_DROPSET / 2)
	{
		x->drop[i] = h;
		x->dropped++;
	}
}

/* A key gone from the drop set (its ref is back in the index): the set's
** later entries shifted back over the hole, as linear probing needs. */
static void
ix_undrop(struct xr_index *x, uint64_t h)
{
	size_t i, j, k;

	if (!h)
		h = 1;
	if (!x->drop)
		return;
	for (i = h % XR_DROPSET; x->drop[i] != h; i = (i + 1) % XR_DROPSET)
		if (!x->drop[i])
			return;
	for (j = i;;)
	{
		x->drop[i] = 0;
		do
		{
			j = (j + 1) % XR_DROPSET;
			if (!x->drop[j])
			{
				x->dropped--;
				return;
			}
			k = x->drop[j] % XR_DROPSET;
		} while (i <= j ? i < k && k <= j : i < k || k <= j);
		x->drop[i] = x->drop[j];
		i = j;
	}
}

/* Entry k out of the hash slots, the same way. */
static void
ix_unslot(struct xr_index *x, size_t k)
{
	size_t i, j, home;

	for (i = x->v[k].h % XR_HASH; x->slot[i] != k + 1; i = (i + 1) % XR_HASH)
		;
	for (j = i;;)
	{
		x->slot[i] = 0;
		do
		{
			j = (j + 1) % XR_HASH;
			if (!x->slot[j])
				return;
			home = x->v[x->slot[j] - 1].h % XR_HASH;
		} while (i <= j ? i < home && home <= j : i < home || home <= j);
		x->slot[i] = x->slot[j];
		i = j;
	}
}

/* Entry k out of its kind's list. */
static void
ix_unlink(struct xr_index *x, size_t k)
{
	struct xr_ent *e = &x->v[k];

	if (e->older)
		x->v[e->older - 1].newer = e->newer;
	else
		x->oldest[e->room] = e->newer;
	if (e->newer)
		x->v[e->newer - 1].older = e->older;
	else
		x->newest[e->room] = e->older;
	e->older = e->newer = 0;
}

/* Entry k as its kind's latest mentioned. */
static void
ix_touch(struct xr_index *x, size_t k)
{
	struct xr_ent *e = &x->v[k];

	if (x->newest[e->room] == k + 1)
		return;
	if (e->older || e->newer || x->oldest[e->room] == k + 1)
		ix_unlink(x, k);
	e->older = x->newest[e->room];
	if (e->older)
		x->v[e->older - 1].newer = (uint32_t)(k + 1);
	else
		x->oldest[e->room] = (uint32_t)(k + 1);
	x->newest[e->room] = (uint32_t)(k + 1);
}

/* #460: the lowercase prose words, counted by "term:Word" hash; the set
** stops at XR_DROPSET / 2 words (a word past it never demotes a name). It
** starts at 1024 slots and doubles at half load (#628: no 1 MiB a prose) */
static struct low *
low_at(const struct xr_index *x, uint64_t h)
{
	size_t i;

	h = h ? h : 1;
	if (!x->low || !x->lowcap)
		return NULL;
	for (i = h % x->lowcap; x->low[i].h; i = (i + 1) % x->lowcap)
		if (x->low[i].h == h)
			return &x->low[i];
	return NULL;
}

/* "term:Word"'s hash for a word w of at most 40 bytes, its first letter up */
static uint64_t
low_hash(const char *w, size_t l)
{
	char key[48];
	uint64_t h;

	memcpy(key, "term:", 5);
	memcpy(key + 5, w, l);
	if (A_LO((unsigned char)key[5]))
		key[5] = (char)(key[5] - 32);
	h = fnv(key, 5 + l);
	return h ? h : 1;
}

static void
ix_word(void *ctx, const char *w, size_t l, int code)
{
	struct xr_index *x = ctx;
	uint64_t h = low_hash(w, l);
	size_t i, k, cap;
	struct low *o, *v;

	if ((o = low_at(x, h)))
	{
		o->n += !code;
		o->code |= code;
		return;
	}
	if (x->nlow >= XR_DROPSET / 2)
		return;
	if (2 * (x->nlow + 1) > x->lowcap)
	{
		cap = x->lowcap ? 2 * x->lowcap : 1024;
		if (!(v = calloc(cap, sizeof *v)))
			return;
		for (k = 0; k < x->lowcap; k++)
			if (x->low[k].h)
			{
				for (i = x->low[k].h % cap; v[i].h; i = (i + 1) % cap)
					;
				v[i] = x->low[k];
			}
		free(x->low);
		x->low = v;
		x->lowcap = cap;
	}
	for (i = h % x->lowcap; x->low[i].h; i = (i + 1) % x->lowcap)
		;
	x->low[i].h = h;
	x->low[i].n = !code;
	x->low[i].code = code;
	x->nlow++;
}

static int ix_shown(const struct xr_index *x, const struct xr_ent *e);

static struct xr_ent *
ix_get(struct xr_index *x, const struct xr_span *sp)
{
	uint64_t h = fnv(sp->key, strlen(sp->key));
	size_t i, k;
	struct xr_ent *e;
	char *key;
	int s = sp->shape;
	int r = s == XR_TERM && (sp->rule == 'N' || sp->rule == 'B') ? XR_CAND
	        : s;

	for (i = h % XR_HASH; x->slot[i]; i = (i + 1) % XR_HASH)
		if (!strcmp(x->v[x->slot[i] - 1].key, sp->key))
		{
			ix_touch(x, x->slot[i] - 1);
			return &x->v[x->slot[i] - 1];
		}
	if (s < 0 || s >= XR_SHAPES || !(key = strdup(sp->key)))
		return NULL;
	if (x->nk[r] == xr_room[r])
	{
		/* the room is full: its ref mentioned longest ago goes; in
		** the name and bold room its oldest one-turn candidate first,
		** so one-offs never push out a listed term (#628). Only a
		** listed one counts as dropped */
		k = x->oldest[r] - 1;
		for (i = k + 1; r == XR_CAND && i; i = x->v[i - 1].newer)
			if (!x->v[i - 1].solid && x->v[i - 1].nturn < 2)
			{
				k = i - 1;
				break;
			}
		if (ix_shown(x, &x->v[k]))
			ix_drop(x, x->v[k].h);
		ix_unslot(x, k);
		ix_unlink(x, k);
		free(x->v[k].key);
		free(x->v[k].title);
		x->nk[r]--;
		for (i = h % XR_HASH; x->slot[i]; i = (i + 1) % XR_HASH)
			;
	}
	else
		k = x->n++;
	ix_undrop(x, h);
	e = &x->v[k];
	memset(e, 0, sizeof *e);
	e->key = key;
	e->h = h;
	e->shape = s;
	e->room = r;
	e->first = x->ord++;
	x->slot[i] = (uint32_t)(k + 1);
	x->nk[r]++;
	ix_touch(x, k);
	return e;
}

static void
ix_hit(void *ctx, const struct xr_hit *h)
{
	struct xr_index *x = ctx;
	struct xr_ent *e = ix_get(x, h->sp);
	int k, weak, nb;
	uint64_t turn = h->turn ? h->turn : h->unit;

	if (!e)
		return;
	nb = h->sp->rule == 'N' || h->sp->rule == 'B';
	e->solid |= !nb;
	e->name |= h->sp->rule == 'N';
	/* the session's own directory: the cwd of its earliest line read */
	if (h->cwd && (!x->home[0] || h->off < x->homeoff) &&
	    strlen(h->cwd) < sizeof x->home)
	{
		memcpy(x->home, h->cwd, strlen(h->cwd) + 1);
		x->homeoff = h->off;
	}
	if (h->off >= e->last)
	{
		e->last = h->off, e->lastat = h->at, e->lastord = x->ord++;
		if (h->sp->rule == 'B')	/* the newest spelling (#460) */
			snprintf(e->full, sizeof e->full, "%s", h->sp->full);
	}
	if (h->sp->rule != 'B' && strlen(h->sp->full) > strlen(e->full))
		snprintf(e->full, sizeof e->full, "%s", h->sp->full);
	if (h->title)
	{
		uint64_t th = title_hash(h->title);
		char *t;

		/* #534: a D5 title only for a ref nothing else defines, the
		** first one; another rule's puts it out */
		weak = h->rule && !strcmp(h->rule, "D5");
		if (weak && e->title)
			return;
		if (!weak && e->weak)
			e->ndefs = 0;
		for (k = 0; k < e->ndefs && e->defh[k] != th; k++)
			;
		if (k == e->ndefs && e->ndefs < XR_DEFS)
			e->defh[e->ndefs++] = th;
		if (!e->ndefs)
			e->ndefs = 1;	/* defined: never 0 past the cap */
		if ((t = strdup(h->title)))
		{
			free(e->title);
			e->title = t;	/* the newest definition's */
			e->weak = weak;
		}
		return;
	}
	if (!e->nunit || e->lastunit != h->unit)
	{
		e->nunit++;
		e->lastunit = h->unit;
	}
	if (!e->nturn || e->lastturn != turn)
	{
		e->nturn++;
		e->lastturn = turn;
		if (turn > x->maxturn)
			x->maxturn = turn;
	}
	if (!e->nrow || e->lastrow != h->row)
	{
		e->nrow++;
		e->lastrow = h->row;
	}
}

void
xr_index_sink(struct xr_index *x, struct xr_sink *k)
{
	k->hit = ix_hit;
	k->ctx = x;
}

/* #460: a name or bold term said in one turn only is emphasis, not a
** term: kept (a second turn lists it), never written. Nor is a capitalised
** word said lowercase in prose as often as capitalised (Edit, edit): a
** common word, not a name. */
/* #624: nor a name in more than 35% of the turns (and over 10 of them:
** a short session keeps its names), nor the session's own directory's:
** said everywhere, it marks nothing (Prosper in ~/prosper). Names only;
** bold phrases are rare enough. #630: the share is measured on live
** sessions: the names in 10-31% of the turns are the session's main
** characters (Claude, Personio), and Mac and GitHub stay under 16%. */
#define XR_SPREAD_PCT 35
#define XR_SPREAD_MIN 10
static int
ix_shown(const struct xr_index *x, const struct xr_ent *e)
{
	const char *b = strrchr(x->home, '/'), *w = e->key + 5;
	size_t l = strlen(w);
	const struct low *o = NULL;

	if (e->solid)
		return 1;
	if (e->name)
		o = low_at(x, e->h);
	else if (!strchr(w, ' ') && l <= 40 &&
	         (o = low_at(x, low_hash(w, l))) && o->code)
		o = NULL;	/* #641: code too (`ripgrep`): a tool's name */
	if (e->name &&
	    ((e->nturn > XR_SPREAD_MIN &&
	      e->nturn * 100 > x->maxturn * XR_SPREAD_PCT) ||
	     (b && !strcasecmp(b + 1, w))))
		return 0;
	/* #628: a one-word bold the prose also says plain is emphasis
	** (**important**), unless (#641) the session also has it as code (a
	** code span's, command's or path's word). An -ing or -ed name said
	** lowercase at all is a verb a heading capitalises (Solving), else a
	** name (Beijing, Alfred) */
	if (o && o->n && (!e->name || (l >= 5 && (!strcmp(w + l - 3, "ing") ||
	                                          !strcmp(w + l - 2, "ed")))))
		return 0;
	return e->nturn >= 2 && (!o || o->n < e->nunit);
}

static size_t
ix_nshown(const struct xr_index *x)
{
	size_t k, n = 0;

	for (k = 0; x && k < x->n; k++)
		n += ix_shown(x, &x->v[k]);
	return n;
}

static uint64_t
ix_count(const struct xr_index *x, const struct xr_ent *e)
{
	return x->per_row ? e->nrow : e->nunit;
}

/* ---- refs: the --ref scan's lines (3.4) ------------------------------------ */

#define XR_SENT 400		/* a mention's sentence, bytes (#478) */
#define XR_HELD 199		/* a file's newest mentions, after its first */
#define XR_RING (XR_HELD + 1)	/* light keeps its newest 200 (#303) */

struct xr_scan
{
	FILE *f;
	char key[XR_KEY_MAX + 16];
	const char *session, *project;	/* this file's session */
	const char *s0, *p0;	/* <n>'s (#405: a define_command's answer) */
	int live0;
	int defs;		/* definitions found, files done (#405) */
	char dwarn[600];	/* #405: the define_command's failure, for done */
	int live, full, shell, budget;
	int scope, other, same;	/* --scope; this file another session's, in
				** <n>'s project dir */
	const char *sid;	/* this file's session id (#479) */
	long long seen;		/* another session's last activity, -1 none */
	long long t0;
	long long blocked;	/* ms blocked writing to the reader: not the
				** budget's, not --full's 10 s (#236) */
	uint64_t written;
	size_t room;		/* kept under the cap for the tally and done */
	/* this file */
	uint64_t nunit, lastunit, nrow, lastrow, lines, lastoff, lasth, foff;
				/* foff: light, a shell's result's unit */
	int found, ndefs, mentioned;
	int olddefs;		/* light shell: the held definitions are an
				** older block's, kept till a newer one comes */
	uint64_t defh[XR_DEFS];
	char *held[XR_RING];
	uint64_t hoff[XR_RING];	/* light: each held line's offset */
	size_t hn, h0;
	uint64_t dropped;	/* mention lines the XR_HELD bound left out */
	/* the scan */
	uint64_t files, bytes, base, too_long;
	uint64_t cs, cp, cps, ca, cas;	/* 3.4's counts, files done */
	int stop, out_full;
	int hold, took;		/* light (#377): the budget waits while hold (a
				** window, or the scan's first one), so a cut
				** drops older windows, never the newest's lines;
				** 2: the first's cwd walk, which the budget ends,
				** not the scan (#387); took: the first was taken */
	int cancel;		/* a write failed: 1 EPIPE (the reader left), 2 other */
	const char *why;
	long long last;
	/* a term's first mention this file (#458): its sentence, offset, time
	** and chapter, the definition xr_scan_file writes */
	char *tsent;
	uint64_t toff;
	long long tat;
	char tch[48];
	/* #515: the URL's newest fetch: its page title, time, offset, session */
	char ftitle[XR_TITLE_MAX * 4 + 1], fsess[256];
	long long fat;
	uint64_t foff2;
	int fetched;
	/* #534: the first D5 definition line, written by xr_scan_done only
	** when no other rule defined the ref; its time and offset */
	char *lead;
	long long lat;
	uint64_t loff;
};

long long
xr_now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* A file's tally line (3.4); mentions_dropped: the mention lines past the
** first and the newest 199 (light: the newest 200), counted in count but
** not written. */
static char *
tally_line(const struct xr_scan *x, uint64_t count, uint64_t dropped,
           int partial)
{
	char *b = NULL;
	size_t bl;
	FILE *m = open_memstream(&b, &bl);

	if (!m)
		return NULL;
	fputs("{\"schema\":1,\"tally\":{\"session\":", m);
	xr_put_str(m, x->session);
	fprintf(m, ",\"live\":%s,\"project\":", x->live ? "true" : "false");
	xr_put_str(m, x->project);
	/* partial: the per-file range cap cut it (3.4); a stop says so in done */
	fprintf(m, ",\"count\":%llu,\"definitions\":%d,\"partial\":%s,"
	        "\"mentions_dropped\":%llu}}\n", (unsigned long long)count,
	        x->ndefs, partial ? "true" : "false",
	        (unsigned long long)dropped);
	if (fclose(m) != 0)
	{
		free(b);
		return NULL;
	}
	return b;
}

struct xr_scan *
xr_scan_new(FILE *f, const char *key, const char *session,
            const char *project, int live, int full, int shell, int budget,
            long long t0)
{
	struct xr_scan *x = calloc(1, sizeof *x);
	char *t;

	if (!x)
		return NULL;
	x->f = f;
	snprintf(x->key, sizeof x->key, "%s", key);
	x->session = x->s0 = session;
	x->project = x->p0 = project;
	x->live = x->live0 = live;
	x->full = full;
	x->shell = shell;
	x->budget = budget;
	x->t0 = x->last = t0;
	/* room for done and the widest tally: both always go (3.4) */
	if (!(t = tally_line(x, UINT64_MAX, UINT64_MAX, 1)))
	{
		free(x);
		return NULL;
	}
	x->room = 1024 + strlen(t);
	free(t);
	return x;
}

void
xr_scan_free(struct xr_scan *x)
{
	size_t k;

	if (!x)
		return;
	for (k = 0; k < x->hn; k++)
		free(x->held[(x->h0 + k) % XR_RING]);
	free(x->tsent);
	free(x->lead);
	free(x);
}

/* A failed write ends the scan as a cancel (FROZEN 3.4): nothing more is
** written, `done` included. */
static int
sc_fail(struct xr_scan *x, int epipe)
{
	if (!x->cancel)
		x->cancel = epipe ? 1 : 2;
	x->stop = 1;
	x->why = "cancel";
	return -1;
}

/* stdio's verdict on x->f after a write or flush that returned ok. */
static int
sc_check(struct xr_scan *x, int ok)
{
	return ok && !ferror(x->f) ? 0 : sc_fail(x, errno == EPIPE);
}

/* A flush; its wait for the reader goes to blocked. */
static int
sc_flush(struct xr_scan *x)
{
	long long t = xr_now_ms();
	int ok = fflush(x->f) == 0;

	x->blocked += xr_now_ms() - t;
	return sc_check(x, ok);
}

static int
sc_put(struct xr_scan *x, const char *l, size_t n)
{
	long long t = xr_now_ms();
	size_t w = fwrite(l, 1, n, x->f);

	x->blocked += xr_now_ms() - t;
	if (sc_check(x, w == n) != 0)
		return -1;
	x->written += n;
	return 0;
}

/* One line under the 4 MiB cap, with room kept for the tally and `done`
** (3.4). */
static int
sc_line(struct xr_scan *x, const char *l, size_t n)
{
	if (x->out_full || x->cancel)
		return -1;
	if (x->written + n + x->room > xr_lim.out)
	{
		x->out_full = x->stop = 1;
		x->why = "output";
		return -1;
	}
	return sc_put(x, l, n);
}

/* A line built on a memstream, then sent. */
static FILE *
ln_open(char **b, size_t *bl)
{
	*b = NULL;
	return open_memstream(b, bl);
}

/* *b is the memstream's buffer: valid only once m is closed. */
static void
ln_send(struct xr_scan *x, FILE *m, char **b, size_t *bl)
{
	if (fclose(m) == 0)
		(void)sc_line(x, *b, *bl);
	free(*b);
}

static void
put_at(FILE *m, long long at)
{
	if (at >= 0)
		fprintf(m, "%lld", at);
	else
		fputs("null", m);
}

/* The sentence of l[0, ll) holding [s, *b) (#458): from past the last ". ",
** "! " or "? " before s (*a) to past the first one at or after *b. */
static void
sent_ends(const char *l, size_t ll, size_t s, size_t *a, size_t *b)
{
	for (*a = s; *a >= 2; --*a)
		if ((l[*a - 1] == ' ' || l[*a - 1] == '\t') &&
		    memchr(".!?", l[*a - 2], 3))
			break;
	if (*a < 2)
		*a = 0;
	for (; *b < ll; ++*b)
		if (memchr(".!?", l[*b], 3) &&
		    (*b + 1 == ll || l[*b + 1] == ' ' || l[*b + 1] == '\t'))
		{
			++*b;
			break;
		}
}

static int
sent_brk(const char *l, size_t i)
{
	return (unsigned char)l[i] <= ' ' || l[i] == 0x7f;
}

/* A mention's sentence (#478): sent_ends' around the ref l[s, e), trimmed,
** a list item's marker off, at most XR_SENT bytes in o (XR_SENT + 1):
** where it is cut, on a word (on a scalar when the word would drop over
** half that side's room) and a scalar, "\u2026 " / " \u2026" mark it and
** the ref stays whole. Controls are spaces and an invalid byte '?', one
** byte each, so [*ss, *se) is the ref's bytes in o. A ref the marks leave
** no room around is alone, with the marks that fit; one over XR_SENT bytes
** has *ss = *se = SIZE_MAX, the sentence cut from its start. */
static void
ref_sentence(const char *l, size_t ll, size_t s, size_t e, char *o,
             size_t *ss, size_t *se)
{
	size_t a, b = e, n, lo, hi, i, adv, bd, l0, h0, k = 0;
	long av = XR_SENT - (long)(e - s), lw, rw;
	int keep = 1;
	const char *t;

	sent_ends(l, ll, s, &a, &b);
	n = b - a;
	t = trim(l + a, &n);
	a = (size_t)(t - l);
	b = a + n;
	if (s - a >= 2 && memchr("-*+", l[a], 3) && l[a + 1] == ' ')
		a += 2;
	lo = a;
	hi = b;
	if (b - a > XR_SENT)
	{
		lw = av / 2;
		rw = av - lw;
		if ((long)(s - a) <= lw)
			lw = (long)(s - a), rw = av - lw - 4;
		else if ((long)(b - e) <= rw)
			rw = (long)(b - e), lw = av - rw - 4;
		else
			lw -= 4, rw -= 4;
		keep = lw >= 0 && rw >= 0;
		if (!keep && av >= 0)	/* the ref alone fits: as many marks */
		{
			lo = s;
			hi = e;
			keep = 1;
			goto put;
		}
		if (!keep)	/* no room for the ref whole: the start, cut */
			hi = a + u8_cut(l + a, XR_SENT - 4);
		else
		{
			lo = s - (size_t)lw;
			hi = e + u8_cut(l + e, (size_t)rw);
		}
		/* the left on a scalar and a word: past the word it starts in,
		** unless that drops over half the side's room (then the scalar) */
		while (lo < s && ((unsigned char)l[lo] & 0xc0) == 0x80)
			lo++;
		l0 = lo;
		if (lo > a && !sent_brk(l, lo) && !sent_brk(l, lo - 1))
			while (lo < s && !sent_brk(l, lo))
				lo++;
		if (keep && (long)(lo - l0) > lw / 2)
			lo = l0;
		do	/* a mark after the spaces is skipped too */
		{
			l0 = lo;
			while (lo < s && (adv = xr_u8_cont(l + lo, s - lo)))
				lo += adv;
			lo += xr_ri2(l, lo, s);
			/* and a C1 control, drawn as spaces (#504) */
			while (lo < s && (sent_brk(l, lo) || (lo + 1 < s &&
			       (unsigned char)l[lo] == 0xc2 &&
			       (unsigned char)l[lo + 1] >= 0x80 &&
			       (unsigned char)l[lo + 1] < 0xa0)))
				lo += sent_brk(l, lo) ? 1 : 2;
		} while (lo != l0);
		/* the right before the word it ends in, past the ref (whole when
		** kept, else cut on a scalar) */
		bd = keep ? e : s;
		h0 = hi;
		if (hi < b && !sent_brk(l, hi) && !sent_brk(l, hi - 1))
		{
			for (i = hi; i > bd && !sent_brk(l, i - 1); i--)
				;
			if (i > bd || keep)
				hi = i > bd ? i : bd;
			if (keep && (long)(h0 - hi) > rw / 2)
				hi = h0;
		}
		while (hi > bd && sent_brk(l, hi - 1))
			hi--;
	}
put:
	if (lo > a && hi - lo + 4 <= XR_SENT)
		k += u8_put(o + k, 0x2026), o[k++] = ' ';
	*ss = *se = SIZE_MAX;
	if (keep)
		*ss = k + (s - lo), *se = *ss + (e - s);
	for (i = lo; i < hi; i += adv)
	{
		unsigned char c = (unsigned char)l[i];

		adv = dch_utf8_len((const unsigned char *)l + i, hi - i);
		if (!adv)
			o[k++] = '?', adv = 1;
		else if (c < ' ' || c == 0x7f || (c == 0xc2 &&
		         (unsigned char)l[i + 1] < 0xa0))
			memset(o + k, ' ', adv), k += adv;
		else
			memcpy(o + k, l + i, adv), k += adv;
	}
	if (hi < b && k + 4 <= XR_SENT)
		o[k++] = ' ', k += u8_put(o + k, 0x2026);
	o[k] = '\0';
}

/* The line around the span, at most 200 scalars (3.4). */
static char *
cut_line(const char *l, size_t ll, size_t s, size_t e)
{
	size_t tot = scalars(l, ll), ss = scalars(l, s), sl = scalars(l + s, e - s);
	size_t from = 0, a, b, k, i;
	char *o;

	if (tot > 200)
	{
		if (sl >= 200)
			from = ss;
		else
		{
			from = ss > (200 - sl) / 2 ? ss - (200 - sl) / 2 : 0;
			if (from + 200 > tot)
				from = tot - 200;
		}
	}
	for (i = k = 0; i < ll && k < from; k++)
		(void)u8_next((const unsigned char *)l + i, ll - i, &a), i += a;
	b = i + clip(l + i, ll - i, 200);
	if (!(o = malloc(b - i + 1)))
		return NULL;
	memcpy(o, l + i, b - i);
	o[b - i] = '\0';
	return o;
}

static char *
mention_line(struct xr_scan *x, const struct xr_hit *h)
{
	char *b, *line = cut_line(h->line, h->ll, h->sp->s, h->sp->e);
	char sent[XR_SENT + 1];
	size_t bl, ss, se;
	FILE *m = ln_open(&b, &bl);

	if (!m || !line)
	{
		if (m)
			fclose(m);
		free(line);
		free(m ? b : NULL);
		return NULL;
	}
	fputs("{\"schema\":1,\"mention\":{\"session\":", m);
	xr_put_str(m, x->session);
	fputs(",\"session_id\":", m);
	put_or_null(m, x->sid);
	fputs(",\"chapter\":", m);
	/* <n>'s and its project's other sessions' only (#479) */
	put_or_null(m, x->other && !x->same ? NULL : h->chapter);
	fputs(",\"at\":", m);
	put_at(m, h->at);
	if (h->who)	/* Claude's only */
	{
		fputs(",\"who\":", m);
		xr_put_str(m, h->who);
		fputs(",\"tool\":", m);
		put_or_null(m, h->tool);
	}
	fputs(",\"line\":", m);
	xr_put_str(m, line);
	/* #478: the turn, and the sentence around the ref with its bytes */
	ref_sentence(h->line, h->ll, h->sp->s, h->sp->e, sent, &ss, &se);
	fputs(",\"turn\":", m);
	if (h->turn && (!x->other || x->same))
		fprintf(m, "%llu", (unsigned long long)h->turn);
	else
		fputs("null", m);
	if (x->other && x->same)	/* #479: what the card's headers show */
	{
		fputs(",\"turn_title\":", m);
		put_or_null(m, h->turn ? h->ttitle : NULL);
		fputs(",\"last_active\":", m);
		put_at(m, x->seen);
	}
	fputs(",\"sentence\":", m);
	xr_put_str(m, sent);
	if (ss == SIZE_MAX)
		fputs(",\"span\":null", m);
	else
		fprintf(m, ",\"span\":[%zu,%zu]", ss, se);
	fprintf(m, ",\"offset\":%llu,\"live\":%s,\"project\":",
	        (unsigned long long)h->off, x->live ? "true" : "false");
	xr_put_str(m, x->project);
	fputs(",\"read\":", m);	/* #517: last, the keys before unchanged */
	put_or_null(m, h->read);
	fputs("}}\n", m);
	free(line);
	if (fclose(m) != 0)
	{
		free(b);
		return NULL;
	}
	return b;
}

/* Light's mention lines (#303): its windows come newest first, a window's
** lines oldest first, so the file's newest XR_RING are kept by offset, in
** the order they came: a newer line puts out the oldest held one. --full's
** too, its middle read last (#387): XR_HELD after a first put out, else
** the oldest is kept and the second oldest goes; they come out oldest
** first (xr_scan_file). */
static void
sc_hold(struct xr_scan *x, char *b, uint64_t off)
{
	size_t k, o = 0, m;
	int keep = 0, old = x->full && !x->mentioned;

	if (x->hn == (x->full && x->mentioned ? XR_HELD : XR_RING))
	{
		for (k = 1; k < x->hn; k++)
			if (x->hoff[k] < x->hoff[o])
				o = k;
		if (old && off < x->hoff[o])
			keep = 1;	/* the new oldest: the old one is second */
		else if (old)
			for (m = o, o = !m, k = 0; k < x->hn; k++)
				if (k != m && x->hoff[k] < x->hoff[o])
					o = k;
		x->dropped++;
		if (!keep && x->hoff[o] > off)
		{
			free(b);
			return;
		}
		free(x->held[o]);
		x->hn--;
		memmove(x->held + o, x->held + o + 1, (x->hn - o) * sizeof *x->held);
		memmove(x->hoff + o, x->hoff + o + 1, (x->hn - o) * sizeof *x->hoff);
	}
	x->held[x->hn] = b;
	x->hoff[x->hn++] = off;
}

/* The sentence of l[0, ll) holding [s, e) (#458): from past the last ". ",
** "! " or "? " before s to the first after e, trimmed, at most XR_PASSAGE
** scalars; malloc'd. */
static char *
term_sentence(const char *l, size_t ll, size_t s, size_t e)
{
	size_t a, b = e, n;
	const char *t;
	char *o;

	sent_ends(l, ll, s, &a, &b);
	n = b - a;
	t = trim(l + a, &n);
	n = clip(t, n, XR_PASSAGE);
	if ((o = malloc(n + 1)))
	{
		memcpy(o, t, n);
		o[n] = '\0';
	}
	return o;
}

/* A term's definition (#458): the sentence of its first mention in this
** file, "source":"first mention"; counted with the file's definitions. */
static void
term_def(struct xr_scan *x)
{
	char *b, title[XR_TITLE_MAX * 4 + 1];
	size_t bl;
	FILE *m = ln_open(&b, &bl);

	if (!m)
		return;
	xr_title(x->tsent, strlen(x->tsent) | XR_WHOLE, title, sizeof title);
	fputs("{\"schema\":1,\"definition\":{\"session\":", m);
	xr_put_str(m, x->session);
	fprintf(m, ",\"live\":%s,\"project\":", x->live ? "true" : "false");
	xr_put_str(m, x->project);
	fputs(",\"at\":", m);
	put_at(m, x->tat);
	fputs(",\"title\":", m);
	xr_put_str(m, title);
	if (x->full || (!x->shell && !x->other))
	{
		fputs(",\"passage\":", m);
		xr_put_str(m, x->tsent);
	}
	fprintf(m, ",\"rule\":\"term\",\"offset\":%llu,\"chapter\":",
	        (unsigned long long)x->toff);
	put_or_null(m, x->other || !x->tch[0] ? NULL : x->tch);
	fputs(",\"source\":\"first mention\"}}\n", m);
	x->ndefs++;
	ln_send(x, m, &b, &bl);
}

/* #515: h a fetch's definition of x's URL, written another way */
static int
fetch_of(const struct xr_scan *x, const struct xr_hit *h)
{
	char a[XR_KEY_MAX + 1], b[XR_KEY_MAX + 1];
	size_t ha, hb;

	return h->title && h->rule && !strcmp(h->rule, "fetch") && h->sp->shape == XR_URL &&
	       !strncmp(x->key, "url:", 4) &&
	       (url_norm(xr_span_text(h->sp), a, &ha),
	        url_norm(x->key + 4, b, &hb), !strcmp(a, b));
}

static void
sc_hit(void *ctx, const struct xr_hit *h)
{
	struct xr_scan *x = ctx;
	char *b;
	size_t bl;
	FILE *m;

	/* #628: a bold term matches its key in any case, a name exactly */
	if (x->stop || (strcmp(h->sp->key, x->key) && !fetch_of(x, h) &&
	                (h->sp->rule != 'B' || strcasecmp(h->sp->key, x->key))))
		return;
	/* light reads a shell's ring oldest first: a newer block's result puts
	** out the older one's (recency first, #396); why marks it, the stop
	** comes at the ring's end (xr_scan_file). Its held lines are
	** definitions only (S18): a newer block's first definition frees
	** them (#403); else they stay to the ring's end */
	if (x->found && x->shell && h->unit != x->foff)
	{
		x->olddefs = x->hn > 0;
		x->nunit = x->lastunit = x->nrow = x->lastrow = x->lines = 0;
		x->lastoff = x->lasth = 0;
		x->foff = h->unit;
		x->why = "first";
	}
	if (h->title)
	{
		uint64_t th = title_hash(h->title);
		int k, lead = h->rule && !strcmp(h->rule, "D5");

		if (h->rule && !strcmp(h->rule, "fetch") && (!x->fetched || h->at > x->fat ||
		    (h->at == x->fat && h->off > x->foff2)))
		{
			snprintf(x->ftitle, sizeof x->ftitle, "%s", h->title);
			snprintf(x->fsess, sizeof x->fsess, "%s", x->session);
			x->fat = h->at;
			x->foff2 = h->off;
			x->fetched = 1;
		}
		if (lead)
		{
			if (x->lead && (h->at > x->lat ||
			                (h->at == x->lat && h->off >= x->loff)))
				goto anchor;	/* not the first D5 */
		}
		else
		{
			if (x->olddefs)	/* a newer definition puts out the older */
			{
				for (k = 0; k < (int)x->hn; k++)
					free(x->held[k]);
				x->hn = x->h0 = 0;
				x->ndefs = x->olddefs = 0;
			}
			for (k = 0; k < x->ndefs && x->defh[k] != th; k++)
				;
			/* a line per distinct title, at most XR_DEFS (3.8) */
			if (k < x->ndefs || x->ndefs == XR_DEFS)
				goto anchor;
			x->defh[x->ndefs++] = th;
		}
		if (!(m = ln_open(&b, &bl)))
			return;
		fputs("{\"schema\":1,\"definition\":{\"session\":", m);
		xr_put_str(m, x->session);
		fprintf(m, ",\"live\":%s,\"project\":", x->live ? "true" : "false");
		xr_put_str(m, x->project);
		fputs(",\"at\":", m);
		put_at(m, h->at);
		fputs(",\"title\":", m);
		xr_put_str(m, h->title);
		/* a shell <n> and every other session in light mode: titles and
		** counts only (S18, K4.2) */
		if (x->full || (!x->shell && !x->other))
		{
			fputs(",\"passage\":", m);
			put_or_null(m, h->passage);
		}
		fprintf(m, ",\"rule\":\"%s\",\"offset\":%llu,\"chapter\":", h->rule,
		        (unsigned long long)h->off);
		put_or_null(m, x->other ? NULL : h->chapter);
		fputs("}}\n", m);
		if (lead)
		{
			if (fclose(m) == 0)
			{
				free(x->lead);
				x->lead = b;
				x->lat = h->at;
				x->loff = h->off;
			}
			else
				free(b);
		}
		else if (x->full || !x->shell)
			ln_send(x, m, &b, &bl);
		else if (fclose(m) == 0)	/* a newer definition frees it */
		{
			x->held[x->hn] = b;
			x->hoff[x->hn++] = h->off;
		}
		else
			free(b);
	}
	else
	{
		int newrow = !x->nrow || x->lastrow != h->row;
		uint64_t lh = fnv(h->line, h->ll);
		int newline = !x->lines++ || x->lastoff != h->off ||
		              x->lasth != lh;
		char *ts;

		/* a term's first mention seen: its sentence defines it (#458) */
		if (h->sp->shape == XR_TERM && (!x->tsent || h->off < x->toff) &&
		    (ts = term_sentence(h->line, h->ll, h->sp->s, h->sp->e)))
		{
			free(x->tsent);
			x->tsent = ts;
			x->toff = h->off;
			x->tat = h->at;
			snprintf(x->tch, sizeof x->tch, "%s",
			         h->chapter ? h->chapter : "");
		}

		if (!x->nunit || x->lastunit != h->unit)
		{
			x->nunit++;
			x->lastunit = h->unit;
		}
		if (newrow)
		{
			x->nrow++;
			x->lastrow = h->row;
		}
		/* one line per source line (a Claude entry, a shell row); never
		** in light mode for a shell <n> (S18) or another project's
		** session (K4.2; #479: <n>'s project's other sessions' go) */
		x->lastoff = h->off;
		x->lasth = lh;
		if (newline && (x->full || (!x->shell && (!x->other || x->same)))
		    && (b = mention_line(x, h)))
		{
			/* --full's first, at once when the head's: no older one
			** can come (a shell's rows come in order) */
			if (x->full && !x->hn && !x->mentioned &&
			    (x->shell || h->off < xr_lim.head))
			{
				x->mentioned = 1;
				(void)sc_line(x, b, strlen(b));
				free(b);
			}
			else if (!x->full || !x->shell)
				sc_hold(x, b, h->off);
			else	/* a shell's newest, by arrival */
			{
				if (x->hn == XR_HELD)
				{
					free(x->held[x->h0]);
					x->h0 = (x->h0 + 1) % XR_RING;
					x->hn--;
					x->dropped++;
				}
				x->held[(x->h0 + x->hn++) % XR_RING] = b;
			}
		}
	}
	/* light: the first result (a wider scope: another session's, R5) ends
	** the scan once its line is done, so a definition keeps its anchor's
	** mention; a shell's ring is read whole, its newest block leading */
anchor:
	if (!x->full && !x->found && (!x->scope || x->other))
	{
		x->found = 1;
		x->foff = h->unit;
	}
}

void
xr_scan_sink(struct xr_scan *x, struct xr_sink *k)
{
	k->hit = sc_hit;
	k->ctx = x;
}

/* 3.4's counts: the files done, plus cur, this file's so far */
static void
put_counts(FILE *m, const struct xr_scan *x, uint64_t cur)
{
	uint64_t s = x->cs, p = x->cp, ps = x->cps, a = x->ca, as = x->cas;

	if (!x->other)
		s += cur;
	else if (x->same)
		p += cur, ps += cur > 0;
	else
		a += cur, as += cur > 0;
	fprintf(m, "\"counts\":{\"session\":%llu,\"project\":%llu,"
	        "\"project_sessions\":%llu,\"all\":", (unsigned long long)s,
	        (unsigned long long)p, (unsigned long long)ps);
	if (x->scope == 2)
		fprintf(m, "%llu,\"all_sessions\":%llu}", (unsigned long long)a,
		        (unsigned long long)as);
	else
		fputs("null,\"all_sessions\":null}", m);
}

int
xr_scan_tick(void *ctx, uint64_t bytes)
{
	struct xr_scan *x = ctx;
	long long now = xr_now_ms();

	x->bytes = x->base + bytes;
	/* this session's first hit (#379): its window is read to its end, so
	** the answer keeps that window's newest mentions, not its oldest */
	if (!x->stop && x->found && !x->shell && !(x->hold && !x->other))
	{
		x->stop = 1;
		x->why = "first";
	}
	else if (!x->stop && !x->full && !xr_noclock && x->hold != 1 &&
	         now - x->t0 - x->blocked >= x->budget)
	{
		if (x->hold)	/* 2: it ends the first window's cwd walk (#387) */
			return 1;
		x->stop = 1;
		x->why = "budget";
	}
	else if (!x->stop && (x->full || xr_noclock || x->hold) &&
	         now - x->t0 - x->blocked >= xr_lim.ms)
	{
		x->stop = 1;
		x->why = "time";
	}
	else if (!x->stop && x->bytes > xr_lim.bytes)
	{
		x->stop = 1;
		x->why = "bytes";
	}
	/* one progress line per 250 ms window while the scan runs (R6) */
	if (!x->stop && now - x->last >= 250)
	{
		char *b;
		size_t bl;
		FILE *m = ln_open(&b, &bl);

		x->last += (now - x->last) / 250 * 250;
		if (m)
		{
			fprintf(m, "{\"schema\":1,\"progress\":{\"files\":%llu,"
			        "\"bytes\":%llu,\"partial\":true,",
			        (unsigned long long)x->files + 1,
			        (unsigned long long)x->bytes);
			put_counts(m, x, x->nunit);
			fputs("}}\n", m);
			ln_send(x, m, &b, &bl);
			if (!x->cancel)
				(void)sc_flush(x);
		}
	}
	return x->stop;
}

void
xr_scan_file(struct xr_scan *x, uint64_t bytes, uint64_t too_long,
             int partial, int per_row)
{
	char *b;
	size_t bl, k;
	uint64_t count = per_row ? x->nrow : x->nunit;

	x->files++;
	if (x->found && !x->stop && x->shell && x->why)
		x->stop = 1;	/* the ring read, an older block's result put out */
	/* a first hit that ended after the file's last byte stopped nothing:
	** the next file's tick (xr_scan_next) stops the scan if one follows */
	if (x->stop && !x->shell && x->why && !strcmp(x->why, "first") &&
	    x->bytes >= x->base && x->bytes - x->base >= bytes)
		x->stop = 0, x->why = NULL;
	if (x->stop && !x->shell && x->bytes >= x->base)
		bytes = x->bytes - x->base;	/* stopped: what the ticks saw */
	x->base += bytes;
	x->bytes = x->base;
	x->too_long += too_long;
	for (k = 1; x->full && !x->shell && k < x->hn; k++)	/* oldest first */
	{
		size_t j = k;
		char *l = x->held[k];
		uint64_t o = x->hoff[k];

		for (; j > 0 && x->hoff[j - 1] > o; j--)
			x->held[j] = x->held[j - 1], x->hoff[j] = x->hoff[j - 1];
		x->held[j] = l;
		x->hoff[j] = o;
	}
	if (x->tsent && !x->cancel)
		term_def(x);
	free(x->tsent);
	x->tsent = NULL;
	for (k = 0; k < x->hn; k++)
	{
		char *l = x->held[(x->h0 + k) % XR_RING];

		(void)sc_line(x, l, strlen(l));
		free(l);
	}
	x->hn = x->h0 = 0;
	if (!x->other)
		x->cs = count;
	else if (x->same)
		x->cp += count, x->cps += count > 0;
	else
		x->ca += count, x->cas += count > 0;
	b = tally_line(x, count, x->dropped, partial);
	x->defs += x->ndefs;
	/* the next file starts from nothing; found and the stop carry on */
	x->nunit = x->lastunit = x->nrow = x->lastrow = x->lines = 0;
	x->lastoff = x->lasth = 0;
	x->ndefs = x->mentioned = x->olddefs = 0;
	x->dropped = 0;
	if (!b)
		return;
	/* the tally goes past a full output: sc_line kept its room */
	bl = strlen(b);
	if (!x->cancel && x->written + bl + 1024 <= xr_lim.out)
		(void)sc_put(x, b, bl);
	free(b);
	if (partial && !x->why)
		x->why = "range";
}

int
xr_scan_first(struct xr_scan *x, const char *session_id, int shape,
              const char *text)
{
	char *b;
	size_t bl;
	FILE *m = ln_open(&b, &bl);
	int rc;

	x->sid = session_id;

	if (!m)
		return -1;
	fputs("{\"schema\":1,\"first\":{\"session\":", m);
	xr_put_str(m, x->session);
	fputs(",\"session_id\":", m);
	xr_put_str(m, session_id);
	fputs(",\"key\":", m);
	xr_put_str(m, x->key);
	fprintf(m, ",\"shape\":\"%s\",\"text\":", xr_shape_name[shape]);
	xr_put_str(m, text);
	fputs(",\"project\":", m);
	xr_put_str(m, x->project);
	fprintf(m, ",\"mode\":\"%s\",\"scope\":\"%s\",\"budget_ms\":",
	        x->full ? "full" : "light",
	        x->scope == 2 ? "all" : x->scope ? "project" : "session");
	if (x->full)
		fputs("null", m);
	else
		fprintf(m, "%d", x->budget);
	fprintf(m, ",\"elapsed_ms\":%lld}}\n", xr_now_ms() - x->t0);
	if (fclose(m) != 0)
	{
		free(b);
		return -1;
	}
	rc = sc_line(x, b, strlen(b));
	free(b);
	return rc == 0 ? sc_flush(x) : -1;
}

int
xr_scan_done(struct xr_scan *x)
{
	int partial = x->stop || x->why != NULL;

	if (!x->cancel && x->lead && !x->defs &&
	    sc_line(x, x->lead, strlen(x->lead)) == 0)
		x->defs = 1;	/* #534: D5 only when nothing else defined it */
	if (x->cancel)
		return -1;	/* a cancel has no done line */
	fprintf(x->f, "{\"schema\":1,\"done\":true,\"partial\":%s,",
	        partial ? "true" : "false");
	put_counts(x->f, x, 0);
	fputs(",\"why\":", x->f);
	put_or_null(x->f, partial ? x->why : NULL);
	fprintf(x->f, ",\"files\":%llu,\"bytes\":%llu,\"lines_too_long\":%llu",
	        (unsigned long long)x->files, (unsigned long long)x->bytes,
	        (unsigned long long)x->too_long);
	if (x->dwarn[0])	/* #405: only with a define_command that failed */
	{
		fputs(",\"define_warn\":", x->f);
		xr_put_str(x->f, x->dwarn);
	}
	fputs("}\n", x->f);
	return sc_flush(x);
}

void
xr_scan_lead(struct xr_scan *x)
{
	const char *d = x->lead && !x->defs ? strchr(x->lead + 1, '{') : NULL;
	char *b;
	size_t bl;
	FILE *m;

	if (!d || !(m = ln_open(&b, &bl)))
		return;
	fprintf(m, "{\"schema\":1,\"lead\":%s", d);	/* the definition's object */
	ln_send(x, m, &b, &bl);
	(void)sc_flush(x);
}

int
xr_scan_defs(const struct xr_scan *x)
{
	return x->defs;	/* not a held D5 (#559): define_command outranks it */
}

int
xr_scan_cmd_def(struct xr_scan *x, const char *row)
{
	char *b;
	size_t bl, n = strlen(row);
	FILE *m;

	if (n < 2 || row[0] != '{' || row[n - 1] != '}' || !(m = ln_open(&b, &bl)))
		return -1;
	fputs("{\"schema\":1,\"definition\":{\"session\":", m);
	xr_put_str(m, x->s0);
	fprintf(m, ",\"live\":%s,\"project\":", x->live0 ? "true" : "false");
	xr_put_str(m, x->p0);
	fputs(",\"at\":null,", m);
	fwrite(row + 1, 1, n - 2, m);	/* title, passage, url, status */
	fputs(",\"rule\":\"command\",\"offset\":null,\"chapter\":null,"
	      "\"source\":\"command\"}}\n", m);
	if (fclose(m) != 0)
	{
		free(b);
		return -1;
	}
	n = (size_t)(sc_line(x, b, bl) == 0 && sc_flush(x) == 0);
	free(b);
	x->defs += (int)n;	/* #502: so the built-in commit resolver yields */
	return n ? 0 : -1;
}

void
xr_scan_define_warn(struct xr_scan *x, const char *warn)
{
	snprintf(x->dwarn, sizeof x->dwarn, "%s", warn);
}

int
xr_scan_full(const struct xr_scan *x)
{
	return x->full;
}

int
xr_scan_cancelled(const struct xr_scan *x)
{
	return x->cancel;
}

void
xr_scan_scope(struct xr_scan *x, int scope)
{
	x->scope = scope;
}

int
xr_scan_next(struct xr_scan *x, const char *session, const char *sid,
             const char *project, int live, int same, long long seen)
{
	if (!x->stop && (x->files >= xr_lim.files || x->bytes >= xr_lim.bytes))
	{
		x->stop = 1;	/* a cap used up: the next file is not opened */
		x->why = x->files >= xr_lim.files ? "files" : "bytes";
	}
	if (xr_scan_tick(x, 0))	/* the budget, 10 s, a result, progress */
		return 1;
	x->session = session;
	x->project = project;
	x->live = live;
	x->same = same;
	x->sid = sid;
	x->seen = seen;
	x->other = 1;
	x->shell = 0;	/* a Claude file: <n>'s shell rules end with its ring */
	return 0;
}

/* ---- Claude: the assembler ------------------------------------------------- */

#define XR_THREADS 1024
#define XR_ID_MAX 64

/* An open call as the refs see it: its tier and, for Bash, its command. */
enum { RC_BASH, RC_OTHER, RC_SEARCH, RC_CARD };
struct rcall
{
	char id[XR_ID_MAX + 1];
	int kind;
	char *cmd;		/* RC_BASH: <= XR_BASH_MAX bytes */
	size_t cl;
	char chapter[48];	/* the call's chapter anchor, "" for none */
	char name[128];		/* the call's tool name, for its result's mention (MCP names run long) */
	uint64_t off;
	long long at;
	int cxdone;		/* #657: its Codex item_completed defined it */
};

struct pend
{
	char *id;
	long long ord;		/* the chapter its block is in; -1: a thread's */
	int quiet;		/* Grep/Glob with a pattern: the search card
				** shows no error (TranscriptVerbosity.isError) */
	int tn;			/* #296: an edit's tool in its turn's tally, else
				** -1; its input's diffstat and file */
	unsigned long long add, del;
	uint64_t fh;
};

/* #296: the open turn's tools, as Focus view's one line: calls per name,
** and an edit tool's distinct files and lines added and removed */
#define XR_TNAMES      64		/* names a turn counts */
#define XR_TFILES      256		/* edited files a turn counts */
#define XR_TNAME       40		/* a name's bytes in the line */
struct tname
{
	char name[XR_TNAME + 1];
	unsigned long calls, files;
	unsigned long long add, del;
	int edit;
};
struct tally
{
	long long ord;		/* its chapter */
	int n, nf, dirty;
	struct tname v[XR_TNAMES];
	struct { uint64_t h; int tn; } f[XR_TFILES];
};

struct xr_claude
{
	struct xr_chapters ch;
	int turn, lead, bare;	/* bare: the last main block is a compaction
				** with no summary (mergeSummary's target) */
	int titled;		/* the open chapter has its prompt */
	int queued;		/* #615: the prompt being blocked is a
				** queued_command attachment */
	int stopped;		/* an end_turn since the open chapter began */
	int ended;		/* #615: since the open chapter began, 1 an
				** end_turn, 2 a turn_duration */
	int durs;		/* #620: a turn_duration seen: the turn ends at
				** one, not at an end_turn (a Stop hook can
				** block that stop) */
	uint64_t hold;		/* #620: before any turn_duration, 1 + the ord
				** of the first chapter of the run of queued
				** prompts whose link an end_turn withheld */
	const char *harness;	/* the prompt being blocked is harness text:
				** its summary ("" for none), else NULL */
	const char *peer;	/* #359: it is another agent's: its name
				** ("" for none), else NULL */
	const char *peersum;	/* a hand-back's summary, else NULL */
	const char *tell;	/* #978: it is told by dch --tell: "<id>
				** <kind>", else NULL; telltitle its title */
	const char *telltitle;
	uint64_t tellw;		/* #978: 1 + the ord of the oldest told
				** chapter still waiting for its reply (each
				** told one from it on waits too), 0 none */
	uint64_t sumw;		/* #994: the same for its reply_summary; set
				** only while tellw is, ended by the first one
				** given */
	char *think;		/* the candidate, already cut, else NULL: from
				** the line at think_off, for the chapters
				** before think_to (one told later is not
				** answered by it) */
	size_t think_cut;
	uint64_t think_off, think_to;
	const char *who, *tool;	/* the record's speaker for a mention */
	const char *read;	/* #517: its read-type call, else NULL */
	struct pend pend[XR_PENDING + 1];
	int npend;
	char *order[XR_PENDING + 2];	/* pendingOrder, ids may repeat */
	int norder;
	char **threads;
	int nthreads, threads_full;
	char cwd[XR_PATH_MAX + 1];
	/* the line being decoded */
	uint64_t off;
	long long at;
	/* refs (#135): rk.hit NULL for chapters only */
	struct xr_sink rk;
	uint64_t ino, unit, too_long;
	int (*tick)(void *ctx, uint64_t bytes);
	void *tctx;
	int halt;
	struct rcall *calls;	/* the refs ring: XR_CALLS open calls, oldest
				** first, apart from pend (3.6, QA A2) */
	int ncalls;
	uint64_t next;		/* the last read's resume offset: the start of
				** the line it did not finish (#136) */
	struct xr_entries *want;	/* --chapter (#156), else NULL */
	int codex;		/* a Codex rollout (7.4) */
	struct tally *tl;	/* #296: the open turn's tools, else NULL */
	int blind;		/* #299: a light window not at offset 0: its
				** first chapter may be one the full decode
				** has not (begun or merged in an older window) */
	int sure;		/* #300: a B_STEP since the open chapter began */
	int maybe;		/* #300: in the lead, a block of a thread known
				** here (past XR_THREADS the full decode takes
				** each as a step) */
	int late;		/* #300: --chapter's late results: decode only
				** the lines late_line picks */	struct xr_tasks *tk;	/* --tasks (#319), else NULL */
	struct xr_scheds *sc;	/* --schedules (#684), else NULL */
	int schpf;		/* #850: sc its only sink: lines that cannot
				** change it or the open chapter are not parsed */
	xr_call_fn call;	/* --memory (#322): each main-thread call */
	void *cctx;
	uint64_t mlo, mhi, end;	/* #301: --ref past the range, the middle no
				** --json reads: a line ending (end, its '\n')
				** from mlo and starting before mhi has no
				** chapter */
};

/* B_GUESS (#300): a step a decoder that starts mid-file takes where the full
** decode may not (a thread's first block here, a result whose call is
** older than the first line) */
enum { B_PROMPT, B_IMAGE, B_STEP, B_GUESS };

struct xr_claude *
xr_claude_new(void)
{
	return calloc(1, sizeof(struct xr_claude));
}

void
xr_claude_free(struct xr_claude *d)
{
	int k;

	if (!d)
		return;
	for (k = 0; k < d->npend; k++)
		free(d->pend[k].id);
	for (k = 0; k < d->norder; k++)
		free(d->order[k]);
	for (k = 0; k < d->nthreads; k++)
		free(d->threads[k]);
	free(d->threads);
	for (k = 0; k < d->ncalls; k++)
		free(d->calls[k].cmd);
	free(d->calls);
	free(d->tl);
	free(d->think);
	xr_chapters_free(&d->ch);
	free(d);
}

const char *
xr_claude_cwd(const struct xr_claude *d)
{
	return d->cwd;
}

static struct xr_chapter *
cur(struct xr_claude *d)
{
	return d->turn ? ch_ord(&d->ch, d->ch.total - 1) : NULL;
}

static void ch_anchor(struct xr_claude *d, char out[48]);
static void sum_set(struct xr_claude *d);

/* No told chapter waits any more, for a reply or a reply_summary. */
static void
tell_over(struct xr_claude *d)
{
	d->tellw = d->sumw = 0;
	free(d->think);
	d->think = NULL;
}

/* #615: a turn_duration ends the turn. #620: the first one shows this
** transcript marks turn ends: the open run's links an end_turn withheld
** were a Stop hook's continuation, so they link after all. shortcut: a
** transcript older Claude Code wrote with no turn_duration, then resumed in
** a newer one, may link a run of real turn ends too; a typed prompt ends it */
static void
turn_end(struct xr_claude *d)
{
	struct xr_chapter *x;
	uint64_t o;

	for (o = d->hold ? d->hold - 1 : d->ch.total; o + 1 < d->ch.total; o++)
		if ((x = ch_ord(&d->ch, o)))
			x->cont = 1;
	d->hold = 0;
	d->durs = d->ended = 2;
	if (d->think)	/* #994: all the answer there is */
		sum_set(d);
	/* #978: over with no text: no reply. With no step since the prompt it
	** is the turn before's, written late, but past an end_turn */
	if (!d->lead || d->stopped)
		tell_over(d);
}

static int ent_hit(struct xr_entries *e, const char *anchor, uint64_t ord);

/* A block on the main thread: turns()'s rule. kind/title for a prompt. */
static void
main_block(struct xr_claude *d, int b, const char *kind, const char *title)
{
	struct xr_chapter *x;
	struct xr_index *ix;
	char *sum;

	/* #978: a prompt that starts a turn: the told messages before it get no
	** reply (a compaction starts none; queued past an end_turn, it may; two
	** told with no step and no end_turn between were delivered together: one
	** turn) */
	if ((b == B_PROMPT || b == B_IMAGE) &&
	    !(d->tell && d->lead && !d->stopped && (x = cur(d)) && x->tell) &&
	    (d->queued ? d->ended == 1 && !d->durs
	               : !kind || strcmp(kind, "compact")))
		tell_over(d);
	/* #978: a told message is always a chapter of its own */
	if (!d->turn || (b == B_PROMPT && (!d->lead || d->tell)))
	{
		/* #615: a prompt delivered into the open turn continues it;
		** #620: past an end_turn only when turn_duration marks ends */
		if (b == B_PROMPT && d->queued && (x = cur(d)))
		{
			if (!d->ended || (d->ended == 1 && d->durs))
				x->cont = 1;
			else if (d->ended == 1 && !d->hold)
				d->hold = d->ch.total;
		}
		else
			d->hold = 0;
		if (!(x = ch_push(&d->ch)))
			return;
		d->ended = 0;
		d->stopped = 0;
		/* #637: the spread share's denominator is the turns read, not
		** the newest turn with a ref */
		if ((ix = ix_of(&d->rk)) && d->ch.total > ix->maxturn)
			ix->maxturn = d->ch.total;
		x->guess = d->turn && !d->sure && !d->tell;
		d->turn = 1;
		d->lead = 1;
		d->titled = 0;
		x->offset = d->off;
		x->at = d->at;
		x->partial = b != B_PROMPT;
		if (d->want)
		{
			char a[48];

			ch_anchor(d, a);
			/* #300: a seek trusts the wanted chapter's start and end
			** only after a step the full decode takes too */
			if (ent_hit(d->want, a, d->ch.total - 1) ||
			    (d->want->hit && d->want->ord + 2 == d->ch.total))
				d->want->guess |= d->blind && !d->sure;
		}
		d->sure = d->maybe = 0;
	}
	else if (b == B_PROMPT && d->maybe && d->blind && d->want)
	{
		char a[48];

		/* #300: a merge the full decode may not make: the wanted
		** chapter's end, or the anchor's line, is a guess */
		snprintf(a, sizeof a, "f%llx:%llu", (unsigned long long)d->ino,
		         (unsigned long long)d->off);
		if ((d->want->hit && d->want->ord + 1 == d->ch.total) ||
		    !strcmp(a, d->want->anchor))
			d->want->guess = 1;
	}
	x = cur(d);
	if (x && b == B_PROMPT && !d->titled)
	{
		/* a partial first chapter takes the prompt riding in its lead */
		x->kind = kind;
		snprintf(x->title, sizeof x->title, "%s", title);
		/* past XR_SUMMARIES held the oldest give theirs up (3.8); no
		** memory: an auto chapter with no summary */
		if ((x->harness = d->harness != NULL) && d->harness[0] &&
		    (sum = strdup(d->harness)))
		{
			while (d->ch.sumheld + strlen(sum) + 1 > XR_SUMMARIES &&
			       d->ch.sumord + 1 < d->ch.total)
			{
				struct xr_chapter *o = ch_ord(&d->ch, d->ch.sumord++);

				if (o && o->summary != nosum)
				{
					d->ch.sumheld -= strlen(o->summary) + 1;
					free(o->summary);
					o->summary = nosum;
				}
			}
			x->summary = sum;
			d->ch.sumheld += strlen(sum) + 1;
		}
		x->peer = d->peer ? strdup(d->peer) : NULL;	/* no memory: none */
		if (d->tell && (x->tell = strdup(d->tell)))
		{
			if (!d->tellw)
				d->tellw = d->ch.total;
			if (!d->sumw)
				d->sumw = d->ch.total;
		}
		d->titled = 1;
	}
	if (b != B_PROMPT && b != B_IMAGE)
		d->lead = d->maybe = 0;
	d->sure |= b == B_STEP;
	d->bare = 0;
}

/* An id as kept: itself up to XR_ID_MAX bytes, else 0xff (never in UTF-8,
** so never a short id: dch_json_parse refuses a line that is not UTF-8 and
** the decode is checked again, QA 1.45.1 NIT-2) and its 64-bit FNV-1a in
** hex. Pairing and thread identity need only equality; a long id is never
** held whole (QA 1.44 MED-2). */
static const char *
id_key(const char *id, char key[XR_ID_MAX + 1])
{
	uint64_t h = 0xcbf29ce484222325ULL;
	const unsigned char *u = (const unsigned char *)id;

	if (strlen(id) <= XR_ID_MAX)
		return id;
	for (; *u; u++)
		h = (h ^ *u) * 0x100000001b3ULL;
	snprintf(key, XR_ID_MAX + 1, "\xff%016llx", (unsigned long long)h);
	return key;
}

/* A block on a sidechain: its thread's first one adds the thread (a step)
** to the main thread. */
static void
side_block(struct xr_claude *d, const char *agent)
{
	char kb[XR_ID_MAX + 1];
	int k;

	agent = id_key(agent, kb);

	for (k = 0; k < d->nthreads; k++)
		if (!strcmp(d->threads[k], agent))
		{
			d->maybe |= d->lead;
			return;
		}
	if (d->nthreads < XR_THREADS)
	{
		char **nt = realloc(d->threads, (size_t)(d->nthreads + 1) *
		                    sizeof *nt);

		if (nt && (nt[d->nthreads] = strdup(agent)))
		{
			d->threads = nt;
			d->nthreads++;
		}
		else if (nt)
			d->threads = nt;
	}
	else
		d->threads_full = 1;	/* shortcut: past 1024 subagents each
					** sidechain block reads as a new thread */
	main_block(d, B_GUESS, NULL, NULL);
}

static void
block(struct xr_claude *d, const char *agent, int b, const char *kind,
      const char *title)
{
	if (agent)
		side_block(d, agent);
	else
		main_block(d, b, kind, title);
}

static void
mark_error(struct xr_claude *d, long long ord)
{
	struct xr_chapter *x = ord >= 0 ? ch_ord(&d->ch, (uint64_t)ord) : NULL;

	if (x)
		x->error = 1;
}

static int
pend_find(struct xr_claude *d, const char *id)
{
	int k;

	for (k = 0; k < d->npend; k++)
		if (!strcmp(d->pend[k].id, id))
			return k;
	return -1;
}

static void
pend_drop(struct xr_claude *d, int k)
{
	free(d->pend[k].id);
	d->pend[k] = d->pend[--d->npend];
}

static void
tool_use(struct xr_claude *d, const char *agent, const char *id, int quiet)
{
	char kb[XR_ID_MAX + 1], *c;
	int k;

	block(d, agent, B_STEP, NULL, NULL);
	if (!id)
		return;
	if ((k = pend_find(d, id = id_key(id, kb))) < 0)
	{
		if (!(c = strdup(id)))
			return;
		if (d->npend >= XR_PENDING + 1)	/* #873: never past the array */
		{
			free(c);
			return;
		}
		k = d->npend++;
		d->pend[k].id = c;
	}
	d->pend[k].ord = agent ? -1 : (long long)d->ch.total - 1;
	d->pend[k].quiet = quiet;
	d->pend[k].tn = -1;
	if (!(d->order[d->norder] = strdup(d->pend[k].id)))
		return;
	d->norder++;
	if (d->norder > XR_PENDING)
	{
		/* the oldest open call goes (pending[removeFirst()] = nil) */
		if ((k = pend_find(d, d->order[0])) >= 0)
			pend_drop(d, k);
		free(d->order[0]);
		memmove(d->order, d->order + 1, (size_t)--d->norder *
		        sizeof *d->order);
	}
}

static void
tool_result(struct xr_claude *d, const char *agent, const char *id, int err)
{
	char kb[XR_ID_MAX + 1];
	int k, j, w;

	if (id && (k = pend_find(d, id = id_key(id, kb))) >= 0)
	{
		if (err && !d->pend[k].quiet)
			mark_error(d, d->pend[k].ord);
		pend_drop(d, k);
		for (j = w = 0; j < d->norder; j++)
			if (strcmp(d->order[j], id))
				d->order[w++] = d->order[j];
			else
				free(d->order[j]);
		d->norder = w;
		return;
	}
	/* an orphan: a generic "Tool result" card, a step with its isError;
	** #300: a seek leaves its thread unknown, the full decode may pair it */
	if (agent && id && d->blind && d->want)
		main_block(d, B_GUESS, NULL, NULL);
	else
		block(d, agent, id ? B_GUESS : B_STEP, NULL, NULL);
	if (err && !agent)
		mark_error(d, (long long)d->ch.total - 1);
}

/* texts(): each part's text, or "[type]"; joined by "\n"; NULL for none. */
static char *
texts(const struct json_parser *p, int arr, size_t *n)
{
	char *o = NULL, *s, *no;
	size_t k = 0, l;
	int i, any = 0;

	for (i = arr + 1; i < p->tok[arr].next; i = p->tok[i].next)
	{
		if (p->tok[i].kind != JSON_OBJECT)
			continue;
		if (!(s = k_str(p, i, A_TEXT, &l)))
		{
			char *t = k_str(p, i, A_TYPE, &l);

			if (!t)
				continue;
			s = malloc(l + 3);
			if (s)
				snprintf(s, l + 3, "[%s]", t);
			free(t);
			if (!s)
				continue;
			l += 2;
		}
		if (!(no = realloc(o, k + l + 2)))
		{
			free(s);
			break;
		}
		o = no;
		if (any)
			o[k++] = '\n';
		memcpy(o + k, s, l);
		k += l;
		o[k] = '\0';
		any = 1;
		free(s);
	}
	*n = k;
	return o;
}

/* ---- Claude and Codex: Focus view's response and tool line (#296) ----------- */

static const char *const A_TUR[] = { "toolUseResult", 0 };
static const char *const A_SPATCH[] = { "structuredPatch", 0 };
static const char *const A_LINES[] = { "lines", 0 };
static const char *const A_FPATH[] = { "file_path", 0 };
static const char *const A_OLD[] = { "old_string", 0 };
static const char *const A_NEW[] = { "new_string", 0 };
static const char *const A_EDITS[] = { "edits", 0 };

/* The open turn's response goes: a tool ran after it, or the turn is still
** running. */
static void
resp_clear(struct xr_claude *d)
{
	struct xr_chapter *x = cur(d);

	if (!x)
		return;
	if (x->response)
		d->ch.resheld -= strlen(x->response) + 1;
	free(x->response);
	x->response = NULL;
	x->responded = x->response_cut = 0;
}

/* Room for n more bytes held: past XR_RESPONSES the oldest chapters give
** their response, reply and reply_summary up, all at once. */
static void
resp_room(struct xr_claude *d, size_t n)
{
	struct xr_chapter *o;

	while (d->ch.resheld + n > XR_RESPONSES &&
	       d->ch.resord + 1 < d->ch.total)
		if ((o = ch_ord(&d->ch, d->ch.resord++)))
			ch_unheld(&d->ch, o);
}

/* A copy of r into *to, chapter o's. One resp_room went past keeps its offset
** alone (resord: none before it holds a text). */
static void
told_text(struct xr_claude *d, uint64_t o, char **to, const char *r)
{
	size_t n = strlen(r) + 1;

	resp_room(d, n);
	if (o >= d->ch.resord && (*to = strdup(r)))
		d->ch.resheld += n;
}

/* #978: r, the text resp_set just took, is the reply of every told chapter
** still waiting. */
static void
reply_set(struct xr_claude *d, const char *r, size_t cut)
{
	uint64_t o = d->ch.total - d->ch.n;
	struct xr_chapter *x;

	for (o = d->tellw - 1 > o ? d->tellw - 1 : o; o < d->ch.total; o++)
	{
		if (!(x = ch_ord(&d->ch, o)) || !x->tell)
			continue;
		x->reply_offset = d->off;
		x->reply_cut = cut;
		told_text(d, o, &x->reply, r);
	}
	tell_over(d);
}

/* #994: a main-thread tool call or the turn's end: the candidate is the
** reply_summary of every told chapter that waited when it was taken; one told
** since waits on. */
static void
sum_set(struct xr_claude *d)
{
	uint64_t o = d->ch.total - d->ch.n;
	struct xr_chapter *x;

	for (o = d->sumw - 1 > o ? d->sumw - 1 : o;
	     o < d->think_to && o < d->ch.total; o++)
	{
		if (!(x = ch_ord(&d->ch, o)) || !x->tell)
			continue;
		x->reply_summary_offset = d->think_off;
		x->reply_summary_cut = d->think_cut;
		told_text(d, o, &x->reply_summary, d->think);
	}
	d->sumw = d->think_to < d->ch.total ? d->think_to + 1 : 0;
	free(d->think);
	d->think = NULL;
}

/* *s, *n with no space at either end; ASCII space only: trim() walks the
** whole text (its cost) */
static void
resp_trim(const char **sp, size_t *np)
{
	const char *s = *sp;
	size_t n = *np;

	for (; n && (s[n - 1] == ' ' || (s[n - 1] >= '\t' && s[n - 1] <= '\r'));
	     n--)
		;
	for (; n && (*s == ' ' || (*s >= '\t' && *s <= '\r')); s++, n--)
		;
	*sp = s;
	*np = n;
}

/* s[0..n) into old (realloc'd; NULL without memory, old stays): whole up to
** XR_RESPONSE bytes, else its ends; *cut: the scalars left out */
static char *
resp_cut(char *old, const char *s, size_t n, size_t *cut)
{
	size_t h = n, t = n, k;
	char *r;

	*cut = 0;
	if (n > XR_RESPONSE)	/* head + tail (#451), each cut on a character */
	{
		for (h = XR_RESPONSE / 2; h && ((unsigned char)s[h] & 0xc0) == 0x80;
		     h--)
			;
		for (t = n - XR_RESPONSE / 2;
		     t < n && ((unsigned char)s[t] & 0xc0) == 0x80; t++)
			;
		for (k = h; k < t; k++)
			*cut += ((unsigned char)s[k] & 0xc0) != 0x80;
	}
	k = h + (*cut ? sizeof "\n…\n" - 1 : 0);
	if (!(r = realloc(old, k + n - t + 1)))
		return NULL;
	memcpy(r, s, h);
	memcpy(r + h, "\n…\n", k - h);
	memcpy(r + k, s + t, n - t);
	r[k + n - t] = '\0';
	return r;
}

/* The main thread's text s[0..n), trimmed, is the open turn's response
** until a tool runs; past XR_RESPONSES held the oldest give theirs up. */
static void
resp_set(struct xr_claude *d, const char *s, size_t n)
{
	struct xr_chapter *x = cur(d);
	char *r;
	size_t cut;

	resp_trim(&s, &n);
	if (!x || !n)
		return;
	if (x->response)
		d->ch.resheld -= strlen(x->response) + 1;
	if (!(r = resp_cut(x->response, s, n, &cut)))
	{
		free(x->response);	/* its bytes are off resheld */
		x->response = NULL;
		x->responded = 0;
		tell_over(d);	/* #978: a later text is not the reply */
		return;
	}
	x->response = NULL;
	n = strlen(r);
	resp_room(d, n + 1);
	x->response = r;
	x->response_offset = d->off;
	x->responded = 1;
	x->response_cut = cut;
	d->ch.resheld += n + 1;
	if (d->tellw)
		reply_set(d, r, cut);
}

/* The tally as the chapter's line: calls per name, most first (ties: the
** first used), at most 6 then "+N more"; an edit tool's files and lines. */
static void
tl_flush(struct xr_claude *d)
{
	struct tally *t = d->tl;
	struct xr_chapter *x;
	char b[6 * (XR_TNAME + 64) + 32];
	unsigned char used[XR_TNAMES] = {0};
	size_t l = 0;
	int k, j, m;

	if (!t || !t->dirty || !(x = ch_ord(&d->ch, (uint64_t)t->ord)))
		return;
	t->dirty = 0;
	b[0] = '\0';
	for (k = 0; k < t->n && k < 6; k++)
	{
		const struct tname *v;

		for (m = -1, j = 0; j < t->n; j++)
			if (!used[j] && (m < 0 || t->v[j].calls > t->v[m].calls))
				m = j;
		used[m] = 1;
		v = &t->v[m];
		l += (size_t)snprintf(b + l, sizeof b - l, "%s%s %lu", k ? ", " : "",
		                      v->name, v->calls);
		if (v->files)
			l += (size_t)snprintf(b + l, sizeof b - l,
			                      " (%lu file%s, +%llu -%llu)", v->files,
			                      v->files == 1 ? "" : "s", v->add, v->del);
	}
	if (t->n > 6)
		snprintf(b + l, sizeof b - l, ", +%d more", t->n - 6);
	free(x->tools);
	x->tools = b[0] ? strdup(b) : NULL;
}

/* The open turn's tally, a new one for a new turn (the last one's line
** written first); NULL with no turn or no memory. */
static struct tally *
tl_get(struct xr_claude *d)
{
	long long ord = (long long)d->ch.total - 1;

	if (!d->turn)
		return NULL;
	if (d->tl && d->tl->ord == ord)
		return d->tl;
	tl_flush(d);
	if (!d->tl && !(d->tl = malloc(sizeof *d->tl)))
		return NULL;
	d->tl->ord = ord;
	d->tl->n = d->tl->nf = d->tl->dirty = 0;
	return d->tl;
}

/* A call of `name` counted: its index, -1 past XR_TNAMES names (shortcut:
** a turn's 65th name and on go uncounted; real turns use a dozen). */
static int
tl_name(struct tally *t, const char *name)
{
	size_t l = strlen(name);
	int k;

	if (l > XR_TNAME)
		for (l = XR_TNAME; l && ((unsigned char)name[l] & 0xc0) == 0x80; l--)
			;
	for (k = 0; k < t->n; k++)
		if (!strncmp(t->v[k].name, name, l) && !t->v[k].name[l])
			break;
	if (k == XR_TNAMES)
		return -1;
	if (k == t->n)
	{
		memset(&t->v[k], 0, sizeof t->v[k]);
		memcpy(t->v[k].name, name, l);
		t->n++;
	}
	t->v[k].calls++;
	t->dirty = 1;
	return k;
}

/* File hash h edited by name tn: counted once (past XR_TFILES, no more). */
static void
tl_file(struct tally *t, int tn, uint64_t h)
{
	int k;

	for (k = 0; k < t->nf; k++)
		if (t->f[k].tn == tn && t->f[k].h == h)
			return;
	if (t->nf == XR_TFILES)
		return;
	t->f[t->nf].tn = tn;
	t->f[t->nf++].h = h;
	t->v[tn].files++;
}

/* String token t's lines, undecoded: its \n escapes, and one more for an
** open last line (shortcut: a \u000a escape is no newline here). */
static unsigned long long
nlines(const struct json_parser *p, int t)
{
	unsigned long long k = 0;
	int i, nl = 0;

	if (t < 0 || p->tok[t].kind != JSON_STRING ||
	    p->tok[t].end == p->tok[t].start)
		return 0;
	/* an escape's second byte is inside the token: a string never ends
	** in a lone backslash */
	for (i = p->tok[t].start; i < p->tok[t].end; i++)
		k += nl = p->text[i] == '\\' && p->text[++i] == 'n';
	return k + !nl;
}

/* An edit input's lines: old_string removed, new_string or content added. */
static void
ed_lines(const struct json_parser *p, int in, unsigned long long *add,
         unsigned long long *del)
{
	*del += nlines(p, j_get(p, in, A_OLD));
	*add += nlines(p, j_get(p, in, A_NEW)) +
	        nlines(p, j_get(p, in, A_CONTENT));
}

/* A main-thread tool_use: counted; an edit's diffstat and file wait on its
** result, held on its open call. */
static void
tl_call(struct xr_claude *d, const struct json_parser *p, int in,
        const char *id, const char *name)
{
	char kb[XR_ID_MAX + 1], *f;
	struct tally *t;
	struct pend *e;
	size_t n;
	int tn, k, a, i;

	resp_clear(d);
	if (!name || !(t = tl_get(d)) || (tn = tl_name(t, name)) < 0)
		return;
	if ((strcmp(name, "Edit") && strcmp(name, "MultiEdit") &&
	     strcmp(name, "Write")) || !id ||
	    (k = pend_find(d, id_key(id, kb))) < 0 ||
	    !(f = k_str(p, in, A_FPATH, &n)))
		return;
	e = &d->pend[k];
	e->tn = tn;
	e->fh = fnv(f, n);
	free(f);
	e->add = e->del = 0;
	ed_lines(p, in, &e->add, &e->del);
	if ((a = j_get(p, in, A_EDITS)) >= 0 && p->tok[a].kind == JSON_ARRAY)
		for (i = a + 1; i < p->tok[a].next; i = p->tok[i].next)
			if (p->tok[i].kind == JSON_OBJECT)
				ed_lines(p, i, &e->add, &e->del);
}

/* A main-thread tool_result: an edit that did not fail counts its file and
** its lines, from the record's toolUseResult.structuredPatch when it has a
** hunk (its + and - lines), else from the call's input. */
static void
tl_result(struct xr_claude *d, const struct json_parser *p, const char *id,
          int err)
{
	char kb[XR_ID_MAX + 1];
	struct tally *t = d->tl;
	struct pend *e;
	unsigned long long add, del;
	int k, a, h, ls, l;

	resp_clear(d);
	if (!id || (k = pend_find(d, id_key(id, kb))) < 0 ||
	    (e = &d->pend[k])->tn < 0 || err || !t || t->ord != e->ord)
		return;
	add = e->add;
	del = e->del;
	if ((a = j_get(p, k_obj(p, 0, A_TUR), A_SPATCH)) >= 0 &&
	    p->tok[a].kind == JSON_ARRAY && p->tok[a].next > a + 1)
		for (add = del = 0, h = a + 1; h < p->tok[a].next;
		     h = p->tok[h].next)
			if ((ls = j_get(p, h, A_LINES)) >= 0 &&
			    p->tok[ls].kind == JSON_ARRAY)
				for (l = ls + 1; l < p->tok[ls].next; l = p->tok[l].next)
					if (p->tok[l].kind == JSON_STRING &&
					    p->tok[l].end > p->tok[l].start)
					{
						add += p->text[p->tok[l].start] == '+';
						del += p->text[p->tok[l].start] == '-';
					}
	t->v[e->tn].add += add;
	t->v[e->tn].del += del;
	tl_file(t, e->tn, e->fh);
	t->dirty = 1;
	e->tn = -1;
}

/* ---- Claude: refs (v2.1 3.1, 3.6; spec 7.2) -------------------------------- */

/* The open chapter's anchor, as xr_claude_end will write it ("" for none). */
static void
ch_anchor(struct xr_claude *d, char out[48])
{
	struct xr_chapter *x = cur(d);

	out[0] = '\0';
	/* #299: a blind window's later chapters were opened by a prompt after a
	** step of its own, as the full decode opens them; its first is null
	** (also at the tail range's first line: the full decode reads on from
	** the head there). A sidechain block of a thread an older window saw
	** is a step here and none there (side_block): a chapter only such steps
	** opened is null too (#326), but to --chapter's seek (#300's guess). */
	if (x && (!d->blind || (d->ch.total > 1 && (d->want || !x->guess))) &&
	    (d->end < d->mlo || d->off >= d->mhi))
		snprintf(out, 48, "f%llx:%llu", (unsigned long long)d->ino,
		         (unsigned long long)x->offset);
}

/* --memory (#322): token t (a Claude call's input, a Codex call's payload)
** as its raw JSON text, with the open chapter's anchor. */
static void
call_out(struct xr_claude *d, const char *name, const struct json_parser *p,
         int t)
{
	char a[48];

	if (!d->call || t < 0)
		return;
	ch_anchor(d, a);
	d->call(d->cctx, name, p->text + p->tok[t].start,
	        (size_t)(p->tok[t].end - p->tok[t].start), a, d->cwd);
}

void
xr_claude_calls(struct xr_claude *d, xr_call_fn fn, void *ctx, uint64_t ino)
{
	d->call = fn;
	d->cctx = ctx;
	d->ino = ino;
}

/* The prompt number of the chapter anchored a (#478): its ordinal + 1, as
** --json's "i" and the view's pN; 0 in a blind window (its ordinals start
** at the window) or once the chapter is no longer held. */
static uint64_t
ch_turn(struct xr_claude *d, const char *a, const char **title)
{
	const struct xr_chapter *c;
	unsigned long long ino, off;
	size_t k;

	if (d->blind || sscanf(a, "f%llx:%llu", &ino, &off) != 2)
		return 0;
	for (k = d->ch.n; k-- > 0;)
		if ((c = xr_chapter_at(&d->ch, k)) && c->offset == off)
		{
			*title = c->title;
			return d->ch.total - d->ch.n + k + 1;
		}
	return 0;
}

static void
rm_claude(struct xr_claude *d, struct remit *r, const char *chapter)
{
	memset(r, 0, sizeof *r);
	r->k = &d->rk;
	r->cwd = d->cwd[0] ? d->cwd : NULL;
	r->off = d->off;
	r->at = d->at;
	r->chapter = chapter && chapter[0] ? chapter : NULL;
	r->turn = r->chapter ? ch_turn(d, r->chapter, &r->ttitle) : 0;
	r->who = d->who;
	r->tool = d->tool;
	r->read = d->read;
	r->ctr = &d->unit;
	r->left = XR_SPANS;	/* shortcut: 3.6's cap, counted per field group */
}

/* s[0..n) clipped to cap scalars, scanned in mode under r (a NUL-ended copy:
** rm_hit reads to the line's end). */
static void
rm_clip(struct remit *r, const char *s, size_t n, size_t cap, int mode)
{
	size_t l = cap ? clip(s, n, cap) : n;
	char *b;

	/* a whole block every XR_REFS_CAP caller has NUL-ended (its j_str or
	** unwrap copy) scans in place: no second copy of up to 1 MiB (#467) */
	if (cap == XR_REFS_CAP && l == n && !s[n])
	{
		rm_scan(r, s, n, mode);
		return;
	}
	if (!(b = malloc(l + 1)))
		return;
	memcpy(b, s, l);
	b[l] = '\0';
	rm_scan(r, b, l, mode);
	free(b);
}

/* One block's text to the sink, in the open chapter. */
static void
refs_text(struct xr_claude *d, const char *s, size_t n, size_t cap, int mode)
{
	struct remit r;
	char a[48];

	if (!d->rk.hit || !s)
		return;
	ch_anchor(d, a);
	rm_claude(d, &r, a);
	rm_clip(&r, s, n, cap, mode);
	free(r.cov);
}

/* #534: an assistant reply's lead-ins (D5), the one define rule a reply
** has, over the text its mentions are found in. */
static void
lead_text(struct xr_claude *d, const char *s, size_t n)
{
	struct remit r;
	struct olines o;
	struct dres t;
	size_t k;
	char a[48];

	if (!d->rk.hit)
		return;
	ch_anchor(d, a);
	rm_claude(d, &r, a);
	r.text = s;
	memset(&o, 0, sizeof o);
	if (olines(s, clip(s, n, XR_REFS_CAP), &o) == 0)
		for (k = 0; k < o.n; k++)
		{
			memset(&t, 0, sizeof t);
			if (!o.fence[k] && d5(s, &o, k, r.cwd, &t))
				rm_hit(&r, &t.sp, t.title, t.passage, t.rule);
			free(t.passage);
		}
	olines_free(&o);
	free(r.cov);
}

/* A notice's text: stripWrapperTags (</?[a-z][a-z_-]*>), in place. */
static size_t
strip_tags(char *s, size_t n)
{
	size_t i = 0, k = 0, j;

	while (i < n)
	{
		j = i + 1 + (i + 1 < n && s[i + 1] == '/');
		if (s[i] == '<' && j < n && A_LO((unsigned char)s[j]))
		{
			for (j++; j < n && (A_LO((unsigned char)s[j]) || s[j] == '_' ||
			                    s[j] == '-'); j++)
				;
			if (j < n && s[j] == '>')
			{
				i = j + 1;
				continue;
			}
		}
		s[k++] = s[i++];
	}
	return k;
}

static struct rcall *
rc_find(struct xr_claude *d, const char *id)
{
	int k;

	for (k = 0; k < d->ncalls; k++)
		if (!strcmp(d->calls[k].id, id))
			return &d->calls[k];
	return NULL;
}

static void
rc_drop(struct xr_claude *d, struct rcall *c)
{
	int k = (int)(c - d->calls);

	free(c->cmd);
	memmove(c, c + 1, (size_t)(d->ncalls - k - 1) * sizeof *c);
	d->ncalls--;
}

/* A call joins the refs ring (a repeated id replaces its older call; past
** XR_CALLS the oldest goes). */
static struct rcall *
rc_push(struct xr_claude *d, const char *id, int kind)
{
	char kb[XR_ID_MAX + 1];
	struct rcall *c;

	id = id_key(id, kb);
	if ((c = rc_find(d, id)))
		rc_drop(d, c);
	if (!d->calls && !(d->calls = calloc(XR_CALLS, sizeof *d->calls)))
		return NULL;
	if (d->ncalls == XR_CALLS)
		rc_drop(d, &d->calls[0]);
	c = &d->calls[d->ncalls++];
	memset(c, 0, sizeof *c);
	snprintf(c->id, sizeof c->id, "%s", id);
	if (d->tool)
	{
		size_t l = strlen(d->tool);

		/* cut on a character boundary; memset above NUL-terminates */
		l = u8_cut(d->tool, l < sizeof c->name - 1 ? l : sizeof c->name - 1);
		memcpy(c->name, d->tool, l);
	}
	c->kind = kind;
	c->off = d->off;
	c->at = d->at;
	ch_anchor(d, c->chapter);
	return c;
}

static int
str_cmp(const void *a, const void *b)
{
	return strcmp(*(char *const *)a, *(char *const *)b);
}

/* A generic card's keys: the input's, once each, at most 64, sorted
** (malloc'd). The count. */
static int
card_keys(const struct json_parser *p, int in, char **keys)
{
	int nk = 0, i, k;

	for (i = in + 1; i < p->tok[in].next && i + 1 < p->ntok && nk < 64;
	     i = p->tok[i + 1].next)
	{
		size_t l;
		char *s = j_str(p, i, &l);

		for (k = 0; s && k < nk && strcmp(keys[k], s); k++)
			;
		if (s && k == nk)
			keys[nk++] = s;
		else
			free(s);
	}
	qsort(keys, (size_t)nk, sizeof *keys, str_cmp);
	return nk;
}

/* A generic card's fields: the input's keys sorted, the first 8, each value
** (its last, as a dictionary keeps it) prefixed to 240 scalars in code.
** shortcut: a nested value is its raw JSON text, not Prosper's rendering. */
static void
refs_card(struct xr_claude *d, const struct json_parser *p, int in)
{
	char *keys[64], a[48];
	int nk, k;
	struct remit r;

	if (in < 0)
		return;
	nk = card_keys(p, in, keys);
	ch_anchor(d, a);
	rm_claude(d, &r, a);
	for (k = 0; k < nk; k++)
	{
		int v = k < 8 ? j_field(p, in, keys[k]) : -1;

		if (v >= 0 && p->tok[v].kind == JSON_STRING)
		{
			size_t l;
			char *s = j_str(p, v, &l);

			if (s)
				rm_clip(&r, s, l, XR_FIELD_CAP, XR_CODE);
			free(s);
		}
		else if (v >= 0 && !j_null(p, v))
			rm_clip(&r, p->text + p->tok[v].start,
			        (size_t)(p->tok[v].end - p->tok[v].start),
			        XR_FIELD_CAP, XR_CODE);
		free(keys[k]);
	}
	free(r.cov);
}

/* #641: a command's words as code to fn: unquoted words only (#643: a
** quoted word, a commit message even of one word, is prose), no here-doc
** body */
static void
sh_code(const char *c, size_t cl,
        void (*fn)(void *ctx, const char *w, size_t l, int code), void *ctx)
{
	struct sw w;
	size_t k;

	shell_words(c, cl, &w, 0);
	for (k = 0; w.b && k < w.n && k <= SW_MAX; k++)
		if (!w.op[k] && !memchr(c + w.rs[k], '"', w.re[k] - w.rs[k]) &&
		    !memchr(c + w.rs[k], '\'', w.re[k] - w.rs[k]))
			code_words(SWD(&w, k), strlen(SWD(&w, k)), fn, ctx);
	free(w.b);
}

/* A tool_use or server_tool_use (3.6's tiers): Bash shows its command, an
** edit/read its path, a search its rows, anything else a generic card. */
static void
refs_call(struct xr_claude *d, const struct json_parser *p, int i)
{
	char *id = k_str(p, i, A_ID, NULL), *name = k_str(p, i, A_NAME, NULL);
	int in = k_obj(p, i, A_INPUT), v;
	char *s = NULL, a[48];
	size_t l = 0;
	struct rcall *c;
	struct remit r;

	const char *who = d->who;

	if (!name)
		name = strdup("");
	d->who = "tool";
	d->tool = name;
	if (name && !strcmp(name, "Bash") &&
	    (v = j_field(p, in, "command")) >= 0 &&
	    p->tok[v].kind == JSON_STRING && (s = j_str(p, v, &l)) &&
	    !blank(s, l))
	{
		ch_anchor(d, a);
		rm_claude(d, &r, a);
		rm_clip(&r, s, l, XR_TEXT_CAP, XR_CODE);
		free(r.cov);
		if (ix_of(&d->rk))
			sh_code(s, l, ix_word, ix_of(&d->rk));
		if (id && (c = rc_push(d, id, RC_BASH)))
		{
			c->cl = u8_cut(s, l > XR_BASH_MAX ? XR_BASH_MAX : l);
			if ((c->cmd = malloc(c->cl + 1)))
			{
				memcpy(c->cmd, s, c->cl);
				c->cmd[c->cl] = '\0';
			}
		}
	}
	else if (name && (!strcmp(name, "Edit") || !strcmp(name, "MultiEdit") ||
	                  !strcmp(name, "Write") || !strcmp(name, "Read")) &&
	         (v = j_field(p, in, "file_path")) >= 0 &&
	         p->tok[v].kind == JSON_STRING && (s = j_str(p, v, &l)) &&
	         !blank(s, l) &&
	         (strcmp(name, "Write") || j_field(p, in, "content") >= 0) &&
	         (strcmp(name, "Edit") || (j_field(p, in, "old_string") >= 0 &&
	                                   j_field(p, in, "new_string") >= 0)))
	{
		/* the header's path: one file ref (2.5) */
		struct xr_span sp;
		char norm[XR_KEY_MAX + 1];
		size_t nl;

		memset(&sp, 0, sizeof sp);
		ch_anchor(d, a);
		/* #517: a Read's output is not scanned (RC_OTHER): its path is
		** the file it read */
		d->read = strcmp(name, "Read") ? NULL : "Read";
		rm_claude(d, &r, a);
		d->read = NULL;
		r.text = s;
		sp.rule = 'F';
		sp.e = l;
		if ((nl = path_norm(s, l, r.cwd, norm, sizeof norm)) &&
		    span_key(&sp, XR_FILE, norm, nl, 0) && !rel_file(&sp))
			rm_hit(&r, &sp, NULL, NULL, NULL);
		if (ix_of(&d->rk))
			code_words(s, l, ix_word, ix_of(&d->rk));
		if (id)
			(void)rc_push(d, id, RC_OTHER);
	}
	else if (name && (!strcmp(name, "Grep") || !strcmp(name, "Glob")) &&
	         (v = j_field(p, in, "pattern")) >= 0 &&
	         p->tok[v].kind == JSON_STRING &&
	         p->tok[v].end > p->tok[v].start)
	{
		if (id)
			(void)rc_push(d, id, RC_SEARCH);
	}
	else
	{
		refs_card(d, p, in);
		/* #515: a WebFetch keeps its URL (as cmd) for its result's title */
		if (id && (c = rc_push(d, id, RC_CARD)) && name &&
		    !strcmp(name, "WebFetch") &&
		    (v = j_field(p, in, "url")) >= 0 &&
		    p->tok[v].kind == JSON_STRING && (s = j_str(p, v, &l)) &&
		    l <= XR_KEY_MAX && (c->cmd = strdup(s)))
			c->cl = l;
	}
	d->who = who;
	d->tool = NULL;
	free(s);
	free(id);
	free(name);
}

/* outputText: toolUseResult's stdout (+ stderr, + [interrupted]) before the
** tool_result's own text (QA A1). malloc'd, NULL for none. */
static char *
output_text(const struct json_parser *p, int i, int extra, size_t *n)
{
	int c, v;
	char *o, *e = NULL;
	size_t ol, el = 0;

	*n = 0;
	if ((v = j_field(p, extra, "stdout")) >= 0 &&
	    p->tok[v].kind == JSON_STRING && (o = j_str(p, v, &ol)))
	{
		int intr = (v = j_field(p, extra, "interrupted")) >= 0 &&
		           p->tok[v].kind == JSON_PRIMITIVE &&
		           p->text[p->tok[v].start] == 't';
		char *no;

		if ((v = j_field(p, extra, "stderr")) >= 0 &&
		    p->tok[v].kind == JSON_STRING)
			e = j_str(p, v, &el);
		if ((no = realloc(o, ol + el + 16)))
		{
			o = no;
			if (e && el)
			{
				o[ol++] = '\n';
				memcpy(o + ol, e, el);
				ol += el;
			}
			if (intr)
			{
				memcpy(o + ol, "\n[interrupted]", 14);
				ol += 14;
			}
			o[ol] = '\0';
		}
		free(e);
		*n = ol;
		return o;
	}
	c = j_get(p, i, A_CONTENT);
	if (c >= 0 && p->tok[c].kind == JSON_STRING)
		return j_str(p, c, n);
	if (c >= 0 && p->tok[c].kind == JSON_ARRAY)
		return texts(p, c, n);
	return NULL;
}

/* A search card's rows: extra.filenames, else extra.content or the text
** split at "\n", empties dropped; the first 20, each prefixed to 240. */
static void
refs_rows(struct xr_claude *d, struct remit *r, const struct json_parser *p,
          int extra, const char *text, size_t tl)
{
	int f = j_field(p, extra, "filenames"), v, rows = 0;
	char *s = NULL;
	size_t l = 0, i, e;

	(void)d;
	if (f >= 0 && p->tok[f].kind == JSON_ARRAY)
	{
		for (v = f + 1; v < p->tok[f].next && rows < 20; v = p->tok[v].next)
			if (p->tok[v].kind == JSON_STRING && (s = j_str(p, v, &l)))
			{
				if (l)
				{
					rm_clip(r, s, l, XR_FIELD_CAP, XR_CODE);
					rows++;
				}
				free(s);
			}
		return;
	}
	if ((v = j_field(p, extra, "content")) >= 0 &&
	    p->tok[v].kind == JSON_STRING && (s = j_str(p, v, &l)))
	{
		text = s;
		tl = l;
	}
	for (i = 0; text && i < tl && rows < 20; i = e + 1)
	{
		e = line_end(text, tl, i);
		if (e > i)
		{
			rm_clip(r, text + i, e - i, XR_FIELD_CAP, XR_CODE);
			rows++;
		}
	}
	free(s);
}

/* A tool_result (3.6): paired, its call's tier decides what is read and
** what may define, in the call's chapter; an orphan is a "Tool result"
** card, mentions only. Before tool_result(): the pairing is still open. */
struct rres
{
	struct rcall c;		/* a copy; c.cmd owned */
	int paired;
};

struct one_url
{
	struct xr_span sp;
	int n;
};

static int
one_url(void *ctx, const struct xr_span *sp)
{
	struct one_url *m = ctx;

	if (!m->n++)
		m->sp = *sp;
	return m->n > 1;
}

/* #515: shell words w[k..e) a fetcher's command whose output is stdout: no
** -o, -O or --output (a file, unless the value is - or /dev/stdout); wget
** saves to a file unless it has -O-. shortcut: a short cluster with an o or O anywhere
** (-uBob) counts as -o, so no title; upgrade with an option parser. */
static int
fetch_stdout(const struct sw *w, size_t k, size_t e)
{
	int out = strcmp(base(SWD(w, k)), "wget");
	const char *a, *v;
	size_t j;

	for (j = k + 1; j < e; j++)
	{
		a = SWD(w, j);
		if (w->op[j] || a[0] != '-' || !a[1])
			continue;
		if (a[1] == '-')
		{
			if (strncmp(a, "--output", 8) || (a[8] && a[8] != '='))
				continue;
			v = strchr(a, '=');
			v = v ? v + 1 : j + 1 < e ? SWD(w, j + 1) : "";
		}
		else
		{
			for (v = a + 1; *v && *v != 'o' && *v != 'O'; v++)
				;
			if (!*v)
				continue;
			v = v[1] ? v + 1 : j + 1 < e ? SWD(w, j + 1) : "";
		}
		out = !strcmp(v, "-") || !strcmp(v, "/dev/stdout");
	}
	return out;
}

/* #515: a fetch's page as its URL's definition (rule "fetch"), its title
** the output's (xr_fetch_title): c a WebFetch's (cmd its input.url) or a
** Bash command whose command word is curl, wget or xh, with exactly one URL
** in it, its argument, its output stdout (fetch_stdout), the rest of the
** line only a pipeline */
static void
fetch_def(struct xr_claude *d, const struct rcall *c, const char *out,
          size_t ol)
{
	static const char *const fetchers[] = { "curl", "wget", "xh", 0 };
	char title[XR_TITLE_MAX * 4 + 1];
	struct one_url m;
	struct remit r;
	struct sw w;
	const char *cd, *o;
	size_t k, e, j, s, u, uend = c->cl;
	int line, paren, ok = c->kind == RC_CARD;

	if (!c->cmd || (c->kind != RC_CARD && c->kind != RC_BASH))
		return;
	if (!ok)
	{
		shell_words(c->cmd, c->cl, &w, 0);
		/* ( opens a subshell, and a leading cd prints nothing (as in
		** read_line): the fetch is the first command after them */
		paren = w.b && w.n && !strcmp(SWD(&w, 0), "(");
		for (s = paren; ; s = e + 1)
		{
			for (e = s; w.b && e < w.n && e < SW_MAX &&
			     !(w.op[e] && !strpbrk(SWD(&w, e), "<>")); e++)
				;
			k = w.b && e <= SW_MAX ? cmd_head(&w, s, e, &line, &cd) : e;
			if (k >= e || e >= w.n || !w.op[e] ||
			    strcmp(base(SWD(&w, k)), "cd"))
				break;
		}
		u = e;
		/* echo URL | xargs curl -s: the second command fetches */
		if (k < e && e < w.n && !strcmp(base(SWD(&w, k)), "echo") &&
		    !strcmp(SWD(&w, e), "|") && e + 1 < w.n &&
		    !strcmp(base(SWD(&w, e + 1)), "xargs"))
		{
			for (s = e + 1, e = s; e < w.n && e < SW_MAX &&
			     !(w.op[e] && !strpbrk(SWD(&w, e), "<>")); e++)
				;
			k = cmd_head(&w, s, e, &line, &cd);
		}
		ok = k < e && in_list(base(SWD(&w, k)), fetchers) &&
		     fetch_stdout(&w, k, e);
		for (j = e; ok && j < w.n; j++)	/* a list's other commands mix in */
		{
			o = SWD(&w, j);
			if (!w.op[j] || !strcmp(o, "|") || strpbrk(o, "<>") ||
			    (j + 1 == w.n && (!strcmp(o, "&") ||
			                      (paren && !strcmp(o, ")")))))
				continue;
			/* && echo ok: a short line, if it runs nothing and has no tag (#565) */
			if (strcmp(o, "&&") || j + 1 >= w.n ||
			    strcmp(base(SWD(&w, j + 1)), "echo"))
				ok = 0;
			for (j += 2; ok && j < w.n && !w.op[j]; j++)
				ok = !strpbrk(SWD(&w, j), "$`<");
			j--;
		}
		if (ok && u < w.n)
			uend = w.rs[u];	/* the URL: before the first operator */
		free(w.b);
	}
	memset(&m, 0, sizeof m);
	if (ok)
		(void)grammar(c->cmd, c->cl, XR_CODE, RU, NULL, one_url, &m);
	if (m.n != 1 || m.sp.shape != XR_URL || m.sp.e > uend)
		return;
	xr_fetch_title(out, ol, c->kind == RC_CARD, title, sizeof title);
	if (!title[0])
		return;
	rm_claude(d, &r, c->chapter);
	r.off = c->off;
	r.at = c->at;
	r.text = c->cmd;
	rm_hit(&r, &m.sp, title, NULL, "fetch");
	free(r.cov);
}

/* #531: does the simple command w[k..e) (k its command word) read a file
** onto stdout: a reader with a file operand, a word that is no option,
** option value, redirect target, nor sed's, rg's or grep's pattern; sed
** only with -n, --quiet or --silent and never -i or --in-place (it may be
** editing). shortcut: a long option's value as its own word (--type c)
** counts as an operand; no reader takes one that matters. */
static const char *
read_cmd(const struct sw *w, size_t k, size_t e)
{
	static const char *const readers[] = { "cat", "head", "tail", "sed",
	                                       "bat", "rg", "grep", "less", 0 };
	/* each reader's short options that take a value */
	static const char *const vals[] = { "", "nc", "nc", "efl", "lHrm",
	                                    "efABCmgtTrMjE", "efABCmdD",
	                                    "bhjkoOpPtTxyz" };
	const char *a, *p;
	size_t j;
	int i, sed, pat, opt = 1, quiet = 0, inpl = 0, files = 0;

	for (i = 0; readers[i] && strcmp(base(SWD(w, k)), readers[i]); i++)
		;
	if (!readers[i])
		return NULL;
	sed = !strcmp(readers[i], "sed");
	pat = sed || !strcmp(readers[i], "rg") || !strcmp(readers[i], "grep");
	for (j = k + 1; j < e; j++)
	{
		a = SWD(w, j);
		if (w->op[j])
		{
			j += j + 1 < e && !w->op[j + 1];	/* and its target */
			continue;
		}
		if (j + 1 < e && w->op[j + 1] && w->re[j] == w->rs[j + 1] &&
		    !a[strspn(a, "0123456789")])
			continue;	/* 2>&1's 2 */
		if (opt && a[0] == '-')
		{
			if (!strcmp(a, "--"))
				opt = 0;
			else if (a[1] == '-')
			{
				quiet |= !strcmp(a, "--quiet") || !strcmp(a, "--silent");
				inpl |= !strncmp(a, "--in-place", 10);
				pat &= strncmp(a, "--regexp", 8) && strncmp(a, "--file", 6) &&
				       strncmp(a, "--expression", 12);
			}
			else
				for (p = a + 1; *p; p++)
				{
					if (sed && *p == 'i')
					{
						inpl = 1;	/* the rest is its suffix */
						break;
					}
					quiet |= sed && *p == 'n';
					pat &= !strchr("ef", *p);
					if (strchr(vals[i], *p))
					{
						j += !p[1] && j + 1 < e && !w->op[j + 1];
						break;
					}
				}
			continue;
		}
		if (pat)
			pat = 0;
		else
			files++;
	}
	/* rg with no path searches the cwd: still a read; grep reads stdin */
	files += !files && !strcmp(readers[i], "rg");
	return files && (!sed || (quiet && !inpl)) ? readers[i] : NULL;
}

/* #517, #531: the reader whose output is the shell line cmd's, else NULL.
** A pipeline's first command reads and its later ones must only filter
** (make | tail and cat f | python3 run.py are not reads), its stdout to no
** file (> f, >> f; 2>&1 is fine); in a list (; && || & newline) every
** pipeline with output must be one, the first's reader named (cd, set,
** true, source, . and export print nothing). sh -c, bash -lc '<script>':
** the script's line (depth: how deep in such scripts) */
static const char *
read_line(const char *cmd, size_t cl, int depth)
{
	static const char *const shells[] = { "sh", "bash", "zsh", 0 };
	static const char *const outs[] = { ">", ">>", ">|", "&>", "&>>", 0 };
	static const char *const quiet[] = { "cd", "set", "true", "source", ".",
	                                     "export", 0 };
	static const char *const filters[] = { "head", "tail", "grep", "rg",
	                                       "sed", "sort", "uniq", "wc", "cut",
	                                       "tee", "less", "bat", "cat", "tr",
	                                       "nl", "column", "fold", "rev", "jq",
	                                       0 };
	const char *cd, *r = NULL, *o, *pr;
	struct sw w;
	size_t s, e, pe, k, j, fs, fe, fk;
	int line, sc, bad = 0;

	shell_words(cmd, cl, &w, 0);
	for (s = 0; w.b && s < w.n && s < SW_MAX; s = pe + 1)
	{
		for (pe = s; pe < w.n && pe < SW_MAX &&
		     !(w.op[pe] && !strpbrk(SWD(&w, pe), "<>") &&
		       strcmp(SWD(&w, pe), "|")); pe++)
			;
		for (e = s; e < pe && !(w.op[e] && !strcmp(SWD(&w, e), "|")); e++)
			;
		/* bash -lc <script>: Codex's joined words the line's own, a
		** script one word (Claude's quoted one) its own line */
		for (k = cmd_head(&w, s, e, &line, &cd), sc = 0;
		     k + 2 < e && in_list(base(SWD(&w, k)), shells) &&
		     SWD(&w, k + 1)[0] == '-' && strchr(SWD(&w, k + 1), 'c');
		     k = cmd_head(&w, k + 2, e, &line, &cd))
			if ((sc = k + 3 >= e || w.op[k + 3]))
				break;
		if (k >= e || (!sc && in_list(base(SWD(&w, k)), quiet)))
			continue;
		pr = !sc ? read_cmd(&w, k, e) : depth < 4 ?
		    read_line(SWD(&w, k + 2), strlen(SWD(&w, k + 2)), depth + 1) :
		    NULL;
		/* each later command of the pipeline must filter */
		for (fs = e + 1; pr && fs <= pe; fs = fe + 1)
		{
			for (fe = fs; fe < pe && !(w.op[fe] && !strcmp(SWD(&w, fe), "|"));
			     fe++)
				;
			fk = cmd_head(&w, fs, fe, &line, &cd);
			if (fk >= fe || !in_list(base(SWD(&w, fk)), filters))
				pr = NULL;
		}
		for (j = s; pr && j < pe; j++)
		{
			o = j > s && !w.op[j - 1] && w.re[j - 1] == w.rs[j] &&
			    !SWD(&w, j - 1)[strspn(SWD(&w, j - 1), "0123456789")] ?
			    SWD(&w, j - 1) : "1";	/* the fd it redirects */
			if (w.op[j] && in_list(SWD(&w, j), outs) && !strcmp(o, "1"))
				pr = NULL;
		}
		if (!pr)
			bad = 1;	/* its output is no read, or mixes in */
		else if (!r)
			r = pr;
	}
	if (bad || w.n > SW_MAX)
		r = NULL;	/* past the cap a command may follow */
	free(w.b);
	return r;
}

/* #517: c's read tool, its output what the agent read: Read, Grep, Glob or
** NotebookRead (c->name), else a shell command's reader (read_line); NULL
** for none */
static const char *
read_call(const struct rcall *c)
{
	static const char *const tools[] = { "Read", "Grep", "Glob",
	                                     "NotebookRead", 0 };

	if (in_list(c->name, tools))
		return c->name;
	return c->kind == RC_BASH && c->cmd ? read_line(c->cmd, c->cl, 0) : NULL;
}

static void
refs_pair(struct xr_claude *d, const char *id, struct rres *rr)
{
	char kb[XR_ID_MAX + 1];
	struct rcall *c;

	memset(rr, 0, sizeof *rr);
	if (!d->rk.hit || !id || !(c = rc_find(d, id_key(id, kb))))
		return;
	rr->c = *c;
	c->cmd = NULL;
	rc_drop(d, c);
	rr->paired = 1;
}

static void
refs_result(struct xr_claude *d, const struct json_parser *p, int i, int err,
            struct rres *rr)
{
	int extra = k_obj(p, 0, (const char *const[]){ "toolUseResult", 0 });
	size_t n, bl;
	char *t = output_text(p, i, extra, &n), a[48], *body = NULL;
	struct remit r, cr;
	struct dsrc ds;

	const char *who = d->who;

	memset(&r, 0, sizeof r);
	if (!d->rk.hit)
		goto out;
	d->who = "tool";
	d->tool = rr->paired && *rr->c.name ? rr->c.name : NULL;
	d->read = rr->paired ? read_call(&rr->c) : NULL;
	if (!rr->paired)
		ch_anchor(d, a);
	rm_claude(d, &r, rr->paired ? rr->c.chapter : a);
	if (rr->paired && rr->c.kind == RC_OTHER)
		goto out;
	if (rr->paired && rr->c.kind == RC_SEARCH)
	{
		refs_rows(d, &r, p, extra, t, t ? n : 0);
		goto out;
	}
	if (!t)
		goto out;
	bl = clip(t, n, XR_OUTPUT_CAP);
	/* Q5: D2 parses the whole result (<= XR_D2_MAX), all else the clip */
	if (bl < n && rr->paired && n <= XR_D2_MAX)
	{
		if (!(body = malloc(bl + 1)))
			goto out;
		memcpy(body, t, bl);
		body[bl] = '\0';
	}
	else
	{
		t[bl] = '\0';
		body = t;
	}
	rm_scan(&r, body, bl, XR_CODE);
	if (!rr->paired)
		goto out;
	memset(&ds, 0, sizeof ds);
	ds.out = body;
	ds.ol = bl;
	ds.failed = err;
	ds.d2ok = n <= XR_D2_MAX;
	ds.d2out = body != t ? t : NULL;
	ds.d2l = n;
	ds.cwd = r.cwd;
	memset(&cr, 0, sizeof cr);
	if (rr->c.kind == RC_BASH && rr->c.cmd)
	{
		ds.bash = 1;
		ds.cmd = rr->c.cmd;
		ds.cl = rr->c.cl;
		/* the command's code spans, for a D3 anchor's one mention */
		rm_claude(d, &cr, rr->c.chapter);
		cr.off = rr->c.off;
		cr.at = rr->c.at;
		cr.left = 0;
		cr.read = NULL;	/* the command's words, not its output */
		cr.text = ds.cmd;
		(void)grammar(ds.cmd, ds.cl, XR_CODE, R_CODE, cr.cwd, cov_span, &cr);
	}
	defs_emit(&ds, &r, ds.bash ? &cr : NULL);
	free(cr.cov);
	if (!err)
		fetch_def(d, &rr->c, body, bl);
out:
	d->who = who;
	d->tool = d->read = NULL;
	free(r.cov);
	if (body != t)
		free(body);
	free(t);
	free(rr->c.cmd);
}

/* ---- --chapter: one chapter's entries (3.5; #156, XR3b) --------------------- */

struct xr_ent_call
{
	char id[XR_ID_MAX + 1];
	char *name;
};

/* The chapter anchored `anchor` (ordinal ord) is the wanted one only when the
** two strings are equal, byte for byte (K14.2). 1 when it is hit now. */
static int
ent_hit(struct xr_entries *e, const char *anchor, uint64_t ord)
{
	if (!e || e->hit || strcmp(anchor, e->anchor))
		return 0;
	e->hit = 1;
	e->ord = ord;
	return 1;
}

/* One entry (3.5): s[0..n) clipped to cap scalars, escaped as --ls-json
** escapes, "cut":cut when cut; dropped, and truncated set, once the object
** would pass its cap. */
static void
ent_emit(struct xr_entries *e, const char *role, const char *tool,
         const char *s, size_t n, size_t cap, int err, size_t cut)
{
	size_t l = s ? clip(s, n, cap) : 0, tl = tool ? strlen(tool) : 0;
	size_t qc = (l + tl) * 6 + 128, k;
	char *t, *q, *nb;

	if (e->truncated || e->failed)
		return;
	if (!(t = malloc(l + 1)) || !(q = malloc(qc)))
	{
		e->failed = 1;
		free(t);
		return;
	}
	if (l)
		memcpy(t, s, l);
	t[l] = '\0';
	k = (size_t)snprintf(q, qc, "%s{\"role\":\"%s\",\"tool\":",
	                     e->len ? "," : "", role);
	if (tool)
		k += dch_json_quote(q + k, qc - k, tool);
	else
		k += (size_t)snprintf(q + k, qc - k, "null");
	k += (size_t)snprintf(q + k, qc - k, ",\"text\":");
	k += dch_json_quote(q + k, qc - k, t);
	k += (size_t)snprintf(q + k, qc - k, ",\"error\":%s",
	                      err ? "true" : "false");
	if (cut)
		k += (size_t)snprintf(q + k, qc - k, ",\"cut\":%zu", cut);
	if (e->off >= 0)	/* its record's (#356): a Search hit's offset */
		k += (size_t)snprintf(q + k, qc - k, ",\"offset\":%lld", e->off);
	k += (size_t)snprintf(q + k, qc - k, "}");
	if (e->len + k > e->cap)
		e->truncated = 1;	/* cut here: no later entry either */
	else if (!(nb = realloc(e->buf, e->len + k + 1)))
		e->failed = 1;
	else
	{
		memcpy(nb + e->len, q, k + 1);
		e->buf = nb;
		e->len += k;
	}
	free(t);
	free(q);
}

static void
ent_put(struct xr_entries *e, const char *role, const char *tool,
        const char *s, size_t n, size_t cap, int err)
{
	ent_emit(e, role, tool, s, n, cap, err, 0);
}

/* A prose entry (#451): whole up to XR_TEXT_CAP + XR_ENT_TAIL scalars, else
** its first XR_TEXT_CAP and last XR_ENT_TAIL with a "… N characters cut …"
** line between. */
static void
ent_prose(struct xr_entries *e, const char *role, const char *s, size_t n)
{
	size_t k = s && !e->truncated && !e->failed ? scalars(s, n) : 0, h, t;
	char *b;
	int ml;

	if (k <= XR_TEXT_CAP + XR_ENT_TAIL)
	{
		ent_put(e, role, NULL, s, n, SIZE_MAX, 0);
		return;
	}
	h = clip(s, n, XR_TEXT_CAP);
	t = clip(s, n, k - XR_ENT_TAIL);
	if (!(b = malloc(h + n - t + 64)))
	{
		e->failed = 1;
		return;
	}
	memcpy(b, s, h);
	ml = snprintf(b + h, 64, "\n… %zu characters cut …\n",
	              k - XR_TEXT_CAP - XR_ENT_TAIL);
	memcpy(b + h + ml, s + t, n - t);
	ent_emit(e, role, NULL, b, h + ml + n - t, SIZE_MAX, 0,
	         k - XR_TEXT_CAP - XR_ENT_TAIL);
	free(b);
}

/* An entry of the wanted chapter, on the main thread (a subagent's own
** blocks are its thread's, not the turn's entries). */
static int
ent_here(const struct xr_claude *d, const char *agent)
{
	return !agent && d->want && d->want->hit && d->turn &&
	       d->ch.total - 1 == d->want->ord;
}

/* A generic call's input as its card shows it (refs_card): "key: value"
** lines, the first 8 keys sorted, each value prefixed to 240 scalars, a
** nested value as its raw JSON text. malloc'd, NULL for none. */
static char *
card_text(const struct json_parser *p, int in, size_t *n)
{
	char *keys[64], *o = NULL;
	size_t ol = 0;
	int nk = in < 0 ? 0 : card_keys(p, in, keys), k, any = 0;
	FILE *m = nk ? open_memstream(&o, &ol) : NULL;

	*n = 0;
	for (k = 0; k < nk; k++)
	{
		int v = m && k < 8 ? j_field(p, in, keys[k]) : -1;
		size_t l = 0;
		char *s = j_str(p, v, &l);
		const char *t = s;
		int raw = !s && v >= 0 && !j_null(p, v);

		if (raw)
		{
			t = p->text + p->tok[v].start;
			l = (size_t)(p->tok[v].end - p->tok[v].start);
		}
		/* v, not t: the analyzer reads "if (t)" as p->text maybe NULL,
		** and v >= 0 is what ties m (non-NULL) to a field */
		if (v >= 0 && (s || raw))
		{
			fprintf(m, "%s%s: ", any++ ? "\n" : "", keys[k]);
			fwrite(t, 1, clip(t, l, XR_FIELD_CAP), m);
		}
		free(s);
		free(keys[k]);
	}
	if (m && fclose(m) == 0)
		*n = ol;
	else
	{
		free(o);
		o = NULL;
	}
	return o;
}

/* A call of the wanted chapter, kept so that its result names its tool. */
static void
ent_keep(struct xr_entries *e, const char *id, const char *name)
{
	struct xr_ent_call *c;
	char kb[XR_ID_MAX + 1];

	if (!id)
		return;
	if (!e->calls && !(e->calls = calloc(XR_PENDING, sizeof *e->calls)))
	{
		e->failed = 1;
		return;
	}
	if (e->ncalls == XR_PENDING)	/* the oldest goes, as pending's does */
	{
		free(e->calls[0].name);
		memmove(e->calls, e->calls + 1, (size_t)--e->ncalls *
		        sizeof *e->calls);
	}
	c = &e->calls[e->ncalls++];
	snprintf(c->id, sizeof c->id, "%s", id_key(id, kb));
	c->name = name ? strdup(name) : NULL;
}

/* The tool name of the kept call with this id, else NULL. */
static const char *
ent_tool(const struct xr_entries *e, const char *id)
{
	char kb[XR_ID_MAX + 1];
	int k;

	for (k = e->ncalls - 1; id && k >= 0; k--)
		if (!strcmp(e->calls[k].id, id_key(id, kb)))
			return e->calls[k].name;
	return NULL;
}

/* A call's tool entry: Bash its command, an edit or a read its path,
** anything else its card's fields; the call is kept so that its result
** names its tool. */
static void
ent_call(struct xr_claude *d, const struct json_parser *p, int i,
         const char *id, const char *name)
{
	struct xr_entries *e = d->want;
	int in = k_obj(p, i, A_INPUT), v = -1;
	char *s;
	size_t l = 0;

	if (name && !strcmp(name, "Bash"))
		v = j_field(p, in, "command");
	else if (name && (!strcmp(name, "Edit") || !strcmp(name, "MultiEdit") ||
	                  !strcmp(name, "Write") || !strcmp(name, "Read")))
		v = j_field(p, in, "file_path");
	if (!(s = j_str(p, v, &l)) || blank(s, l))
	{
		free(s);
		s = card_text(p, in, &l);
	}
	ent_put(e, "tool", name, s, l, XR_TEXT_CAP, 0);
	free(s);
	ent_keep(e, id, name);
}

/* A result's chapter, before tool_result() closes its pairing: its call's
** (*quiet: a search's, whose error does not show), or -2 for an orphan,
** placed where it lands. */
static long long
ent_paired(struct xr_claude *d, const char *id, int *quiet)
{
	char kb[XR_ID_MAX + 1];
	int k = id ? pend_find(d, id_key(id, kb)) : -1;

	*quiet = k >= 0 && d->pend[k].quiet;
	return k >= 0 ? d->pend[k].ord : -2;
}

/* A result's output entry (after tool_result()): its call's tool name, the
** clipped output (v2.1 3.1: toolUseResult's stdout first, 3000 scalars). */
static void
ent_result(struct xr_claude *d, const struct json_parser *p, int i,
           const char *agent, const char *id, long long ord, int err)
{
	struct xr_entries *e = d->want;
	const char *name = NULL;
	char *t;
	size_t n;

	if (ord == -2 ? !ent_here(d, agent) : !e->hit || ord != (long long)e->ord)
		return;
	if (ord == -2 && id)	/* #300: its call may be before a seek's start */
		e->guess |= d->blind;
	if (ord != -2)
		name = ent_tool(e, id);
	t = output_text(p, i, k_obj(p, 0, (const char *const[]){
	                    "toolUseResult", 0 }), &n);
	ent_put(e, "output", name, t, n, XR_OUTPUT_CAP, err);
	free(t);
}

/* A slash command's user entry: "/name args", the args as typed (trimmed). */
static void
ent_command(struct xr_entries *e, const char *t, size_t tl)
{
	size_t nl = 0, al = 0;
	const char *name = tag(t, tl, "command-name", &nl);
	const char *args = tag(t, tl, "command-args", &al);
	char *b = malloc(nl + al + 2);

	if (!b)
	{
		e->failed = 1;
		return;
	}
	memcpy(b, name, nl);
	if (args && al)
	{
		b[nl++] = ' ';
		memcpy(b + nl, args, al);
		nl += al;
	}
	ent_put(e, "user", NULL, b, nl, XR_TEXT_CAP, 0);
	free(b);
}

/* Object obj says Claude Code wrote it: "origin":{"kind":
** "task-notification"} (QA 1.58.0 LOW-V5); a user record carries it at the
** top, a queued_command in its attachment. A typed prompt has no origin, so
** text alone never makes a prompt auto. */
static int
injected(const struct json_parser *p, int obj)
{
	int o = k_obj(p, obj, A_ORIGIN);

	return o >= 0 && k_streq(p, o, A_KIND, "task-notification");
}

/* A user text block: a slash command, else a prompt; blank is hidden. inj:
** the record is the harness's (injected), so harness text in it is auto. */
static void
user_text(struct xr_claude *d, const char *agent, char *s, size_t n, int inj)
{
	char title[XR_TITLE_MAX * 4 + 1], sum[XR_TITLE_MAX * 4 + 1], *u = NULL;
	size_t ul = 0, tl = n;
	const char *t, *args;
	int h;

	if (command(s, n, title, sizeof title))
	{
		block(d, agent, B_PROMPT, "command", title);
		/* its args, prefix(240), as prose (3.6) */
		t = trim(s, &tl);
		if (d->rk.hit && (args = tag(t, tl, "command-args", &ul)))
			refs_text(d, args, ul, XR_FIELD_CAP,
			          XR_PROSE | XR_TERMS);
		if (ent_here(d, agent))
			ent_command(d->want, t, tl);
		return;
	}
	if (blank(s, n))
		return;
	h = inj && harness(s, n, sum, sizeof sum);
	/* refs or an entry want s whole, unwrapped in place (every caller's s
	** is its own, NUL-ended, unused after); its title is the same as from
	** the title's shorter unwrap: fewer than 16 openers miss before 120
	** scalars settle it (#467: no second copy of up to 1 MiB) */
	if (d->rk.hit || d->want)
	{
		u = s;
		ul = unwrap(u, n, XR_REFS_CAP);
		u[ul] = '\0';
		xr_title(u, ul, title, sizeof title);
	}
	else
		xr_title(s, unwrap(s, n, 0), title, sizeof title);	/* s is spent */
	d->harness = h ? sum : d->peersum;
	block(d, agent, B_PROMPT, "prompt", d->telltitle ? d->telltitle : title);
	d->harness = NULL;
	/* a harness prompt (a task notification) is no one's prose: no terms */
	refs_text(d, u, ul, XR_REFS_CAP, h ? XR_PROSE : XR_PROSE | XR_TERMS);
	if (ent_here(d, agent))
		ent_prose(d->want, "user", u, ul);
}

/* #359: obj's "origin":{"kind":"peer"} with a string "body": another agent
** sent the record (a cross-session message, a subagent's hand-back). Its
** origin, else -1. Like injected(), text alone never makes a peer. */
static int
peer(const struct json_parser *p, int obj)
{
	int o = k_obj(p, obj, A_ORIGIN), b;

	if (o < 0 || !k_streq(p, o, A_KIND, "peer"))
		return -1;
	b = j_get(p, o, A_BODY);
	return b >= 0 && p->tok[b].kind == JSON_STRING ? o : -1;
}

/* A peer's text as the reader shows it, decoded (*n its length), else NULL:
** a subagent's hand-back ("handback":true, a JSON true only; *hb 1) gives
** its report when that is not blank, else its body, either without the
** "[Subagent hand-back]" boilerplate. Search reads the same (#382). */
static char *
peer_body(const struct json_parser *p, int o, size_t *n, int *hb)
{
	static const char hbp[] = "[Subagent hand-back]";
	int v = j_get(p, o, (const char *const[]){ "handback", 0 });
	size_t h = 0;
	char *s;

	*hb = v >= 0 && p->tok[v].kind == JSON_PRIMITIVE &&
	      p->tok[v].end - p->tok[v].start == 4 &&
	      !memcmp(p->text + p->tok[v].start, "true", 4);
	/* the report itself is the cleaner field when it is there */
	s = *hb ? k_str(p, o, (const char *const[]){ "handbackReportText", 0 },
	                n) : NULL;
	if (s && blank(s, *n))
	{
		free(s);
		s = NULL;
	}
	if (!s && !(s = k_str(p, o, A_BODY, n)))
		return NULL;
	if (*hb)
	{
		while (h < *n && u_space((unsigned char)s[h]))
			h++;
		if (*n - h >= sizeof hbp - 1 && !memcmp(s + h, hbp, sizeof hbp - 1))
			for (h += sizeof hbp - 1; h < *n && u_space((unsigned char)s[h]);)
				h++;
		else
			h = 0;
		memmove(s, s + h, *n - h);
		s[*n -= h] = '\0';
	}
	return s;
}

/* #978: the notice dch --tell writes begins "<kind> message <id> from the
** operator" and ',' or '.': "<id> <kind>" into out, 0 for another body. */
#define TELL_WORD 32	/* a kind's or an id's bytes at most */

static int
tell_head(const char *s, char out[2 * TELL_WORD + 2])
{
	static const char set[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
	                          "abcdefghijklmnopqrstuvwxyz0123456789._-";
	static const char m[] = " message ", f[] = " from the operator";
	size_t k = strspn(s, set), i;
	const char *id = s + k + sizeof m - 1;

	if (!k || k > TELL_WORD || *s == '-' ||
	    strncmp(s + k, m, sizeof m - 1))
		return 0;
	i = strspn(id, set);
	if (!i || i > TELL_WORD || *id == '-' ||
	    strncmp(id + i, f, sizeof f - 1) ||
	    (id[i + sizeof f - 1] != ',' && id[i + sizeof f - 1] != '.'))
		return 0;
	snprintf(out, 2 * TELL_WORD + 2, "%.*s %.*s", (int)i, id, (int)k, s);
	return 1;
}

/* A peer's prompt: peer_body as the text, never the wrapper Claude Code
** writes around it, the sender's address or its ids. A subagent's hand-back
** is auto, its summary "subagent <name>: <the report's first line>". name:
** origin's "name" as a title, "" when it is a path or a bare id (12+ hex
** digits). #978: sent by dch --tell, its title is the text after "Text: ". */
static void
peer_text(struct xr_claude *d, const struct json_parser *p, int o,
          const char *ag)
{
	char tell[2 * TELL_WORD + 2], tt[XR_TITLE_MAX * 4 + 1], *u;
	char name[XR_TITLE_MAX * 4 + 1], sum[XR_TITLE_MAX * 4 + 1];
	char t[XR_TITLE_MAX * 4 + 1], b[XR_TITLE_MAX * 8 + 16], *s = NULL;
	size_t n = 0, i;
	int hb;

	name[0] = '\0';
	if ((s = k_str(p, o, A_NAME, &n)))
		xr_title(s, n, name, sizeof name);
	free(s);
	for (i = 0; name[i] && isxdigit((unsigned char)name[i]); i++)
		;
	if (strchr(name, '/') || (!name[i] && i >= 12))
		name[0] = '\0';
	if (!(s = peer_body(p, o, &n, &hb)))
	{
		if (d->want)
			d->want->failed = 1;
		return;
	}
	if (hb)
	{
		xr_title(s, n, t, sizeof t);
		i = (size_t)snprintf(b, sizeof b, "subagent%s%s%s%s",
		                     name[0] ? " " : "", name, t[0] ? ": " : "",
		                     t);
		xr_title(b, (i < sizeof b ? i : sizeof b - 1) | XR_WHOLE, sum,
		         sizeof sum);
	}
	if (!hb && k_streq(p, o, A_NAME, "operator (dch tell)") &&
	    tell_head(s, tell))
	{
		d->tell = tell;
		/* a copy: unwrap works in place, and user_text wants s whole */
		if ((u = strstr(s, "Text: ")) && (u = strdup(u + 6)))
		{
			i = strlen(u);
			if (!blank(u, i))
			{
				xr_title(u, unwrap(u, i, 0), tt, sizeof tt);
				d->telltitle = tt;
			}
			free(u);
		}
	}
	d->peer = name;
	d->peersum = hb ? sum : NULL;
	user_text(d, ag, s, n, 0);
	d->peer = d->peersum = d->tell = d->telltitle = NULL;
	free(s);
}

static void
compaction(struct xr_claude *d, const char *agent, int summary)
{
	if (summary && !agent && d->bare)
	{
		d->bare = 0;	/* mergeSummary: into the boundary before it */
		return;
	}
	block(d, agent, B_PROMPT, "compact", "Conversation compacted");
	if (!agent && !summary)
		d->bare = 1;
}

/* A user content array c: its text blocks joined as one prompt (inj as
** user_text's), then its images and tool results; a queued_command's list
** prompt is the same array. */
static void
user_parts(struct xr_claude *d, const struct json_parser *p, int c,
           const char *ag, int inj)
{
	int i;

	{
		/* the text parts joined, the prompt first, then the rest */
		char *text = NULL, *nt;
		size_t tl = 0;

		for (i = c + 1; i < p->tok[c].next; i = p->tok[i].next)
		{
			char *t;
			size_t l = 0;

			if (p->tok[i].kind != JSON_OBJECT ||
			    !k_streq(p, i, A_TYPE, "text"))
				continue;
			t = k_str(p, i, A_TEXT, &l);
			if ((nt = realloc(text, tl + l + 2)))
			{
				text = nt;
				if (tl)
					text[tl++] = '\n';
				if (t)
					memcpy(text + tl, t, l);
				tl += l;
				text[tl] = '\0';
			}
			free(t);
		}
		if (text)
			user_text(d, ag, text, tl, inj);
		free(text);
	}
	for (i = c + 1; i < p->tok[c].next; i = p->tok[i].next)
	{
		char *t;

		if (p->tok[i].kind != JSON_OBJECT)
			continue;
		t = k_str(p, i, A_TYPE, NULL);
		if (t && !strcmp(t, "text"))
			;
		else if (t && !strcmp(t, "image"))
			block(d, ag, B_IMAGE, NULL, NULL);
		else if (t && !strcmp(t, "tool_result"))
		{
			char *id = k_str(p, i, A_TUID, NULL);
			struct rres rr;
			int quiet = 0;
			long long ord = d->want ? ent_paired(d, id, &quiet) : -2;

			refs_pair(d, id, &rr);
			if (!ag)
				tl_result(d, p, id, k_bool(p, i, A_ERR));
			tool_result(d, ag, id, k_bool(p, i, A_ERR));
			if (d->rk.hit)
				refs_result(d, p, i, k_bool(p, i, A_ERR), &rr);
			if (d->want)
				ent_result(d, p, i, ag, id, ord,
				           k_bool(p, i, A_ERR) && !quiet);
			free(id);
		}
		else
			block(d, ag, B_STEP, NULL, NULL);	/* unrecognized */
		free(t);
	}
}

static void
entry_user(struct xr_claude *d, const struct json_parser *p, const char *ag)
{
	int m, c, o = peer(p, 0);
	size_t n;
	char *s;

	/* #359: Claude Code writes a peer's message as meta */
	if (o >= 0)
	{
		peer_text(d, p, o, ag);
		return;
	}
	if (k_bool(p, 0, A_META))
		return;
	m = k_obj(p, 0, A_MESSAGE);
	c = m >= 0 ? j_get(p, m, A_CONTENT) : -1;
	if (k_bool(p, 0, A_SUMMARY))
	{
		n = 0;
		s = c >= 0 && p->tok[c].kind == JSON_STRING ? j_str(p, c, &n)
		    : c >= 0 && p->tok[c].kind == JSON_ARRAY ? texts(p, c, &n)
		    : NULL;
		compaction(d, ag, n > 0);
		refs_text(d, s, n, XR_REFS_CAP, XR_PROSE | XR_TERMS);
		if (n && ent_here(d, ag))
			ent_prose(d->want, "user", s, n);
		free(s);
		return;
	}
	if (c >= 0 && p->tok[c].kind == JSON_STRING)
	{
		if ((s = j_str(p, c, &n)))
			user_text(d, ag, s, n, injected(p, 0));
		free(s);
		return;
	}
	if (c < 0 || p->tok[c].kind != JSON_ARRAY)
	{
		block(d, ag, B_STEP, NULL, NULL);	/* "user without content" */
		return;
	}
	user_parts(d, p, c, ag, injected(p, 0));
}

static void
entry_assistant(struct xr_claude *d, const struct json_parser *p,
                const char *ag)
{
	int m = k_obj(p, 0, A_MESSAGE), c, i;
	size_t n;
	char *s;

	c = m >= 0 ? j_get(p, m, A_CONTENT) : -1;
	if (!ag && m >= 0 && k_streq(p, m, A_STOP, "end_turn"))
	{
		d->stopped = 1;
		if (!d->ended)
			d->ended = 1;	/* #615 */
	}
	if (c >= 0 && p->tok[c].kind == JSON_STRING)
	{
		if ((s = j_str(p, c, &n)) && !blank(s, n))
		{
			block(d, ag, B_STEP, NULL, NULL);
			if (!ag)
				resp_set(d, s, n);
			refs_text(d, s, n, XR_REFS_CAP, XR_MD | XR_TERMS);
			lead_text(d, s, n);
			if (ent_here(d, ag))
				ent_prose(d->want, "assistant", s, n);
		}
		free(s);
		return;
	}
	if (c < 0 || p->tok[c].kind != JSON_ARRAY)
	{
		block(d, ag, B_STEP, NULL, NULL);
		return;
	}
	for (i = c + 1; i < p->tok[c].next; i = p->tok[i].next)
	{
		char *t, *id, *name;
		int in, pat;

		if (p->tok[i].kind != JSON_OBJECT)
			continue;
		t = k_str(p, i, A_TYPE, NULL);
		if (t && !strcmp(t, "text"))
		{
			if ((s = k_str(p, i, A_TEXT, &n)) && !blank(s, n))
			{
				block(d, ag, B_STEP, NULL, NULL);
				if (!ag)
					resp_set(d, s, n);
				refs_text(d, s, n, XR_REFS_CAP,
				          XR_MD | XR_TERMS);
				lead_text(d, s, n);
				if (ent_here(d, ag))
					ent_prose(d->want, "assistant", s, n);
			}
			free(s);
		}
		else if (t && (!strcmp(t, "thinking") ||
		               !strcmp(t, "redacted_thinking")))
		{
			if ((s = k_str(p, i, A_THINK, &n)) && !blank(s, n))
			{
				block(d, ag, B_STEP, NULL, NULL);
				/* #994: the terminal shows it: a candidate */
				if (!ag && d->sumw && !strcmp(t, "thinking") &&
				    k_streq(p, 0, A_THINKDISP, "summarized"))
				{
					const char *q = s;

					free(d->think);
					resp_trim(&q, &n);
					d->think = resp_cut(NULL, q, n,
					                    &d->think_cut);
					d->think_off = d->off;
					d->think_to = d->ch.total;
				}
			}
			free(s);
		}
		else if (t && (!strcmp(t, "tool_use") ||
		               !strcmp(t, "server_tool_use")))
		{
			int quiet = 0;

			id = k_str(p, i, A_ID, NULL);
			name = k_str(p, i, A_NAME, NULL);
			in = k_obj(p, i, A_INPUT);
			if (name && (!strcmp(name, "Grep") || !strcmp(name, "Glob")) &&
			    in >= 0 && (pat = j_get(p, in, A_PATTERN)) >= 0 &&
			    p->tok[pat].kind == JSON_STRING &&
			    p->tok[pat].end > p->tok[pat].start)
				quiet = 1;
			tool_use(d, ag, id, quiet);
			if (!ag && d->think)
				sum_set(d);
			if (!ag)
				tl_call(d, p, in, id, name);
			if (!ag)
				call_out(d, name, p, in);
			if (d->rk.hit)
				refs_call(d, p, i);
			if (ent_here(d, ag))
				ent_call(d, p, i, id, name);
			free(id);
			free(name);
		}
		else
			block(d, ag, B_STEP, NULL, NULL);
		free(t);
	}
}

static const char *const noise_types[] = {
	"queue-operation", "atis-latch", "last-prompt", "mode",
	"permission-mode", "ai-title", "custom-title", "agent-name",
	"api-request", "api-request-blob", "api-request-shape",
	"file-history-snapshot", "file-history-delta", "cost-state",
	"bridge-session", "session-owner", "pr-link", "frame-link", "tools-used",
	"artifact-autoreact-ledger", "artifact-comment-monitor", "summary", 0
};
static const char *const noise_sub[] = {
	"turn_duration", "stop_hook_summary", "scheduled_task_fire",
	"agents_killed", 0
};

static int
listed(const char *const *v, const char *s)
{
	for (; *v; v++)
		if (!strcmp(*v, s))
			return 1;
	return 0;
}

/* An upper bound on the line's JSON tokens: one per value and key, each
** after an opener, ',' or ':' outside strings. A string's body is its own
** tight loop: most of a line is string bytes (#292). */
static size_t
tokens_max(const char *s, size_t n)
{
	size_t k, c = 1;

	for (k = 0; k < n; k++)
		if (s[k] == '"')
		{
			for (k++; k < n && (k = dch_json_plain(s, k, n)) < n &&
			          s[k] != '"'; k++)
				if (s[k] == '\\')
					k++;
		}
		else if (s[k] == ',' || s[k] == ':' || s[k] == '[' || s[k] == '{')
			c++;
	return c;
}

/* ---- Codex: the rollout (7.4, K9) ------------------------------------------- */

/* Rollout lines {"timestamp","type","payload"} as Codex 0.151-0.167 write
** them (field names checked against real rollouts, 2026-11-11; #657's
** item_completed against the 0.167.2 source). Only response_item,
** compacted, session_meta, turn_context and an item_completed's tool items
** (definitions, cx_done) are read; any other event_msg and type gives
** nothing, so a user turn Codex records twice (the item and its event)
** counts once. */
static const char *const A_PAYLOAD[] = { "payload", 0 };
static const char *const A_ROLE[] = { "role", 0 };
static const char *const A_ARGS[] = { "arguments", 0 };
static const char *const A_OUTPUT[] = { "output", 0 };
static const char *const A_ACTION[] = { "action", 0 };
static const char *const A_CALLID[] = { "call_id", 0 };

void
xr_claude_codex(struct xr_claude *d)
{
	d->codex = 1;
}

/* A user-message part Codex adds itself, never typed: its AGENTS.md
** instructions, or one tag-wrapped part (<environment_context>, an <image>
** placeholder, ...). */
static int
cx_context(const char *s, size_t n)
{
	static const char ag[] = "# AGENTS.md instructions";
	const char *t = trim(s, &n);

	if (n >= sizeof ag - 1 && !memcmp(t, ag, sizeof ag - 1))
		return 1;
	return n >= 3 && t[0] == '<' && t[n - 1] == '>' &&
	       (A_LO((unsigned char)t[1]) || t[1] == '_' || t[1] == '/');
}

/* A user message: its typed parts joined as Codex joins them (no separator)
** make the prompt (5.3's rule, as a Claude user text); its images ride with
** it. A message of Codex's own parts only is no turn. */
static void
cx_user(struct xr_claude *d, const struct json_parser *p, int pl)
{
	int c = j_get(p, pl, A_CONTENT), i, img = 0;
	char *text = NULL, *nt, *s;
	size_t tl = 0, l;

	if (c < 0 || p->tok[c].kind != JSON_ARRAY)
		return;
	for (i = c + 1; i < p->tok[c].next; i = p->tok[i].next)
	{
		if (p->tok[i].kind != JSON_OBJECT)
			continue;
		if (k_streq(p, i, A_TYPE, "input_image"))
			img = 1;
		else if (k_streq(p, i, A_TYPE, "input_text") &&
		         (s = k_str(p, i, A_TEXT, &l)))
		{
			if (!cx_context(s, l) && (nt = realloc(text, tl + l + 1)))
			{
				text = nt;
				memcpy(text + tl, s, l);
				tl += l;
				text[tl] = '\0';
			}
			free(s);
		}
	}
	if (text)
		user_text(d, NULL, text, tl, 0);
	if (img)
		main_block(d, B_IMAGE, NULL, NULL);
	free(text);
}

/* #515: a shell call's command (arguments' cmd, or command as a string or
** its words joined) kept by call_id, for its output's page title
** (fetch_def decides) and #657 its definitions; any other call (q's object
** o has no command) a generic card's */
static void
cx_fetch_call(struct xr_claude *d, const struct json_parser *p, int pl,
              const struct json_parser *q, int o)
{
	char *id = k_str(p, pl, A_CALLID, NULL), *w, *b = NULL;
	int v = j_field(q, o, "cmd"), k;
	size_t l, bl = 0;
	struct rcall *c;

	if (v < 0)
		v = j_field(q, o, "command");
	if (v >= 0 && q->tok[v].kind == JSON_STRING)
		b = j_str(q, v, &bl);
	else if (v >= 0 && q->tok[v].kind == JSON_ARRAY)
		for (k = v + 1; k < q->tok[v].next; k = q->tok[k].next)
		{
			char *nb;

			if (q->tok[k].kind != JSON_STRING || !(w = j_str(q, k, &l)))
				continue;
			if (bl + l + 2 <= XR_BASH_MAX && (nb = realloc(b, bl + l + 2)))
			{
				b = nb;
				if (bl)
					b[bl++] = ' ';
				memcpy(b + bl, w, l);
				b[bl += l] = '\0';
			}
			free(w);
		}
	if (id && (c = rc_push(d, id, b && !blank(b, bl) ? RC_BASH : RC_CARD)) &&
	    c->kind == RC_BASH)
	{
		c->cmd = b;
		c->cl = bl;
		b = NULL;
	}
	free(b);
	free(id);
}

/* #657: a Codex output's definitions, under refs_result's rule for a paired
** tool_result: cmd its shell command (NULL: a generic card's), s its output
** (NUL-ended). scan: its mentions too (a code-mode call's item, which no
** response_item carries), else only the spans its output's scan counted. */
static void
cx_defs(struct xr_claude *d, const char *cmd, size_t cl, const char *s,
        size_t n, int failed, int noexit, int d2ok, int scan)
{
	struct remit r, cr;
	struct dsrc ds;
	size_t bl = clip(s, n, XR_OUTPUT_CAP);
	char a[48], *body = malloc(bl + 1);

	if (!body)
		return;
	memcpy(body, s, bl);
	body[bl] = '\0';
	ch_anchor(d, a);
	rm_claude(d, &r, a);
	if (scan)
		rm_scan(&r, body, bl, XR_CODE);
	else
	{
		r.text = body;
		(void)grammar(body, bl, XR_CODE, R_CODE, r.cwd, cov_span, &r);
	}
	memset(&ds, 0, sizeof ds);
	ds.out = body;
	ds.ol = bl;
	ds.failed = failed;
	ds.noexit = noexit;
	ds.d2ok = d2ok && n <= XR_D2_MAX;
	ds.d2out = bl < n ? s : NULL;
	ds.d2l = n;
	ds.cwd = r.cwd;
	memset(&cr, 0, sizeof cr);
	if (cmd)
	{
		ds.bash = 1;
		ds.cmd = cmd;
		ds.cl = cl;
		/* the command's code spans, for a D3 anchor's one mention */
		rm_claude(d, &cr, a);
		cr.left = 0;
		cr.read = NULL;
		cr.text = cmd;
		(void)grammar(cmd, cl, XR_CODE, R_CODE, cr.cwd, cov_span, &cr);
	}
	defs_emit(&ds, &r, cmd ? &cr : NULL);
	free(cr.cov);
	free(r.cov);
	free(body);
}

/* #657: a shell output's header (exec_command's "Process exited with code
** N" or "Process running with session ID N", shell's "Exit code: N", up to
** its "Output:" line): the body's start, 0 for no header; *bad an exit code
** other than 0 (#664: -1 too), *run still running */
static size_t
cx_head(const char *s, size_t n, int *bad, int *run)
{
	static const char pe[] = "Process exited with code ", ec[] = "Exit code: ";
	size_t i, e;
	int k;

	*bad = 0;
	*run = 0;
	for (i = 0, k = 0; i < n && k < 8; i = e + 1, k++)
	{
		for (e = i; e < n && s[e] != '\n'; e++)
			;
		if (e - i == 7 && !memcmp(s + i, "Output:", 7))
			return e < n ? e + 1 : n;
		if (e - i > sizeof pe - 1 && !memcmp(s + i, pe, sizeof pe - 1))
			*bad = atoi(s + i + sizeof pe - 1) != 0;
		else if (e - i > sizeof ec - 1 && !memcmp(s + i, ec, sizeof ec - 1))
			*bad = atoi(s + i + sizeof ec - 1) != 0;
		else if (!strncmp(s + i, "Process running with session ID ", 32))
			*run = 1;
	}
	*bad = 0;
	*run = 0;
	return 0;
}

/* A Codex output: its mentions, read if its call read (#517), its call's
** fetch (#515), then the call forgotten */
static void
cx_fetch_out(struct xr_claude *d, const struct json_parser *p, int pl,
             const char *s, size_t n)
{
	char *id = k_str(p, pl, A_CALLID, NULL), kb[XR_ID_MAX + 1];
	struct rcall *c = id ? rc_find(d, id_key(id, kb)) : NULL;
	size_t h;
	int bad = 0, run = 0;

	d->read = c ? read_call(c) : NULL;
	/* #657: paired, as a Claude tool_result (refs_result): a write
	** (apply_patch, RC_OTHER) never defines, and a call its item_completed
	** defined is not defined twice; a legacy rollout's outputs define here */
	if (!c || c->kind == RC_OTHER || c->cxdone || !s || !d->rk.hit)
		refs_text(d, s, n, XR_OUTPUT_CAP, XR_CODE);
	else
	{
		h = c->kind == RC_BASH ? cx_head(s, n, &bad, &run) : 0;
		refs_text(d, s, h, XR_OUTPUT_CAP, XR_CODE);
		cx_defs(d, c->kind == RC_BASH ? c->cmd : NULL, c->cl, s + h, n - h,
		        bad, run, 1, 1);
	}
	d->read = NULL;
	if (c)
	{
		if (s && !bad)	/* a failed command's page is no title */
			fetch_def(d, c, s, clip(s, n, XR_OUTPUT_CAP));
		rc_drop(d, c);
	}
	free(id);
}

/* #657: a Codex event_msg item_completed (paginated rollouts, 0.151+): a
** CommandExecution's aggregated_output (cut in the middle past 64 KiB) and
** a McpToolCall's result define as a paired Claude result does; a failed
** one (exit_code not 0, an error) does not. Its id is the call_id: a call a
** response_item carried has its mentions from that output, and its output
** defines nothing more. Code-mode calls exist only here. Messages and other
** items are never read (their response_item counts the turn). */
static void
cx_done(struct xr_claude *d, const struct json_parser *p, int pl)
{
	static const char *const a_item[] = { "item", 0 },
	                         *const a_ec[] = { "exit_code", 0 },
	                         *const a_ao[] = { "aggregated_output", 0 },
	                         *const a_res[] = { "result", 0 },
	                         *const a_err[] = { "error", 0 },
	                         *const a_st[] = { "status", 0 },
	                         *const a_cmd[] = { "command", 0 },
	                         *const shells[] = { "sh", "bash", "zsh", 0 };
	static const char cut[] = "\n... command output truncated for "
	                          "persistence ...\n";
	int it = k_obj(p, pl, a_item), v, k, r, n0;
	char *id, *s = NULL, *b = NULL, *w, kb[XR_ID_MAX + 1];
	size_t n = 0, bl = 0, l;
	struct rcall *c, t;

	if (it < 0 || !d->rk.hit)
		return;
	id = k_str(p, it, A_ID, NULL);
	c = id ? rc_find(d, id_key(id, kb)) : NULL;
	if (k_streq(p, it, A_TYPE, "CommandExecution") &&
	    (s = k_str(p, it, a_ao, &n)))
	{
		/* [shell, -lc, script] its script, else its words joined */
		v = j_get(p, it, a_cmd);
		n0 = v >= 0 && p->tok[v].kind == JSON_ARRAY ? v + 1 : -1;
		for (k = n0, r = 0; k >= 0 && k < p->tok[v].next;
		     k = p->tok[k].next, r++)
			;
		k = -1;
		if (r == 3 && p->tok[n0].kind == JSON_STRING &&
		    (w = j_str(p, n0, &l)))
		{
			if (in_list(base(w), shells))
				k = p->tok[n0].next;
			free(w);
		}
		if (k >= 0 && p->tok[k].kind == JSON_STRING &&
		    (w = j_str(p, k, &l)))
		{
			if (l >= 2 && w[0] == '-' && strchr(w, 'c'))
				b = j_str(p, p->tok[k].next, &bl);
			free(w);
		}
		for (k = n0; !b && k >= 0 && k < p->tok[v].next;
		     k = p->tok[k].next)
		{
			char *nb;

			if (p->tok[k].kind != JSON_STRING || !(w = j_str(p, k, &l)))
				continue;
			if (bl + l + 2 <= XR_BASH_MAX && (nb = realloc(b, bl + l + 2)))
			{
				b = nb;
				if (bl)
					b[bl++] = ' ';
				memcpy(b + bl, w, l);
				b[bl += l] = '\0';
			}
			free(w);
		}
		if (b && bl > XR_BASH_MAX)
			b[bl = u8_cut(b, XR_BASH_MAX)] = '\0';
		memset(&t, 0, sizeof t);
		t.kind = RC_BASH;
		t.cmd = b;
		t.cl = bl;
		d->read = b ? read_call(&t) : NULL;
		v = j_get(p, it, a_ec);
		cx_defs(d, b && !blank(b, bl) ? b : NULL, bl, s, n,
		        (v >= 0 && p->tok[v].kind == JSON_PRIMITIVE &&
		         atoi(p->text + p->tok[v].start) != 0) ||
		        k_streq(p, it, a_st, "failed") ||
		        k_streq(p, it, a_st, "declined"),
		        v < 0 || j_null(p, v), !find(s, n, cut, 0), !c);
		d->read = NULL;
	}
	else if (k_streq(p, it, A_TYPE, "McpToolCall") &&
	         (r = k_obj(p, it, a_res)) >= 0 &&
	         (v = j_get(p, r, A_CONTENT)) >= 0 &&
	         p->tok[v].kind == JSON_ARRAY && (s = texts(p, v, &n)))
		cx_defs(d, NULL, 0, s, n,
		        ((v = j_get(p, it, a_err)) >= 0 && !j_null(p, v)) ||
		        k_bool(p, r, A_ERR), 0, 1, !c);
	if (c)
		c->cxdone = 1;
	free(b);
	free(s);
	free(id);
}

/* function_call's arguments: a JSON object as a generic card (3.6), else
** the string as one field. */
static void
cx_args(struct xr_claude *d, const struct json_parser *p, int pl)
{
	struct json_parser q;
	size_t n;
	char *s = k_str(p, pl, A_ARGS, &n);

	if (!s)
		return;
	memset(&q, 0, sizeof q);
	if (tokens_max(s, n) <= XR_LINE_TOKENS && dch_json_parse(&q, s) >= 0 &&
	    q.tok[0].kind == JSON_OBJECT)
	{
		refs_card(d, &q, 0);
		cx_fetch_call(d, p, pl, &q, 0);
	}
	else
		refs_text(d, s, n, XR_FIELD_CAP, XR_CODE);
	dch_json_free(&q);
	free(s);
}

/* --chapter's entry for one Codex step of the wanted chapter (3.5): a call's
** tool entry (function_call its arguments' card, else their text; a custom
** tool its input; a local shell call its action's card), or an output entry
** named by its call_id's call. error is false: a rollout has no error flag
** of its own (7.4: never a guess). */
static void
cx_ent(struct xr_claude *d, const struct json_parser *p, int pl,
       const char *t)
{
	struct xr_entries *e = d->want;
	struct json_parser q;
	char *id = k_str(p, pl, A_CALLID, NULL), *name = NULL, *s = NULL, *a;
	size_t n = 0, al;
	int c;

	if (!strcmp(t, "function_call_output") ||
	    !strcmp(t, "custom_tool_call_output"))
	{
		c = j_get(p, pl, A_OUTPUT);
		s = c >= 0 && p->tok[c].kind == JSON_STRING ? j_str(p, c, &n)
		    : c >= 0 && p->tok[c].kind == JSON_ARRAY ? texts(p, c, &n)
		    : NULL;
		ent_put(e, "output", ent_tool(e, id), s, n, XR_OUTPUT_CAP, 0);
	}
	else if (!strcmp(t, "function_call") || !strcmp(t, "custom_tool_call") ||
	         !strcmp(t, "local_shell_call"))
	{
		name = k_str(p, pl, A_NAME, NULL);
		if (!strcmp(t, "function_call"))
		{
			if ((a = k_str(p, pl, A_ARGS, &al)))
			{
				memset(&q, 0, sizeof q);
				if (tokens_max(a, al) <= XR_LINE_TOKENS &&
				    dch_json_parse(&q, a) >= 0 &&
				    q.tok[0].kind == JSON_OBJECT)
					s = card_text(&q, 0, &n);
				dch_json_free(&q);
				if (!s)
				{
					s = a;
					n = al;
				}
				else
					free(a);
			}
		}
		else if (!strcmp(t, "custom_tool_call"))
			s = k_str(p, pl, A_INPUT, &n);
		else
			s = card_text(p, k_obj(p, pl, A_ACTION), &n);
		ent_put(e, "tool", name, s, n, XR_TEXT_CAP, 0);
		ent_keep(e, id, name);
	}
	free(s);
	free(name);
	free(id);
}

/* A Codex call (7.4): counted by its name (a nameless one by its type), as
** apply_patch when it carries a patch body (a custom tool's input, or any
** string of a function call's arguments), with the patch's files and its
** hunks' + and - lines. A rollout has no error flag: counted as called. */
static void
cx_tool(struct xr_claude *d, const struct json_parser *p, int pl,
        const char *t)
{
	static const char bp[] = "*** Begin Patch";
	char *name = k_str(p, pl, A_NAME, NULL), *s = NULL, nb[XR_TNAME + 1];
	const char *nm = name, *b;
	struct json_parser q;
	struct tally *tt;
	size_t n = 0, i, e, tl = strlen(t);
	int tn, k, in = 0;

	if (!strcmp(t, "custom_tool_call"))
		s = k_str(p, pl, A_INPUT, &n);
	else if (!strcmp(t, "function_call") && (s = k_str(p, pl, A_ARGS, &n)) &&
	         find(s, n, bp, 0))
	{
		/* the body as a JSON string anywhere in the arguments */
		char *a = s;

		s = NULL;
		memset(&q, 0, sizeof q);
		if (tokens_max(a, n) <= XR_LINE_TOKENS && dch_json_parse(&q, a) >= 0)
			for (k = 0; k < q.ntok && !s; k++)
				if (q.tok[k].kind == JSON_STRING &&
				    find(a + q.tok[k].start,
				         (size_t)(q.tok[k].end - q.tok[k].start), bp, 0))
					s = j_str(&q, k, &n);
		dch_json_free(&q);
		free(a);
	}
	e = n;
	if (s && ((b = trim(s, &e)), e < sizeof bp - 1 ||
	          memcmp(b, bp, sizeof bp - 1)))
	{
		free(s);
		s = NULL;
	}
	if (s)
		nm = "apply_patch";
	else if (!nm)
	{
		/* local_shell_call as local_shell */
		e = tl > 5 && !strcmp(t + tl - 5, "_call") ? tl - 5 : tl;
		snprintf(nb, sizeof nb, "%.*s", (int)e, t);
		nm = nb;
	}
	if ((tt = tl_get(d)) && (tn = tl_name(tt, nm)) >= 0 && s)
		for (i = 0; i < n; i = e + 1)
		{
			size_t h = !strncmp(s + i, "*** Add File: ", 14) ? 14
			           : !strncmp(s + i, "*** Update File: ", 17) ||
			             !strncmp(s + i, "*** Delete File: ", 17) ? 17 : 0;

			for (e = i; e < n && s[e] != '\n'; e++)
				;
			if (h && i + h <= e)
			{
				tl_file(tt, tn, fnv(s + i + h, e - i - h -
				                    (e > i + h && s[e - 1] == '\r')));
				in = 1;
			}
			else if (in && s[i] == '+')
				tt->v[tn].add++;
			else if (in && s[i] == '-')
				tt->v[tn].del++;
		}
	free(s);
	free(name);
}

/* One response_item: a user or assistant message, else a step whose tool
** fields are scanned under the Claude tool-field rules (code context; a
** command-like input 6000 scalars, an output 3000, a card's fields 240). */
static void
cx_item(struct xr_claude *d, const struct json_parser *p, int pl)
{
	char *t = k_str(p, pl, A_TYPE, NULL), *r, *s;
	int c, i;
	size_t n = 0;

	if (t && !strcmp(t, "message"))
	{
		r = k_str(p, pl, A_ROLE, NULL);
		c = j_get(p, pl, A_CONTENT);
		if (r && !strcmp(r, "user"))
			cx_user(d, p, pl);
		else if (r && !strcmp(r, "assistant") && c >= 0 &&
		         p->tok[c].kind == JSON_ARRAY)
			for (i = c + 1; i < p->tok[c].next; i = p->tok[i].next)
			{
				s = p->tok[i].kind == JSON_OBJECT
				    ? k_str(p, i, A_TEXT, &n) : NULL;
				if (s && !blank(s, n))
				{
					main_block(d, B_STEP, NULL, NULL);
					resp_set(d, s, n);
					refs_text(d, s, n, XR_REFS_CAP,
				          XR_MD | XR_TERMS);
					lead_text(d, s, n);
					if (ent_here(d, NULL))
						ent_prose(d->want, "assistant", s, n);
				}
				free(s);
			}
		/* developer and system messages: Codex's own context */
		free(r);
		free(t);
		return;
	}
	main_block(d, B_STEP, NULL, NULL);
	if (t && strstr(t, "_call"))	/* a call or its output (#296) */
		resp_clear(d);
	if (t && strstr(t, "_call") && !strstr(t, "_output"))
	{
		cx_tool(d, p, pl, t);
		call_out(d, t, p, pl);
	}
	if (!d->rk.hit || !t)
		;
	else if (!strcmp(t, "function_call"))
		cx_args(d, p, pl);
	else if (!strcmp(t, "custom_tool_call") &&
	         (s = k_str(p, pl, A_INPUT, &n)))
	{
		refs_text(d, s, n, XR_TEXT_CAP, XR_CODE);
		/* #657: apply_patch a write (Claude's Edit: its result no
		** definition), any other (code mode's exec) a generic card */
		if ((r = k_str(p, pl, A_CALLID, NULL)))
			(void)rc_push(d, r, k_streq(p, pl, A_NAME, "apply_patch") ||
			              find(s, n, "*** Begin Patch", 0)
			              ? RC_OTHER : RC_CARD);
		free(r);
		free(s);
	}
	else if (!strcmp(t, "local_shell_call"))
	{
		refs_card(d, p, k_obj(p, pl, A_ACTION));
		if ((c = k_obj(p, pl, A_ACTION)) >= 0)
			cx_fetch_call(d, p, pl, p, c);
	}
	else if (!strcmp(t, "function_call_output") ||
	         !strcmp(t, "custom_tool_call_output"))
	{
		c = j_get(p, pl, A_OUTPUT);
		s = c >= 0 && p->tok[c].kind == JSON_STRING ? j_str(p, c, &n)
		    : c >= 0 && p->tok[c].kind == JSON_ARRAY ? texts(p, c, &n)
		    : NULL;
		cx_fetch_out(d, p, pl, s, n);
		free(s);
	}
	/* reasoning, and any type not listed: a step, no ref (7.4) */
	if (t && ent_here(d, NULL))
		cx_ent(d, p, pl, t);
	free(t);
}

static void
cx_line(struct xr_claude *d, const struct json_parser *p)
{
	int pl = k_obj(p, 0, A_PAYLOAD);
	char *t = pl >= 0 ? k_str(p, 0, A_TYPE, NULL) : NULL, *s;
	size_t n;

	if (!t)
		;
	else if (!strcmp(t, "response_item"))
		cx_item(d, p, pl);
	else if (!strcmp(t, "event_msg"))
	{
		if (k_streq(p, pl, A_TYPE, "item_completed"))
			cx_done(d, p, pl);
	}
	else if (!strcmp(t, "compacted"))
	{
		/* its summary, as a Claude compact summary's (3.6) */
		main_block(d, B_PROMPT, "compact", "Conversation compacted");
		if ((s = k_str(p, pl, A_MESSAGE, &n)))
			refs_text(d, s, n, XR_REFS_CAP, XR_PROSE | XR_TERMS);
		/* as a Claude compact summary's user entry */
		if (s && ent_here(d, NULL))
			ent_prose(d->want, "user", s, n);
		free(s);
		/* its lead ends here: the prompt after it is a turn of its own */
		main_block(d, B_STEP, NULL, NULL);
	}
	else if ((!strcmp(t, "session_meta") || !strcmp(t, "turn_context")) &&
	         (s = k_str(p, pl, A_CWD, &n)))
	{
		if (s[0] == '/' && scalars(s, n) <= XR_PATH_MAX &&
		    n < sizeof d->cwd)
			memcpy(d->cwd, s, n + 1);
		free(s);
	}
	free(t);
}

static void tk_line(struct xr_claude *d, const struct json_parser *p);
static void sch_line(struct xr_claude *d, const struct json_parser *p);
/* #872: a skipped line's calls and results (raw ids in the line) */
#define PF_IDS 32
struct pf_ids
{
	int n;
	struct
	{
		size_t at, len;
		int call;
	} v[PF_IDS];
};
static int sch_pf_skip(const struct xr_scheds *s, const char *line,
                       size_t len, struct pf_ids *ids);

void
xr_claude_line(struct xr_claude *d, const char *line, size_t len,
               uint64_t off, int oversized)
{
	struct json_parser p;
	struct pf_ids ids;
	char *type = NULL, *agent = NULL, *s;
	const char *ag = NULL;
	size_t n;

	d->off = off;
	d->end = off + len;
	d->who = d->tool = d->read = NULL;
	if (d->want)
		d->want->off = (long long)off;
	d->at = -1;
	/* #850: past a step in an open turn only a prompt moves the chapter;
	** #872: the skipped line's calls and results still pair (a result
	** decoded later must not read as an orphan, a step) */
	if (d->schpf && d->sc && !d->codex && d->turn && !d->lead &&
	    !oversized && sch_pf_skip(d->sc, line, len, &ids))
	{
		int k;

		for (k = 0; k < ids.n; k++)
			if ((s = malloc(ids.v[k].len + 1)))
			{
				memcpy(s, line + ids.v[k].at, ids.v[k].len);
				s[ids.v[k].len] = '\0';
				if (ids.v[k].call)
					tool_use(d, NULL, s, 0);
				else
					tool_result(d, NULL, s, 0);
				free(s);
			}
		return;
	}
	memset(&p, 0, sizeof p);
	/* shortcut: a line past XR_LINE_TOKENS is one failed step, as an
	** oversized one; upgrade to a streaming tokenizer if real lines do */
	if (oversized || memchr(line, '\0', len) ||
	    /* a line has a token a byte at most (#942) */
	    (len >= XR_LINE_TOKENS && tokens_max(line, len) > XR_LINE_TOKENS) ||
	    dch_json_parse(&p, line) < 0 || p.tok[0].kind != JSON_OBJECT)
	{
		dch_json_free(&p);
		main_block(d, B_STEP, NULL, NULL);	/* a failed block */
		return;
	}
	if ((s = k_str(&p, 0, A_TS, NULL)))
		d->at = iso_time(s);
	free(s);
	if (d->codex)
	{
		cx_line(d, &p);
		if (d->tk)
			tk_line(d, &p);
		if (d->sc)
			sch_line(d, &p);
		dch_json_free(&p);
		return;
	}
	if ((s = k_str(&p, 0, A_CWD, &n)) && s[0] == '/' &&
	    scalars(s, n) <= XR_PATH_MAX && n < sizeof d->cwd)
		memcpy(d->cwd, s, n + 1);
	free(s);
	if (k_bool(&p, 0, A_SIDE))
		ag = (agent = k_str(&p, 0, A_AGENT, NULL)) ? agent : "subagent";
	type = k_str(&p, 0, A_TYPE, NULL);
	if (type && listed(noise_types, type))
		;
	else if (type && !strcmp(type, "user"))
	{
		d->who = "user";
		entry_user(d, &p, ag);
	}
	else if (type && !strcmp(type, "assistant"))
	{
		d->who = "assistant";
		entry_assistant(d, &p, ag);
	}
	else if (type && !strcmp(type, "system"))
	{
		char *sub = k_str(&p, 0, A_SUB, NULL);

		if (sub && !strcmp(sub, "turn_duration") && !ag)
			turn_end(d);
		if (sub && !strcmp(sub, "compact_boundary"))
			compaction(d, ag, 0);
		else if (!sub || !listed(noise_sub, sub))
		{
			block(d, ag, B_STEP, NULL, NULL);	/* notice or card */
			/* a notice: wrapper tags out, trimmed, prefix(6000) */
			if (d->rk.hit && (s = k_str(&p, 0, A_CONTENT, &n)))
			{
				const char *t;

				n = strip_tags(s, n);
				t = trim(s, &n);
				refs_text(d, t, n, XR_TEXT_CAP, XR_PROSE);
				free(s);
			}
		}
		free(sub);
	}
	else if (type && !strcmp(type, "attachment"))
	{
		int a = k_obj(&p, 0, A_ATTACH);

		/* a prompt typed while the agent worked (no line source in
		** Prosper's clip, but the block's source is the line) */
		if (a >= 0 && k_streq(&p, a, A_TYPE, "queued_command"))
		{
			/* commandMode is on every real one; older versions
			** wrote no attachment origin */
			int inj = k_streq(&p, a, A_CMODE, "task-notification") ||
			          injected(&p, a), c = j_get(&p, a, A_PROMPT),
			    o = peer(&p, a) >= 0 ? peer(&p, a) : peer(&p, 0);

			d->queued = !ag;	/* #615 */
			if (o >= 0)
				peer_text(d, &p, o, ag);	/* #359 */
			/* a list: text and pasted image blocks, as a user's */
			else if (c >= 0 && p.tok[c].kind == JSON_ARRAY)
				user_parts(d, &p, c, ag, inj);
			else if ((s = k_str(&p, a, A_PROMPT, &n)))
			{
				if (!blank(s, n))
					user_text(d, ag, s, n, inj);
				free(s);
			}
			d->queued = 0;
		}
	}
	else
		block(d, ag, B_STEP, NULL, NULL);	/* unrecognized entry */
	/* after the decode: the line's own chapter is the open one */
	if (d->tk && !ag)
		tk_line(d, &p);
	/* after noise_sub: scheduled_task_fire is noise to the view, not here */
	if (d->sc && !ag)
		sch_line(d, &p);
	free(type);
	free(agent);
	dch_json_free(&p);
}

static void
ch_anchors(struct xr_claude *d, uint64_t ino)
{
	size_t k;

	tl_flush(d);
	for (k = 0; k < d->ch.n; k++)
	{
		struct xr_chapter *x = &d->ch.v[(d->ch.start + k) % XR_CHAPTERS];

		snprintf(x->anchor, sizeof x->anchor, "f%llx:%llu",
		         (unsigned long long)ino, (unsigned long long)x->offset);
	}
}

void
xr_claude_end(struct xr_claude *d, uint64_t ino, struct xr_chapters *out)
{
	ch_anchors(d, ino);
	*out = d->ch;
	memset(&d->ch, 0, sizeof d->ch);
	d->turn = 0;
	free(d->tl);	/* its line is written */
	d->tl = NULL;
}

const struct xr_chapters *
xr_claude_chapters(struct xr_claude *d)
{
	ch_anchors(d, d->ino);
	return &d->ch;
}

static int late_line(const struct xr_claude *d, const char *s, size_t n);

/* One range [from, to) of fd through the line splitter (Prosper's
** LineBuffer, with 3.8's 1 MB line cap). `mid`: from is not a line start
** unless the byte before it is '\n', so the bytes up to the first '\n' go. */
static int
read_range(struct xr_claude *d, int fd, uint64_t from, uint64_t to, int mid,
           char *buf, char *acc)
{
	uint64_t pos = from, start = from;
	size_t fill = 0;
	int skipping = 0, drop = 0;

	if (mid && from > 0)
	{
		char c;

		/* #978: lines went unread before it: a text here may not be the
		** first since the message */
		tell_over(d);

		if (pread(fd, &c, 1, (off_t)(from - 1)) != 1)
			return -1;
		drop = c != '\n';
	}
	while (pos < to)
	{
		size_t want = to - pos > xr_lim.chunk ? xr_lim.chunk
		              : (size_t)(to - pos);
		ssize_t got = pread(fd, buf, want, (off_t)pos);
		size_t i = 0;

		if (got < 0 && errno == EINTR)
			continue;
		if (got <= 0)	/* shrank: what was read stands, incomplete */
		{
			d->next = start;
			return got < 0 ? -1 : 1;
		}
		while (i < (size_t)got)
		{
			char *nl = memchr(buf + i, '\n', (size_t)got - i);
			size_t seg = nl ? (size_t)(nl - (buf + i)) : (size_t)got - i;

			if (!drop && !skipping)
			{
				if (fill + seg > xr_lim.line)
				{
					skipping = 1;
					fill = 0;
				}
				else
				{
					memcpy(acc + fill, buf + i, seg);
					fill += seg;
				}
			}
			if (!nl)
				break;
			if (drop)
				drop = 0;
			else if (skipping)
			{
				xr_claude_line(d, "", 0, start, 1);
				d->too_long++;
			}
			else
			{
				size_t k;

				for (k = 0; k < fill && (acc[k] == ' ' || acc[k] == '\t' ||
				                         acc[k] == '\r'); k++)
					;
				acc[fill] = '\0';
				if (k < fill && (!d->late || late_line(d, acc, fill)))
					xr_claude_line(d, acc, fill, start, 0);
			}
			skipping = 0;
			fill = 0;
			i += seg + 1;
			start = pos + i;
			/* --ref: the budget, the output cap, light's first result */
			if (d->tick && (d->halt = d->tick(d->tctx, start - from +
			                                     (mid ? xr_lim.head : 0))))
			{
				d->next = start;
				return 0;
			}
		}
		pos += (uint64_t)got;
	}
	/* a line still open at the range's end (the head's cut, or one the
	** agent is writing) waits, as LineBuffer's pending does: dropped,
	** and the next read (--follow) starts there */
	d->next = start;
	return 0;
}

static int ref_whole(struct xr_claude *d, int fd, uint64_t size, char *buf);
static int read_whole(struct xr_claude *d, int fd, uint64_t size, char *buf,
                      char *acc);

int
xr_claude_read(struct xr_claude *d, int fd, uint64_t size, int *capped)
{
	char *buf = malloc(XR_CHUNK), *acc = malloc(XR_LINE_MAX + 1);
	int rc = -1;

	*capped = 0;
	if (buf && acc)
	{
		if (size <= xr_lim.head + xr_lim.tail)
			rc = read_range(d, fd, 0, size, 0, buf, acc);
		else if (ref_whole(d, fd, size, buf))
			rc = read_whole(d, fd, size, buf, acc);
		else
		{
			*capped = 1;
			rc = read_range(d, fd, 0, xr_lim.head, 0, buf, acc);
			if (rc == 0 && !d->halt)
				rc = read_range(d, fd, size - xr_lim.tail, size, 1,
				                buf, acc);
		}
		if (rc == 1)
		{
			*capped = 1;
			rc = 0;
		}
	}
	free(buf);
	free(acc);
	return rc;
}

/* The first line start in [from, to) (0, or a byte after a '\n'): 1 with
** *at, 0 none, -1 a read error. */
static int
line_start(int fd, uint64_t from, uint64_t to, char *buf, uint64_t *at)
{
	uint64_t pos;

	if (!from)
	{
		*at = 0;
		return to > 0;
	}
	for (pos = from - 1; pos + 1 < to;)
	{
		size_t want = to - 1 - pos > xr_lim.chunk ? xr_lim.chunk
		              : (size_t)(to - 1 - pos);
		ssize_t got = pread(fd, buf, want, (off_t)pos);
		char *nl;

		if (got < 0 && errno == EINTR)
			continue;
		if (got <= 0)
			return got < 0 ? -1 : 0;
		if ((nl = memchr(buf, '\n', (size_t)got)))
		{
			*at = pos + (uint64_t)(nl - buf) + 1;
			return 1;
		}
		pos += (uint64_t)got;
	}
	return 0;
}

/* ---- light --ref's window prefilter (#293) -------------------------------- */

/* A key's needles, built from the key as the grammar builds it: a window
** whose raw bytes hold none of them, no JSON escape that could hide one and
** none of the decoder's junctions can give no hit of the key, so it is not
** decoded. Needles are printable ASCII without '"' and '\\', so each byte
** is raw unless escaped. */
struct xr_pf
{
	char nd[3][XR_KEY_MAX + 16];
	size_t nl[3], at[3];	/* its length, its anchor (rarest) byte */
	int n, fold;		/* fold: the text's ASCII case folded */
	const char *num;	/* issue #N: N, also as an id value (D2, D4) */
};

/* the anchor's rank, low first: '#', capitals, digits, other, lower case */
static int
pf_rank(unsigned char c, int fold)
{
	return c == '#' ? 0 : A_UP(c) ? 1 : A_DIG(c) ? 2 : !A_LO(c) ? 3
	       : fold ? 9 : 4;
}

/* the longest run of t[0..l) a needle may hold; 0 when none fits */
static int
pf_add(struct xr_pf *f, const char *t, size_t l)
{
	size_t i, s = 0, best = 0, bs = 0, k;
	int r = 9;

	for (i = 0; i <= l; i++)
		if (i == l || t[i] < 0x20 || t[i] > 0x7e || t[i] == '"' ||
		    t[i] == '\\')
		{
			if (i - s > best)
				best = i - s, bs = s;
			s = i + 1;
		}
	if (!best || f->n == 3)
		return 0;
	for (k = 0; k < best; k++)
	{
		char c = t[bs + k];

		/* ranked folded: pf_find's memchr on a folded letter misses the
		** text's capital (#515 fuzz) */
		c = f->fold && A_UP((unsigned char)c) ? (char)(c + 32) : c;
		f->nd[f->n][k] = c;
		if (pf_rank((unsigned char)c, f->fold) < r)
			r = pf_rank((unsigned char)c, f->fold), f->at[f->n] = k;
	}
	f->nl[f->n] = best;
	return r < 9 && ++f->n;
}

/* key's needles (the grammar's rules, xr_ref_parse): 0 when it has none a
** raw test can trust, so every window is decoded */
static int
pf_build(struct xr_pf *f, const char *key)
{
	const char *t = strchr(key, ':'), *h, *r;
	char b[XR_KEY_MAX + 16];

	memset(f, 0, sizeof *f);
	if (!t++)
		return 0;
	if (!strncmp(key, "url:", 4))
	{
		/* #515: a fetch of it written another way (url_norm): past the
		** scheme, no fragment or trailing slash, case folded */
		size_t hs;

		(void)url_norm(t, b, &hs);
		h = strstr(b, "://");
		f->fold = 1;
		return pf_add(f, h ? h + 3 : b, strlen(h ? h + 3 : b));
	}
	/* #628: a bold phrase keys lowercase, asked as shown (Shadow Mode);
	** shortcut: a one-word bold is found in its asked case only */
	f->fold = !strncmp(key, "term:", 5) && strchr(t, ' ');
	if (!strncmp(key, "ticket:", 7) || !strncmp(key, "commit:", 7) ||
	    !strncmp(key, "term:", 5))
		return pf_add(f, t, strlen(t));
	if (!strncmp(key, "file:", 5))
	{
		/* path_norm only drops components: the last is in the window, in
		** the text or in a cwd field of a line of it */
		r = strrchr(t, '/');
		return pf_add(f, r ? r + 1 : t, strlen(r ? r + 1 : t));
	}
	if (!strncmp(key, "issue:", 6))
	{
		f->fold = t[0] != '#';	/* repo#N: lower case, the text any */
		f->num = f->fold ? NULL : t + 1;	/* D2/D4: an id value N is
						** #N (id_resolve) */
		return pf_add(f, t, strlen(t));
	}
	f->fold = 1;
	if (strncmp(key, "pull:", 5) || !(h = strrchr(t, '#')))
		return 0;
	/* o/r#N, or a github URL's r/pull/N or r/issues/N (url_kind) */
	for (r = h; r > t && r[-1] != '/'; r--)
		;
	return pf_add(f, r, strlen(r)) &&
	       pf_add(f, b, (size_t)snprintf(b, sizeof b, "%.*s/pull/%s",
	                                     (int)(h - r), r, h + 1)) &&
	       pf_add(f, b, (size_t)snprintf(b, sizeof b, "%.*s/issues/%s",
	                                     (int)(h - r), r, h + 1));
}

/* nd (anchored at its byte a, the text folded or not) in s[from, n): its
** start, or NULL */
static const char *
pf_find(const char *s, size_t n, size_t from, const char *nd, size_t l,
        size_t a, int fold)
{
	const char *p = s + from + a, *e, *q;
	size_t j;

	if (from > n || l > n - from)
		return NULL;
	for (e = s + n - l + a + 1; p < e && (p = memchr(p, nd[a],
	                                                  (size_t)(e - p))); p++)
	{
		for (q = p - a, j = 0; j < l && (fold && A_UP((unsigned char)q[j])
		                                 ? q[j] + 32 : q[j]) == nd[j]; j++)
			;
		if (j == l)
			return q;
	}
	return NULL;
}

/* back over blanks, quotes, backslashes and \b \f \n \r \t from s[p] */
static size_t
pf_back(const char *s, size_t p)
{
	for (;;)
		if (p && memchr(" \t\"'\\", s[p - 1], 5))
			p--;
		else if (p > 1 && s[p - 2] == '\\' && memchr("bfnrt", s[p - 1], 5))
			p -= 2;
		else
			return p;
}

/* N as an id value: back to a ':' after a word ending in id, number or
** key, any case (D2's A_IDF, D4's number:/id: lines). Or N at the start of
** a JSON string, after blanks, a quote and a ':' of its own (#326): D2
** reads a tool_result's parts, or stdout and stderr, joined, so the
** '{"number":' before it may end the string before. */
static int
pf_num(const char *s, size_t n, const char *num)
{
	static const char *const w[] = { "id", "number", "key" };
	size_t l = strlen(num), p, c, k, i = 0;
	const char *m;

	while ((m = pf_find(s, n, i, num, l, 0, 0)))
	{
		i = (size_t)(m - s) + 1;
		if ((p = pf_back(s, (size_t)(m - s))) && s[p - 1] == ':')
			for (c = pf_back(s, p - 1), k = 0; k < 3; k++)
				if (c >= strlen(w[k]) &&
				    !strncasecmp(s + c - strlen(w[k]), w[k], strlen(w[k])))
					return 1;
		/* the value ends at N: ',' '}' ']', a blank, an escape, the
		** string's end or the window's */
		if (i - 1 + l < n && !strchr(",}] \t\\\"", s[i - 1 + l]))
			continue;
		/* the colon's value a string that N begins */
		for (k = 0; k < 2 && p && s[p - 1] == ':';
		     k++, p = pf_back(s, p - 1))
		{
			for (c = p; s[c] == ' ' || s[c] == '\t'; c++)
				;
			if (s[c] == '"')
				return 1;
		}
	}
	return 0;
}

/* Text the decoder joins from bytes that are not adjacent raw: a pasted
** content's unwrap, a system notice's strip_tags, a Codex message's parts
** (cx_user). texts() and output_text join with '\n', which no key holds. */
static int
pf_junction(const char *s, size_t n)
{
	const char *p, *q, *b, *l = NULL;
	size_t i;

	if (pf_find(s, n, 0, "<pasted_content", 15, 0, 0))
		return 1;
	for (i = 0; (p = pf_find(s, n, i, "\"input_text\"", 12, 9, 0)); l = p)
	{
		if (l && !memchr(l, '\n', (size_t)(p - l)))
			return 1;	/* two parts in one line */
		i = (size_t)(p - s) + 12;
	}
	for (i = 0; (p = pf_find(s, n, i, "\"system\"", 8, 2, 0));
	     i = (size_t)(q - s))
	{
		for (b = p; b > s && b[-1] != '\n'; b--)
			;
		if (!(q = memchr(p, '\n', (size_t)(s + n - p))))
			q = s + n;
		for (; b + 1 < q && (b = memchr(b, '<', (size_t)(q - b - 1))); b++)
			if (A_LO((unsigned char)b[1]) || b[1] == '/')
				return 1;	/* a tag strip_tags may drop */
	}
	return 0;
}

/* A JSON escape that writes printable ASCII (\/,  -\u007f), after any
** run of backslashes: a nested string (a Codex call's arguments, D2's
** output) is decoded twice. */
static int
pf_escape(const char *s, size_t n)
{
	const char *p = s, *e = s + n;

	while (p < e && (p = memchr(p, '\\', (size_t)(e - p))) && ++p < e)
		if (*p == '/' || (*p == 'u' && e - p > 4 && p[1] == '0' &&
		                  p[2] == '0' && p[3] >= '2' && p[3] <= '7' &&
		                  isxdigit((unsigned char)p[4])))
			return 1;
	return 0;
}

/* s[0, n) can hold no hit of f's key */
static int
pf_none(const struct xr_pf *f, const char *s, size_t n)
{
	int k;

	for (k = 0; k < f->n; k++)
		if (pf_find(s, n, 0, f->nd[k], f->nl[k], f->at[k], f->fold))
			return 0;
	return !(f->num && pf_num(s, n, f->num)) && !pf_junction(s, n) &&
	       !pf_escape(s, n);
}

/* xr_claude_newest's windows: the bytes of the ones before added, so the
** --ref tick (budget, caps, progress) sees the whole read. */
struct xr_win
{
	int (*tick)(void *ctx, uint64_t bytes);
	void *tctx;
	uint64_t base;
};

static int
win_tick(void *ctx, uint64_t bytes)
{
	struct xr_win *w = ctx;

	return w->tick(w->tctx, w->base + bytes);
}

/* Lines [a, b) by a fresh decoder (d's sink, inode and kind) that starts
** with cwd, the one a full decode has at a (#303). */
static int
win_read(struct xr_claude *d, int fd, uint64_t a, uint64_t b,
         struct xr_win *w, char *buf, char *acc, const char *cwd)
{
	struct xr_claude *e = xr_claude_new();
	struct xr_chapters ch;
	struct xr_scan *x = w->tick == xr_scan_tick ? w->tctx : NULL;
	int rc;

	if (!e)
		return -1;
	e->codex = d->codex;
	memcpy(e->cwd, cwd, sizeof e->cwd);
	e->unit = d->unit;	/* a unit never repeats across windows */
	e->blind = a > 0;
	e->mlo = d->mlo;
	e->mhi = d->mhi;
	xr_claude_refs(e, &d->rk, d->ino, w->tick ? win_tick : NULL, w);
	if (x)
		x->hold = 1;
	rc = read_range(e, fd, a, b, 0, buf, acc);
	if (x)
		x->hold = 0, x->took = 1;
	xr_claude_end(e, d->ino, &ch);
	xr_chapters_free(&ch);
	d->halt = e->halt;
	d->unit = e->unit;
	d->too_long += e->too_long;
	xr_claude_free(e);
	w->base += b - a;
	return rc;
}

/* A window's cwd (#303): a line can only name one with a key ending "cwd"
** or "irectory", or one written with an escape (a superset, raw). */
static int
cwd_maybe(const char *s, size_t n)
{
	size_t i;

	for (i = 0; i < n; i++)
		if ((s[i] == '"' && ((i >= 3 && !memcmp(s + i - 3, "cwd", 3)) ||
		                     (i >= 8 && !memcmp(s + i - 8, "irectory", 8)))) ||
		    (s[i] == '\\' && n - i > 4 && !memcmp(s + i + 1, "u00", 3) &&
		     s[i + 4] >= '4' && s[i + 4] <= '7'))
			return 1;
	return 0;
}

static int
cwd_halt(void *ctx, uint64_t bytes)
{
	(void)ctx;
	(void)bytes;
	return 1;
}

/* The line at a (up to b) decoded alone, as the full read decodes it (a
** decoder with no refs, stopped after it): 1 it names a cwd, copied to cwd;
** 0 not; -1 a read error. */
static int
cwd_line(const struct xr_claude *d, int fd, uint64_t a, uint64_t b,
         char *buf, char *acc, char *cwd)
{
	struct xr_claude *e = xr_claude_new();
	int rc;

	if (!e)
		return -1;
	e->codex = d->codex;
	e->tick = cwd_halt;
	if ((rc = read_range(e, fd, a, b, 0, buf, acc)) == 0 && e->cwd[0])
	{
		memcpy(cwd, e->cwd, sizeof e->cwd);
		rc = 1;
	}
	xr_claude_free(e);
	return rc < 0 ? -1 : rc;
}

/* The last line of [lo, hi) that names a cwd, read backwards a chunk at a
** time (sb), hi a line start or the head's end: 1 with *at its start, 0
** none (or the tick stopped it), -1 a read error. */
static int
cwd_back(struct xr_claude *d, int fd, uint64_t lo, uint64_t hi,
         struct xr_win *w, char *sb, char *buf, char *acc, uint64_t *at,
         char *cwd)
{
	uint64_t be = hi, le = 0;	/* le: a line longer than a chunk ends */

	while (be > lo)
	{
		uint64_t bs = be - lo > xr_lim.chunk ? be - xr_lim.chunk : lo;
		size_t n = (size_t)(be - bs), f = 0, e, j;
		ssize_t got;
		int k;

		if (w->tick && (d->halt = w->tick(w->tctx, w->base)))
			return 0;
		while ((got = pread(fd, sb, n, (off_t)bs)) < 0 && errno == EINTR)
			;
		if (got != (ssize_t)n)
			return got < 0 ? -1 : 0;	/* shrank */
		if (le)	/* that line starts past the block's last '\n' (or lo) */
		{
			for (j = n; j > 0 && sb[j - 1] != '\n'; j--)
				;
			if (!j && bs > lo)
			{
				be = bs;
				continue;
			}
			if ((k = cwd_line(d, fd, bs + j, le, buf, acc, cwd)))
				return k < 0 ? k : (*at = bs + j, 1);
			le = 0;
			be = bs + j;
			continue;
		}
		if (bs > lo)	/* the block's first line start */
		{
			for (f = 0; f < n && sb[f] != '\n'; f++)
				;
			if (++f >= n)	/* the line ending at be starts before bs */
			{
				le = be;
				be = bs;
				continue;
			}
		}
		for (e = n; e > f; e = j)
		{
			for (j = e - 1; j > f && sb[j - 1] != '\n'; j--)
				;
			if (!cwd_maybe(sb + j, e - j))
				continue;
			/* a block may hold thousands of these, each decoded alone */
			if (w->tick && (d->halt = w->tick(w->tctx, w->base)))
				return 0;
			if ((k = cwd_line(d, fd, bs + j, bs + e, buf, acc, cwd)))
				return k < 0 ? k : (*at = bs + j, 1);
		}
		be = bs + f;
	}
	return 0;
}

/* Lines [a, b) not decoded when f says they cannot hold the key (#293): 1,
** their ticks and lines_too_long as read_range gives them; 0 to decode them
** (a hit possible, or a short read: read_range's to report). buf holds b - a. */
static int
win_skip(struct xr_claude *d, const struct xr_pf *f, int fd, uint64_t a,
         uint64_t b, struct xr_win *w, char *buf)
{
	size_t n = (size_t)(b - a), got = 0, i = 0;
	const char *nl;

	while (got < n)
	{
		ssize_t r = pread(fd, buf + got, n - got, (off_t)(a + got));

		if (r < 0 && errno == EINTR)
			continue;
		if (r <= 0)
			return 0;
		got += (size_t)r;
	}
	if (!pf_none(f, buf, n))
		return 0;
	xr_skipped++;
	while ((nl = memchr(buf + i, '\n', n - i)))
	{
		if ((size_t)(nl - (buf + i)) > xr_lim.line)
			d->too_long++;
		i = (size_t)(nl - buf) + 1;
		if ((d->halt = w->tick(w->tctx, w->base + i)))
			break;
	}
	w->base += n;
	return 1;
}

static int sr_pread(int fd, char *buf, size_t len, uint64_t off);

/* #301: --ref (its scan's tick) reads past the range, the middle too: from
** the head's end to the tail's first line, where no --json reads, so a hit
** on a line there has no chapter (ch_anchor). 1 so (mlo, mhi set). */
static int
ref_whole(struct xr_claude *d, int fd, uint64_t size, char *buf)
{
	if (d->tick != xr_scan_tick || size <= xr_lim.head + xr_lim.tail)
		return 0;
	if (line_start(fd, size - xr_lim.tail, size, buf, &d->mhi) <= 0)
		d->mhi = size;	/* no line starts in the tail: all middle */
	d->mlo = xr_lim.head;
	return 1;
}

/* --full's: the head and the tail by d as --json reads them (its chapters,
** cwd and calls), then the middle between by a fresh decoder (win_read),
** last, so the 1 GiB and 10 s caps cut only the middle and the newest
** turns are always read (#387); the tick sees the bytes read so far: the
** head's up to its cut, then the tail's from mhi (base wraps: its ticks
** count from size - tail, plus the head's 16 MiB, and start at mhi). */
static int
read_whole(struct xr_claude *d, int fd, uint64_t size, char *buf, char *acc)
{
	struct xr_win w = { d->tick, d->tctx, 0 };
	char cwd[sizeof d->cwd];
	uint64_t cut;
	int rc = read_range(d, fd, 0, xr_lim.head, 0, buf, acc);

	if (rc || d->halt)
		return rc;
	cut = d->next;	/* the line the head's end cuts on */
	memcpy(cwd, d->cwd, sizeof cwd);	/* the middle's cwd at its start */
	w.base = cut + (size - xr_lim.tail) - xr_lim.head - d->mhi;
	d->tick = win_tick;
	d->tctx = &w;
	rc = read_range(d, fd, size - xr_lim.tail, size, 1, buf, acc);
	d->tick = w.tick;
	d->tctx = w.tctx;
	if (rc || d->halt)
		return rc;
	w.base = cut + (size - d->mhi);
	return win_read(d, fd, cut, d->mhi, &w, buf, acc, cwd);
}

int
xr_claude_newest(struct xr_claude *d, int fd, uint64_t size, int *capped)
{
	/* a window of whole lines starts in its chunk and ends in the next */
	char *buf = malloc(2 * XR_CHUNK), *acc = malloc(XR_LINE_MAX + 1);
	char *sb = malloc(XR_CHUNK), cwd[sizeof d->cwd] = "";
	uint64_t r[2][2], cat = 0;
	struct xr_win w;
	struct xr_pf f;
	int nr = 1, i, k, rc = buf && acc && sb ? 0 : -1, known = 0;
	/* --ref's scan: only its key's hits count (sc_hit) */
	const char *key = d->tick == xr_scan_tick ?
	                  ((const struct xr_scan *)d->tctx)->key : NULL;
	int fb = key && pf_build(&f, key), pf = !xr_noskip && fb;
	int fk = fb && !strncmp(key, "file:", 5);
	struct xr_scan *x = key ? d->tctx : NULL;

	if (x && !x->took)
		x->hold = 1;	/* the scan's first window */
	w.tick = d->tick;
	w.tctx = d->tctx;
	w.base = 0;
	d->halt = 0;
	r[0][0] = 0;
	r[0][1] = size;
	if (size > xr_lim.head + xr_lim.tail)
	{
		/* the tail first, then the head (3.8's range); the head's last
		** window ends at its end, and read_range leaves the line it
		** cuts there, as xr_claude_read does (#303). --ref's: the head
		** and the middle up to the tail's first line (#301) */
		*capped = rc || !ref_whole(d, fd, size, buf);
		r[0][0] = size - xr_lim.tail;
		r[1][0] = 0;
		r[1][1] = *capped ? xr_lim.head : d->mhi;
		nr = 2;
	}
	else
		*capped = 0;
	for (i = 0; i < nr && rc == 0 && !d->halt; i++)
	{
		uint64_t lo = 0, b = r[i][1], s, a;

		if (i && b > xr_lim.head)
			known = 0;	/* #301: the tail's cwd walk skipped the middle */
		/* the range starts at its first line (the tail: past its cut) */
		if ((k = line_start(fd, r[i][0], b, buf, &lo)) <= 0)
			lo = b, rc = k;
		for (s = b; s > lo && rc == 0 && !d->halt;)
		{
			uint64_t t = s;

			/* the tick between windows too: a long line is all skip */
			if (w.tick && (d->halt = w.tick(w.tctx, w.base)))
				break;
			s = s - lo > xr_lim.chunk ? s - xr_lim.chunk : lo;
			/* [t, b) has no line start: the window's is in [s, t) */
			if ((k = line_start(fd, s, t, buf, &a)) < 0)
			{
				rc = -1;
				break;
			}
			if (!k)
				continue;
			/* before the cwd search: a skipped window needs none */
			if (pf && b - a <= 2 * XR_CHUNK &&
			    win_skip(d, &f, fd, a, b, &w, buf))
			{
				if (x)
					x->hold = 0, x->took = 1;
				b = a;
				continue;
			}
			/* the cwd at a: the last line before it that names one, in
			** this range, then the head; kept while that line is older
			** than the window (a only falls). Only lines XR_CWD_BACK
			** before a count (#333): a far cwd line spent the light
			** budget before a window was read. known 2: none, and none
			** in [cat, a) either, so only below cat is walked */
			if (known != 1 || cat >= a)
			{
				uint64_t fl = lo, hi = known == 2 && cat < a ? cat : a;

				if (a - lo > xr_lim.cwd &&
				    line_start(fd, a - xr_lim.cwd, a, buf, &fl) <= 0)
					fl = a;	/* one line longer than that: no walk */
				if (x && !x->took)
					x->hold = 2;
				k = fl < hi ? cwd_back(d, fd, fl, hi, &w, sb, buf, acc,
				                       &cat, cwd) : 0;
				if (!k && !d->halt && !i && nr == 2 && fl == lo && hi)
					k = cwd_back(d, fd, 0, xr_lim.head, &w, sb, buf, acc,
					             &cat, cwd), fl = 0;	/* cat 0: walked */
				if (x && x->hold == 2)
				{
					x->hold = 1;
					/* the budget cut the walk: the window is read with no
					** cwd, and none ruled out (cat at a) */
					if (d->halt && !x->stop)
						d->halt = 0, k = 0, fl = hi;
				}
				if (k < 0)
					rc = -1;
				if (k <= 0)
					cat = fl < hi ? fl : hi, cwd[0] = '\0';
				if (k < 0 || d->halt)
					break;
				/* no cwd within the cap, the range's start not reached: a
				** relative path here may be the key's, not counted
				** (LOW-X28); the same test, prefilter on or off */
				if (!k && fk && cat > lo && !*capped &&
				    (b - a > 2 * XR_CHUNK ||
				     sr_pread(fd, buf, (size_t)(b - a), a) ||
				     !pf_none(&f, buf, (size_t)(b - a))))
					*capped = 1;
				known = k > 0 ? 1 : 2;
			}
			if ((rc = win_read(d, fd, a, b, &w, buf, acc, cwd)) >= 0)
				b = a;
		}
	}
	if (rc == 1)	/* shrank: what was read stands */
	{
		*capped = 1;
		rc = 0;
	}
	if (x)
		x->hold = 0;
	free(buf);
	free(acc);
	free(sb);
	return rc;
}

void
xr_claude_refs(struct xr_claude *d, const struct xr_sink *k, uint64_t ino,
               int (*tick)(void *ctx, uint64_t bytes), void *tctx)
{
	d->rk = *k;
	d->ino = ino;
	d->tick = tick;
	d->tctx = tctx;
}

uint64_t
xr_claude_too_long(const struct xr_claude *d)
{
	return d->too_long;
}

int
xr_claude_tail(struct xr_claude *d, int fd, uint64_t from, uint64_t to)
{
	char *buf = malloc(XR_CHUNK), *acc = malloc(XR_LINE_MAX + 1);
	int rc = -1;

	d->halt = 0;
	d->next = from;
	if (buf && acc)
		rc = from < to ? read_range(d, fd, from, to, 0, buf, acc) : 0;
	free(buf);
	free(acc);
	return rc;
}

int
xr_claude_window(struct xr_claude *d, int fd, uint64_t size, uint64_t win)
{
	char *buf = malloc(XR_CHUNK), *acc = malloc(XR_LINE_MAX + 1);
	int rc = -1;

	if (buf && acc)
		rc = read_range(d, fd, size > win ? size - win : 0, size, 1, buf,
		                acc);
	free(buf);
	free(acc);
	return rc;
}

uint64_t
xr_claude_next(const struct xr_claude *d)
{
	return d->next;
}

/* ---- --chapter's seek (#300; #293 design 5) -------------------------------- */

#define SEEK_STEPS     8	/* windows of context before the whole read */

struct xr_seek
{
	struct xr_claude *d;
	uint64_t off;		/* the anchor's line */
};

/* After each line: stop once the wanted chapter is over (the next one began)
** or the anchor's line went by without it; late, once none of its calls is
** open. */
static int
seek_tick(void *ctx, uint64_t bytes)
{
	struct xr_seek *s = ctx;
	struct xr_claude *d = s->d;
	struct xr_entries *e = d->want;
	int k;

	(void)bytes;
	if (e->failed || (d->late && e->truncated))	/* no entry can follow */
		return 1;
	if (!d->late)
		return e->hit ? d->ch.total > e->ord + 1 : d->off >= s->off;
	for (k = 0; k < d->npend; k++)
		if (d->pend[k].ord == (long long)e->ord)
			return 0;
	return 1;
}

/* A line that may hold a result of a call of the wanted chapter still open:
** its id raw, or an escape that could write it; any line while an id has no
** raw form to look for (a long one's key, or bytes JSON escapes). */
static int
late_line(const struct xr_claude *d, const char *s, size_t n)
{
	int k;

	for (k = 0; k < d->npend; k++)
	{
		const char *id = d->pend[k].id;
		size_t l = strlen(id), j;

		if (d->pend[k].ord != (long long)d->want->ord)
			continue;
		for (j = 0; j < l && id[j] >= ' ' && id[j] != 0x7f && id[j] != '"' &&
		            id[j] != '\\'; j++)
			;
		if (j < l || !l || pf_find(s, n, 0, id, l, l - 1, 0))
			return 1;
	}
	return pf_escape(s, n);
}

/* The lines from `from` on (a line start of the head, or of the tail from
** its first line; the head's end for the tail's first) as xr_claude_read
** gives them. */
uint64_t xr_seek_bytes;

static int
seek_read(struct xr_claude *d, int fd, uint64_t size, uint64_t from,
          char *buf, char *acc)
{
	int rc;

	/* #874: --perf's bytes: the range asked, summed over every pass */
	xr_seek_bytes += size <= xr_lim.head + xr_lim.tail || from > xr_lim.head
	                 ? size - from
	                 : xr_lim.head - from + xr_lim.tail;

	if (size <= xr_lim.head + xr_lim.tail || from > xr_lim.head)
		return read_range(d, fd, from, size, 0, buf, acc);
	if ((rc = read_range(d, fd, from, xr_lim.head, 0, buf, acc)) || d->halt)
		return rc;
	return read_range(d, fd, size - xr_lim.tail, size, 1, buf, acc);
}

/* *at: the first line start `back` bytes of the read before off, off a line
** start of it (past the tail's start, on into the head by what is left).
** 0, -1 a read error. */
static int
seek_ctx(int fd, uint64_t size, uint64_t off, uint64_t back, char *buf,
         uint64_t *at)
{
	uint64_t w = off > back ? off - back : 0, end = off + 1;
	uint64_t t = size - xr_lim.tail;
	int k;

	if (size > xr_lim.head + xr_lim.tail && off > xr_lim.head && w < t)
	{
		w = xr_lim.head > t - w ? xr_lim.head - (t - w) : 0;
		end = xr_lim.head;
	}
	if ((k = line_start(fd, w, end, buf, at)) < 0)
		return -1;
	if (!k)		/* none in the head's last bytes: the tail's first */
		*at = xr_lim.head;
	return 0;
}

static void
ent_reset(struct xr_entries *e)
{
	const char *a = e->anchor;
	size_t cap = e->cap;

	xr_entries_free(e);
	memset(e, 0, sizeof *e);
	e->anchor = a;
	e->cap = cap;
}

int
xr_chapter_seek(int fd, const struct stat *st, int codex,
                struct xr_entries *e, struct xr_chapters *out)
{
	uint64_t size = (uint64_t)st->st_size, ino = (uint64_t)st->st_ino;
	uint64_t off, at, prev = UINT64_MAX;
	unsigned long long ai = 0, ao = 0;
	char canon[48], c = '\n', *buf, *acc;
	struct xr_chapter *x;
	struct xr_seek s;
	ssize_t got;
	int k, rc = 0, done = 0;

	memset(out, 0, sizeof *out);
	xr_seek_bytes = 0;
	/* 1: stale is gone, as the whole read finds it: not this file's
	** anchor as ch_anchors writes it, past its end, outside the range, or
	** not a line start */
	if (sscanf(e->anchor, "f%llx:%llu", &ai, &ao) != 2 ||
	    snprintf(canon, sizeof canon, "f%llx:%llu", ai, ao) >= 48 ||
	    strcmp(canon, e->anchor) || ai != ino || ao >= size)
		return 1;
	off = ao;
	if (size > xr_lim.head + xr_lim.tail && off >= xr_lim.head &&
	    off < size - xr_lim.tail)
		return 1;
	while (off && (got = pread(fd, &c, 1, (off_t)(off - 1))) != 1)
		if (got == 0 || errno != EINTR)
			return got < 0 ? -1 : 0;
	if (off && c != '\n')
		return 1;
	buf = malloc(XR_CHUNK);
	acc = malloc(XR_LINE_MAX + 1);
	if (!buf || !acc)
		rc = -1;
	/* 2, 3: from a window before off by a fresh decoder, through the
	** chapter; further back while its bounds rest on a guess */
	for (k = 1; rc == 0 && !done && k <= SEEK_STEPS; k++)
	{
		struct xr_claude *d;
		int r;

		if (seek_ctx(fd, size, off, (uint64_t)k * xr_lim.chunk, buf, &at))
		{
			rc = -1;
			break;
		}
		if (at == prev)	/* still inside one long line */
			continue;
		prev = at;
		ent_reset(e);
		if (!(d = xr_claude_new()))
		{
			rc = -1;
			break;
		}
		d->codex = codex;
		d->blind = at > 0;
		xr_claude_entries(d, e, ino);
		s.d = d;
		s.off = off;
		d->tick = seek_tick;
		d->tctx = &s;
		r = seek_read(d, fd, size, at, buf, acc);
		if (r < 0 || e->failed)
			rc = -1;
		/* no chapter at off is sure unless it may have merged into the
		** decode's first chapter, or is that chapter */
		else if (r == 0 && !e->guess &&
		         (e->hit || !(d->blind && (x = ch_ord(&d->ch, 0)) &&
		                      (x->offset == off || (d->ch.total == 1 &&
		                                            d->lead && x->partial)))))
		{
			/* 4: the late results of its calls still open */
			d->late = 1;
			if (e->hit && d->halt && !seek_tick(&s, 0))
			{
				d->halt = 0;
				r = seek_read(d, fd, size, d->next, buf, acc);
			}
			if (r < 0 || e->failed)
				rc = -1;
			else if (r == 0)
			{
				xr_claude_end(d, ino, out);	/* 5 */
				done = 1;
			}
		}
		xr_claude_free(d);
		if (r == 1)	/* shrank: the whole read's to tell */
			break;
	}
	free(buf);
	free(acc);
	if (!done)
		ent_reset(e);
	return rc < 0 ? -1 : done;
}

/* ---- shell ring ------------------------------------------------------------ */

long long
xr_ring_walk(const unsigned char *buf, size_t bl, uint64_t first,
             uint32_t count, void (*fn)(void *ctx, const struct xr_rec *x),
             void *ctx)
{
	size_t off = 0;
	uint32_t got = 0;

	while (off + 8 <= bl && got < count)
	{
		size_t l = (size_t)buf[off] | (size_t)buf[off + 1] << 8;
		struct xr_rec x;

		if (l > bl - off - 8)
			return -1;
		x.seq = first + got;
		x.kind = buf[off + 2];
		x.flags = buf[off + 3];
		x.t = (uint32_t)buf[off + 4] | (uint32_t)buf[off + 5] << 8 |
		      (uint32_t)buf[off + 6] << 16 | (uint32_t)buf[off + 7] << 24;
		x.text = (const char *)buf + off + 8;
		x.len = l;
		fn(ctx, &x);
		got++;
		off += 8 + l;
	}
	return off == bl && got == count ? (long long)off : -1;
}

/* D;<n>'s exit status. Record text is not NUL-terminated: copy first. */
static long
mark_exit(const struct xr_rec *x)
{
	char eb[24];
	size_t el = x->len - 2 < sizeof eb - 1 ? x->len - 2 : sizeof eb - 1;

	memcpy(eb, x->text + 2, el);
	eb[el] = '\0';
	return strtol(eb, NULL, 10);
}

enum { S_NONE, S_PROMPT, S_INPUT, S_OUTPUT };

/* A B or C inside the open C..D: that block is an orphan (7.3), so the
** chapter pushed at its C goes again, as a forged C never gets one. */
static void
sh_orphan(struct xr_shell *s)
{
	if (s->st == S_OUTPUT && s->ord >= 0 &&
	    (uint64_t)s->ord + 1 == s->out->total && s->out->n)
	{
		s->out->n--;
		s->out->total--;
		s->npaired--;
	}
	s->st = S_NONE;
	s->ord = -1;
}

void
xr_shell_begin(struct xr_shell *s, struct xr_chapters *out)
{
	memset(s, 0, sizeof *s);
	memset(out, 0, sizeof *out);
	s->out = out;
	s->st = S_NONE;
	s->ord = -1;
}

static void
sh_feed(struct xr_shell *s, const struct xr_rec *x)
{
	char m;

	if (x->kind == RING_K_GAP)
	{
		s->st = S_NONE;	/* capture lost or paused: the block is gone */
		return;
	}
	if (x->kind == RING_K_PROMPT && s->st == S_PROMPT && !s->havep)
	{
		s->aseq = x->seq;
		s->at = x->t;
		s->havep = 1;
		return;
	}
	if (x->kind == RING_K_INPUT && s->st == S_INPUT)
	{
		size_t l = x->len;

		if (s->cl && !(x->flags & RING_F_CONT) && s->cl < XR_CMD_MAX)
			s->cmd[s->cl++] = '\n';
		if (l > XR_CMD_MAX - s->cl)
			l = XR_CMD_MAX - s->cl;
		memcpy(s->cmd + s->cl, x->text, l);
		s->cl += l;
		return;
	}
	if (x->kind != RING_K_MARK || !x->len ||
	    (x->len > 1 && x->text[1] != ';'))
		return;
	m = x->text[0];
	if (m == 'A')
	{
		if (x->len > 1)
			return;	/* A;k: a secondary prompt */
		s->alt = (x->flags & RING_F_ALT) != 0;
		if (s->st == S_PROMPT)
			return;	/* a redraw before B */
		s->st = S_PROMPT;
		s->aseq = x->seq;
		s->at = x->t;
		s->havep = 0;
		s->ord = -1;
	}
	else if (m == 'B')
	{
		if (s->st == S_PROMPT)
		{
			s->st = S_INPUT;
			s->cl = 0;
		}
		else
			sh_orphan(s);	/* B outside A..B: an orphan */
	}
	else if (m == 'C')
	{
		const char *c = x->len > 2 ? x->text + 2 : s->cmd;
		size_t l = x->len > 2 ? x->len - 2 : s->cl;
		struct xr_chapter *ch;

		if (s->st != S_INPUT)
		{
			sh_orphan(s);	/* C without B */
			return;
		}
		if (!(x->flags & RING_F_INPUT))
		{
			/* no client input between B and C: forged by output
			** (7.3, QA677 F4), an orphan */
			s->st = S_NONE;
			return;
		}
		if (x->len > 2 && blank(c, l))
		{
			c = s->cmd;
			l = s->cl;
		}
		s->st = S_OUTPUT;
		if (blank(c, l) || !(ch = ch_push(s->out)))
			return;	/* an empty command is an orphan */
		s->ord = (long long)s->out->total - 1;
		ch->offset = s->aseq;
		ch->at = s->at;
		ch->kind = "command";
		snprintf(ch->anchor, sizeof ch->anchor, "s%llu",
		         (unsigned long long)s->aseq);
		xr_title(c, l, ch->title, sizeof ch->title);
		s->npaired++;
		/* --chapter: the block's command (B..C) is its tool entry */
		if (ent_hit(s->want, ch->anchor, (uint64_t)s->ord))
			ent_put(s->want, "tool", NULL, c, l, XR_TEXT_CAP, 0);
	}
	else if (m == 'D')
	{
		struct xr_chapter *ch;

		if (s->st == S_OUTPUT && s->ord >= 0 &&
		    (ch = ch_ord(s->out, (uint64_t)s->ord)) &&
		    (x->flags & RING_F_EXIT) && x->len > 2 && mark_exit(x) != 0)
			ch->error = 1;
		s->st = S_NONE;
		s->ord = -1;
	}
}

static void sh_refs_pre(struct xr_shell *s, const struct xr_rec *x);
static void sh_refs_post(struct xr_shell *s, const struct xr_rec *x);

/* --chapter: the wanted block's output entry, once (its C..D rows, the
** error its D gave). */
static void
sh_ent_close(struct xr_shell *s)
{
	struct xr_entries *e = s->want;
	const struct xr_chapter *c;

	if (!e || !e->hit || e->done)
		return;
	e->done = 1;
	c = ch_ord(s->out, e->ord);
	ent_put(e, "output", NULL, e->out, e->ol, XR_OUTPUT_CAP, c && c->error);
}

/* --chapter: the wanted block's output rows while it is open, joined at
** soft wraps, kept to 4 bytes a scalar of the clip (3.5); closed by the
** first record after it. */
static void
sh_ent(struct xr_shell *s, const struct xr_rec *x)
{
	struct xr_entries *e = s->want;
	size_t room, l;

	if (!e->hit || e->done)
		return;
	if (s->st != S_OUTPUT || s->ord < 0 || (uint64_t)s->ord != e->ord)
	{
		sh_ent_close(s);
		return;
	}
	if (x->kind != RING_K_OUTPUT)
		return;
	if (!e->out && !(e->out = malloc(XR_OUTPUT_CAP * 4)))
	{
		e->failed = 1;
		return;
	}
	room = XR_OUTPUT_CAP * 4 - e->ol;
	if (e->ol && room && !(x->flags & RING_F_CONT))
	{
		e->out[e->ol++] = '\n';
		room--;
	}
	l = x->len < room ? x->len : room;
	memcpy(e->out + e->ol, x->text, l);
	e->ol += l;
}

void
xr_shell_feed(struct xr_shell *s, const struct xr_rec *x)
{
	if (s->refs)
		sh_refs_pre(s, x);
	sh_feed(s, x);
	if (s->refs)
		sh_refs_post(s, x);
	if (s->want)
		sh_ent(s, x);
}

/* ---- shell: refs (7.3) ----------------------------------------------------- */

struct xr_shref
{
	struct xr_sink k;
	char *cwd;
	uint64_t unit;		/* the block: bumped at a primary A and a gap */
	/* the open logical line: rows joined through RING_F_CONT */
	char *l;
	size_t ll;
	uint64_t lseq;
	uint32_t lt;
	int lkind, open;
	/* the paired block's output (<= XR_D2_MAX) and its lines */
	char *ob;
	size_t obl;
	int over;
	size_t *opos;
	uint64_t *oseq;
	size_t on, ocap;
	char cmd[XR_CMD_MAX + 1];
	size_t cl;
	uint64_t cseq;
	char chapter[32];
	/* the newest block's first prompt row, for the screen's rows */
	char prompt[256];
	size_t pl;
	int screen;		/* past xr_shell_screen */
};

int
xr_shell_refs(struct xr_shell *s, const struct xr_sink *k, const char *cwd)
{
	struct xr_shref *r = calloc(1, sizeof *r);

	if (!r || !(r->l = malloc(XR_SH_LINE + 1)) ||
	    !(r->ob = malloc(XR_D2_MAX + 1)) ||
	    !(r->cwd = strdup(cwd && cwd[0] == '/' ? cwd : "")))
	{
		if (r)
		{
			free(r->l);
			free(r->ob);
		}
		free(r);
		return -1;
	}
	r->k = *k;
	s->refs = r;
	return 0;
}

static void
sh_block_reset(struct xr_shref *r)
{
	r->obl = r->on = 0;
	r->over = 0;
	r->cl = 0;
	r->chapter[0] = '\0';
}

/* The open line out: its mentions in code, and a paired block's output
** row into the block buffer. */
static void
sh_flush(struct xr_shell *s)
{
	struct xr_shref *r = s->refs;
	struct remit m;
	int inblock = s->st == S_OUTPUT && s->ord >= 0;

	if (!r->open)
		return;
	r->open = 0;
	r->l[r->ll] = '\0';
	memset(&m, 0, sizeof m);
	m.k = &r->k;
	m.cwd = r->cwd[0] ? r->cwd : NULL;
	m.off = m.row = r->lseq;
	m.at = r->lt;
	m.unit = r->unit;
	m.left = XR_SPANS;	/* 3.8: per logical line */
	/* shortcut: a mention's chapter is its block's for output rows of a
	** paired block, else null */
	m.chapter = inblock && r->lkind == RING_K_OUTPUT && r->chapter[0]
	            ? r->chapter : NULL;
	rm_scan(&m, r->l, r->ll, XR_CODE);
	free(m.cov);
	if (!inblock || r->lkind != RING_K_OUTPUT || r->over)
		return;
	if (r->obl + r->ll + 1 > XR_D2_MAX)
	{
		r->over = 1;	/* past 256 KB: what is kept stands, D2 off */
		return;
	}
	if (r->on == r->ocap)
	{
		size_t nc = r->ocap ? r->ocap * 2 : 64;
		size_t *np = realloc(r->opos, nc * sizeof *np);
		uint64_t *ns;

		if (np)
			r->opos = np;
		if (!np || !(ns = realloc(r->oseq, nc * sizeof *ns)))
		{
			r->over = 1;
			return;
		}
		r->oseq = ns;
		r->ocap = nc;
	}
	r->opos[r->on] = r->obl;
	r->oseq[r->on++] = r->lseq;
	memcpy(r->ob + r->obl, r->l, r->ll);
	r->obl += r->ll;
	r->ob[r->obl++] = '\n';
}

/* A row record joins the open line (RING_F_CONT) or starts one. */
static void
sh_row(struct xr_shell *s, const struct xr_rec *x)
{
	struct xr_shref *r = s->refs;
	size_t l = x->len;

	if (!(x->flags & RING_F_CONT) || !r->open || r->ll + l > XR_SH_LINE)
	{
		sh_flush(s);	/* shortcut: a row past the 64 KiB line starts the
				** next, it is not split */
		r->open = 1;
		r->ll = 0;
		r->lseq = x->seq;
		r->lt = x->t;
		r->lkind = x->kind;
	}
	if (l > XR_SH_LINE - r->ll)
		l = u8_cut(x->text, XR_SH_LINE - r->ll);
	memcpy(r->l + r->ll, x->text, l);
	r->ll += l;
}

/* D on a paired block: its definitions (v2.1 4.2-4.3 over 7.3's block). */
static void
sh_defs(struct xr_shell *s, const struct xr_rec *x)
{
	struct xr_shref *r = s->refs;
	struct dsrc ds;
	struct remit o, c;
	int ex = (x->flags & RING_F_EXIT) && x->len > 2;

	if (!r->cl || blank(r->cmd, r->cl))
		return;
	r->ob[r->obl] = '\0';
	r->cmd[r->cl] = '\0';
	memset(&ds, 0, sizeof ds);
	ds.out = r->ob;
	ds.ol = r->obl;
	ds.cmd = r->cmd;
	ds.cl = r->cl;
	ds.bash = 1;
	ds.failed = ex && mark_exit(x) != 0;
	ds.noexit = !(x->flags & RING_F_EXIT);
	ds.d2ok = !r->over;
	ds.cwd = r->cwd[0] ? r->cwd : NULL;
	memset(&o, 0, sizeof o);
	o.k = &r->k;
	o.cwd = ds.cwd;
	o.at = s->at;
	o.chapter = r->chapter[0] ? r->chapter : NULL;
	o.unit = r->unit;
	o.left = XR_SPANS;
	o.lpos = r->opos;
	o.lseq = r->oseq;
	o.nl = r->on;
	c = o;
	c.nl = 0;
	c.off = c.row = r->cseq;
	/* the code spans the rows already counted, for the anchors' one mention */
	o.text = ds.out;
	(void)grammar(ds.out, ds.ol, XR_CODE, R_CODE, ds.cwd, cov_span, &o);
	c.text = ds.cmd;
	(void)grammar(ds.cmd, ds.cl, XR_CODE, R_CODE, ds.cwd, cov_span, &c);
	defs_emit(&ds, &o, &c);
	free(o.cov);
	free(c.cov);
}

/* t[0..n) inside the block's command. shortcut: a row past 256 bytes is
** never looked up (it starts a unit as before), so the cost stays at most
** 4096 x 256 compares a row */
static int
sh_in_cmd(const struct xr_shref *r, const char *t, size_t n)
{
	size_t i;

	if (n > sizeof r->prompt)
		return 0;
	for (i = 0; i + n <= r->cl; i++)
		if (!memcmp(r->cmd + i, t, n))
			return 1;
	return 0;
}

/* Before the state machine: rows to lines, marks and gaps flush; after it
** (post), the block's bookkeeping. */
static void
sh_refs_pre(struct xr_shell *s, const struct xr_rec *x)
{
	struct xr_shref *r = s->refs;

	/* shortcut: a prompt past 255 bytes is not kept, so the screen's rows
	** after it stay in one unit (a count that can only be lower) */
	if (x->kind == RING_K_PROMPT && s->st == S_PROMPT && !s->havep)
	{
		if ((r->pl = x->len < sizeof r->prompt ? x->len : 0))
			memcpy(r->prompt, x->text, r->pl);
	}
	/* a screen row has no marks: one that starts with the prompt is the
	** next block's, as its A would make it, unless the block's command
	** holds the whole row (echo 'zp% x': its output, QA 1.58.0 LOW-V7) */
	if (r->screen && r->pl && !(x->flags & RING_F_CONT) && x->len >= r->pl &&
	    !memcmp(x->text, r->prompt, r->pl) &&
	    (x->len == r->pl || x->text[r->pl] == ' ') &&
	    !sh_in_cmd(r, x->text, x->len))
	{
		sh_flush(s);
		r->unit++;
		/* this row's command, for the rows after it */
		r->cl = x->len > r->pl ? x->len - r->pl - 1 : 0;
		if (r->cl > XR_CMD_MAX)
			r->cl = u8_cut(x->text + r->pl + 1, XR_CMD_MAX);
		memcpy(r->cmd, x->text + r->pl + (r->cl != 0), r->cl);
	}
	if (x->kind == RING_K_PROMPT || x->kind == RING_K_INPUT ||
	    x->kind == RING_K_OUTPUT)
	{
		sh_row(s, x);
		return;
	}
	sh_flush(s);
	if (x->kind == RING_K_GAP)
	{
		r->unit++;
		sh_block_reset(r);
	}
	else if (x->kind == RING_K_MARK && x->len == 1 && x->text[0] == 'A' &&
	         s->st != S_PROMPT)
	{
		r->unit++;	/* a new primary prompt, not a redraw */
		sh_block_reset(r);
	}
	else if (x->kind == RING_K_MARK && x->len && x->text[0] == 'D' &&
	         (x->len == 1 || x->text[1] == ';') && s->st == S_OUTPUT &&
	         s->ord >= 0)
		sh_defs(s, x);
}

static void
sh_refs_post(struct xr_shell *s, const struct xr_rec *x)
{
	struct xr_shref *r = s->refs;

	if (x->kind != RING_K_MARK || !x->len)
		return;
	if (x->text[0] == 'C' && s->st == S_OUTPUT && s->ord >= 0)
	{
		const char *c = x->len > 2 ? x->text + 2 : s->cmd;
		size_t l = x->len > 2 ? x->len - 2 : s->cl;

		if (x->len > 2 && blank(c, l))
		{
			c = s->cmd;
			l = s->cl;
		}
		if (l > XR_CMD_MAX)
			l = u8_cut(c, XR_CMD_MAX);
		memcpy(r->cmd, c, l);
		r->cl = l;
		r->cseq = x->seq;
		r->obl = r->on = 0;
		r->over = 0;
		snprintf(r->chapter, sizeof r->chapter, "s%llu",
		         (unsigned long long)s->aseq);
	}
	else if (s->st == S_NONE)
		sh_block_reset(r);	/* an orphan, a forged C, a D: nothing held */
}

void
xr_shell_screen(struct xr_shell *s)
{
	if (s->refs)
	{
		sh_flush(s);	/* the ring's last line, in its own block */
		s->refs->screen = 1;
		if (s->st != S_OUTPUT || s->ord < 0)
			s->refs->cl = 0;	/* only an open block's command
						** holds its rows on screen */
	}
	s->st = S_NONE;
	s->ord = -1;
}

void
xr_shell_end(struct xr_shell *s)
{
	struct xr_shref *r = s->refs;

	sh_ent_close(s);	/* a block still open at the read's end */
	if (!r)
		return;
	sh_flush(s);
	free(r->l);
	free(r->ob);
	free(r->opos);
	free(r->oseq);
	free(r->cwd);
	free(r);
	s->refs = NULL;
}

void
xr_shell_chapters(const struct xr_rec *r, size_t n, struct xr_chapters *out,
                  int *paired, int *alt)
{
	struct xr_shell s;
	size_t k;

	xr_shell_begin(&s, out);
	for (k = 0; k < n; k++)
		xr_shell_feed(&s, &r[k]);
	*paired = s.npaired != 0;
	*alt = s.alt;
}

/* ---- the project key -------------------------------------------------------- */

void
xr_project_key(const char *cwd, char *out, size_t outsz)
{
	const unsigned char *u = (const unsigned char *)cwd;
	size_t n = strlen(cwd), i, a, o = 0, units = 0;
	int32_t h = 0;
	char tail[16];

	if (!outsz)
		return;
	for (i = 0; i < n; i += a)
	{
		uint32_t c = u8_next(u + i, n - i, &a);
		int w = c >= 0x10000 ? 2 : 1;
		uint32_t cu[2];

		/* the int32 Java hash over UTF-16 units, as Claude's Cbe() */
		if (w == 2)
		{
			cu[0] = 0xd800 + ((c - 0x10000) >> 10);
			cu[1] = 0xdc00 + ((c - 0x10000) & 0x3ff);
		}
		else
			cu[0] = c;
		for (int j = 0; j < w; j++)
		{
			h = (int32_t)((uint32_t)h * 31u + cu[j]);
			if (units < 200 && o + 1 < outsz)
				out[o++] = c < 0x80 && isalnum((int)c) ? (char)c : '-';
			units++;
		}
	}
	out[o] = '\0';
	if (units > 200)
	{
		/* Math.abs(h).toString(36) */
		uint32_t v = h < 0 ? (uint32_t)0 - (uint32_t)h : (uint32_t)h;
		char *p = tail + sizeof tail;

		*--p = '\0';
		do
			*--p = "0123456789abcdefghijklmnopqrstuvwxyz"[v % 36];
		while (v /= 36);
		if (o + 1 + strlen(p) < outsz)
			snprintf(out + o, outsz - o, "-%s", p);
	}
}

/* ---- output ---------------------------------------------------------------- */

void
xr_put_str(FILE *f, const char *s)
{
	size_t cap = strlen(s) * 6 + 3;
	char *b = malloc(cap);

	if (b && dch_json_quote(b, cap, s) != SIZE_MAX)
		fputs(b, f);
	else
		fputs("\"\"", f);
	free(b);
}

static void
put_or_null(FILE *f, const char *s)
{
	if (s)
		xr_put_str(f, s);
	else
		fputs("null", f);
}

/* #192: additive, so a chapter that is not auto prints neither key. #359:
** "peer" likewise, only on another agent's prompt. */
static void
put_auto(FILE *m, const struct xr_chapter *c)
{
	if (c->harness)
	{
		fputs(",\"auto\":true", m);
		if (c->summary && c->summary[0])
		{
			fputs(",\"summary\":", m);
			xr_put_str(m, c->summary);
		}
	}
	if (c->peer)
	{
		fputs(",\"peer\":", m);
		xr_put_str(m, c->peer);
	}
	if (c->tell)	/* #978: "<id> <kind>", no byte JSON escapes */
	{
		int i = (int)strcspn(c->tell, " ");

		fprintf(m, ",\"tell\":{\"id\":\"%.*s\",\"kind\":\"%s\"}", i,
		        c->tell, c->tell + i + (c->tell[i] == ' '));
	}
}

/* #615: the index of chapter k's response: its own, else, when later
** prompts were delivered into its turn, the chain's last (the one the turn's
** end_turn lands in); k for none */
static size_t
resp_at(const struct xr_chapters *ch, size_t k)
{
	const struct xr_chapter *c = xr_chapter_at(ch, k), *e = c;
	size_t s = k;

	if (!c || c->responded)
		return k;
	while (e->cont && s + 1 < ch->n)
		e = xr_chapter_at(ch, ++s);
	return e->responded ? s : k;
}

static const struct xr_chapter *
resp_src(const struct xr_chapters *ch, size_t k)
{
	return xr_chapter_at(ch, resp_at(ch, k));
}

/* #296: additive too. The response text alone, and the chapter's own reply
** (#978) and reply_summary (#994), so the cap can leave them out (their
** offsets and the tool line stay). */
static void
put_response(FILE *m, const struct xr_chapters *ch, size_t k)
{
	const struct xr_chapter *c = resp_src(ch, k);

	if (c && c->response)
	{
		fputs(",\"response\":", m);
		xr_put_str(m, c->response);
		if (c->response_cut)	/* the bool stays for older readers
					** (xview) */
			fprintf(m, ",\"response_cut\":true,"
			        "\"response_cut_chars\":%zu", c->response_cut);
	}
	if ((c = xr_chapter_at(ch, k)) && c->reply)
	{
		fputs(",\"reply\":", m);
		xr_put_str(m, c->reply);
		if (c->reply_cut)
			fprintf(m, ",\"reply_cut\":true,\"reply_cut_chars\":%zu",
			        c->reply_cut);
	}
	if (c && c->reply_summary)
	{
		fputs(",\"reply_summary\":", m);
		xr_put_str(m, c->reply_summary);
		if (c->reply_summary_cut)
			fprintf(m, ",\"reply_summary_cut\":true,"
			        "\"reply_summary_cut_chars\":%zu",
			        c->reply_summary_cut);
	}
}

/* Chapter k; resp: with the response text (put_response); rp, when set:
** m's offsets before and after that text (#895) */
static void
put_chapter(FILE *m, const struct xr_chapters *ch, size_t k, uint64_t i,
            int comma, int resp, long *rp)
{
	const struct xr_chapter *c = xr_chapter_at(ch, k), *r = resp_src(ch, k);

	fputs(comma ? ",{\"anchor\":" : "{\"anchor\":", m);
	xr_put_str(m, c->anchor);
	fprintf(m, ",\"offset\":%llu,\"i\":%llu,\"at\":",
	        (unsigned long long)c->offset, (unsigned long long)i);
	if (c->at >= 0)
		fprintf(m, "%lld", c->at);
	else
		fputs("null", m);
	fputs(",\"title\":", m);
	xr_put_str(m, c->title);
	fprintf(m, ",\"kind\":\"%s\",\"partial\":%s,\"error\":%s",
	        c->kind, c->partial ? "true" : "false",
	        c->error ? "true" : "false");
	put_auto(m, c);
	if (rp)
		rp[0] = ftell(m);
	if (resp)
		put_response(m, ch, k);
	if (rp)
		rp[1] = ftell(m);
	if (r->responded)
		fprintf(m, ",\"response_offset\":%llu",
		        (unsigned long long)r->response_offset);
	if (r != c)
	{
		fputs(",\"response_from\":", m);
		xr_put_str(m, r->anchor);
	}
	if (c->reply_offset)
		fprintf(m, ",\"reply_offset\":%llu",
		        (unsigned long long)c->reply_offset);
	if (c->reply_summary_offset)
		fprintf(m, ",\"reply_summary_offset\":%llu",
		        (unsigned long long)c->reply_summary_offset);
	if (c->tools)
	{
		fputs(",\"tools\":", m);
		xr_put_str(m, c->tools);
	}
	fputc('}', m);
}

static const struct xr_index *ref_sort_x;

static int
ref_cmp(const void *pa, const void *pb)
{
	const struct xr_ent *a = &ref_sort_x->v[*(const size_t *)pa];
	const struct xr_ent *b = &ref_sort_x->v[*(const size_t *)pb];
	uint64_t ca = ix_count(ref_sort_x, a), cb = ix_count(ref_sort_x, b);

	if (ca != cb)
		return ca > cb ? -1 : 1;
	return a->first < b->first ? -1 : a->first > b->first;
}

/* The cap's order (#272): files, commits and URLs before pulls, issues and
** tickets, each the oldest latest mention first */
static int
ref_drop_cmp(const void *pa, const void *pb)
{
	const struct xr_ent *a = &ref_sort_x->v[*(const size_t *)pa];
	const struct xr_ent *b = &ref_sort_x->v[*(const size_t *)pb];
	int ga = a->shape < XR_COMMIT, gb = b->shape < XR_COMMIT;

	if (ga != gb)
		return ga - gb;
	if (a->last != b->last)
		return a->last < b->last ? -1 : 1;
	return a->first < b->first ? -1 : a->first > b->first;
}

/* One ref (3.2): count descending, then first appearance. */
/* count 0 with no definitions: the removal line of a follow (3.3) */
static void
put_ref_n(FILE *m, const struct xr_ent *e, uint64_t c, const char *project,
          int comma)
{
	fputs(comma ? ",{\"key\":" : "{\"key\":", m);
	xr_put_str(m, e->key);
	fprintf(m, ",\"shape\":\"%s\",\"text\":", xr_shape_name[e->shape]);
	/* a bold term's newest spelling (#460) */
	xr_put_str(m, e->shape == XR_TERM && e->full[0] ? e->full
	              : strchr(e->key, ':') + 1);
	if (e->shape == XR_COMMIT)
	{
		fputs(",\"full\":", m);
		xr_put_str(m, e->full[0] ? e->full : strchr(e->key, ':') + 1);
	}
	fputs(",\"project\":", m);
	xr_put_str(m, project);
	fprintf(m, ",\"count\":%llu,\"last_offset\":%llu,\"defined\":%s,"
	        "\"definitions\":%d,\"title\":", (unsigned long long)c,
	        (unsigned long long)e->last, e->ndefs ? "true" : "false",
	        e->ndefs);
	put_or_null(m, e->title);
	fprintf(m, ",\"underline\":%s}",
	        e->ndefs || c >= 2 ? "true" : "false");
}

static void
put_ref(FILE *m, const struct xr_index *x, const struct xr_ent *e,
        const char *project, int comma)
{
	put_ref_n(m, e, x ? ix_count(x, e) : 0, project, comma);
}

static int sent_cut(struct xr_sent *s, const size_t *ix, size_t n);

/* xr_print's rendered body: an unlinked temp file read back through a
** window (so no 4 MiB body is held: QA 1.44 LOW-8), else, with no temp
** file, in memory */
struct xr_pbody
{
	FILE *m;
	char *mem, *win;
	long wo, wl;
};

/* body bytes [off, off + len) to f; 0, -1 a read failed */
static int
span_put(FILE *f, struct xr_pbody *b, long off, long len)
{
	long c;

	if (b->mem)
		return fwrite(b->mem + off, 1, (size_t)len, f) == (size_t)len
		       ? 0 : -1;
	for (; len > 0; off += c, len -= c)
	{
		if (off < b->wo || off >= b->wo + b->wl)
		{
			ssize_t r;

			while ((r = pread(fileno(b->m), b->win, 1 << 18, off)) < 0
			       && errno == EINTR)
				;
			if (r <= 0)
				return -1;
			b->wo = off;
			b->wl = (long)r;
		}
		c = b->wo + b->wl - off < len ? b->wo + b->wl - off : len;
		fwrite(b->win + (off - b->wo), 1, (size_t)c, f);
	}
	return 0;
}

/* The piece rendered into w appended to the body m at *off, w rewound for
** the next; its length, -1 a write failed */
static long
piece_out(FILE *w, char *const *wb, FILE *m, long *off)
{
	long len;

	if (fflush(w) != 0 || (len = ftell(w)) < 0 ||
	    fwrite(*wb, 1, (size_t)len, m) != (size_t)len ||
	    fseek(w, 0, SEEK_SET) != 0)
		return -1;
	*off += len;
	return len;
}

/* The chapters a's snapshot has, oldest first, their indexes into sel; how
** many. All of them; with --recent (#982) the newest XR_RECENT, the newest
** that is not auto (the work a client names), and each told in the last
** XR_RECENT_TELL seconds (a client that comes back finds its message). */
static size_t
ch_shown(const struct xr_answer *a, size_t *sel)
{
	size_t n = a->ch ? a->ch->n : 0, work = n, k, j = 0;
	const struct xr_chapter *c;

	while (work > 0 && (c = xr_chapter_at(a->ch, work - 1)) && c->harness)
		work--;		/* the chapter before it; 0 none */
	for (k = 0; k < n && (c = xr_chapter_at(a->ch, k)); k++)
	{
		if (!a->recent || k + XR_RECENT >= n || k + 1 == work ||
		    (c->tell && c->at >= a->recent - XR_RECENT_TELL))
			sel[j++] = k;
	}
	return j;
}

/* One pass (#895): every chapter, its response and every ref rendered once,
** with no comma, into the body, their offsets kept; the cap is worked out
** from those sizes, then the kept pieces are copied out with their commas. */
int
xr_print(FILE *f, const struct xr_answer *a)
{
	char *body = NULL, *head = NULL;
	size_t bl = 0, hl = 0, k, cut = 0, n = a->ch ? a->ch->n : 0, slack;
	struct xr_pbody sp = { NULL, NULL, NULL, 0, 0 };
	FILE *w = NULL;		/* one piece of the body at a time */
	char *wb = NULL;
	size_t wl = 0;
	long off = 0, len;
	size_t *at = calloc(n + 1, sizeof *at), *rs = calloc(n + 1, sizeof *rs);
	size_t r, rd = 0, rb = 0;	/* #296: each chapter's response, their sum;
					** rd: how many dropped (rs SIZE_MAX) */
	long *co = NULL, *ro = NULL, *fo = NULL;	/* in body: chapter k at
					** co[k], its response ro[2k]..ro[2k+1];
					** ord[k]'s ref at fo[k] */
	uint64_t first = a->ch ? a->ch->total - a->ch->n : 0;
	FILE *m = NULL;
	int complete = a->complete, rc = 0;
	const char *why = a->why;
	const char *proj = a->project ? a->project : "";
	size_t nr = a->refs ? a->refs->n : 0, keep, *ord = NULL, *rat = NULL;
	size_t *drop = NULL, rl, j;
	size_t *sel = NULL;	/* the chapters written, n of them */
	uint64_t dropped = a->refs ? a->refs->dropped : 0;
	const struct xr_chapter *c;
	long long others = a->other_projects;
	char *gone = NULL;

	/* rat: each ref's size by index, with its comma; drop: the cap's order */
	if (!at || !rs || !(rat = calloc(nr + 1, sizeof *rat)) ||
	    !(gone = calloc(nr + 1, 1)) ||
	    !(co = calloc(n + 1, sizeof *co)) ||
	    !(ro = calloc(2 * n + 1, sizeof *ro)) ||
	    !(fo = calloc(nr + 1, sizeof *fo)) ||
	    !(sel = calloc(n + 1, sizeof *sel)) ||
	    (nr && (!(ord = malloc(nr * sizeof *ord)) ||
	            !(drop = malloc(nr * sizeof *drop)))))
		goto fail;
	n = ch_shown(a, sel);
	/* nr from here: the refs written (#460: no one-turn name) */
	for (k = j = 0; k < nr; k++)
		if (ix_shown(a->refs, &a->refs->v[k]))
			ord[j] = drop[j] = k, j++;
	nr = j;
	if (nr)
	{
		ref_sort_x = a->refs;
		qsort(ord, nr, sizeof *ord, ref_cmp);
		qsort(drop, nr, sizeof *drop, ref_drop_cmp);
	}
	/* each piece rendered into w, then appended to the body m: a temp
	** file's ftell would seek */
	if (!(w = open_memstream(&wb, &wl)))
		goto fail;
	if (!(m = sp.m = tmpfile()) || !(sp.win = malloc(1 << 18)) ||
	    setvbuf(m, NULL, _IOFBF, 1 << 20) != 0)
	{
		if (sp.m)
			fclose(sp.m);
		sp.m = NULL;
		if (!(m = open_memstream(&body, &bl)))
			goto fail;
	}
	for (k = 0; k < n; k++)
	{
		co[k] = off;
		put_chapter(w, a->ch, sel[k], first + sel[k] + 1, 0, 1, ro + 2 * k);
		if ((len = piece_out(w, &wb, m, &off)) < 0)
			goto fail;
		ro[2 * k] += co[k];
		ro[2 * k + 1] += co[k];
		rb += rs[k] = (size_t)(ro[2 * k + 1] - ro[2 * k]);
		at[k + 1] = at[k] + (size_t)len + (k > 0) - rs[k];
	}
	co[n] = off;
	for (k = 0, rl = 0; k < nr; k++)
	{
		fo[k] = off;
		put_ref(w, a->refs, &a->refs->v[ord[k]], proj, 0);
		if ((len = piece_out(w, &wb, m, &off)) < 0)
			goto fail;
		rl += rat[ord[k]] = (size_t)len + 1;
	}
	fo[nr] = off;
	rc = fclose(w);
	w = NULL;
	if (rc != 0 || (sp.m ? fflush(m) : fclose(m)) != 0)
	{
		m = sp.m ? NULL : m;
		goto fail;
	}
	m = NULL;
	sp.mem = body;
	/* the count started ahead (#895), done while the body rendered */
	if (a->others)
		others = a->others(a);
	bl = at[n] + rb;
	/* 4 MiB: the oldest mid-turn sharers' copies of a response go first
	** (#619: response_from stays), then the oldest chapters' own responses
	** (#296: the offset and the tool line stay; a source goes only once
	** every copy of it has), a chapter's reply and reply_summary with its
	** response (#978, #994: so a copy beside one waits for its chapter's
	** turn), then refs, in drop's order (each a dropped key; the first
	** kept one has no comma), then the oldest chapters */
	slack = 4096 + 6 * (strlen(a->session) + strlen(a->session_id) +
	                    (a->project ? strlen(a->project) : 0) +
	                    (a->project_label ? strlen(a->project_label) : 0));
	rl -= nr > 0;
	for (r = 0; r < 2; r++)	/* r 0: the sharers' copies, 1: the sources' */
		for (k = 0; k < n && bl + rl + slack > xr_lim.out; k++)
			if (rs[k] && (resp_at(a->ch, sel[k]) == sel[k] ||
			              ((c = xr_chapter_at(a->ch, sel[k])) &&
			               (c->reply || c->reply_summary))) == r)
			{
				bl -= rs[k];
				rs[k] = SIZE_MAX;
				rd++;
			}
	for (j = 0; j < nr && bl + rl + slack > xr_lim.out; j++)
	{
		rl -= rat[drop[j]] - (j + 1 == nr);
		gone[drop[j]] = 1;
	}
	keep = nr - j;
	while (cut < n && bl - at[cut] + rl + slack > xr_lim.out)
		cut++;
	if (cut || keep < nr || rd)
	{
		complete = 0;
		why = "output";
		dropped += nr - keep;
	}
	if (a->sent && sent_cut(a->sent, drop, nr - keep) != 0)
		goto fail;
	if (!(m = open_memstream(&head, &hl)))
		goto fail;
	fputs(a->snapshot ? "{\"schema\":1,\"snapshot\":{\"schema\":1,\"session\":"
	      : "{\"schema\":1,\"session\":", m);
	xr_put_str(m, a->session);
	fputs(",\"session_id\":", m);
	xr_put_str(m, a->session_id);
	fprintf(m, ",\"live\":%s,\"corpus\":\"%s\"", a->live ? "true" : "false",
	        a->corpus);
	if (a->agent)
		fprintf(m, ",\"claudes\":%d", a->claudes);
	fputs(",\"reason\":", m);
	put_or_null(m, a->reason);
	fprintf(m, ",\"available\":%s,\"mentions_only\":%s,\"lines\":",
	        a->available ? "true" : "false",
	        a->mentions_only ? "true" : "false");
	if (a->lines >= 0)
		fprintf(m, "%lld", a->lines);
	else
		fputs("null", m);
	fprintf(m, ",\"complete\":%s,\"why\":", complete ? "true" : "false");
	put_or_null(m, complete ? NULL : why);
	fputs(",\"project\":", m);
	xr_put_str(m, a->project ? a->project : "");
	fputs(",\"project_label\":", m);
	xr_put_str(m, a->project_label ? a->project_label : "");
	fprintf(m, ",\"other_projects\":%lld%s,\"chapters\":[", others,
	        a->recent ? ",\"recent\":true" : "");
	rc = fclose(m) != 0 ? -1 : 0;
	m = NULL;
	if (rc == 0)
	{
		fputs(head, f);
		for (k = cut; k < n; k++)	/* the first kept one: no comma */
		{
			long e = rs[k] == SIZE_MAX ? ro[2 * k] : ro[2 * k + 1];

			if (k > cut)
				fputc(',', f);
			if (span_put(f, &sp, co[k], e - co[k]) != 0 ||
			    span_put(f, &sp, ro[2 * k + 1],
			             co[k + 1] - ro[2 * k + 1]) != 0)
				rc = -1;
		}
		fprintf(f, "],\"chapters_evicted\":%s,\"refs\":[",
		        a->chapters_evicted ? "true" : "false");
		for (k = j = 0; k < nr; k++)	/* j: refs written */
			if (!gone[ord[k]])
			{
				if (j++ > 0)
					fputc(',', f);
				if (span_put(f, &sp, fo[k], fo[k + 1] - fo[k]) != 0)
					rc = -1;
			}
		fprintf(f, "],\"dropped_keys\":%llu}%s\n",
		        (unsigned long long)dropped, a->snapshot ? "}" : "");
		if (fflush(f) != 0 || ferror(f))
			rc = -1;
	}
	if (0)
	{
fail:
		if (m && m != sp.m)
			fclose(m);
		if (w)
			fclose(w);
		rc = -1;
	}
	free(wb);
	if (sp.m)
		fclose(sp.m);
	free(sp.win);
	free(body);
	free(head);
	free(co);
	free(ro);
	free(fo);
	free(at);
	free(rs);
	free(ord);
	free(drop);
	free(gone);
	free(sel);
	free(rat);
	return rc;
}

/* ---- --follow's deltas (3.3; #136, XR2b) ------------------------------------ */

/* What a follower last wrote, per ref key and per chapter anchor: the hash of
** the object's bytes. A delta is the diff of the answer now against it, so
** the deltas applied to the snapshot are the --json of the same moment. */
struct sref
{
	uint64_t kh, vh;
	char *key;
	int shape;
	int cut;		/* left out by a snapshot's cap: never sent */
	size_t ix;		/* the entry, in the answer it was built from */
};
struct sch
{
	uint64_t kh, vh, offset;
	char anchor[40];
	size_t ix;
};
struct stab
{
	struct sref *r;
	struct sch *c;
	size_t nr, nc;
	int own;		/* keys strdup'ed (a table kept past its answer) */
};
struct xr_sent
{
	struct stab sent, pend;
	int have;		/* pend holds the last xr_delta's diff */
	size_t *cut, ncut;	/* the last xr_print's left-out refs (entries) */
};

static int
sent_cut(struct xr_sent *s, const size_t *ix, size_t n)
{
	free(s->cut);
	s->cut = NULL;
	s->ncut = 0;
	if (n && !(s->cut = malloc(n * sizeof *s->cut)))
		return -1;
	if (n)
		memcpy(s->cut, ix, n * sizeof *s->cut);
	s->ncut = n;
	return 0;
}

static void
stab_free(struct stab *t)
{
	size_t k;

	for (k = 0; t->own && k < t->nr; k++)
		free(t->r[k].key);
	free(t->r);
	free(t->c);
	memset(t, 0, sizeof *t);
}

struct xr_sent *
xr_sent_new(void)
{
	return calloc(1, sizeof(struct xr_sent));
}

void
xr_sent_free(struct xr_sent *s)
{
	if (!s)
		return;
	stab_free(&s->sent);
	stab_free(&s->pend);
	free(s->cut);
	free(s);
}

static int
sref_cmp(const void *pa, const void *pb)
{
	const struct sref *a = pa, *b = pb;

	if (a->kh != b->kh)
		return a->kh < b->kh ? -1 : 1;
	return strcmp(a->key, b->key);
}

static int
sch_cmp(const void *pa, const void *pb)
{
	const struct sch *a = pa, *b = pb;

	if (a->kh != b->kh)
		return a->kh < b->kh ? -1 : 1;
	return strcmp(a->anchor, b->anchor);
}

/* The answer's refs and chapters as a table, keys borrowed from a. */
static int
stab_build(const struct xr_answer *a, struct stab *t)
{
	size_t nr = a->refs ? a->refs->n : 0, nc = a->ch ? a->ch->n : 0, k, i;
	const char *proj = a->project ? a->project : "";
	char *b = NULL;
	size_t bl = 0;
	FILE *m;

	memset(t, 0, sizeof *t);
	if (!(t->r = calloc(nr + 1, sizeof *t->r)) ||
	    !(t->c = calloc(nc + 1, sizeof *t->c)) ||
	    !(m = open_memstream(&b, &bl)))
	{
		stab_free(t);
		return -1;
	}
	for (k = i = 0; k < nr && fseek(m, 0, SEEK_SET) == 0; k++)
	{
		const struct xr_ent *e = &a->refs->v[k];
		struct sref *r = &t->r[i];

		if (!ix_shown(a->refs, e))	/* as --json: no one-turn name (#460) */
			continue;
		i++;
		put_ref(m, a->refs, e, proj, 0);
		if (fflush(m) != 0)
			break;
		r->kh = fnv(e->key, strlen(e->key));
		r->vh = fnv(b, (size_t)ftell(m));
		r->key = e->key;
		r->shape = e->shape;
		r->ix = k;
	}
	t->nr = i;
	for (nr = k == nr ? i : i + 1, k = 0; t->nr == nr && k < nc && fseek(m, 0, SEEK_SET) == 0; k++)
	{
		const struct xr_chapter *x = xr_chapter_at(a->ch, k);
		struct sch *c = &t->c[k];

		put_chapter(m, a->ch, k, 0, 0, 1, NULL);	/* i is display only */
		if (fflush(m) != 0)
			break;
		snprintf(c->anchor, sizeof c->anchor, "%s", x->anchor);
		c->kh = fnv(c->anchor, strlen(c->anchor));
		c->vh = fnv(b, (size_t)ftell(m));
		c->offset = x->offset;
		c->ix = k;
	}
	t->nc = k;
	if (fclose(m) != 0 || t->nr != nr || t->nc != nc)
	{
		free(b);
		stab_free(t);
		return -1;
	}
	free(b);
	qsort(t->r, t->nr, sizeof *t->r, sref_cmp);
	qsort(t->c, t->nc, sizeof *t->c, sch_cmp);
	return 0;
}

/* pend becomes sent, its keys copied (the answer goes before the next). */
static int
stab_keep(struct xr_sent *s)
{
	size_t k;

	for (k = 0; k < s->pend.nr; k++)
		if (!(s->pend.r[k].key = strdup(s->pend.r[k].key)))
		{
			s->pend.nr = k;	/* the copies so far are freed */
			s->pend.own = 1;
			stab_free(&s->pend);
			stab_free(&s->sent);
			return -1;
		}
	s->pend.own = 1;
	stab_free(&s->sent);
	s->sent = s->pend;
	memset(&s->pend, 0, sizeof s->pend);
	s->have = 0;
	return 0;
}

int
xr_sent_take(struct xr_sent *s, const struct xr_answer *a)
{
	unsigned char *m;
	size_t k;

	stab_free(&s->pend);
	if (stab_build(a, &s->pend) != 0 ||
	    !(m = calloc((a->refs ? a->refs->n : 0) + 1, 1)))
		return -1;
	/* the refs a's snapshot left out (LOW-9): a later change to one is
	** no line, as --json does not show it */
	for (k = 0; k < s->ncut; k++)
		if (s->cut[k] < (a->refs ? a->refs->n : 0))
			m[s->cut[k]] = 1;	/* cut[] and r[].ix index a->refs, not pend */
	for (k = 0; k < s->pend.nr; k++)
		s->pend.r[k].cut = m[s->pend.r[k].ix];
	free(m);
	(void)sent_cut(s, NULL, 0);
	return stab_keep(s);
}

int
xr_delta(struct xr_sent *s, const struct xr_answer *a, uint64_t head,
         size_t *nref, int *lost)
{
	size_t k;

	*nref = 0;
	*lost = 0;
	stab_free(&s->pend);
	s->have = 0;
	if (stab_build(a, &s->pend) != 0)
		return -1;
	s->have = 1;
	for (k = 0; k < s->pend.nr; k++)
	{
		const struct sref *o = bsearch(&s->pend.r[k], s->sent.r,
		                               s->sent.nr, sizeof *o, sref_cmp);

		/* left out still: it stays out (LOW-9) */
		if ((s->pend.r[k].cut = o && o->cut))
			continue;
		*nref += !o || o->vh != s->pend.r[k].vh;
	}
	for (k = 0; k < s->sent.nr; k++)
		*nref += !s->sent.r[k].cut &&
		         !bsearch(&s->sent.r[k], s->pend.r, s->pend.nr,
		                  sizeof *s->pend.r, sref_cmp);
	/* a chapter gone with its prompt record still in the ring: no line
	** removes it, so the caller resets (an evicted one the client drops at
	** the evict line) */
	for (k = 0; k < s->sent.nc; k++)
		if (s->sent.c[k].offset >= head &&
		    !bsearch(&s->sent.c[k], s->pend.c, s->pend.nc,
		             sizeof *s->pend.c, sch_cmp))
			*lost = 1;
	return 0;
}

int
xr_delta_write(FILE *f, struct xr_sent *s, const struct xr_answer *a)
{
	size_t nr = a->refs ? a->refs->n : 0, nc = a->ch ? a->ch->n : 0, k;
	const char *proj = a->project ? a->project : "";
	uint64_t first = a->ch ? a->ch->total - a->ch->n : 0;
	unsigned char *chg;

	if (!s->have || s->pend.nr != ix_nshown(a->refs) || s->pend.nc != nc ||
	    !(chg = calloc(nr + nc + 1, 1)))
		return -1;
	for (k = 0; k < s->pend.nr; k++)
	{
		const struct sref *p = &s->pend.r[k], *o = bsearch(p, s->sent.r,
		                                                    s->sent.nr,
		                                                    sizeof *o,
		                                                    sref_cmp);

		chg[p->ix] = !p->cut && (!o || o->vh != p->vh);
	}
	for (k = 0; k < nc; k++)
	{
		const struct sch *p = &s->pend.c[k], *o = bsearch(p, s->sent.c,
		                                                   s->sent.nc,
		                                                   sizeof *o,
		                                                   sch_cmp);

		chg[nr + p->ix] = !o || o->vh != p->vh;
	}
	for (k = 0; k < nc; k++)	/* oldest first, as a snapshot's */
		if (chg[nr + k])
		{
			fputs("{\"schema\":1,\"chapter\":", f);
			put_chapter(f, a->ch, k, first + k + 1, 0, 1, NULL);
			fputs("}\n", f);
		}
	for (k = 0; k < nr; k++)
		if (chg[k])
		{
			fputs("{\"schema\":1,\"ref\":", f);
			put_ref(f, a->refs, &a->refs->v[k], proj, 0);
			fputs("}\n", f);
		}
	for (k = 0; k < s->sent.nr; k++)
		if (!s->sent.r[k].cut &&
		    !bsearch(&s->sent.r[k], s->pend.r, s->pend.nr,
		             sizeof *s->pend.r, sref_cmp))
		{
			struct xr_ent e;

			/* gone: count 0 removes the key (3.3) */
			memset(&e, 0, sizeof e);
			e.key = s->sent.r[k].key;
			e.shape = s->sent.r[k].shape;
			fputs("{\"schema\":1,\"ref\":", f);
			put_ref_n(f, &e, 0, proj, 0);
			fputs("}\n", f);
		}
	free(chg);
	if (stab_keep(s) != 0)
		return -1;
	return ferror(f) ? -1 : 0;
}

/* ---- --chapter (3.5; #156, XR3b) ------------------------------------------- */

int
xr_anchor_ok(const char *s)
{
	size_t n = strspn(s, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ"
	                     "0123456789:_.-");

	return n >= 1 && n <= 128 && !s[n];
}

void
xr_entries_begin(struct xr_entries *e, const char *anchor,
                 const char *session, size_t out)
{
	/* the head's room: the session and its id escaped (6 bytes a byte at
	** worst), a 128-byte anchor, a 120-scalar title and summary, the keys */
	size_t head = 6 * (strlen(session) + 64) + 2048;

	memset(e, 0, sizeof *e);
	e->anchor = anchor;
	e->cap = out > head ? out - head : 0;
	e->off = -1;
}

void
xr_entries_free(struct xr_entries *e)
{
	int k;

	for (k = 0; k < e->ncalls; k++)
		free(e->calls[k].name);
	free(e->calls);
	free(e->buf);
	free(e->out);
	e->calls = NULL;
	e->buf = e->out = NULL;
	e->ncalls = 0;
}

void
xr_claude_entries(struct xr_claude *d, struct xr_entries *e, uint64_t ino)
{
	d->want = e;
	d->ino = ino;
}

int
xr_chapter_print(FILE *f, const char *session, const char *session_id,
                 const struct xr_chapter *c, const struct xr_entries *e)
{
	fputs("{\"schema\":1,\"session\":", f);
	xr_put_str(f, session);
	fputs(",\"session_id\":", f);
	xr_put_str(f, session_id);
	fputs(",\"anchor\":", f);
	xr_put_str(f, c->anchor);
	fputs(",\"title\":", f);
	xr_put_str(f, c->title);
	fputs(",\"at\":", f);
	if (c->at >= 0)
		fprintf(f, "%lld", c->at);
	else
		fputs("null", f);
	fprintf(f, ",\"kind\":\"%s\"", c->kind);
	put_auto(f, c);
	fputs(",\"entries\":[", f);
	if (e->len)
		fwrite(e->buf, 1, e->len, f);
	fprintf(f, "],\"truncated\":%s}\n", e->truncated ? "true" : "false");
	return fflush(f) != 0 || ferror(f) ? -1 : 0;
}

/* ---- resolvers (XR6, K13; spec 3.7, 8.3) ------------------------------- */

const char *const *xr_git_probe;
unsigned long xr_res_spawned;

#define RES_OUT_MAX (64u << 10)	/* git's stdout kept; the rest drained */
#define RES_ERR_MAX 4096

/* s[0..n) into o (cap * 4 + 1 bytes): at most cap scalars, invalid UTF-8
** and NUL as U+FFFD; the JSON writer escapes the controls. */
static void
res_text(char *o, const char *s, size_t n, size_t cap)
{
	size_t i = 0, a, k = 0, w = 0;

	while (i < n && k++ < cap)
	{
		uint32_t c = u8_next((const unsigned char *)s + i, n - i, &a);

		w += u8_put(o + w, c ? c : 0xfffd);
		i += a;
	}
	o[w] = '\0';
}

static void
res_set(struct xr_resolved *r, const char *state, const char *title)
{
	r->state = state;
	snprintf(r->title, sizeof r->title, "%s", title);
}

int
xr_gitfile(const char *s, size_t n)
{
	return n > 8 && !memcmp(s, "gitdir: ", 8) && s[8] && s[8] != '\n' &&
	       s[8] != '\r';
}

static const char *res_under(const char *p, const char *root);

/* The .git at path as git takes it (QA 1.57.0 LOW-D1): 1 for a directory
** (a symlink to one too) or a regular file starting "gitdir: " and a path;
** 0 for none, a dangling symlink, a FIFO or a socket (git looks further
** up); -1 for any other file, which git refuses. A symlink to a git file
** counts as git takes it, but only one whose real path lies in the dir
** that holds the .git (QA 1.58.0 NIT-D3): one out of it is -1, no root,
** never read. Only a regular file is opened, by its real path through the
** seam (no symlink, the inode stat saw, no FIFO, never blocks). */
static int
res_gitent(const char *path)
{
	struct stat st, ls;
	char b[16], rp[PATH_MAX], d[PATH_MAX], rd[PATH_MAX], *e;
	const char *o = path;
	ssize_t n = -1;
	int fd;

	if (stat(path, &st) != 0)
		return 0;
	if (S_ISDIR(st.st_mode))
		return 1;
	if (!S_ISREG(st.st_mode))
		return 0;
	if (lstat(path, &ls) != 0)
		return -1;
	if (S_ISLNK(ls.st_mode))
	{
		if (snprintf(d, sizeof d, "%s", path) >= (int)sizeof d ||
		    !(e = strrchr(d, '/')))
			return -1;
		e[e == d] = '\0';	/* the dir; "/" for "/.git" */
		if (!realpath(path, rp) || !realpath(d, rd) ||
		    !res_under(rp, rd))
			return -1;
		o = rp;
	}
	if ((fd = xr_seam_open(o, &st)) >= 0)
	{
		n = read(fd, b, sizeof b);
		close(fd);
	}
	return n > 0 && xr_gitfile(b, (size_t)n) ? 1 : -1;
}

/* "<git root>/.git" a git dir or git file, walking up from cwd by its text
** alone: root, else cwd itself (v2.1 7.1's project boundary). 1 when a root
** was found; a .git git refuses ends the walk with none. */
static int
res_root(const char *cwd, char *root, size_t rootsz)
{
	char p[PATH_MAX + 8];
	size_t l = strlen(cwd);
	int g;

	snprintf(root, rootsz, "%s", cwd);
	if (cwd[0] != '/' || l >= PATH_MAX)
		return 0;
	memcpy(p, cwd, l + 1);
	while (l > 1 && p[l - 1] == '/')
		l--;
	for (;;)	/* p[0..l) the dir; l 0 is "/" */
	{
		memcpy(p + l, "/.git", 6);
		if ((g = res_gitent(p)) < 0)
			return 0;
		if (g)
		{
			snprintf(root, rootsz, "%.*s", (int)(l ? l : 1), l ? p : "/");
			return 1;
		}
		if (!l)
			return 0;
		while (l && p[l - 1] != '/')
			l--;
		if (l)
			l--;
	}
}

/* p inside root (lexically): the part after it, "" for root itself. */
static const char *
res_under(const char *p, const char *root)
{
	size_t rl = strlen(root);

	if (rl == 1 && root[0] == '/')
		return p[0] == '/' ? p + 1 : NULL;
	if (strncmp(p, root, rl) || (p[rl] && p[rl] != '/'))
		return NULL;
	return p[rl] ? p + rl + 1 : p + rl;
}

/* lnk is a dangling symlink: its target, read textually, lies in the real
** root rr (#525, QA 1.112.0 UQ3). A ".." part, or a target that exists (a
** loop, a chain of links), says no; else the target's nearest existing
** parent decides: in the root (a missing path or one through an in-root
** link) says yes, anything out of it, a link out too, says no. */
static int
res_dangle_in(const char *lnk, const char *rr)
{
	char t[PATH_MAX], d[PATH_MAX], rd[PATH_MAX], *sl;
	struct stat st;
	ssize_t n = readlink(lnk, t, sizeof t - 1);

	if (n <= 0)
		return 0;
	t[n] = '\0';
	if (t[0] != '/')
	{
		/* relative to the link's real dir */
		if (snprintf(d, sizeof d, "%s", lnk) >= (int)sizeof d ||
		    !(sl = strrchr(d, '/')))
			return 0;
		sl[sl == d] = '\0';
		if (!realpath(d, rd) || snprintf(d, sizeof d, "%s/%s", rd, t)
		    >= (int)sizeof d)
			return 0;
		strcpy(t, d);
	}
	n = strlen(t);
	/* a target that exists (a loop, a chain of links) is no plain miss */
	if (strstr(t, "/../") || (n >= 3 && !strcmp(t + n - 3, "/..")) ||
	    lstat(t, &st) == 0)
		return 0;
	while ((sl = strrchr(t, '/')) && sl > t &&
	       (*sl = '\0', lstat(t, &st) != 0 && errno == ENOENT))
		;
	return realpath(t, d) && res_under(d, rr);
}

/* The passwd entry's home, as a copy: a later getpwuid frees what the one
** before returned (macOS), and the callers nest (res_wide and res_home_deny
** call res_home_ino): a use after free since #205, found by CI's ASan. */
static const char *
res_pw_home(void)
{
	static char b[PATH_MAX];
	const struct passwd *pw = getpwuid(getuid());

	if (!pw || !pw->pw_dir ||
	    snprintf(b, sizeof b, "%s", pw->pw_dir) >= (int)sizeof b)
		return NULL;
	return b;
}

/* path[0..l) is a home (HOME's or the passwd entry's) by (st_dev, st_ino),
** lstat: any other spelling of it too, which text and realpath miss: the
** firmlink /System/Volumes/Data$HOME, a bind mount (QA 1.57.0 LOW-D2) */
static int
res_home_ino(const char *path, size_t l)
{
	const char *h[2] = { getenv("HOME"), res_pw_home() };
	char b[PATH_MAX];
	struct stat a, st;
	int k;

	if (!l || l >= sizeof b)
		return 0;
	memcpy(b, path, l);
	b[l] = '\0';
	if (lstat(b, &a) != 0)
		return 0;
	for (k = 0; k < 2; k++)
		if (h[k] && h[k][0] == '/' && stat(h[k], &st) == 0 &&
		    st.st_dev == a.st_dev && st.st_ino == a.st_ino)
			return 1;
	return 0;
}

/* root is "/", $HOME or an ancestor of it, by real path (HOME and the
** passwd entry's): too wide to be a project, so none (#178). So is
** ~/.config or ~/Library, or a root inside one that is no git root below
** it: their apps keep tokens under any name (QA 1.55.0 LOW-14, #184).
** Then the same by inode, for another spelling of the home (LOW-D2). */
static int
res_wide(const char *root, int git)
{
	const char *h[2] = { getenv("HOME"), res_pw_home() }, *s;
	static const char *const app[2] = { ".config", "Library" };
	char rr[PATH_MAX], hr[PATH_MAX], d[PATH_MAX + 16];
	size_t l;
	int k, a;

	if (!realpath(root, rr))
		snprintf(rr, sizeof rr, "%s", root);
	if (!strcmp(rr, "/"))
		return 1;
	for (k = 0; k < 2; k++)
		if (h[k] && h[k][0] == '/')
		{
			const char *hb = realpath(h[k], hr) ? hr : h[k];

			if (res_under(hb, rr))
				return 1;
			for (a = 0; a < 2; a++)
			{
				l = (size_t)snprintf(d, sizeof d, "%s%s%s", hb,
				                     hb[strlen(hb) - 1] == '/' ? "" : "/",
				                     app[a]);
				if (!strncasecmp(rr, d, l) && (!rr[l] ||
				    (rr[l] == '/' && (!git || !rr[l + 1]))))
					return 1;
			}
			/* the home below rr by inode: rr and each tail of hb */
			for (s = hb; s; s = strchr(s + 1, '/'))
				if ((l = (size_t)snprintf(d, sizeof d, "%s%s", rr, s))
				    < sizeof d && res_home_ino(d, l))
					return 1;
		}
	if (res_home_ino(rr, strlen(rr)))
		return 1;
	/* rr at or in ~/.config or ~/Library by the home's inode */
	for (s = rr; (s = strchr(s, '/')); s++)
		for (a = 0; a < 2; a++)
		{
			l = strlen(app[a]);
			if (!strncasecmp(s + 1, app[a], l) && (!s[l + 1] ||
			    (s[l + 1] == '/' && (!git || !s[l + 2]))) &&
			    res_home_ino(rr, (size_t)(s - rr)))
				return 1;
		}
	return 0;
}

/* A dir of rp below the root's real path (rl bytes) is a home by inode: the
** root holds the home under a spelling res_wide's tails miss, a bind mount
** that renames a dir on the way (/home at /mnt/users, QA 1.58.0 LOW-D5).
** Only the file's own dirs are looked at, so it answers per file. */
static int
res_home_below(const char *rp, size_t rl)
{
	const char *s;

	for (s = rp + rl; (s = strchr(s + 1, '/')); )
		if (res_home_ino(rp, (size_t)(s - rp)))
			return 1;
	return 0;
}

/* ---- git (8.3) ---- */

static int
res_exec(const char *p)
{
	struct stat st;

	return stat(p, &st) == 0 && S_ISREG(st.st_mode) && access(p, X_OK) == 0;
}

/* 8.3's probe, no process run. On macOS /usr/bin/git is never a pick: the
** shim opens the install dialog without a developer dir, and with one, that
** dir's own git is found first. */
const char *
xr_git_bin(char *buf, size_t bufsz)
{
#ifdef __APPLE__
	static const char *const def[] = {
		"/Library/Developer/CommandLineTools/usr/bin/git",
		"/var/db/xcode_select_link",
		"/Applications/Xcode.app/Contents/Developer/usr/bin/git",
		"/opt/homebrew/bin/git", "/usr/local/bin/git", NULL
	};
#else
	/* 13.2 item 4 */
	static const char *const def[] = {"/usr/bin/git", "/usr/local/bin/git",
	                                  NULL};
#endif
	const char *const *v = xr_git_probe ? xr_git_probe : def;
	size_t k;

	for (k = 0; v[k]; k++)
	{
		char d[PATH_MAX];
		ssize_t l;

		if (!strcmp(v[k], "/var/db/xcode_select_link"))
		{
			/* step 2: usr/bin/git under the dir that link names */
			if ((l = readlink(v[k], d, sizeof d - 1)) <= 0)
				continue;
			d[l] = '\0';
			if (d[0] != '/' || snprintf(buf, bufsz, "%s/usr/bin/git", d)
			    >= (int)bufsz || !res_exec(buf))
				continue;
			return buf;
		}
		if (res_exec(v[k]))
			return snprintf(buf, bufsz, "%s", v[k]) < (int)bufsz ? buf
			       : NULL;
	}
	return NULL;
}

/* glibc 2.34+ closes the rest in the child; it is declared without
** _GNU_SOURCE (__USE_MISC, the default), so no configure check. */
#if defined(__GLIBC__) && defined(__USE_MISC) && \
    (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 34))
#define RES_CLOSEFROM 1
#else
#define RES_CLOSEFROM 0
#endif

#if !defined(POSIX_SPAWN_CLOEXEC_DEFAULT) && !RES_CLOSEFROM
/* Neither a spawn flag nor an action closes the rest: every fd >= 3 is
** marked close-on-exec first. The querying process is one-shot and execs
** nothing else. -1 when /proc/self/fd cannot be listed: git is not run. */
static int
res_cloexec(void)
{
	DIR *d = opendir("/proc/self/fd");
	struct dirent *e;
	int fd, f;

	if (!d)
		return -1;
	while ((e = readdir(d)))
		if ((fd = atoi(e->d_name)) >= 3 && fd != dirfd(d) &&
		    (f = fcntl(fd, F_GETFD)) >= 0)
			fcntl(fd, F_SETFD, f | FD_CLOEXEC);
	closedir(d);
	return 0;
}
#endif

struct res_run
{
	char out[RES_OUT_MAX + 1], err[RES_ERR_MAX + 1];
	size_t on, en;
	int status;
};

/* The running git's group, for the signal handler (3.7). */
static volatile sig_atomic_t res_pg;
static const int res_sigs[] = {SIGTERM, SIGINT, SIGHUP};

/* The querying process is ending: the group goes with it (3.7, #833). */
static void
res_sig(int sig)
{
	if (res_pg > 0)
		kill(-(pid_t)res_pg, SIGKILL);
	signal(sig, SIG_DFL);
	raise(sig);
}

static void
res_keep(char *b, size_t *bn, size_t cap, const char *s, ssize_t n)
{
	size_t k = (size_t)n < cap - *bn ? (size_t)n : cap - *bn;

	memcpy(b + *bn, s, k);
	*bn += k;
	b[*bn] = '\0';
}

/* 1 pid has exited, 0 not yet, -1 not ours to wait for; never reaps it: an
** unreaped leader keeps its group id from being reused */
static int
res_done(pid_t pid)
{
	siginfo_t si;

	memset(&si, 0, sizeof si);
	if (waitid(P_PID, (id_t)pid, &si, WEXITED | WNOHANG | WNOWAIT) != 0)
		return -1;
	return si.si_pid == pid;
}

/* Wait for pid by `until` (ms), else SIGTERM its group and give it 1 s;
** then SIGKILL the group, which also ends what the leader left behind
** (QA 1.57.0 LOW-D4), and only then reap it, at most 1 s more (#833).
** 0 exited (*st), 1 timed out. */
static int
res_reap(pid_t pid, long long until, int *st)
{
	long long grace;
	int d;

	while (!(d = res_done(pid)) && xr_now_ms() < until)
		poll(NULL, 0, 10);
	if (!d)
	{
		kill(-pid, SIGTERM);
		for (grace = xr_now_ms() + 1000;
		     !res_done(pid) && xr_now_ms() < grace;)
			poll(NULL, 0, 20);
	}
	if (d >= 0)
		kill(-pid, SIGKILL);
	res_pg = 0;	/* the group is ended: from the reap on its id is free */
	/* a git in uninterruptible I/O (a stalled mount) outlives SIGKILL: it is
	** left unreaped, to init when this one-shot process ends (QA 1.55.0
	** LOW-3) */
	for (grace = xr_now_ms() + 1000;
	     waitpid(pid, st, WNOHANG) == 0 && xr_now_ms() < grace;)
		poll(NULL, 0, 20);
	return d != 1;
}

/* One git run: argv as built, env exactly envp, stdin /dev/null, its own
** group (3.7), stdout and stderr kept to their caps and drained past them
** so git never blocks on a pipe. 0 ran (r->status), 1 timed out (the group
** ended), -1 not run. */
static int
res_run(char *const argv[], char *const envp[], long long until,
        struct res_run *r)
{
	posix_spawn_file_actions_t fa;
	posix_spawnattr_t at;
	struct sigaction sa, old[3];
	struct pollfd p[2];
	sigset_t set, omask;
	int po[2] = {-1, -1}, pe[2] = {-1, -1}, k, st = 0, timed = 0, rc;
	short fl = POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_SETSIGMASK |
	           POSIX_SPAWN_SETSIGDEF;
	pid_t pid;

	r->on = r->en = 0;
	r->out[0] = r->err[0] = '\0';
	r->status = -1;
#if !defined(POSIX_SPAWN_CLOEXEC_DEFAULT) && !RES_CLOSEFROM
	if (res_cloexec() != 0)
		return -1;
#endif
	if (pipe(po) != 0 || pipe(pe) != 0)
	{
		for (k = 0; k < 2; k++)
			if (po[k] >= 0)
				close(po[k]);
		return -1;
	}
	for (k = 0; k < 2; k++)
	{
		fcntl(po[k], F_SETFD, FD_CLOEXEC);
		fcntl(pe[k], F_SETFD, FD_CLOEXEC);
	}
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
	posix_spawn_file_actions_adddup2(&fa, po[1], 1);
	posix_spawn_file_actions_adddup2(&fa, pe[1], 2);
	posix_spawnattr_init(&at);
	/* no other fd of ours reaches git (macOS; glibc; else res_cloexec) */
#ifdef POSIX_SPAWN_CLOEXEC_DEFAULT
	fl |= POSIX_SPAWN_CLOEXEC_DEFAULT;
#elif RES_CLOSEFROM
	posix_spawn_file_actions_addclosefrom_np(&fa, 3);
#endif
	posix_spawnattr_setflags(&at, fl);
	posix_spawnattr_setpgroup(&at, 0);
	sigemptyset(&set);
	posix_spawnattr_setsigmask(&at, &set);
	sigaddset(&set, SIGPIPE);
	for (k = 0; k < 3; k++)
		sigaddset(&set, res_sigs[k]);
	posix_spawnattr_setsigdefault(&at, &set);
	/* no window where git runs and a SIGTERM would miss its group */
	sigprocmask(SIG_BLOCK, &set, &omask);
	rc = posix_spawn(&pid, argv[0], &fa, &at, argv, envp);
	if (rc == 0)
	{
		xr_res_spawned++;
		res_pg = pid;
		memset(&sa, 0, sizeof sa);
		sa.sa_handler = res_sig;
		for (k = 0; k < 3; k++)
			if (sigaction(res_sigs[k], NULL, &old[k]) != 0)
				old[k].sa_handler = SIG_IGN;	/* left alone */
			else if (old[k].sa_handler != SIG_IGN)
				sigaction(res_sigs[k], &sa, NULL);
	}
	sigprocmask(SIG_SETMASK, &omask, NULL);
	posix_spawn_file_actions_destroy(&fa);
	posix_spawnattr_destroy(&at);
	close(po[1]);
	close(pe[1]);
	p[0].fd = po[0];
	p[1].fd = pe[0];
	p[0].events = p[1].events = POLLIN;
	while (rc == 0 && (p[0].fd >= 0 || p[1].fd >= 0))
	{
		long long left = until - xr_now_ms();
		char b[4096];
		ssize_t n;

		if (left <= 0)
		{
			timed = 1;
			break;
		}
		if (poll(p, 2, (int)left) < 0)
		{
			if (errno == EINTR)
				continue;
			break;
		}
		for (k = 0; k < 2; k++)
		{
			if (p[k].fd < 0 || !p[k].revents)
				continue;
			if ((n = read(p[k].fd, b, sizeof b)) > 0)
			{
				if (k == 0)
					res_keep(r->out, &r->on, RES_OUT_MAX, b, n);
				else
					res_keep(r->err, &r->en, RES_ERR_MAX, b, n);
			}
			else if (n == 0 || errno != EINTR)
			{
				close(p[k].fd);
				p[k].fd = -1;
			}
		}
	}
	for (k = 0; k < 2; k++)
		if (p[k].fd >= 0)
			close(p[k].fd);
	if (rc != 0)
		return -1;
	timed = res_reap(pid, timed ? 0 : until, &st) || timed;
	sigprocmask(SIG_BLOCK, &set, &omask);
	for (k = 0; k < 3; k++)
		if (old[k].sa_handler != SIG_IGN)
			sigaction(res_sigs[k], &old[k], NULL);
	sigprocmask(SIG_SETMASK, &omask, NULL);
	r->status = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
	return timed;
}

static int
res_hex(const char *s, size_t n)
{
	size_t k;

	for (k = 0; k < n; k++)
		if (!A_HEX((unsigned char)s[k]))
			return 0;
	return 1;
}

/* the picker's short age of epoch second at: now, 22m, 3h, 2d (ago) */
static void
res_age(char *o, size_t osz, long long now, long long at)
{
	long long d = now > at ? now - at : 0;

	if (d < 60)
		snprintf(o, osz, "now");
	else
		snprintf(o, osz, "%lld%s ago", d < 3600 ? d / 60 : d < 86400
		         ? d / 3600 : d / 86400, d < 3600 ? "m" : d < 86400 ? "h"
		         : "d");
}

int
xr_git_parse(const char *s, size_t n, long long now, struct xr_resolved *r)
{
	const char *f[4], *ls[64];
	size_t fl[4], ll[64], i = 0, k, nl = 0;
	char who[1200], age[32];
	long long at = 0;

	for (k = 0; k < 3; k++)
	{
		const char *z = memchr(s + i, '\0', n - i);

		if (!z)
			return 0;
		f[k] = s + i;
		fl[k] = (size_t)(z - f[k]);
		i += fl[k] + 1;
	}
	f[3] = s + i;
	for (fl[3] = 0; i + fl[3] < n && s[i + fl[3]] != '\n'; fl[3]++)
		;
	i += fl[3];
	if ((fl[0] != 40 && fl[0] != 64) || !res_hex(f[0], fl[0]) ||
	    !fl[2] || fl[2] > 15)
		return 0;
	for (k = 0; k < fl[2]; k++)
	{
		if (!A_DIG((unsigned char)f[2][k]))
			return 0;
		at = at * 10 + (f[2][k] - '0');
	}
	xr_title(f[3], fl[3], r->title, sizeof r->title);
	res_age(age, sizeof age, now, at);
	k = (size_t)snprintf(who, sizeof who, "%.*s \xc2\xb7 %s \xc2\xb7 %.7s",
	                     (int)(fl[1] < 800 ? fl[1] : 800), f[1], age, f[0]);
	res_text(r->subtitle, who, k < sizeof who ? k : sizeof who - 1,
	         XR_RES_LINE);
	/* the stat: its rows, then the summary; past 14, the first 13 and it */
	while (i < n)
	{
		size_t e = i;

		while (e < n && s[e] != '\n')
			e++;
		if (e > i && nl < 64)
		{
			ls[nl] = s + i;
			ll[nl++] = e - i;
		}
		i = e + 1;
	}
	for (k = 0; k < nl && k < XR_RES_LINES; k++)
	{
		size_t j = nl > XR_RES_LINES && k == XR_RES_LINES - 1 ? nl - 1 : k;

		res_text(r->line[k], ls[j], ll[j], XR_RES_LINE);
	}
	r->nlines = (int)k;
	r->kind = "commit";
	r->state = "ok";
	return 1;
}

/* One URL, s[0..n): github.com is its host, want its whole path. The host
** is read from the authority only, as git and curl do: it ends at the first
** '/', '?' or '#' (scp form: the first ':' or '/'), its userinfo at its
** first '@' (QA 1.57.0 NIT-D1, 1.59.0 LOW-X7); an empty port is the default
** one, git+ssh and ssh+git are ssh (QA 1.61.0 NIT-X2) */
static int
res_gh_url(const char *s, size_t n, const char *want)
{
	static const char *const sch[6] = {"https://", "http://", "ssh://",
	                                   "git://", "git+ssh://", "ssh+git://"};
	const char *stop = ":/";	/* scp form: [user@]github.com:o/r */
	size_t wl = strlen(want), i = 0, h, e, k;

	for (k = 0; k < 6; k++)
		if (n > strlen(sch[k]) && !strncasecmp(s, sch[k], strlen(sch[k])))
		{
			i = strlen(sch[k]);
			stop = "/?#";
			break;
		}
	for (h = e = i; e < n && !strchr(stop, s[e]); e++)
		if ((unsigned char)s[e] <= ' ')
			return 0;
		else if (s[e] == '@' && h == i)
			h = e + 1;
	if (e == n || s[e] != stop[0] || e - h < 10 ||
	    strncasecmp(s + h, "github.com", 10))
		return 0;
	if (h + 10 < e)	/* a port: ':' and digits, or none */
	{
		if (s[h + 10] != ':')
			return 0;
		for (h += 11; h < e; h++)
			if (s[h] < '0' || s[h] > '9')
				return 0;
	}
	i = e + 1;
	if (n - i < wl || strncasecmp(s + i, want, wl))
		return 0;
	i += wl;
	if (n - i >= 4 && !strncasecmp(s + i, ".git", 4))
		i += 4;
	return i == n || (i + 1 == n && s[i] == '/');
}

/* key s[0..n) is url.<base>.insteadof */
static int
res_insteadof(const char *s, size_t n)
{
	return n >= 14 && !memcmp(s, "url.", 4) &&
	       !memcmp(s + n - 10, ".insteadof", 10);
}

#define RES_IO_MAX 64	/* url.<base>.insteadOf entries read */

int
xr_git_remote(const char *s, size_t n, const char *want)
{
	const char *z, *v, *y, *w, *b, *ik[RES_IO_MAX], *iv[RES_IO_MAX];
	char u[4096];
	size_t i, j, bl, kl, l, il[RES_IO_MAX], vl[RES_IO_MAX];
	int ni = 0, fa[RES_IO_MAX], k, m;

	/* the rewrites, and for each the first entry naming its base: git
	** orders them so (remote.c make_rewrite) */
	for (j = 0; j < n && (y = memchr(s + j, '\0', n - j)) != NULL;
	     j = (size_t)(y - s) + 1)
		if ((w = memchr(s + j, '\n', (size_t)(y - s) - j)) != NULL &&
		    res_insteadof(s + j, (size_t)(w - s) - j))
		{
			/* shortcut: past RES_IO_MAX of them no remote is GitHub's
			** (no spoofed match), raise it if a real config has more */
			if (ni == RES_IO_MAX)
				return 0;
			ik[ni] = s + j;
			il[ni] = (size_t)(w - s) - j;
			iv[ni] = w + 1;
			vl[ni] = (size_t)(y - w - 1);
			for (m = 0; m < ni && (il[m] != il[ni] ||
			     memcmp(ik[m], ik[ni], il[ni])); m++)
				;
			fa[ni++] = m;
		}
	/* "<key>\n<value>\0" entries; a key has no newline, a value may */
	for (i = 0; i < n && (z = memchr(s + i, '\0', n - i)) != NULL;
	     i = (size_t)(z - s) + 1)
	{
		if ((v = memchr(s + i, '\n', (size_t)(z - s) - i)) == NULL ||
		    res_insteadof(s + i, (size_t)(v - s) - i))
			continue;
		v++;
		l = (size_t)(z - v);
		/* git's URL: the longest url.<base>.insteadOf value that
		** starts it, replaced by <base>, once; an empty value starts
		** every URL; of equals, the base first named wins, then its
		** first value (remote.c alias_url; QA 1.61.0 LOW-X15, 1.63.0
		** LOW-X20) */
		for (m = -1, k = 0; k < ni; k++)
			if (vl[k] <= l && !memcmp(iv[k], v, vl[k]) &&
			    (m < 0 || vl[k] > vl[m] ||
			     (vl[k] == vl[m] && fa[k] < fa[m])))
				m = k;
		b = m < 0 ? NULL : ik[m] + 4;
		kl = m < 0 ? 0 : il[m] - 14;
		bl = m < 0 ? 0 : vl[m];
		/* shortcut: a rewritten URL over 4 KB is no match */
		if (!b ? res_gh_url(v, l, want)
		       : kl + l - bl <= sizeof u &&
		         (memcpy(u, b, kl), memcpy(u + kl, v + bl, l - bl),
		          res_gh_url(u, kl + l - bl, want)))
			return 1;
	}
	return 0;
}

/* 8.3's env into env[9] (HOME as the querying process has it, in
** home[PATH_MAX + 8]) and its argv prefix "git ... -C dir" into av: the
** argv count. */
static size_t
res_git_prep(char *git, char *dir, char *home, char *av[], char *env[])
{
	const char *h = getenv("HOME");
	size_t k, e = 0, a = 0;

	/* exactly 8.3's list */
	{
		static char e0[] = "GIT_CONFIG_NOSYSTEM=1",
		            e1[] = "GIT_CONFIG_GLOBAL=/dev/null",
		            e2[] = "GIT_OPTIONAL_LOCKS=0",
		            e3[] = "GIT_TERMINAL_PROMPT=0",
		            e4[] = "GIT_NO_LAZY_FETCH=1", e5[] = "PATH=/usr/bin:/bin",
		            e6[] = "LANG=en_US.UTF-8";
		char *v[] = {e0, e1, e2, e3, e4, e5, e6};

		for (k = 0; k < 7; k++)
			env[e++] = v[k];
		if (h && snprintf(home, PATH_MAX + 8, "HOME=%s", h) < PATH_MAX + 8)
			env[e++] = home;
		env[e] = NULL;
	}
	{
		/* 8.3's argv verbatim, plus log.showSignature=false: a repo's
		** log.showSignature and gpg.program would run that program on a
		** signed commit (#159's sentinel test) */
		static char g0[] = "--no-pager", c[] = "-c",
		            g1[] = "core.fsmonitor=", g2[] = "core.hooksPath=/dev/null",
		            g3[] = "protocol.allow=never", g4[] = "diff.external=",
		            g5[] = "color.ui=never", g6[] = "log.showSignature=false",
		            g7[] = "-C";
		char *v[] = {g0, c, g1, c, g2, c, g3, c, g4, c, g5, c, g6, g7};

		av[a++] = git;
		for (k = 0; k < sizeof v / sizeof *v; k++)
			av[a++] = v[k];
		av[a++] = dir;
	}
	return a;
}

/* GitCommitResolver (8.3): rev-parse, then show, under one 3 s deadline (300 ms light).
** gh, a commit URL's "<owner>/<repo>" when its SHA is short: config's
** remote URLs run between, and a repo none of them names is not that
** commit's (QA 1.55.0 LOW-1). */
static int
res_commit(const char *sha, const char *cwd, int live, int light,
           const char *gh, struct xr_resolved *r)
{
	static struct res_run run;	/* 68 KB: off the stack */
	char git[PATH_MAX], dir[PATH_MAX], rev[64], home[PATH_MAX + 8];
	char root[PATH_MAX], name[300], *av[40], *env[9];
	const char *b;
	size_t n = strlen(sha), k, a;
	long long until;
	int rc, foreign = 0;

	/* 8.3: checked again, 7-40 lowercase hex, so it is never an option */
	if (n < 7 || n > 40 || !res_hex(sha, n))
		return 0;
	r->kind = "commit";
	snprintf(r->subtitle, sizeof r->subtitle, "%.7s", sha);
	if (!live)
	{
		res_set(r, "ended", "Session ended");	/* v2.1 7.1 */
		return 1;
	}
	if (!xr_git_bin(git, sizeof git))
	{
		res_set(r, "no_git", "git is not installed");
		return 1;
	}
	if (cwd[0] != '/' || snprintf(dir, sizeof dir, "%s", cwd)
	    >= (int)sizeof dir)
	{
		res_set(r, "not_repo", "Not in a git repository");
		return 1;
	}
	snprintf(rev, sizeof rev, "%s^{commit}", sha);
	a = res_git_prep(git, dir, home, av, env);
	/* QA LOW-UQ1: light shares one 300 ms deadline across every call */
	until = xr_now_ms() + (light && !xr_noclock ? 300 : XR_GIT_MS);
	{
		static char s0[] = "rev-parse", s1[] = "--is-inside-work-tree";

		av[a] = s0;
		av[a + 1] = s1;
		av[a + 2] = NULL;
	}
	if ((rc = res_run(av, env, until, &run)) < 0)
		return 0;
	if (rc == 0 && (run.status != 0 || strcmp(run.out, "true\n")))
	{
		/* only git's own "not a git repository" (or a cwd gone) says so;
		** any other git error gives no line (QA 1.55.0 LOW-4) */
		if (run.status != 0 && !strstr(run.err, "not a git repository") &&
		    !strstr(run.err, "cannot change to"))
			return 0;
		res_set(r, "not_repo", "Not in a git repository");
		return 1;
	}
	if (rc == 0 && gh)
	{
		/* -z: a value's escaped newline cannot forge an entry (NIT-D1) */
		static char s0[] = "config", s1[] = "-z", s2[] = "--get-regexp",
		            s3[] = "^(remote\\..*\\.url|url\\..*\\.insteadof)$";

		av[a] = s0;
		av[a + 1] = s1;
		av[a + 2] = s2;
		av[a + 3] = s3;
		av[a + 4] = NULL;
		/* 1: no remote at all; a git error or the deadline: no line, never
		** not_commit or timeout. run.out (remote URLs can carry a token)
		** is only matched, never written anywhere. */
		if (res_run(av, env, until, &run) != 0 ||
		    (run.status != 0 && run.status != 1))
			return 0;
		foreign = !xr_git_remote(run.out, run.on, gh);
	}
	if (rc == 0 && !foreign)
	{
		static char s0[] = "show", s1[] = "--no-color", s2[] = "--no-ext-diff",
		            s3[] = "--no-textconv", s4[] = "--stat=80",
		            s5[] = "--stat-count=14",
		            s6[] = "--format=%H%x00%an%x00%at%x00%s",
		            s7[] = "--end-of-options";
		char *v[] = {s0, s1, s2, s3, s4, s5, s6, s7};

		for (k = 0; k < sizeof v / sizeof *v; k++)
			av[a + k] = v[k];
		av[a + k] = rev;	/* after --end-of-options: never an option */
		av[a + k + 1] = NULL;
		if ((rc = res_run(av, env, until, &run)) < 0)
			return 0;
	}
	if (rc == 1)
	{
		/* light never shows it (res_scan drops a timeout): one text */
		res_set(r, "timeout", "git timed out after 3 s");
		return 1;
	}
	if (!foreign)
	{
		if (run.status == 0 &&
		    xr_git_parse(run.out, run.on, (long long)time(NULL), r))
		{
			/* #502: on HEAD or not, under the same deadline; any other
			** answer (no HEAD yet, an error, the deadline) says neither */
			static char m0[] = "merge-base", m1[] = "--is-ancestor",
			            m2[] = "--end-of-options", m3[] = "HEAD";
			char *v[] = {m0, m1, m2, rev, m3, NULL};
			size_t sl = strlen(r->subtitle);

			memcpy(av + a, v, sizeof v);
			if (res_run(av, env, until, &run) == 0 &&
			    (run.status == 0 || run.status == 1))
				snprintf(r->subtitle + sl, sizeof r->subtitle - sl,
				         " \xc2\xb7 %son HEAD", run.status ? "not " : "");
			return 1;
		}
		if (strstr(run.err, " is ambiguous"))
		{
			res_set(r, "ambiguous", "Ambiguous short SHA");
			return 1;
		}
		/* git's own "unknown revision" or "expected commit type" (a tree,
		** a blob, a tag of one) only; a git that failed otherwise (a bad
		** .gitmodules, a missing blob) gives no line (LOW-4) */
		if (!strstr(run.err, "unknown revision") &&
		    !strstr(run.err, "expected commit type"))
			return 0;
	}
	(void)res_root(dir, root, sizeof root);
	b = strrchr(root, '/');
	res_text(name, b && b[1] ? b + 1 : root, strlen(b && b[1] ? b + 1 : root),
	         60);
	r->state = "not_commit";
	snprintf(r->title, sizeof r->title, "Not a commit in %s", name);
	return 1;
}

/* ---- GitHub issues and pulls via gh (#507) ---- */

int xr_res_github = 1;	/* dch.c: the xray_github config key */

/* An owner or repo name as it reaches gh's argv: 1-100 of [A-Za-z0-9._-],
** never starting with '-' or '.' */
static int
res_gh_name(const char *s, size_t n)
{
	return n && s[0] != '-' && s[0] != '.' && gh_name(s, n, 100);
}

int
xr_gh_repo(const char *s, size_t n, char *out, size_t cap)
{
	size_t e = n, b, m;

	if (e && s[e - 1] == '/')
		e--;
	if (e >= 4 && !strncasecmp(s + e - 4, ".git", 4))
		e -= 4;
	for (b = e; b && s[b - 1] != '/'; b--)
		;
	if (!b)
		return 0;
	for (m = b - 1; m && s[m - 1] != '/' && s[m - 1] != ':'; m--)
		;
	if (!res_gh_name(s + m, b - 1 - m) || !res_gh_name(s + b, e - b) ||
	    e - m >= cap)
		return 0;
	memcpy(out, s + m, e - m);
	out[e - m] = '\0';
	/* the whole URL is github.com's o/r, as the commit check reads it */
	return res_gh_url(s, n, out);
}

int
xr_gh_parse(const char *s, const char *repo, const char *num,
            struct xr_resolved *r)
{
	struct json_parser p;
	char title[XR_TITLE_MAX * 4 + 1], st[16], kind[8];
	size_t k, i, a;
	int t, ok = 0;

	memset(&p, 0, sizeof p);
	if (dch_json_parse(&p, s) != 0 || p.tok[0].kind != JSON_OBJECT ||
	    (t = dch_json_field(&p, 0, "number")) < 0 ||
	    p.tok[t].kind != JSON_PRIMITIVE ||
	    (size_t)(p.tok[t].end - p.tok[t].start) != strlen(num) ||
	    memcmp(s + p.tok[t].start, num, strlen(num)) ||
	    (t = dch_json_field(&p, 0, "state")) < 0 ||
	    p.tok[t].kind != JSON_STRING ||
	    dch_json_decode(&p, t, st, sizeof st) != 0 ||
	    (t = dch_json_field(&p, 0, "kind")) < 0 ||
	    p.tok[t].kind != JSON_STRING ||
	    dch_json_decode(&p, t, kind, sizeof kind) != 0 ||
	    (t = dch_json_field(&p, 0, "title")) < 0 ||
	    p.tok[t].kind != JSON_STRING)
		goto out;
	/* shortcut: a title past XR_TITLE_MAX * 4 bytes is no line (GitHub's
	** cap is 256 characters, inside it) */
	if (dch_json_decode(&p, t, title, sizeof title) != 0)
		goto out;
	for (k = 0; st[k]; k++)
		st[k] = (char)tolower((unsigned char)st[k]);
	if ((strcmp(st, "open") && strcmp(st, "closed") && strcmp(st, "merged")) ||
	    (strcmp(kind, "issue") && strcmp(kind, "pull")))
		goto out;
	/* the controls (and bidi ones) a title can hold become spaces */
	for (i = 0; title[i]; i += a)
		if ((a = xr_ctl_at(title + i, strlen(title + i))))
			memset(title + i, ' ', a);
		else
			(void)u8_next((const unsigned char *)title + i,
			              strlen(title + i), &a);
	res_text(r->title, title, strlen(title), XR_TITLE_MAX);
	snprintf(r->subtitle, sizeof r->subtitle, "%s \xc2\xb7 %s#%s", st, repo,
	         num);
	r->kind = kind[0] == 'i' ? "issue" : "pull";
	r->state = "ok";
	ok = 1;
out:
	dch_json_free(&p);
	return ok;
}

/* The first gh on PATH (absolute entries only) into buf, else NULL. */
static const char *
res_gh_bin(char *buf, size_t cap)
{
	const char *p = getenv("PATH"), *e;

	for (; p && *p; p = *e ? e + 1 : e)
	{
		e = p + strcspn(p, ":");
		if (p[0] == '/' && snprintf(buf, cap, "%.*s/gh", (int)(e - p), p)
		    < (int)cap && res_exec(buf))
			return buf;
	}
	return NULL;
}

/* The session repo's origin as github.com's "o/r", by 8.3's git */
static int
res_origin(const char *cwd, long long until, struct res_run *run, char *out,
           size_t cap)
{
	static char s0[] = "remote", s1[] = "get-url", s2[] = "origin";
	char git[PATH_MAX], dir[PATH_MAX], home[PATH_MAX + 8], *av[40], *env[9];
	size_t a, n;

	if (!xr_git_bin(git, sizeof git) || !cwd || cwd[0] != '/' ||
	    snprintf(dir, sizeof dir, "%s", cwd) >= (int)sizeof dir)
		return 0;
	a = res_git_prep(git, dir, home, av, env);
	av[a] = s0;
	av[a + 1] = s1;
	av[a + 2] = s2;
	av[a + 3] = NULL;
	/* run->out (a remote URL can carry a token) is only matched */
	if (res_run(av, env, until, run) != 0 || run->status != 0)
		return 0;
	for (n = run->on; n && (run->out[n - 1] == '\n' || run->out[n - 1] == '\r');)
		n--;
	return xr_gh_repo(run->out, n, out, cap);
}

/* a cache dir we may trust: a real dir of ours; too open: chmod 0700 */
static int
res_cache_dir_ok(const char *d)
{
	struct stat st;

	if (lstat(d, &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != getuid())
		return 0;
	return !(st.st_mode & 077) || chmod(d, 0700) == 0;
}

/* The disk cache of gh's answers (#508): $XDG_CACHE_HOME/dch/gh/<o>,<r>,<N>
** (names hold no ','), 0700 dir, 0600 files, the --jq answer or "none". A
** hit must be a regular file of ours, younger than 10 min (a "none": 2). */
static int
res_cache_path(char *out, size_t cap, const char *repo, const char *num,
               int mk)
{
	const char *x = getenv("XDG_CACHE_HOME"), *h = getenv("HOME");
	char dir[PATH_MAX], *p;
	size_t n;

	if (x && x[0] == '/')
		snprintf(dir, sizeof dir, "%s/dch/gh", x);
	else if (h && h[0] == '/')
		snprintf(dir, sizeof dir, "%s/.cache/dch/gh", h);
	else
		return 0;
	for (p = dir + 1; mk && (p = strchr(p, '/')); *p++ = '/')
	{
		*p = '\0';
		(void)mkdir(dir, 0700);
	}
	if (mk)
		(void)mkdir(dir, 0700);
	n = strlen(dir);
	/* dch/ and gh/ are checked (a symlink or a foreign dir: no cache) */
	p = dir + n - 3;
	if (!res_cache_dir_ok(dir))
		return 0;
	*p = '\0';
	if (!res_cache_dir_ok(dir))
		return 0;
	*p = '/';
	if ((size_t)snprintf(out, cap, "%s/%s,%s", dir, repo, num) >= cap)
		return 0;
	for (p = out + n + 1; *p; p++)
		*p = *p == '/' ? ',' : (char)tolower((unsigned char)*p);
	return 1;
}

/* 1: a fresh entry read into buf (NUL-ended; "none" is a negative one) */
static int
res_cache_get(const char *repo, const char *num, char *buf, size_t cap)
{
	char path[PATH_MAX];
	struct stat st;
	ssize_t n;
	time_t age;
	int fd;
	const char *tu = getenv("DCH_TEST_XRAY_UID");

	if (!res_cache_path(path, sizeof path, repo, num, 0) ||
	    lstat(path, &st) != 0 || !S_ISREG(st.st_mode) ||
	    st.st_uid != (tu ? (uid_t)atoi(tu) : getuid()) ||
	    st.st_size >= (off_t)cap)
		return 0;
	if ((fd = open(path, O_RDONLY | O_NOFOLLOW)) < 0)
		return 0;
	n = read(fd, buf, cap - 1);
	close(fd);
	if (n <= 0)
		return 0;
	buf[n] = '\0';
	age = time(NULL) - st.st_mtime;	/* a future stamp is not fresh */
	return age >= 0 && age < (strcmp(buf, "none") ? 600 : 120);
}

/* tmp + rename; any failure is silent */
static void
res_cache_put(const char *repo, const char *num, const char *s)
{
	char path[PATH_MAX], tmp[PATH_MAX + 32];
	size_t n = strlen(s);
	int fd;

	if (!res_cache_path(path, sizeof path, repo, num, 1))
		return;
	snprintf(tmp, sizeof tmp, "%s.%ld.tmp", path, (long)getpid());
	if ((fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600)) < 0)
		return;
	if (write(fd, s, n) != (ssize_t)n || close(fd) != 0 ||
	    rename(tmp, path) != 0)
		(void)unlink(tmp);
}

/* gh's answer for repo#num into r and the cache by 0 or 1 */
static int
res_gh_ask(char *const av[], char *const env[], long long until,
           struct res_run *run, const char *repo, const char *num,
           struct xr_resolved *r)
{
	int k;

	if (res_run(av, env, until, run) != 0 || run->status < 0)
		return 0;	/* a timeout or a kill is not cached */
	k = run->status == 0 && xr_gh_parse(run->out, repo, num, r);
	res_cache_put(repo, num, k ? run->out : "none");
	return k;
}

/* <=1.168.0 left "<lock>.<pid>.stale" crash litter; the fill never makes it now */
static void
res_unstale(const char *lock)
{
	char d[PATH_MAX], f[PATH_MAX + 8], *b;
	struct dirent *e;
	struct stat st;
	const char *tu = getenv("DCH_TEST_XRAY_UID");
	size_t n;
	DIR *dp;

	if (snprintf(d, sizeof d, "%s", lock) >= (int)sizeof d ||
	    !(b = strrchr(d, '/')))
		return;
	*b++ = '\0';
	n = strlen(b);
	if (!(dp = opendir(d)))
		return;
	while ((e = readdir(dp)))
	{
		const char *p = e->d_name + n;

		if (strncmp(e->d_name, b, n) || *p++ != '.' || !isdigit((unsigned char)*p))
			continue;
		while (isdigit((unsigned char)*p))
			p++;
		if (strcmp(p, ".stale") ||
		    snprintf(f, sizeof f, "%s/%s", d, e->d_name) >= (int)sizeof f ||
		    lstat(f, &st) != 0 || !S_ISREG(st.st_mode) ||
		    st.st_uid != (tu ? (uid_t)atoi(tu) : getuid()))
			continue;
		(void)unlink(f);
	}
	closedir(dp);
}

/* #522: a real gh takes about 0.9 s, so light never waits for it: a
** detached grandchild (its own session, no tty, stdio on /dev/null, no fd
** of ours) asks under the full deadline and fills the cache for the next
** draw. One fill per entry at a time (#646): flock on "<entry>.lock", held
** by the grandchild's fd for the whole fill, so the kernel drops it when
** the fill exits or dies and a leftover file is simply taken. The holder
** unlinks it while still holding it; a locker whose inode is no longer the
** path's lost to that fill. 1: a fill started or one runs; 0: none can
** (QA 1.114.0 LOW-US1). */
static int
res_fill(char *const av[], char *const env[], struct res_run *run,
         const char *repo, const char *num, struct xr_resolved *r)
{
	char path[PATH_MAX], lock[PATH_MAX + 8], cb[4096];
	struct stat st, sl;
	long k, max;
	pid_t pid;
	int fd, lk, ws = 0;

	if (!res_cache_path(path, sizeof path, repo, num, 1) ||
	    snprintf(lock, sizeof lock, "%s.lock", path) >= (int)sizeof lock)
		return 0;
	if ((lk = open(lock, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600)) < 0)
		return 0;
	if (flock(lk, LOCK_EX | LOCK_NB) != 0)
	{
		ws = errno == EWOULDBLOCK;	/* held: a fill runs */
		close(lk);
		return ws;
	}
	if (fstat(lk, &st) != 0 || lstat(lock, &sl) != 0 ||
	    st.st_ino != sl.st_ino || st.st_dev != sl.st_dev)
	{
		close(lk);	/* unlinked by a fill that just ended */
		return 1;
	}
	res_unstale(lock);
	/* a fill that ended between our cache miss and the open left its entry */
	if (res_cache_get(repo, num, cb, sizeof cb) &&
	    (!strcmp(cb, "none") || xr_gh_parse(cb, repo, num, r)))
	{
		(void)unlink(lock);
		close(lk);
		return 1;
	}
	if ((pid = fork()) < 0)
	{
		(void)unlink(lock);
		close(lk);
		return 0;
	}
	if (pid > 0)
	{
		close(lk);	/* the grandchild's fd holds the lock, not ours */
		while (waitpid(pid, &ws, 0) < 0 && errno == EINTR)
			;
		return WIFEXITED(ws) && WEXITSTATUS(ws) == 0;
	}
	if (setsid() < 0 || (pid = fork()) != 0)
	{
		if (pid <= 0)	/* setsid or fork failed: no fill holds it */
			(void)unlink(lock);
		_exit(pid <= 0);
	}
	if (lk < 3 && (lk = fcntl(lk, F_DUPFD_CLOEXEC, 3)) < 0)
		_exit(0);	/* the parent's /dev/null dup2 would drop it */
	if ((fd = open("/dev/null", O_RDWR)) >= 0)
		for (k = 0; k < 3; k++)
			(void)dup2(fd, (int)k);
	/* shortcut: closes fds below 4096 only, a one-shot --ref holds few */
	max = sysconf(_SC_OPEN_MAX);
	for (k = 3; k < (max > 0 && max < 4096 ? max : 4096); k++)
		if (k != lk)
			(void)close((int)k);
	(void)res_gh_ask(av, env, xr_now_ms() + XR_GIT_MS, run, repo, num, r);
	(void)unlink(lock);	/* still held: a waiter's inode check fails */
	_exit(0);
}

/* #N, repo#N, o/r#N or an issue/pull URL (o/r#N): `gh api` for its title
** and state, read-only, under XR_GIT_MS. The REST issues endpoint answers
** for an issue and a pull alike (a pull is an issue with pull_request), so
** one call serves a bare #N; --jq keeps the answer to four fields. No gh,
** no auth, no network, the deadline, not github.com, any odd answer: 0.
** light (#522) answers from the cache only; a miss starts res_fill and
** waits up to XR_GH_LIGHT_MS for its entry, or asks gh under it when no
** fill can run (an unusable cache: 1.113's path). */
static int
res_issue(const struct xr_span *sp, const char *cwd, int light,
          struct xr_resolved *r)
{
	static struct res_run run;	/* 68 KB: off the stack */
	static const char *const keep[] = {"PATH=", "HOME=", "XDG_CONFIG_HOME=",
		"GH_CONFIG_DIR=", "GH_TOKEN=", "GITHUB_TOKEN=",
		"DBUS_SESSION_BUS_ADDRESS=",	/* the Linux keyring's */
		/* behind a proxy or a private CA (QA 1.111.0 NIT-UP5) */
		"HTTPS_PROXY=", "HTTP_PROXY=", "NO_PROXY=", "https_proxy=",
		"http_proxy=", "no_proxy=", "SSL_CERT_FILE=", "SSL_CERT_DIR="};
	static char f0[] = "GH_PROMPT_DISABLED=1", f1[] = "GH_NO_UPDATE_NOTIFIER=1",
	            f2[] = "GH_NO_EXTENSION_UPDATE_NOTIFIER=1", f3[] = "NO_COLOR=1",
	            f4[] = "GH_PAGER=cat", f5[] = "GH_BROWSER=false",
	            f6[] = "BROWSER=false", f7[] = "GH_SPINNER_DISABLED=1",
	            a1[] = "api", a2[] = "--hostname", a3[] = "github.com",
	            a4[] = "--method", a5[] = "GET", a6[] = "--jq",
	            a7[] = "{number,title,state:(if .pull_request.merged_at then "
	                   "\"merged\" else .state end),kind:(if .pull_request "
	                   "then \"pull\" else \"issue\" end)}";
	extern char **environ;
	const char *t = xr_span_text(sp), *h = strchr(t, '#'), *sl;
	char gh[PATH_MAX], repo[208], num[16], path[256], *env[32], cb[4096];
	char *av[] = {gh, a1, a2, a3, a4, a5, a6, a7, path, NULL};
	char *fix[] = {f0, f1, f2, f3, f4, f5, f6, f7};
	size_t k, j, e = 0, nl;
	long long until = xr_now_ms() + XR_GIT_MS;

	if (!xr_res_github || !h)
		return 0;
	/* checked again before argv: the number digits only, no leading 0 */
	for (nl = 0; A_DIG((unsigned char)h[1 + nl]); nl++)
		;
	if (!nl || nl > 9 || h[1 + nl] || h[1] == '0')
		return 0;
	memcpy(num, h + 1, nl + 1);
	if (!res_gh_bin(gh, sizeof gh))
		return 0;
	sl = memchr(t, '/', (size_t)(h - t));
	if (sl)	/* o/r#N, a URL's too */
	{
		if (!res_gh_name(t, (size_t)(sl - t)) ||
		    !res_gh_name(sl + 1, (size_t)(h - sl - 1)))
			return 0;
		snprintf(repo, sizeof repo, "%.*s", (int)(h - t), t);
	}
	else if (!res_origin(cwd, until, &run, repo, sizeof repo) ||
	         (h > t && (strlen(strchr(repo, '/') + 1) != (size_t)(h - t) ||
	                    strncasecmp(strchr(repo, '/') + 1, t,
	                                (size_t)(h - t)))))
		return 0;	/* repo#N: only the origin's own repo */
	if (res_cache_get(repo, num, cb, sizeof cb))
	{
		if (!strcmp(cb, "none") || xr_gh_parse(cb, repo, num, r))
			return strcmp(cb, "none") != 0;
		/* a corrupt entry: asked again, then overwritten */
	}
	snprintf(path, sizeof path, "repos/%s/issues/%s", repo, num);
	for (k = 0; k < sizeof fix / sizeof *fix; k++)
		env[e++] = fix[k];
	for (k = 0; environ[k] && e < sizeof env / sizeof *env - 1; k++)
		for (j = 0; j < sizeof keep / sizeof *keep; j++)
			if (!strncmp(environ[k], keep[j], strlen(keep[j])))
			{
				env[e++] = environ[k];
				break;
			}
	env[e] = NULL;
	if (light)
	{
		/* most gh answers land well inside XR_GH_LIGHT_MS: shown at once */
		int ms = xr_noclock ? XR_GIT_MS : XR_GH_LIGHT_MS;	/* tests: #953 */

		if (!res_fill(av, env, &run, repo, num, r))
			return res_gh_ask(av, env, xr_now_ms() + ms, &run,
			                  repo, num, r);
		for (until = xr_now_ms() + ms; xr_now_ms() < until;)
		{
			(void)poll(NULL, 0, 50);
			if (res_cache_get(repo, num, cb, sizeof cb) &&
			    (!strcmp(cb, "none") || xr_gh_parse(cb, repo, num, r)))
				return strcmp(cb, "none") != 0;
		}
		return 0;
	}
	return res_gh_ask(av, env, until, &run, repo, num, r);
}

/* ---- files (v2.1 7.1, v1 7.3) ---- */

long
xr_ref_line(const char *text)
{
	const char *p = text + strcspn(text, ":#");
	long v = 0;
	int d;

	if (p[0] == ':')
		p++;
	else if (p[0] == '#' && p[1] == 'L')
		p += 2;
	else
		return 0;
	for (d = 0; d < 7 && A_DIG((unsigned char)p[d]); d++)
		v = v * 10 + (p[d] - '0');
	return v;
}

/* The deny list (#178), ASCII case-insensitive. 'p': a part of the path
** starts with it; 'd': a part (or parts, "a/b") equals it; on the name
** only, 'n': equals it, 's': ends in it, 'i': starts with it and has no
** dot. A guard against the common credential files, not a guarantee.
** res_file lifts '.claude' only where res_lift says: a git worktree in
** <repo>/.claude/worktrees/<name> (#184, QA 1.57.0 MED-D1). */
static const struct { char how; const char *s; } xr_deny[] = {
	/* env files, ssh, gpg, aws, the package managers' tokens (.env*) */
	{ 'p', ".env" }, { 'p', ".ssh" }, { 'p', ".gnupg" }, { 'p', ".aws" },
	{ 'p', ".netrc" }, { 'p', ".npmrc" }, { 'p', ".pypirc" },
	{ 'p', ".git-credentials" }, { 'p', ".yarnrc" },
	/* git internals: .git/config can hold https://user:token@ remotes */
	{ 'd', ".git" },
	/* cloud, container, agent and password stores, whole directories */
	{ 'd', ".kube" }, { 'd', ".docker" }, { 'd', ".azure" }, { 'd', ".oci" },
	{ 'd', ".claude" }, { 'd', ".codex" }, { 'd', ".config/gh" },
	{ 'd', ".config/gcloud" }, { 'd', ".gcloud" },
	{ 'd', ".password-store" },
	/* QA 1.55.0 LOW-14: maven, hub, 1Password, macOS shell sessions */
	{ 'd', ".m2" }, { 'd', ".config/hub" }, { 'd', ".config/op" },
	{ 'd', ".bash_sessions" },
	/* QA 1.57.0 LOW-D3: zsh sessions, Copilot's GitHub token, composer */
	{ 'd', ".zsh_sessions" }, { 'd', ".config/github-copilot" },
	{ 'd', ".composer/auth.json" },
	/* #963: containers' mounted tokens, age's private keys */
	{ 'd', "run/secrets" }, { 'd', "sops/age" },
	/* single token and password files */
	{ 'n', ".claude.json" }, { 'n', ".pgpass" }, { 'n', ".my.cnf" },
	{ 'n', ".vault-token" }, { 'n', ".htpasswd" }, { 'n', ".s3cfg" },
	{ 'n', "credentials" }, { 'n', "credentials.json" },
	{ 'n', "credentials.toml" }, { 'n', "credentials.db" },
	{ 'n', "application_default_credentials.json" },
	{ 'n', "secrets.yaml" }, { 'n', "secrets.yml" }, { 'n', "secrets.json" },
	/* LOW-14: terraform, yarn, gradle, rclone, boto, docker, X11 */
	{ 'n', "credentials.tfrc.json" }, { 'n', ".yarnrc.yml" },
	{ 'n', "gradle.properties" }, { 'n', "rclone.conf" }, { 'n', ".boto" },
	{ 'n', ".dockercfg" }, { 'n', ".Xauthority" },
	/* LOW-D3: Claude Code's token file (Linux), terraform, databricks, X11 */
	{ 'n', ".credentials.json" }, { 'n', ".terraformrc" },
	{ 'n', "terraform.rc" }, { 'n', ".databrickscfg" },
	{ 'n', "Xauthority" }, { 'n', ".ICEauthority" },
	/* #228: Codex's, composer's and others' tokens under a bare auth.json */
	{ 'n', "auth.json" },
	/* keys, certificates, keystores, keychains, terraform state */
	{ 's', ".pem" }, { 's', ".key" }, { 's', ".p12" }, { 's', ".pfx" },
	{ 's', ".p8" }, { 's', ".ppk" }, { 's', ".jks" }, { 's', ".keystore" },
	{ 's', ".keychain" }, { 's', ".keychain-db" }, { 's', ".tfstate" },
	{ 's', ".tfstate.backup" }, { 's', ".keyring" },
	/* shell and REPL history: .zsh_history, .psql_history, fish_history */
	{ 's', "history" },
	/* ssh keys: id_rsa, id_ed25519, never id_rsa.pub */
	{ 'i', "id_" },
};

/* path on the deny list, but for the parts lift has a bit for (part i:
** the one after the i-th '/' counted from the start; 0 for none) */
static int
xr_secret_at(const char *path, uint64_t lift)
{
	const char *c = path, *e, *s;
	size_t l, k, n, i;

	for (i = 0; *c; c = *e ? e + 1 : e, i++)
	{
		e = c + strcspn(c, "/");
		l = (size_t)(e - c);
		if (i < 64 && (lift >> i & 1))
			continue;
		for (k = 0; k < sizeof xr_deny / sizeof *xr_deny; k++)
		{
			s = xr_deny[k].s;
			n = strlen(s);
			if (xr_deny[k].how == 'p' ? l >= n && !strncasecmp(c, s, n)
			    : xr_deny[k].how == 'd' ?
			      !strncasecmp(c, s, n) && (!c[n] || c[n] == '/')
			    : *e ? 0	/* the rest: the name only */
			    : xr_deny[k].how == 'n' ? l == n && !strncasecmp(c, s, n)
			    : xr_deny[k].how == 's' ? l >= n && !strncasecmp(e - n, s, n)
			    : l > n && !strncasecmp(c, s, n) && !memchr(c, '.', l))
				return 1;
		}
	}
	return 0;
}

int
xr_secret_name(const char *path)
{
	return xr_secret_at(path, 0);
}

/* a 'd' entry starts at c */
static int
xr_deny_dir(const char *c)
{
	size_t k, n;

	for (k = 0; k < sizeof xr_deny / sizeof *xr_deny; k++)
	{
		n = strlen(xr_deny[k].s);
		if (xr_deny[k].how == 'd' &&
		    !strncasecmp(c, xr_deny[k].s, n) && (!c[n] || c[n] == '/'))
			return 1;
	}
	return 0;
}

/* The git file g (lstat as *st) of the worktree rr[0..e) as git writes it
** (QA 1.58.0 NIT-D2): "gitdir: " and a path into "<P>/.git/<x>", P the
** dir that holds the ".claude" at c or any dir above it (a nested
** worktree's is its main repo's), whole or as "../" up to P
** (worktree.useRelativePaths); <x> no empty, "." or ".." part; and
** <P>/.git a directory (lstat). The target is never followed: only P, a
** part of rr, is looked at. */
static int
res_wtgit(const char *g, const struct stat *st, const char *rr,
          const char *c, const char *e)
{
	char b[PATH_MAX + 16], d[PATH_MAX + 8];
	const char *t, *q;
	size_t pl, k = 0, l;
	ssize_t n = -1;
	struct stat ds;
	int fd;

	if ((fd = xr_seam_open(g, st)) >= 0)
	{
		n = read(fd, b, sizeof b);
		close(fd);
	}
	if (n <= 8 || (size_t)n >= sizeof b || !xr_gitfile(b, (size_t)n))
		return 0;
	while (n > 8 && (b[n - 1] == '\n' || b[n - 1] == '\r'))
		n--;	/* git trims CR and LF only: a space stays in the path */
	b[n] = '\0';
	t = b + 8;
	if (!*t || strlen(t) != (size_t)n - 8 || strpbrk(t, "\n\r") ||
	    b[n - 1] == ' ' || b[n - 1] == '\t')
		return 0;	/* a NUL, a second line, a blank end: git's dir
				** would not be the one checked below */
	if (t[0] == '/')
	{
		/* P: rr up to a '/' at or above the one before ".claude" */
		for (pl = (size_t)(c - rr); ; pl--)
		{
			if (rr[pl] == '/' && !strncmp(t, rr, pl) &&
			    !strncmp(t + pl, "/.git/", 6))
				break;
			if (!pl)
				return 0;
		}
		q = t + pl + 6;
	}
	else
	{
		/* k "../" from the worktree: 3 is its ".claude"'s dir */
		for (q = t; !strncmp(q, "../", 3); q += 3)
			k++;
		if (k < 3 || strncmp(q, ".git/", 5))
			return 0;
		q += 5;
		for (pl = (size_t)(e - rr); k && pl; )
			if (rr[--pl] == '/')
				k--;
		if (k)
			return 0;	/* above "/" */
	}
	if (!*q)
		return 0;
	for (; *q; q += l + (q[l] == '/'))
	{
		l = strcspn(q, "/");
		if (!l || (q[0] == '.' && (l == 1 || (l == 2 && q[1] == '.'))))
			return 0;
	}
	if (snprintf(d, sizeof d, "%.*s/.git", (int)pl, rr) >= (int)sizeof d)
		return 0;
	return lstat(d, &ds) == 0 && S_ISDIR(ds.st_mode);
}

/* The worktree exception (#184, narrowed by QA 1.57.0 MED-D1). A part
** ".claude" of rr (the root's real path) is no denied dir when it is
** followed by "worktrees/<name>", that "<...>/.claude/worktrees/<name>" is
** the root or a parent of it, its ".git" is a regular file (no symlink)
** that points into the .git dir of a repo above it (res_wtgit: a git
** worktree, what Claude Code makes there), and
** the typed root ends in the same parts from that ".claude" on. Only those
** parts are lifted; every other part, above the root, the root itself and
** below it, keeps the whole list, and res_home_deny still refuses a
** worktree in the home's .claude. The lifted parts, as xr_secret_at's bits:
** the typed root's returned, the real one's in *lr. shortcut: a part past
** the 63rd is never lifted (refused); no real tree is that deep. */
static uint64_t
res_lift(const char *root, const char *rr, uint64_t *lr)
{
	static const char wt[] = ".claude/worktrees/";
	char g[PATH_MAX + 8];
	const char *c, *e;
	size_t tl = strlen(root), l, i = 0, j;
	uint64_t lt = 0;
	struct stat st;

	*lr = 0;
	for (c = rr; (c = strchr(c, '/')); c++)
	{
		if (++i >= 64 || strncasecmp(c + 1, wt, sizeof wt - 1))
			continue;	/* c + 1 starts part i */
		e = c + sizeof wt;
		if (!*e || *e == '/')
			continue;
		e += strcspn(e, "/");	/* the end of <name> */
		l = strlen(c + 1);	/* ".claude/..." to the end of rr */
		if (tl <= l || root[tl - l - 1] != '/' ||
		    strncasecmp(root + tl - l, c + 1, l) ||
		    snprintf(g, sizeof g, "%.*s/.git", (int)(e - rr), rr)
		    >= (int)sizeof g || lstat(g, &st) != 0 ||
		    !S_ISREG(st.st_mode) || !res_wtgit(g, &st, rr, c, e))
			continue;
		for (j = 0, e = root; e < root + tl - l; e++)
			j += *e == '/';
		if (j < 64)
		{
			*lr |= (uint64_t)1 << i;
			lt |= (uint64_t)1 << j;
		}
	}
	return lt;
}

/* c, a part of a path, is the folder ".claude" */
static int
rf_claude_at(const char *c)
{
	return !strncasecmp(c, ".claude/", 8);
}

/* path in a denied directory of the home (~/.claude, ~/.config/gh, ...),
** whatever the project root: HOME and the passwd entry's home, each as
** given and as its real path, without regard to case (#184), then any
** spelling of it by inode (LOW-D2). md: but for ~/.claude (--read-file's
** exception, #963); X-ray has none. */
static int
res_home_deny(const char *path, int md)
{
	const char *h[2] = { getenv("HOME"), res_pw_home() }, *c;
	char hr[PATH_MAX];
	size_t l;
	int k;

	for (k = 0; k < 4; k++)
	{
		c = h[k / 2];
		if (!c || c[0] != '/' || ((k & 1) && !(c = realpath(c, hr))))
			continue;
		for (l = strlen(c); l && c[l - 1] == '/'; l--)
			;
		if (!strncasecmp(path, c, l) && path[l] == '/' &&
		    !(md && rf_claude_at(path + l + 1)) &&
		    xr_deny_dir(path + l + 1))
			return 1;
	}
	for (c = path; (c = strchr(c, '/')); c++)
		if (!(md && rf_claude_at(c + 1)) && xr_deny_dir(c + 1) &&
		    res_home_ino(path, (size_t)(c - path)))
			return 1;
	return 0;
}

void
xr_file_lines(const char *s, size_t n, long line, struct xr_resolved *r)
{
	size_t i, total = 0, start = 0, ln = 0;

	for (i = 0; i < n; i++)
		total += s[i] == '\n';
	total += n && s[n - 1] != '\n';
	/* line N seventh, the window kept whole at either end */
	if (line > 7)
		start = (size_t)line - 7;
	if (total > XR_RES_LINES && start > total - XR_RES_LINES)
		start = total - XR_RES_LINES;
	if (total <= XR_RES_LINES)
		start = 0;
	r->nlines = 0;
	r->first = (long)start + 1;
	for (i = 0; i < n && r->nlines < XR_RES_LINES; ln++)
	{
		size_t e = i;

		while (e < n && s[e] != '\n')
			e++;
		if (ln >= start)
			res_text(r->line[r->nlines++], s + i,
			         e - i - (e > i && s[e - 1] == '\r'), XR_RES_LINE);
		i = e + 1;
	}
}

/* FileResolver: the key's path, inside the project (the cwd's git root,
** else the cwd; none when that is /, $HOME or above, or ~/.config or
** ~/Library) by its text and again by realpath; never a denied name, on
** either whole path, nor a denied dir of the home; lstat a regular file
** with one link, at most 2 MB, opened through the seam. Outside the
** project nothing is touched, so no TCC prompt (QA D), unless a symlinked
** dir inside points out: realpath follows it, then refuses. A git
** worktree in <repo>/.claude/worktrees/<name> has that one ".claude" part
** lifted, on both paths (res_lift, #184, QA 1.57.0 MED-D1). */
static int
res_file(const char *key, const char *text, const char *cwd, int light,
         struct xr_resolved *r)
{
	char p[PATH_MAX], root[PATH_MAX], rp[PATH_MAX], rr[PATH_MAX];
	char shown[PATH_MAX + 32], *buf;
	const char *h = getenv("HOME"), *rel, *base;
	long line = xr_ref_line(text);
	struct stat st;
	ssize_t got;
	size_t n = 0;
	uint64_t lt = 0, lr = 0;
	int fd, git;

	if (cwd[0] != '/' || strlen(cwd) >= PATH_MAX)
		return 0;
	if (key[0] == '~')
	{
		if (!h || h[0] != '/' || snprintf(p, sizeof p, "%s%s", h, key + 1)
		    >= (int)sizeof p)
			return 0;
	}
	else if (key[0] != '/' || snprintf(p, sizeof p, "%s", key)
	         >= (int)sizeof p)
		return 0;
	r->kind = "file";
	git = res_root(cwd, root, sizeof root);
	/* shown: relative to the cwd, else the root, else whole */
	rel = res_under(p, cwd);
	snprintf(shown, sizeof shown, "%s", rel && *rel ? rel
	         : (rel = res_under(p, root)) && *rel ? rel : p);
	res_text(r->subtitle, shown, strlen(shown), XR_RES_LINE);
	if (res_wide(root, git) || !res_under(p, root))
	{
		res_set(r, "outside_project", "Outside this session's project");
		return 1;
	}
	/* rr: the root's real path, "" when it has none */
	if (!realpath(root, rr))
		rr[0] = '\0';
	else if (git)
		lt = res_lift(root, rr, &lr);
	if (xr_secret_at(p, lt) || res_home_deny(p, 0))
	{
		res_set(r, "secret_name", "Not previewed: may hold secrets");
		return 1;
	}
	/* no deadline on lstat, realpath or read (QA 1.55.0 LOW-3, #206): only
	** a helper process could bound an uninterruptible wait, and it would be
	** left stuck instead; an interruptible one ends with the caller's
	** SIGTERM, and res_root has already walked the same mount */
	if (lstat(p, &st) != 0 && light && errno == ENOENT)
	{
		/* #500: its own state, so a client need not parse the subtitle;
		** #510: only when the nearest existing parent is really inside
		** (a symlinked dir out must not tell what lies beyond it) */
		char *sl;

		strcpy(rp, p);
		while ((sl = strrchr(rp, '/')) && sl > rp &&
		       (*sl = '\0', lstat(rp, &st) != 0 && errno == ENOENT))
			;
		if (!rr[0] || !(realpath(rp, shown) ? !!res_under(shown, rr)
		                                    : res_dangle_in(rp, rr)))
		{
			res_set(r, "outside_project",
			        "Outside this session's project");
			return 1;
		}
		res_set(r, "missing", "Missing");
		return 1;
	}
	if (lstat(p, &st) != 0 || !S_ISREG(st.st_mode))
		return 0;	/* gone, a symlink, a FIFO, a dir: no block */
	if (!realpath(p, rp) || !rr[0])
		return 0;
	/* a hard link's other names can lie outside: the boundary's answer;
	** so is a home below the root in another spelling (LOW-D5) */
	if (!res_under(rp, rr) || st.st_nlink > 1 ||
	    res_home_below(rp, strlen(rr)))
	{
		res_set(r, "outside_project", "Outside this session's project");
		return 1;
	}
	if (xr_secret_at(rp, lr) || res_home_deny(rp, 0))
	{
		res_set(r, "secret_name", "Not previewed: may hold secrets");
		return 1;
	}
	if (light)
	{
		/* #500: stat alone, the file is never opened */
		struct tm tm;
		char when[40];

		gmtime_r(&st.st_mtime, &tm);
		strftime(when, sizeof when, "%Y-%m-%d %H:%M UTC", &tm);
		snprintf(shown + strlen(shown), sizeof shown - strlen(shown),
		         " \xc2\xb7 modified %s", when);
		res_text(r->subtitle, shown, strlen(shown), XR_RES_LINE);
		res_text(r->title, strrchr(p, '/') + 1, strlen(strrchr(p, '/') + 1),
		         XR_TITLE_MAX);
		r->state = "ok";
		return 1;
	}
	if ((uint64_t)st.st_size > XR_RES_FILE)
	{
		res_set(r, "too_large", "Not previewed: over 2 MB");
		return 1;
	}
	/* the real path, and only the inode lstat saw (the seam checks) */
	if ((fd = xr_seam_open(rp, &st)) < 0)
		return 0;
	if (!(buf = malloc(XR_RES_FILE + 1)))
	{
		close(fd);
		return 0;
	}
	while (n <= XR_RES_FILE &&
	       ((got = read(fd, buf + n, XR_RES_FILE + 1 - n)) > 0 ||
	        (got < 0 && errno == EINTR)))
		n += got > 0 ? (size_t)got : 0;
	close(fd);
	if (n > XR_RES_FILE)
		res_set(r, "too_large", "Not previewed: over 2 MB");
	else
	{
		/* a NUL in the first 8000 bytes (git's test): binary, said in the
		** subtitle, no lines of U+FFFD (QA 1.55.0 NIT-2) */
		int bin = memchr(buf, '\0', n < 8000 ? n : 8000) != NULL;

		base = strrchr(p, '/') + 1;
		r->state = "ok";
		res_text(r->title, base, strlen(base), XR_TITLE_MAX);
		if (bin)
			snprintf(shown + strlen(shown), sizeof shown - strlen(shown),
			         " \xc2\xb7 binary");
		else if (line > 0)
			snprintf(shown + strlen(shown), sizeof shown - strlen(shown),
			         " \xc2\xb7 line %ld", line);
		if (bin || line > 0)
			res_text(r->subtitle, shown, strlen(shown), XR_RES_LINE);
		if (bin)
			r->first = 1;
		else
			xr_file_lines(buf, n, line, r);
	}
	free(buf);
	return 1;
}

/* ---- --read-file (#963) ---- */

/* A person clicks a path that an agent's output named: X-ray's deny rules
** hold on the path as given, on the real one and on the opened file's, but
** no project does. The session's root is here for res_lift only. */
struct rf_root
{
	char root[PATH_MAX], rr[PATH_MAX];
	uint64_t lt, lr;
};

/* xr_secret_at's bits for the folders ".claude" of path (never its name) */
static uint64_t
rf_claude(const char *path)
{
	uint64_t lift = 0;
	const char *c = path;
	int i;

	for (i = 0; i < 64 && (path = strchr(c, '/')); i++, c = path + 1)
		if (rf_claude_at(c))
			lift |= (uint64_t)1 << i;
	return lift;
}

/* One of v[0..n) (the given path, the real one, the opened one, as far as
** they are known) is on X-ray's deny list. The one exception, for ".md"
** files in a .claude folder, holds only while all of them end in ".md":
** a notes.md that leads to settings.json has none. */
static int
rf_denied(const struct rf_root *w, const char *const v[], int n)
{
	int k, md = 1;
	uint64_t lift;
	size_t l;

	for (k = 0; k < n; k++)
		if ((l = strlen(v[k])) < 3 || strcmp(v[k] + l - 3, ".md"))
			md = 0;
	for (k = 0; k < n; k++)
	{
		/* the bits count the root's own parts: only a path in it has them */
		lift = !res_under(v[k], k ? w->rr : w->root) ? 0
		       : k ? w->lr : w->lt;
		if (md)
			lift |= rf_claude(v[k]);
		if (xr_secret_at(v[k], lift) || res_home_deny(v[k], md))
			return 1;
	}
	return 0;
}

/* Linux's /proc/self/environ says it is a regular file. No other system
** keeps a file one would read here, so no #ifdef. */
static int
rf_sys(const char *p)
{
	return res_under(p, "/proc") || res_under(p, "/sys") ||
	       res_under(p, "/dev");
}

/* given as an absolute path in p, its "//", "/./" and last '/' gone, so
** that a rule of two parts (".config/gh") meets it as one writes it. A ".."
** stays: only the real path tells where it leads. 0, or -1 with errno. */
static int
rf_path(const char *given, const char *cwd, char p[PATH_MAX])
{
	char b[2 * PATH_MAX];
	const char *h = getenv("HOME"), *s;
	size_t n = 0, l;

	errno = ENOENT;
	if (given[0] == '~')	/* "~name" is nobody's home here */
		cwd = given[1] == '/' ? h : NULL;
	if (given[0] != '/' && (!cwd || cwd[0] != '/'))
		return -1;
	if (snprintf(b, sizeof b, "%s/%s", given[0] == '/' ? "" : cwd,
	             given + (given[0] == '~')) >= (int)sizeof b)
	{
		errno = ENAMETOOLONG;
		return -1;
	}
	for (s = b; *s; s += l)
	{
		s += strspn(s, "/");
		l = strcspn(s, "/");
		if (!l || (l == 1 && *s == '.'))
			continue;
		if (n + 1 + l >= PATH_MAX)
		{
			errno = ENAMETOOLONG;
			return -1;
		}
		p[n++] = '/';
		memcpy(p + n, s, l);
		n += l;
	}
	if (!n)
		p[n++] = '/';
	p[n] = '\0';
	return 0;
}

/* p has no real path: that of its nearest folder that has one, with the
** rest of p behind it. */
static int
rf_nearest(const char *p, char rp[PATH_MAX])
{
	char d[PATH_MAX], *sl;
	size_t l;

	strcpy(d, p);
	while ((sl = strrchr(d, '/')) && sl > d)
	{
		*sl = '\0';
		if (!realpath(d, rp))
			continue;
		l = strlen(rp);
		return snprintf(rp + l, PATH_MAX - l, "%s", p + (sl - d))
		       < (int)(PATH_MAX - l) ? 0 : -1;
	}
	return -1;
}

/* The path of the file open at fd */
int
xr_fd_path(int fd, char *op)
{
#ifdef F_GETPATH
	return fcntl(fd, F_GETPATH, op) == 0 && op[0] == '/' ? 0 : -1;
#else
	char l[40];
	ssize_t n;

	snprintf(l, sizeof l, "/proc/self/fd/%d", fd);
	n = readlink(l, op, PATH_MAX - 1);
	if (n <= 0 || op[0] != '/')
		return -1;
	op[n] = '\0';
	return 0;
#endif
}

/* {"ok":false}'s code for an errno */
static const char *
rf_code(int e)
{
	return e == ENOENT || e == ENOTDIR || e == ELOOP || e == ENAMETOOLONG
	       ? "not_found" : "no_permission";
}

static const char rf_notreg[] = "Not a regular file with one name";

/* Open rp (a real path) to read: a regular file with one link, never
** through a symlink, never waiting. The fd with *st and its own path in op;
** or -1 with *code and *msg. What the path's names say is the caller's. */
static int
rf_open(const char *rp, struct stat *st, char op[PATH_MAX],
        const char **code, const char **msg)
{
	int fd, named;

	/* a FIFO's writer or a device would notice even an open */
	if (lstat(rp, st) == 0 && !S_ISREG(st->st_mode) && !S_ISLNK(st->st_mode))
	{
		*code = "not_regular";
		*msg = rf_notreg;
		return -1;
	}
	if (getenv("DCH_TEST_READ_STOP"))	/* tests: swap the file here */
		(void)raise(SIGSTOP);
	fd = open(rp, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC | O_NOCTTY);
	if (fd < 0)
	{
		*code = rf_code(errno);
		*msg = strerror(errno);
		return -1;
	}
	/* the path first: one link after it means that it was no deleted
	** file's, which Linux writes as "<path> (deleted)" */
	named = xr_fd_path(fd, op);
	if (fstat(fd, st) == 0 && S_ISREG(st->st_mode) && st->st_nlink == 1 &&
	    named == 0)
		return fd;
	*code = "not_regular";
	*msg = rf_notreg;
	close(fd);
	return -1;
}

/* fd's first XR_READ_MAX bytes at most into b (that size), *st afresh; *n
** of them are the text, *cut when that is not the whole file: then up to
** the last line end, or without one to the last whole character. 1, 0 when
** it is no text, -1 with errno. */
static int
rf_text(int fd, struct stat *st, char *b, size_t *n, int *cut)
{
	size_t k = 0, e;
	ssize_t got = 0;

	while (k < XR_READ_MAX &&
	       ((got = read(fd, b + k, XR_READ_MAX - k)) > 0 ||
	        (got < 0 && errno == EINTR)))
		k += got > 0 ? (size_t)got : 0;
	if (k < XR_READ_MAX && got < 0)
		return -1;
	/* it may have grown since the open */
	if (fstat(fd, st) < 0)
		return -1;
	*cut = (uint64_t)st->st_size > k;
	if (*cut && k)
	{
		/* a character cut in two is none of the file's faults */
		for (e = k - 1; e && k - e < 4 &&
		     ((unsigned char)b[e] & 0xc0) == 0x80; e--)
			;
		if ((unsigned char)b[e] >= 0xc0 &&
		    k - e < ((unsigned char)b[e] >= 0xf0 ? 4u
		             : (unsigned char)b[e] >= 0xe0 ? 3u : 2u))
			k = e;
	}
	if (!dch_utf8_ok((const unsigned char *)b, k))	/* nor with a NUL */
		return 0;
	for (e = k; *cut && e; e--)
		if (b[e - 1] == '\n')
		{
			k = e;
			break;
		}
	*n = k;
	return 1;
}

int
xr_read_no(FILE *f, const char *code, const char *msg)
{
	fprintf(f, "{\"schema\":1,\"ok\":false,\"code\":\"%s\",\"message\":",
	        code);
	xr_put_str(f, msg);
	fputs("}\n", f);
	return 1;
}

/* The answer for text t[n], from the file op: 1, or -1 with errno and
** nothing written. */
static int
rf_put(FILE *f, const char *op, const struct stat *st, int cut,
       const char *t, size_t n)
{
	char *q = malloc(6 * n + 3);

	if (!q || dch_json_quote(q, 6 * n + 3, t) == SIZE_MAX)
	{
		free(q);
		errno = ENOMEM;
		return -1;
	}
	fputs("{\"schema\":1,\"ok\":true,\"path\":", f);
	xr_put_str(f, op);
	fprintf(f, ",\"size\":%lld,\"mtime\":%lld,\"cut\":%s,\"text\":%s}\n",
	        (long long)st->st_size, (long long)st->st_mtime,
	        cut ? "true" : "false", q);
	free(q);
	return 1;
}

/* The rules on v[n - 1], the newest known path, with those before it: 1
** when they refuse it, the answer written. */
static int
rf_refused(FILE *f, const struct rf_root *w, const char *const v[], int n)
{
	if (rf_denied(w, v, n))
		return xr_read_no(f, "secret_name", "Not shown: may hold secrets");
	return rf_sys(v[n - 1]) ? xr_read_no(f, "not_regular", rf_notreg) : 0;
}

int
xr_read_file(FILE *f, const char *given, const char *cwd)
{
	static struct rf_root w;
	char p[PATH_MAX], rp[PATH_MAX], op[PATH_MAX], *b;
	const char *const v[3] = { p, rp, op };
	const char *code, *msg;
	struct stat st;
	size_t n = 0;
	int fd, e, r, cut = 0;

	if (rf_path(given, cwd, p) < 0)
		return xr_read_no(f, rf_code(errno), strerror(errno));
	memset(&w, 0, sizeof w);
	if (res_root(cwd, w.root, sizeof w.root) && realpath(w.root, w.rr))
		w.lt = res_lift(w.root, w.rr, &w.lr);
	/* by its name alone first: the answer does not tell whether a file one
	** may not see is there */
	if (rf_refused(f, &w, v, 1))
		return 1;
	if (!realpath(p, rp))
	{
		e = errno;
		return (rf_nearest(p, rp) == 0 && rf_refused(f, &w, v, 2)) ||
		       xr_read_no(f, rf_code(e), strerror(e));
	}
	if (rf_refused(f, &w, v, 2))
		return 1;
	if ((fd = rf_open(rp, &st, op, &code, &msg)) < 0)
		return xr_read_no(f, code, msg);
	/* a folder of rp swapped for a link since then leads elsewhere */
	if (rf_refused(f, &w, v, 3))
	{
		close(fd);
		return 1;
	}
	errno = ENOMEM;
	r = (b = malloc(XR_READ_MAX + 1)) ? rf_text(fd, &st, b, &n, &cut) : -1;
	if (r > 0)
	{
		b[n] = '\0';
		r = rf_put(f, op, &st, cut, b, n);
	}
	e = errno;
	close(fd);
	if (r < 0)
		(void)xr_read_no(f, rf_code(e), strerror(e));
	else if (!r)
		(void)xr_read_no(f, "not_text", "Not UTF-8 text");
	free(b);
	return r <= 0;
}

/* ---- --tail (#969) ---- */

int
xr_tail_none(FILE *f)
{
	return xr_read_no(f, "not_found", "No such shell or subagent now");
}

int
xr_tail_file(FILE *f, const char *path, const struct stat *id)
{
	char op[PATH_MAX], *b, *u;
	const char *code, *msg;
	struct stat st;
	size_t n = 0, want, k = 0, l, o = 0;
	ssize_t got = 1;
	off_t at;
	int fd, e, r = -1;

	if ((fd = rf_open(path, &st, op, &code, &msg)) < 0)
	{
		if (lstat(path, &st) == 0 && S_ISLNK(st.st_mode))
			return xr_read_no(f, "not_regular", rf_notreg);
		return !strcmp(code, "not_found") ? xr_tail_none(f)
		       : xr_read_no(f, code, msg);
	}
	/* another file under that name, or a folder of it that is a link, or
	** made by another user, who can own /tmp/claude-<uid> on a shared host */
	if (id ? st.st_dev != id->st_dev || st.st_ino != id->st_ino
	       : strcmp(op, path) != 0 || st.st_uid != getuid())
	{
		close(fd);
		return xr_read_no(f, "not_regular", rf_notreg);
	}
	at = st.st_size > (off_t)XR_TAIL_MAX ? st.st_size - (off_t)XR_TAIL_MAX
	     : 0;
	want = (size_t)(st.st_size - at);
	b = malloc(XR_TAIL_MAX + 1);
	u = malloc(3 * XR_TAIL_MAX + 1);	/* a U+FFFD has 3 bytes */
	errno = ENOMEM;
	while (b && u && n < want &&
	       ((got = pread(fd, b + n, want - n, at + (off_t)n)) > 0 ||
	        (got < 0 && errno == EINTR)))
		n += got > 0 ? (size_t)got : 0;
	if (b && u && got >= 0)
	{
		if (at && n)
		{
			const char *nl = memchr(b, '\n', n);

			/* one line end, the last byte: the end of a line longer
			** than the window, which is shown, not "" */
			if (nl && nl + 1 < b + n)
				k = (size_t)(nl + 1 - b);
			else
				while (k < 3 && k < n &&
				       ((unsigned char)b[k] & 0xc0) == 0x80)
					k++;
		}
		for (; k < n; k += l ? l : 1)
		{
			l = b[k] ? dch_utf8_len((unsigned char *)b + k, n - k) : 0;
			memcpy(u + o, l ? b + k : "\xef\xbf\xbd", l ? l : 3);
			o += l ? l : 3;
		}
		u[o] = '\0';
		r = rf_put(f, op, &st, at > 0, u, o);
	}
	e = errno;
	close(fd);
	if (r < 0)
		(void)xr_read_no(f, rf_code(e), strerror(e));
	free(b);
	free(u);
	return r < 0;
}

static int
res_ref(const struct xr_span *sp, const char *text, const char *cwd,
        int live, int light, struct xr_resolved *r)
{
	memset(r, 0, sizeof *r);
	if (sp->shape == XR_COMMIT)
	{
		/* url_kind made it: https://github.com/<o>/<r>/commit/<sha>. A full
		** 40-hex name is that commit in any repo: only a short one can
		** match an unrelated local commit, so only it is checked (LOW-1
		** ruling). */
		const char *u = strstr(text, "https://github.com/");
		const char *o = u ? u + 19 : "", *e = strchr(o, '/');
		char gh[160];

		e = e ? strchr(e + 1, '/') : NULL;
		if (u && (!e || snprintf(gh, sizeof gh, "%.*s", (int)(e - o), o)
		          >= (int)sizeof gh))
			return 0;
		return res_commit(sp->full, cwd ? cwd : "", live, light,
		                  u && strlen(sp->full) < 40 ? gh : NULL, r);
	}
	if (sp->shape == XR_FILE)
		return res_file(xr_span_text(sp), text, cwd ? cwd : "", light, r);
	if (sp->shape == XR_ISSUE || sp->shape == XR_PULL)
		return res_issue(sp, cwd, light, r);
	return 0;
}

int
xr_res_ref(const struct xr_span *sp, const char *text, const char *cwd,
           int live, struct xr_resolved *r)
{
	return res_ref(sp, text, cwd, live, 0, r);
}

/* #515: sp's URL as its newest fetch showed it: kind url, the page title,
** "<host> · fetched <age> in <session>"; 0 when no fetch defined it */
static int
url_res(const struct xr_scan *x, const struct xr_span *sp,
        struct xr_resolved *r)
{
	char u[XR_KEY_MAX + 1], age[40] = "", sub[XR_KEY_MAX + 400];
	size_t h, hl, c;
	int k;

	if (!x->fetched)
		return 0;
	hl = url_norm(xr_span_text(sp), u, &h);
	if (x->fat >= 0)
	{
		age[0] = ' ';
		res_age(age + 1, sizeof age - 1, time(NULL), x->fat);
	}
	/* #527: the host capped so the rest always fits */
	c = clip(u + h, hl, 60);
	k = snprintf(sub, sizeof sub, "%.*s%s \xc2\xb7 fetched%s in %s", (int)c,
	             u + h, c < hl ? "\xe2\x80\xa6" : "", age, x->fsess);
	res_text(r->subtitle, sub, k < (int)sizeof sub ? (size_t)k
	         : sizeof sub - 1, XR_RES_LINE);
	snprintf(r->title, sizeof r->title, "%s", x->ftitle);
	r->kind = "url";
	r->state = "ok";
	r->nlines = 0;
	return 1;
}

/* light: a commit or an issue/pull, only an ok one (#502, #507: no noise);
** a file by stat alone, ok or missing (#500) */
static void
res_scan(struct xr_scan *x, const struct xr_span *sp, const char *text,
         const char *cwd, int live, int light)
{
	struct xr_resolved *r;
	long long t = xr_now_ms();
	unsigned long sp0 = xr_res_spawned;
	char *b;
	size_t bl;
	FILE *m;
	int k;

	if (x->cancel || x->out_full || !(r = malloc(sizeof *r)))
		return;
	/* a resolver that answered without a state gives no line */
	if ((sp->shape == XR_URL ? url_res(x, sp, r)
	     : res_ref(sp, text, cwd, live, light, r)) && r->state &&
	    (!light || !strcmp(r->state, "ok") ||
	     !strcmp(r->state, "missing")) && (m = ln_open(&b, &bl)))
	{
		fputs("{\"schema\":1,\"resolved\":{\"kind\":", m);
		xr_put_str(m, r->kind);
		fputs(",\"state\":", m);
		xr_put_str(m, r->state);
		fputs(",\"title\":", m);
		xr_put_str(m, r->title);
		fputs(",\"subtitle\":", m);
		xr_put_str(m, r->subtitle);
		/* which row is line N, even clamped at the end; only a file shown */
		if (!light && !strcmp(r->kind, "file") && !strcmp(r->state, "ok"))
			fprintf(m, ",\"first\":%ld", r->first);
		fputs(",\"lines\":[", m);
		for (k = 0; k < r->nlines; k++)
		{
			if (k)
				fputc(',', m);
			xr_put_str(m, r->line[k]);
		}
		fputs("]}}\n", m);
		ln_send(x, m, &b, &bl);
		/* K12: the kind, the state, counts; never a path or a line */
		dch_trace("xray resolve: kind=%s state=%s spawned=%lu ms=%lld",
		          r->kind, r->state, xr_res_spawned - sp0, xr_now_ms() - t);
	}
	free(r);
}

void
xr_scan_resolved(struct xr_scan *x, const struct xr_span *sp,
                 const char *text, const char *cwd, int live)
{
	if (x->full && sp->shape != XR_URL)	/* a URL's: after every file */
		res_scan(x, sp, text, cwd, live, 0);
}

/* #515: a URL from its newest fetch's definition, light and --full, any
** session, never the network */
void
xr_scan_light(struct xr_scan *x, const struct xr_span *sp, const char *text,
              const char *cwd, int live)
{
	if (sp->shape == XR_URL || (!x->full && live &&
	    (sp->shape == XR_COMMIT || sp->shape == XR_FILE ||
	     sp->shape == XR_ISSUE || sp->shape == XR_PULL)))
		res_scan(x, sp, text, cwd, live, !x->full);
}

/* ---- --search (#297): where a word or phrase was said ---------------------- */

static unsigned char
fold(unsigned char c)
{
	return A_UP(c) ? (unsigned char)(c + 32) : c;
}

/* memchr on the first byte in both cases, then the rest folded */
size_t
xr_find(const char *hay, size_t n, const char *needle, size_t nl)
{
	const char *e, *lo, *up, *p;
	unsigned char a, b;
	size_t k;

	if (!nl)
		return 0;
	if (nl > n)
		return SIZE_MAX;
	a = fold((unsigned char)needle[0]);
	b = A_LO(a) ? (unsigned char)(a - 32) : a;
	e = hay + n - nl + 1;	/* past the last start */
	lo = memchr(hay, a, (size_t)(e - hay));
	up = b != a ? memchr(hay, b, (size_t)(e - hay)) : NULL;
	while (lo || up)
	{
		p = !up || (lo && lo < up) ? lo : up;
		for (k = 1; k < nl && fold((unsigned char)p[k]) ==
		     fold((unsigned char)needle[k]); k++)
			;
		if (k == nl)
			return (size_t)(p - hay);
		if (p == lo)
			lo = memchr(p + 1, a, (size_t)(e - p - 1));
		else
			up = memchr(p + 1, b, (size_t)(e - p - 1));
	}
	return SIZE_MAX;
}

/* one past XR_SEARCH_HITS: the hit past the cap tells whether the oldest kept
** turn is whole (sr_trim) */
#define SR_SLOTS (XR_SEARCH_HITS + 1)

enum { SK_USER, SK_ASSISTANT, SK_TOOL };
static const char *const sk_name[] = { "user", "assistant", "tool" };

struct sr_hit
{
	uint64_t off, aseq;	/* aseq: a shell command row's block */
	long long at;
	int who, pend;		/* pend: its chapter is not known yet (2:
				** chapter holds one an older window may
				** still merge away, #299) */
	char *tool, *snip;
	char *title;		/* its chapter's title (#498), NULL for none */
	char chapter[40];
	int exact;		/* the phrase itself (#499): ranked first */
};

/* A query word (#499): text[off..off+len), its stem text[off..off+k) and c
** (a 'y' or 0, sr_stem), its root text[off..off+rl) (the stem without a
** last 'y': what every form holds). lit: matched as is (a quoted query).
** The raw prefilter on the root: the longest run JSON writes as is (no '"',
** '\\' or '/'), and for a root with non-ASCII, which a writer may escape as
** \uXXXX, its longest plain-ASCII run in a line that holds "\u". */
struct sr_word
{
	uint8_t off, len, k, rl, run, runl, asc, ascl;
	char c, lit, nonascii;
};

struct xr_search
{
	char text[XR_SEARCH_MAX + 1];
	size_t tl;
	size_t po, pl;		/* the phrase: the text trimmed, or unquoted */
	struct sr_word w[XR_SEARCH_MAX / 2 + 1];
	size_t nw;		/* each word once (NIT-UO6) */
	int quoted;
	int b0, b1;		/* the phrase starts, ends on a word bound: its
				** first, last word under 3 bytes (NIT-UO6) */
	int look;		/* the turns are full: on for the phrase's hits
				** alone, which go first (LOW-UO5) */
	struct sr_word ph;	/* the phrase's prefilter runs */
	struct sr_hit hit[SR_SLOTS];
	size_t n, h0;		/* a shell's are a ring from h0, oldest first */
	uint64_t total, bytes;
	int more, partial, shell;
	const char *why;
	long long t0;
	/* a transcript's: its range (3.8), where --json has chapters */
	uint64_t ino, head, lotail;
	int capped, codex;
	/* a shell's open line: rows joined at soft wraps */
	char *line;
	size_t ll;
	int lkind, lwho, lpend;
	uint64_t lseq, laseq;
	long long lat;
	char lch[40];
};

#define SR_STEM_MIN 3		/* a fold never leaves a shorter stem */

/* w[0..j) holds a vowel (a e i o u y); a stem of 6 bytes or more is taken
** to (O(1) on a long run) */
static int
sr_vowel(const char *w, size_t j)
{
	size_t i;

	for (i = 0; i < j && i < 6; i++)
		if (strchr("aeiouy", fold((unsigned char)w[i])))
			return 1;
	return j >= 6;
}

/* The stem of w[0..n) (#499): its first *k bytes, then the returned byte
** ('y', or 0 for none). ASCII letters folded; a word that does not end in
** a letter is its own stem. First rule that fits, the stem left at least
** SR_STEM_MIN bytes: -ies/-ied to -y (retries, retried: retry); -es after
** s x z ch sh (pushes: push); -ing, -ed (not -eed) when the stem holds a
** vowel (pushing, pushed: push; string, shred stay), a doubled consonant
** but l s z then one (stopped: stop); -s but -ss -us -is (files: file).
** Then a last 'e' goes (file, files, filed: fil; make, making: mak).
** Only the word's end is read. */
static int
sr_stem(const char *w, size_t n, size_t *k)
{
	size_t j = n;
	int d = 0;

#define SL(i) fold((unsigned char)w[i])
	*k = n;
	if (!n || !A_LO(SL(n - 1)))
		return 0;
	if (n >= SR_STEM_MIN + 2 && SL(n - 3) == 'i' && SL(n - 2) == 'e' &&
	    (SL(n - 1) == 's' || SL(n - 1) == 'd'))
	{
		*k = n - 3;
		return 'y';
	}
	if (n >= SR_STEM_MIN + 2 && SL(n - 2) == 'e' && SL(n - 1) == 's' &&
	    (strchr("sxz", SL(n - 3)) ||
	     (SL(n - 3) == 'h' && (SL(n - 4) == 'c' || SL(n - 4) == 's'))))
		j = n - 2;
	else if (n >= SR_STEM_MIN + 3 && SL(n - 3) == 'i' && SL(n - 2) == 'n' &&
	         SL(n - 1) == 'g' && sr_vowel(w, n - 3))
		j = n - 3, d = 1;
	else if (n >= SR_STEM_MIN + 2 && SL(n - 2) == 'e' && SL(n - 1) == 'd' &&
	         SL(n - 3) != 'e' && sr_vowel(w, n - 2))
		j = n - 2, d = 1;
	else if (n >= SR_STEM_MIN + 1 && SL(n - 1) == 's' &&
	         !strchr("siu", SL(n - 2)))
		j = n - 1;
	if (d && j > SR_STEM_MIN && SL(j - 1) == SL(j - 2) &&
	    !strchr("aeioulsz", SL(j - 1)))
		j--;
	if (j > SR_STEM_MIN && SL(j - 1) == 'e')
		j--;
#undef SL
	*k = j;
	return 0;
}

/* stems a[0..ak)+ac and b[0..bk)+bc are one, letters folded */
static int
sr_same_stem(const char *a, size_t ak, int ac, const char *b, size_t bk,
             int bc)
{
	size_t al = ak + !!ac, i;

	if (al != bk + !!bc)
		return 0;
	for (i = 0; i < al; i++)
		if ((i < ak ? fold((unsigned char)a[i]) : ac) !=
		    (i < bk ? fold((unsigned char)b[i]) : bc))
			return 0;
	return 1;
}

/* w's prefilter runs, over its root t[0..w->rl) */
static void
sr_runs(const char *t, struct sr_word *w)
{
	size_t i, j, n = w->rl;

	for (i = 0; i < n; i = j + 1)
	{
		for (j = i; j < n && !strchr("\"\\/", t[j]); j++)
			;
		if (j - i > w->runl)
			w->run = (uint8_t)i, w->runl = (uint8_t)(j - i);
	}
	for (i = 0; i < n; i = j + 1)
	{
		for (j = i; j < n && t[j] >= 0x20 && t[j] < 0x7f &&
		     !strchr("\"\\/", t[j]); j++)
			;
		if (j - i > w->ascl)
			w->asc = (uint8_t)i, w->ascl = (uint8_t)(j - i);
		w->nonascii |= j < n && (unsigned char)t[j] >= 0x80;
	}
}

/* ASCII letter or digit (#503: a word under 3 bytes matches whole only) */
static int
sr_alnum(char c)
{
	return (c >= '0' && c <= '9') || A_LO(fold((unsigned char)c));
}

/* Word w's first match in t[0..n) (*ml its length): where its root starts
** the word as typed (so "push" still finds "repushed" and "pushover", as a
** phrase does), or a run of letters with the word's stem (from there to
** the run's end: "pushing" finds "pushes", not "pushover"). */
static size_t
sr_word(const struct xr_search *s, const struct sr_word *w, const char *t,
        size_t n, size_t *ml)
{
	const char *q = s->text + w->off;
	size_t p = 0, e = 0, f, k;
	int c;

	while (p < n && (f = xr_find(t + p, n - p, q, w->rl)) != SIZE_MAX)
	{
		p += f;
		if (p + w->len <= n && xr_find(t + p, w->len, q, w->len) == 0 &&
		    (w->lit || w->len >= 3 ||
		     ((!p || !sr_alnum(t[p - 1])) &&
		      (p + w->len == n || !sr_alnum(t[p + w->len])))))
		{
			*ml = w->len;
			return p;
		}
		if (!w->lit && w->len >= 3)
		{
			/* the run's end, kept while p's root ends inside it */
			if (e < p + w->rl)
				for (e = p + w->rl; e < n &&
				     A_LO(fold((unsigned char)t[e])); e++)
					;
			c = sr_stem(t + p, e - p, &k);
			if (sr_same_stem(q, w->k, w->c, t + p, k, c))
			{
				*ml = e - p < XR_SEARCH_MAX ? e - p : XR_SEARCH_MAX;
				return p;
			}
		}
		p++;
	}
	return SIZE_MAX;
}

size_t
xr_search_match(const struct xr_search *s, const char *t, size_t n,
                size_t *ml, int *exact)
{
	size_t m, best = SIZE_MAX, bl = 0, l, i, p;

	*exact = 0;
	*ml = 0;
	if (!t)
		return SIZE_MAX;
	for (p = 0; p < n &&
	     (m = xr_find(t + p, n - p, s->text + s->po, s->pl)) != SIZE_MAX;
	     p = m + 1)
	{
		m += p;
		if ((!s->b0 || !m || !sr_alnum(t[m - 1])) &&
		    (!s->b1 || m + s->pl == n || !sr_alnum(t[m + s->pl])))
		{
			*ml = s->pl;
			*exact = 1;
			return m;
		}
	}
	if (s->quoted)
		return SIZE_MAX;
	/* every word, anywhere: the snippet at the first one in the text */
	for (i = 0; i < s->nw; i++)
	{
		if ((m = sr_word(s, &s->w[i], t, n, &l)) == SIZE_MAX)
			return SIZE_MAX;
		if (m < best)
			best = m, bl = l;
	}
	*ml = bl;
	return best;
}

struct xr_search *
xr_search_new(const char *text, long long t0)
{
	size_t tl = strlen(text), i, j, a, b, k;
	struct xr_search *s;
	struct sr_word *w;

	if (tl < XR_SEARCH_MIN || tl > XR_SEARCH_MAX ||
	    !(s = calloc(1, sizeof *s)))
		return NULL;
	memcpy(s->text, text, tl + 1);
	s->tl = tl;
	s->t0 = t0;
	for (a = 0; a < tl && (unsigned char)text[a] <= ' '; a++)
		;
	for (b = tl; b > a && (unsigned char)text[b - 1] <= ' '; b--)
		;
	/* "a phrase": its inside, as is (an inside under 2 bytes stays quoted) */
	if (b - a >= 2 + XR_SEARCH_MIN && text[a] == '"' && text[b - 1] == '"')
		s->quoted = 1, a++, b--;
	if (a == b)
		s->quoted = 1, a = 0, b = tl;	/* all blanks: as is */
	s->po = a, s->pl = b - a;
	for (i = a; i < b; i = j)
	{
		for (j = i; j < b && (s->quoted || (unsigned char)text[j] > ' '); j++)
			;
		w = &s->w[s->nw++];
		w->off = (uint8_t)i, w->len = (uint8_t)(j - i);
		w->lit = (char)s->quoted;
		k = j - i;
		w->c = w->lit ? 0 : (char)sr_stem(text + i, j - i, &k);
		w->k = (uint8_t)k;
		w->rl = (uint8_t)(k - (!w->c && k &&
		        fold((unsigned char)text[i + k - 1]) == 'y'));
		if (!w->rl)	/* "y" */
			w->rl = w->len, w->lit = 1;
		s->b1 = !w->lit && w->len < 3 && sr_alnum(text[j - 1]);
		if (s->nw == 1)
			s->b0 = !w->lit && w->len < 3 && sr_alnum(text[i]);
		sr_runs(text + i, w);
		while (j < b && (unsigned char)text[j] <= ' ')
			j++;
		/* a word said again matches where it did */
		for (k = 0; k + 1 < s->nw; k++)
			if (s->w[k].len == w->len &&
			    !xr_find(text + s->w[k].off, w->len, text + w->off, w->len))
			{
				memset(w, 0, sizeof *w);
				s->nw--;
				break;
			}
	}
	s->ph.rl = (uint8_t)s->pl;
	sr_runs(text + s->po, &s->ph);
	return s;
}

static void
sr_hit_free(struct sr_hit *h)
{
	free(h->tool);
	free(h->snip);
	free(h->title);
	memset(h, 0, sizeof *h);
}

void
xr_search_free(struct xr_search *s)
{
	size_t k;

	if (!s)
		return;
	for (k = 0; k < SR_SLOTS; k++)
		sr_hit_free(&s->hit[k]);
	free(s->line);
	free(s);
}

/* The bytes of the word break at t[i], of t[0..n): 1 for ASCII whitespace
** and C0, 2 for NBSP and U+0085 (C2 A0, C2 85), else 0 */
static size_t
sr_brk(const char *t, size_t n, size_t i)
{
	if ((unsigned char)t[i] <= ' ')
		return 1;
	return (unsigned char)t[i] == 0xc2 && i + 1 < n &&
	       ((unsigned char)t[i + 1] == 0xa0 ||
		(unsigned char)t[i + 1] == 0x85) ? 2 : 0;
}

/* A break ends just before t[i] */
static int
sr_brkb(const char *t, size_t i)
{
	return i > 0 && ((unsigned char)t[i - 1] <= ' ' ||
	       (i > 1 && (unsigned char)t[i - 2] == 0xc2 &&
		((unsigned char)t[i - 1] == 0xa0 ||
		 (unsigned char)t[i - 1] == 0x85)));
}

/* The snippet: about XR_SNIPPET bytes of t[0..n) around the match at m, cut
** on character boundaries and at words, "U+2026 space" leading when it
** starts past the text's start, controls and whitespace runs as one
** space, invalid UTF-8 as U+FFFD. */
static char *
sr_snip(const char *t, size_t n, size_t m, size_t nl)
{
	size_t w = nl > XR_SNIPPET ? nl : XR_SNIPPET, a, b, i, adv;
	char *o, *q;
	int sp = 1;

	a = m > (w - nl) / 2 ? m - (w - nl) / 2 : 0;
	b = n - a > w ? a + w : n;
	if (b - a < w)
		a = b > w ? b - w : 0;
	while (a < m && ((unsigned char)t[a] & 0xc0) == 0x80)
		a++;
	while (b > m + nl && b < n && ((unsigned char)t[b] & 0xc0) == 0x80)
		b--;
	/* whole words: a window starting mid-word begins after the word's
	** end (a word before the match longer than the window is dropped),
	** one ending mid-word before it, the match kept whole */
	if (a > 0 && !sr_brk(t, n, a) && !sr_brkb(t, a))
	{
		for (i = a; i < m && !sr_brk(t, n, i); i++)
			;
		if (i < m)
		{
			while (i < m && sr_brk(t, n, i))
				i += sr_brk(t, n, i);
			a = i;
		}
	}
	if (b < n && !sr_brk(t, n, b) && !sr_brkb(t, b))
	{
		for (i = b; i > m + nl && !sr_brkb(t, i); i--)
			;
		if (i > m + nl)
			b = i;
	}
	if (!(q = o = malloc((b - a) * 3 + 6)))
		return NULL;
	if (a > 0)
	{
		q += u8_put(q, 0x2026);	/* the window starts past the text's */
		*q++ = ' ';
	}
	for (i = a; i < b; i += adv)
	{
		uint32_t c = u8_next((const unsigned char *)t + i, b - i, &adv);

		if (c <= 0x20 || c == 0x7f || (c >= 0x80 && c <= 0xa0))
		{
			if (!sp)
				*q++ = ' ';
			sp = 1;
			continue;
		}
		q += u8_put(q, c);
		sp = 0;
	}
	if (q > o && q[-1] == ' ')
		q--;
	*q = '\0';
	return o;
}

/* A transcript's region of offset o: 0 the head, 2 the tail, 1 the middle
** --json does not read (3.8), where no chapter is known. */
static int
sr_region(const struct xr_search *s, uint64_t o)
{
	return !s->capped || o < s->head ? 0 : o >= s->lotail ? 2 : 1;
}

/* A hit of kind who at off, its text t[0..n) matched at m (tool: malloc'd,
** taken). A transcript's hit past XR_SEARCH_HITS sets more and stops the
** search, but for the phrase's; a shell's ring keeps the newest
** XR_SEARCH_HITS. */
static void
sr_add(struct xr_search *s, uint64_t off, long long at, int who, char *tool,
       const char *t, size_t n, size_t m, size_t ml, int exact)
{
	struct sr_hit *h;
	size_t i;

	s->total++;
	if (!s->shell && s->n == SR_SLOTS)
	{
		/* full: a phrase's hit takes the oldest word-only one's slot
		** (LOW-UO5) */
		for (i = s->n; i > 0 && s->hit[i - 1].exact; i--)
			;
		if (!exact || !i)
		{
			free(tool);
			return;
		}
		sr_hit_free(&s->hit[i - 1]);
		memmove(&s->hit[i - 1], &s->hit[i], (s->n - i) * sizeof *s->hit);
		memset(&s->hit[--s->n], 0, sizeof *s->hit);
	}
	else if (s->look && !exact)
	{
		free(tool);
		return;
	}
	if (s->n == SR_SLOTS)
	{
		h = &s->hit[s->h0];
		s->h0 = (s->h0 + 1) % SR_SLOTS;
		sr_hit_free(h);
	}
	else
		h = &s->hit[(s->h0 + s->n++) % SR_SLOTS];
	h->off = off;
	h->at = at;
	h->who = who;
	h->tool = tool;
	h->snip = sr_snip(t, n, m, ml);
	h->exact = exact;
	/* a transcript's chapter: from its window's decoder (sr_chapters) */
	h->pend = !s->shell && sr_region(s, off) != 1;
	if (s->n < SR_SLOTS)
		return;
	s->more = 1;
	/* on for the phrase's hits while a word-only one is left */
	for (i = 0; i < s->n && s->hit[i].exact; i++)
		;
	s->look = !s->shell && i < s->n;
}

/* One record being read: its offset and time, the kinds it already hit. */
struct sr_rec
{
	uint64_t off;
	long long at;
	unsigned done;
};

/* A window of the backward read: its lines, NUL-ended, oldest first. */
struct sr_line
{
	size_t i, n;
};
struct sr_win
{
	char *buf;
	uint64_t base;		/* buf[0]'s file offset */
	struct sr_line *ln;
	size_t nln, k;		/* k: the line being read */
};

static size_t
sr_find(const struct xr_search *s, const struct sr_rec *r, int who,
        const char *t, size_t n, size_t *ml, int *exact)
{
	*ml = 0, *exact = 0;
	return r->done & 1u << who ? SIZE_MAX
	       : xr_search_match(s, t, n, ml, exact);
}

/* t a hit of kind who, unless one is in r already (t freed, tool taken). */
static void
sr_try(struct xr_search *s, struct sr_rec *r, int who, char *t, size_t n,
       char *tool)
{
	int ex;
	size_t ml, m = sr_find(s, r, who, t, n, &ml, &ex);

	if (m != SIZE_MAX)
	{
		r->done |= 1u << who;
		sr_add(s, r->off, r->at, who, tool, t, n, m, ml, ex);
		tool = NULL;
	}
	free(tool);
	free(t);
}

/* The first string value under token v (v itself, or inside it; never a
** key) that holds the text, decoded (*n its length), else NULL. */
static char *
sr_values(const struct xr_search *s, const struct json_parser *p, int v,
          size_t *n)
{
	int i, end, ex;
	size_t l;
	char *t;

	if (v < 0)
		return NULL;
	end = p->tok[v].kind == JSON_STRING ? v + 1 : p->tok[v].next;
	for (i = v; i < end; i++)
	{
		int up = p->tok[i].parent;

		if (p->tok[i].kind != JSON_STRING ||
		    (i > v && up >= 0 && p->tok[up].kind == JSON_OBJECT))
			continue;
		if (!(t = j_str(p, i, n)))
			continue;
		if (xr_search_match(s, t, *n, &l, &ex) != SIZE_MAX)
			return t;
		free(t);
	}
	return NULL;
}

/* A content value c (a string, or blocks whose "text" counts): the first
** text that holds the search's, decoded, else NULL. */
static char *
sr_texts(const struct xr_search *s, const struct json_parser *p, int c,
         size_t *n)
{
	int i;
	char *t;

	if (c >= 0 && p->tok[c].kind == JSON_STRING)
		return sr_values(s, p, c, n);
	if (c < 0 || p->tok[c].kind != JSON_ARRAY)
		return NULL;
	for (i = c + 1; i < p->tok[c].next; i = p->tok[i].next)
		if (p->tok[i].kind == JSON_OBJECT &&
		    (t = sr_values(s, p, j_get(p, i, A_TEXT), n)))
			return t;
	return NULL;
}

/* The name of the call id (a Claude tool_use's "id", a Codex call's
** "call_id") in a line of w older than the hit's, read newest first; NULL
** when the call is in an older window. */
static char *
sr_tool(const struct sr_win *w, const char *id, int codex)
{
	char pat[XR_ID_MAX + 16];
	size_t j, pl;
	char *name = NULL;

	if (!id || strlen(id) > XR_ID_MAX || strpbrk(id, "\"\\"))
		return NULL;
	/* the quoted id alone: a writer may space its colons */
	pl = (size_t)snprintf(pat, sizeof pat, "\"%s\"", id);
	for (j = w->k; j-- > 0 && !name;)
	{
		const char *l = w->buf + w->ln[j].i;
		struct json_parser p;
		int c, i, pl2;

		if (xr_find(l, w->ln[j].n, pat, pl) == SIZE_MAX ||
		    tokens_max(l, w->ln[j].n) > XR_LINE_TOKENS)
			continue;
		memset(&p, 0, sizeof p);
		if (dch_json_parse(&p, l) >= 0 && p.tok[0].kind == JSON_OBJECT)
		{
			if (codex)
			{
				if ((pl2 = k_obj(&p, 0, A_PAYLOAD)) >= 0 &&
				    k_streq(&p, pl2, A_CALLID, id))
					name = k_str(&p, pl2, A_NAME, NULL);
			}
			else if ((c = k_obj(&p, 0, A_MESSAGE)) >= 0 &&
			         (c = j_get(&p, c, A_CONTENT)) >= 0 &&
			         p.tok[c].kind == JSON_ARRAY)
				for (i = c + 1; i < p.tok[c].next && !name;
				     i = p.tok[i].next)
					if (p.tok[i].kind == JSON_OBJECT &&
					    k_streq(&p, i, A_ID, id))
						name = k_str(&p, i, A_NAME, NULL);
		}
		dch_json_free(&p);
		if (name && strlen(name) > XR_ID_MAX)
			name[XR_ID_MAX] = '\0';	/* a name, not a payload */
	}
	return name;
}

/* A Claude content value c of a main-thread user or assistant record (who
** for its text): text blocks, tool_use inputs, tool_result content. */
static void
sr_parts(struct xr_search *s, const struct json_parser *p, int c, int who,
         struct sr_rec *r, const struct sr_win *w)
{
	size_t n = 0;
	char *x;
	int i;

	if (c >= 0 && p->tok[c].kind == JSON_STRING)
	{
		x = sr_values(s, p, c, &n);
		sr_try(s, r, who, x, n, NULL);
	}
	if (c < 0 || p->tok[c].kind != JSON_ARRAY)
		return;
	for (i = c + 1; i < p->tok[c].next; i = p->tok[i].next)
	{
		char *t, *id;

		if (p->tok[i].kind != JSON_OBJECT)
			continue;
		t = k_str(p, i, A_TYPE, NULL);
		if (t && !strcmp(t, "text"))
		{
			x = sr_values(s, p, j_get(p, i, A_TEXT), &n);
			sr_try(s, r, who, x, n, NULL);
		}
		else if (t && (!strcmp(t, "tool_use") ||
		               !strcmp(t, "server_tool_use")) &&
		         !(r->done & 1u << SK_TOOL))
		{
			x = sr_values(s, p, k_obj(p, i, A_INPUT), &n);
			sr_try(s, r, SK_TOOL, x, n, x ? k_str(p, i, A_NAME, NULL) : NULL);
		}
		else if (t && !strcmp(t, "tool_result") &&
		         !(r->done & 1u << SK_TOOL))
		{
			x = sr_texts(s, p, j_get(p, i, A_CONTENT), &n);
			id = x ? k_str(p, i, A_TUID, NULL) : NULL;
			sr_try(s, r, SK_TOOL, x, n, x ? sr_tool(w, id, 0) : NULL);
			free(id);
		}
		free(t);
	}
}

static void
sr_claude(struct xr_search *s, const struct json_parser *p, struct sr_rec *r,
          const struct sr_win *w)
{
	char *t;
	int a, o = peer(p, 0);

	/* a subagent's thread, harness metadata, a compaction summary; a
	** peer's message (meta) is its body alone (#359) */
	if (k_bool(p, 0, A_SIDE) || (o < 0 && k_bool(p, 0, A_META)) ||
	    k_bool(p, 0, A_SUMMARY))
		return;
	t = k_str(p, 0, A_TYPE, NULL);
	if (t && !strcmp(t, "attachment") && (a = k_obj(p, 0, A_ATTACH)) >= 0 &&
	    k_streq(p, a, A_TYPE, "queued_command") && peer(p, a) >= 0)
		o = peer(p, a);
	if (t && o >= 0 && (!strcmp(t, "user") || !strcmp(t, "attachment")))
	{
		if (t[0] == 'u' || ((a = k_obj(p, 0, A_ATTACH)) >= 0 &&
		                    k_streq(p, a, A_TYPE, "queued_command")))
		{
			size_t n = 0;
			int hb;
			char *x = peer_body(p, o, &n, &hb);

			sr_try(s, r, SK_USER, x, n, NULL);	/* the reader's text */
		}
	}
	else if (t && (!strcmp(t, "user") || !strcmp(t, "assistant")))
		sr_parts(s, p, (a = k_obj(p, 0, A_MESSAGE)) >= 0
		         ? j_get(p, a, A_CONTENT) : -1,
		         t[0] == 'u' ? SK_USER : SK_ASSISTANT, r, w);
	else if (t && !strcmp(t, "attachment") &&
	         (a = k_obj(p, 0, A_ATTACH)) >= 0 &&
	         k_streq(p, a, A_TYPE, "queued_command"))
		sr_parts(s, p, j_get(p, a, A_PROMPT), SK_USER, r, w);	/* typed */
	free(t);
}

/* A Codex rollout line: response_item messages, calls and outputs (7.4);
** reasoning, events, compactions and context are no text of the turns. */
static void
sr_codex(struct xr_search *s, const struct json_parser *p, struct sr_rec *r,
         const struct sr_win *w)
{
	int pl = k_obj(p, 0, A_PAYLOAD), c, i, ex;
	char *t = pl >= 0 && k_streq(p, 0, A_TYPE, "response_item")
	          ? k_str(p, pl, A_TYPE, NULL) : NULL, *x, *role, *a, *id;
	struct json_parser q;
	size_t n = 0, l;

	if (!t)
		return;
	if (!strcmp(t, "message") && (role = k_str(p, pl, A_ROLE, NULL)))
	{
		int who = !strcmp(role, "user") ? SK_USER
		          : !strcmp(role, "assistant") ? SK_ASSISTANT : -1;

		c = j_get(p, pl, A_CONTENT);
		for (i = c + 1; who >= 0 && c >= 0 && p->tok[c].kind == JSON_ARRAY &&
		     i < p->tok[c].next; i = p->tok[i].next)
		{
			if (p->tok[i].kind != JSON_OBJECT ||
			    !(x = sr_values(s, p, j_get(p, i, A_TEXT), &n)))
				continue;
			if (who == SK_USER && cx_context(x, n))
				free(x);	/* Codex's own context, never typed */
			else
				sr_try(s, r, who, x, n, NULL);
		}
		free(role);
	}
	else if (!strcmp(t, "function_call") &&
	         (a = k_str(p, pl, A_ARGS, &n)))
	{
		/* the arguments: a JSON object's values, else the string */
		memset(&q, 0, sizeof q);
		x = tokens_max(a, n) <= XR_LINE_TOKENS &&
		    dch_json_parse(&q, a) >= 0 && q.tok[0].kind == JSON_OBJECT
		    ? sr_values(s, &q, 0, &n)
		    : xr_search_match(s, a, n, &l, &ex) != SIZE_MAX ? strdup(a)
		    : NULL;
		dch_json_free(&q);
		free(a);
		sr_try(s, r, SK_TOOL, x, x ? strlen(x) : 0,
		       x ? k_str(p, pl, A_NAME, NULL) : NULL);
	}
	else if (!strcmp(t, "custom_tool_call") ||
	         !strcmp(t, "local_shell_call"))
	{
		x = sr_values(s, p, t[0] == 'c' ? j_get(p, pl, A_INPUT)
		              : k_obj(p, pl, A_ACTION), &n);
		sr_try(s, r, SK_TOOL, x, n, x ? k_str(p, pl, A_NAME, NULL) : NULL);
	}
	else if (!strcmp(t, "function_call_output") ||
	         !strcmp(t, "custom_tool_call_output"))
	{
		x = sr_texts(s, p, j_get(p, pl, A_OUTPUT), &n);
		id = x ? k_str(p, pl, A_CALLID, NULL) : NULL;
		sr_try(s, r, SK_TOOL, x, n, x ? sr_tool(w, id, 1) : NULL);
		free(id);
	}
	free(t);
}

/* the raw line l[0..n) cannot hold q's root t[0..q->rl) once decoded */
static int
sr_absent(const char *l, size_t n, const char *t, const struct sr_word *q)
{
	return xr_find(l, n, t + q->run, q->runl) == SIZE_MAX &&
	       (!q->nonascii || xr_find(l, n, "\\u", 2) == SIZE_MAX ||
	        xr_find(l, n, t + q->asc, q->ascl) == SIZE_MAX);
}

/* w's line k: its hits, if it holds the text once decoded */
static void
sr_line(struct xr_search *s, const struct sr_win *w)
{
	const char *l = w->buf + w->ln[w->k].i;
	size_t n = w->ln[w->k].n, i;
	struct json_parser p;
	struct sr_rec r;
	char *ts;

	/* the raw prefilter, every word's root, and the phrase when only its
	** hits are looked for (the decode alone decides) */
	for (i = 0; i < s->nw; i++)
		if (sr_absent(l, n, s->text + s->w[i].off, &s->w[i]))
			return;
	if (s->look && sr_absent(l, n, s->text + s->po, &s->ph))
		return;
	/* as the decoder takes a line (xr_claude_line) */
	if (memchr(l, '\0', n) || tokens_max(l, n) > XR_LINE_TOKENS)
		return;
	memset(&p, 0, sizeof p);
	if (dch_json_parse(&p, l) >= 0 && p.tok[0].kind == JSON_OBJECT)
	{
		r.off = w->base + w->ln[w->k].i;
		r.done = 0;
		r.at = (ts = k_str(&p, 0, A_TS, NULL)) ? iso_time(ts) : -1;
		free(ts);
		if (s->codex)
			sr_codex(s, &p, &r, w);
		else
			sr_claude(s, &p, &r, w);
	}
	dch_json_free(&p);
}

/* h under c: its anchor and (#498) its title */
static void
sr_chapter(struct sr_hit *h, const struct xr_chapter *c)
{
	snprintf(h->chapter, sizeof h->chapter, "%s", c->anchor);
	free(h->title);
	h->title = c->title[0] ? strdup(c->title) : NULL;
}

/* The chapters of w's lines, by a fresh decoder (as light --ref's windows):
** a pending hit is under the newest chapter at or before it, unless that is
** the window's first (the turn began in an older window; one a prompt began
** is held as pend 2 for the older window to settle), or lies in another
** region. A hit whose region this window leaves is under no chapter --json
** knows. */
static int
sr_chapters(struct xr_search *s, const struct sr_win *w)
{
	struct xr_claude *e = xr_claude_new();
	const struct xr_chapters *ch;
	struct xr_sink none = { NULL, NULL };
	uint64_t wa = w->base + (w->nln ? w->ln[0].i : 0), cut = UINT64_MAX;
	size_t k, i;

	if (!e)
		return -1;
	if (s->codex)
		xr_claude_codex(e);
	xr_claude_refs(e, &none, s->ino, NULL, NULL);
	for (k = 0; k < w->nln; k++)
	{
		const char *l = w->buf + w->ln[k].i;
		uint64_t o = w->base + w->ln[k].i;
		size_t j;

		/* #299: only the lines the full decode reads (not the middle, nor
		** the line the head's end cuts), so at the tail's first line this
		** decoder carries on from the head as that one does */
		if (s->capped && o + w->ln[k].n >= s->head && o < s->lotail)
		{
			cut = o < s->head ? o : cut;
			continue;
		}
		for (j = 0; j < w->ln[k].n && (l[j] == ' ' || l[j] == '\t' ||
		                               l[j] == '\r'); j++)
			;
		if (j < w->ln[k].n)
			xr_claude_line(e, l, w->ln[k].n, o, 0);
	}
	ch = xr_claude_chapters(e);
	for (k = 0; k < s->n; k++)
	{
		struct sr_hit *h = &s->hit[k];
		const struct xr_chapter *c = NULL;

		if (!h->pend || h->off == cut)	/* cut: a line --json never reads */
		{
			h->pend = 0;
			continue;
		}
		/* #299: a newer window's first chapter, a prompt's, stands when this
		** window ends past a step; after a prompt the full decode merged it
		** into this window's last chapter; else (no main block, or images
		** only, or past steps only this decoder may take, #326) it is
		** not known */
		if (h->pend == 2 && e->turn)
		{
			h->pend = 0;
			if (!e->lead && e->sure)
				continue;
			h->chapter[0] = '\0';
			if (!e->titled || !e->lead)
				continue;
			h->pend = 1;
		}
		for (i = ch->n; i > 0 && !c; i--)
		{
			const struct xr_chapter *x = xr_chapter_at(ch, i - 1);

			if (x && x->offset <= h->off)
				c = x;
		}
		/* i: c's index now, so 0 is the window's first chapter */
		if (c && sr_region(s, c->offset) != sr_region(s, h->off))
			c = NULL;
		/* #326: begun after steps only this decoder may take: the full
		** decode may have merged it into the one before */
		if (h->pend == 1 && c && i && wa && c->guess)
			h->pend = 0, h->chapter[0] = '\0';
		else if (h->pend == 1 && c && (i || !wa))
		{
			sr_chapter(h, c);
			h->pend = 0;
		}
		/* #299: begun by a prompt, it may be merged into an older one (a
		** told one never is, #978) */
		else if (h->pend == 1 && c && !c->partial)
		{
			sr_chapter(h, c);
			h->pend = c->tell ? 0 : 2;
		}
		/* begun by an image, a prompt then joined: the full decode's
		** chapter may begin at that prompt, which this one did not keep */
		else if (h->pend == 1 && c && c->title[0])
			h->pend = 0;
		else if (sr_region(s, wa) != sr_region(s, h->off))
			h->pend = 0, h->chapter[0] = '\0';
	}
	xr_claude_free(e);
	return 0;
}

/* Hit k, newest first: a transcript's are, a shell's ring is oldest first */
static struct sr_hit *
sr_nth(struct xr_search *s, size_t k)
{
	return &s->hit[s->shell ? (s->h0 + s->n - 1 - k) % SR_SLOTS : k];
}

/* Hits a and b under one turn: a hit under no chapter, or one not known
** yet, is a turn of its own (#457) */
static int
sr_same(const struct sr_hit *a, const struct sr_hit *b)
{
	return a->chapter[0] && !a->pend && !b->pend &&
	       !strcmp(a->chapter, b->chapter);
}

/* Hit k's turn is new: no newer hit at least ex exact is under it */
static int
sr_newturn(struct xr_search *s, size_t k, int ex)
{
	size_t j;

	for (j = 0; j < k; j++)
		if (sr_nth(s, j)->exact >= ex && sr_same(sr_nth(s, j), sr_nth(s, k)))
			return 0;
	return 1;
}

/* The turns of the hits whose chapter is known, at least ex exact */
static size_t
sr_turns(struct xr_search *s, int ex)
{
	size_t k, n = 0;

	for (k = 0; k < s->n; k++)
		n += sr_nth(s, k)->exact >= ex && !sr_nth(s, k)->pend &&
		     sr_newturn(s, k, ex);
	return n;
}

/* Only XR_SEARCH_TURNS turns' hits stay: the phrase's first, then the
** rest, each newest first (#499; LOW-UO5: an older phrase's turn before a
** newer word-only one); more when one goes (#457). Every chapter known or
** null by now. */
static void
sr_trim(struct xr_search *s)
{
	struct sr_hit *o, l;
	size_t k, n = 0, t = 0, j, i, xi;
	int cut = 0, ex;

	/* the hit past the cap is not kept: a transcript's oldest word-only
	** one, the next sr_add would replace (LOW-UQ2), else the oldest. Its
	** turn is cut when a kept hit is under it too, but for a phrase's turn:
	** that stays, its own word-only hits going first, oldest first (a
	** phrase's turn can lose all of them, not one) */
	if (s->n == SR_SLOTS)
	{
		struct sr_hit *x;

		for (xi = s->n - 1; !s->shell && xi > 0 && s->hit[xi].exact; xi--)
			;
		if ((x = sr_nth(s, xi))->exact)
			xi = s->n - 1, x = sr_nth(s, xi);
		for (k = 0; k < s->n && cut >= 0; k++)
			if (k != xi && sr_same(x, sr_nth(s, k)))
				cut = !s->shell &&
				      sr_nth(s, k)->exact > x->exact ? -1 : 1;
		cut = cut > 0;
		l = *x;	/* its turn: chapter and pend are all sr_same reads */
		l.tool = l.snip = l.title = NULL;	/* freed just below */
		sr_hit_free(x);
		if (s->shell)
			s->h0 = (s->h0 + 1) % SR_SLOTS;
		else
		{
			memmove(x, x + 1, (s->n - 1 - xi) * sizeof *x);
			memset(&s->hit[s->n - 1], 0, sizeof *s->hit);
		}
		s->n--;
	}
	if (!(o = calloc(s->n ? s->n : 1, sizeof *o)))
		return;		/* out of memory: the hits stay as they are */
	for (ex = 2; ex-- > 0;)
		for (k = 0; k < s->n; k++)
		{
			struct sr_hit *h = sr_nth(s, k);

			if (h->exact != ex)
				continue;
			for (j = 0; j < n && !sr_same(&o[j], h); j++)
				;
			if (j == n && t == XR_SEARCH_TURNS)
				s->more = 1, sr_hit_free(h);
			else
			{
				t += j == n;
				o[n++] = *h;
				memset(h, 0, sizeof *h);
			}
			h->exact = -1;	/* taken */
		}
	/* at the hit cap the oldest turn may be cut: drop it whole, unless it
	** is the only one kept (UC2) */
	if (cut && t > 1)
	{
		for (j = i = 0; j < n; j++)
			if (sr_same(&o[j], &l))
				sr_hit_free(&o[j]), s->more = 1;
			else
				o[i++] = o[j];
		n = i;
	}
	/* back as the printer reads them (a shell's oldest first from 0) */
	for (k = 0; k < n; k++)
		s->hit[s->shell ? n - 1 - k : k] = o[k];
	s->n = n;
	s->h0 = 0;
	free(o);
}

static int
sr_pending(const struct xr_search *s)
{
	size_t k;

	for (k = 0; k < s->n; k++)
		if (s->hit[k].pend)
			return 1;
	return 0;
}

/* buf[0..len) from off, whole: 0, 1 the file shrank, -1 an error */
static int
sr_pread(int fd, char *buf, size_t len, uint64_t off)
{
	size_t got = 0;

	while (got < len)
	{
		ssize_t r = pread(fd, buf + got, len - got, (off_t)(off + got));

		if (r < 0 && errno == EINTR)
			continue;
		if (r <= 0)
			return r < 0 ? -1 : 1;
		got += (size_t)r;
	}
	return 0;
}

int
xr_search_file(struct xr_search *s, int fd, uint64_t size, uint64_t ino,
               int codex)
{
	/* a window holds a whole line of xr_lim.line bytes and the '\n'
	** before and after it: a longer line is one failed step, skipped */
	size_t wsz = xr_lim.line + 2, cap = 0, i, z;
	struct sr_win w;
	uint64_t end = size, start;
	long long stop = -1;	/* when more came */
	int rc = 0, k, pd;
	size_t seen = 0;	/* the hits when the turns were counted */

	memset(&w, 0, sizeof w);
	s->ino = ino;
	s->codex = codex;
	s->capped = size > xr_lim.head + xr_lim.tail;
	s->head = xr_lim.head;
	s->lotail = s->capped ? size - xr_lim.tail : 0;
	if (!(w.buf = malloc(wsz + 1)))
		return -1;
	while (end > 0 && rc == 0)
	{
		long long now = xr_now_ms();

		if (stop < 0 && s->more && !s->look)
			stop = now;
		if (s->more && !s->look &&
		    (!sr_pending(s) || now - stop >= XR_LOOKBACK_MS))
			break;
		if (s->bytes >= xr_lim.bytes || now - s->t0 >= xr_lim.ms)
		{
			s->why = s->bytes >= xr_lim.bytes ? "bytes" : "time";
			break;
		}
		start = end > wsz ? end - wsz : 0;
		if ((k = sr_pread(fd, w.buf, (size_t)(end - start), start)) != 0)
		{
			if (k > 0)
				s->why = "range";	/* shrank: what was read stands */
			rc = k < 0 ? -1 : 0;
			break;
		}
		s->bytes += end - start;
		w.base = start;
		/* the window's lines: from its first line start, to its last
		** '\n' (the newest line still open waits, as the decoder's) */
		i = 0;
		if (start > 0)
		{
			char *nl = memchr(w.buf, '\n', (size_t)(end - start));

			i = nl ? (size_t)(nl - w.buf) + 1 : (size_t)(end - start);
		}
		w.nln = 0;
		for (z = i; z < (size_t)(end - start);)
		{
			char *nl = memchr(w.buf + z, '\n', (size_t)(end - start) - z);
			struct sr_line *nv;

			if (!nl)
				break;
			if (w.nln == cap)
			{
				cap = cap ? cap * 2 : 256;
				if (!(nv = realloc(w.ln, cap * sizeof *nv)))
				{
					rc = -1;
					break;
				}
				w.ln = nv;
			}
			*nl = '\0';
			w.ln[w.nln].i = z;
			w.ln[w.nln++].n = (size_t)(nl - (w.buf + z));
			z = (size_t)(nl - w.buf) + 1;
		}
		/* no whole line starts here: one over xr_lim.line, skipped */
		end = i < (size_t)(end - start) ? start + i : start;
		for (w.k = w.nln; (!s->more || s->look) && w.k-- > 0;)
			sr_line(s, &w);
		pd = sr_pending(s);
		if (rc == 0 && pd && sr_chapters(s, &w) < 0)
			rc = -1;
		/* a 51st turn (#457), counted again when a hit or a chapter
		** may have come; the phrase's own 51st ends the look on */
		if ((!s->more || s->look) && (pd || s->n != seen))
		{
			seen = s->n;
			if (sr_turns(s, 1) > XR_SEARCH_TURNS)
				s->more = 1, s->look = 0;
			else if (sr_turns(s, 0) > XR_SEARCH_TURNS)
				s->more = s->look = 1;
		}
	}
	if (end > 0 && !s->more && rc == 0)
		s->partial = 1;		/* a cap, or the file shrank */
	for (i = 0; i < s->n; i++)
		if (s->hit[i].pend)	/* not found in time: null */
			s->hit[i].pend = 0, s->hit[i].chapter[0] = '\0';
	sr_trim(s);
	free(w.ln);
	free(w.buf);
	return rc;
}

/* The shell's open line as one hit at most. */
static void
sr_flush(struct xr_search *s)
{
	size_t m, ml;
	int ex;

	if (!s->ll)
		return;
	if ((m = xr_search_match(s, s->line, s->ll, &ml, &ex)) != SIZE_MAX)
	{
		struct sr_hit *h;

		sr_add(s, s->lseq, s->lat, s->lwho, NULL, s->line, s->ll, m, ml,
		       ex);
		h = &s->hit[(s->h0 + s->n - 1) % SR_SLOTS];
		snprintf(h->chapter, sizeof h->chapter, "%s", s->lch);
		h->aseq = s->laseq;
		h->pend = s->lpend;
	}
	s->ll = 0;
}

void
xr_search_rec(struct xr_search *s, const struct xr_shell *sh,
              const struct xr_rec *x)
{
	int row = x->kind == RING_K_INPUT || x->kind == RING_K_OUTPUT;
	size_t k, l;

	s->shell = 1;
	s->bytes += x->len;
	if (!row || !(x->flags & RING_F_CONT) || x->kind != s->lkind || !s->ll)
	{
		sr_flush(s);
		s->lkind = x->kind;
		s->lseq = x->seq;
		s->lat = x->t;
		s->lch[0] = '\0';
		s->lpend = 0;
		s->lwho = x->kind == RING_K_INPUT ? SK_USER : SK_TOOL;
		/* output under a command's chapter; a command row's chapter
		** comes with its C (a forged or empty one makes none) */
		if (x->kind == RING_K_OUTPUT && sh->st == S_OUTPUT && sh->ord >= 0)
			snprintf(s->lch, sizeof s->lch, "s%llu",
			         (unsigned long long)sh->aseq);
		else if (x->kind == RING_K_INPUT && sh->st == S_INPUT)
			s->lpend = 1, s->laseq = sh->aseq;
	}
	if (row && (s->line || (s->line = malloc(XR_SH_LINE))))
	{
		l = x->len < XR_SH_LINE - s->ll ? x->len : XR_SH_LINE - s->ll;
		memcpy(s->line + s->ll, x->text, l);
		s->ll += l;
	}
	if (x->kind == RING_K_MARK && sh->st == S_OUTPUT && sh->ord >= 0)
		for (k = 0; k < s->n; k++)
		{
			struct sr_hit *h = &s->hit[(s->h0 + k) % SR_SLOTS];

			if (h->pend && h->aseq == sh->aseq)
			{
				snprintf(h->chapter, sizeof h->chapter, "s%llu",
				         (unsigned long long)h->aseq);
				h->pend = 0;
			}
		}
}

void
xr_search_ring_end(struct xr_search *s)
{
	sr_flush(s);
	s->more = s->total > XR_SEARCH_HITS;
	sr_trim(s);
}

/* Hit k as printed, newest first */
static const struct sr_hit *
sr_shown(const struct xr_search *s, size_t k)
{
	return &s->hit[s->shell ? (s->h0 + s->n - 1 - k) % SR_SLOTS : k];
}

/* The group's likely answer (#506), as sr_shown's index, or s->n for none:
** the plain assistant text hit (who assistant, no tool) with the greatest
** offset. Turns are contiguous, so the newest turn's latest one is just the
** greatest offset: no chapter order needed. Ranking order is not assumed. */
static size_t
sr_answer(const struct xr_search *s)
{
	size_t k, best = s->n;

	for (k = 0; k < s->n; k++)
	{
		const struct sr_hit *h = sr_shown(s, k);

		if (h->who == SK_ASSISTANT && !h->tool &&
		    (best == s->n || h->off > sr_shown(s, best)->off))
			best = k;
	}
	return best;
}

/* An object's tail: "hits" to "bytes" and the '}' (titled: each hit's
** turn_title, #498) */
static void
sr_put_hits(FILE *f, const struct xr_search *s, const char *why, int titled)
{
	size_t k, ans = sr_answer(s);

	if (!why && s->partial)
		why = s->why;
	fputs(",\"hits\":[", f);
	for (k = 0; k < s->n; k++)
	{
		const struct sr_hit *h = sr_shown(s, k);
		int ch = h->chapter[0] && !h->pend;

		fputs(k ? ",{\"chapter\":" : "{\"chapter\":", f);
		put_or_null(f, ch ? h->chapter : NULL);
		fprintf(f, ",\"offset\":%llu,\"at\":", (unsigned long long)h->off);
		put_at(f, h->at);
		fprintf(f, ",\"who\":\"%s\",\"tool\":", sk_name[h->who]);
		put_or_null(f, h->tool);
		if (titled)
		{
			fputs(",\"turn_title\":", f);
			put_or_null(f, ch ? h->title : NULL);
		}
		fputs(",\"snippet\":", f);
		xr_put_str(f, h->snip ? h->snip : "");
		fprintf(f, ",\"answer\":%s}", k == ans ? "true" : "false");
	}
	fprintf(f, "],\"more\":%s,\"partial\":%s,\"why\":",
	        s->more ? "true" : "false", why ? "true" : "false");
	put_or_null(f, why);
	fprintf(f, ",\"bytes\":%llu", (unsigned long long)s->bytes);
}

/* ---- first and latest mention (#505) ---- */

static void
sr_end_free(struct xr_end *e)
{
	free(e->session), free(e->sid), free(e->title), free(e->chapter);
	free(e->snip);
	memset(e, 0, sizeof *e);
}

void
xr_ends_free(struct xr_ends *e)
{
	sr_end_free(&e->first);
	sr_end_free(&e->latest);
}

/* a older than b, a total order: a timed hit beats an untimed one for both
** first and latest (so latest asks for the reverse); by at when both have one
** and differ, else the session searched later is older (xr_mapped goes newest
** first), then the smaller offset */
static int
sr_end_older(const struct xr_end *a, const struct xr_end *b, int latest)
{
	if ((a->at >= 0) != (b->at >= 0))
		return latest ? a->at < 0 : a->at >= 0;
	if (a->at >= 0 && a->at != b->at)
		return a->at < b->at;
	if (a->ord != b->ord)
		return a->ord > b->ord;
	return a->off < b->off;
}

static void
sr_end_set(struct xr_end *e, const struct sr_hit *h, const char *session,
           const char *sid, int ord)
{
	int ch = h->chapter[0] && !h->pend;

	sr_end_free(e);
	e->set = 1;
	e->session = strdup(session ? session : "");
	e->sid = sid && sid[0] ? strdup(sid) : NULL;
	e->title = ch && h->title ? strdup(h->title) : NULL;
	e->chapter = ch ? strdup(h->chapter) : NULL;
	e->snip = strdup(h->snip ? h->snip : "");
	e->at = h->at, e->off = h->off, e->ord = ord, e->who = h->who;
}

/* Fold s's hits (ranked, not by time) in; ord is the session's place in the
** search, 0 first */
void
xr_ends_add(struct xr_ends *e, const struct xr_search *s, const char *session,
            const char *sid, int ord)
{
	size_t k;

	for (k = 0; k < s->n; k++)
	{
		const struct sr_hit *h = sr_shown(s, k);
		struct xr_end x = { .at = h->at, .off = h->off, .ord = ord };

		if (!e->first.set || sr_end_older(&x, &e->first, 0))
			sr_end_set(&e->first, h, session, sid, ord);
		if (!e->latest.set || sr_end_older(&e->latest, &x, 1))
			sr_end_set(&e->latest, h, session, sid, ord);
	}
}

static void
sr_end_json(FILE *f, const struct xr_end *e)
{
	if (!e->set)
	{
		fputs("null", f);
		return;
	}
	fputs("{\"session\":", f);
	put_or_null(f, e->session);
	fputs(",\"session_id\":", f);
	put_or_null(f, e->sid);
	fputs(",\"turn_title\":", f);
	put_or_null(f, e->title);
	fputs(",\"at\":", f);
	put_at(f, e->at);
	fputs(",\"chapter\":", f);
	put_or_null(f, e->chapter);
	fprintf(f, ",\"who\":\"%s\",\"snippet\":", sk_name[e->who]);
	put_or_null(f, e->snip);
	fputc('}', f);
}

/* the object's last two keys, no '}' */
void
xr_ends_json(FILE *f, const struct xr_ends *e)
{
	fputs(",\"first\":", f);
	sr_end_json(f, &e->first);
	fputs(",\"latest\":", f);
	sr_end_json(f, &e->latest);
}

static void sr_put_plain(FILE *f, const char *s);

static void
sr_end_text(FILE *f, const struct xr_end *e)
{
	struct tm tm;
	time_t t = (time_t)e->at;
	char when[32] = "";

	if (!e->set)
	{
		fputs("none", f);
		return;
	}
	if (e->at > 0 && localtime_r(&t, &tm))
		strftime(when, sizeof when, " %Y-%m-%d %H:%M", &tm);
	sr_put_plain(f, e->session);
	fprintf(f, "%s %s: ", when, sk_name[e->who]);
	sr_put_plain(f, e->snip);
}

void
xr_ends_text(FILE *f, const struct xr_ends *e)
{
	fputs("first: ", f);
	sr_end_text(f, &e->first);
	fputs(" / latest: ", f);
	sr_end_text(f, &e->latest);
	fputc('\n', f);
}

int
xr_search_print(FILE *f, const struct xr_search *s, const char *session,
                const char *session_id, const char *corpus, const char *why)
{
	struct xr_ends e = { 0 };

	fputs("{\"schema\":1,\"session\":", f);
	xr_put_str(f, session);
	fputs(",\"session_id\":", f);
	xr_put_str(f, session_id);
	fprintf(f, ",\"corpus\":\"%s\",\"text\":", corpus);
	xr_put_str(f, s->text);
	sr_put_hits(f, s, why, 0);
	xr_ends_add(&e, s, session, session_id, 0);
	xr_ends_json(f, &e);
	xr_ends_free(&e);
	fputs("}\n", f);
	return fflush(f) == 0 && !ferror(f) ? 0 : -1;
}

/* ---- --since (#516): what came up since a time ---------------------------- */

#define XS_CHAPTERS 20
#define XS_REFS 30

struct xr_since
{
	long long since;
	struct xr_index *x;
	struct xr_sink to;
	long long t0;
};

/* a mention at or after since goes to the index, the rest are older */
static void
xs_hit(void *ctx, const struct xr_hit *h)
{
	struct xr_since *s = ctx;

	if (!h->title && h->at >= s->since)
		s->to.hit(s->to.ctx, h);
}

/* #460: the index behind a sink: its own, or --since's */
static struct xr_index *
ix_of(const struct xr_sink *k)
{
	if (k && k->hit == ix_hit)
		return k->ctx;
	if (k && k->hit == xs_hit)
		return ix_of(&((const struct xr_since *)k->ctx)->to);
	return NULL;
}

static int
xs_newest(const void *pa, const void *pb)
{
	const struct xr_ent *a = *(const struct xr_ent *const *)pa;
	const struct xr_ent *b = *(const struct xr_ent *const *)pb;

	if (a->lastat != b->lastat)
		return a->lastat > b->lastat ? -1 : 1;
	if (a->last != b->last)
		return a->last > b->last ? -1 : 1;
	/* one line's refs: the later mention first (QA 1.113.0 NIT-UR9b) */
	return a->lastord > b->lastord ? -1 : a->lastord < b->lastord;
}

/* The time cap after each line: it stops a window mid-read (QA 1.113.0
** LOW-UR1). */
static int
xs_tick(void *ctx, uint64_t bytes)
{
	(void)bytes;
	return xr_now_ms() - ((const struct xr_since *)ctx)->t0 >= xr_lim.ms;
}

/* A chapter with a time before since: every newer turn is in the window. */
static int
xs_reached(const struct xr_chapters *ch, long long since)
{
	size_t i;

	for (i = 0; i < ch->n; i++)
	{
		const struct xr_chapter *c = xr_chapter_at(ch, i);

		if (c && c->at >= 0 && c->at < since)
			return 1;
	}
	return 0;
}

uint64_t xr_since_bytes;

int
xr_since_print(FILE *f, int fd, uint64_t size, uint64_t ino, int codex,
               const char *session, long long since, long long t0)
{
	struct xr_since s = { since, NULL, { NULL, NULL }, t0 };
	struct xr_sink k = { xs_hit, &s };
	struct xr_claude *d = NULL, *pd = NULL;
	struct xr_index *px = NULL;
	const struct xr_chapters *ch = NULL;
	const struct xr_ent **v = NULL;
	uint64_t win = XR_CHUNK < xr_lim.bytes ? XR_CHUNK : xr_lim.bytes, done = 0;
	size_t i, n = 0, out = 0;
	int more = 0, rc = -1, partial = 0;

	/* newest first: a window of the file's end, four times as big each
	** round, till it holds a turn begun before since or the whole file;
	** --search's caps (3.8) stop it short, partial: the bytes of every
	** round count, and the time cap stops a round mid-read, the round
	** before it standing (the first, 1 MB at most, always runs whole).
	** shortcut: each round decodes its whole window again, as a turn or a
	** tool call can span rounds; a per-round head needs merged decoders */
	for (;;)
	{
		uint64_t next;

		if (!(d = xr_claude_new()) || !(s.x = xr_index_new()))
			goto out;
		if (codex)
			xr_claude_codex(d);
		xr_index_sink(s.x, &s.to);
		xr_claude_refs(d, &k, ino, pd ? xs_tick : NULL, &s);
		if (xr_claude_window(d, fd, size, win) < 0)
			goto out;
		if (pd && d->halt)	/* the time cap: the last whole round stands */
		{
			xr_claude_free(d);
			xr_index_free(s.x);
			d = pd, s.x = px, pd = NULL, px = NULL;
			partial = 1;
			break;
		}
		xr_claude_free(pd);
		xr_index_free(px);
		pd = NULL, px = NULL;
		done += win < size ? win : size;
		xr_since_bytes = done;	/* #874: --perf's bytes: every round's */
		if (win >= size || xs_reached(xr_claude_chapters(d), since))
			break;
		next = win > size / 4 ? size : win * 4;
		if (next > xr_lim.bytes - done)
			next = xr_lim.bytes - done;
		if (next <= win || xr_now_ms() - t0 >= xr_lim.ms)
		{
			partial = 1;
			break;
		}
		pd = d, px = s.x, d = NULL, s.x = NULL;
		win = next;
	}
	ch = xr_claude_chapters(d);
	fputs("{\"schema\":1,\"session\":", f);
	xr_put_str(f, session);
	fprintf(f, ",\"since\":%lld,\"chapters\":[", since);
	for (i = ch->n; i-- > 0;)
	{
		const struct xr_chapter *c = xr_chapter_at(ch, i);

		/* a cut window's first turn began before it: not a turn begun */
		if (!c || c->at < since || (partial && !i && c->partial))
			continue;
		if (out == XS_CHAPTERS)
		{
			more = 1;
			break;
		}
		fputs(out++ ? ",{\"chapter\":" : "{\"chapter\":", f);
		xr_put_str(f, c->anchor);
		fputs(",\"turn_title\":", f);
		put_or_null(f, c->title[0] ? c->title : NULL);
		fprintf(f, ",\"at\":%lld}", c->at);
	}
	fputs("],\"refs\":[", f);
	if (s.x->n && !(v = malloc(s.x->n * sizeof *v)))
		goto out;
	for (i = 0; i < s.x->n; i++)
		if (s.x->v[i].key && s.x->v[i].nunit && ix_shown(s.x, &s.x->v[i]))
			v[n++] = &s.x->v[i];
	if (n)
		qsort(v, n, sizeof *v, xs_newest);
	more |= n > XS_REFS;
	for (i = 0; i < n && i < XS_REFS; i++)
	{
		fputs(i ? ",{\"key\":" : "{\"key\":", f);
		xr_put_str(f, v[i]->key);
		fprintf(f, ",\"shape\":\"%s\",\"text\":", xr_shape_name[v[i]->shape]);
		xr_put_str(f, v[i]->shape == XR_TERM && v[i]->full[0] ? v[i]->full
		              : strchr(v[i]->key, ':') + 1);
		fprintf(f, ",\"count\":%llu,\"last_at\":%lld}",
		        (unsigned long long)ix_count(s.x, v[i]), v[i]->lastat);
	}
	fprintf(f, "],\"more\":%s,\"partial\":%s}\n", more ? "true" : "false",
	        partial ? "true" : "false");
	rc = fflush(f) == 0 && !ferror(f) ? 0 : 1;
out:
	free(v);
	xr_claude_free(d);
	xr_index_free(s.x);
	xr_claude_free(pd);
	xr_index_free(px);
	return rc;
}

/* --prompts and --refs (#767): the light reads of the corpus xr_print would
** write, newest first, limit rows at most. A prompt's text is its chapter's
** title, the corpus's only copy of it: the first line, XR_TITLE_MAX scalars.
** shortcut: "cut" is a title at the cap (a longer first line); a prompt cut
** to its first line is not flagged; upgrade with a flag from xr_title. */
int
xr_light_print(FILE *f, const struct xr_answer *a, int refs, size_t limit)
{
	const struct xr_chapters *ch = a->ch;
	const struct xr_index *x = a->refs;
	const struct xr_ent **v = NULL;
	size_t i, n = 0, count = 0, all = 0;
	uint64_t dropped = 0;

	if (refs && x && x->n && !(v = malloc(x->n * sizeof *v)))
		return -1;
	fprintf(f, "{\"schema\":1,\"block\":\"%s\",\"session\":",
	        refs ? "refs" : "prompts");
	xr_put_str(f, a->session);
	fputs(",\"session_id\":", f);
	xr_put_str(f, a->session_id);
	fprintf(f, ",\"source\":\"%s\",\"live\":%s,\"partial\":%s}\n", a->corpus,
	        a->live ? "true" : "false", a->complete ? "false" : "true");
	if (!refs && ch)
	{
		uint64_t first = ch->total - ch->n;

		dropped = first;
		for (i = ch->n; i-- > 0 && !ferror(f);)
		{
			const struct xr_chapter *c = xr_chapter_at(ch, i);
			const unsigned char *u;
			size_t sc = 0;

			if (!c)
				continue;
			if (count == limit)
			{
				dropped += i + 1;
				break;
			}
			for (u = (const unsigned char *)c->title; *u; u++)
				sc += (*u & 0xc0) != 0x80;
			fputs("{\"prompt\":{\"anchor\":", f);
			xr_put_str(f, c->anchor);
			fprintf(f, ",\"i\":%llu,\"offset\":%llu,\"at\":",
			        (unsigned long long)(first + i + 1),
			        (unsigned long long)c->offset);
			if (c->at >= 0)
				fprintf(f, "%lld", c->at);
			else
				fputs("null", f);
			fprintf(f, ",\"kind\":\"%s\",\"text\":", c->kind);
			xr_put_str(f, c->title);
			if (sc >= XR_TITLE_MAX)
				fputs(",\"cut\":true", f);
			put_auto(f, c);
			if (resp_src(ch, i) != c)	/* #906: as put_chapter */
			{
				fputs(",\"response_from\":", f);
				xr_put_str(f, resp_src(ch, i)->anchor);
			}
			fputs("}}\n", f);
			count++;
		}
	}
	if (refs && x)
	{
		dropped = x->dropped;
		for (i = 0; i < x->n; i++)
			if (ix_shown(x, &x->v[i]))
				v[n++] = &x->v[i];
		if (n)
			qsort(v, n, sizeof *v, xs_newest);
		for (i = 0; i < n && count < limit && !ferror(f); i++, count++)
		{
			fputs("{\"ref\":{\"key\":", f);
			xr_put_str(f, v[i]->key);
			fprintf(f, ",\"shape\":\"%s\",\"text\":",
			        xr_shape_name[v[i]->shape]);
			xr_put_str(f, v[i]->shape == XR_TERM && v[i]->full[0]
			              ? v[i]->full : strchr(v[i]->key, ':') + 1);
			fprintf(f, ",\"count\":%llu,\"last_offset\":%llu,\"last_at\":",
			        (unsigned long long)ix_count(x, v[i]),
			        (unsigned long long)v[i]->last);
			if (v[i]->lastat >= 0)
				fprintf(f, "%lld", v[i]->lastat);
			else
				fputs("null", f);
			fputs("}}\n", f);
		}
		all = n;
	}
	free(v);
	if (!ferror(f))
		fprintf(f, "{\"done\":true,\"count\":%zu,\"dropped\":%llu}\n", count,
		        (unsigned long long)(dropped + all - (refs ? count : 0)));
	return fflush(f) == 0 && !ferror(f) ? 0 : -1;
}

uint64_t
xr_search_bytes(const struct xr_search *s)
{
	return s->bytes;
}

size_t
xr_search_hits(const struct xr_search *s)
{
	return s->n;
}

void
xr_search_group(FILE *f, const struct xr_search *s, const char *session,
                const char *session_id, const char *corpus, int live,
                const char *project, long long last_active, const char *why)
{
	const struct sr_hit *h = s->n ? sr_shown(s, 0) : NULL;

	fputs("{\"session\":", f);
	xr_put_str(f, session);
	fputs(",\"session_id\":", f);
	put_or_null(f, session_id && session_id[0] ? session_id : NULL);
	fprintf(f, ",\"corpus\":\"%s\",\"live\":%s,\"project\":", corpus,
	        live ? "true" : "false");
	put_or_null(f, project && project[0] ? project : NULL);
	fputs(",\"last_active\":", f);
	put_at(f, last_active);
	fputs(",\"turn_title\":", f);
	put_or_null(f, h && h->chapter[0] && !h->pend ? h->title : NULL);
	sr_put_hits(f, s, why, 1);
	fputc('}', f);
}

/* s for a terminal: C0, DEL and C1 controls (U+0080-009F) as a space, so a
** transcript's title or tool name can't send escape sequences (#498); the
** bidi controls too (U+061C, 200E/F, 202A-E, 2066-9), which reorder the
** line after them */
static void
sr_put_plain(FILE *f, const char *s)
{
	const unsigned char *u = (const unsigned char *)s;

	for (; *u; u++)
		if (*u < 0x20 || *u == 0x7f)
			fputc(' ', f);
		else if (*u == 0xc2 && u[1] >= 0x80 && u[1] <= 0x9f)
			fputc(' ', f), u++;
		else if ((*u == 0xd8 && u[1] == 0x9c) ||
		         (*u == 0xe2 && u[1] == 0x80 && (u[2] == 0x8e ||
		          u[2] == 0x8f || (u[2] >= 0xaa && u[2] <= 0xae))) ||
		         (*u == 0xe2 && u[1] == 0x81 && u[2] >= 0xa6 &&
		          u[2] <= 0xa9))
			fputc(' ', f), u += *u == 0xd8 ? 1 : 2;
		else
			fputc(*u, f);
}

void
xr_search_text(FILE *f, const struct xr_search *s, const char *session,
               long long last_active)
{
	const char *prev = "";
	char when[32] = "";
	struct tm tm;
	time_t t = (time_t)last_active;
	size_t k, ans = sr_answer(s);

	if (last_active > 0 && localtime_r(&t, &tm))
		strftime(when, sizeof when, "  %Y-%m-%d %H:%M", &tm);
	sr_put_plain(f, session);
	fprintf(f, "%s  %zu hit%s%s\n", when, s->n, s->n == 1 ? "" : "s",
	        s->more ? ", more" : "");
	for (k = 0; k < s->n; k++)
	{
		const struct sr_hit *h = sr_shown(s, k);
		const char *ti = h->chapter[0] && !h->pend && h->title ? h->title
		                 : "(no turn title)";

		if (strcmp(ti, prev))	/* a header per turn, as the card's */
		{
			fputs("  ", f);
			sr_put_plain(f, ti);
			fputc('\n', f);
		}
		prev = ti;
		fprintf(f, "%s  %s", k == ans ? "\xe2\x86\x92 " : "  ",
		        sk_name[h->who]);
		if (h->tool)
		{
			fputc(' ', f);
			sr_put_plain(f, h->tool);
		}
		fputs(": ", f);
		sr_put_plain(f, h->snip ? h->snip : "");	/* sr_snip: no C0/C1 */
		fputc('\n', f);
	}
}

/* ---- --tasks (#319): the session's task list -------------------------------- */

/* The shapes, checked 2026-11-14: Claude Code's Agent SDK reference
** (TaskCreateInput {subject, description, activeForm?}, TaskCreateOutput
** {task: {id, subject}}, TaskUpdateInput {taskId, status?, subject?,
** description?, activeForm?, addBlocks?, addBlockedBy?, ...}, TodoWriteInput
** {todos: [{content, status, activeForm}]}); codex-rs (plan_tool.rs's
** UpdatePlanArgs {explanation?, plan: [{step, status}]}, a function tool
** named update_plan: the rollout keeps its function_call, never the
** PlanUpdate event, rollout/src/policy.rs). */
static const char *const A_TASK[] = { "task", 0 };
static const char *const A_TASKID[] = { "taskId", 0 };
static const char *const A_SUBJECT[] = { "subject", 0 };
static const char *const A_DESC[] = { "description", 0 };
static const char *const A_AFORM[] = { "activeForm", 0 };
static const char *const A_STATUS[] = { "status", 0 };
static const char *const A_TODOS[] = { "todos", 0 };
static const char *const A_PLAN[] = { "plan", 0 };
static const char *const A_STEP[] = { "step", 0 };
static const char *const A_ADDBY[] = { "addBlockedBy", 0 };
static const char *const A_ADDBL[] = { "addBlocks", 0 };

#define TK_LABEL       24		/* scalars of a status word kept */
#define TK_BUCKETS     65536		/* the id hash's chains (2^n) */
#define TK_NOCH        UINT64_MAX	/* no chapter */

enum { TS_PENDING, TS_ACTIVE, TS_DONE, TS_DROPPED };
static const char *const ts_name[] = { "pending", "active", "done",
                                       "dropped" };
static const char *const ts_word[] = { "pending", "in_progress", "completed",
                                       "deleted" };

/* One task. Its line stays under 64 KB: three cut texts, a label, an id and
** XR_TASK_DEPS ids of at most XR_ID_MAX bytes, each escaped at most 6x. */
struct tk_row
{
	char *id, *title, *label;	/* never NULL in a row that is not gone */
	char *active, *note;		/* NULL for none */
	char *desc;		/* the whole description, XR_DESC at most; NULL for none */
	int dcut;		/* desc was cut at XR_DESC */
	char **dep;
	int ndep, status;
	int gone;		/* a create that failed, an id created again */
	int linked, hnext;	/* in the id hash; the next slot of its chain */
	uint64_t th;		/* the full text's hash (TodoWrite, update_plan) */
	long long created, updated;
	uint64_t ch, cch;	/* the chapters' offsets, TK_NOCH */
};

struct tk_open
{
	char *tuid;		/* a TaskCreate's call id */
	uint64_t ord;		/* its row, until the result names the id */
};

struct xr_tasks
{
	/* the Task tools' rows: a ring of cap slots (ord % cap), the newest
	** XR_TASKS of total; ids hashed to slots */
	struct tk_row *v;
	size_t cap, n;
	uint64_t total;
	int *bucket;
	struct tk_open open[XR_PENDING];
	int nopen;
	/* TodoWrite's or update_plan's latest list: wn rows, the first wbase
	** positions dropped by the cap */
	struct tk_row *w;
	size_t wn, wbase;
	size_t badid;		/* creates whose result's id is unusable */
	int last;		/* the kind used last: 1 the Task tools, 2 a list */
	int codex;		/* the list is update_plan's */
	uint64_t ino;
};

struct xr_tasks *
xr_tasks_new(void)
{
	return calloc(1, sizeof(struct xr_tasks));
}

static void
tk_row_free(struct tk_row *r)
{
	int k;

	free(r->id);
	free(r->title);
	free(r->label);
	free(r->active);
	free(r->note);
	free(r->desc);
	for (k = 0; k < r->ndep; k++)
		free(r->dep[k]);
	free(r->dep);
	memset(r, 0, sizeof *r);
}

void
xr_tasks_free(struct xr_tasks *t)
{
	size_t k;
	int i;

	if (!t)
		return;
	for (k = 0; k < t->n; k++)
		tk_row_free(&t->v[(t->total - t->n + k) % t->cap]);
	for (k = 0; k < t->wn; k++)
		tk_row_free(&t->w[k]);
	for (i = 0; i < t->nopen; i++)
		free(t->open[i].tuid);
	free(t->v);
	free(t->w);
	free(t->bucket);
	free(t);
}

void
xr_claude_tasks(struct xr_claude *d, struct xr_tasks *t, uint64_t ino)
{
	d->tk = t;
	if (t)	/* NULL: detached (#899) */
		t->ino = ino;
}

static char *
tk_dup(const char *s, size_t n)
{
	char *o = malloc(n + 1);

	if (o)
	{
		memcpy(o, s, n);
		o[n] = '\0';
	}
	return o;
}

/* key's string in obj as a title (xr_title); "" for none when keep, else
** NULL; *th, when set, the whole text's hash */
static char *
tk_text(const struct json_parser *p, int obj, const char *const *key,
        int keep, uint64_t *th)
{
	char b[XR_TITLE_MAX * 4 + 1], *s;
	size_t n = 0;

	s = k_str(p, obj, key, &n);
	if (th)
		*th = s ? fnv(s, n) : 0;
	if (!s)
		return keep ? tk_dup("", 0) : NULL;
	xr_title(s, n, b, sizeof b);
	free(s);
	return b[0] || keep ? tk_dup(b, strlen(b)) : NULL;
}

/* key's string whole, as a memory body is: XR_DESC bytes at most, cut on a
** scalar; NULL for none or empty; *cut set when cut */
static char *
tk_desc(const struct json_parser *p, int obj, const char *const *key, int *cut)
{
	size_t n = 0;
	char *s = k_str(p, obj, key, &n);

	*cut = 0;
	if (s && n > XR_DESC)
	{
		for (n = XR_DESC; n && ((unsigned char)s[n] & 0xc0) == 0x80; n--)
			;
		s[n] = '\0';
		*cut = 1;
	}
	if (s && !s[0])
	{
		free(s);
		s = NULL;
	}
	return s;
}

/* An id: a string of 1..XR_ID_MAX bytes, or a whole number as written (a
** model may send 3 for "3"). malloc'd, else NULL. */
static char *
tk_id(const struct json_parser *p, int v)
{
	const char *s;
	size_t n = 0, k;
	char *o;

	if (v < 0)
		return NULL;
	if (p->tok[v].kind == JSON_PRIMITIVE)
	{
		s = p->text + p->tok[v].start;
		n = (size_t)(p->tok[v].end - p->tok[v].start);
		for (k = 0; k < n && s[k] >= '0' && s[k] <= '9'; k++)
			;
		return n && k == n && n <= 20 ? tk_dup(s, n) : NULL;
	}
	if ((o = j_str(p, v, &n)) && (!n || n > XR_ID_MAX))
	{
		free(o);
		o = NULL;
	}
	return o;
}

static int
tk_word(const char *w)
{
	int k;

	for (k = 0; k < 4; k++)
		if (!strcmp(w, ts_word[k]))
			return k;
	return -1;
}

static uint64_t
tk_ch(struct xr_claude *d)
{
	struct xr_chapter *x = cur(d);

	return x ? x->offset : TK_NOCH;
}

static size_t
tk_hash(const char *id)
{
	return (size_t)(fnv(id, strlen(id)) & (TK_BUCKETS - 1));
}

/* the slot of the row with this id, -1 */
static long
tk_find(const struct xr_tasks *t, const char *id)
{
	int s;

	for (s = t->bucket ? t->bucket[tk_hash(id)] : -1; s >= 0;
	     s = t->v[s].hnext)
		if (!strcmp(t->v[s].id, id))
			return s;
	return -1;
}

static void
tk_unlink(struct xr_tasks *t, int s)
{
	int *pp = &t->bucket[tk_hash(t->v[s].id)];

	while (*pp >= 0 && *pp != s)
		pp = &t->v[*pp].hnext;
	if (*pp == s)
		*pp = t->v[s].hnext;
	t->v[s].linked = 0;
}

/* A new row at the ring's end, zeroed; past XR_TASKS the oldest goes. NULL
** out of memory. The ring grows only before it wraps, so a row's slot stays
** ord % cap. */
static struct tk_row *
tk_push(struct xr_tasks *t)
{
	struct tk_row *r;
	size_t s;

	if (t->n == t->cap && t->cap < XR_TASKS)
	{
		size_t nc = t->cap ? t->cap * 2 : 64;
		struct tk_row *nv;

		if (nc > XR_TASKS)
			nc = XR_TASKS;
		if (!(nv = realloc(t->v, nc * sizeof *nv)))
			return NULL;
		t->v = nv;
		t->cap = nc;
	}
	s = (size_t)(t->total % t->cap);
	r = &t->v[s];
	if (t->n == t->cap)
	{
		if (r->linked)
			tk_unlink(t, (int)s);
		tk_row_free(r);
		t->n--;
	}
	memset(r, 0, sizeof *r);
	r->hnext = -1;
	t->n++;
	t->total++;
	return r;
}

/* id (taken) into r's blocked_by, once; 1 when added */
static int
tk_dep(struct tk_row *r, char *id)
{
	char **nd;
	int k;

	for (k = 0; id && k < r->ndep && strcmp(r->dep[k], id); k++)
		;
	if (!id || k < r->ndep || r->ndep == XR_TASK_DEPS ||
	    !(nd = realloc(r->dep, (size_t)(r->ndep + 1) * sizeof *nd)))
	{
		free(id);
		return 0;
	}
	r->dep = nd;
	r->dep[r->ndep++] = id;
	return 1;
}

/* *f = v (taken; NULL is none); 1 when it changed */
static int
tk_set(char **f, char *v)
{
	int c = !*f != !v || (v && strcmp(*f, v));

	free(*f);
	*f = v;
	return c;
}

static void
tk_mark(struct xr_claude *d, struct tk_row *r)
{
	r->updated = d->at;
	r->ch = tk_ch(d);
}

static void
tk_create(struct xr_claude *d, const struct json_parser *p, int use, int in)
{
	struct xr_tasks *t = d->tk;
	struct tk_row *r = tk_push(t);
	char pid[24], *tuid;

	if (!r)
		return;
	/* provisional until the result names it (never a real id: those
	** have no '?') */
	snprintf(pid, sizeof pid, "?%llu", (unsigned long long)t->total);
	r->id = tk_dup(pid, strlen(pid));
	r->title = tk_text(p, in, A_SUBJECT, 1, NULL);
	r->label = tk_dup("pending", 7);
	r->active = tk_text(p, in, A_AFORM, 0, NULL);
	r->note = tk_text(p, in, A_DESC, 0, NULL);
	r->desc = tk_desc(p, in, A_DESC, &r->dcut);
	r->status = TS_PENDING;
	r->gone = !r->id || !r->title || !r->label;
	r->created = r->updated = d->at;
	r->cch = r->ch = tk_ch(d);
	if (r->gone || !(tuid = k_str(p, use, A_ID, NULL)))
		return;
	if (t->nopen == XR_PENDING)	/* the oldest stays provisional */
	{
		free(t->open[0].tuid);
		memmove(t->open, t->open + 1, --t->nopen * sizeof *t->open);
	}
	t->open[t->nopen].tuid = tuid;
	t->open[t->nopen++].ord = t->total - 1;
}

/* A tool_result part: a TaskCreate's names its task's id in the line's
** toolUseResult; one without (the create failed) takes the row back. An id
** made again (a resumed transcript's replay) replaces the older row, whose
** times stand while the title does. */
static void
tk_result(struct xr_claude *d, const struct json_parser *p, int part)
{
	struct xr_tasks *t = d->tk;
	char *tuid = k_str(p, part, A_TUID, NULL), *id;
	struct tk_row *r, *x;
	uint64_t ord;
	int k, tur, task;
	long o;

	for (k = 0; tuid && k < t->nopen && strcmp(t->open[k].tuid, tuid); k++)
		;
	free(tuid);
	if (!tuid || k == t->nopen)
		return;
	ord = t->open[k].ord;
	free(t->open[k].tuid);
	memmove(t->open + k, t->open + k + 1,
	        (size_t)(t->nopen - k - 1) * sizeof *t->open);
	t->nopen--;
	if (ord < t->total - t->n || (r = &t->v[ord % t->cap])->gone)
		return;	/* gone past the cap */
	tur = k_obj(p, 0, A_TUR);
	task = tur >= 0 ? k_obj(p, tur, A_TASK) : -1;
	if (!t->bucket && (t->bucket = malloc(TK_BUCKETS * sizeof *t->bucket)))
		memset(t->bucket, 0xff, TK_BUCKETS * sizeof *t->bucket);	/* -1 */
	if (!(id = task >= 0 ? tk_id(p, j_get(p, task, A_ID)) : NULL) ||
	    !t->bucket)
	{
		/* an id given but null, empty, long or no string: left out,
		** counted */
		t->badid += task >= 0 && j_field(p, task, "id") >= 0;
		free(id);
		r->gone = 1;
		return;
	}
	if ((o = tk_find(t, id)) >= 0)
	{
		x = &t->v[o];
		if (!strcmp(x->title, r->title))
		{
			r->created = x->created;
			r->cch = x->cch;
		}
		tk_unlink(t, (int)o);
		x->gone = 1;
	}
	free(r->id);
	r->id = id;
	k = (int)tk_hash(id);
	r->hnext = t->bucket[k];
	t->bucket[k] = (int)(ord % t->cap);
	r->linked = 1;
}

static void
tk_update(struct xr_claude *d, const struct json_parser *p, int in)
{
	struct xr_tasks *t = d->tk;
	char *id = tk_id(p, j_get(p, in, A_TASKID)), *w, *s;
	struct tk_row *r;
	long o, x;
	int c = 0, k, v, i;

	/* an id this read has no row for (made before the read range, or
	** never): nothing to change */
	if ((o = id ? tk_find(t, id) : -1) < 0)
	{
		free(id);
		return;
	}
	r = &t->v[o];
	/* an unknown status word: Claude Code refuses the update's input */
	if ((w = k_str(p, in, A_STATUS, NULL)) && (k = tk_word(w)) >= 0)
	{
		c |= r->status != k;
		r->status = k;
		c |= tk_set(&r->label, tk_dup(ts_word[k], strlen(ts_word[k])));
	}
	free(w);
	if ((s = tk_text(p, in, A_SUBJECT, 0, NULL)))
		c |= tk_set(&r->title, s);
	if (j_get(p, in, A_AFORM) >= 0)
		c |= tk_set(&r->active, tk_text(p, in, A_AFORM, 0, NULL));
	if (j_get(p, in, A_DESC) >= 0)
	{
		c |= tk_set(&r->note, tk_text(p, in, A_DESC, 0, NULL));
		c |= tk_set(&r->desc, tk_desc(p, in, A_DESC, &k));
		r->dcut = k;
	}
	if ((v = j_get(p, in, A_ADDBY)) >= 0 && p->tok[v].kind == JSON_ARRAY)
		for (i = v + 1; i < p->tok[v].next; i = p->tok[i].next)
			c |= tk_dep(r, tk_id(p, i));
	/* addBlocks: this task blocks those, so they list it */
	if ((v = j_get(p, in, A_ADDBL)) >= 0 && p->tok[v].kind == JSON_ARRAY)
		for (i = v + 1; i < p->tok[v].next; i = p->tok[i].next)
		{
			char *b = tk_id(p, i);

			if (b && (x = tk_find(t, b)) >= 0 && x != o &&
			    tk_dep(&t->v[x], tk_dup(id, strlen(id))))
				tk_mark(d, &t->v[x]);
			free(b);
		}
	if (c)
		tk_mark(d, r);
	free(id);
}

/* TodoWrite's todos, update_plan's plan: the whole list again. A row whose
** text is the one at its position before keeps its created times, and its
** updated ones while its status and active text stand, so "when did this go
** to done" holds across calls. Past XR_TASKS the first positions go. */
static void
tk_replace(struct xr_claude *d, const struct json_parser *p, int arr,
           const char *const *text, const char *const *aform)
{
	struct xr_tasks *t = d->tk;
	struct tk_row *nv, *r, *o;
	size_t n = 0, skip, pos = 0, k = 0;
	char pid[24], *w;
	int i, st;

	if (arr < 0 || p->tok[arr].kind != JSON_ARRAY)
		return;
	for (i = arr + 1; i < p->tok[arr].next; i = p->tok[i].next)
		n += p->tok[i].kind == JSON_OBJECT;
	skip = n > XR_TASKS ? n - XR_TASKS : 0;
	if (!(nv = calloc(n > skip ? n - skip : 1, sizeof *nv)))
		return;
	for (i = arr + 1; i < p->tok[arr].next; i = p->tok[i].next)
	{
		if (p->tok[i].kind != JSON_OBJECT || pos++ < skip)
			continue;
		r = &nv[k];
		snprintf(pid, sizeof pid, "%zu", pos);
		r->id = tk_dup(pid, strlen(pid));
		r->title = tk_text(p, i, text, 1, &r->th);
		r->active = aform ? tk_text(p, i, aform, 0, NULL) : NULL;
		w = k_str(p, i, A_STATUS, NULL);
		st = w ? tk_word(w) : TS_PENDING;
		r->status = st >= 0 ? st : TS_PENDING;
		/* the source's own word, an unknown one cut */
		r->label = !w ? tk_dup("pending", 7)
		           : tk_dup(w, clip(w, strlen(w), TK_LABEL));
		free(w);
		if (!r->id || !r->title || !r->label)
		{
			tk_row_free(r);
			continue;
		}
		o = pos - 1 >= t->wbase && pos - 1 - t->wbase < t->wn
		    ? &t->w[pos - 1 - t->wbase] : NULL;
		if (o && o->th == r->th && !strcmp(o->title, r->title))
		{
			r->created = o->created;
			r->cch = o->cch;
			if (o->status == r->status && !strcmp(o->label, r->label) &&
			    !o->active == !r->active &&
			    (!r->active || !strcmp(o->active, r->active)))
			{
				r->updated = o->updated;
				r->ch = o->ch;
			}
			else
				tk_mark(d, r);
		}
		else
		{
			r->created = d->at;
			r->cch = tk_ch(d);
			tk_mark(d, r);
		}
		k++;
	}
	for (n = 0; n < t->wn; n++)
		tk_row_free(&t->w[n]);
	free(t->w);
	t->w = nv;
	t->wn = k;
	t->wbase = skip;
	t->last = 2;
	t->codex = d->codex;
}

static void
tk_codex(struct xr_claude *d, const struct json_parser *p)
{
	int pl = k_obj(p, 0, A_PAYLOAD);
	struct json_parser q;
	char *a;
	size_t n;

	if (pl < 0 || !k_streq(p, 0, A_TYPE, "response_item") ||
	    !k_streq(p, pl, A_TYPE, "function_call") ||
	    !k_streq(p, pl, A_NAME, "update_plan") ||
	    !(a = k_str(p, pl, A_ARGS, &n)))
		return;
	memset(&q, 0, sizeof q);
	if (tokens_max(a, n) <= XR_LINE_TOKENS && dch_json_parse(&q, a) >= 0 &&
	    q.tok[0].kind == JSON_OBJECT)
		tk_replace(d, &q, j_get(&q, 0, A_PLAN), A_STEP, NULL);
	dch_json_free(&q);
	free(a);
}

/* A main-thread line, after its decode (xr_claude_line). */
static void
tk_line(struct xr_claude *d, const struct json_parser *p)
{
	char *t, *name;
	int m, c, i, in;

	if (d->codex)
	{
		tk_codex(d, p);
		return;
	}
	t = k_str(p, 0, A_TYPE, NULL);
	c = (m = k_obj(p, 0, A_MESSAGE)) >= 0 ? j_get(p, m, A_CONTENT) : -1;
	for (i = c + 1; t && c >= 0 && p->tok[c].kind == JSON_ARRAY &&
	     i < p->tok[c].next; i = p->tok[i].next)
	{
		if (p->tok[i].kind != JSON_OBJECT)
			continue;
		if (!strcmp(t, "user") && k_streq(p, i, A_TYPE, "tool_result"))
			tk_result(d, p, i);
		else if (!strcmp(t, "assistant") &&
		         k_streq(p, i, A_TYPE, "tool_use") &&
		         (in = k_obj(p, i, A_INPUT)) >= 0 &&
		         (name = k_str(p, i, A_NAME, NULL)))
		{
			if (!strcmp(name, "TaskCreate") || !strcmp(name, "TaskUpdate"))
			{
				d->tk->last = 1;
				if (name[4] == 'C')
					tk_create(d, p, i, in);
				else
					tk_update(d, p, in);
			}
			else if (!strcmp(name, "TodoWrite"))
				tk_replace(d, p, j_get(p, in, A_TODOS), A_CONTENT, A_AFORM);
			free(name);
		}
	}
	free(t);
}

static void
tk_iso(FILE *f, long long at)
{
	time_t tt = (time_t)at;
	struct tm tm;
	char b[32];

	if (at < 0 || !gmtime_r(&tt, &tm) ||
	    !strftime(b, sizeof b, "%Y-%m-%dT%H:%M:%SZ", &tm))
		fputs("null", f);
	else
		fprintf(f, "\"%s\"", b);
}

static void
tk_anchor(FILE *f, uint64_t ino, uint64_t off)
{
	if (off == TK_NOCH)
		fputs("null", f);
	else
		fprintf(f, "\"f%llx:%llu\"", (unsigned long long)ino,
		        (unsigned long long)off);
}

static void
tk_put1(FILE *f, const struct xr_tasks *t, const struct tk_row *r, size_t dn,
        int cut)
{
	int k;

	fputs("{\"task\":{\"id\":", f);
	xr_put_str(f, r->id);
	fputs(",\"title\":", f);
	xr_put_str(f, r->title);
	fprintf(f, ",\"status\":\"%s\",\"label\":", ts_name[r->status]);
	xr_put_str(f, r->label);
	fputs(",\"active\":", f);
	put_or_null(f, r->active);
	fputs(",\"note\":", f);
	put_or_null(f, r->note);
	fputs(",\"description\":", f);
	if (r->desc)
	{
		char *d = tk_dup(r->desc, dn);

		put_or_null(f, d ? d : "");
		free(d);
	}
	else
		fputs("null", f);
	if (cut)
		fputs(",\"cut\":true", f);
	fputs(",\"created\":", f);
	tk_iso(f, r->created);
	fputs(",\"updated\":", f);
	tk_iso(f, r->updated);
	fputs(",\"chapter\":", f);
	tk_anchor(f, t->ino, r->ch);
	fputs(",\"created_chapter\":", f);
	tk_anchor(f, t->ino, r->cch);
	fputs(",\"blocked_by\":[", f);
	for (k = 0; k < r->ndep; k++)
	{
		if (k)
			fputc(',', f);
		xr_put_str(f, r->dep[k]);
	}
	fputs("],\"url\":null,\"group\":null}}\n", f);
}

/* a row's line, under XR_LINE: the description halved (cut) until it fits,
** as a memory body is */
static void
tk_put(FILE *f, const struct xr_tasks *t, const struct tk_row *r)
{
	size_t dn = r->desc ? strlen(r->desc) : 0, ll;
	int cut = r->dcut;
	char *line;
	FILE *m;

	for (;;)
	{
		line = NULL;
		if (!(m = open_memstream(&line, &ll)))
			return;
		tk_put1(m, t, r, dn, cut);
		if (fclose(m) != 0)
		{
			free(line);
			return;
		}
		if (ll <= XR_LINE || !dn)
			break;
		free(line);
		for (dn /= 2; dn && ((unsigned char)r->desc[dn] & 0xc0) == 0x80; dn--)
			;
		cut = 1;
	}
	fwrite(line, 1, ll, f);
	free(line);
}

int
xr_tasks_print(FILE *f, const struct xr_tasks *t, const char *session,
               const char *session_id, int partial, const char *warn,
               const char *block)
{
	int last = t ? t->last : 0;
	size_t k, count = 0, dropped = 0, n = 0;
	const struct tk_row *r;

	fputs("{\"schema\":1", f);
	if (block)
	{
		fputs(",\"block\":", f);
		xr_put_str(f, block);
	}
	fputs(",\"session\":", f);
	xr_put_str(f, session);
	fputs(",\"session_id\":", f);
	xr_put_str(f, session_id);
	fprintf(f, ",\"source\":\"%s\",\"title\":null,\"partial\":%s",
	        !last ? "none" : last == 2 && t->codex ? "codex" : "claude",
	        partial ? "true" : "false");
	if (warn && warn[0])
	{
		fputs(",\"warn\":", f);
		xr_put_str(f, warn);
	}
	fputs("}\n", f);
	if (last)
	{
		n = last == 1 ? t->n : t->wn;
		dropped = last == 1 ? (size_t)(t->total - t->n) + t->badid
		                    : t->wbase;
	}
	for (k = 0; k < n && !ferror(f); k++)
	{
		r = last == 1 ? &t->v[(t->total - t->n + k) % t->cap] : &t->w[k];
		if (!r->gone)
		{
			tk_put(f, t, r);
			count++;
		}
	}
	if (!ferror(f))
		fprintf(f, "{\"done\":true,\"count\":%zu,\"dropped\":%zu}\n", count,
		        dropped);
	return fflush(f) == 0 && !ferror(f) ? 0 : -1;
}

/* ---- --schedules (#684): crons, /loop wake-ups, Codex heartbeats -------- */

/* Claude Code's session crons die with it and live only in the transcript:
** CronCreate/CronDelete/ScheduleWakeup calls and results, scheduled_task_fire
** lines and the session_cron_carry snapshot, folded by the rules Claude Code
** itself uses on --resume. A Codex rollout shows only fired heartbeats. */

#define SCH_BUCKETS     1024		/* the id hash's chains (2^n) */
#define SCH_SNAP        256		/* tasks or ended ids a snapshot may list */
#define SCH_MAXAGE      (7 * 86400LL)	/* recurringMaxAgeMs' default */
#define SCH_ID_MAX      128		/* a Codex automation_id's bytes */
/* #800: a prompt's bytes, then "cut":true. 8 KiB escapes to 48 KiB at
** worst (\u00XX), and with cron, human and reason (XR_TITLE_MAX scalars
** each) a row stays under the 64 KiB line a reader keeps (XV_TLINE) */
#define SCH_PROMPT      (8u << 10)

enum { SCK_CRON, SCK_WAKEUP, SCK_HEART };
enum { SCS_PENDING, SCS_FIRED, SCS_DELETED, SCS_EXPIRED, SCS_ENDED };
enum { SCO_CREATE, SCO_DELETE, SCO_WAKE };
static const char *const sch_kind[] = { "cron", "wakeup", "heartbeat" };
static const char *const sch_stname[] = { "pending", "fired", "deleted",
                                       "expired", "ended" };

static const char *const A_CRON[] = { "cron", 0 };
static const char *const A_RECUR[] = { "recurring", 0 };
static const char *const A_HUMAN[] = { "humanSchedule", 0 };
static const char *const A_DURABLE[] = { "durable", 0 };
static const char *const A_NEXTF[] = { "nextFireAt", 0 };
static const char *const A_SCHEDF[] = { "scheduledFor", 0 };
static const char *const A_DELAY[] = { "clampedDelaySeconds", 0 };
static const char *const A_STOPPED[] = { "stopped", 0 };
static const char *const A_REASON[] = { "reason", 0 };
static const char *const A_NOOP[] = { "noop", 0 };
static const char *const A_TKIND[] = { "taskKind", 0 };
static const char *const A_STREAK[] = { "noOpStreak", 0 };
static const char *const A_TASKS[] = { "tasks", 0 };
static const char *const A_WAKEUP[] = { "wakeup", 0 };
static const char *const A_ENDED[] = { "ended", 0 };
static const char *const A_CREATEDAT[] = { "createdAt", 0 };

struct sch_row
{
	char *id;			/* never NULL */
	char *cron, *human, *prompt, *reason;	/* NULL for none */
	int kind, status, recurring, durable;
	int unk;		/* known from a fire only: recurring unsure */
	int perm;		/* the durable file's permanent: never ages out */
	int pcut;		/* prompt cut at SCH_PROMPT (#800) */
	int hnext;		/* the next row of its hash chain, -1 */
	long fires, noop;	/* noop -1: none */
	long long created, next, last;	/* epoch seconds, -1 none */
	uint64_t ch, cch;	/* the chapters' offsets, TK_NOCH */
	uint64_t upd, snap;	/* the line of the last change, of the last
				** snapshot listing it */
};

struct sch_open
{
	char *tuid;
	char *a, *b, *c;	/* create: cron, prompt; delete: id; wake-up:
				** prompt, reason */
	int kind, flag;		/* SCO_*; create: recurring, wake-up: noop */
	int cut;		/* b cut at SCH_PROMPT (#800) */
};

struct xr_scheds
{
	struct sch_row *v;	/* oldest first; past XR_SCHEDS the oldest go */
	size_t n, cap, dropped;
	int bucket[SCH_BUCKETS];
	struct sch_open open[XR_PENDING];
	int nopen, codex;
	uint64_t seq, ino;	/* seq: lines seen */
	char **thr;		/* #859: unpacked sidechain threads, until
				** xr_claude_resume takes them */
	int nthr;
	struct pend *pend;	/* #866: unpacked open calls and their order,
				** until xr_claude_resume takes them */
	char **ord;
	int npend, nord;
};

struct xr_scheds *
xr_scheds_new(void)
{
	struct xr_scheds *s = calloc(1, sizeof *s);

	if (s)
		memset(s->bucket, 0xff, sizeof s->bucket);	/* -1 */
	return s;
}

static void
sch_row_free(struct sch_row *r)
{
	free(r->id);
	free(r->cron);
	free(r->human);
	free(r->prompt);
	free(r->reason);
}

static void
sch_open_free(struct sch_open *o)
{
	free(o->tuid);
	free(o->a);
	free(o->b);
	free(o->c);
}

void
xr_scheds_free(struct xr_scheds *s)
{
	size_t k;
	int i;

	if (!s)
		return;
	for (k = 0; k < s->n; k++)
		sch_row_free(&s->v[k]);
	for (i = 0; i < s->nopen; i++)
		sch_open_free(&s->open[i]);
	for (i = 0; i < s->nthr; i++)
		free(s->thr[i]);
	free(s->thr);
	for (i = 0; i < s->npend; i++)
		free(s->pend[i].id);
	free(s->pend);
	for (i = 0; i < s->nord; i++)
		free(s->ord[i]);
	free(s->ord);
	free(s->v);
	free(s);
}

void
xr_claude_scheds(struct xr_claude *d, struct xr_scheds *s, uint64_t ino)
{
	d->sc = s;
	if (s)	/* NULL: detached (#899) */
	{
		s->ino = ino;
		s->codex = d->codex;
	}
}

static size_t
sch_hash(const char *id)
{
	return (size_t)(fnv(id, strlen(id)) & (SCH_BUCKETS - 1));
}

static struct sch_row *
sch_find(struct xr_scheds *s, const char *id)
{
	int k;

	for (k = s->bucket[sch_hash(id)]; k >= 0; k = s->v[k].hnext)
		if (!strcmp(s->v[k].id, id))
			return &s->v[k];
	return NULL;
}

static void
sch_touch(struct xr_claude *d, struct sch_row *r)
{
	r->upd = d->sc->seq;
	r->ch = tk_ch(d);
}

/* id's row, made (pending, this line's) when absent; id taken. NULL out of
** memory. A row pointer holds only until the next sch_get. */
static struct sch_row *
sch_get(struct xr_claude *d, char *id, int kind)
{
	struct xr_scheds *s = d->sc;
	struct sch_row *r = NULL;
	size_t k, h;

	if (!id || (r = sch_find(s, id)) != NULL)
	{
		free(id);
		return r;
	}
	if (s->n == XR_SCHEDS)
	{
		/* shortcut: an O(n) shift and rehash per row past the cap;
		** upgrade to a ring if real sessions near XR_SCHEDS */
		sch_row_free(&s->v[0]);
		memmove(s->v, s->v + 1, --s->n * sizeof *s->v);
		s->dropped++;
		memset(s->bucket, 0xff, sizeof s->bucket);
		for (k = 0; k < s->n; k++)
		{
			h = sch_hash(s->v[k].id);
			s->v[k].hnext = s->bucket[h];
			s->bucket[h] = (int)k;
		}
	}
	if (s->n == s->cap)
	{
		size_t nc = s->cap ? s->cap * 2 : 16;
		struct sch_row *nv;

		if (nc > XR_SCHEDS)
			nc = XR_SCHEDS;
		if (!(nv = realloc(s->v, nc * sizeof *nv)))
		{
			free(id);
			return NULL;
		}
		s->v = nv;
		s->cap = nc;
	}
	r = &s->v[s->n];
	memset(r, 0, sizeof *r);
	r->id = id;
	r->kind = kind;
	r->noop = -1;
	r->next = r->last = -1;
	r->created = d->at;
	r->cch = tk_ch(d);
	sch_touch(d, r);
	h = sch_hash(id);
	r->hnext = s->bucket[h];
	s->bucket[h] = (int)s->n++;
	return r;
}

static char *
sch_text(const struct json_parser *p, int obj, const char *const *key)
{
	return obj >= 0 ? tk_text(p, obj, key, 0, NULL) : NULL;
}

/* *f = v when v is some (taken) */
static void
sch_set(char **f, char *v)
{
	if (v)
	{
		free(*f);
		*f = v;
	}
}

/* s[0..n)'s length at most SCH_PROMPT, cut on a scalar (*cut set) */
static size_t
sch_cut(const char *s, size_t n, int *cut)
{
	*cut = n > SCH_PROMPT;
	if (*cut)
		for (n = SCH_PROMPT; n && ((unsigned char)s[n] & 0xc0) == 0x80; n--)
			;
	return n;
}

/* obj's prompt whole, SCH_PROMPT bytes at most (#800: was its title's 120
** scalars); NULL for none or empty */
static char *
sch_prompt(const struct json_parser *p, int obj, int *cut)
{
	size_t n = 0;
	char *s = obj >= 0 ? k_str(p, obj, A_PROMPT, &n) : NULL;

	*cut = 0;
	if (s)
		s[sch_cut(s, n, cut)] = '\0';
	if (s && !s[0])
	{
		free(s);
		s = NULL;
	}
	return s;
}

/* r's prompt = v when v is some (taken) */
static void
sch_setp(struct sch_row *r, char *v, int cut)
{
	if (v)
	{
		free(r->prompt);
		r->prompt = v;
		r->pcut = cut;
	}
}

/* epoch seconds of a number in ms (or s) or an ISO string; -1 */
static long long
sch_time(const struct json_parser *p, int obj, const char *const *key)
{
	int v = obj >= 0 ? j_get(p, obj, key) : -1;
	char *s;
	double x;
	long long t;

	if (v < 0)
		return -1;
	if (p->tok[v].kind == JSON_STRING)
	{
		t = (s = j_str(p, v, &(size_t){ 0 })) ? iso_time(s) : -1;
		free(s);
		return t;
	}
	if (p->tok[v].kind != JSON_PRIMITIVE)
		return -1;
	x = strtod(p->text + p->tok[v].start, NULL);
	if (x > 1e11)
		x /= 1000;
	return x > 0 && x < 1e12 ? (long long)x : -1;
}

/* a whole number >= 0, else -1 */
static long
sch_count(const struct json_parser *p, int obj, const char *const *key)
{
	int v = j_get(p, obj, key);
	double x;

	if (v < 0 || p->tok[v].kind != JSON_PRIMITIVE)
		return -1;
	x = strtod(p->text + p->tok[v].start, NULL);
	return x >= 0 && x < 1e9 ? (long)x : -1;
}

static void
sch_call(struct xr_claude *d, const struct json_parser *p, int use, int in,
        const char *name)
{
	struct xr_scheds *s = d->sc;
	struct sch_open o;

	memset(&o, 0, sizeof o);
	if (!strcmp(name, "CronCreate"))
	{
		o.kind = SCO_CREATE;
		o.a = sch_text(p, in, A_CRON);
		o.b = sch_prompt(p, in, &o.cut);
		o.flag = k_bool(p, in, A_RECUR);
	}
	else if (!strcmp(name, "CronDelete"))
	{
		o.kind = SCO_DELETE;
		o.a = tk_id(p, j_get(p, in, A_ID));
	}
	else if (!strcmp(name, "ScheduleWakeup"))
	{
		o.kind = SCO_WAKE;
		o.b = sch_prompt(p, in, &o.cut);
		o.c = sch_text(p, in, A_REASON);
		o.flag = k_bool(p, in, A_NOOP);
	}
	else
		return;
	if (!(o.tuid = k_str(p, use, A_ID, NULL)))
	{
		sch_open_free(&o);
		return;
	}
	if (s->nopen == XR_PENDING)	/* the oldest's result is not waited for */
	{
		sch_open_free(&s->open[0]);
		memmove(s->open, s->open + 1, --s->nopen * sizeof *s->open);
	}
	s->open[s->nopen++] = o;
}

static void
sch_human(char *b, size_t bn, long sec)
{
	if (sec >= 3600 && sec % 3600 == 0)
		snprintf(b, bn, "in %ldh", sec / 3600);
	else if (sec >= 60)
		snprintf(b, bn, "in %ldm", (sec + 30) / 60);
	else
		snprintf(b, bn, "in %lds", sec);
}

/* A tool_result part of an open call: a string toolUseResult or is_error
** (the call failed) changes nothing. */
static void
sch_result(struct xr_claude *d, const struct json_parser *p, int part)
{
	struct xr_scheds *s = d->sc;
	char *tuid = k_str(p, part, A_TUID, NULL), hb[32];
	struct sch_open o;
	struct sch_row *r;
	int k, tur;
	long sec;

	for (k = 0; tuid && k < s->nopen && strcmp(s->open[k].tuid, tuid); k++)
		;
	free(tuid);
	if (!tuid || k == s->nopen)
		return;
	o = s->open[k];
	memmove(s->open + k, s->open + k + 1,
	        (size_t)(s->nopen - k - 1) * sizeof *s->open);
	s->nopen--;
	tur = k_obj(p, 0, A_TUR);
	if (tur < 0 || k_bool(p, part, A_ERR))
		;
	else if (o.kind == SCO_CREATE)
	{
		if ((r = sch_get(d, tk_id(p, j_get(p, tur, A_ID)), SCK_CRON)))
		{
			sch_set(&r->cron, o.a);
			sch_setp(r, o.b, o.cut);
			o.a = o.b = NULL;
			sch_set(&r->human, sch_text(p, tur, A_HUMAN));
			r->recurring = j_get(p, tur, A_RECUR) >= 0
			               ? k_bool(p, tur, A_RECUR) : o.flag;
			r->durable = k_bool(p, tur, A_DURABLE);
			r->next = sch_time(p, tur, A_NEXTF);
			r->status = SCS_PENDING;
			r->unk = 0;
			if (r->created < 0)
				r->created = d->at;
			sch_touch(d, r);
		}
	}
	else if (o.kind == SCO_DELETE)
	{
		if (o.a && (r = sch_find(s, o.a)) && r->kind == SCK_CRON &&
		    (r->status == SCS_PENDING || r->status == SCS_ENDED))
		{
			r->status = SCS_DELETED;
			r->next = -1;
			sch_touch(d, r);
		}
	}
	else if (k_bool(p, tur, A_STOPPED))
	{
		if ((r = sch_find(s, "wakeup")))
		{
			r->status = SCS_DELETED;
			r->next = -1;
			sch_touch(d, r);
		}
	}
	else if (j_get(p, tur, A_SCHEDF) >= 0 &&
	         (r = sch_get(d, tk_dup("wakeup", 6), SCK_WAKEUP)))
	{
		/* a newer wake-up takes the slot; its fires carry over */
		r->status = SCS_PENDING;
		r->next = sch_time(p, tur, A_SCHEDF);
		if ((sec = sch_count(p, tur, A_DELAY)) >= 0)
		{
			sch_human(hb, sizeof hb, sec);
			sch_set(&r->human, tk_dup(hb, strlen(hb)));
		}
		sch_setp(r, o.b, o.cut);
		sch_set(&r->reason, o.c);
		o.b = o.c = NULL;
		r->noop = o.flag ? (r->noop > 0 ? r->noop : 0) + 1 : 0;
		r->created = d->at;
		r->cch = tk_ch(d);
		sch_touch(d, r);
	}
	sch_open_free(&o);
}

/* scheduled_task_fire: a cron's by taskId, a wake-up's (taskKind "loop") */
static void
sch_fire(struct xr_claude *d, const struct json_parser *p)
{
	struct xr_scheds *s = d->sc;
	struct sch_row *r;
	char *id;
	long st;

	if (k_streq(p, 0, A_TKIND, "loop"))
	{
		if (!(r = sch_get(d, tk_dup("wakeup", 6), SCK_WAKEUP)))
			return;
		r->status = SCS_FIRED;
	}
	else
	{
		if (!(id = tk_id(p, j_get(p, 0, A_TASKID))))
			return;
		if (!(r = sch_find(s, id)))
		{
			/* made before the read: one-shot until a snapshot says */
			if (!(r = sch_get(d, id, SCK_CRON)))
				return;
			r->unk = 1;
			r->status = SCS_FIRED;
			sch_set(&r->cron, sch_text(p, 0, A_CRON));
		}
		else
			free(id);
		if (r->status == SCS_DELETED || r->status == SCS_EXPIRED)
			return;
		r->status = r->recurring && !r->unk ? SCS_PENDING : SCS_FIRED;
	}
	if (!r->prompt)
		r->prompt = sch_prompt(p, 0, &r->pcut);
	r->fires++;
	r->last = d->at;
	r->next = -1;
	if ((st = sch_count(p, 0, A_STREAK)) >= 0)
		r->noop = st;
	sch_touch(d, r);
}

/* an id list or task list of at most SCH_SNAP, each with an id; else -1 */
static int
sch_list(const struct json_parser *p, int arr, int objs)
{
	int i, n = 0, ok;
	char *id;

	if (arr < 0)
		return 0;
	if (p->tok[arr].kind != JSON_ARRAY)
		return -1;
	for (i = arr + 1; i < p->tok[arr].next; i = p->tok[i].next)
	{
		if (++n > SCH_SNAP || (objs && p->tok[i].kind != JSON_OBJECT))
			return -1;
		id = tk_id(p, objs ? j_get(p, i, A_ID) : i);
		ok = id != NULL;
		free(id);
		if (!ok)
			return -1;
	}
	return n;
}

/* session_cron_carry: the armed crons and the wake-up as of this turn. A
** malformed or oversized one is skipped whole. */
static void
sch_snap(struct xr_claude *d, const struct json_parser *p, int a)
{
	struct xr_scheds *s = d->sc;
	int tasks = j_get(p, a, A_TASKS), ended = j_get(p, a, A_ENDED),
	    w = j_get(p, a, A_WAKEUP), i, c;
	struct sch_row *r;
	char *v;
	long long t;
	size_t k;

	if (sch_list(p, tasks, 1) < 0 || sch_list(p, ended, 0) < 0 ||
	    (w >= 0 && p->tok[w].kind != JSON_OBJECT))
		return;
	for (i = tasks + 1; tasks >= 0 && i < p->tok[tasks].next;
	     i = p->tok[i].next)
	{
		if (!(r = sch_get(d, tk_id(p, j_get(p, i, A_ID)), SCK_CRON)))
			continue;
		if (r->upd == s->seq || r->status == SCS_ENDED || r->unk)
		{
			/* new, resumed, or known from a fire only */
			if (r->upd == s->seq || r->unk)
				r->recurring = k_bool(p, i, A_RECUR);
			if ((t = sch_time(p, i, A_CREATEDAT)) >= 0)
				r->created = t;
			sch_set(&r->cron, sch_text(p, i, A_CRON));
			if (!r->prompt)
				r->prompt = sch_prompt(p, i, &r->pcut);
			r->status = SCS_PENDING;
			r->unk = 0;
			sch_touch(d, r);
		}
		r->snap = s->seq;
	}
	for (i = ended + 1; ended >= 0 && i < p->tok[ended].next;
	     i = p->tok[i].next)
	{
		char *id = tk_id(p, i);

		if (id && (r = sch_find(s, id)) && r->kind == SCK_CRON &&
		    (r->status == SCS_PENDING || r->status == SCS_ENDED))
		{
			r->status = SCS_DELETED;
			r->next = -1;
			sch_touch(d, r);
		}
		free(id);
	}
	if (w >= 0 && (r = sch_get(d, tk_dup("wakeup", 6), SCK_WAKEUP)))
	{
		if (r->status != SCS_PENDING || r->upd == s->seq)
		{
			r->status = SCS_PENDING;
			sch_touch(d, r);
		}
		if ((t = sch_time(p, w, A_SCHEDF)) >= 0)
			r->next = t;
		v = sch_prompt(p, w, &c);	/* c set first: argument order */
		sch_setp(r, v, c);
		sch_set(&r->reason, sch_text(p, w, A_REASON));
		r->snap = s->seq;
	}
	/* a pending one this snapshot leaves out is gone (all rows here are
	** older than it: the snapshot is a line of its own) */
	for (k = 0; k < s->n; k++)
		if ((r = &s->v[k])->status == SCS_PENDING && !r->durable &&
		    r->kind != SCK_HEART && r->snap != s->seq)
		{
			r->status = SCS_ENDED;
			sch_touch(d, r);
		}
}

/* the first nd (nl bytes) in s[0..n), NULL none (memmem is no POSIX) */
static const char *
sch_mem(const char *s, size_t n, const char *nd, size_t nl)
{
	size_t k;

	for (k = 0; k + nl <= n; k++)
		if (s[k] == nd[0] && !memcmp(s + k, nd, nl))
			return s + k;
	return NULL;
}

/* <tag>…</tag>'s text in s[0..n), trimmed; NULL when absent */
static const char *
sch_tag(const char *s, size_t n, const char *tag, size_t *len)
{
	char o[40], c[40];
	const char *a, *e;
	size_t ol, cl;

	ol = (size_t)snprintf(o, sizeof o, "<%s>", tag);
	cl = (size_t)snprintf(c, sizeof c, "</%s>", tag);
	if (!(a = sch_mem(s, n, o, ol)))
		return NULL;
	a += ol;
	if (!(e = sch_mem(a, n - (size_t)(a - s), c, cl)))
		return NULL;
	*len = (size_t)(e - a);
	return trim(a, len);
}

/* A Codex app automation's fire: a user message whose input_text is a
** <heartbeat> envelope (codex-rs/history/src/heartbeat.rs). */
static void
sch_codex(struct xr_claude *d, const struct json_parser *p)
{
	int pl = k_obj(p, 0, A_PAYLOAD), c, i, cut;
	const char *b, *x;
	char *s, *id, ts[64];
	size_t n, l, k;
	struct sch_row *r;
	long long at;

	if (pl < 0 || !k_streq(p, 0, A_TYPE, "response_item") ||
	    !k_streq(p, pl, A_TYPE, "message") ||
	    !k_streq(p, pl, A_ROLE, "user") ||
	    (c = j_get(p, pl, A_CONTENT)) < 0 || p->tok[c].kind != JSON_ARRAY)
		return;
	for (i = c + 1; i < p->tok[c].next; i = p->tok[i].next)
	{
		if (p->tok[i].kind != JSON_OBJECT ||
		    !k_streq(p, i, A_TYPE, "input_text") ||
		    !(s = k_str(p, i, A_TEXT, &n)))
			continue;
		b = trim(s, &n);
		id = NULL;
		if (n >= 23 && !memcmp(b, "<heartbeat>", 11) &&
		    !memcmp(b + n - 12, "</heartbeat>", 12) &&
		    (x = sch_tag(b, n, "automation_id", &l)) && l &&
		    l <= SCH_ID_MAX)
		{
			for (k = 0; k < l && (isalnum((unsigned char)x[k]) ||
			                      x[k] == '_' || x[k] == '-'); k++)
				;
			id = k == l ? tk_dup(x, l) : NULL;
		}
		if (id && (r = sch_get(d, id, SCK_HEART)))
		{
			at = -1;
			if ((x = sch_tag(b, n, "current_time_iso", &l)) &&
			    l < sizeof ts)
			{
				memcpy(ts, x, l);
				ts[l] = '\0';
				at = iso_time(ts);
			}
			r->status = SCS_FIRED;
			r->fires++;
			r->last = at >= 0 ? at : d->at;
			if (r->fires == 1)
				r->created = r->last;
			if ((x = sch_tag(b, n, "instructions", &l)) && l)
			{
				l = sch_cut(x, l, &cut);
				sch_setp(r, tk_dup(x, l), cut);
			}
			sch_touch(d, r);
		}
		free(s);
	}
}

/* A main-thread line, after its decode (xr_claude_line). */
static void
sch_line(struct xr_claude *d, const struct json_parser *p)
{
	struct xr_scheds *s = d->sc;
	char *t, *name;
	int m, c, i, in, a;

	s->seq++;
	s->codex = d->codex;
	if (d->codex)
	{
		sch_codex(d, p);
		return;
	}
	if (!(t = k_str(p, 0, A_TYPE, NULL)))
		return;
	if (!strcmp(t, "system"))
	{
		if (k_streq(p, 0, A_SUB, "scheduled_task_fire"))
			sch_fire(d, p);
	}
	else if (!strcmp(t, "attachment"))
	{
		if ((a = k_obj(p, 0, A_ATTACH)) >= 0 &&
		    k_streq(p, a, A_TYPE, "session_cron_carry"))
			sch_snap(d, p, a);
	}
	else if ((!strcmp(t, "user") && s->nopen) || !strcmp(t, "assistant"))
	{
		c = (m = k_obj(p, 0, A_MESSAGE)) >= 0 ? j_get(p, m, A_CONTENT) : -1;
		for (i = c + 1; c >= 0 && p->tok[c].kind == JSON_ARRAY &&
		     i < p->tok[c].next; i = p->tok[i].next)
		{
			if (p->tok[i].kind != JSON_OBJECT)
				continue;
			if (t[0] == 'u' && k_streq(p, i, A_TYPE, "tool_result"))
				sch_result(d, p, i);
			else if (t[0] == 'a' && k_streq(p, i, A_TYPE, "tool_use") &&
			         (in = k_obj(p, i, A_INPUT)) >= 0 &&
			         (name = k_str(p, i, A_NAME, NULL)))
			{
				sch_call(d, p, i, in, name);
				free(name);
			}
		}
	}
	free(t);
}

/* ---- #850: the schedules-only decode's prefilter and its saved state ---- */

/* Past a step in an open turn (xr_claude_line's gate) a line changes the
** rows or the open chapter only when it is one sch_line reads (a Cron* or
** ScheduleWakeup call, a scheduled_task_fire, a session_cron_carry, the
** result of an open call) or a main-thread prompt (main_block opens a
** chapter on B_PROMPT only): a user entry's string content or text part, a
** queued_command, a compact_boundary, a compact summary or a peer's
** message; #859: a sidechain's line (side_block registers its thread, which
** a later line of it reads as known). Each needle is letters, digits and
** '_', so in the raw line it is itself or behind a \u00XX escape of one of
** those (\u003X-\u007X); an open call's id may hold a '-' (\u002d). */
static const char *const sch_pf_us[] = {	/* the needles with a '_' */
	"scheduled_task_fire", "session_cron_carry", "queued_command",
	"compact_boundary", 0
};

/* past the JSON string opening at s[i]; 0 malformed */
static size_t
pf_str(const char *s, size_t i, size_t n)
{
	const char *q;
	size_t k;

	for (i++; i < n && (q = memchr(s + i, '"', n - i)); i = k + 1)
	{
		size_t b = 0;

		for (k = (size_t)(q - s); s[k - 1 - b] == '\\'; b++)
			;
		if (!(b & 1))
			return k + 1;
	}
	return 0;
}

static size_t
pf_ws(const char *s, size_t i, size_t n)
{
	while (i < n && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' ||
	                 s[i] == '\n'))
		i++;
	return i;
}

/* past the value at s[i]; 0 malformed */
static size_t
pf_val(const char *s, size_t i, size_t n)
{
	size_t depth = 0;

	if (i >= n)
		return 0;
	if (s[i] == '"')
		return pf_str(s, i, n);
	if (s[i] != '{' && s[i] != '[')
	{
		while (i < n && s[i] != ',' && s[i] != '}' && s[i] != ']' &&
		       s[i] != ' ' && s[i] != '\t' && s[i] != '\r' && s[i] != '\n')
			i++;
		return i;
	}
	while (i < n)
	{
		if (s[i] == '"')
		{
			if (!(i = pf_str(s, i, n)))
				return 0;
			continue;
		}
		if (s[i] == '{' || s[i] == '[')
			depth++;
		else if ((s[i] == '}' || s[i] == ']') && !--depth)
			return i + 1;
		i++;
	}
	return 0;
}

/* the object's next member from *i (past its '{' or a member): 1, its raw
** key [*k, *k + *kl) and value from *v; 0 its end; -1 malformed */
static int
pf_next(const char *s, size_t *i, size_t n, size_t *k, size_t *kl, size_t *v)
{
	size_t j = pf_ws(s, *i, n), e;

	if (j < n && s[j] == ',')
		j = pf_ws(s, j + 1, n);
	if (j < n && s[j] == '}')
	{
		*i = j + 1;
		return 0;
	}
	if (j >= n || s[j] != '"' || !(e = pf_str(s, j, n)))
		return -1;
	*k = j + 1;
	*kl = e - j - 2;
	j = pf_ws(s, e, n);
	if (j >= n || s[j] != ':')
		return -1;
	*v = j = pf_ws(s, j + 1, n);
	if (!(e = pf_val(s, j, n)))
		return -1;
	*i = e;
	return 1;
}

static int
pf_key(const char *s, size_t k, size_t kl, const char *key)
{
	return kl == strlen(key) && !memcmp(s + k, key, kl);
}

/* 1: [v, e) is the JSON null */
static int
pf_null(const char *s, size_t v, size_t e)
{
	return e - v == 4 && !memcmp(s + v, "null", 4);
}

/* 1: [v, e) is the JSON string "<w>" */
static int
pf_streq(const char *s, size_t v, size_t e, const char *w)
{
	return e - v == strlen(w) + 2 && s[v] == '"' &&
	       !memcmp(s + v + 1, w, e - v - 2);
}

/* 1: content's value at s[v] may make a prompt (a string, an array with a
** part any type alias of which is "text"), or is malformed; #872: else
** its parts' calls and results go to ids (1 when they do not fit or a part
** reads other than k_str would) */
static int
pf_prompty(const char *s, size_t v, size_t n, struct pf_ids *ids)
{
	size_t i, k, kl, w, t = 0, id = 0, tu = 0;
	int r, nt, ni, nu;

	if (s[v] == '"')
		return 1;
	if (s[v] != '[')
		return 0;
	for (i = pf_ws(s, v + 1, n); i < n && s[i] != ']'; i = pf_ws(s, i, n))
	{
		if (s[i] == ',')
			i++;
		else if (s[i] != '{')
		{
			if (!(i = pf_val(s, i, n)))
				return 1;
		}
		else
		{
			/* the part's type, id and tool_use_id (non-null; each
			** alias group at most once) */
			for (i++, nt = ni = nu = 0;
			     (r = pf_next(s, &i, n, &k, &kl, &w)) > 0;)
			{
				if (pf_null(s, w, i))
					continue;
				if (pf_key(s, k, kl, "type") ||
				    pf_key(s, k, kl, "entryType") ||
				    pf_key(s, k, kl, "entry_type"))
				{
					if (pf_streq(s, w, i, "text"))
						return 1;
					nt++, t = w;
				}
				else if (pf_key(s, k, kl, "id"))
					ni++, id = w;
				else if (pf_key(s, k, kl, "tool_use_id") ||
				         pf_key(s, k, kl, "toolUseId") ||
				         pf_key(s, k, kl, "tool_use_ID"))
					nu++, tu = w;
			}
			if (r < 0 || nt > 1 || ni > 1 || nu > 1)
				return 1;
			if (!nt)
				continue;
			w = pf_val(s, t, n);
			if (pf_streq(s, t, w, "tool_use") ||
			    pf_streq(s, t, w, "server_tool_use"))
				r = 1, k = id, kl = ni;
			else if (pf_streq(s, t, w, "tool_result"))
				r = 0, k = tu, kl = nu;
			else
				continue;
			if (!kl)	/* no id: no pairing */
				continue;
			w = pf_val(s, k, n);
			if (s[k] != '"' || w < k + 2 || memchr(s + k, '\\', w - k) ||
			    ids->n == PF_IDS)
				return 1;
			ids->v[ids->n].at = k + 1;
			ids->v[ids->n].len = w - k - 2;
			ids->v[ids->n++].call = r;
		}
	}
	return i >= n;
}

/* 1: the line cannot change s's rows or the open chapter (see above);
** #872: ids then holds its main-thread calls and results, for the caller
** to pair as the full decode does */
static int
sch_pf_skip(const struct xr_scheds *s, const char *l, size_t n,
            struct pf_ids *ids)
{
	const char *q, *e = l + n;
	size_t i, k, kl, v, m, mk, mkl, mv, tv = 0;
	int r, j, u, nty = 0, meta = 0, walks = 0, calls;

	ids->n = 0;

	for (q = l; (q = memchr(q, 'C', (size_t)(e - q))); q++)
		if (e - q >= 4 && !memcmp(q, "Cron", 4))
			return 0;
	for (q = l; (q = memchr(q, 'W', (size_t)(e - q))); q++)
		if (q - l >= 8 && e - q >= 6 && !memcmp(q - 8, "ScheduleWakeup", 14))
			return 0;
	for (q = l; (q = memchr(q, '_', (size_t)(e - q))); q++)
		for (j = 0; sch_pf_us[j]; j++)
		{
			const char *nd = sch_pf_us[j], *us = strchr(nd, '_');
			size_t a = (size_t)(us - nd), nl = strlen(nd);

			/* each needle's first '_' */
			if ((size_t)(q - l) >= a && (size_t)(e - q) >= nl - a &&
			    !memcmp(q - a, nd, nl))
				return 0;
		}
	for (q = l; (q = memchr(q, '\\', (size_t)(e - q))); q++)
		if (e - q >= 5 && !memcmp(q + 1, "u00", 3) &&
		    ((q[4] >= '3' && q[4] <= '7') ||
		     (q[4] == '2' && e - q >= 6 && (q[5] == 'd' || q[5] == 'D'))))
			return 0;
	/* an open call's result: its id, raw when plain, else every line */
	for (j = 0; j < s->nopen; j++)
	{
		const char *t = s->open[j].tuid;

		for (u = 0; t[u]; u++)
			if (!A_UP((unsigned char)t[u]) && !A_LO((unsigned char)t[u]) &&
			    !A_DIG((unsigned char)t[u]) && t[u] != '_' && t[u] != '-')
				return 0;
		if (!u || memmem(l, n, t, (size_t)u))
			return 0;
	}
	i = pf_ws(l, 0, n);
	if (i >= n || l[i] != '{')
		return 0;
	for (i++; (r = pf_next(l, &i, n, &k, &kl, &v)) > 0;)
	{
		if (pf_key(l, k, kl, "origin") || pf_key(l, k, kl, "isCompactSummary") ||
		    pf_key(l, k, kl, "is_compact_summary"))
			return 0;	/* a peer's message, a summary */
		/* a sidechain's (k_bool: anything but false or null may be) */
		if ((pf_key(l, k, kl, "isSidechain") ||
		     pf_key(l, k, kl, "is_sidechain")) &&
		    !(i - v == 5 && !memcmp(l + v, "false", 5)) &&
		    !(i - v == 4 && !memcmp(l + v, "null", 4)))
			return 0;
		if ((pf_key(l, k, kl, "type") || pf_key(l, k, kl, "entryType") ||
		     pf_key(l, k, kl, "entry_type")) && !pf_null(l, v, i))
			nty++, tv = v;
		if ((pf_key(l, k, kl, "isMeta") || pf_key(l, k, kl, "is_meta")) &&
		    !pf_null(l, v, i) && !(i - v == 5 && !memcmp(l + v, "false", 5)))
			meta = 1;
		if (!pf_key(l, k, kl, "message") || (walks++, l[v] != '{'))
			continue;
		for (m = v + 1; (r = pf_next(l, &m, n, &mk, &mkl, &mv)) > 0;)
			if (pf_key(l, mk, mkl, "content") && (walks++,
			    pf_prompty(l, mv, n, ids)))
				return 0;
		if (r < 0)
			return 0;
	}
	if (r || !ids->n)
		return r == 0;
	/* #872: entry_assistant pairs only calls, entry_user (not meta) only
	** results; a key the decode may read otherwise: decode the line */
	if (walks > 2 || nty > 1 || meta)	/* one message, one content */
		return 0;
	calls = nty && pf_streq(l, tv, pf_val(l, tv, n), "assistant") ? 1
	        : nty && pf_streq(l, tv, pf_val(l, tv, n), "user") ? 0 : -1;
	for (j = u = 0; j < ids->n; j++)
		if (ids->v[j].call == calls)
			ids->v[u++] = ids->v[j];
	ids->n = u;
	return 1;
}

void
xr_claude_sched_pf(struct xr_claude *d)
{
	d->schpf = 1;
}

void
xr_claude_mark(struct xr_claude *d, struct xr_sch_state *st)
{
	st->scanned_to = d->next;
	st->turn = d->turn;
	st->lead = d->lead;
	st->choff = d->turn ? tk_ch(d) : TK_NOCH;
	st->threads = d->threads;
	st->nthreads = d->nthreads;
	st->threads_full = d->threads_full;
	st->calls = d;
}

void
xr_claude_resume(struct xr_claude *d, const struct xr_sch_state *st)
{
	struct xr_chapter *x;

	if (st->turn && (x = ch_push(&d->ch)))
	{
		x->offset = st->choff;
		d->turn = 1;
		d->lead = !!st->lead;
	}
	/* #859: a known thread's line reads as known, as in the full decode */
	if (d->sc && !d->threads)
	{
		d->threads = d->sc->thr;
		d->nthreads = d->sc->nthr;
		d->sc->thr = NULL;
		d->sc->nthr = 0;
	}
	/* #866: a result of a call before the saved offset pairs, as in the
	** full decode (not a step of its own) */
	if (d->sc && !d->npend && !d->norder)
	{
		if (d->sc->npend)
			memcpy(d->pend, d->sc->pend,
			       (size_t)d->sc->npend * sizeof *d->pend);
		if (d->sc->nord)
			memcpy(d->order, d->sc->ord,
			       (size_t)d->sc->nord * sizeof *d->order);
		d->npend = d->sc->npend;
		d->norder = d->sc->nord;
		free(d->sc->pend);
		free(d->sc->ord);
		d->sc->pend = NULL;
		d->sc->ord = NULL;
		d->sc->npend = d->sc->nord = 0;
	}
	d->threads_full = !!st->threads_full;
	d->next = st->scanned_to;
}

/* The state: "dch-schs", the version, then every field as a 64-bit little-
** or native-endian word (the file never leaves this host), a string as its
** length (XR_SST_NULL: none) and its bytes; "end." last. */
#define XR_SST_VER      4	/* 2: the threads (#859); 3: the open calls
				** (#866); 4: hhash covers the 4 KiB before
				** scanned_to too (#877) */
#define XR_SST_NULL     UINT64_MAX
#define XR_SST_STR      (1u << 20)	/* a string's bytes, at most */

struct sst
{
	char *b;
	size_t n, cap;
	int err;
	FILE *f;	/* #891: written here, not into b */
};

static void
sst_put(struct sst *k, const void *v, size_t n)
{
	if (k->err)
		return;
	if (k->f)
	{
		if (fwrite(v, 1, n, k->f) != n)
			k->err = 1;
		k->n += n;
		return;
	}
	if (k->n + n > k->cap)
	{
		size_t nc = k->cap ? k->cap : 4096;
		char *nb;

		while (nc < k->n + n)
			nc *= 2;
		if (!(nb = realloc(k->b, nc)))
		{
			k->err = 1;
			return;
		}
		k->b = nb;
		k->cap = nc;
	}
	memcpy(k->b + k->n, v, n);
	k->n += n;
}

static void
sst_u(struct sst *k, uint64_t v)
{
	sst_put(k, &v, sizeof v);
}

static void
sst_s(struct sst *k, const char *s)
{
	size_t n = s ? strlen(s) : 0;

	sst_u(k, s ? (uint64_t)n : XR_SST_NULL);
	if (s)
		sst_put(k, s, n);
}

char *
xr_scheds_pack(const struct xr_scheds *s, const struct xr_sch_state *st,
               size_t *len)
{
	struct sst k = { NULL, 0, 0, 0, NULL };
	const struct xr_claude *d;
	size_t r;
	int i;

	sst_put(&k, "dch-schs", 8);
	sst_u(&k, XR_SST_VER);
	sst_u(&k, st->ino);
	sst_u(&k, st->scanned_to);
	sst_u(&k, st->hlen);
	sst_u(&k, st->hhash);
	sst_u(&k, (uint64_t)st->turn);
	sst_u(&k, (uint64_t)st->lead);
	sst_u(&k, st->choff);
	sst_u(&k, s->n);
	sst_u(&k, s->dropped);
	sst_u(&k, (uint64_t)s->nopen);
	sst_u(&k, s->seq);
	sst_u(&k, (uint64_t)st->nthreads);
	sst_u(&k, (uint64_t)st->threads_full);
	for (i = 0; i < st->nthreads; i++)
		sst_s(&k, st->threads[i]);
	/* #866: each open call: its id, 0 a thread's, 1 the open chapter's,
	** 2 an older one's; quiet; then pendingOrder */
	d = st->calls;
	sst_u(&k, d ? (uint64_t)d->npend : 0);
	for (i = 0; d && i < d->npend; i++)
	{
		sst_s(&k, d->pend[i].id);
		sst_u(&k, d->pend[i].ord < 0 ? 0 : d->turn &&
		      d->pend[i].ord == (long long)d->ch.total - 1 ? 1 : 2);
		sst_u(&k, (uint64_t)d->pend[i].quiet);
	}
	sst_u(&k, d ? (uint64_t)d->norder : 0);
	for (i = 0; d && i < d->norder; i++)
		sst_s(&k, d->order[i]);
	for (r = 0; r < s->n; r++)
	{
		const struct sch_row *w = &s->v[r];

		sst_s(&k, w->id);
		sst_s(&k, w->cron);
		sst_s(&k, w->human);
		sst_s(&k, w->prompt);
		sst_s(&k, w->reason);
		sst_u(&k, (uint64_t)w->kind);
		sst_u(&k, (uint64_t)w->status);
		sst_u(&k, (uint64_t)w->recurring);
		sst_u(&k, (uint64_t)w->durable);
		sst_u(&k, (uint64_t)w->unk);
		sst_u(&k, (uint64_t)w->perm);
		sst_u(&k, (uint64_t)w->pcut);
		sst_u(&k, (uint64_t)w->fires);
		sst_u(&k, (uint64_t)w->noop);
		sst_u(&k, (uint64_t)w->created);
		sst_u(&k, (uint64_t)w->next);
		sst_u(&k, (uint64_t)w->last);
		sst_u(&k, w->ch);
		sst_u(&k, w->cch);
		sst_u(&k, w->upd);
		sst_u(&k, w->snap);
	}
	for (i = 0; i < s->nopen; i++)
	{
		const struct sch_open *o = &s->open[i];

		sst_s(&k, o->tuid);
		sst_s(&k, o->a);
		sst_s(&k, o->b);
		sst_s(&k, o->c);
		sst_u(&k, (uint64_t)o->kind);
		sst_u(&k, (uint64_t)o->flag);
		sst_u(&k, (uint64_t)o->cut);
	}
	sst_put(&k, "end.", 4);
	if (k.err)
	{
		free(k.b);
		return NULL;
	}
	*len = k.n;
	return k.b;
}

struct sld
{
	const char *b;
	size_t n, at;
	int err;
};

static uint64_t
sld_u(struct sld *u)
{
	uint64_t v = 0;

	if (u->err || u->n - u->at < sizeof v)
		u->err = 1;
	else
	{
		memcpy(&v, u->b + u->at, sizeof v);
		u->at += sizeof v;
	}
	return v;
}

/* a string, NULL for none (or an error: u->err) */
static char *
sld_s(struct sld *u)
{
	uint64_t n = sld_u(u);
	char *s;

	if (u->err || n == XR_SST_NULL)
		return NULL;
	if (n > XR_SST_STR || n > u->n - u->at ||
	    memchr(u->b + u->at, '\0', (size_t)n) || !(s = malloc(n + 1)))
	{
		u->err = 1;
		return NULL;
	}
	memcpy(s, u->b + u->at, (size_t)n);
	s[n] = '\0';
	u->at += (size_t)n;
	return s;
}

/* a small int field: [lo, hi] */
static int
sld_i(struct sld *u, int64_t lo, int64_t hi)
{
	int64_t v = (int64_t)sld_u(u);

	if (v < lo || v > hi)
		u->err = 1;
	return u->err ? 0 : (int)v;
}

struct xr_scheds *
xr_scheds_unpack(const char *b, size_t len, struct xr_sch_state *st)
{
	struct sld u = { b, len, 8, 0 };
	struct xr_scheds *s;
	uint64_t n, no, nt;
	size_t r, h;
	int i;

	if (len < 8 || memcmp(b, "dch-schs", 8) || sld_u(&u) != XR_SST_VER ||
	    !(s = xr_scheds_new()))
		return NULL;
	st->ino = sld_u(&u);
	st->scanned_to = sld_u(&u);
	st->hlen = sld_u(&u);
	st->hhash = sld_u(&u);
	st->turn = sld_i(&u, 0, 1);
	st->lead = sld_i(&u, 0, 1);
	st->choff = sld_u(&u);
	n = sld_u(&u);
	s->dropped = (size_t)sld_u(&u);
	no = sld_u(&u);
	s->seq = sld_u(&u);
	nt = sld_u(&u);
	st->threads = NULL;
	st->nthreads = 0;
	st->threads_full = sld_i(&u, 0, 1);
	if (u.err || nt > XR_THREADS ||
	    (nt && !(s->thr = calloc((size_t)nt, sizeof *s->thr))))
		goto bad;
	for (r = 0; r < nt && !u.err; r++)
		if ((s->thr[s->nthr] = sld_s(&u)))
			s->nthr++;
		else
			u.err = 1;
	/* #866: the open calls (ords: a thread's -1, the resumed open
	** chapter's 0, an older one's -3, none here) */
	nt = sld_u(&u);
	if (u.err || nt > XR_PENDING ||
	    (nt && !(s->pend = calloc((size_t)nt, sizeof *s->pend))))
		goto bad;
	for (r = 0; r < nt && !u.err; r++)
	{
		struct pend *c = &s->pend[s->npend];
		int cl;

		if (!(c->id = sld_s(&u)))
		{
			u.err = 1;
			break;
		}
		s->npend++;
		cl = sld_i(&u, 0, 2);
		c->ord = cl == 0 ? -1 : cl == 1 ? 0 : -3;
		c->quiet = sld_i(&u, 0, 1);
		c->tn = -1;
	}
	nt = sld_u(&u);
	if (u.err || nt > XR_PENDING ||
	    (nt && !(s->ord = calloc((size_t)nt, sizeof *s->ord))))
		goto bad;
	for (r = 0; r < nt && !u.err; r++)
		if ((s->ord[s->nord] = sld_s(&u)))
			s->nord++;
		else
			u.err = 1;
	/* #873: every open call is in the order (tool_use trims by it) */
	for (i = 0; i < s->npend && !u.err; i++)
	{
		int j;

		for (j = 0; j < s->nord && strcmp(s->ord[j], s->pend[i].id); j++)
			;
		u.err = j == s->nord;
	}
	if (u.err || n > XR_SCHEDS || no > XR_PENDING || st->hlen > 4096 ||
	    st->hlen > st->scanned_to ||
	    (n && !(s->v = calloc((size_t)n, sizeof *s->v))))
		goto bad;
	s->cap = (size_t)n;
	for (r = 0; r < n && !u.err; r++)
	{
		struct sch_row *w = &s->v[s->n];

		w->id = sld_s(&u);
		w->cron = sld_s(&u);
		w->human = sld_s(&u);
		w->prompt = sld_s(&u);
		w->reason = sld_s(&u);
		s->n++;		/* its strings are freed with s */
		w->kind = sld_i(&u, SCK_CRON, SCK_HEART);
		w->status = sld_i(&u, SCS_PENDING, SCS_ENDED);
		w->recurring = sld_i(&u, 0, 1);
		w->durable = sld_i(&u, 0, 1);
		w->unk = sld_i(&u, 0, 1);
		w->perm = sld_i(&u, 0, 1);
		w->pcut = sld_i(&u, 0, 1);
		w->fires = (long)sld_u(&u);
		w->noop = (long)sld_u(&u);
		w->created = (long long)sld_u(&u);
		w->next = (long long)sld_u(&u);
		w->last = (long long)sld_u(&u);
		w->ch = sld_u(&u);
		w->cch = sld_u(&u);
		w->upd = sld_u(&u);
		w->snap = sld_u(&u);
		if (!w->id)
			u.err = 1;
	}
	for (r = 0; r < no && !u.err; r++)
	{
		struct sch_open *o = &s->open[s->nopen++];

		o->tuid = sld_s(&u);
		o->a = sld_s(&u);
		o->b = sld_s(&u);
		o->c = sld_s(&u);
		o->kind = sld_i(&u, SCO_CREATE, SCO_WAKE);
		o->flag = sld_i(&u, 0, 1);
		o->cut = sld_i(&u, 0, 1);
		if (!o->tuid)
			u.err = 1;
	}
	if (u.err || u.n - u.at != 4 || memcmp(u.b + u.at, "end.", 4))
		goto bad;
	for (r = 0; r < s->n; r++)
	{
		h = sch_hash(s->v[r].id);
		s->v[r].hnext = s->bucket[h];
		s->bucket[h] = (int)r;
	}
	return s;
bad:
	xr_scheds_free(s);
	return NULL;
}

/* ---- #891: a Claude read's result, saved -------------------------------- */

/* "dch-xres", the version, the key, then the read: capped, the label, the
** chapters (each its struct as this build lays it out, then its strings),
** the index (its struct, its entries, their strings, the drop set and the
** low words). Raw structs: the file never leaves this host, and the key
** holds the build's version and the structs' sizes. */
#define XR_XRES_VER     3	/* #994: a chapter's reply_summary */
static const char *const xres_kind[] = { "prompt", "command", "compact" };

/* the chapters ch, then the index ix (#896: shared with the decode) */
static void
xres_put(struct sst *k, const struct xr_chapters *ch, const struct xr_index *ix)
{
	size_t i;
	int j;

	sst_u(k, ch->n);
	sst_u(k, ch->total);
	sst_u(k, ch->sumheld);
	sst_u(k, ch->sumord);
	sst_u(k, ch->resheld);
	sst_u(k, ch->resord);
	for (i = 0; i < ch->n; i++)
	{
		const struct xr_chapter *x = xr_chapter_at(ch, i);

		for (j = 0; j < 3 && strcmp(x->kind, xres_kind[j]); j++)
			;
		if (j == 3)	/* a kind this cannot name: not saved */
			k->err = 1;
		sst_put(k, x, sizeof *x);
		sst_u(k, (uint64_t)j);
		sst_u(k, x->summary == nosum ? 1 : 0);
		sst_s(k, x->summary == nosum ? NULL : x->summary);
		sst_s(k, x->response);
		sst_s(k, x->tools);
		sst_s(k, x->peer);
		sst_s(k, x->tell);
		sst_s(k, x->reply);
		sst_s(k, x->reply_summary);
	}
	sst_put(k, ix, sizeof *ix);
	for (i = 0; i < ix->n; i++)
	{
		sst_put(k, &ix->v[i], sizeof ix->v[i]);
		sst_s(k, ix->v[i].key);
		sst_s(k, ix->v[i].title);
	}
	sst_u(k, ix->drop ? 1 : 0);
	if (ix->drop)
		sst_put(k, ix->drop, XR_DROPSET * sizeof *ix->drop);
	if (ix->low)
		sst_put(k, ix->low, ix->lowcap * sizeof *ix->low);
}

int
xr_result_write(FILE *f, const char *key, int capped, const char *label,
                const struct xr_chapters *ch, const struct xr_index *ix)
{
	struct sst k = { NULL, 0, 0, 0, NULL };

	k.f = f;
	sst_put(&k, "dch-xres", 8);
	sst_u(&k, XR_XRES_VER);
	sst_u(&k, sizeof(struct xr_chapter));
	sst_u(&k, sizeof(struct xr_ent));
	sst_u(&k, sizeof(struct xr_index));
	sst_s(&k, key);
	sst_u(&k, (uint64_t)!!capped);
	sst_s(&k, label);
	xres_put(&k, ch, ix);
	sst_put(&k, "end.", 4);
	return k.err ? -1 : 0;
}

/* raw bytes n into v */
static void
sld_raw(struct sld *u, void *v, size_t n)
{
	if (u->err || u->n - u->at < n)
		u->err = 1;
	else
	{
		memcpy(v, u->b + u->at, n);
		u->at += n;
	}
}

/* xres_put's chapters into ch (zeroed first), its index into ix: 0, -1
** (ch freed, ix to be freed) */
static int
xres_get(struct sld *u, struct xr_chapters *ch, struct xr_index *ix)
{
	struct xr_index h;
	uint64_t n, i;

	memset(ch, 0, sizeof *ch);
	n = sld_u(u);
	if (u->err || n > XR_CHAPTERS ||
	    (n && !(ch->v = calloc(XR_CHAPTERS, sizeof *ch->v))))
		return -1;
	ch->total = sld_u(u);
	ch->sumheld = (size_t)sld_u(u);
	ch->sumord = sld_u(u);
	ch->resheld = (size_t)sld_u(u);
	ch->resord = sld_u(u);
	for (i = 0; i < n && !u->err; i++)
	{
		struct xr_chapter *x = &ch->v[i];
		int kd, ns;

		sld_raw(u, x, sizeof *x);
		x->summary = x->response = x->tools = x->peer = NULL;
		x->tell = x->reply = x->reply_summary = NULL;
		x->kind = "prompt";
		ch->n++;	/* its strings are freed with ch */
		kd = sld_i(u, 0, 2);
		ns = sld_i(u, 0, 1);
		x->kind = xres_kind[kd];
		x->summary = sld_s(u);
		if (ns && !u->err)
			x->summary = nosum;
		x->response = sld_s(u);
		x->tools = sld_s(u);
		x->peer = sld_s(u);
		x->tell = sld_s(u);
		x->reply = sld_s(u);
		x->reply_summary = sld_s(u);
	}
	sld_raw(u, &h, sizeof h);
	if (u->err || h.n > XR_KEYS)
		goto bad;
	{
		struct xr_ent *v = ix->v;
		uint64_t *drop = ix->drop;
		struct low *low = ix->low;

		*ix = h;
		ix->v = v;
		ix->drop = drop;
		ix->low = low;
		ix->n = 0;
	}
	for (i = 0; i < h.n && !u->err; i++)
	{
		struct xr_ent *e = &ix->v[i];

		sld_raw(u, e, sizeof *e);
		e->key = e->title = NULL;
		ix->n++;	/* freed with ix */
		e->key = sld_s(u);
		e->title = sld_s(u);
		if (!e->key)
			u->err = 1;
	}
	if (sld_u(u))
	{
		if (!ix->drop && !(ix->drop = calloc(XR_DROPSET, sizeof *ix->drop)))
			goto bad;
		sld_raw(u, ix->drop, XR_DROPSET * sizeof *ix->drop);
	}
	if (h.low)
	{
		if (h.lowcap > XR_DROPSET * 2 || !h.lowcap ||
		    !(ix->low = calloc(h.lowcap, sizeof *ix->low)))
			goto bad;
		sld_raw(u, ix->low, h.lowcap * sizeof *ix->low);
	}
	else
		ix->lowcap = ix->nlow = 0;
	if (!u->err)
		return 0;
bad:
	xr_chapters_free(ch);
	return -1;
}

int
xr_result_unpack(const char *b, size_t len, const char *key, int *capped,
                 char *label, size_t labelsz, struct xr_chapters *ch,
                 struct xr_index *ix)
{
	struct sld u = { b, len, 8, 0 };
	char *s;
	int ok;

	memset(ch, 0, sizeof *ch);
	if (len < 8 || memcmp(b, "dch-xres", 8) || sld_u(&u) != XR_XRES_VER ||
	    sld_u(&u) != sizeof(struct xr_chapter) ||
	    sld_u(&u) != sizeof(struct xr_ent) ||
	    sld_u(&u) != sizeof(struct xr_index))
		return -1;
	s = sld_s(&u);
	ok = s && !strcmp(s, key);
	free(s);
	if (!ok)
		return -1;
	*capped = (int)sld_u(&u);
	if (!(s = sld_s(&u)))
		return -1;
	snprintf(label, labelsz, "%s", s);
	free(s);
	if (xres_get(&u, ch, ix) < 0)
		return -1;
	if (u.err || u.n - u.at != 4 || memcmp(u.b + u.at, "end.", 4))
	{
		xr_chapters_free(ch);
		return -1;
	}
	return 0;
}

/* #897: the key a xr_result_write's b was written under (its head is
** enough) into k: 0, else -1 (not one of this format, cut, too long) */
int
xr_result_key(const char *b, size_t len, char *k, size_t cap)
{
	struct sld u = { b, len, 8, 0 };
	char *s;
	int rc = -1;

	if (len < 8 || memcmp(b, "dch-xres", 8) || sld_u(&u) != XR_XRES_VER ||
	    sld_u(&u) != sizeof(struct xr_chapter) ||
	    sld_u(&u) != sizeof(struct xr_ent) ||
	    sld_u(&u) != sizeof(struct xr_index))
		return -1;
	if ((s = sld_s(&u)))
	{
		rc = snprintf(k, cap, "%s", s) >= (int)cap ? -1 : 0;
		free(s);
	}
	return rc;
}

/* ---- #896: a follow's whole decode, saved ------------------------------- */

/* "dch-xdec", the version, the struct sizes, the key, pre (the caller's
** offset and its file's hashes), then the decoder as raw structs: d (its
** pointers rebuilt on the way back), its chapters and index (xres_put),
** its open calls, order, threads, calls ring and tally; the tasks sink
** (its rows by ord, the list, the open creates, the id hash); the
** schedules sink (xr_scheds_pack). No end mark: the caller's part follows
** (the memory sink's), then its own. */
#define XR_XDEC_VER     4	/* #994: reply_summary and its candidate */

/* #899: pre of a xr_dec_write's b under key, from its head alone (the
** caller reads the rest only when pre still holds): 0, else -1 */
int
xr_dec_pre(const char *b, size_t len, const char *key, uint64_t pre[XR_DEC_PRE])
{
	struct sld u = { b, len, 8, 0 };
	char *s;
	int i, ok;

	if (len < 8 || memcmp(b, "dch-xdec", 8) || sld_u(&u) != XR_XDEC_VER ||
	    sld_u(&u) != sizeof(struct xr_claude) ||
	    sld_u(&u) != sizeof(struct xr_tasks) ||
	    sld_u(&u) != sizeof(struct tk_row) ||
	    sld_u(&u) != sizeof(struct rcall) ||
	    sld_u(&u) != sizeof(struct tally))
		return -1;
	s = sld_s(&u);
	ok = s && !strcmp(s, key);
	free(s);
	for (i = 0; i < XR_DEC_PRE; i++)
		pre[i] = sld_u(&u);
	return ok && !u.err ? 0 : -1;
}

static void
xdec_row(struct sst *k, const struct tk_row *r)
{
	int i;

	sst_put(k, r, sizeof *r);
	sst_s(k, r->id);
	sst_s(k, r->title);
	sst_s(k, r->label);
	sst_s(k, r->active);
	sst_s(k, r->note);
	sst_s(k, r->desc);
	for (i = 0; i < r->ndep; i++)
		sst_s(k, r->dep[i]);
}

int
xr_dec_write(FILE *f, const char *key, const uint64_t pre[XR_DEC_PRE],
             const struct xr_claude *d, const struct xr_index *ix,
             const struct xr_tasks *tk, const struct xr_scheds *sc)
{
	struct sst k = { NULL, 0, 0, 0, NULL };
	struct xr_sch_state st;
	size_t i, n;
	char *b;

	k.f = f;
	sst_put(&k, "dch-xdec", 8);
	sst_u(&k, XR_XDEC_VER);
	sst_u(&k, sizeof(struct xr_claude));
	sst_u(&k, sizeof(struct xr_tasks));
	sst_u(&k, sizeof(struct tk_row));
	sst_u(&k, sizeof(struct rcall));
	sst_u(&k, sizeof(struct tally));
	sst_s(&k, key);
	for (i = 0; i < XR_DEC_PRE; i++)
		sst_u(&k, pre[i]);
	sst_put(&k, d, sizeof *d);
	xres_put(&k, &d->ch, ix);
	sst_s(&k, d->think);
	for (i = 0; i < (size_t)d->npend; i++)
		sst_s(&k, d->pend[i].id);
	for (i = 0; i < (size_t)d->norder; i++)
		sst_s(&k, d->order[i]);
	for (i = 0; i < (size_t)d->nthreads; i++)
		sst_s(&k, d->threads[i]);
	for (i = 0; i < (size_t)d->ncalls; i++)
	{
		sst_put(&k, &d->calls[i], sizeof *d->calls);
		sst_s(&k, d->calls[i].cmd);
	}
	if (d->tl)
		sst_put(&k, d->tl, sizeof *d->tl);
	sst_u(&k, tk ? 1 : 0);
	if (tk)
	{
		sst_put(&k, tk, sizeof *tk);
		for (i = 0; i < tk->n; i++)
			xdec_row(&k, &tk->v[(tk->total - tk->n + i) % tk->cap]);
		for (i = 0; i < tk->wn; i++)
			xdec_row(&k, &tk->w[i]);
		for (i = 0; i < (size_t)tk->nopen; i++)
			sst_s(&k, tk->open[i].tuid);
		if (tk->bucket)
			sst_put(&k, tk->bucket, TK_BUCKETS * sizeof *tk->bucket);
	}
	sst_u(&k, sc ? 1 : 0);
	if (sc)
	{
		memset(&st, 0, sizeof st);
		if (!(b = xr_scheds_pack(sc, &st, &n)))
			return -1;
		sst_u(&k, n);
		sst_put(&k, b, n);
		free(b);
	}
	return k.err ? -1 : 0;
}

/* a row xdec_row wrote, into r: 0, -1 (r's strings to be freed) */
static int
xdec_get_row(struct sld *u, struct tk_row *r)
{
	int i, nd;

	sld_raw(u, r, sizeof *r);
	nd = r->ndep;
	r->id = r->title = r->label = r->active = r->note = r->desc = NULL;
	r->dep = NULL;
	r->ndep = 0;
	if (u->err || nd < 0 || nd > XR_TASK_DEPS)
		return u->err = 1, -1;
	r->id = sld_s(u);
	r->title = sld_s(u);
	r->label = sld_s(u);
	r->active = sld_s(u);
	r->note = sld_s(u);
	r->desc = sld_s(u);
	if (nd && !u->err && !(r->dep = calloc((size_t)nd, sizeof *r->dep)))
		u->err = 1;
	for (i = 0; i < nd && !u->err; i++)
		if ((r->dep[r->ndep] = sld_s(u)))
			r->ndep++;
		else
			u->err = 1;
	return u->err ? -1 : 0;
}

static struct xr_tasks *
xdec_tasks(struct sld *u)
{
	struct xr_tasks *t = xr_tasks_new();
	size_t n, wn, cap, i;
	int no, hb;

	if (!t)
		return NULL;
	sld_raw(u, t, sizeof *t);
	n = t->n;
	wn = t->wn;
	cap = t->cap;
	no = t->nopen;
	hb = !!t->bucket;
	t->v = t->w = NULL;
	t->bucket = NULL;
	t->n = t->wn = 0;
	t->nopen = 0;
	if (u->err || cap > XR_TASKS || n > cap || (n && t->total < n) ||
	    wn > XR_TASKS || no < 0 || no > XR_PENDING ||
	    (cap && !(t->v = calloc(cap, sizeof *t->v))) ||
	    (wn && !(t->w = calloc(wn, sizeof *t->w))))
		goto bad;
	for (i = 0; i < n; i++)
	{
		t->n++;		/* its strings are freed with t */
		if (xdec_get_row(u, &t->v[(t->total - n + i) % cap]) < 0)
			goto bad;
	}
	for (i = 0; i < wn; i++)
	{
		t->wn++;
		if (xdec_get_row(u, &t->w[i]) < 0)
			goto bad;
	}
	for (; t->nopen < no; t->nopen++)
		if (!(t->open[t->nopen].tuid = sld_s(u)))
			goto bad;
	if (hb && (!(t->bucket = malloc(TK_BUCKETS * sizeof *t->bucket)) ||
	           (sld_raw(u, t->bucket, TK_BUCKETS * sizeof *t->bucket),
	            u->err)))
		goto bad;
	return t;
bad:
	xr_tasks_free(t);
	return NULL;
}

size_t
xr_dec_unpack(const char *b, size_t len, const char *key, uint64_t pre[XR_DEC_PRE],
              struct xr_claude **dp, struct xr_index *ix,
              struct xr_tasks **tkp, struct xr_scheds **scp)
{
	struct sld u = { b, len, 8, 0 };
	struct xr_claude *d = NULL;
	struct xr_tasks *tk = NULL;
	struct xr_scheds *sc = NULL;
	struct xr_sch_state st;
	char *s;
	int i, np, no, nt, nc, ok;
	uint64_t n;

	*dp = NULL;
	*tkp = NULL;
	*scp = NULL;
	if (len < 8 || memcmp(b, "dch-xdec", 8) || sld_u(&u) != XR_XDEC_VER ||
	    sld_u(&u) != sizeof(struct xr_claude) ||
	    sld_u(&u) != sizeof(struct xr_tasks) ||
	    sld_u(&u) != sizeof(struct tk_row) ||
	    sld_u(&u) != sizeof(struct rcall) ||
	    sld_u(&u) != sizeof(struct tally))
		return 0;
	s = sld_s(&u);
	ok = s && !strcmp(s, key);
	free(s);
	if (!ok || !(d = xr_claude_new()))
		return 0;
	for (i = 0; i < XR_DEC_PRE; i++)
		pre[i] = sld_u(&u);
	sld_raw(&u, d, sizeof *d);
	np = d->npend;
	no = d->norder;
	nt = d->nthreads;
	nc = d->ncalls;
	ok = !!d->tl;
	/* every pointer: none until rebuilt (the sinks: the caller's) */
	memset(&d->ch, 0, sizeof d->ch);
	d->harness = d->peer = d->peersum = d->who = d->tool = d->read = NULL;
	d->tell = d->telltitle = NULL;
	d->think = NULL;
	d->npend = d->norder = d->nthreads = d->ncalls = 0;
	d->threads = NULL;
	memset(&d->rk, 0, sizeof d->rk);
	d->tick = NULL;
	d->tctx = NULL;
	d->calls = NULL;
	d->want = NULL;
	d->tl = NULL;
	d->tk = NULL;
	d->sc = NULL;
	d->call = NULL;
	d->cctx = NULL;
	if (u.err || np < 0 || np > XR_PENDING + 1 || no < 0 ||
	    no > XR_PENDING + 2 || nt < 0 || nt > XR_THREADS || nc < 0 ||
	    nc > XR_CALLS || xres_get(&u, &d->ch, ix) < 0)
		goto bad;
	d->think = sld_s(&u);
	for (; d->npend < np; d->npend++)
		if (!(d->pend[d->npend].id = sld_s(&u)))
			goto bad;
	for (; d->norder < no; d->norder++)
		if (!(d->order[d->norder] = sld_s(&u)))
			goto bad;
	if (nt && !(d->threads = calloc((size_t)nt, sizeof *d->threads)))
		goto bad;
	for (; d->nthreads < nt; d->nthreads++)
		if (!(d->threads[d->nthreads] = sld_s(&u)))
			goto bad;
	if (nc && !(d->calls = calloc(XR_CALLS, sizeof *d->calls)))
		goto bad;
	for (; d->ncalls < nc; d->ncalls++)
	{
		struct rcall *c = &d->calls[d->ncalls];

		sld_raw(&u, c, sizeof *c);
		c->cmd = NULL;
		if (u.err)
			goto bad;
		c->cmd = sld_s(&u);
		if (u.err)
			goto bad;
	}
	if (ok && (!(d->tl = malloc(sizeof *d->tl)) ||
	           (sld_raw(&u, d->tl, sizeof *d->tl), u.err)))
		goto bad;
	if (sld_u(&u) && !(tk = xdec_tasks(&u)))
		goto bad;
	if (sld_u(&u))
	{
		n = sld_u(&u);
		memset(&st, 0, sizeof st);
		if (u.err || n > u.n - u.at ||
		    !(sc = xr_scheds_unpack(u.b + u.at, (size_t)n, &st)))
			goto bad;
		u.at += (size_t)n;
	}
	if (u.err)
		goto bad;
	*dp = d;
	*tkp = tk;
	*scp = sc;
	return u.at;
bad:
	xr_claude_free(d);
	xr_tasks_free(tk);
	xr_scheds_free(sc);
	return 0;
}

#define SCH_FILE_MAX (1L << 20)	/* Claude Code's own cap on the file */
static const char *const A_LASTF[] = { "lastFiredAt", 0 };
static const char *const A_PERM[] = { "permanent", 0 };

void
xr_scheds_durable(struct xr_scheds *s, const char *cwd, char *warn, size_t cap)
{
	char path[PATH_MAX], *buf = NULL, *id;
	struct json_parser p;
	struct stat st;
	struct sch_row *r;
	size_t k, n = 0;
	ssize_t got = 0;
	int fd, dfd, ts = -1, i, seen = 0;
	long long t, now = (long long)time(NULL);

	for (k = 0; s && k < s->n; k++)
		seen |= s->v[k].durable && s->v[k].kind == SCK_CRON;
	if (!seen || !cwd || cwd[0] != '/' ||
	    snprintf(path, sizeof path, "%s/.claude", cwd) >= (int)sizeof path ||
	    (dfd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)) < 0)
		return;	/* a symlinked .claude is refused too, race-free */
	fd = openat(dfd, "scheduled_tasks.json",
	            O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
	close(dfd);
	if (fd < 0)
		return;
	if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
	    st.st_size <= SCH_FILE_MAX && (buf = calloc(1, (size_t)st.st_size + 1)))
		while (n < (size_t)st.st_size &&
		       (got = read(fd, buf + n, (size_t)st.st_size - n)) > 0)
			n += (size_t)got;
	close(fd);
	if (!buf || got < 0)	/* refused or unreadable: the transcript's */
	{
		free(buf);
		return;
	}
	buf[n] = '\0';
	memset(&p, 0, sizeof p);
	if (memchr(buf, '\0', n) || tokens_max(buf, n) > XR_LINE_TOKENS ||
	    dch_json_parse(&p, buf) < 0 || p.tok[0].kind != JSON_OBJECT ||
	    (ts = j_get(&p, 0, A_TASKS)) < 0 || p.tok[ts].kind != JSON_ARRAY)
	{
		snprintf(warn, cap, ".claude/scheduled_tasks.json: not readable "
		         "JSON; durable rows are the transcript's");
		dch_json_free(&p);
		free(buf);
		return;
	}
	/* a pending durable cron the file no longer lists is gone (a CronDelete
	** the transcript shows made it deleted already); the file's jobs the
	** transcript never names are not added: this block is one session's */
	for (k = 0; k < s->n; k++)
		if ((r = &s->v[k])->durable && r->kind == SCK_CRON &&
		    r->status == SCS_PENDING)
			r->status = SCS_ENDED;	/* no durable row was ended before */
	for (i = ts + 1; i < p.tok[ts].next; i = p.tok[i].next)
	{
		if (p.tok[i].kind != JSON_OBJECT ||
		    !(id = tk_id(&p, j_get(&p, i, A_ID))))
			continue;
		if ((r = sch_find(s, id)) && r->durable && r->kind == SCK_CRON &&
		    (r->status == SCS_ENDED || r->status == SCS_PENDING))
		{	/* a repeated id: the last entry's permanent wins */
			r->status = SCS_PENDING;
			r->perm = k_bool(&p, i, A_PERM);
			t = sch_time(&p, i, A_LASTF);
			if (t > r->last && t <= now + 60)	/* 60 s of skew */
			{
				r->last = t;
				if (r->next >= 0 && r->next <= t)
					r->next = -1;	/* fired since: "next ~cron" */
			}
		}
		free(id);
	}
	dch_json_free(&p);
	free(buf);
}

/* the status as of now: a recurring cron past its age is expired (not a
** permanent durable one); a pending session one is ended when its Claude
** is not live */
static int
sch_status(const struct sch_row *r, int live, long long now, long long *exp)
{
	int st = r->status;

	*exp = -1;
	if (r->kind == SCK_CRON && r->recurring && r->created >= 0 && !r->perm)
	{
		*exp = r->created + SCH_MAXAGE;
		if ((st == SCS_PENDING || (st == SCS_ENDED && r->durable)) &&
		    now >= *exp)	/* an unlisted durable one ages out too */
			st = SCS_EXPIRED;
	}
	if (st == SCS_PENDING && !r->durable && !live)
		st = SCS_ENDED;
	return st;
}

/* #766: the rows xr_scheds_print lists as pending; *until the earliest
** time one of them expires (-1 none), when the count changes unread */
size_t
xr_scheds_pending(const struct xr_scheds *s, int live, long long now,
                  long long *until)
{
	size_t k, n = 0;
	long long exp;

	*until = -1;
	for (k = 0; s && k < s->n; k++)
		if (sch_status(&s->v[k], live, now, &exp) == SCS_PENDING)
		{
			n++;
			if (exp >= 0 && (*until < 0 || exp < *until))
				*until = exp;
		}
	return n;
}

struct sch_ord
{
	size_t k;
	int grp, st;
	long long key, exp;
	long fires;		/* #801: the row's own plus its chain's */
	long long last;		/* the chain's latest fire, -1 none */
	const char *prev;	/* the immediate predecessor's id, NULL none */
};

static int
sch_ordcmp(const void *x, const void *y)
{
	const struct sch_ord *a = x, *b = y;

	if (a->grp != b->grp)
		return a->grp < b->grp ? -1 : 1;
	if (a->key != b->key)
		return a->key < b->key ? -1 : 1;
	return a->k < b->k ? -1 : a->k > b->k;
}

/* #802: a number of at most 4 digits; 0 for none */
static int
sch_cnum(const char **s, const char *e, long *v)
{
	int n = 0;

	for (*v = 0; *s < e && n < 5 && **s >= '0' && **s <= '9'; (*s)++, n++)
		*v = *v * 10 + (**s - '0');
	return n > 0 && n < 5;
}

/* #802: one cron field [s, e) as a bit mask in Claude Code's grammar (a
** comma list of *, * / n, a-b, a-b / n, n; day of week 7 is 0); -1 for a
** malformed or empty one */
static int
sch_cfield(const char *s, const char *e, int lo, int hi,
           unsigned long long *m)
{
	int dow = lo == 0 && hi == 6;
	long a, b, st, x;
	const char *c;

	for (*m = 0; s < e; s = c + 1)
	{
		if (!(c = memchr(s, ',', (size_t)(e - s))))
			c = e;
		if (s == c)	/* an empty element: Claude Code refuses it */
			return -1;
		st = 1;
		if (*s == '*')
		{
			a = lo, b = hi, s++;
			if (s < c && (*s++ != '/' || !sch_cnum(&s, c, &st)))
				return -1;
		}
		else if (!sch_cnum(&s, c, &a))
			return -1;
		else if (s == c)
			b = a = dow && a == 7 ? 0 : a;
		else if (*s++ != '-' || !sch_cnum(&s, c, &b) ||
		         (s < c && (*s++ != '/' || !sch_cnum(&s, c, &st))) ||
		         a > b || b > (dow ? 7 : hi))
			return -1;
		if (s != c || st < 1 || a < lo || b > (dow ? 7 : hi))
			return -1;
		for (x = a; x <= b; x += st)
			*m |= 1ULL << (dow && x == 7 ? 0 : x);
		if (c == e)
			return *m ? 0 : -1;
	}
	return -1;	/* empty, or a trailing comma */
}

/* #802: the seconds a recurring cron's next fire sits after its plain cron
** time, -1 when not known. Claude Code 2.1.332 (getCronJitterConfig) puts
** a recurring fire min(frac(id) x recurringFrac x period, recurringCapMs)
** after the match, or 15 s short of a 5-minute period; its config caps
** recurringCapMs at 30 min, so the plain time is the newest local match at
** most 30 min before next. next is the tool's nextFireAt, jitter in it. */
static long long
sch_jitter(const struct sch_row *r, long long next)
{
	static const int lo[5] = { 0, 0, 1, 1, 0 }, hi[5] = { 59, 23, 31, 12, 6 };
	unsigned long long m[5];
	const char *s, *e;
	struct tm tm;
	time_t t;
	int k, dom, dow, day;

	if (r->kind != SCK_CRON || !r->recurring || !r->cron || next < 0)
		return -1;
	for (s = r->cron, k = 0; k < 5; k++, s = e)
	{
		while (*s == ' ' || *s == '\t')
			s++;
		for (e = s; *e && *e != ' ' && *e != '\t'; e++)
			;
		if (s == e || sch_cfield(s, e, lo[k], hi[k], &m[k]) < 0)
			return -1;
	}
	while (*s == ' ' || *s == '\t')
		s++;
	if (*s)
		return -1;
	dom = m[2] == 0xfffffffeULL;	/* all of 1-31 */
	dow = m[4] == 0x7fULL;
	for (k = 0; k <= 30; k++)
	{
		t = (time_t)(next / 60 * 60 - k * 60);
		if (!localtime_r(&t, &tm))
			return -1;
		day = dom && dow ? 1 : dom ? (int)(m[4] >> tm.tm_wday & 1)
		      : dow ? (int)(m[2] >> tm.tm_mday & 1)
		      : (int)((m[2] >> tm.tm_mday | m[4] >> tm.tm_wday) & 1);
		if (day && (m[0] >> tm.tm_min & 1) && (m[1] >> tm.tm_hour & 1) &&
		    (m[3] >> (tm.tm_mon + 1) & 1))
			return next - (long long)t;
	}
	return -1;
}

static void
sch_put(FILE *f, const struct xr_scheds *s, const struct sch_row *r,
       const struct sch_ord *o)
{
	long long jit = o->st == SCS_PENDING ? sch_jitter(r, r->next) : -1;

	fputs("{\"schedule\":{\"id\":", f);
	xr_put_str(f, r->id);
	fprintf(f, ",\"kind\":\"%s\",\"status\":\"%s\",\"recurring\":%s,"
	        "\"cron\":", sch_kind[r->kind], sch_stname[o->st],
	        r->recurring ? "true" : "false");
	put_or_null(f, r->kind == SCK_CRON ? r->cron : NULL);
	fputs(",\"human\":", f);
	put_or_null(f, r->human);
	fprintf(f, ",\"durable\":%s,\"prompt\":", r->durable ? "true" : "false");
	put_or_null(f, r->prompt);
	if (r->prompt && r->pcut)
		fputs(",\"cut\":true", f);
	fputs(",\"reason\":", f);
	put_or_null(f, r->reason);
	fputs(",\"created\":", f);
	tk_iso(f, r->created);
	fputs(",\"next\":", f);
	tk_iso(f, o->st == SCS_PENDING ? r->next : -1);
	fputs(",\"jitter_s\":", f);
	if (jit >= 0)
		fprintf(f, "%lld", jit);
	else
		fputs("null", f);
	fputs(",\"last_fired\":", f);
	tk_iso(f, o->last);
	fputs(",\"expires\":", f);
	tk_iso(f, o->exp);
	fprintf(f, ",\"fires\":%ld,\"noop_streak\":", o->fires);
	if (r->noop >= 0)
		fprintf(f, "%ld", r->noop);
	else
		fputs("null", f);
	fputs(",\"chapter\":", f);
	tk_anchor(f, s->ino, r->ch);
	fputs(",\"created_chapter\":", f);
	tk_anchor(f, s->ino, r->cch);
	fputs(",\"previous_id\":", f);
	put_or_null(f, o->prev);
	fputs("}}\n", f);
}

/* #801: a session re-creates its non-durable cron after each restart
** (CronCreate, the same cron and prompt). A pending cron carries the chain
** of the deleted crons of the same schedule set (one transcript) with an
** equal cron and an equal prompt title (a session edits the
** prompt's tail when it re-creates, #804), created before it: fires summed, last_fired the latest, previous_id the
** most recently deleted of them. When several pending crons match the same
** deleted ones, only the newest pending (by created, then by row) carries;
** the others and the deleted rows print as they are. o[k].st is set. */
/* #804: rows open alike when their titles (the first line, 120 scalars)
** equal, as the chain's key; each title is taken once per call (NIT-XI54) */
#define SCH_TW (XR_TITLE_MAX * 4 + 1)
static void
sch_chain(const struct xr_scheds *s, struct sch_ord *o, size_t n)
{
	const struct sch_row *p, *q;
	size_t i, j;
	uint64_t pu;
	char *tt = calloc(n, SCH_TW);

	if (!tt)
		return;		/* no chaining: the rows print as they are */
	for (i = 0; i < n; i++)
		if (s->v[i].kind == SCK_CRON && s->v[i].cron && s->v[i].prompt)
			xr_title(s->v[i].prompt, strlen(s->v[i].prompt),
			         tt + i * SCH_TW, SCH_TW);
	/* shortcut: pending x rows pairs, each a cron and a title strcmp;
	** hash by cron if a session ever keeps tens of thousands of crons */
	for (i = 0; i < n; i++)
	{
		p = &s->v[i];
		if (o[i].st != SCS_PENDING || p->kind != SCK_CRON || !p->cron ||
		    !p->prompt || p->created < 0)
			continue;
		for (j = 0; j < n; j++)	/* a newer pending twin carries instead */
		{
			q = &s->v[j];
			if (j != i && o[j].st == SCS_PENDING && q->kind == SCK_CRON &&
			    q->cron && q->prompt && !strcmp(q->cron, p->cron) &&
			    tt[i * SCH_TW] &&
			    !strcmp(tt + j * SCH_TW, tt + i * SCH_TW) &&
			    (q->created > p->created ||
			     (q->created == p->created && j > i)))
				break;
		}
		if (j < n)
			continue;
		pu = 0;
		for (j = 0; j < n; j++)
		{
			q = &s->v[j];
			if (o[j].st != SCS_DELETED || q->kind != SCK_CRON || !q->cron ||
			    !q->prompt || q->created < 0 || q->created >= p->created ||
			    strcmp(q->cron, p->cron) || !tt[i * SCH_TW] ||
			    strcmp(tt + j * SCH_TW, tt + i * SCH_TW))
				continue;
			o[i].fires += q->fires;
			if (q->last > o[i].last)
				o[i].last = q->last;
			if (!o[i].prev || q->upd > pu)
			{
				o[i].prev = q->id;
				pu = q->upd;
			}
		}
	}
	free(tt);
}

/* #695: the follow's block: xr_scheds_durable on a copy of the rows' four
** moving fields, restored after, so the follow's own state stays the
** transcript's; *until as xr_scheds_pending's for what it printed (#782) */
int
xr_scheds_print_durable(FILE *f, struct xr_scheds *s, const char *cwd,
                        const char *session, const char *session_id,
                        int partial, int live, long long now,
                        long long *until)
{
	struct sch_save { int status, perm; long long next, last; } *sv = NULL;
	char dw[128] = "";
	size_t k;
	int rc;

	if (s && !s->codex && s->n && (sv = malloc(s->n * sizeof *sv)))
	{
		for (k = 0; k < s->n; k++)
			sv[k] = (struct sch_save){ s->v[k].status, s->v[k].perm,
			                           s->v[k].next, s->v[k].last };
		xr_scheds_durable(s, cwd, dw, sizeof dw);
	}
	rc = xr_scheds_print(f, s, session, session_id, partial, dw, live, now);
	(void)xr_scheds_pending(s, live, now, until);
	for (k = 0; sv && k < s->n; k++)
	{
		s->v[k].status = sv[k].status;
		s->v[k].perm = sv[k].perm;
		s->v[k].next = sv[k].next;
		s->v[k].last = sv[k].last;
	}
	free(sv);
	return rc;
}

int
xr_scheds_print(FILE *f, const struct xr_scheds *s, const char *session,
                const char *session_id, int partial, const char *warn,
                int live, long long now)
{
	size_t k, n = s ? s->n : 0;
	struct sch_ord *o = n ? calloc(n, sizeof *o) : NULL;
	const struct sch_row *r;

	if (n && !o)
		return -1;
	for (k = 0; k < n; k++)
	{
		r = &s->v[k];
		o[k].k = k;
		o[k].st = sch_status(r, live, now, &o[k].exp);
		o[k].fires = r->fires;
		o[k].last = r->last;
		if (r->kind == SCK_WAKEUP)
			o[k].grp = 1;
		else if (o[k].st == SCS_PENDING)
		{
			o[k].key = r->next >= 0 ? r->next : LLONG_MAX;
		}
		else
		{
			o[k].grp = 2;
			o[k].key = -(long long)r->upd;
		}
	}
	if (n)
	{
		sch_chain(s, o, n);
		qsort(o, n, sizeof *o, sch_ordcmp);
	}
	if (s && s->codex && !n && (!warn || !warn[0]))
		warn = "Codex CLI has no session scheduler; Codex app automations "
		       "show when they fire";
	fputs("{\"schema\":1,\"block\":\"schedules\",\"session\":", f);
	xr_put_str(f, session);
	fputs(",\"session_id\":", f);
	xr_put_str(f, session_id);
	fprintf(f, ",\"source\":\"%s\",\"live\":%s,\"title\":null,"
	        "\"partial\":%s", !s ? "none" : s->codex ? "codex" : "claude",
	        live ? "true" : "false", partial ? "true" : "false");
	if (warn && warn[0])
	{
		fputs(",\"warn\":", f);
		xr_put_str(f, warn);
	}
	fputs("}\n", f);
	for (k = 0; k < n && !ferror(f); k++)
		sch_put(f, s, &s->v[o[k].k], &o[k]);
	if (!ferror(f))
		fprintf(f, "{\"done\":true,\"count\":%zu,\"dropped\":%zu}\n", n,
		        s ? s->dropped : 0);
	free(o);
	return fflush(f) == 0 && !ferror(f) ? 0 : -1;
}
