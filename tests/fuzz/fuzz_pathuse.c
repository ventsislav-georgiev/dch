/* libFuzzer target: pathuse.c's matcher (--path-use, #944) against strstr.
** Each byte picks a token, written escaped into e and plain into s: a folder
** found must stand in s, one alone between spaces in s must be found, and
** cutting the text in two at any place must change nothing. */
#include "pathuse.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n);

int
LLVMFuzzerTestOneInput(const uint8_t *d, size_t n)
{
	static const char *const dir[] = { "/tab", "/tab/a.b", "/ab/tab-b" };
	static const char *const tok[][2] = {
		{ "/", "/" }, { "\\/", "/" }, { "\\\\\\/", "/" }, { "a", "a" },
		{ "\\u0061", "a" }, { "b", "b" }, { "t", "t" }, { ".", "." },
		{ "-", "-" }, { " ", " " }, { "\\n", "\n" }, { "\"", "\"" },
		{ "/tab", "/tab" }, { "a.b", "a.b" }, { "\\u002Fab", "/ab" },
		{ "tab-b ", "tab-b " } };
	static struct pu *p;
	static char e[4200], s[4200];
	size_t off[PU_MAX], k, el = 0, sl = 0, cut;
	char alone[32];
	uint64_t got;

	if (!p && (!(p = pu_new()) || pu_add(p, 0, dir[0]) ||
	           pu_add(p, 1, dir[1]) || pu_add(p, 2, dir[2])))
		abort();
	for (k = 1; k < n && k < 512; k++)
	{
		const char *const *t = tok[d[k] & 15];

		memcpy(e + el, t[0], strlen(t[0]) + 1), el += strlen(t[0]);
		memcpy(s + sl, t[1], strlen(t[1]) + 1), sl += strlen(t[1]);
	}
	memset(e + el, 0, PU_PAD);
	s[sl] = '\0';
	got = pu_match(p, e, el, 0, el, 7, off);
	for (k = 0; k < 3; k++)
	{
		snprintf(alone, sizeof alone, " %s ", dir[k]);
		if ((got >> k & 1) ? !strstr(s, dir[k]) : !!strstr(s, alone))
			abort();
	}
	cut = n && el ? d[0] * el / 256 : 0;
	if ((pu_match(p, e, el, 0, cut, 7, off) |
	     pu_match(p, e, el, cut, el, 7, off)) != got)
		abort();
	return 0;
}
