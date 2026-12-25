/* libFuzzer target: pathuse.c's matcher (--path-use, #944) against strstr.
** Each byte picks a token, written escaped into e and plain into s. A folder
** found must stand in s with every "//" and "/./" made one "/" and the quotes
** beside a '/' dropped; one alone between spaces in s, or in s with only the
** slashes made one, must be found; and cutting the text in two at any place
** must change nothing. Then the text goes into a line of a file (#945):
** pu_file must say of each folder pu_match finds there that it is named or
** listed, of no other, and "named" when the line is no tool's output. Last,
** where a conversation worked (#946), see where(). */
#include "pathuse.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n);

/* s into o with each run of "/" and "/./" one '/', quotes: and no quote beside
** it. The most bytes one run lost. */
static int
one(const char *s, char *o, int quotes)
{
	size_t n = 0;
	int lost = 0, most = 0;

	for (; *s; s++)
	{
		o[n++] = *s;
		if (n > 1 && *s == '/' && o[n - 2] == '/')
			n--, lost++;
		else if (n > 2 && *s == '/' && o[n - 2] == '.' && o[n - 3] == '/')
			n -= 2, lost += 2;
		else if (quotes && n > 1 && (*s == '"' || *s == '\'') &&
		         o[n - 2] == '/')
			n--;
		else if (quotes && n > 1 && *s == '/')
		{
			for (n--; n && (o[n - 1] == '"' || o[n - 1] == '\''); n--)
				;
			if (!n || o[n - 1] != '/')
				o[n++] = '/';
			if (n > 2 && o[n - 2] == '.' && o[n - 3] == '/')
				n -= 2;
		}
		else if (*s != '/' && *s != '.')
			lost = 0;
		if (lost > most)
			most = lost;
	}
	o[n] = '\0';
	return most;
}


/* n bytes of b as t's whole content, read from its start */
static void
put(FILE *t, const void *b, size_t n)
{
	if (ftruncate(fileno(t), 0) || pwrite(fileno(t), b, n, 0) != (ssize_t)n ||
	    lseek(fileno(t), 0, SEEK_SET))
		abort();
}

/* pu_where (#946): the input as a file must only not crash. Then each byte
** picks a line whose folder is known, and the first and the last must be
** those (not the first byte: it says whether to come here); a Codex's file
** packed (blocks as they are) must say what it says
** plain, unless a line was over the limits. bad 2: a broken line, odd when no
** good one stands before it, or none after it. */
static void
where(struct pu *p, const uint8_t *d, size_t n)
{
	static const struct { const char *s; int dir, bad; } claude[] = {
		{ "{\"type\":\"user\",\"cwd\":\"/a\"}", 1, 0 },
		{ "{\"cwd\":\"\\/b\",\"type\":\"assistant\",\"timestamp\":\"1\"}", 2, 0 },
		{ "{\"type\":\"summary\",\"summary\":\"\\\"cwd\\\":\\\"/c\\\"\"}", 0, 0 },
		{ "{\"type\":\"user\",\"message\":{\"cwd\":\"/c\"}}", 0, 1 },
		{ "{\"type\":\"user\",\"cwd\":\"/c", 0, 2 }, { "", 0, 0 },
		{ "{\"type\":\"mode\",\"timestamp\":\"2\"}", 0, 0 }, { "[]", 0, 1 } },
	  codex[] = {
		{ "{\"type\":\"session_meta\",\"payload\":{\"cwd\":\"/a\"}}", 1, 0 },
		{ "{\"timestamp\":\"1\",\"type\":\"turn_context\",\"payload\":{\"cwd\":"
		  "\"/b\"}}", 2, 0 },
		{ "{\"type\":\"x\",\"payload\":{\"type\":\"turn_context\",\"cwd\":\"/c\""
		  "}}", 0, 0 },
		{ "{\"type\":\"turn_context\",\"cwd\":\"/c\"}", 0, 0 },
		{ "{\"type\":\"turn_context\",\"payload\":{\"cwd\":\"/c\"}", 0, 2 },
		{ "", 0, 0 }, { "{\"type\":\"y\",\"timestamp\":\"2\"}", 0, 0 },
		{ "{\"type\":\"turn_context\",\"payload\":{\"cwd\":\"c\"}}", 0, 2 } };
	static const char *const dir[] = { "", "/a", "/b" };
	static struct pu_where w, z;
	static char b[1 << 20], f[(1 << 20) + 64];
	static FILE *t;
	size_t k, l, len, fl;
	int cx, first, last, bad, rc, odd, late;

	if (!t && !(t = tmpfile()))
		abort();
	put(t, d, n);
	(void)pu_where(p, fileno(t), n, 0, &w);
	(void)pu_where(p, fileno(t), n, 1, &w);
	(void)pu_where_zst(p, fileno(t), &w);
	for (cx = 0; cx < 2; cx++)
	{
		first = last = bad = odd = late = 0;
		for (k = 1, len = 0; k < n && k < 24; k++)
		{
			int i = d[k] & 7, dr = cx ? codex[i].dir : claude[i].dir;
			const char *s = cx ? codex[i].s : claude[i].s;

			/* spaces: lines over the borders of what is read at once */
			l = strlen(s) ? (size_t)(d[k] >> 3) * 2100 : 0;
			if (len + l + 200 > sizeof b)
				break;
			memset(b + len, ' ', l);
			len += l;
			memcpy(b + len, s, strlen(s));
			len += strlen(s);
			b[len++] = '\n';
			bad |= !cx && claude[i].bad && !first;
			if ((cx ? codex[i].bad : claude[i].bad) == 2)
				*(first ? &late : &odd) = 1;
			if (dr && (!cx || dr == 2))
				late = 0;
			/* the first of a Codex is any, the last is a turn's */
			if (dr && !first)
				first = last = dr;
			else if (dr && (!cx || dr == 2))
				last = dr;
		}
		if (len && n & 1)
			len--;
		put(t, b, len);
		rc = pu_where(p, fileno(t), len, cx, &w);
		if (rc != (first ? 1 : cx || bad ? -1 : 0) || w.part ||
		    w.odd != (odd | late) ||
		    (rc == 1 && (strcmp(w.first, dir[first]) ||
		                 strcmp(w.last, dir[last]))))
			abort();
		if (!cx || !len)
			continue;
		memcpy(f, "\x28\xb5\x2f\xfd\0\x68", fl = 6);
		for (k = 0; k < len; k += l)
		{
			l = len - k < 65536 ? len - k : 65536;
			f[fl++] = (char)(l << 3 | (k + l == len));
			f[fl++] = (char)(l >> 5);
			f[fl++] = (char)(l >> 13);
			memcpy(f + fl, b + k, l);
			fl += l;
		}
		put(t, f, fl);
		if (pu_where_zst(p, fileno(t), &z) != rc || z.part || z.odd != w.odd ||
		    strcmp(z.first, w.first) || strcmp(z.last, w.last) ||
		    (w.ts[0] && strcmp(z.ts, w.ts)))
			abort();
	}
}

int
LLVMFuzzerTestOneInput(const uint8_t *d, size_t n)
{
	static const char *const dir[] = { "/tab", "/tab/a.b", "/ab/tab-b" };
	static const char *const tok[][2] = {
		{ "/", "/" }, { "\\/", "/" }, { "\\\\\\/", "/" }, { "a", "a" },
		{ "\\u0061", "a" }, { "b", "b" }, { "t", "t" }, { ".", "." },
		{ "-", "-" }, { " ", " " }, { "\\n", "\n" }, { "\"", "\"" },
		{ "/tab", "/tab" }, { "a.b", "a.b" }, { "\\u002Fab", "/ab" },
		{ "tab-b ", "tab-b " },
		{ "'", "'" }, { "\\\"", "\"" }, { "./", "./" }, { "//", "//" },
		{ "\\u002f", "/" }, { "\xd1\x8f", "\xd1\x8f" },
		{ "\\u044f", "\xd1\x8f" }, { "\\u001b[K", "\033[K" },
		{ "file://h", "file://h" }, { " /tab", " /tab" },
		{ "'tab'", "'tab'" }, { "/a.b ", "/a.b " }, { "~", "~" },
		{ "x", "x" }, { ";", ";" }, { "/ab", "/ab" } };
	static struct pu *p;
	static char e[5200], s[5200], tight[5200], loose[5200];
	size_t off[PU_MAX], k, el = 0, sl = 0, cut;
	char alone[32];
	uint64_t got;
	int longrun, out;
	static struct pu_found r;
	static FILE *t;
	static char w[5400];

	if (!p && (!(p = pu_new()) || pu_add(p, 0, dir[0]) ||
	           pu_add(p, 1, dir[1]) || pu_add(p, 2, dir[2])))
		abort();
	for (k = 1; k < n && k < 512; k++)
	{
		const char *const *t = tok[d[k] & 31];

		memcpy(e + el, t[0], strlen(t[0]) + 1), el += strlen(t[0]);
		memcpy(s + sl, t[1], strlen(t[1]) + 1), sl += strlen(t[1]);
	}
	memset(e + el, 0, PU_PAD);
	s[sl] = '\0';
	/* a run is read for 256 bytes, no more */
	longrun = one(s, tight, 0) > 20;
	(void)one(s, loose, 1);
	got = pu_match(p, e, el, 0, el, 7, off, NULL, NULL);
	for (k = 0; k < 3; k++)
	{
		snprintf(alone, sizeof alone, " %s ", dir[k]);
		if ((got >> k & 1) ? !strstr(loose, dir[k]) : strstr(s, alone) ||
		    (!longrun && strstr(tight, alone)))
			abort();
	}
	if (n && !(d[0] & 6))	/* the dear part */
		where(p, d, n);
	cut = n && el ? d[0] * el / 256 : 0;
	if ((pu_match(p, e, el, 0, cut, 7, off, NULL, NULL) |
	     pu_match(p, e, el, cut, el, 7, off, NULL, NULL)) != got)
		abort();
	out = n && (d[0] & 1);
	el = (size_t)snprintf(w, sizeof w - PU_PAD, "{\"type\":\"%s\",\"message\":{"
	                      "\"content\":[{\"type\":\"tool_result\",\"content\":"
	                      "\"%s\"}]}}\n", out ? "user" : "users", e);
	memset(w + el, 0, PU_PAD);
	if ((!t && !(t = tmpfile())) || ftruncate(fileno(t), 0) ||
	    pwrite(fileno(t), w, el, 0) != (ssize_t)el)
		abort();
	got = pu_match(p, w, el, 0, el, 7, off, NULL, NULL);
	if (pu_file(p, fileno(t), el, 7, &r) || (r.named | r.listed) != got ||
	    (!out && r.listed))
		abort();
	return 0;
}
