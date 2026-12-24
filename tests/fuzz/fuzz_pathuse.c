/* libFuzzer target: pathuse.c's matcher (--path-use, #944) against strstr.
** Each byte picks a token, written escaped into e and plain into s. A folder
** found must stand in s with every "//" and "/./" made one "/" and the quotes
** beside a '/' dropped; one alone between spaces in s, or in s with only the
** slashes made one, must be found; and cutting the text in two at any place
** must change nothing. */
#include "pathuse.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
	int longrun;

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
	got = pu_match(p, e, el, 0, el, 7, off);
	for (k = 0; k < 3; k++)
	{
		snprintf(alone, sizeof alone, " %s ", dir[k]);
		if ((got >> k & 1) ? !strstr(loose, dir[k]) : strstr(s, alone) ||
		    (!longrun && strstr(tight, alone)))
			abort();
	}
	cut = n && el ? d[0] * el / 256 : 0;
	if ((pu_match(p, e, el, 0, cut, 7, off) |
	     pu_match(p, e, el, cut, el, 7, off)) != got)
		abort();
	return 0;
}
