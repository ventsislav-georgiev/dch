/* Units for the X-ray engine, xray.c (#120, XR1b): titles, the project key,
** the identity shapes, the Claude decoder's turn rules and caps, the bounded
** JSONL reader, the shell chapter machine and the output cap; refs (#135):
** the grammar rows, --ref's parse and value rule, the index's lifetime and
** caps (keys, spans, definitions, the dropped set) and the config_dir check;
** --chapter (#156): the anchor rule and a chapter's entries; resolvers
** (#159, XR6): the file rules and every state, git's argv, env, probe,
** states, timeout and group kill through a fake git; json.c's quoting of
** the code points a terminal acts on (QA 1.55.0 LOW-7); --search (#297):
** the needle's rules, folding, escapes, what never counts, the backward
** read's windows, the snippet, the 50 cap, Codex and the shell ring;
** --tasks (#319): the Task tools, TodoWrite, update_plan and the cap.
**
**   cc -I. -o xray_unit tests/xray_unit.c xray.c json.c && ./xray_unit
*/
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "xray.h"
#include "ring.h"
#include "bridge.h"

static int fails;

void dch_trace(const char *fmt, ...);
void
dch_trace(const char *fmt, ...)
{
	(void)fmt;
}

#define CHECK(msg, cond) do { if (cond) printf("  ok   %s\n", msg); \
	else { printf("  FAIL %s (line %d)\n", msg, __LINE__); fails++; } } while (0)

static const char *
title(const char *s)
{
	static char b[XR_TITLE_MAX * 4 + 1];

	xr_title(s, strlen(s), b, sizeof b);
	return b;
}

static size_t
scalars(const char *s)
{
	size_t n = 0;

	for (; *s; s++)
		n += ((unsigned char)*s & 0xc0) != 0x80;
	return n;
}

static void
t_title(void)
{
	char big[1000];
	int k;

	CHECK("title: first non-blank line, runs collapsed",
	      !strcmp(title("\n  \n  fix   the\tbuild  \nsecond"), "fix the build"));
	CHECK("title: Unicode spaces collapse (NBSP, U+3000)",
	      !strcmp(title("a\xc2\xa0\xc2\xa0" "b\xe3\x80\x80" "c"), "a b c"));
	CHECK("title: invalid UTF-8 is U+FFFD",
	      !strcmp(title("a\xff" "b"), "a\xef\xbf\xbd" "b"));
	CHECK("title: blank is empty", !strcmp(title(" \n\t "), ""));
	{
		char z[400];
		const char *w = "\xf0\x9f\x91\xa9";	/* woman */

		memset(z, 'x', 118);
		snprintf(z + 118, sizeof z - 118, "%s\xe2\x80\x8d%s", w, w);
		CHECK("title: the cap drops a trailing ZWJ (NIT-VY2)",
		      scalars(title(z)) == 119 && !strstr(title(z), "\xe2\x80\x8d"));
		memset(z, 'x', 117);
		snprintf(z + 117, sizeof z - 117, "%s\xe2\x80\x8d\xef\xb8\x8f%s", w, w);
		CHECK("title: the cap drops a ZWJ and the selector after it",
		      scalars(title(z)) == 118);
	}
	for (k = 0; k < 140; k++)
		memcpy(big + k * 3, "e\xcc\x81", 3);	/* e + U+0301 */
	big[420] = '\0';
	CHECK("title: cut at 120 scalars, not graphemes or bytes",
	      scalars(title(big)) == 120 && strlen(title(big)) == 180);
}

static void
t_key(void)
{
	char out[400], p[300];

	xr_project_key("/home/demo/proj", out, sizeof out);
	CHECK("key: /home/demo/proj", !strcmp(out, "-home-demo-proj"));
	xr_project_key("/home/d\xc3\xa9/\xf0\x9f\x98\x80", out, sizeof out);
	CHECK("key: one '-' per UTF-16 unit (BMP 1, astral 2)",
	      !strcmp(out, "-home-d----"));
	memcpy(p, "/home/", 6);
	memset(p + 6, 'x', 250);
	p[256] = '\0';
	xr_project_key(p, out, sizeof out);
	CHECK("key: past 200 units, 200 + '-' + base36(|java hash|)",
	      strlen(out) == 207 && !strcmp(out + 195, "xxxxx-rs2lzz"));
}

static void
t_ids(void)
{
	CHECK("id: m + 16 lowercase hex", xr_id_shaped("m0123456789abcdef"));
	CHECK("id: uppercase hex is not", !xr_id_shaped("m0123456789ABCDEF"));
	CHECK("id: 15 or 17 hex is not", !xr_id_shaped("m0123456789abcde") &&
	      !xr_id_shaped("m0123456789abcdef0"));
	CHECK("id: other first letter is not", !xr_id_shaped("n0123456789abcdef"));
	CHECK("label id: padding trimmed as the listing shows it",
	      xr_label_id_shaped("  m0123456789abcdef", 19) &&
	      xr_label_id_shaped("m0123456789abcdef \n", 19) &&
	      xr_label_id_shaped("\tm0123456789abcdef\r", 19));
	CHECK("label id: only the first n bytes, and inner text is a label",
	      xr_label_id_shaped("m0123456789abcdefXX", 17) &&
	      !xr_label_id_shaped("m0123456789abcdef x", 19) &&
	      !xr_label_id_shaped("   ", 3) && !xr_label_id_shaped("", 0));
	CHECK("uuid form", xr_uuid_form("0b1f6a52-4c1e-4d7a-9a51-2f6d8c3e7a10"));
	CHECK("uuid form: uppercase is a name",
	      !xr_uuid_form("0B1F6A52-4C1E-4D7A-9A51-2F6D8C3E7A10"));
	CHECK("record form", xr_record_form("demo.1794300000.json"));
	CHECK("record form: no '/', no '..', not bare",
	      !xr_record_form("a/b.json") && !xr_record_form("../x.json") &&
	      !xr_record_form(".json") && !xr_record_form("demo"));
	CHECK("config: absolute only", xr_config_ok("/home/demo/.claude") &&
	      !xr_config_ok("rel/.claude") && !xr_config_ok("/a/../b") &&
	      !xr_config_ok(""));
}

/* ---- Claude --------------------------------------------------------------- */

static struct xr_claude *D;
static uint64_t OFF;

static void
line(const char *s)
{
	char *b = strdup(s);

	xr_claude_line(D, b, strlen(b), OFF, 0);
	OFF += strlen(b) + 1;
	free(b);
}

static void
begin(void)
{
	D = xr_claude_new();
	OFF = 0;
}

static void
end(struct xr_chapters *c)
{
	xr_claude_end(D, 0xabc, c);
	xr_claude_free(D);
}

#define U(t) "{\"type\":\"user\",\"message\":{\"content\":\"" t "\"}}"
#define O(t) "{\"type\":\"user\",\"origin\":{\"kind\":" \
             "\"task-notification\"},\"message\":{\"content\":\"" t "\"}}"
#define A(t) "{\"type\":\"assistant\",\"message\":{\"content\":[{\"type\":" \
             "\"text\",\"text\":\"" t "\"}]}}"

/* iso_time through a chapter's `at`: offsets are exactly [+-]HH:MM; a
** short form is unparsed (-1), never read past the string's end (ASan) */
static long long
at_of(const char *ts)
{
	char l[256];
	struct xr_chapters c;
	long long at;

	snprintf(l, sizeof l, "{\"type\":\"user\",\"message\":{\"content\":"
	         "\"hi\"},\"timestamp\":\"%s\"}", ts);
	begin();
	line(l);
	end(&c);
	at = c.n ? xr_chapter_at(&c, 0)->at : -2;
	xr_chapters_free(&c);
	return at;
}

static void
t_time(void)
{
	CHECK("time: Z", at_of("2026-01-02T03:04:05Z") == 1767323045);
	CHECK("time: fraction and +01:00",
	      at_of("2026-01-02T03:04:05.678+01:00") == 1767323045 - 3600);
	CHECK("time: -02:30", at_of("2026-01-02T03:04:05-02:30") ==
	      1767323045 + 9000);
	CHECK("time: short offsets are unparsed (+1:2, +01:0, +01, -)",
	      at_of("2026-01-02T03:04:05+1:2") == -1 &&
	      at_of("2026-01-02T03:04:05+01:0") == -1 &&
	      at_of("2026-01-02T03:04:05+01") == -1 &&
	      at_of("2026-01-02T03:04:05-") == -1);

	/* #292: the hand reader and the day sum answer as sscanf and timegm did */
	CHECK("time: no zone, a fraction without one, 60 seconds carry",
	      at_of("2026-01-02T03:04:05") == 1767323045 &&
	      at_of("2026-01-02T03:04:05.5") == 1767323045 &&
	      at_of("2026-01-02T03:04:60Z") == 1767323100);
	CHECK("time: out of range is unparsed (month 0/13, day 0/32, 24h, "
	      "60m, 61s)", at_of("2026-00-02T03:04:05Z") == -1 &&
	      at_of("2026-13-02T03:04:05Z") == -1 &&
	      at_of("2026-01-00T03:04:05Z") == -1 &&
	      at_of("2026-01-32T03:04:05Z") == -1 &&
	      at_of("2026-01-02T24:04:05Z") == -1 &&
	      at_of("2026-01-02T03:60:05Z") == -1 &&
	      at_of("2026-01-02T03:04:61Z") == -1);
	CHECK("time: short, garbage, trailing junk and a 5-digit year are "
	      "unparsed", at_of("") == -1 && at_of("x") == -1 &&
	      at_of("2026-01-02") == -1 && at_of("2026-01-02T03:04") == -1 &&
	      at_of("2026-01-02T03:04:05Zx") == -1 &&
	      at_of("2026-01-02T03:04:05+01:00x") == -1 &&
	      at_of("2026-01-02T03:04:05.x") == -1 &&
	      at_of("20261-01-02T03:04:05Z") == -1 &&
	      at_of(" 2026-01-02T03:04:05Z") == -1);
	CHECK("time: days carry as timegm's (Feb 31, leap and 2100 days)",
	      at_of("2026-02-31T00:00:00Z") == 1772496000 &&
	      at_of("2024-02-29T00:00:00Z") == 1709251200 - 86400 &&
	      at_of("2100-03-01T00:00:00Z") -
	      at_of("2100-02-28T00:00:00Z") == 86400 &&
	      at_of("9999-12-31T23:59:59Z") == 253402300799LL);
	CHECK("time: sscanf's blanks and signs inside the 19 bytes still read",
	      at_of("2026-  12-3T03:04:5") == 1796267045 &&
	      at_of("2026-01-02T-1:04:05Z") == 1767308645);
	CHECK("time: before 1970 is timegm's", at_of("1960-01-01T00:00:00Z") ==
	      -315619200);
}

/* #292: tokens_max's string loop; the line counts 24 + m tokens at most:
** a "\\" and a \" before commas at string ends, é and é with commas,
** nested empty containers */
static int
tok_line(size_t m)
{
	static const char h[] = "{\"type\":\"user\",\"message\":{\"content\":"
	    "\"hi\"},\"e\":\"\\\\\",\"q\":\"a\\\",b\\\\\\\",c\",\"u\":"
	    "\"\xc3\xa9,\\u00e9,\",\"n\":[[],{},[{}]],\"a\":[";
	struct xr_chapters c;
	size_t k = sizeof h - 1, j;
	char *b = malloc(k + 2 * m + 3);
	int ok;

	if (!b)
		return -1;
	memcpy(b, h, k);
	for (j = 0; j < m; j++)
		b[k++] = '0', b[k++] = ',';
	memcpy(b + k - 1, "]}", 3);
	begin();
	line(b);
	line(A("x"));
	line(U("after"));
	end(&c);
	/* 1 read, 0 a failed step, -1 neither */
	ok = c.n != 2 || strcmp(xr_chapter_at(&c, 1)->title, "after") ? -1 :
	     !xr_chapter_at(&c, 0)->partial &&
	     !strcmp(xr_chapter_at(&c, 0)->title, "hi") ? 1 :
	     xr_chapter_at(&c, 0)->partial ? 0 : -1;
	xr_chapters_free(&c);
	free(b);
	return ok;
}

/* a malformed line is one failed step, read to its last byte only (ASan) */
static int
tok_bad(const char *s)
{
	struct xr_chapters c;
	int ok;

	begin();
	line(s);
	line(U("after"));
	end(&c);
	ok = c.n == 2 && xr_chapter_at(&c, 0)->partial &&
	     !strcmp(xr_chapter_at(&c, 1)->title, "after");
	xr_chapters_free(&c);
	return ok;
}

/* #942: json.c's scans of 8 and 32 bytes at a time find what a byte at a
** time does, for every length to 80 and one odd byte at every place of an
** exact block (ASan) */
static int
scan8(void)
{
	static const unsigned char odd[] = { 0, 1, 0x1f, ' ', '!', '"', '#', '[',
	                                     '\\', ']', 0x7f, 0x80, 0xa2, 0xff };
	size_t n, at, k;
	int bad = 0;

	for (n = 1; n <= 80; n++)
		for (at = 0; at < n; at++)
		{
			char *s = malloc(n);

			if (!s)
				return 0;
			for (k = 0; k < sizeof odd; k++)
			{
				unsigned char c = odd[k];
				int stop = c < 0x20 || c == '"' || c == '\\';

				memset(s, 'a', n);
				s[at] = (char)c;
				bad += dch_json_plain(s, 0, n) != (stop ? at : n);
				bad += dch_json_plain(s, at, n) != (stop ? at : n);
				bad += dch_json_plain(s, at + 1, n) != n;
				bad += dch_utf8_ok((unsigned char *)s, n) !=
				       (c && c < 0x80);
			}
			/* a character over a block's end, and one cut off */
			s[at] = '\xc3';
			if (at + 1 < n)
				s[at + 1] = '\xa9';
			bad += dch_utf8_ok((unsigned char *)s, n) != (at + 1 < n);
			free(s);
		}
	return !bad;
}

/* Every byte around every token of {"a":[1,2]}: a parse for JSON's four
** blanks only */
static int
blanks(void)
{
	struct json_parser p;
	char s[64];
	int c, bad = 0;

	for (c = 1; c < 256; c++)
	{
		sprintf(s, "%c{%c\"a\"%c:%c[%c1%c,%c2%c]%c}%c", c, c, c, c, c, c, c,
		        c, c, c);
		bad += (dch_json_parse(&p, s) == 0) !=
		       (c == ' ' || c == '\t' || c == '\r' || c == '\n');
		dch_json_free(&p);
	}
	return !bad;
}

static void
t_tokens(void)
{
	CHECK("tokens: 8 bytes at a time as one at a time", scan8());
	CHECK("tokens: each JSON blank, and no other byte, between tokens",
	      blanks());
	CHECK("tokens: a line at XR_LINE_TOKENS is read",
	      tok_line(XR_LINE_TOKENS - 24) == 1);
	CHECK("tokens: one over is a failed step",
	      tok_line(XR_LINE_TOKENS - 23) == 0);
	CHECK("tokens: unterminated string, lone backslash at the end",
	      tok_bad("{\"type\":\"user\",\"message\":{\"content\":\"hi,,") &&
	      tok_bad("{\"type\":\"user\",\"message\":{\"content\":\"hi\\") &&
	      tok_bad("{\"type\":\"user\",\"message\":{\"content\":\"hi\\\""));
}

static void
t_claude(void)
{
	struct xr_chapters c;
	char b[300];
	int k;

	begin();
	line("{\"type\":null,\"entryType\":\"user\",\"message\":{\"content\":"
	     "\"alias\"}}");
	line(A("x"));
	line("{\"type\":\"assistant\",\"type\":\"user\",\"message\":{\"content\":"
	     "\"last key wins\"}}");
	line(A("x"));
	line("{\"type\":\"user\",\"message\":{\"content\":\"<pasted_content "
	     "id=\\\"p1\\\">\\npasted words\\n</pasted_content id=\\\"p1\\\">\"}}");
	line(A("x"));
	line(U("<command-name>/x</command-name> trailing words"));
	end(&c);
	CHECK("claude: a null key falls to the next alias",
	      c.n == 4 && !strcmp(xr_chapter_at(&c, 0)->title, "alias"));
	CHECK("claude: the last duplicate key wins",
	      !strcmp(xr_chapter_at(&c, 1)->title, "last key wins"));
	CHECK("claude: pasted content unwrapped",
	      !strcmp(xr_chapter_at(&c, 2)->title, "pasted words"));
	CHECK("claude: a command with other text is a prompt",
	      !strcmp(xr_chapter_at(&c, 3)->kind, "prompt"));
	xr_chapters_free(&c);

	/* QA 1.44 MED-3: unwrap stops once the title is settled; the title
	** is what a whole unwrap gives: an unclosed opener stays text, a
	** later closed one is still unwrapped, blank pastes before it go */
	begin();
	line(U("<pasted_content id=\\\"b\\\">\\n \\n</pasted_content "
	       "id=\\\"b\\\">\\n<pasted_content id=\\\"a\\\">"
	       "<pasted_content id=\\\"c\\\">C</pasted_content "
	       "id=\\\"c\\\"> tail\\nnext line"));
	end(&c);
	CHECK("claude: unwrap: an unclosed opener is text, a closed one after "
	      "it unwrapped",
	      c.n == 1 && !strcmp(xr_chapter_at(&c, 0)->title,
	                          "<pasted_content id=\"a\">C tail"));
	xr_chapters_free(&c);
	{
		char *big = malloc(40000 * 30 + 64);
		size_t k2 = 0;

		if (big)
		{
			k2 = (size_t)sprintf(big, "{\"type\":\"user\",\"message\":"
			                     "{\"content\":\"");
			for (k = 0; k < 40000; k++)
				k2 += (size_t)sprintf(big + k2,
				                      "<pasted_content id=\\\"a%d\\\">", k);
			memcpy(big + k2, "\"}}", 4);
			begin();
			line(big);
			end(&c);
			CHECK("claude: unwrap: 40000 unclosed openers cut at 120 "
			      "scalars",
			      c.n == 1 && !strncmp(xr_chapter_at(&c, 0)->title,
			                           "<pasted_content id=\"a0\">"
			                           "<pasted_content id=\"a1\">", 48) &&
			      strlen(xr_chapter_at(&c, 0)->title) == XR_TITLE_MAX);
			xr_chapters_free(&c);
			free(big);
		}
	}
	/* #467: with refs on, the prompt is unwrapped once, whole, in place;
	** its title is the one the title's own short unwrap gives */
	{
		static const char *const in[] = {
			U("<pasted_content id=\\\"b\\\">\\n \\n</pasted_content "
			  "id=\\\"b\\\">\\n<pasted_content id=\\\"a\\\">"
			  "<pasted_content id=\\\"c\\\">C</pasted_content "
			  "id=\\\"c\\\"> tail\\nnext line"),
			U("<pasted_content id=\\\"1\\\"><pasted_content id=\\\"2\\\">"
			  "<pasted_content id=\\\"3\\\"><pasted_content id=\\\"4\\\">"
			  "<pasted_content id=\\\"5\\\"><pasted_content id=\\\"6\\\">"
			  "<pasted_content id=\\\"7\\\">x</pasted_content id=\\\"7\\\">"
			  " the end"),
			U("  \\n<pasted_content id=\\\"p\\\">\\npasted words\\n"
			  "</pasted_content id=\\\"p\\\">")};
		char t0[XR_TITLE_MAX * 4 + 1];
		size_t j;
		int same = 1;

		for (j = 0; j < sizeof in / sizeof *in; j++)
			for (k = 0; k < 2; k++)
			{
				struct xr_index *ix = xr_index_new();
				struct xr_sink sk;

				begin();
				if (k && ix)
				{
					xr_index_sink(ix, &sk);
					xr_claude_refs(D, &sk, 1, NULL, NULL);
				}
				line(in[j]);
				end(&c);
				if (!k)
					snprintf(t0, sizeof t0, "%s",
					         c.n ? xr_chapter_at(&c, 0)->title : "");
				else
					same &= ix && c.n == 1 &&
					        !strcmp(xr_chapter_at(&c, 0)->title, t0);
				xr_chapters_free(&c);
				xr_index_free(ix);
			}
		CHECK("claude: unwrap: refs on, the same titles as refs off (#467)",
		      same);
	}

	/* the 256 open tool calls: an evicted Grep's error result is an
	** orphan (an error); a tracked Grep's is quiet */
	begin();
	line(U("evicted"));
	line("{\"type\":\"assistant\",\"message\":{\"content\":[{\"type\":"
	     "\"tool_use\",\"id\":\"g0\",\"name\":\"Grep\",\"input\":"
	     "{\"pattern\":\"x\"}}]}}");
	for (k = 0; k < XR_PENDING; k++)
	{
		snprintf(b, sizeof b, "{\"type\":\"assistant\",\"message\":"
		         "{\"content\":[{\"type\":\"tool_use\",\"id\":\"t%d\","
		         "\"name\":\"Bash\",\"input\":{}}]}}", k);
		line(b);
	}
	line("{\"type\":\"user\",\"message\":{\"content\":[{\"type\":"
	     "\"tool_result\",\"tool_use_id\":\"g0\",\"is_error\":true}]}}");
	line(U("tracked"));
	line("{\"type\":\"assistant\",\"message\":{\"content\":[{\"type\":"
	     "\"tool_use\",\"id\":\"g1\",\"name\":\"Grep\",\"input\":"
	     "{\"pattern\":\"x\"}}]}}");
	line("{\"type\":\"user\",\"message\":{\"content\":[{\"type\":"
	     "\"tool_result\",\"tool_use_id\":\"g1\",\"is_error\":true}]}}");
	end(&c);
	CHECK("claude: past 256 open calls the oldest is dropped (orphan error)",
	      c.n == 2 && xr_chapter_at(&c, 0)->error);
	CHECK("claude: a tracked Grep with a pattern errors quietly",
	      c.n == 2 && !xr_chapter_at(&c, 1)->error);
	xr_chapters_free(&c);

	/* NIT-2 (QA 1.45.1): a short id made to look like a long one's key
	** (0xff + its FNV-1a) never reaches id_key: a raw 0xff is not UTF-8,
	** so its whole line is refused and the long Grep stays quiet */
	{
		char lid[100], fake[20];
		unsigned long long h = 0xcbf29ce484222325ULL;
		const unsigned char *u;

		memset(lid, 'L', 80);
		lid[80] = '\0';
		for (u = (const unsigned char *)lid; *u; u++)
			h = (h ^ *u) * 0x100000001b3ULL;
		snprintf(fake, sizeof fake, "\xff%016llx", h);
		begin();
		line(U("long"));
		snprintf(b, sizeof b, "{\"type\":\"assistant\",\"message\":"
		         "{\"content\":[{\"type\":\"tool_use\",\"id\":\"%s\","
		         "\"name\":\"Grep\",\"input\":{\"pattern\":\"x\"}}]}}",
		         lid);
		line(b);
		line(U("crafted"));
		snprintf(b, sizeof b, "{\"type\":\"user\",\"message\":{"
		         "\"content\":[{\"type\":\"tool_result\",\"tool_use_id\":"
		         "\"%s\",\"is_error\":true}]}}", fake);
		line(b);
		end(&c);
		CHECK("claude: a crafted 0xff id never pairs with a long id's key",
		      c.n == 2 && !xr_chapter_at(&c, 0)->error &&
		      !xr_chapter_at(&c, 1)->error);
		xr_chapters_free(&c);
	}

	/* an oversized line is a failed step: here it opens a partial */
	begin();
	xr_claude_line(D, "", 0, 0, 1);
	OFF = 2000000;
	line(U("after"));
	end(&c);
	CHECK("claude: an oversized line is a step (partial first chapter)",
	      c.n == 2 && xr_chapter_at(&c, 0)->partial &&
	      !strcmp(xr_chapter_at(&c, 1)->title, "after") &&
	      xr_chapter_at(&c, 1)->offset == 2000000 &&
	      !strcmp(xr_chapter_at(&c, 1)->anchor, "fabc:2000000"));
	xr_chapters_free(&c);

	/* past XR_LINE_TOKENS a line is a failed step, as an oversized one;
	** commas inside a string count for nothing */
	{
		size_t n = 2 * XR_LINE_TOKENS + 256, k2;
		char *big = malloc(n + 64);

		if (big)
		{
			k2 = (size_t)snprintf(big, n, "{\"type\":\"user\",\"message\":"
			                     "{\"content\":\"big\"},\"a\":[");
			while (k2 < 2 * XR_LINE_TOKENS + 200)
				big[k2++] = '0', big[k2++] = ',';
			memcpy(big + k2, "0]}", 4);
			begin();
			line(big);
			line(U("after"));
			end(&c);
			CHECK("claude: a line past XR_LINE_TOKENS is a failed step",
			      c.n == 2 && xr_chapter_at(&c, 0)->partial &&
			      !strcmp(xr_chapter_at(&c, 1)->title, "after"));
			xr_chapters_free(&c);
			k2 = (size_t)snprintf(big, n, "{\"type\":\"user\",\"message\":"
			                     "{\"content\":\"x");
			while (k2 < 2 * XR_LINE_TOKENS + 200)
				big[k2++] = ',';
			memcpy(big + k2, "\"}}", 4);
			begin();
			line(big);
			end(&c);
			CHECK("claude: commas in a string are no tokens",
			      c.n == 1 && !xr_chapter_at(&c, 0)->partial &&
			      xr_chapter_at(&c, 0)->title[0] == 'x');
			xr_chapters_free(&c);
			free(big);
		}
	}

	/* 5000 chapters: the newest kept, total counts all */
	begin();
	for (k = 0; k < XR_CHAPTERS + 100; k++)
	{
		snprintf(b, sizeof b, U("p%d"), k);
		line(b);
		line(A("x"));
	}
	end(&c);
	CHECK("claude: 5000 chapters kept, the newest, total counts all",
	      c.n == XR_CHAPTERS && c.total == XR_CHAPTERS + 100 &&
	      !strcmp(xr_chapter_at(&c, 0)->title, "p100"));
	xr_chapters_free(&c);
}

/* the 3.8 range over a sparse file: head 16 MB + the newest 256 MB */
static void
t_read(void)
{
	char path[] = "/tmp/xray_unit.XXXXXX";
	const char head[] = U("head prompt") "\n" A("x") "\n";
	const char tail[] = "partial line\n" U("tail prompt") "\n";
	uint64_t size = XR_HEAD_RANGE + XR_TAIL_RANGE + (8u << 20);
	struct xr_chapters c;
	int fd = mkstemp(path), capped = 0, rc;

	if (fd < 0)
	{
		CHECK("read: temp file", 0);
		return;
	}
	unlink(path);
	(void)!write(fd, head, sizeof head - 1);
	(void)!pwrite(fd, tail, sizeof tail - 1,
	              (off_t)(size - (sizeof tail - 1)));
	D = xr_claude_new();
	rc = xr_claude_read(D, fd, size, &capped);
	xr_claude_end(D, 1, &c);
	xr_claude_free(D);
	close(fd);
	CHECK("read: past the range, capped", rc == 0 && capped);
	CHECK("read: the head range and the tail range both read",
	      c.n == 2 && !strcmp(xr_chapter_at(&c, 0)->title, "head prompt") &&
	      !strcmp(xr_chapter_at(&c, 1)->title, "tail prompt"));
	xr_chapters_free(&c);

	/* QA 1.44 LOW-5: the file shrank under the read (it is shorter than
	** the size the lookup saw): what was read stands, capped */
	char path2[] = "/tmp/xray_unit.XXXXXX";

	fd = mkstemp(path2);
	if (fd < 0)
	{
		CHECK("read: shrink temp file", 0);
		return;
	}
	unlink(path2);
	(void)!write(fd, head, sizeof head - 1);
	D = xr_claude_new();
	rc = xr_claude_read(D, fd, sizeof head - 1 + 4096, &capped);
	xr_claude_end(D, 1, &c);
	xr_claude_free(D);
	close(fd);
	CHECK("read: a file that shrank mid-read is capped (complete:false)",
	      rc == 0 && capped && c.n == 1 &&
	      !strcmp(xr_chapter_at(&c, 0)->title, "head prompt"));
	xr_chapters_free(&c);
}

/* ---- shell ---------------------------------------------------------------- */

static struct xr_rec R[64];
static size_t RN;

static void
rec(int kind, int flags, const char *text)
{
	R[RN].seq = 100 + RN;
	R[RN].kind = kind;
	R[RN].flags = flags;
	R[RN].t = 1000 + (uint32_t)RN;
	R[RN].text = text;
	R[RN].len = strlen(text);
	RN++;
}

static int walked;
static uint64_t walk_seq;

static void
walk_one(void *ctx, const struct xr_rec *x)
{
	(void)ctx;
	walk_seq = x->seq;
	walked++;
}

/* dch.c's reply walker: whole replies only (F2) */
static void
t_walk(void)
{
	/* two records: "ab" (output) and "" (mark) */
	static const unsigned char b[] = {2, 0, 3, 0, 1, 0, 0, 0, 'a', 'b',
	                                  0, 0, 4, 0, 2, 0, 0, 0};

	walked = 0;
	CHECK("walk: a whole reply is every byte, seqs from first",
	      xr_ring_walk(b, sizeof b, 50, 2, walk_one, NULL) == (long long)
	      sizeof b && walked == 2 && walk_seq == 51);
	walked = 0;
	CHECK("walk: a record past the reply is torn, never read",
	      xr_ring_walk(b, sizeof b - 1, 50, 2, walk_one, NULL) == -1 &&
	      walked == 1);
	CHECK("walk: fewer records than count is torn",
	      xr_ring_walk(b, 10, 50, 2, walk_one, NULL) == -1);
	CHECK("walk: bytes past count's records are torn",
	      xr_ring_walk(b, sizeof b, 50, 1, walk_one, NULL) == -1);
	CHECK("walk: a length past the buffer is torn",
	      xr_ring_walk((const unsigned char *)"\xff\xff\3\0\0\0\0\0", 8,
	                   1, 1, walk_one, NULL) == -1);
	CHECK("walk: an empty reply of count 0 is whole",
	      xr_ring_walk(b, 0, 1, 0, walk_one, NULL) == 0);
}

static void
t_shell(void)
{
	struct xr_chapters c;
	int paired, alt;

	RN = 0;
	rec(RING_K_MARK, 0, "A");
	rec(RING_K_PROMPT, 0, "$");
	rec(RING_K_MARK, 0, "B");
	rec(RING_K_INPUT, 0, "ls");
	rec(RING_K_MARK, RING_F_INPUT, "C");
	rec(RING_K_MARK, RING_F_EXIT, "D;3");
	rec(RING_K_MARK, 0, "A");		/* forged: C without input */
	rec(RING_K_PROMPT, 0, "$");
	rec(RING_K_MARK, 0, "B");
	rec(RING_K_INPUT, 0, "cat notes");
	rec(RING_K_MARK, 0, "C");
	rec(RING_K_MARK, RING_F_EXIT, "D;0");
	xr_shell_chapters(R, RN, &c, &paired, &alt);
	CHECK("shell: anchored on the prompt record, error on D exit != 0",
	      c.n == 1 && xr_chapter_at(&c, 0)->offset == 101 &&
	      !strcmp(xr_chapter_at(&c, 0)->anchor, "s101") &&
	      xr_chapter_at(&c, 0)->at == 1001 && xr_chapter_at(&c, 0)->error);
	CHECK("shell: a forged block (no input flag on C) is no chapter",
	      c.n == 1 && paired && !alt);
	xr_chapters_free(&c);

	RN = 0;
	rec(RING_K_MARK, 0, "A");
	rec(RING_K_MARK, 0, "B");
	rec(RING_K_INPUT, 0, "make");
	rec(RING_K_GAP, 0, "slice");
	rec(RING_K_MARK, RING_F_INPUT, "C");
	rec(RING_K_MARK, RING_F_ALT, "A");
	xr_shell_chapters(R, RN, &c, &paired, &alt);
	CHECK("shell: a gap orphans its block; no prompt record: the A's seq",
	      c.n == 0 && !paired && alt);
	xr_chapters_free(&c);
	RN = 0;
	rec(RING_K_MARK, RING_F_ALT, "A");
	rec(RING_K_MARK, 0, "B");
	rec(RING_K_INPUT, 0, "make");
	rec(RING_K_MARK, RING_F_INPUT, "C");
	rec(RING_K_MARK, 0, "A");
	xr_shell_chapters(R, RN, &c, &paired, &alt);
	CHECK("shell: no prompt record anchors on the A; the next primary A "
	      "clears alt", c.n == 1 && xr_chapter_at(&c, 0)->offset == 100 &&
	      !alt);
	xr_chapters_free(&c);

	/* record text is not NUL-terminated: "D;0" followed by the next
	** record's bytes ("5...") is exit 0, never 5 */
	RN = 0;
	rec(RING_K_MARK, 0, "A");
	rec(RING_K_MARK, 0, "B");
	rec(RING_K_INPUT, 0, "true");
	rec(RING_K_MARK, RING_F_INPUT, "C");
	rec(RING_K_MARK, RING_F_EXIT, "D;05");
	R[RN - 1].len = 3;
	xr_shell_chapters(R, RN, &c, &paired, &alt);
	CHECK("shell: the D exit is read within the record's length",
	      c.n == 1 && !xr_chapter_at(&c, 0)->error);
	xr_chapters_free(&c);

	/* a B or a C inside the open C..D orphans that block, as a forged C
	** does: its chapter goes and it pairs nothing; the block before stays */
	RN = 0;
	rec(RING_K_MARK, 0, "A");
	rec(RING_K_MARK, 0, "B");
	rec(RING_K_INPUT, 0, "make");
	rec(RING_K_MARK, RING_F_INPUT, "C");
	rec(RING_K_MARK, 0, "B");
	xr_shell_chapters(R, RN, &c, &paired, &alt);
	CHECK("shell: a B inside C..D orphans the block (no chapter, unpaired)",
	      c.n == 0 && c.total == 0 && !paired);
	xr_chapters_free(&c);
	RN = 0;
	rec(RING_K_MARK, 0, "A");
	rec(RING_K_MARK, 0, "B");
	rec(RING_K_INPUT, 0, "ls");
	rec(RING_K_MARK, RING_F_INPUT, "C");
	rec(RING_K_MARK, 0, "D;0");
	rec(RING_K_MARK, 0, "A");
	rec(RING_K_MARK, 0, "B");
	rec(RING_K_INPUT, 0, "make");
	rec(RING_K_MARK, RING_F_INPUT, "C");
	rec(RING_K_MARK, RING_F_INPUT, "C");
	rec(RING_K_MARK, RING_F_EXIT, "D;2");
	xr_shell_chapters(R, RN, &c, &paired, &alt);
	CHECK("shell: a C inside C..D orphans only that block",
	      c.n == 1 && c.total == 1 && paired &&
	      !strcmp(xr_chapter_at(&c, 0)->title, "ls") &&
	      !xr_chapter_at(&c, 0)->error);
	xr_chapters_free(&c);
}

/* The ring/screen seam (#171, QA 1.54.0 MED-1): the screen's rows after the
** ring's open block carry no chapter, and count as the ring will count them
** once they scroll: the open block's own rows in its unit, then one unit per
** row that starts with the block's prompt. */
struct seam
{
	int n;
	uint64_t unit[16];
	char chapter[16][32], line[16][64];
};

static void
seam_hit(void *ctx, const struct xr_hit *h)
{
	struct seam *s = ctx;

	if (s->n >= 16 || h->title)
		return;
	s->unit[s->n] = h->unit;
	snprintf(s->chapter[s->n], sizeof s->chapter[0], "%s",
	         h->chapter ? h->chapter : "-");
	snprintf(s->line[s->n], sizeof s->line[0], "%.*s", (int)h->ll, h->line);
	s->n++;
}

static void
seam_feed(struct seam *m, size_t cut, const char *cwd)
{
	struct xr_chapters c;
	struct xr_shell s;
	struct xr_sink k = { seam_hit, m };
	size_t i;

	memset(m, 0, sizeof *m);
	xr_shell_begin(&s, &c);
	if (xr_shell_refs(&s, &k, cwd) == 0)
		for (i = 0; i < RN; i++)
		{
			if (i == cut)
				xr_shell_screen(&s);
			xr_shell_feed(&s, &R[i]);
		}
	xr_shell_end(&s);
	xr_chapters_free(&c);
}

static void
t_screen_seam(void)
{
	static char longp[300];
	struct seam m;
	size_t cut;

	RN = 0;
	rec(RING_K_MARK, 0, "A");
	rec(RING_K_PROMPT, 0, "zp%");
	rec(RING_K_MARK, 0, "B");
	rec(RING_K_INPUT, 0, "seq 1 30");
	rec(RING_K_MARK, RING_F_INPUT, "C");
	rec(RING_K_OUTPUT, 0, "1 x/y#1 above");
	cut = RN;
	rec(RING_K_OUTPUT, 0, "2 x/y#1 below");
	rec(RING_K_OUTPUT, 0, "zp% echo x/y#1 a");
	rec(RING_K_OUTPUT, 0, "x/y#1 a");
	rec(RING_K_OUTPUT, 0, "zp%echo x/y#1 glued");
	rec(RING_K_OUTPUT, 0, "zp% echo x/y#1 b");
	rec(RING_K_OUTPUT, 0, "x/y#1 b");
	rec(RING_K_OUTPUT, 0, "zp% x/y#1 typed");
	seam_feed(&m, cut, "/w");
	CHECK("screen seam: the ring's own row keeps its block's chapter",
	      m.n == 8 && !strcmp(m.chapter[0], "s101"));
	CHECK("screen seam: no screen row has a chapter (the open block "
	      "closes at the seam)", m.n == 8 &&
	      !strcmp(m.chapter[1], "-") && !strcmp(m.chapter[2], "-") &&
	      !strcmp(m.chapter[3], "-") && !strcmp(m.chapter[5], "-") &&
	      !strcmp(m.chapter[6], "-") && !strcmp(m.chapter[7], "-"));
	CHECK("screen seam: the open block's rows on screen stay in its unit "
	      "(counted once, as after they scroll)",
	      m.n == 8 && m.unit[1] == m.unit[0]);
	CHECK("screen seam: a row starting with the prompt starts the next "
	      "unit, its output row in it", m.n == 8 && m.unit[2] != m.unit[0] &&
	      m.unit[3] == m.unit[2]);
	CHECK("screen seam: the prompt with no space after it is no prompt row",
	      m.n == 8 && m.unit[4] == m.unit[3]);
	CHECK("screen seam: the next prompt row, the next unit",
	      m.n == 8 && m.unit[5] != m.unit[4] && m.unit[6] == m.unit[5] &&
	      m.unit[7] != m.unit[6]);

	/* no seam: the rows are the ring's, with its marks */
	seam_feed(&m, (size_t)-1, "/w");
	CHECK("screen seam: without the seam the same rows are the open "
	      "block's (the ring's reading)", m.n == 8 &&
	      !strcmp(m.chapter[2], "s101") && m.unit[7] == m.unit[0]);

	/* a prompt past 255 bytes is not kept: no unit starts on screen */
	memset(longp, 'p', sizeof longp - 1);
	R[1].text = longp;
	R[1].len = strlen(longp);
	seam_feed(&m, cut, "/w");
	CHECK("screen seam: a prompt past 255 bytes starts no unit on screen",
	      m.n == 8 && m.unit[7] == m.unit[0] && !strcmp(m.chapter[2], "-"));

	/* QA 1.58.0 LOW-V7: an output row that starts with the prompt and is
	** held whole by its block's command is that block's (echo 'zp% x'):
	** the same units on screen as once the rows scroll into the ring */
	RN = 0;
	rec(RING_K_MARK, 0, "A");
	rec(RING_K_PROMPT, 0, "zp%");
	rec(RING_K_MARK, 0, "B");
	rec(RING_K_INPUT, 0, "seq 1 30");
	rec(RING_K_MARK, RING_F_INPUT, "C");
	rec(RING_K_OUTPUT, 0, "1 x/y#1 above");
	cut = RN;
	rec(RING_K_OUTPUT, 0, "zp% echo 'zp% x/y#1 c'");
	rec(RING_K_OUTPUT, 0, "zp% x/y#1 c");
	rec(RING_K_OUTPUT, 0, "zp% echo x/y#1 d");
	rec(RING_K_OUTPUT, 0, "x/y#1 d");
	seam_feed(&m, cut, "/w");
	CHECK("screen seam (LOW-V7): echo 'zp% x/y#1 c''s output row stays in "
	      "its block", m.n == 5 && m.unit[1] != m.unit[0] &&
	      m.unit[2] == m.unit[1] && m.unit[3] != m.unit[2] &&
	      m.unit[4] == m.unit[3]);
	RN = 0;	/* the same rows scrolled: the ring's marks decide */
	rec(RING_K_MARK, 0, "A");
	rec(RING_K_PROMPT, 0, "zp%");
	rec(RING_K_MARK, 0, "B");
	rec(RING_K_INPUT, 0, "seq 1 30");
	rec(RING_K_MARK, RING_F_INPUT, "C");
	rec(RING_K_OUTPUT, 0, "1 x/y#1 above");
	rec(RING_K_MARK, RING_F_EXIT, "D;0");
	rec(RING_K_MARK, 0, "A");
	rec(RING_K_PROMPT, 0, "zp%");
	rec(RING_K_MARK, 0, "B");
	rec(RING_K_INPUT, 0, "echo 'zp% x/y#1 c'");
	rec(RING_K_MARK, RING_F_INPUT, "C");
	rec(RING_K_OUTPUT, 0, "zp% x/y#1 c");
	rec(RING_K_MARK, RING_F_EXIT, "D;0");
	rec(RING_K_MARK, 0, "A");
	rec(RING_K_PROMPT, 0, "zp%");
	rec(RING_K_MARK, 0, "B");
	rec(RING_K_INPUT, 0, "echo x/y#1 d");
	rec(RING_K_MARK, RING_F_INPUT, "C");
	rec(RING_K_OUTPUT, 0, "x/y#1 d");
	seam_feed(&m, (size_t)-1, "/w");
	CHECK("screen seam (LOW-V7): the ring's reading of the same rows: the "
	      "same units", m.n == 5 && m.unit[1] != m.unit[0] &&
	      m.unit[2] == m.unit[1] && m.unit[3] != m.unit[2] &&
	      m.unit[4] == m.unit[3]);
	/* the ring's open block's own command holds its first screen row */
	RN = 0;
	rec(RING_K_MARK, 0, "A");
	rec(RING_K_PROMPT, 0, "zp%");
	rec(RING_K_MARK, 0, "B");
	rec(RING_K_INPUT, 0, "echo 'zp% x/y#1 c'");
	rec(RING_K_MARK, RING_F_INPUT, "C");
	cut = RN;
	rec(RING_K_OUTPUT, 0, "zp% x/y#1 c");
	rec(RING_K_OUTPUT, 0, "zp% cat x/y#1");
	seam_feed(&m, cut, "/w");
	CHECK("screen seam (LOW-V7): the open block's command holds its output "
	      "row on screen; a row it does not hold is the next prompt",
	      m.n == 3 && m.unit[1] == m.unit[0] && m.unit[2] != m.unit[1]);
	/* a block the ring closed (D) holds nothing: the row is a prompt */
	RN = 0;
	rec(RING_K_MARK, 0, "A");
	rec(RING_K_PROMPT, 0, "zp%");
	rec(RING_K_MARK, 0, "B");
	rec(RING_K_INPUT, 0, "echo 'zp% x/y#1 c'");
	rec(RING_K_MARK, RING_F_INPUT, "C");
	rec(RING_K_MARK, RING_F_EXIT, "D;0");
	cut = RN;
	rec(RING_K_OUTPUT, 0, "zp% x/y#1 c");
	seam_feed(&m, cut, "/w");
	CHECK("screen seam (LOW-V7): after the ring's D the row is the next "
	      "block's", m.n == 2 && m.unit[1] != m.unit[0]);
}


/* ---- the output cap ------------------------------------------------------- */

static void
t_print(void)
{
	struct xr_chapters c = {0};
	struct xr_answer a;
	char *buf = NULL;
	size_t bl = 0, k;
	FILE *f;

	c.v = calloc(XR_CHAPTERS, sizeof *c.v);
	if (!c.v)
		return;
	for (k = 0; k < XR_CHAPTERS; k++)
	{
		struct xr_chapter *x = &c.v[k];

		x->offset = k;
		x->at = -1;
		x->kind = "prompt";
		snprintf(x->anchor, sizeof x->anchor, "f1:%zu", k);
		memset(x->title, 1, 200);	/* 200 x \u0001: 1200 bytes */
	}
	c.n = c.total = XR_CHAPTERS;
	memset(&a, 0, sizeof a);
	a.session = a.session_id = "s";
	a.corpus = "claude";
	a.project = a.project_label = "";
	a.available = a.complete = 1;
	a.lines = -1;
	a.ch = &c;
	f = open_memstream(&buf, &bl);
	CHECK("print: written", f && xr_print(f, &a) == 0);
	if (f)
		fclose(f);
	CHECK("print: under 4 MiB, one line", buf && bl <= XR_OUT_MAX &&
	      bl > XR_OUT_MAX - 8192 && !memchr(buf, '\n', bl - 1));
	CHECK("print: the oldest went, why output",
	      buf && strstr(buf, "\"complete\":false,\"why\":\"output\"") &&
	      strstr(buf, "\"anchor\":\"f1:4999\"") &&
	      !strstr(buf, "\"anchor\":\"f1:0\","));
	free(buf);
	xr_chapters_free(&c);
}

/* ---- refs (XR2a, #135) --------------------------------------------------- */

struct keys
{
	char b[2048];
	size_t n;
};

static int
key_cat(void *ctx, const struct xr_span *sp)
{
	struct keys *k = ctx;

	k->n += (size_t)snprintf(k->b + k->n, sizeof k->b - k->n, "%s%s",
	                         k->n ? " " : "", sp->key);
	return k->n >= sizeof k->b - 1;
}

/* every span's key in s, space-joined */
static const char *
spans(const char *s, int mode)
{
	static struct keys k;

	k.n = 0;
	k.b[0] = '\0';
	(void)xr_grammar(s, strlen(s), mode, "/home/demo/proj", key_cat, &k);
	return k.b;
}

/* the grammar rows the mutants turn on (v2.1 2.2-2.4, 9.7) */
static void
t_grammar(void)
{
	static const struct { const char *s; int mode; const char *want; } g[] = {
		/* mutant 6: Unicode boundaries, not ASCII ones */
		{ "#831\xc3\xa9", XR_PROSE, "" },
		{ "\xc3\xa9#838", XR_PROSE, "" },
		{ "\xe4\xb8\xad#840", XR_PROSE, "" },
		{ "#841\xe3\x80\x82", XR_PROSE, "issue:#841" },
		{ "PROJ-1\xc3\xa9", XR_PROSE, "" },
		/* mutant 16: the ticket stoplist */
		{ "UTF-8 SHA-256 ISO-8601 PROJ-12", XR_PROSE, "ticket:PROJ-12" },
		/* mutant 15: H and T are prose rules, never code ones */
		{ "#831 PROJ-12", XR_CODE, "" },
		{ "#831", XR_PROSE, "issue:#831" },
		{ "see `#831` and #832", XR_PROSE, "issue:#832" },
		{ "o/r#7 https://x.org/y", XR_CODE, "pull:o/r#7 url:https://x.org/y" },
		{ "src/a.c:3 and src/b.c", XR_CODE, "file:/home/demo/proj/src/a.c" },
		{ "x #831_", XR_PROSE, "" },
		/* #942: a lowercase word a rule may start on is not passed over */
		{ "in src\xc3\xa9/a.c, src/b.c, https://x.org/y, a widgets#12",
		  XR_PROSE, "file:/home/demo/proj/src\xc3\xa9/a.c "
		  "file:/home/demo/proj/src/b.c url:https://x.org/y issue:widgets#12" },
		/* L2: r has R's left guard, no repo#n tail of a path or host */
		{ "x/acme/widgets#12", XR_PROSE, "" },
		{ "example.com/page#12", XR_PROSE, "" },
		{ "widgets#12", XR_PROSE, "issue:widgets#12" },
		/* Q3 (v3.2.2): r's repo is 3+ chars, ends alnum, not a stopword */
		{ "a#12", XR_PROSE, "" },
		{ "PR#831", XR_PROSE, "" },
		{ "C#10", XR_PROSE, "" },
		{ "issue#12", XR_PROSE, "" },
		{ "PKCS#12", XR_PROSE, "" },
		{ "Steps#4 tests#5", XR_PROSE, "" },
		{ "abc#831", XR_PROSE, "issue:abc#831" },
		{ "pre-#831", XR_PROSE, "issue:#831" },
		{ "post-#20338 x_#12", XR_PROSE, "issue:#20338" },
		{ "issuer#12", XR_PROSE, "issue:issuer#12" },
		/* Q4 (v3.2.2): ~/ kept as written, folded lexically, .. at ~
		** dropped; ~user/ is no path */
		{ "~/demo/../x.md", XR_PROSE, "file:~/x.md" },
		{ "~/../x.md", XR_PROSE, "file:~/x.md" },
		{ "~/a/./b//c.md", XR_PROSE, "file:~/a/b/c.md" },
		{ "~user/x.md", XR_PROSE, "" },
		{ "`~user/x.md`", XR_PROSE, "" },
		/* #458: terms, in prose with XR_TERMS only */
		{ "ERR_LEDGER_SKEW, then test_retry_timeout; `shadow_mode`.",
		  XR_MD | XR_TERMS,
		  "term:ERR_LEDGER_SKEW term:test_retry_timeout "
		  "term:shadow_mode" },
		{ "The fix. Merged it, snake `foo` `src/a.c` #412 "
		  "https://x.org/a_b_cd", XR_MD | XR_TERMS,
		  "issue:#412 url:https://x.org/a_b_cd" },
		{ "`fooBar` `--ref` `a_b` `#412` `1234` `a b` `PAY-219` `x`",
		  XR_PROSE | XR_TERMS, "term:fooBar" },
		/* #473: flags, K=V, calls, bare filenames are no terms */
		{ "`--json` `-v` `--foo=bar` `RETRY_MAX=3` `parseN()` `foo(x)` "
		  "`README.md` `main.c` `pkg.json` `FooBar` `retry budget` "
		  "`dry_run` `fs.readFile()` `Foo::bar()`", XR_PROSE | XR_TERMS,
		  "term:FooBar term:dry_run" },
		/* #476: a known extension on any base is a file, a lowercase
		** dotfile too; names with another last dot stay terms */
		{ "`docker-compose.yml` `package-lock.json` `tsconfig.base.json` "
		  "`README.MD` `node.js` `.env` `.env.local` `.gitignore` `socket.io` `process.env` "
		  "`github.com` `os.path` `Math.max` `v1.2` `py3.11` `ASP.NET` "
		  "`a.b`", XR_PROSE | XR_TERMS,
		  "term:socket.io term:process.env term:github.com "
		  "term:os.path term:Math.max term:v1.2 term:py3.11 term:ASP.NET term:a.b" },
		{ "x/foo_bar a.foo_bar foo_bar.c foo_bar@x.org Foo_Bar a_b "
		  "a__bc ab_cd_ MAX_RETRY", XR_PROSE | XR_TERMS,
		  "term:MAX_RETRY" },
		/* #460: a capitalised word mid-sentence; not at a sentence,
		** line, bullet, heading or quote start, not a stopword, an
		** acronym, an identifier's part or a call */
		{ "We asked Mirela. Mirela said Tailscale, then Prosper's "
		  "Monday; The fix, Enter, API JSON PR, Go Foo_bar Bar() "
		  "x.Baz Qux-y", XR_MD | XR_TERMS,
		  "term:Mirela term:Tailscale term:Prosper" },
		/* #628: an -ing/-ed name is a span; ix_shown hides it when
		** the prose says it lowercase (Solving), keeps Beijing */
		{ "x Solving, Executed, Step 3, Nov 25, the Claude Code app, "
		  "Ask Mirela: PRs SHAs, then Mirela", XR_MD | XR_TERMS,
		  "term:Solving term:Executed term:Mirela" },
		{ "see [Image #81] and Image #2, ask Mirela", XR_PROSE | XR_TERMS,
		  "issue:#81 term:Mirela" },
		{ "ask Mirela\n<system-reminder>\nuse SendMessage, a **tool "
		  "list** x\n</system-reminder>\nthen Tailscale", XR_MD | XR_TERMS,
		  "term:Mirela term:Tailscale" },
		{ "on screen: ERR_LEDGER_SKEW Mirela TOOL_ONLY_TERM", XR_PROSE |
		  XR_TERMS, "term:ERR_LEDGER_SKEW term:Mirela term:TOOL_ONLY_TERM" },
		{ "Mirela first\n- Mirela\n# Mirela\n> Mirela\n1. Mirela\n"
		  "| Mirela | x\n**Mirela** now: Mirela? (Mirela", XR_MD | XR_TERMS,
		  "" },
		/* #460: a short bold phrase, keyed lowercase; labels, stopwords,
		** sentence ends and refs are not; one capitalised word is N's */
		{ "use **Shadow Mode** here, **not** the **retry budget** path",
		  XR_MD | XR_TERMS, "term:shadow mode term:retry budget" },
		{ "**Why:** x\n**Next:** y\n- **Options:** z\n**Plan** \xe2\x80\x94 a\n"
		  "**Done** - b\n**Heading line**\nsee **the fix.** and "
		  "**PAY-219 rollout** and **DCH_TAG** and **one two three four "
		  "five** and **Prosper** now", XR_MD | XR_TERMS,
		  "ticket:PAY-219 term:DCH_TAG term:Prosper" },
		/* #624: no version or number bold, no generic UI word name;
		** a backtick version stays phase a's */
		{ "cut **v2.176.0-beta.1** and **3 tries** and **retry budget**, "
		  "open Preferences, the Trash, an Intent, `v2.1` and Mirela",
		  XR_MD | XR_TERMS, "term:retry budget term:v2.1 term:Mirela" },
		{ "ERR_LEDGER_SKEW `shadow_mode`", XR_MD, "" },
		{ "ERR_LEDGER_SKEW `shadow_mode`", XR_CODE, "" },
		{ "ERR_LEDGER_SKEW `shadow_mode`", XR_PLAIN, "" },
	};
	size_t k;

	for (k = 0; k < sizeof g / sizeof g[0]; k++)
	{
		const char *got = spans(g[k].s, g[k].mode);
		char m[300];

		snprintf(m, sizeof m, "grammar: %s in %s -> [%s]", g[k].s,
		         g[k].mode == XR_CODE ? "code" : g[k].mode & XR_TERMS
		         ? "prose+terms" : "prose", g[k].want);
		CHECK(m, !strcmp(got, g[k].want));
		if (strcmp(got, g[k].want))
			printf("       got [%s]\n", got);
	}
}

/* Q15: the progress write checks its flush, so a reader gone before it
** is a cancel at that write, not at the one after (review M2, mutant R5) */
static void
t_cancel(void)
{
	int fd[2];
	FILE *f;
	struct xr_scan *x;

	signal(SIGPIPE, SIG_IGN);
	if (pipe(fd) || !(f = fdopen(fd[1], "w")))
	{
		CHECK("cancel: a pipe", 0);
		return;
	}
	/* t0 a second ago: the first tick is due a progress line */
	x = xr_scan_new(f, "issue:#831", "s", "", 0, 1, 0, 300,
	                xr_now_ms() - 1000);
	CHECK("cancel: first written", x && xr_scan_first(x, "id", XR_ISSUE,
	                                                   "#831") == 0);
	close(fd[0]);
	if (x)
		(void)xr_scan_tick(x, 1);
	CHECK("cancel: EPIPE at the progress write is a cancel (1)",
	      x && xr_scan_cancelled(x) == 1);
	CHECK("cancel: no done after it", x && xr_scan_done(x) != 0);
	xr_scan_free(x);
	fclose(f);
}

/* #149: a scan's lines from hits fed straight to its sink; the output in
** *out (freed by the caller), the scan's done rc in *rc. */
static size_t
scan_run(int full, int shell, int ndefs, int ntitles, int nment,
         size_t pad, char **out, int *rc)
{
	struct xr_span sp;
	struct xr_hit h;
	struct xr_sink k;
	struct xr_scan *x;
	char line[2048], title_[64], *b = NULL;
	size_t bl = 0;
	FILE *f = open_memstream(&b, &bl);
	int i;

	*rc = -1;
	*out = NULL;
	if (!f || !xr_ref_parse("#831", NULL, &sp) ||
	    !(x = xr_scan_new(f, sp.key, "s", "p", 1, full, shell, 300,
	                      xr_now_ms())))
	{
		if (f)
			fclose(f);
		free(b);
		return 0;
	}
	(void)xr_scan_first(x, "id", sp.shape, xr_span_text(&sp));
	xr_scan_sink(x, &k);
	memset(line, 'w', pad);
	memcpy(line, "#831 ", 5);
	line[pad] = '\0';
	sp.s = 0;
	sp.e = 4;
	for (i = 0; i < ndefs + nment; i++)
	{
		memset(&h, 0, sizeof h);
		h.sp = &sp;
		h.line = line;
		h.ll = pad;
		h.off = h.unit = h.row = (uint64_t)i + 1;
		h.at = -1;
		if (i < ndefs)
		{
			snprintf(title_, sizeof title_, "title %d", i % ntitles);
			h.title = title_;
			h.passage = line;
			h.rule = "D1";
		}
		k.hit(k.ctx, &h);
	}
	xr_scan_file(x, 1, 0, 0, 0);
	*rc = xr_scan_done(x);
	xr_scan_free(x);
	fclose(f);
	*out = b;
	return bl;
}

static int
count_of(const char *s, const char *needle)
{
	int n = 0;

	for (; (s = strstr(s, needle)); s++)
		n++;
	return n;
}

/* #149: the --ref stream's caps (3.4): first and the tally always go,
** definition lines once per title and at most 8, the mention lines the
** 200-per-file bound left out counted, and a shell's scan ticked. */
static void
t_scan_caps(void)
{
	size_t out0 = xr_lim.out, n;
	char *o, *d;
	int rc;
	struct xr_scan *x;

	n = scan_run(1, 1, 21, 4, 0, 40, &o, &rc);
	CHECK("scan: 21 definitions of 4 titles write 4 lines",
	      o && rc == 0 && count_of(o, "\"definition\"") == 4 &&
	      strstr(o, "\"definitions\":4,"));
	free(o);
	n = scan_run(1, 1, 12, 12, 0, 40, &o, &rc);
	CHECK("scan: 12 distinct titles write 8 lines",
	      o && rc == 0 && count_of(o, "\"definition\"") == 8);
	free(o);
	n = scan_run(1, 0, 0, 1, 300, 40, &o, &rc);
	CHECK("scan: 300 mention lines write 200, tally mentions_dropped 100",
	      o && rc == 0 && count_of(o, "\"mention\"") == 200 &&
	      strstr(o, "\"count\":300,") &&
	      strstr(o, "\"mentions_dropped\":100}") &&
	      strstr(o, "\"partial\":false,\"counts\""));
	free(o);
	/* the cap reached by held mentions: first ... tally, done */
	xr_lim.out = 64 << 10;
	n = scan_run(1, 1, 8, 8, 400, 1000, &o, &rc);
	d = o ? strstr(o, "{\"schema\":1,\"done\"") : NULL;
	CHECK("scan: past the cap, first, then the tally, then done "
	      "why output, all under the cap",
	      o && rc == 0 && n <= xr_lim.out &&
	      !strncmp(o, "{\"schema\":1,\"first\"", 19) &&
	      strstr(o, "\"tally\"") && d && strstr(o, "\"tally\"") < d &&
	      strstr(d, "\"why\":\"output\"") && d[strlen(d) - 1] == '\n' &&
	      !strchr(d, '\n')[1]);
	free(o);
	xr_lim.out = out0;

	/* the shell's tick (LOW-4): budget, 10 s, a first result left to its
	** row */
	x = xr_scan_new(stdout, "issue:#831", "s", "", 1, 1, 1, 300,
	                xr_now_ms() - 10001);
	CHECK("scan: a full shell scan past 10 s stops",
	      x && xr_scan_tick(x, 1) != 0);
	xr_scan_free(x);
	x = xr_scan_new(stdout, "issue:#831", "s", "", 1, 0, 1, 50,
	                xr_now_ms() - 60);
	CHECK("scan: a light shell scan past its budget stops",
	      x && xr_scan_tick(x, 1) != 0);
	xr_scan_free(x);
	/* DCH_XRAY_NOCLOCK lifts the budget, not --full's 10 s (QA 1.60.0
	** LOW-T8) */
	xr_noclock = 1;
	x = xr_scan_new(stdout, "issue:#831", "s", "", 1, 0, 0, 300,
	                xr_now_ms() - 1000);
	CHECK("scan: NOCLOCK, a light scan past its budget goes on",
	      x && xr_scan_tick(x, 1) == 0);
	xr_scan_free(x);
	x = xr_scan_new(stdout, "issue:#831", "s", "", 1, 0, 0, 300,
	                xr_now_ms() - 10001);
	CHECK("scan: NOCLOCK, a light scan past 10 s stops",
	      x && xr_scan_tick(x, 1) != 0);
	xr_scan_free(x);
	xr_noclock = 0;
	(void)n;
}

/* #155: one hit of #831 to k (a definition when title is set) */
static void
hit831(const struct xr_sink *k, uint64_t off, const char *title)
{
	static const char line[] = "#831 here";
	struct xr_span sp;
	struct xr_hit h;

	if (!xr_ref_parse("#831", NULL, &sp))
		return;
	sp.s = 0;
	sp.e = 4;
	memset(&h, 0, sizeof h);
	h.sp = &sp;
	h.line = line;
	h.ll = sizeof line - 1;
	h.off = h.unit = h.row = off;
	h.at = -1;
	h.chapter = "f1:0";
	if (title)
	{
		h.title = title;
		h.passage = "a passage";
		h.rule = "D1";
	}
	k->hit(k->ctx, &h);
}

/* #155: --scope project|all over several files (3.4): <n>'s own results
** never stop a light scan, another session's first does, with no passage,
** no mention and chapter null; the counts per scope; the files and bytes
** caps stop before the next file with their why. */
static void
t_scan_scope(void)
{
	struct xr_limits l0 = xr_lim;
	struct xr_scan *x;
	struct xr_sink k;
	char *b = NULL;
	size_t bl = 0;
	FILE *f = open_memstream(&b, &bl);

	x = f ? xr_scan_new(f, "issue:#831", "n", "p", 1, 0, 0, 300,
	                    xr_now_ms()) : NULL;
	if (!x)
	{
		CHECK("scope: a scan", 0);
		if (f)
			fclose(f);
		free(b);
		return;
	}
	xr_scan_scope(x, 1);
	(void)xr_scan_first(x, "id", XR_ISSUE, "#831");
	xr_scan_sink(x, &k);
	hit831(&k, 1, NULL);
	CHECK("scope: light, <n>'s own result does not stop it",
	      xr_scan_tick(x, 10) == 0);
	xr_scan_file(x, 10, 0, 0, 0);
	CHECK("scope: the next file is read", xr_scan_next(x, "o", "id2", "p", 0, 1, -1) == 0);
	hit831(&k, 1, "Title");
	hit831(&k, 1, NULL);
	CHECK("scope: another session's first result stops it",
	      xr_scan_tick(x, 10) != 0);
	xr_scan_file(x, 10, 0, 0, 0);
	CHECK("scope: no file after the stop", xr_scan_next(x, "o2", "id2", "p", 0, 1, -1));
	(void)xr_scan_done(x);
	xr_scan_free(x);
	fclose(f);
	CHECK("scope: first says project; <n>'s line carries its chapter",
	      b && strstr(b, "\"scope\":\"project\"") &&
	      strstr(b, "\"mention\":{\"session\":\"n\",\"session_id\":\"id\","
	                "\"chapter\":\"f1:0\""));
	CHECK("scope: light, another session's definition has no passage, "
	      "chapter null; its project's: its mention line, its id (#479)",
	      b && strstr(b, "\"definition\":{\"session\":\"o\"") &&
	      !strstr(b, "\"passage\"") && strstr(b, "\"chapter\":null") &&
	      strstr(b, "\"mention\":{\"session\":\"o\",\"session_id\":\"id2\"")
	      && strstr(b, "\"last_active\":null"));
	CHECK("scope: done why first, counts per scope, all null",
	      b && strstr(b, "\"why\":\"first\"") &&
	      strstr(b, "\"counts\":{\"session\":1,\"project\":1,"
	                "\"project_sessions\":1,\"all\":null,"
	                "\"all_sessions\":null}"));
	free(b);

	/* full, all: the files cap is checked before the next file opens */
	b = NULL;
	f = open_memstream(&b, &bl);
	xr_lim.files = 3;
	x = f ? xr_scan_new(f, "issue:#831", "n", "p", 1, 1, 0, 300,
	                    xr_now_ms()) : NULL;
	if (x)
	{
		xr_scan_scope(x, 2);
		(void)xr_scan_first(x, "id", XR_ISSUE, "#831");
		xr_scan_sink(x, &k);
		xr_scan_file(x, 10, 0, 0, 0);
		CHECK("scope: file 2 of 3", xr_scan_next(x, "a", "id2", "p", 0, 1, -1) == 0);
		hit831(&k, 1, NULL);
		hit831(&k, 2, NULL);
		xr_scan_file(x, 10, 0, 0, 0);
		CHECK("scope: file 3 of 3", xr_scan_next(x, "b", "id3", "q", 0, 0, -1) == 0);
		hit831(&k, 1, "Other");
		hit831(&k, 1, NULL);
		xr_scan_file(x, 10, 0, 0, 0);
		CHECK("scope: a 4th file is not opened (64 in production)",
		      xr_scan_next(x, "c", "id3", "q", 0, 0, -1) != 0);
		(void)xr_scan_done(x);
		xr_scan_free(x);
	}
	fclose(f);
	CHECK("scope: full, other sessions' lines carry the passage",
	      b && strstr(b, "\"passage\":\"a passage\"") &&
	      strstr(b, "\"mention\":{\"session\":\"a\",\"session_id\":\"id2\","
	                "\"chapter\":\"f1:0\"") &&	/* its project's: #479 */
	      strstr(b, "\"mention\":{\"session\":\"b\",\"session_id\":\"id3\","
	                "\"chapter\":null"));
	CHECK("scope: done why files, all counted",
	      b && strstr(b, "\"partial\":true") && strstr(b, "\"why\":\"files\"") &&
	      strstr(b, "\"counts\":{\"session\":0,\"project\":2,"
	                "\"project_sessions\":1,\"all\":1,\"all_sessions\":1}"));
	free(b);
	xr_lim = l0;

	/* the bytes cap: mid-file at the tick, and before the next file */
	xr_lim.bytes = 100;
	f = fopen("/dev/null", "w");
	x = f ? xr_scan_new(f, "issue:#831", "n", "p", 1, 1, 0, 300,
	                    xr_now_ms()) : NULL;
	CHECK("scope: past the bytes cap the tick stops",
	      x && xr_scan_tick(x, 50) == 0 && xr_scan_tick(x, 101) != 0);
	xr_scan_free(x);
	x = f ? xr_scan_new(f, "issue:#831", "n", "p", 1, 1, 0, 300,
	                    xr_now_ms()) : NULL;
	if (x)
		xr_scan_file(x, 100, 0, 0, 0);
	CHECK("scope: a used-up bytes cap opens no next file",
	      x && xr_scan_next(x, "a", "id2", "p", 0, 1, -1) != 0);
	xr_scan_free(x);
	if (f)
		fclose(f);
	xr_lim = l0;
}

static void
t_ref(void)
{
	struct xr_span sp;
	char big[300];

	CHECK("ref: #831 parses to issue:#831",
	      xr_ref_parse("#831", NULL, &sp) && !strcmp(sp.key, "issue:#831") &&
	      !strcmp(xr_span_text(&sp), "#831"));
	CHECK("ref: surrounding blanks are trimmed",
	      xr_ref_parse("  o/r#7 ", NULL, &sp) && !strcmp(sp.key, "pull:o/r#7"));
	CHECK("ref: a file ref keys on the cwd, the line dropped",
	      xr_ref_parse("src/main.c:12", "/w", &sp) &&
	      !strcmp(sp.key, "file:/w/src/main.c"));
	CHECK("ref: a relative file ref still parses with no cwd (dch's shape "
	      "check; #148 drops such keys only in the corpus)",
	      xr_ref_parse("src/main.c:12", NULL, &sp) &&
	      !strcmp(sp.key, "file:src/main.c"));
	CHECK("ref: ~user is no path, .. at ~ dropped (Q4, #148 LOW-6)",
	      !xr_ref_parse("~bob/x.c:3", "/w", &sp) &&
	      xr_ref_parse("~/../x.c:3", "/w", &sp) &&
	      !strcmp(sp.key, "file:~/x.c"));
	CHECK("ref: a term parses, a backtick-only one too; one part does not "
	      "(#458)",
	      xr_ref_parse("ERR_LEDGER_SKEW", NULL, &sp) &&
	      !strcmp(sp.key, "term:ERR_LEDGER_SKEW") &&
	      xr_ref_parse(" `fooBar` ", NULL, &sp) &&
	      !strcmp(sp.key, "term:fooBar") &&
	      !xr_ref_parse("fooBar", NULL, &sp) &&
	      !xr_ref_parse("foo", NULL, &sp) &&
	      !xr_ref_parse("`foo`", NULL, &sp) &&
	      !xr_ref_parse("The", NULL, &sp));
	CHECK("ref: two refs, or text around one, are no ref",
	      !xr_ref_parse("#831 #832", NULL, &sp) &&
	      !xr_ref_parse("see #831", NULL, &sp) &&
	      !xr_ref_parse("UTF-8", NULL, &sp) && !xr_ref_parse("", NULL, &sp));
	/* README's number lengths (#150 NIT-1): #n 2-6, repo#n 1-7, ticket
	** 1-6, a GitHub URL 1-9; a number keys as written */
	CHECK("ref: number lengths as README says (#150)",
	      !xr_ref_parse("#5", NULL, &sp) && !xr_ref_parse("#0", NULL, &sp) &&
	      xr_ref_parse("#123456", NULL, &sp) &&
	      !xr_ref_parse("#1234567", NULL, &sp) &&
	      xr_ref_parse("#00012", NULL, &sp) &&
	      !strcmp(sp.key, "issue:#00012") &&
	      xr_ref_parse("o/r#0", NULL, &sp) && !strcmp(sp.key, "pull:o/r#0") &&
	      xr_ref_parse("dch#1234567", NULL, &sp) &&
	      !xr_ref_parse("dch#12345678", NULL, &sp) &&
	      xr_ref_parse("PROJ-123456", NULL, &sp) &&
	      !xr_ref_parse("PROJ-1234567", NULL, &sp) &&
	      xr_ref_parse("https://github.com/o/r/pull/123456789", NULL, &sp) &&
	      !strcmp(sp.key, "pull:o/r#123456789") &&
	      xr_ref_parse("https://github.com/o/r/pull/1234567890", NULL, &sp) &&
	      sp.shape == XR_URL);
	/* 2.3's U is validated like Prosper's pullURL: host exactly
	** github.com (#150 NIT-8, spec over QA) */
	CHECK("ref: a GitHub.com URL stays a url",
	      xr_ref_parse("https://GitHub.com/o/r/pull/7", NULL, &sp) &&
	      sp.shape == XR_URL);
	memset(big, 'a', sizeof big);
	big[256] = '\0';
	CHECK("ref value: 256 bytes ok, 257 refused", xr_ref_ok(big) &&
	      (big[256] = 'a', big[257] = '\0', !xr_ref_ok(big)));
	CHECK("ref value: empty, C0, DEL, C1 and bidi controls refused",
	      !xr_ref_ok("") && !xr_ref_ok("a\x01") && !xr_ref_ok("a\x7f") &&
	      !xr_ref_ok("a\xc2\x85") && !xr_ref_ok("a\xe2\x80\xae") &&
	      !xr_ref_ok("a\xe2\x81\xa6") && !xr_ref_ok("a\xe2\x80\x8f") &&
	      !xr_ref_ok("a\xff"));
	CHECK("ref value: a dash-led value is accepted", xr_ref_ok("-831"));
	/* 3.1 lists the bidi controls; U+061C is not one of them (#150 NIT-5),
	** so it is no "bad ref", only no ref */
	CHECK("ref value: U+061C passes the value check, then is no ref",
	      xr_ref_ok("#831\xd8\x9c") && !xr_ref_parse("#831\xd8\x9c", NULL, &sp));
}

/* K3 (mutant 3's unit half): an index is counted live until freed */
static void
t_index(void)
{
	unsigned long l0 = xr_index_live;
	struct xr_index *a = xr_index_new(), *b = xr_index_new();

	CHECK("index: two live", a && b && xr_index_live == l0 + 2);
	xr_index_free(a);
	xr_index_free(b);
	xr_index_free(NULL);
	CHECK("index: none live after free", xr_index_live == l0);
}

/* ---- the caps (3.2, 3.8; review #135 H1, M1, M4, L1) ---------------------- */

struct cnt
{
	size_t m, d;
};

static void
cnt_hit(void *ctx, const struct xr_hit *h)
{
	struct cnt *c = ctx;

	if (h->title)
		c->d++;
	else
		c->m++;
}

/* records through the shell's refs into k */
static void
shell_refs(const struct xr_rec *r, size_t n, const struct xr_sink *k)
{
	struct xr_chapters c;
	struct xr_shell s;
	size_t i;

	xr_shell_begin(&s, &c);
	if (xr_shell_refs(&s, k, "/w") == 0)
		for (i = 0; i < n; i++)
			xr_shell_feed(&s, &r[i]);
	xr_shell_end(&s);
	xr_chapters_free(&c);
}

/* one paired block (cat notes.md, D;0) whose output is the rows of out */
static size_t
block(struct xr_rec *r, char *out)
{
	static const struct { int kind, flags; const char *t; } h[] = {
		{ RING_K_MARK, 0, "A" }, { RING_K_PROMPT, 0, "$" },
		{ RING_K_MARK, 0, "B" }, { RING_K_INPUT, 0, "cat notes.md" },
		{ RING_K_MARK, RING_F_INPUT, "C" },
	};
	size_t n = 0, k;
	char *l, *nl;

	for (k = 0; k < sizeof h / sizeof h[0]; k++, n++)
	{
		r[n].seq = n + 1;
		r[n].kind = h[k].kind;
		r[n].flags = h[k].flags;
		r[n].t = 1000;
		r[n].text = h[k].t;
		r[n].len = strlen(h[k].t);
	}
	for (l = out; *l; l = nl + 1, n++)
	{
		nl = strchr(l, '\n');
		r[n].seq = n + 1;
		r[n].kind = RING_K_OUTPUT;
		r[n].flags = 0;
		r[n].t = 1000;
		r[n].text = l;
		r[n].len = (size_t)(nl - l);
	}
	r[n].seq = n + 1;
	r[n].kind = RING_K_MARK;
	r[n].flags = RING_F_EXIT;
	r[n].t = 1000;
	r[n].text = "D;0";
	r[n].len = 3;
	return n + 1;
}

/* the definitions of one block of n heading rows "# #<base + k % keys> t<k>" */
static struct cnt
headings(size_t n, int keys, long long *ms)
{
	struct xr_rec *r = calloc(n + 8, sizeof *r);
	char *out = malloc(n * 32 + 1), *o = out;
	struct cnt c = {0, 0};
	struct xr_sink k = { cnt_hit, &c };
	long long t0;
	size_t i;

	if (!r || !out)
	{
		free(r);
		free(out);
		c.d = (size_t)-1;
		return c;
	}
	for (i = 0; i < n; i++)
		o += sprintf(o, "# #%d t%zu\n", 831 + (int)(i % (size_t)keys), i);
	t0 = xr_now_ms();
	shell_refs(r, block(r, out), &k);
	*ms = xr_now_ms() - t0;
	free(r);
	free(out);
	return c;
}

/* #942: a mention's key after the ones before it */
static void
held_hit(void *ctx, const struct xr_hit *h)
{
	char *b = ctx;

	if (!h->title)
		sprintf(b + strlen(b), "%s ", h->sp->key);
}

/* A prompt of nr shas, a name after each of the first nn (last: one more
** name at the end), gives the shas from r0 on and the first n1 names (last
** 2: that one too), in the text's order */
static int
held(size_t nr, size_t nn, int last, size_t r0, size_t n1)
{
	struct xr_chapters ch;
	char *row = malloc(20000), *got = calloc(1, 20000), *want = calloc(1, 20000);
	struct xr_sink k = { held_hit, got };
	size_t i, o, w = 0;
	int ok = 0;

	if (row && got && want)
	{
		o = (size_t)sprintf(row, "{\"type\":\"user\",\"message\":"
		                    "{\"content\":\"");
		for (i = 0; i < nr; i++)
		{
			int a = (int)('a' + i / 26), b = (int)('a' + i % 26);

			o += (size_t)sprintf(row + o, "at a%06zx ", i);
			if (i >= r0)
				w += (size_t)sprintf(want + w, "commit:a%06zx ", i);
			if (i < nn)
				o += (size_t)sprintf(row + o, "by Zq%c%c ", a, b);
			if (i < n1)
				w += (size_t)sprintf(want + w, "term:Zq%c%c ", a, b);
		}
		if (last)
			o += (size_t)sprintf(row + o, "by Quux ");
		if (last > 1)
			sprintf(want + w, "term:Quux ");
		strcpy(row + o, "ok\"}}");
		begin();
		xr_claude_refs(D, &k, 1, NULL, NULL);
		line(row);
		end(&ch);
		xr_chapters_free(&ch);
		ok = !strcmp(got, want);
	}
	free(row);
	free(got);
	free(want);
	return ok;
}

/* A sha, then 200 files with no cwd to join (dropped, LOW-7): the sha keeps
** its room */
static int
held_rel(void)
{
	struct xr_chapters ch;
	char *row = malloc(8000), *got = calloc(1, 20000);
	struct xr_sink k = { held_hit, got };
	size_t i, o;
	int ok = 0;

	if (row && got)
	{
		o = (size_t)sprintf(row, "{\"type\":\"user\",\"message\":"
		                    "{\"content\":\"at a000001 ");
		for (i = 0; i < 200; i++)
			o += (size_t)sprintf(row + o, "in src/a%zu.c ", i);
		strcpy(row + o, "ok\"}}");
		begin();
		xr_claude_refs(D, &k, 1, NULL, NULL);
		line(row);
		end(&ch);
		xr_chapters_free(&ch);
		ok = !strcmp(got, "commit:a000001 ");
	}
	free(row);
	free(got);
	return ok;
}

static void
t_held(void)
{
	CHECK("held: 200 shas and 200 names give the newest 128 and the first "
	      "128, in order", held(200, 200, 0, 72, 128));
	CHECK("held: 300 shas, past twice the cap", held(300, 3, 0, 172, 3));
	CHECK("held: 128 shas end the scan, a name after them is not taken",
	      held(128, 5, 1, 0, 5));
	CHECK("held: after 127 shas it is", held(127, 5, 2, 0, 5));
	CHECK("held: files with no cwd take no room", held_rel());
}

static void
t_caps(void)
{
	/* ASan and UBSan slow the scan many times over: the times are
	** reported, not held to a budget, under a sanitizer */
	int timed = !getenv("ASAN_OPTIONS");
	struct cnt c;
	struct xr_sink k = { cnt_hit, &c };
	struct xr_rec r1;
	char *row = malloc(70000), *b;
	struct xr_rec *rows;
	struct xr_index *ix;
	struct xr_answer a;
	size_t i, bl, o;
	long long ms, t0;
	FILE *f;
	char m[160];

	if (!row)
		return;
	/* 200 shas on one shell line: 128 mentions (3.8) */
	for (i = o = 0; i < 200; i++)
		o += (size_t)sprintf(row + o, "a%06zx ", i);
	memset(&r1, 0, sizeof r1);
	r1.seq = 1;
	r1.kind = RING_K_OUTPUT;
	r1.text = row;
	r1.len = o;
	memset(&c, 0, sizeof c);
	shell_refs(&r1, 1, &k);
	CHECK("caps: 200 shas on one shell line give 128 mentions",
	      c.m == XR_SPANS && c.d == 0);

	/* 2 MiB of 64 KiB sha rows: linear, well under 1 s (M1) */
	for (i = o = 0; o + 8 < 65000; i++)
		o += (size_t)sprintf(row + o, "a%06zx ", i);
	rows = calloc(32, sizeof *rows);
	if (rows)
	{
		for (i = 0; i < 32; i++)
		{
			rows[i].seq = i + 1;
			rows[i].kind = RING_K_OUTPUT;
			rows[i].text = row;
			rows[i].len = o;
		}
		memset(&c, 0, sizeof c);
		t0 = xr_now_ms();
		shell_refs(rows, 32, &k);
		ms = xr_now_ms() - t0;
		snprintf(m, sizeof m, "caps: 32 x 64 KiB sha rows: 128 mentions a "
		         "row, %lld ms (< 1000)", ms);
		CHECK(m, c.m == 32 * XR_SPANS && (!timed || ms < 1000));
		free(rows);
	}

	/* 9 D1 headings of one key: 8 definitions; 4 keys: a listing (#4) */
	c = headings(9, 1, &ms);
	CHECK("caps: 9 headings of one key give 8 definitions",
	      c.d == XR_DEFS);
	c = headings(3, 3, &ms);
	CHECK("caps: 3 distinct headings are 3 definitions", c.d == 3);
	c = headings(4, 4, &ms);
	CHECK("caps: 4 distinct headings are a listing, 0 definitions",
	      c.d == 0);
	/* H1: a 256 KB block of headings is O(n), not O(n^2) */
	c = headings(32000, 1, &ms);
	snprintf(m, sizeof m, "caps: 32000 heading rows of one key: 8 "
	         "definitions, %lld ms (< 1000)", ms);
	CHECK(m, c.d == XR_DEFS && (!timed || ms < 1000));
	c = headings(32000, 32000, &ms);
	snprintf(m, sizeof m, "caps: 32000 distinct heading rows: a listing, "
	         "%lld ms (< 1000)", ms);
	CHECK(m, c.d == 0 && (!timed || ms < 1000));

	/* 2100 distinct shas over a Claude transcript: 2000 keys, 100 dropped */
	if ((ix = xr_index_new()))
	{
		struct xr_chapters ch;

		xr_index_sink(ix, &k);
		begin();
		xr_claude_refs(D, &k, 1, NULL, NULL);
		for (i = 0; i < 21; i++)
		{
			size_t j;

			o = (size_t)sprintf(row, "{\"type\":\"user\",\"message\":"
			                    "{\"content\":\"");
			for (j = 0; j < 100; j++)
				o += (size_t)sprintf(row + o, "a%06zx ", i * 100 + j);
			strcpy(row + o, "\"}}");
			line(row);
		}
		end(&ch);
		memset(&a, 0, sizeof a);
		a.session = a.session_id = "s";
		a.corpus = "claude";
		a.project = a.project_label = "";
		a.available = a.complete = 1;
		a.lines = -1;
		a.ch = &ch;
		a.refs = ix;
		b = NULL;
		f = open_memstream(&b, &bl);
		/* #262: commits have a room of their own, the newest kept */
		CHECK("caps: 2100 distinct shas give the commit room's 250 keys, "
		      "the newest, dropped_keys 1850",
		      xr_index_keys(ix) == 250 && f && xr_print(f, &a) == 0 &&
		      fclose(f) == 0 && strstr(b, "\"dropped_keys\":1850}") &&
		      strstr(b, "a00073a") && !strstr(b, "a000739"));
		free(b);
		xr_chapters_free(&ch);
		xr_index_free(ix);
	}

	/* a Bash command is clipped like any text field: 6000 scalars */
	{
		static const char pre[] = "{\"type\":\"assistant\",\"message\":"
		                          "{\"content\":[{\"type\":\"tool_use\","
		                          "\"id\":\"b1\",\"name\":\"Bash\","
		                          "\"input\":{\"command\":\"o/r#1 ";
		struct xr_chapters ch;

		o = strlen(pre);
		memcpy(row, pre, o);
		memset(row + o, 'x', 6000);
		o += 6000;
		strcpy(row + o, " o/r#2\"}}]}}");
		memset(&c, 0, sizeof c);
		k.hit = cnt_hit;
		k.ctx = &c;
		begin();
		xr_claude_refs(D, &k, 1, NULL, NULL);
		line(row);
		end(&ch);
		xr_chapters_free(&ch);
		CHECK("caps: a Bash command's ref past 6000 scalars is not scanned",
		      c.m == 1);
	}

	/* L1: past 32768 distinct dropped keys the count is a lower bound,
	** and the set stays fast: 320 rows of 128 new shas, 40960 keys */
	if ((ix = xr_index_new()) && (rows = calloc(320, sizeof *rows)))
	{
		char *big = malloc(320 * 1040);

		xr_index_sink(ix, &k);
		for (i = 0; big && i < 320; i++)
		{
			size_t j;
			char *p = big + i * 1040;

			for (j = o = 0; j < 128; j++)
				o += (size_t)sprintf(p + o, "a%06zx ", i * 128 + j);
			rows[i].seq = i + 1;
			rows[i].kind = RING_K_OUTPUT;
			rows[i].text = p;
			rows[i].len = o;
		}
		t0 = xr_now_ms();
		if (big)
			shell_refs(rows, 320, &k);
		ms = xr_now_ms() - t0;
		memset(&a, 0, sizeof a);
		a.session = a.session_id = "s";
		a.corpus = "shell";
		a.project = a.project_label = "";
		a.available = a.complete = 1;
		a.lines = -1;
		a.refs = ix;
		b = NULL;
		f = open_memstream(&b, &bl);
		snprintf(m, sizeof m, "caps: 40960 keys: the commit room's 250 "
		         "kept, dropped_keys the lower bound 32768, %lld ms "
		         "(< 1000)", ms);
		CHECK(m, big && xr_index_keys(ix) == 250 && f &&
		      xr_print(f, &a) == 0 && fclose(f) == 0 &&
		      strstr(b, "\"dropped_keys\":32768}") && (!timed || ms < 1000));
		free(b);
		free(big);
		free(rows);
	}
	xr_index_free(ix);
	free(row);
}

/* #262: each kind its own room, so 2100 commits leave room for the pulls,
** issues and tickets mentioned after them; in a full room the ref whose
** latest mention is the oldest goes; last_offset is that mention's line */
static void
rooms_line(char *row, int pulls, size_t from, size_t n)
{
	size_t j, o = (size_t)sprintf(row, "{\"type\":\"user\",\"message\":"
	                              "{\"content\":\"");

	for (j = from; j < from + n; j++)
		o += (size_t)(pulls ? sprintf(row + o, "o/r#%zu ", j)
		              : sprintf(row + o, "b%06zx ", j));
	strcpy(row + o, "\"}}");
	line(row);
}

static void
t_rooms(void)
{
	static const size_t room[XR_SHAPES + 1] = XR_ROOMS;
	struct xr_index *ix = xr_index_new();
	struct xr_sink k;
	struct xr_chapters ch;
	struct xr_answer a;
	char *row = malloc(70000), *b = NULL, want[200];
	size_t i, bl, sum = 0;
	uint64_t later;
	FILE *f;

	for (i = 0; i < XR_SHAPES + 1; i++)	/* + #460's name room */
		sum += room[i];
	CHECK("rooms: the kinds' rooms add up to XR_KEYS", sum == XR_KEYS);
	if (!ix || !row)
		goto out;
	xr_index_sink(ix, &k);
	begin();
	xr_claude_refs(D, &k, 1, NULL, NULL);
	line(U("PROJ-1 #101 o/r#1"));
	for (i = 0; i < 21; i++)	/* 2100 commits fill theirs */
		rooms_line(row, 0, i * 100, 100);
	line(U("PROJ-2 #102 o/r#600"));
	for (i = 2; i < 499; i += 100)	/* pulls o/r#2..o/r#498 */
		rooms_line(row, 1, i, i + 100 > 499 ? 499 - i : 100);
	later = OFF;
	line(U("o/r#1 later"));
	line(U("o/r#501"));		/* 500 pulls: the room is full */
	line(U("o/r#502"));		/* o/r#600 goes, not the touched o/r#1 */
	line(U("b000000 again"));	/* back in; b00073a goes */
	end(&ch);
	memset(&a, 0, sizeof a);
	a.session = a.session_id = "s";
	a.corpus = "claude";
	a.project = a.project_label = "";
	a.available = a.complete = 1;
	a.lines = -1;
	a.ch = &ch;
	a.refs = ix;
	f = open_memstream(&b, &bl);
	if (!f || xr_print(f, &a) != 0 || fclose(f) != 0)
	{
		CHECK("rooms: printed", 0);
		goto done;
	}
	CHECK("rooms: tickets and issues mentioned after 2100 commits are kept",
	      strstr(b, "\"key\":\"ticket:PROJ-2\"") &&
	      strstr(b, "\"key\":\"issue:#102\"") &&
	      strstr(b, "\"key\":\"ticket:PROJ-1\"") &&
	      strstr(b, "\"key\":\"issue:#101\""));
	CHECK("rooms: 4 + 500 pulls + 250 commits held",
	      xr_index_keys(ix) == 754);
	CHECK("rooms: a full pull room lets the least recently mentioned go "
	      "(o/r#600), the touched o/r#1 stays",
	      strstr(b, "\"key\":\"pull:o/r#1\"") &&
	      !strstr(b, "\"key\":\"pull:o/r#600\"") &&
	      strstr(b, "\"key\":\"pull:o/r#502\"") &&
	      strstr(b, "\"key\":\"pull:o/r#2\""));
	snprintf(want, sizeof want, "\"key\":\"pull:o/r#1\",\"shape\":\"pull\","
	         "\"text\":\"o/r#1\",\"project\":\"\",\"count\":2,"
	         "\"last_offset\":%llu,", (unsigned long long)later);
	CHECK("rooms: last_offset is the line of the newest mention",
	      strstr(b, want) != NULL);
	CHECK("rooms: an evicted commit mentioned again is back (count 1), the "
	      "oldest kept one goes",
	      strstr(b, "\"key\":\"commit:b000000\",\"shape\":\"commit\","
	                "\"text\":\"b000000\",\"full\":\"b000000\","
	                "\"project\":\"\",\"count\":1,") &&
	      !strstr(b, "\"key\":\"commit:b00073a\"") &&
	      strstr(b, "\"key\":\"commit:b00073b\""));
	CHECK("rooms: dropped_keys counts the keys out, not the one back "
	      "(1850 commits + o/r#600)", strstr(b, "\"dropped_keys\":1851}"));
done:
	free(b);
	xr_chapters_free(&ch);
out:
	free(row);
	xr_index_free(ix);
}

/* --follow past the 4 MiB cap (QA 1.52.0 LOW-9): a ref the snapshot left
** out gets no line when it changes or goes; a kept one and a new one do */
static char *
follow_cut_out(struct xr_index *ix, struct xr_sent *s, struct xr_answer *a,
               int snapshot)
{
	char *b = NULL;
	size_t bl = 0, nref;
	int lost, rc;
	FILE *f = open_memstream(&b, &bl);

	if (!f)
		return NULL;
	a->refs = ix;
	a->snapshot = snapshot;
	a->sent = s;
	rc = snapshot ? xr_print(f, a) != 0 || xr_sent_take(s, a) != 0
	     : xr_delta(s, a, 0, &nref, &lost) != 0 ||
	       xr_delta_write(f, s, a) != 0;
	if (fclose(f) != 0 || rc)
	{
		free(b);
		return NULL;
	}
	return b;
}

static void
t_follow_cut(void)
{
	struct xr_index *ix = xr_index_new(), *ix2 = xr_index_new();
	struct xr_sent *s = xr_sent_new();
	struct xr_answer a;
	struct xr_sink k;
	struct xr_rec r[2];
	char t[1024], *b, *d;
	size_t out0 = xr_lim.out, o, i;

	if (!ix || !ix2 || !s)
		goto out;
	/* 100 keys mentioned once: the later ones are the cap's */
	for (i = o = 0; i < 100; i++)
		o += (size_t)sprintf(t + o, "a%06zx ", i + 1);
	memset(r, 0, sizeof r);
	r[0].seq = 1;
	r[0].kind = RING_K_OUTPUT;
	r[0].text = t;
	r[0].len = o;
	r[1].seq = 2;
	r[1].kind = RING_K_OUTPUT;
	r[1].text = "a000064 a000001 a0000ff";
	r[1].len = strlen(r[1].text);
	memset(&a, 0, sizeof a);
	a.session = a.session_id = "s";
	a.corpus = "shell";
	a.project = a.project_label = "";
	a.available = a.complete = 1;
	a.lines = -1;
	xr_index_per_row(ix, 1);	/* a row a mention: counts move */
	xr_index_sink(ix, &k);
	shell_refs(r, 1, &k);
	xr_lim.out = 8192;
	b = follow_cut_out(ix, s, &a, 1);
	CHECK("follow cut: the snapshot leaves a000001 out (dropped_keys)",
	      b && !strstr(b, "\"dropped_keys\":0}") && strstr(b, "a000064") &&
	      !strstr(b, "a000001"));
	free(b);
	/* a000064 and a000001 again, a0000ff new */
	xr_index_free(ix);
	ix = xr_index_new();
	if (!ix)
		goto out;
	xr_index_per_row(ix, 1);
	xr_index_sink(ix, &k);
	shell_refs(r, 2, &k);
	d = follow_cut_out(ix, s, &a, 0);
	CHECK("follow cut: a left-out ref that changes gets no line; a kept "
	      "and a new one do", d && !strstr(d, "a000001") &&
	      strstr(d, "\"key\":\"commit:a000064\"") && strstr(d, "a0000ff"));
	free(d);
	/* a000001 gone: no count-0 line for it; a0000ff's goes */
	xr_index_per_row(ix2, 1);
	xr_index_sink(ix2, &k);
	r[0].text = t + 8;	/* the first row without "a000001 " */
	r[0].len = o - 8;
	shell_refs(r, 1, &k);
	d = follow_cut_out(ix2, s, &a, 0);
	CHECK("follow cut: a left-out ref that goes gets no count-0 line",
	      d && !strstr(d, "a000001") && strstr(d, "a0000ff"));
	free(d);
out:
	xr_lim.out = out0;
	xr_index_free(ix);
	xr_index_free(ix2);
	xr_sent_free(s);
}

/* #272: past the cap the refs whose latest mention is the oldest go,
** files/commits/URLs before pulls; the kept keep the count order */
static void
t_out_cap_order(void)
{
	struct xr_index *ix = xr_index_new();
	struct xr_answer a;
	struct xr_sink k;
	struct xr_rec r[4];
	char t[512], *b = NULL, *p, *q;
	size_t out0 = xr_lim.out, bl = 0, o, i, nk = 0;
	FILE *f;

	if (!ix)
		return;
	for (i = o = 0; i < 39; i++)	/* a000002..a000028, once each */
		o += (size_t)sprintf(t + o, "a%06zx ", i + 2);
	memset(r, 0, sizeof r);
	for (i = 0; i < 4; i++)
	{
		r[i].seq = i + 1;
		r[i].kind = RING_K_OUTPUT;
		r[i].text = i == 0 ? "o/r#1 a000001" : i < 3 ? "a000001" : t;
		r[i].len = strlen(r[i].text);
	}
	memset(&a, 0, sizeof a);
	a.session = a.session_id = "s";
	a.corpus = "shell";
	a.project = a.project_label = "";
	a.available = a.complete = 1;
	a.lines = -1;
	a.refs = ix;
	xr_index_per_row(ix, 1);
	xr_index_sink(ix, &k);
	shell_refs(r, 4, &k);
	xr_lim.out = 4096 + 6 * 2 + 1200;	/* xr_print's slack + a few refs */
	f = open_memstream(&b, &bl);
	if (!f || xr_print(f, &a) != 0 || fclose(f) != 0)
		goto out;
	for (p = b; (p = strstr(p, "\"key\":")); p++)
		nk++;
	p = strstr(b, "pull:o/r#1");
	q = strstr(b, "commit:a000028");
	CHECK("out cap: the latest commit and the pull kept, a000001 (count 3, "
	      "older) cut", p && q && p < q && !strstr(b, "commit:a000001") &&
	      !strstr(b, "commit:a000002") && bl <= xr_lim.out);
	CHECK("out cap: what was kept is in count order",
	      strstr(b, "commit:a000027") && strstr(b, "commit:a000027") < q);
	snprintf(t, sizeof t, "\"dropped_keys\":%zu}", 41 - nk);
	CHECK("out cap: dropped_keys counts the cut, why output",
	      nk > 2 && nk < 41 && strstr(b, t) &&
	      strstr(b, "\"complete\":false,\"why\":\"output\""));
out:
	xr_lim.out = out0;
	free(b);
	xr_index_free(ix);
}

/* #192: a prompt that is wholly harness text (<task-notification>,
** <system-reminder>) is auto and carries its <summary>, else its <event>,
** made as a title is; the title stays; JSON adds "auto"/"summary" only then */
/* a queued_command attachment: att inside the attachment, top beside it */
#define QC(t, att, top) "{\"type\":\"attachment\",\"attachment\":{\"type\":" \
	"\"queued_command\",\"prompt\":\"" t "\"" att "}" top "}"
#define TN(b) "<task-notification>\\n<task-id>b1</task-id>\\n" b \
              "\\n</task-notification>"

static void
t_auto(void)
{
	struct xr_chapters c, c1;
	struct xr_answer a;
	struct xr_entries e;
	struct xr_index *ix = xr_index_new();
	struct xr_sent *s = xr_sent_new();
	char big[600], want[200], *b = NULL, *d;
	size_t bl = 0;
	FILE *f;

	memset(want, 'x', 130);
	want[130] = '\0';
	snprintf(big, sizeof big, O(TN("<summary>%s</summary>")), want);
	begin();
	line(O(TN("<status>completed</status>\\n<summary>Build finished:  3 "
	          "passed</summary>")));
	line(A("x"));
	line(O(TN("<event>[monitor] CI went green</event>")));
	line(A("x"));
	line(O(TN("<summary> \\t </summary>\\n<event>only the event</event>")));
	line(A("x"));
	line(O(TN("<status>killed</status>")));
	line(A("x"));
	line(U("why did this fail?\\n" TN("<summary>quoted</summary>")));
	line(A("x"));
	line(O(TN("<summary>s</summary>") "\\nplease retry"));
	line(A("x"));
	line(O(TN("<summary>\\u001b[31mred\\u0007\\u0000 \\u202eevil\\tx\\ny"
	          "</summary>")));
	line(A("x"));
	line(big);
	line(A("x"));
	line("{\"type\":\"user\",\"origin\":{\"kind\":\"task-notification\"},"
	     "\"message\":{\"content\":[{\"type\":\"text\","
	     "\"text\":\"" TN("<summary>from an array</summary>") "\"}]}}");
	line(A("x"));
	line(O(TN("<summary>with a reminder</summary>")
	       "\\n<system-reminder>r</system-reminder>\\n"));
	line(A("x"));
	line(O("<task-notification><summary>unclosed</summary>"));
	line(A("x"));
	line(U("a real prompt"));
	line(O(TN("<summary>rides in the prompt's lead</summary>")));
	line(A("x"));
	line(O(" <system-reminder>r</system-reminder>\\n"));
	line(A("x"));
	line(O(TN("<status>killed</status>") TN("<summary>second</summary>")));
	line(A("x"));
	/* QA 1.58.0 LOW-V5: the shape alone, typed: no origin, no auto */
	line(U(TN("<summary>Background job done</summary>")));
	line(A("x"));
	line(U("<system-reminder>anything I type</system-reminder>"));
	line(A("x"));
	line("{\"type\":\"user\",\"origin\":{\"kind\":\"user\"},\"message\":"
	     "{\"content\":\"" TN("<summary>other kind</summary>") "\"}}");
	line(A("x"));
	line("{\"type\":\"user\",\"origin\":\"task-notification\",\"message\":"
	     "{\"content\":\"" TN("<summary>a string origin</summary>") "\"}}");
	line(A("x"));
	/* a queued_command carries its mark in the attachment: commandMode
	** (older versions: only that), its own origin; a typed one "prompt" */
	line(QC(TN("<summary>mode only</summary>"),
	        ",\"commandMode\":\"task-notification\"", ""));
	line(A("x"));
	line(QC(TN("<summary>its origin</summary>"),
	        ",\"origin\":{\"kind\":\"task-notification\"}", ""));
	line(A("x"));
	line(QC(TN("<summary>queued typed</summary>"),
	        ",\"commandMode\":\"prompt\",\"origin\":{\"kind\":\"human\"}",
	        ""));
	line(A("x"));
	line(QC(TN("<summary>top origin</summary>"), "",
	        ",\"origin\":{\"kind\":\"task-notification\"}"));
	line(A("x"));
	end(&c);
	CHECK("auto: 22 chapters", c.n == 22);
	if (c.n != 22)
	{
		xr_chapters_free(&c);
		goto out;
	}
	CHECK("auto: a notification with a summary: auto, the summary made as "
	      "a title, the title and kind unchanged",
	      xr_chapter_at(&c, 0)->harness &&
	      !strcmp(xr_chapter_at(&c, 0)->summary, "Build finished: 3 passed") &&
	      !strcmp(xr_chapter_at(&c, 0)->title, "<task-notification>") &&
	      !strcmp(xr_chapter_at(&c, 0)->kind, "prompt"));
	CHECK("auto: an event only: the event",
	      xr_chapter_at(&c, 1)->harness &&
	      !strcmp(xr_chapter_at(&c, 1)->summary, "[monitor] CI went green"));
	CHECK("auto: a blank summary falls to the event",
	      xr_chapter_at(&c, 2)->harness &&
	      !strcmp(xr_chapter_at(&c, 2)->summary, "only the event"));
	CHECK("auto: neither: auto, no summary",
	      xr_chapter_at(&c, 3)->harness && !xr_chapter_at(&c, 3)->summary[0]);
	CHECK("auto: a user prompt quoting a notification is not auto",
	      !xr_chapter_at(&c, 4)->harness &&
	      !strcmp(xr_chapter_at(&c, 4)->title, "why did this fail?") &&
	      !xr_chapter_at(&c, 4)->summary[0]);
	CHECK("auto: a notification followed by user text is not auto",
	      !xr_chapter_at(&c, 5)->harness);
	CHECK("auto: a hostile summary: whitespace collapsed, NUL to U+FFFD, "
	      "as a title",
	      xr_chapter_at(&c, 6)->harness &&
	      !strcmp(xr_chapter_at(&c, 6)->summary,
	              "\x1b[31mred\x07\xef\xbf\xbd \xe2\x80\xae" "evil x y"));
	want[XR_TITLE_MAX] = '\0';
	CHECK("auto: a summary over 120 scalars is cut at 120",
	      xr_chapter_at(&c, 7)->harness &&
	      !strcmp(xr_chapter_at(&c, 7)->summary, want));
	CHECK("auto: a content array's text block",
	      xr_chapter_at(&c, 8)->harness &&
	      !strcmp(xr_chapter_at(&c, 8)->summary, "from an array"));
	CHECK("auto: a notification and a system-reminder are harness text",
	      xr_chapter_at(&c, 9)->harness &&
	      !strcmp(xr_chapter_at(&c, 9)->summary, "with a reminder"));
	CHECK("auto: an unclosed notification is not auto",
	      !xr_chapter_at(&c, 10)->harness);
	CHECK("auto: a notification in a prompt's lead leaves it the prompt's",
	      !xr_chapter_at(&c, 11)->harness &&
	      !strcmp(xr_chapter_at(&c, 11)->title, "a real prompt"));
	CHECK("auto: a system-reminder alone (not isMeta): auto, no summary",
	      xr_chapter_at(&c, 12)->harness && !xr_chapter_at(&c, 12)->summary[0]);
	CHECK("auto: only the first notification's summary or event counts",
	      xr_chapter_at(&c, 13)->harness && !xr_chapter_at(&c, 13)->summary[0]);
	CHECK("auto (LOW-V5): a typed notification (no origin) is a plain "
	      "prompt, its title kept, no summary",
	      !xr_chapter_at(&c, 14)->harness &&
	      !xr_chapter_at(&c, 14)->summary[0] &&
	      !strcmp(xr_chapter_at(&c, 14)->title, "<task-notification>"));
	CHECK("auto (LOW-V5): a typed system-reminder is a plain prompt",
	      !xr_chapter_at(&c, 15)->harness);
	CHECK("auto (LOW-V5): an origin of another kind, or not an object: "
	      "plain", !xr_chapter_at(&c, 16)->harness &&
	      !xr_chapter_at(&c, 17)->harness &&
	      !xr_chapter_at(&c, 17)->summary[0]);
	CHECK("auto (LOW-V5 r2): a queued notification with commandMode "
	      "task-notification and no origin is auto, its summary",
	      xr_chapter_at(&c, 18)->harness &&
	      !strcmp(xr_chapter_at(&c, 18)->summary, "mode only"));
	CHECK("auto (LOW-V5 r2): a queued notification with attachment.origin "
	      "task-notification is auto",
	      xr_chapter_at(&c, 19)->harness &&
	      !strcmp(xr_chapter_at(&c, 19)->summary, "its origin"));
	CHECK("auto (LOW-V5 r2): a queued prompt (commandMode prompt) in the "
	      "shape is plain", !xr_chapter_at(&c, 20)->harness &&
	      !xr_chapter_at(&c, 20)->summary[0]);
	CHECK("auto (LOW-V5 r2): a top-level origin on an attachment record "
	      "alone is plain", !xr_chapter_at(&c, 21)->harness);

	/* the snapshot row, the --chapter head and a --follow chapter line */
	memset(&a, 0, sizeof a);
	a.session = a.session_id = "s";
	a.corpus = "claude";
	a.project = a.project_label = "";
	a.available = a.complete = 1;
	a.lines = -1;
	a.ch = &c;
	if ((f = open_memstream(&b, &bl)))
	{
		CHECK("auto: printed", xr_print(f, &a) == 0);
		fclose(f);
	}
	CHECK("auto: the row carries auto and the summary after error",
	      b && strstr(b, "\"title\":\"<task-notification>\",\"kind\":"
	                  "\"prompt\",\"partial\":false,\"error\":false,"
	                  "\"auto\":true,\"summary\":\"Build finished: 3 "
	                  "passed\",\"response\":\"x\""));
	CHECK("auto: no summary key when there is none",
	      b && strstr(b, "\"error\":false,\"auto\":true,\"response\":"));
	CHECK("auto: a chapter that is not auto prints neither key",
	      b && strstr(b, "\"title\":\"why did this fail?\",\"kind\":"
	                  "\"prompt\",\"partial\":false,\"error\":false,"
	                  "\"response\":"));
	CHECK("auto: the hostile summary is quoted as a title (no raw ESC, "
	      "BEL or U+202E)",
	      b && strstr(b, "\"summary\":\"\\u001b[31mred\\u0007\xef\xbf\xbd "
	                  "\\u202eevil x y\"") && !strchr(b, 0x1b) &&
	      !strchr(b, 0x07) && !strstr(b, "\xe2\x80\xae"));
	free(b);
	b = NULL;
	memset(&e, 0, sizeof e);
	if ((f = open_memstream(&b, &bl)))
	{
		CHECK("auto: --chapter head printed",
		      xr_chapter_print(f, "s", "i", xr_chapter_at(&c, 1), &e) == 0);
		fclose(f);
	}
	CHECK("auto: --chapter's head carries them after kind",
	      b && strstr(b, "\"kind\":\"prompt\",\"auto\":true,\"summary\":"
	                  "\"[monitor] CI went green\",\"entries\":["));
	free(b);
	b = NULL;
	if ((f = open_memstream(&b, &bl)))
	{
		xr_chapter_print(f, "s", "i", xr_chapter_at(&c, 4), &e);
		fclose(f);
	}
	CHECK("auto: --chapter's head of a prompt has neither",
	      b && strstr(b, "\"kind\":\"prompt\",\"entries\":[") &&
	      !strstr(b, "\"auto\""));
	free(b);
	if (ix && s)
	{
		/* the first four as the snapshot, then all: delta lines */
		c1 = c;
		c1.n = c1.total = 4;
		a.ch = &c1;
		free(follow_cut_out(ix, s, &a, 1));
		a.ch = &c;
		d = follow_cut_out(ix, s, &a, 0);
		CHECK("auto: a --follow chapter line carries them",
		      d && strstr(d, "{\"schema\":1,\"chapter\":") &&
		      strstr(d, "\"auto\":true,\"summary\":\"from an array\","
		             "\"response\":\"x\""));
		free(d);
	}
	xr_chapters_free(&c);
out:
	xr_index_free(ix);
	xr_sent_free(s);
}

/* #222: a queued prompt with pasted images: "prompt" is a list of text and
** image blocks, read as a user record's content array (the same auto rule) */
#define QL(l, att) "{\"type\":\"attachment\",\"attachment\":{\"type\":" \
	"\"queued_command\",\"prompt\":[" l "]" att "}}"
#define QT(t) "{\"type\":\"text\",\"text\":\"" t "\"}"
#define QI "{\"type\":\"image\",\"source\":{\"type\":\"base64\"," \
	"\"media_type\":\"image/png\",\"data\":\"AAAA\"}}"
#define QH ",\"commandMode\":\"prompt\",\"origin\":{\"kind\":\"human\"}"

static void
t_queued_list(void)
{
	struct xr_chapters c;

	begin();
	line(QL(QI, QH));	/* an image first: a partial chapter */
	line(A("x"));
	line(QL(QT("look at this") "," QI "," QI, QH));
	line(U("and this"));	/* rides: the images keep the prompt's lead */
	line(A("x"));
	line(QL(QI "," QT("one") "," QT("two"), QH));
	line(A("x"));
	line(QL("", QH));
	line(QL(QT(" ") "," QT(""), QH));
	line(A("x"));
	line(QL(QT(TN("<summary>listed</summary>")),
	        ",\"commandMode\":\"task-notification\""));
	line(A("x"));
	line(QL(QT(TN("<summary>typed</summary>")) "," QI, QH));
	line(A("x"));
	end(&c);
	CHECK("queued list: 5 chapters", c.n == 5);
	if (c.n != 5)
	{
		xr_chapters_free(&c);
		return;
	}
	CHECK("queued list: an image alone opens a partial chapter",
	      xr_chapter_at(&c, 0)->partial && !xr_chapter_at(&c, 0)->title[0]);
	CHECK("queued list: its text is the title, its images ride (the next "
	      "prompt joins it)",
	      !strcmp(xr_chapter_at(&c, 1)->title, "look at this") &&
	      !xr_chapter_at(&c, 1)->partial && !xr_chapter_at(&c, 1)->harness);
	CHECK("queued list: an image first, then text blocks: the text is "
	      "the title (the first line of the joined text)",
	      !strcmp(xr_chapter_at(&c, 2)->title, "one"));
	CHECK("queued list: an empty or blank list makes nothing; "
	      "commandMode task-notification and harness text: auto",
	      xr_chapter_at(&c, 3)->harness &&
	      !strcmp(xr_chapter_at(&c, 3)->summary, "listed"));
	CHECK("queued list: commandMode prompt is never auto",
	      !xr_chapter_at(&c, 4)->harness &&
	      !strcmp(xr_chapter_at(&c, 4)->title, "<task-notification>"));
	xr_chapters_free(&c);
}

/* #192 round 2: summaries are held out of line, at most XR_SUMMARIES bytes
** of them; past that the oldest give theirs up, and the ring's drops give
** the room back (ASan: nothing leaks or is freed twice) */
static void
t_auto_cap(void)
{
	struct xr_chapters c;
	char l[1200], s[500];
	size_t k, per, fit;

	for (k = 0; k < 120; k++)
		memcpy(s + 4 * k, "\xf0\x9f\x98\x80", 4);
	s[480] = '\0';
	per = 481;
	fit = XR_SUMMARIES / per;
	snprintf(l, sizeof l, O(TN("<summary>%s</summary>")), s);
	begin();
	for (k = 0; k < fit + 10; k++)
	{
		line(l);
		line(A("x"));
	}
	end(&c);
	CHECK("auto cap: the newest auto chapters keep a 480-byte summary",
	      c.n == fit + 10 && !strcmp(xr_chapter_at(&c, 10)->summary, s) &&
	      !strcmp(xr_chapter_at(&c, fit + 9)->summary, s));
	CHECK("auto cap: past XR_SUMMARIES the oldest are auto with none",
	      xr_chapter_at(&c, 9)->harness && !xr_chapter_at(&c, 9)->summary[0]
	      && !xr_chapter_at(&c, 0)->summary[0] &&
	      c.sumheld == fit * per && c.sumheld <= XR_SUMMARIES);
	xr_chapters_free(&c);
	begin();
	for (k = 0; k < fit + 10; k++)
	{
		line(l);
		line(A("x"));
	}
	for (k = 0; k < XR_CHAPTERS; k++)
	{
		line(U("p"));
		line(A("x"));
	}
	line(l);
	end(&c);
	CHECK("auto cap: the ring's drops free their summaries' room",
	      c.n == XR_CHAPTERS && c.sumheld == per &&
	      !strcmp(xr_chapter_at(&c, XR_CHAPTERS - 1)->summary, s) &&
	      !xr_chapter_at(&c, 0)->harness && !xr_chapter_at(&c, 0)->summary[0]);
	xr_chapters_free(&c);
}

/* ---- Codex (7.4, K9) ---------------------------------------------------- */

struct cxkeys
{
	char b[4096];
	size_t d;
};

static void
key_hit(void *ctx, const struct xr_hit *h)
{
	struct cxkeys *k = ctx;
	size_t n = strlen(k->b);

	if (h->title)
		k->d++;
	snprintf(k->b + n, sizeof k->b - n, "%s|", h->sp->key);
}

#define CXI(p) "{\"timestamp\":\"2026-11-10T10:00:00.000Z\",\"type\":" \
               "\"response_item\",\"payload\":" p "}"

/* the decoder: user turns are chapters (Codex's own parts left out), tool
** fields and assistant text mentions; developer, reasoning, events and
** unknown types nothing; never a definition */
static void
t_codex(void)
{
	struct cxkeys k = { "", 0 };
	struct xr_sink sk = { key_hit, &k };
	struct xr_chapters c;

	begin();
	xr_claude_codex(D);
	xr_claude_refs(D, &sk, 1, NULL, NULL);
	line("{\"timestamp\":\"2026-11-10T10:00:00.000Z\",\"type\":"
	     "\"session_meta\",\"payload\":{\"id\":\"x\",\"cwd\":\"/w\"}}");
	line(CXI("{\"type\":\"message\",\"role\":\"developer\",\"content\":"
	         "[{\"type\":\"input_text\",\"text\":\"see devonly.c\"}]}"));
	line(CXI("{\"type\":\"message\",\"role\":\"user\",\"content\":["
	         "{\"type\":\"input_text\",\"text\":\"# AGENTS.md instructions "
	         "for /w\\n<INSTRUCTIONS>agents.c</INSTRUCTIONS>\"},"
	         "{\"type\":\"input_text\",\"text\":\"<environment_context>"
	         "<cwd>/w</cwd></environment_context>\"}]}"));
	line(CXI("{\"type\":\"message\",\"role\":\"user\",\"content\":["
	         "{\"type\":\"input_text\",\"text\":\"<image name=[Image #1]>\"},"
	         "{\"type\":\"input_image\",\"image_url\":\"data:x\"},"
	         "{\"type\":\"input_text\",\"text\":\"</image>\"},"
	         "{\"type\":\"input_text\",\"text\":\"fix src/main.c \"},"
	         "{\"type\":\"input_text\",\"text\":\"please\"}]}"));
	line("{\"type\":\"event_msg\",\"payload\":{\"type\":\"user_message\","
	     "\"message\":\"fix src/main.c please\"}}");
	line(CXI("{\"type\":\"reasoning\",\"summary\":[{\"type\":"
	         "\"summary_text\",\"text\":\"src/reason.c:1\"}]}"));
	line(CXI("{\"type\":\"function_call\",\"name\":\"exec_command\","
	         "\"arguments\":\"{\\\"cmd\\\":\\\"cat src/args.c:3\\\"}\"}"));
	line(CXI("{\"type\":\"function_call_output\",\"output\":"
	         "\"src/out.c:9: warning\"}"));
	line(CXI("{\"type\":\"custom_tool_call\",\"name\":\"exec\",\"input\":"
	         "\"sed -n 1p src/custom.c:4\"}"));
	line(CXI("{\"type\":\"custom_tool_call_output\",\"output\":[{\"type\":"
	         "\"input_text\",\"text\":\"src/arr.c:2\"}]}"));
	line(CXI("{\"type\":\"message\",\"role\":\"assistant\",\"content\":["
	         "{\"type\":\"output_text\",\"text\":\"done in src/util.c\"}]}"));
	line(CXI("{\"type\":\"some_new_item\",\"text\":\"src/unknown.c:1\"}"));
	line("{\"type\":\"world_state\",\"payload\":{\"text\":\"src/ws.c:1\"}}");
	line("{\"type\":\"compacted\",\"payload\":{\"message\":\"summary of "
	     "src/comp.c\"}}");
	line("not json src/bad.c");
	line(CXI("{\"type\":\"message\",\"role\":\"user\",\"content\":["
	         "{\"type\":\"input_text\",\"text\":\"second turn\"}]}"));
	CHECK("codex: the session's cwd", !strcmp(xr_claude_cwd(D), "/w"));
	end(&c);
	CHECK("codex: chapters are the typed turns and the compaction",
	      c.n == 3 && !strcmp(xr_chapter_at(&c, 0)->title,
	                          "fix src/main.c please") &&
	      !strcmp(xr_chapter_at(&c, 1)->kind, "compact") &&
	      !strcmp(xr_chapter_at(&c, 2)->title, "second turn"));
	CHECK("codex: a chapter's time is its line's",
	      c.n && xr_chapter_at(&c, 0)->at == 1794304800);
	CHECK("codex: tool fields, outputs and assistant text mention",
	      strstr(k.b, "main.c") && strstr(k.b, "args.c") &&
	      strstr(k.b, "out.c") && strstr(k.b, "custom.c") &&
	      strstr(k.b, "arr.c") && strstr(k.b, "util.c") &&
	      strstr(k.b, "comp.c"));
	CHECK("codex: Codex's own parts, developer text, reasoning, events, "
	      "unknown and bad lines give no ref",
	      !strstr(k.b, "agents.c") && !strstr(k.b, "devonly.c") &&
	      !strstr(k.b, "reason.c") && !strstr(k.b, "unknown.c") &&
	      !strstr(k.b, "ws.c") && !strstr(k.b, "bad.c"));
	CHECK("codex: the user turn once (its event_msg twin is not read)",
	      strstr(k.b, "main.c") && !strstr(strstr(k.b, "main.c") + 1,
	                                       "main.c"));
	CHECK("codex: mentions only, never a definition", k.d == 0);
	xr_chapters_free(&c);
}

/* ---- #296: Focus view's response and tool line per chapter ----------------- */

#define RTU(id, name, in) "{\"type\":\"assistant\",\"message\":{\"content\":[" \
	"{\"type\":\"tool_use\",\"id\":\"" id "\",\"name\":\"" name "\"," \
	"\"input\":" in "}]}}"
#define RTR(id, top) "{\"type\":\"user\"" top ",\"message\":{\"content\":[" \
	"{\"type\":\"tool_result\",\"tool_use_id\":\"" id "\"," \
	"\"content\":\"ok\"}]}}"
#define RSIDE(t) "{\"type\":\"assistant\",\"isSidechain\":true,\"agentId\":" \
	"\"a1\",\"message\":{\"content\":[{\"type\":\"text\",\"text\":\"" t "\"}]}}"

static const char *
resp_of(const struct xr_chapters *c, size_t i)
{
	const struct xr_chapter *x = xr_chapter_at(c, i);

	return x && x->response ? x->response : "";
}

static const char *
tools_of(const struct xr_chapters *c, size_t i)
{
	const struct xr_chapter *x = xr_chapter_at(c, i);

	return x && x->tools ? x->tools : "";
}

static void
t_responses(void)
{
	struct xr_chapters c;
	char big[2600], l[2700];
	uint64_t aoff = 0;
	size_t k;
	int ok;

	big[0] = 'a';
	for (k = 0; k < 600; k++)
		memcpy(big + 1 + 4 * k, "\xf0\x9f\x98\x80", 4);
	big[2401] = '\0';
	snprintf(l, sizeof l, A("%s"), big);
	begin();
	line(U("no tools"));
	aoff = OFF;
	line(A("  the answer\\n"));					/* 0 */
	line(U("tools then text"));
	line(RTU("b1", "Bash", "{\"command\":\"make\"}"));
	line(RTR("b1", ""));
	line(A("after tools"));					/* 1 */
	line(U("text tool text"));
	line(A("first"));
	line(RTU("b2", "Bash", "{}"));
	line(RTR("b2", ""));
	line(A("second"));					/* 2 */
	line(U("sidechain"));
	line(A("main says"));
	line(RSIDE("a subagent says"));				/* 3 */
	line(U("thinking"));
	line("{\"type\":\"assistant\",\"message\":{\"content\":[{\"type\":"
	     "\"text\",\"text\":\"shown\"},{\"type\":\"thinking\",\"thinking\":"
	     "\"hidden\"}]}}");					/* 4 */
	line(U("long"));
	line(l);						/* 5 */
	line(U("edits"));
	line(RTU("e1", "Edit", "{\"file_path\":\"/p/a.c\",\"old_string\":"
	        "\"a\\nb\",\"new_string\":\"c\"}"));
	line(RTR("e1", ",\"toolUseResult\":{\"structuredPatch\":[{\"oldStart\":1,"
	        "\"lines\":[\" a\",\"-b\",\"+c\",\"+d\",\"+e\"]},{\"lines\":"
	        "[\"-f\"]}]}"));
	line(RTU("e2", "Edit", "{\"file_path\":\"/p/a.c\",\"old_string\":"
	        "\"x\\ny\\nz\\n\",\"new_string\":\"w\"}"));
	line(RTR("e2", ",\"toolUseResult\":{\"structuredPatch\":[]}"));
	line(RTU("e3", "Edit", "{\"file_path\":\"/p/b.c\",\"old_string\":\"q\","
	        "\"new_string\":\"r\"}"));
	line("{\"type\":\"user\",\"message\":{\"content\":[{\"type\":"
	     "\"tool_result\",\"tool_use_id\":\"e3\",\"is_error\":true,"
	     "\"content\":\"not found\"}]}}");
	line(RTU("w1", "Write", "{\"file_path\":\"/p/n.c\",\"content\":"
	        "\"1\\n2\\n3\"}"));
	line(RTR("w1", ""));
	line(RTU("m1", "MultiEdit", "{\"file_path\":\"/p/b.c\",\"edits\":[{"
	        "\"old_string\":\"k\",\"new_string\":\"k1\\nk2\"},{\"old_string\":"
	        "\"m\\nn\",\"new_string\":\"o\"}]}"));
	line(RTR("m1", ""));
	line(RTU("m2", "MultiEdit", "{\"file_path\":\"/p/b.c\",\"edits\":[{"
	        "\"old_string\":\"s\",\"new_string\":\"t\"}]}"));
	line(RTR("m2", ""));
	line(A("edited"));					/* 6 */
	line(U("names"));
	{
		static const char *const nm[] = { "R", "R", "R", "G", "G", "H",
		                                   "I", "J", "K", "L", "M", "L" };
		char t[200];

		for (k = 0; k < sizeof nm / sizeof *nm; k++)
		{
			snprintf(t, sizeof t, "{\"type\":\"assistant\",\"message\":{"
			         "\"content\":[{\"type\":\"tool_use\",\"id\":\"n%zu\","
			         "\"name\":\"%s\",\"input\":{}}]}}", k, nm[k]);
			line(t);
		}
	}
	line(A("named"));					/* 7 */
	line(U("running"));
	line(A("starting"));
	line(RTU("d1", "Bash", "{}"));				/* 8 */
	end(&c);
	CHECK("responses: 9 chapters", c.n == 9);
	if (c.n != 9)
	{
		xr_chapters_free(&c);
		return;
	}
	CHECK("responses: no tools: the last text, trimmed, its record's offset",
	      !strcmp(resp_of(&c, 0), "the answer") &&
	      xr_chapter_at(&c, 0)->responded &&
	      xr_chapter_at(&c, 0)->response_offset == aoff &&
	      !xr_chapter_at(&c, 0)->tools);
	CHECK("responses: tools then text: the text, one tool line",
	      !strcmp(resp_of(&c, 1), "after tools") &&
	      !strcmp(tools_of(&c, 1), "Bash 1"));
	CHECK("responses: text, tool, text: the last text wins",
	      !strcmp(resp_of(&c, 2), "second"));
	CHECK("responses: sidechain text is never the response",
	      !strcmp(resp_of(&c, 3), "main says") && !xr_chapter_at(&c, 3)->tools);
	CHECK("responses: thinking is never the response",
	      !strcmp(resp_of(&c, 4), "shown"));
	/* #451: head 1024 back to a character (1021), "\n…\n", tail 1024 from
	** one (big + 1377); the 89 emoji between are cut */
	ok = strlen(resp_of(&c, 5)) == 1021 + 5 + 1024 &&
	     xr_chapter_at(&c, 5)->response_cut == 89 &&
	     !strncmp(resp_of(&c, 5), big, 1021) &&
	     !strncmp(resp_of(&c, 5) + 1021, "\n\xe2\x80\xa6\n", 5) &&
	     !strcmp(resp_of(&c, 5) + 1026, big + 1377);
	CHECK("responses: over 2048 bytes, the first and last 1 KB cut on a "
	      "character, a \"\\n…\\n\" between, cut 89", ok);
	CHECK("responses: an uncut one has no cut", !xr_chapter_at(&c, 0)->response_cut);
	CHECK("responses: diffstat from structuredPatch (+3 -2), else the input "
	      "(+1 -3; an empty patch is no patch); a failed edit no file; Write "
	      "from content; MultiEdit from each edit",
	      !strcmp(tools_of(&c, 6), "Edit 3 (1 file, +4 -5), MultiEdit 2 "
	              "(1 file, +4 -4), Write 1 (1 file, +3 -0)"));
	CHECK("responses: the tool line: most used first, ties first used, 6 "
	      "then +N more", !strcmp(tools_of(&c, 7), "R 3, G 2, L 2, H 1, I 1, "
	                              "J 1, +2 more"));
	CHECK("responses: a turn still running has none (its tools do)",
	      !xr_chapter_at(&c, 8)->response && !xr_chapter_at(&c, 8)->responded &&
	      !strcmp(tools_of(&c, 8), "Bash 1"));
	xr_chapters_free(&c);

	/* past XR_RESPONSES held, the oldest give theirs up, offset kept */
	memset(big, 'r', 2000);
	big[2000] = '\0';
	snprintf(l, sizeof l, A("%s"), big);
	begin();
	for (k = 0; k < XR_RESPONSES / 2001 + 10; k++)
	{
		line(U("p"));
		line(l);
	}
	end(&c);
	CHECK("responses: past XR_RESPONSES the oldest give theirs up, their "
	      "offset stays", c.n == XR_RESPONSES / 2001 + 10 &&
	      c.resheld <= XR_RESPONSES && !xr_chapter_at(&c, 9)->response &&
	      xr_chapter_at(&c, 9)->responded && xr_chapter_at(&c, 10)->response &&
	      !strcmp(resp_of(&c, c.n - 1), big));
	xr_chapters_free(&c);
	begin();
	for (k = 0; k < XR_RESPONSES / 2001 + XR_CHAPTERS; k++)
	{
		line(U("p"));
		line(l);
	}
	end(&c);
	CHECK("responses: the ring's drops give their room back",
	      c.n == XR_CHAPTERS && c.resheld == (XR_RESPONSES / 2001) * 2001);
	xr_chapters_free(&c);
}

/* #891: a read's result packed and unpacked prints as the read did; a
** wrong key, a cut or flipped byte unpack as none */
static char *
xres_print(struct xr_chapters *c, struct xr_index *ix, size_t *bl)
{
	struct xr_answer a;
	char *b = NULL;
	FILE *f;

	memset(&a, 0, sizeof a);
	a.session = a.session_id = "s";
	a.corpus = "claude";
	a.project = a.project_label = "";
	a.available = a.complete = 1;
	a.lines = -1;
	a.ch = c;
	a.refs = ix;
	if (!(f = open_memstream(&b, bl)) || xr_print(f, &a) != 0 ||
	    fclose(f) != 0)
	{
		free(b);
		return NULL;
	}
	return b;
}

static void
t_result_pack(void)
{
	struct xr_index *ix = xr_index_new(), *ix2 = xr_index_new();
	struct xr_sink k;
	struct xr_chapters c, c2;
	char l[1200], lab[64], *p = NULL, *a = NULL, *b = NULL;
	size_t i, n = 0, al = 0, bl = 0;
	int capped = 0;

	memset(&c2, 0, sizeof c2);
	if (!ix || !ix2)
		goto out;
	begin();
	xr_index_sink(ix, &k);
	xr_claude_refs(D, &k, 0xabc, NULL, NULL);
	for (i = 0; i < 30; i++)
	{
		snprintf(l, sizeof l, "{\"type\":\"user\",\"message\":{\"content\":"
		         "\"see #%zu and src/f%zu.c, https://x.io/p/%zu\"}}", i + 101,
		         i, i);
		line(l);
		line(RTU("b", "Bash", "{\"command\":\"git log\"}"));
		line(RTR("b", "ok"));
		snprintf(l, sizeof l, A("answer %zu, `make` and **Bold Term**"), i);
		line(l);
	}
	end(&c);
	a = xres_print(&c, ix, &al);
	{
		FILE *f = open_memstream(&p, &n);

		CHECK("result pack: packed", f && xr_result_write(f, "key1", 1,
		      "/w/d", &c, ix) == 0 && fclose(f) == 0 && p && a);
	}
	if (!p || !a)
		goto out;
	CHECK("result pack: unpacked under its key, the same answer",
	      xr_result_unpack(p, n, "key1", &capped, lab, sizeof lab, &c2,
	                       ix2) == 0 && capped == 1 && !strcmp(lab, "/w/d") &&
	      (b = xres_print(&c2, ix2, &bl)) && bl == al && !memcmp(a, b, al));
	xr_chapters_free(&c2);
	xr_index_free(ix2);
	ix2 = xr_index_new();
	CHECK("result pack: another key is none",
	      ix2 && xr_result_unpack(p, n, "key2", &capped, lab, sizeof lab,
	                              &c2, ix2) == -1 && c2.n == 0);
	xr_index_free(ix2);
	ix2 = xr_index_new();
	CHECK("result pack: a cut one is none",
	      ix2 && xr_result_unpack(p, n - 5, "key1", &capped, lab,
	                              sizeof lab, &c2, ix2) == -1);
	xr_index_free(ix2);
	ix2 = xr_index_new();
	p[n - 2] ^= 1;
	CHECK("result pack: a bad end is none",
	      ix2 && xr_result_unpack(p, n, "key1", &capped, lab, sizeof lab,
	                              &c2, ix2) == -1);
	xr_chapters_free(&c);
out:
	free(p);
	free(a);
	free(b);
	xr_index_free(ix);
	xr_index_free(ix2);
}

/* #896: a decode saved mid-way and resumed: the rest decoded on both gives
** the same answer, tasks and schedules; every cut of the file is none */
static void
t_dec_pack(void)
{
	struct xr_index *ix = xr_index_new(), *ix2 = xr_index_new();
	struct xr_tasks *tk = xr_tasks_new(), *tk2 = NULL;
	struct xr_scheds *sc = xr_scheds_new(), *sc2 = NULL;
	struct xr_claude *d0, *d2 = NULL;
	struct xr_sink k;
	struct xr_chapters c, c2;
	char l[1200], *p = NULL, *a = NULL, *b = NULL, *ta = NULL, *tb = NULL;
	uint64_t pre[XR_DEC_PRE] = { 1, 2, 3, 4, 5 }, pre2[XR_DEC_PRE];
	size_t i, n = 0, al = 0, bl = 0, tal = 0, tbl = 0, cut, ok;
	FILE *f;

	if (!ix || !ix2 || !tk || !sc)
		goto out;
	begin();
	xr_index_sink(ix, &k);
	xr_claude_refs(D, &k, 0xabc, NULL, NULL);
	xr_claude_tasks(D, tk, 0xabc);
	xr_claude_scheds(D, sc, 0xabc);
	for (i = 0; i < 12; i++)
	{
		snprintf(l, sizeof l, U("see #%zu and src/f%zu.c"), i + 101, i);
		line(l);
		line(RTU("b", "Bash", "{\"command\":\"git log\"}"));
		line(RTR("b", "ok"));
		snprintf(l, sizeof l, A("answer %zu, `make`"), i);
		line(l);
	}
	line(RTU("td", "TodoWrite", "{\"todos\":[{\"content\":\"one\",\"status\":"
	         "\"pending\",\"activeForm\":\"doing one\"}]}"));
	line(RTU("open1", "Read", "{\"file_path\":\"/w/x.c\"}"));	/* open */
	f = open_memstream(&p, &n);
	CHECK("dec pack: packed", f && xr_dec_write(f, "k", pre, D, ix, tk,
	                                             sc) == 0 && fclose(f) == 0 &&
	      p);
	if (!p)
	{
		end(&c);
		xr_chapters_free(&c);
		goto out;
	}
	CHECK("dec pack: unpacked, all of it taken",
	      xr_dec_unpack(p, n, "k", pre2, &d2, ix2, &tk2, &sc2) == n &&
	      d2 && tk2 && sc2 && !memcmp(pre, pre2, sizeof pre));
	{
		struct xr_index *x3 = xr_index_new();
		struct xr_tasks *t3;
		struct xr_scheds *s3;

		CHECK("dec pack: another key is none",
		      x3 && xr_dec_unpack(p, n, "k2", pre2, &d0, x3, &t3, &s3) == 0 &&
		      !d0);
		xr_index_free(x3);
	}
	for (cut = 8, ok = 1; cut < n && ok; cut += cut < 4096 ? 1 : 997)
	{
		struct xr_index *x3 = xr_index_new();
		struct xr_tasks *t3;
		struct xr_scheds *s3;
		struct xr_claude *e3;

		ok = x3 && xr_dec_unpack(p, cut, "k", pre2, &e3, x3, &t3, &s3) == 0 &&
		     !e3 && !t3 && !s3;
		xr_index_free(x3);
	}
	CHECK("dec pack: every cut is none", ok);
	if (!d2 || !tk2 || !sc2)
	{
		end(&c);
		xr_chapters_free(&c);
		goto out;
	}
	/* the rest on both: the resumed one's sinks attached again */
	d0 = D;
	xr_index_sink(ix2, &k);
	xr_claude_refs(d2, &k, 0xabc, NULL, NULL);
	xr_claude_tasks(d2, tk2, 0xabc);
	xr_claude_scheds(d2, sc2, 0xabc);
	for (i = 0; i < 2; i++)
	{
		uint64_t o = OFF;

		D = i ? d2 : d0;
		OFF = o;
		line(RTR("open1", "x"));
		line(U("after #777 in src/later.c"));
		line(RTU("td2", "TodoWrite", "{\"todos\":[{\"content\":\"one\","
		         "\"status\":\"completed\",\"activeForm\":\"doing one\"}]}"));
		line(A("the end of it"));
		if (!i)
			OFF = o;
	}
	D = d0;
	end(&c);
	D = d2;
	end(&c2);
	a = xres_print(&c, ix, &al);
	b = xres_print(&c2, ix2, &bl);
	CHECK("dec pack: the resumed decode's answer is the whole one's",
	      a && b && al == bl && !memcmp(a, b, al) && al > 1000);
	f = open_memstream(&ta, &tal);
	if (f)
	{
		xr_tasks_print(f, tk, "s", "id", 0, "", "tasks");
		fclose(f);
	}
	f = open_memstream(&tb, &tbl);
	if (f)
	{
		xr_tasks_print(f, tk2, "s", "id", 0, "", "tasks");
		fclose(f);
	}
	CHECK("dec pack: the resumed tasks are the whole one's",
	      ta && tb && tal == tbl && !memcmp(ta, tb, tal) &&
	      strstr(ta, "completed"));
	xr_chapters_free(&c);
	xr_chapters_free(&c2);
out:
	free(p);
	free(a);
	free(b);
	free(ta);
	free(tb);
	xr_index_free(ix);
	xr_index_free(ix2);
	xr_tasks_free(tk);
	xr_tasks_free(tk2);
	xr_scheds_free(sc);
	xr_scheds_free(sc2);
}

/* the 4 MiB cap (#272): the oldest chapters' responses go first (offset and
** tools stay), then refs, then chapters; a --follow line carries them */
static void
t_responses_cap(void)
{
	struct xr_index *ix = xr_index_new();
	struct xr_sent *s = xr_sent_new();
	struct xr_sink k;
	struct xr_answer a;
	struct xr_chapters c;
	const struct xr_chapters *lc;
	char l[1200], *b = NULL, *p;
	size_t out0 = xr_lim.out, bl = 0, i, nr, nc, full;
	FILE *f;

	if (!ix || !s)
		goto out;
	memset(l, 0, sizeof l);
	begin();
	xr_index_sink(ix, &k);
	xr_claude_refs(D, &k, 0xabc, NULL, NULL);
	for (i = 0; i < 20; i++)
	{
		char t[1100];

		snprintf(t, sizeof t, "{\"type\":\"user\",\"message\":{\"content\":"
		         "\"see #%zu\"}}", i + 101);
		line(t);
		line(RTU("b", "Bash", "{}"));
		line(RTR("b", ""));
		memset(t, 'y', 1000);
		t[1000] = '\0';
		snprintf(l, sizeof l, A("%s"), t);
		line(l);
	}
	end(&c);
	memset(&a, 0, sizeof a);
	a.session = a.session_id = "s";
	a.corpus = "claude";
	a.project = a.project_label = "";
	a.available = a.complete = 1;
	a.lines = -1;
	a.ch = &c;
	a.refs = ix;
	if (!(f = open_memstream(&b, &bl)) || xr_print(f, &a) != 0 ||
	    fclose(f) != 0)
		goto out;
	full = bl;
	free(b);
	b = NULL;
	/* xr_print's slack (4096 + 6 x 2) on top: about 5 responses over */
	xr_lim.out = full + 4108 - 5500;
	if (!(f = open_memstream(&b, &bl)) || xr_print(f, &a) != 0 ||
	    fclose(f) != 0)
		goto out;
	for (nr = 0, p = b; (p = strstr(p, "\"response\":")); p++)
		nr++;
	for (nc = 0, p = b; (p = strstr(p, "\"response_offset\":")); p++)
		nc++;
	CHECK("responses cap: the oldest responses go first, offsets and tools "
	      "stay, every chapter and ref kept, why output",
	      nr >= 13 && nr <= 16 && nc == 20 && bl <= xr_lim.out &&
	      strstr(b, "\"i\":20,") && strstr(b, "\"key\":\"issue:#101\"") &&
	      strstr(b, "\"dropped_keys\":0}") &&
	      strstr(b, "\"complete\":false,\"why\":\"output\"") &&
	      (p = strstr(b, "\"i\":1,")) && strstr(p, "\"tools\":\"Bash 1\"") &&
	      strstr(p, "\"response_offset\":") < strstr(p, "\"response\":"));
	free(b);
	b = NULL;
	xr_lim.out = full + 4108 - 21000;	/* every response and a ref */
	if (!(f = open_memstream(&b, &bl)) || xr_print(f, &a) != 0 ||
	    fclose(f) != 0)
		goto out;
	CHECK("responses cap: every response before the first ref",
	      !strstr(b, "\"response\":") && strstr(b, "\"i\":1,") &&
	      !strstr(b, "\"dropped_keys\":0}") && bl <= xr_lim.out);
	free(b);
	b = NULL;
	xr_lim.out = out0;
	xr_chapters_free(&c);

	/* --follow: a running turn's chapter has none, its line once it ends */
	begin();
	line(U("deploy"));
	line(A("starting"));
	line(RTU("d", "Bash", "{}"));
	lc = xr_claude_chapters(D);
	a.ch = lc;
	free(follow_cut_out(ix, s, &a, 1));
	line(RTR("d", ""));
	line(A("deployed"));
	lc = xr_claude_chapters(D);
	a.ch = lc;
	b = follow_cut_out(ix, s, &a, 0);
	CHECK("responses: --follow's chapter line carries the response once the "
	      "turn ends", b && strstr(b, "{\"schema\":1,\"chapter\":") &&
	      strstr(b, "\"response\":\"deployed\",\"response_offset\":") &&
	      strstr(b, "\"tools\":\"Bash 1\"}}"));
	end(&c);
	xr_chapters_free(&c);
out:
	xr_lim.out = out0;
	free(b);
	xr_sent_free(s);
	xr_index_free(ix);
}

/* #978: a told message (its body the words t) */
#define TELL(id, t) "{\"type\":\"attachment\",\"attachment\":{\"type\":" \
	"\"queued_command\",\"prompt\":\"w\",\"origin\":{\"kind\":\"peer\"," \
	"\"name\":\"operator (dch tell)\",\"body\":\"note message " id \
	" from the operator. Text: " t "\"}}}"

/* what the chapters hold by their own strings */
static size_t
held_of(const struct xr_chapters *c)
{
	size_t i, n = 0;

	for (i = 0; i < c->n; i++)
	{
		const struct xr_chapter *x = xr_chapter_at(c, i);

		n += x->response ? strlen(x->response) + 1 : 0;
		n += x->reply ? strlen(x->reply) + 1 : 0;
		n += x->reply_summary ? strlen(x->reply_summary) + 1 : 0;
	}
	return n;
}

/* #994: a thinking the terminal shows */
#define SHOWN(t) "{\"type\":\"assistant\",\"message\":{\"content\":[{\"type\":" \
	"\"thinking\",\"thinking\":\"" t "\"}]},\"thinkingDisplay\":\"summarized\"}"

/* #978: replies count into XR_RESPONSES, a chapter's go with its response;
** the 4 MiB cap drops the plain copies of a response before any reply */
static void
t_tell_held(void)
{
	struct xr_chapters c;
	struct xr_answer a;
	const struct xr_chapter *x;
	char big[2001], l[2200], *b = NULL, *p, *q;
	size_t k, n, bl = 0, out0 = xr_lim.out;
	FILE *f;

	memset(big, 'r', 2000);
	big[2000] = '\0';
	snprintf(l, sizeof l, A("%s"), big);
	/* each its own reply: a chapter holds two texts */
	begin();
	for (k = 0; k < XR_RESPONSES / 4002 + 10; k++)
	{
		line(TELL("a", "x"));
		line(l);
	}
	end(&c);
	x = xr_chapter_at(&c, 9);
	CHECK("tell: past XR_RESPONSES the oldest chapters give both texts up, "
	      "both offsets stay", c.n == XR_RESPONSES / 4002 + 10 &&
	      c.resheld <= XR_RESPONSES && c.resheld == held_of(&c) &&
	      !x->response && !x->reply && x->responded && x->reply_offset &&
	      xr_chapter_at(&c, 10)->response && xr_chapter_at(&c, 10)->reply);
	xr_chapters_free(&c);

	/* one text for more waiting messages than its copies fit */
	begin();
	line(U("p"));
	line(RTU("b", "Bash", "{}"));
	for (k = 0; k < XR_RESPONSES / 2001 + 10; k++)
		line(TELL("a", "x"));
	line(l);
	line(U("q"));
	line(l);
	end(&c);
	for (k = 1, n = 0; k + 1 < c.n; k++)
		n += xr_chapter_at(&c, k)->reply_offset != 0;
	CHECK("tell: one text for many: each has its offset, the oldest no "
	      "text, the count held right", c.n == XR_RESPONSES / 2001 + 12 &&
	      n == c.n - 2 && c.resheld <= XR_RESPONSES &&
	      c.resheld == held_of(&c) && !xr_chapter_at(&c, 1)->reply &&
	      xr_chapter_at(&c, c.n - 2)->reply &&
	      !xr_chapter_at(&c, c.n - 1)->reply_offset);
	xr_chapters_free(&c);

	/* the same with nothing after it: the bound holds as they are given */
	begin();
	line(U("p"));
	line(RTU("b", "Bash", "{}"));
	for (k = 0; k < XR_RESPONSES / 2001 + 10; k++)
		line(TELL("a", "x"));
	line(l);
	end(&c);
	CHECK("tell: one text for many, the last line: held within the cap",
	      c.resheld <= XR_RESPONSES && c.resheld == held_of(&c) &&
	      !xr_chapter_at(&c, 1)->reply && xr_chapter_at(&c, c.n - 1)->reply);
	xr_chapters_free(&c);

	/* the ring's drops */
	begin();
	for (k = 0; k < XR_CHAPTERS + 50; k++)
	{
		line(TELL("a", "x"));
		line(A("short"));
	}
	end(&c);
	CHECK("tell: the ring's drops give their room back", c.n == XR_CHAPTERS &&
	      c.resheld == held_of(&c) && c.resheld == XR_CHAPTERS * 12);

	/* the output cap: chapter 1 a copy with a reply, 2 a plain copy, 3 the
	** source */
	xr_chapters_free(&c);
	begin();
	line(U("p"));
	line(RTU("b", "Bash", "{}"));
	line(TELL("a", "x"));
	line(A("the reply"));
	line(RTU("c", "Bash", "{}"));
	line("{\"type\":\"attachment\",\"attachment\":{\"type\":"
	     "\"queued_command\",\"prompt\":\"more\"}}");
	line(RTU("d", "Bash", "{}"));
	line("{\"type\":\"attachment\",\"attachment\":{\"type\":"
	     "\"queued_command\",\"prompt\":\"last\"}}");
	line(l);
	end(&c);
	memset(&a, 0, sizeof a);
	a.session = a.session_id = "s";
	a.corpus = "claude";
	a.project = a.project_label = "";
	a.available = a.complete = 1;
	a.lines = -1;
	a.ch = &c;
	for (k = 0; k < 3; k++)
	{
		if (!(f = open_memstream(&b, &bl)))
			break;
		(void)xr_print(f, &a);
		fclose(f);
		for (n = 0, p = b; (p = strstr(p, "\"response\":")); p++)
			n++;
		p = strstr(b, "\"reply\":\"the reply\",\"response_offset\":");
		q = strstr(b, "\"reply_offset\":");
		if (k == 0)
		{
			CHECK("tell cap: under it, every text", c.n == 4 &&
			      n == 4 && p && q);
			/* the slack is 4096 + 12; two texts over */
			xr_lim.out = bl + 4108 - 3000;
		}
		else if (k == 1)
		{
			CHECK("tell cap: the copies with no reply go first",
			      n == 2 && p && q);
			xr_lim.out -= 2000;
		}
		else
			CHECK("tell cap: then the oldest text and its reply at "
			      "once, the offsets stay", n == 1 && !p && q &&
			      strstr(b, "\"why\":\"output\""));
		free(b);
		b = NULL;
	}
	xr_lim.out = out0;
	xr_chapters_free(&c);
}

/* #994: a reply_summary counts into XR_RESPONSES and goes as a reply does;
** the 4 MiB cap drops the plain copies of a response before one beside it */
static void
t_summary_held(void)
{
	struct xr_chapters c;
	struct xr_answer a;
	const struct xr_chapter *x;
	char big[2001], l[2200], *b = NULL, *p, *q;
	size_t k, n, bl = 0, out0 = xr_lim.out;
	FILE *f;

	memset(big, 's', 2000);
	big[2000] = '\0';
	snprintf(l, sizeof l, SHOWN("%s"), big);
	begin();
	for (k = 0; k < XR_RESPONSES / 2001 + 10; k++)
	{
		line(TELL("a", "x"));
		line(l);
		line(RTU("b", "Bash", "{}"));
	}
	end(&c);
	for (k = 0, n = 0; k < c.n; k++)
		n += xr_chapter_at(&c, k)->reply_summary_offset != 0;
	x = xr_chapter_at(&c, 9);
	CHECK("summary: past XR_RESPONSES the oldest chapters give it up, every "
	      "offset stays, the count held right",
	      c.n == XR_RESPONSES / 2001 + 10 && n == c.n &&
	      c.resheld <= XR_RESPONSES && c.resheld == held_of(&c) &&
	      !x->reply_summary && xr_chapter_at(&c, 10)->reply_summary);
	xr_chapters_free(&c);

	/* the output cap: chapter 1 told, no text before an end_turn that a Stop
	** hook continued (the first turn_duration shows it): no reply, yet a
	** copy, as 0 and 2; 3 is the source */
	snprintf(l, sizeof l, A("%s"), big);
	begin();
	line(U("p"));
	line(RTU("b", "Bash", "{}"));
	line(TELL("a", "x"));
	line(SHOWN("the summary"));
	line(RTU("c", "Bash", "{}"));
	line("{\"type\":\"assistant\",\"message\":{\"stop_reason\":\"end_turn\","
	     "\"content\":[{\"type\":\"thinking\",\"thinking\":\"x\"}]}}");
	line("{\"type\":\"attachment\",\"attachment\":{\"type\":"
	     "\"queued_command\",\"prompt\":\"more\"}}");
	line(RTU("d", "Bash", "{}"));
	line("{\"type\":\"attachment\",\"attachment\":{\"type\":"
	     "\"queued_command\",\"prompt\":\"last\"}}");
	line(l);
	line("{\"type\":\"system\",\"subtype\":\"turn_duration\"}");
	end(&c);
	memset(&a, 0, sizeof a);
	a.session = a.session_id = "s";
	a.corpus = "claude";
	a.project = a.project_label = "";
	a.available = a.complete = 1;
	a.lines = -1;
	a.ch = &c;
	for (k = 0; k < 3; k++)
	{
		if (!(f = open_memstream(&b, &bl)))
			break;
		(void)xr_print(f, &a);
		fclose(f);
		for (n = 0, p = b; (p = strstr(p, "\"response\":")); p++)
			n++;
		p = strstr(b, "\"reply_summary\":\"the summary\",\"response_offset\":");
		q = strstr(b, "\"reply_summary_offset\":");
		if (k == 0)
		{
			CHECK("summary cap: under it, every text", c.n == 4 &&
			      n == 4 && p && q && !strstr(b, "\"reply\":"));
			xr_lim.out = bl + 4108 - 3000;	/* two texts over */
		}
		else if (k == 1)
		{
			CHECK("summary cap: the copies with no reply_summary go "
			      "first", n == 2 && p && q);
			xr_lim.out -= 2000;
		}
		else
			CHECK("summary cap: then the text and its reply_summary at "
			      "once, the offset stays", n == 1 && !p && q &&
			      strstr(b, "\"why\":\"output\""));
		free(b);
		b = NULL;
	}
	xr_lim.out = out0;
	xr_chapters_free(&c);
}

/* Codex: the last assistant message after the last call or output; calls by
** name, apply_patch's files and lines from its body */
static void
t_codex_responses(void)
{
	struct xr_chapters c;

	begin();
	xr_claude_codex(D);
	line(CXI("{\"type\":\"message\",\"role\":\"user\",\"content\":["
	         "{\"type\":\"input_text\",\"text\":\"patch it\"}]}"));
	line(CXI("{\"type\":\"message\",\"role\":\"assistant\",\"content\":["
	         "{\"type\":\"output_text\",\"text\":\"on it\"}]}"));
	line(CXI("{\"type\":\"function_call\",\"name\":\"shell\",\"call_id\":"
	         "\"c1\",\"arguments\":\"{\\\"command\\\":[\\\"apply_patch\\\","
	         "\\\"*** Begin Patch\\\\n*** Update File: a.c\\\\n@@\\\\n-x\\\\n"
	         "+y\\\\n+z\\\\n*** Add File: b.c\\\\n+1\\\\n+2\\\\n"
	         "*** End Patch\\\\n\\\"]}\"}"));
	line(CXI("{\"type\":\"function_call_output\",\"call_id\":\"c1\","
	         "\"output\":\"Done\"}"));
	line(CXI("{\"type\":\"custom_tool_call\",\"name\":\"apply_patch\","
	         "\"call_id\":\"c2\",\"input\":\"*** Begin Patch\\n*** Delete "
	         "File: c.c\\n*** Update File: a.c\\n-q\\n*** End Patch\"}"));
	line(CXI("{\"type\":\"custom_tool_call_output\",\"call_id\":\"c2\","
	         "\"output\":\"Done\"}"));
	line(CXI("{\"type\":\"local_shell_call\",\"call_id\":\"c3\",\"action\":"
	         "{\"type\":\"exec\",\"command\":[\"ls\"]}}"));
	line(CXI("{\"type\":\"function_call\",\"name\":\"exec_command\","
	         "\"call_id\":\"c4\",\"arguments\":\"{\\\"cmd\\\":\\\"ls\\\"}\"}"));
	line(CXI("{\"type\":\"function_call_output\",\"call_id\":\"c4\","
	         "\"output\":\"a.c\"}"));
	line(CXI("{\"type\":\"message\",\"role\":\"assistant\",\"content\":["
	         "{\"type\":\"output_text\",\"text\":\"all patched\"}]}"));
	line(CXI("{\"type\":\"reasoning\",\"summary\":[]}"));
	line(CXI("{\"type\":\"message\",\"role\":\"user\",\"content\":["
	         "{\"type\":\"input_text\",\"text\":\"again\"}]}"));
	line(CXI("{\"type\":\"message\",\"role\":\"assistant\",\"content\":["
	         "{\"type\":\"output_text\",\"text\":\"running\"}]}"));
	line(CXI("{\"type\":\"function_call\",\"name\":\"shell\",\"call_id\":"
	         "\"c5\",\"arguments\":\"{}\"}"));
	end(&c);
	CHECK("codex responses: the last agent message after the last output "
	      "(reasoning is none)", c.n == 2 && !strcmp(resp_of(&c, 0),
	                                               "all patched"));
	CHECK("codex responses: apply_patch from a shell call's command and a "
	      "custom tool's input: files (add, update, delete) and +/- lines",
	      c.n == 2 && !strcmp(tools_of(&c, 0), "apply_patch 2 (3 files, "
	                          "+4 -2), local_shell 1, exec_command 1"));
	CHECK("codex responses: a turn still running has none",
	      c.n == 2 && !xr_chapter_at(&c, 1)->response &&
	      !strcmp(tools_of(&c, 1), "shell 1"));
	xr_chapters_free(&c);
}

static void
mkfile(const char *p)
{
	close(open(p, O_WRONLY | O_CREAT, 0600));
}

static void
mkdirp(char *p)
{
	char *s;

	for (s = p + 1; (s = strchr(s, '/')); *s++ = '/')
	{
		*s = '\0';
		mkdir(p, 0700);
	}
	mkdir(p, 0700);
}

/* the lookup (7.4, mutant 36): names only, depth 3, newest first, at most
** XR_CODEX_DAYS day dirs; exactly one regular file, never a link */
static void
t_codex_lookup(void)
{
	char d[] = "/tmp/xray_cx.XXXXXX", p[512], q[512], path[1100], cwd[1100];
	const char *tid = "019a0000-1111-7222-8333-444455556666";
	struct stat st;
	int m, day;

	if (!mkdtemp(d))
	{
		CHECK("codex lookup: temp dir", 0);
		return;
	}
	snprintf(p, sizeof p, "%s/sessions", d);
	mkdir(p, 0700);
	snprintf(p, sizeof p, "%s/sessions/2000", d);
	mkdir(p, 0700);
	/* 401 day dirs: 2000/01..40 x 01..10, and 2000/41/01 */
	for (m = 1; m <= 41; m++)
	{
		snprintf(p, sizeof p, "%s/sessions/2000/%02d", d, m);
		mkdir(p, 0700);
		for (day = 1; day <= (m == 41 ? 1 : 10); day++)
		{
			snprintf(p, sizeof p, "%s/sessions/2000/%02d/%02d", d, m, day);
			mkdir(p, 0700);
		}
	}
	snprintf(p, sizeof p, "%s/sessions/2000/01/01/rollout-2000-01-01T00-00"
	         "-00-%s.jsonl", d, tid);
	mkfile(p);
	CHECK("codex lookup: the 401st newest day dir is past the bound",
	      xr_codex_lookup(d, tid, path, sizeof path, &st) < 0);
	unlink(p);
	snprintf(p, sizeof p, "%s/sessions/2000/01/02/rollout-2000-01-02T00-00"
	         "-00-%s.jsonl", d, tid);
	mkfile(p);
	CHECK("codex lookup: the 400th newest is read, its path whole",
	      xr_codex_lookup(d, tid, path, sizeof path, &st) == 0 &&
	      !strcmp(path, p) && S_ISREG(st.st_mode));
	CHECK("codex lookup: another id's file is no hit",
	      xr_codex_lookup(d, "019a0000-1111-7222-8333-444455556667", path,
	                      sizeof path, &st) < 0);
	/* #656: a .zst beside its .jsonl is one hit, the plain one; alone,
	** the .zst; the reverted-thread name "<tid>_<rollout-id>" */
	snprintf(q, sizeof q, "%s.zst", p);
	mkfile(q);
	CHECK("codex lookup: .jsonl wins over its .zst",
	      xr_codex_lookup(d, tid, path, sizeof path, &st) == 0 &&
	      !strcmp(path, p));
	unlink(p);
	CHECK("codex lookup: a lone .jsonl.zst is the hit",
	      xr_codex_lookup(d, tid, path, sizeof path, &st) == 0 &&
	      !strcmp(path, q));
	unlink(q);
	snprintf(q, sizeof q, "%s/sessions/2000/01/02/rollout-2000-01-02T00-00"
	         "-00-%s_019a0000-1111-7222-8333-444455550000.jsonl", d, tid);
	mkfile(q);
	CHECK("codex lookup: the _<rollout-id> name is a hit",
	      xr_codex_lookup(d, tid, path, sizeof path, &st) == 0 &&
	      !strcmp(path, q));
	unlink(q);
	mkfile(p);
	CHECK("codex lookup: a non-UUID id is refused",
	      xr_codex_lookup(d, "../../x", path, sizeof path, &st) < 0);
	snprintf(q, sizeof q, "%s/sessions/../", d);
	CHECK("codex lookup: a CODEX_HOME with .. is refused",
	      xr_codex_lookup(q, tid, path, sizeof path, &st) < 0);
	if (getcwd(cwd, sizeof cwd) && chdir(d) == 0)
	{
		CHECK("codex lookup: a relative CODEX_HOME is refused",
		      xr_codex_lookup(".", tid, path, sizeof path, &st) < 0);
		(void)!chdir(cwd);
	}
	/* two files for one id: none, never the newest */
	snprintf(q, sizeof q, "%s/sessions/2000/41/01/rollout-2000-02-11T00-00"
	         "-00-%s.jsonl", d, tid);
	mkfile(q);
	CHECK("codex lookup: two rollouts for one id are no hit",
	      xr_codex_lookup(d, tid, path, sizeof path, &st) < 0);
	unlink(q);
	/* LOW-WP1: a revert's _<rid> file beside the original (p, day
	** 2000/01/02), here a day dir newer: the newer by mtime, either way */
	{
		struct timeval tv[2] = {{1000, 0}, {1000, 0}};
		char r2[512];

		snprintf(q, sizeof q, "%s/sessions/2000/41/01/rollout-2000-02-11T00-00"
		         "-00-%s_019a0000-1111-7222-8333-444455550000.jsonl", d, tid);
		mkfile(q);
		utimes(p, tv);
		CHECK("codex lookup: original + newer _<rid>: the _<rid>",
		      xr_codex_lookup(d, tid, path, sizeof path, &st) == 0 &&
		      !strcmp(path, q));
		tv[0].tv_sec = tv[1].tv_sec = 2000000000;
		utimes(p, tv);
		CHECK("codex lookup: original newer than its _<rid>: the original",
		      xr_codex_lookup(d, tid, path, sizeof path, &st) == 0 &&
		      !strcmp(path, p));
		utimes(q, tv);
		CHECK("codex lookup: original and _<rid> of one second: the _<rid>",
		      xr_codex_lookup(d, tid, path, sizeof path, &st) == 0 &&
		      !strcmp(path, q));
		snprintf(r2, sizeof r2, "%s/sessions/2000/41/01/rollout-2000-02-11T00"
		         "-00-00-%s_019a0000-1111-7222-8333-444455550001.jsonl", d,
		         tid);
		mkfile(r2);
		utimes(r2, tv);
		CHECK("codex lookup: two _<rid> files of one second are no hit",
		      xr_codex_lookup(d, tid, path, sizeof path, &st) < 0);
		tv[0].tv_sec = tv[1].tv_sec = 2000000001;
		utimes(r2, tv);
		CHECK("codex lookup: the newer of two _<rid> files",
		      xr_codex_lookup(d, tid, path, sizeof path, &st) == 0 &&
		      !strcmp(path, r2));
		unlink(r2);
		unlink(q);
	}
	/* a symlink in place of the file, or of a day dir: refused */
	(void)!symlink(p, q);
	unlink(p);
	CHECK("codex lookup: a symlinked rollout is refused",
	      xr_codex_lookup(d, tid, path, sizeof path, &st) < 0);
	unlink(q);
	snprintf(q, sizeof q, "%s/real", d);
	mkdir(q, 0700);
	snprintf(path, sizeof path, "%s/real/rollout-x-%s.jsonl", d, tid);
	mkfile(path);
	snprintf(p, sizeof p, "%s/sessions/2000/41/02", d);
	(void)!symlink(q, p);
	CHECK("codex lookup: a symlinked day dir is not entered",
	      xr_codex_lookup(d, tid, cwd, sizeof cwd, &st) < 0);
	unlink(p);
	unlink(path);
	rmdir(q);
	/* NIT-6: a rollout as a snapshot, ours and not group/world-writable */
	snprintf(p, sizeof p, "%s/sessions/2000/01/02/rollout-2000-01-02T00-00"
	         "-00-%s.jsonl", d, tid);
	mkfile(p);
	chmod(p, 0664);
	CHECK("codex lookup: a group-writable rollout is refused",
	      xr_codex_lookup(d, tid, path, sizeof path, &st) < 0);
	chmod(p, 0646);
	CHECK("codex lookup: a world-writable rollout is refused",
	      xr_codex_lookup(d, tid, path, sizeof path, &st) < 0);
	chmod(p, 0644);
	CHECK("codex lookup: a 0644 rollout of ours is read",
	      xr_codex_lookup(d, tid, path, sizeof path, &st) == 0);
	snprintf(p, sizeof p, "rm -rf '%s'", d);
	(void)!system(p);
	/* LOW-11: empty year and month dirs count against a bound of their own */
	if (!mkdtemp(strcpy(d, "/tmp/xray_cx.XXXXXX")))
		return;
	snprintf(p, sizeof p, "%s/sessions/2000/01/01", d);
	mkdirp(p);
	snprintf(p, sizeof p, "%s/sessions/2000/01/01/rollout-x-%s.jsonl", d, tid);
	mkfile(p);
	for (m = 0; m < 10; m++)
	{
		snprintf(p, sizeof p, "%s/sessions/%04d", d, 9999 - m);
		mkdir(p, 0700);
	}
	CHECK("codex lookup: 10 empty newer year dirs, the rollout is found",
	      xr_codex_lookup(d, tid, path, sizeof path, &st) == 0);
	for (; m < 400; m++)
	{
		snprintf(p, sizeof p, "%s/sessions/%04d", d, 9999 - m);
		mkdir(p, 0700);
	}
	CHECK("codex lookup: 400 empty newer year dirs: past the bound, none",
	      xr_codex_lookup(d, tid, path, sizeof path, &st) < 0);
	for (m = 0; m < 400; m++)
	{
		snprintf(p, sizeof p, "%s/sessions/%04d", d, 9999 - m);
		rmdir(p);
	}
	for (m = 0; m < 5 * 90; m++)
	{
		snprintf(p, sizeof p, "%s/sessions/%04d/%02d", d, 9999 - m / 90,
		         99 - m % 90);
		mkdirp(p);
	}
	CHECK("codex lookup: 5 newer years of 90 empty month dirs: none",
	      xr_codex_lookup(d, tid, path, sizeof path, &st) < 0);
	snprintf(p, sizeof p, "rm -rf '%s'", d);
	(void)!system(p);
}

/* mutant 8: config_dir is validated before any readdir (7.2) */
static void
t_lookup(void)
{
	char d[] = "/tmp/xray_look.XXXXXX", p[256], q[256], path[1100];
	char proj[256], cwd[1100];
	const char *sid = "11111111-2222-4333-8444-555555555555";
	struct stat st;

	if (!mkdtemp(d))
	{
		CHECK("lookup: temp dir", 0);
		return;
	}
	snprintf(p, sizeof p, "%s/projects", d);
	mkdir(p, 0700);
	snprintf(p, sizeof p, "%s/projects/-w", d);
	mkdir(p, 0700);
	snprintf(p, sizeof p, "%s/projects/-w/%s.jsonl", d, sid);
	close(open(p, O_WRONLY | O_CREAT, 0600));
	CHECK("lookup: the absolute config_dir finds the transcript",
	      xr_claude_lookup(d, sid, path, sizeof path, &st, proj,
	                       sizeof proj) == 0 && !strcmp(proj, "-w"));
	snprintf(q, sizeof q, "%s/projects/../", d);
	CHECK("lookup: a config_dir with .. is refused (same dir)",
	      !xr_config_ok(q) && xr_claude_lookup(q, sid, path, sizeof path,
	                                           &st, proj, sizeof proj) < 0);
	if (getcwd(cwd, sizeof cwd) && chdir(d) == 0)
	{
		CHECK("lookup: a relative config_dir is refused",
		      !xr_config_ok(".") &&
		      xr_claude_lookup(".", sid, path, sizeof path, &st, proj,
		                       sizeof proj) < 0);
		(void)!chdir(cwd);
	}
	CHECK("lookup: a non-UUID sid is refused",
	      xr_claude_lookup(d, "../x", path, sizeof path, &st, proj,
	                       sizeof proj) < 0);
	CHECK("lookup: a name with .. inside it is fine",
	      xr_config_ok("/a/b..c/"));
	unlink(p);
	snprintf(p, sizeof p, "%s/projects/-w", d);
	rmdir(p);
	snprintf(p, sizeof p, "%s/projects", d);
	rmdir(p);
	rmdir(d);
}

/* the open seam (8.1): every open counted, refusals closed unread */
static void
t_seam(void)
{
	char d[] = "/tmp/xray_seam.XXXXXX", a[64], b[64], l[64];
	struct stat sa, sb;
	unsigned long o0, r0;
	int fd;

	if (!mkdtemp(d))
	{
		CHECK("seam: temp dir", 0);
		return;
	}
	snprintf(a, sizeof a, "%s/a.jsonl", d);
	snprintf(b, sizeof b, "%s/b.jsonl", d);
	snprintf(l, sizeof l, "%s/l.jsonl", d);
	close(open(a, O_WRONLY | O_CREAT, 0600));
	close(open(b, O_WRONLY | O_CREAT, 0600));
	(void)!symlink(a, l);
	stat(a, &sa);
	stat(b, &sb);
	o0 = xr_seam_opened;
	r0 = xr_seam_refused;
	fd = xr_seam_open(a, &sa);
	CHECK("seam: the looked-up file opens, counted",
	      fd >= 0 && xr_seam_opened == o0 + 1 && xr_seam_refused == r0);
	if (fd >= 0)
		close(fd);
	CHECK("seam: another file than the lookup's (dev, ino) is refused",
	      xr_seam_open(a, &sb) < 0 && xr_seam_refused == r0 + 1);
	CHECK("seam: a symlink is refused (O_NOFOLLOW)",
	      xr_seam_open(l, &sa) < 0 && xr_seam_refused == r0 + 2);
	CHECK("seam: every call counted, opened or refused",
	      xr_seam_opened + xr_seam_refused == o0 + r0 + 3);
	unlink(a);
	unlink(b);
	unlink(l);
	rmdir(d);
}

/* ---- --chapter (3.5; #156) ----------------------------------------------- */

#define TU(id, name, in) "{\"type\":\"assistant\",\"message\":{\"content\":" \
	"[{\"type\":\"tool_use\",\"id\":\"" id "\",\"name\":\"" name "\"," \
	"\"input\":" in "}]}}"
#define TR(id, err, t) "{\"type\":\"user\",\"message\":{\"content\":[{" \
	"\"type\":\"tool_result\",\"tool_use_id\":\"" id "\",\"is_error\":" \
	err ",\"content\":\"" t "\"}]}}"

/* one decode of l with the wanted anchor, as dch.c runs it */
static void
ch_run(const char *const *l, int n, const char *anchor, size_t out,
       struct xr_chapters *c, struct xr_entries *e)
{
	int k;

	xr_entries_begin(e, anchor, "s", out);
	begin();
	xr_claude_entries(D, e, 0xabc);
	for (k = 0; k < n; k++)
		line(l[k]);
	end(c);
}

static const char *
ch_buf(const struct xr_entries *e)
{
	return e->buf ? e->buf : "";
}

/* the byte offset line k of l starts at: begin()'s OFF sums strlen + 1 */
static long long
ch_off(const char *const *l, int k)
{
	long long o = 0;

	while (k-- > 0)
		o += (long long)strlen(*l++) + 1;
	return o;
}

/* the entries buffer equals fmt with its %lld offsets filled in */
static int
ch_is(const struct xr_entries *e, const char *fmt, ...)
{
	char x[4096];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(x, sizeof x, fmt, ap);
	va_end(ap);
	return !strcmp(ch_buf(e), x);
}

static void
t_chapter(void)
{
	static const char *const L[] = {
		U("first"),
		TU("t1", "Bash", "{\"command\":\"ls\"}"),
		A("one"),
		U("second"),
		TR("t1", "false", "late"),	/* the call's chapter, not this */
		TU("g1", "Grep", "{\"pattern\":\"x\"}"),
		TR("g1", "true", "none"),	/* a quiet tool: no error */
		TR("zz", "true", "orphan"),	/* no call: this chapter's */
		TU("f1", "Foo", "{\"b\":\"2\",\"a\":{\"x\":1}}"),
		"{\"type\":\"assistant\",\"isSidechain\":true,\"agentId\":\"a1\","
		"\"message\":{\"content\":\"thread\"}}",
		U("<command-name>/clear</command-name><command-args>all"
		  "</command-args>"),
	};
	static char big[5000], ok[130];
	struct xr_chapters c;
	struct xr_entries e;
	char a1[48], a2[48];
	char *mb = NULL;
	size_t ml = 0;
	FILE *f;
	int k;

	/* the value rule (3.1): [A-Za-z0-9:_.-], 1..128 bytes */
	memset(ok, 'a', 128);
	CHECK("anchor: charset and 1..128 bytes",
	      xr_anchor_ok("f1a:0") && xr_anchor_ok("s12") &&
	      xr_anchor_ok("A-Z_a.z:9") && xr_anchor_ok("-") && xr_anchor_ok(ok));
	ok[128] = 'a';
	CHECK("anchor: empty, 129 bytes, a space, '/', UTF-8, a newline are "
	      "not", !xr_anchor_ok("") && !xr_anchor_ok(ok) &&
	      !xr_anchor_ok("a b") && !xr_anchor_ok("a/b") &&
	      !xr_anchor_ok("\xc3\xa9") && !xr_anchor_ok("a\n"));

	ch_run(L, (int)(sizeof L / sizeof *L), "-", 1 << 20, &c, &e);
	CHECK("chapter: three chapters", c.n == 3);
	snprintf(a1, sizeof a1, "%s", c.n ? xr_chapter_at(&c, 0)->anchor : "");
	snprintf(a2, sizeof a2, "%s", c.n > 1 ? xr_chapter_at(&c, 1)->anchor : "");
	CHECK("chapter: an anchor in no chapter hits nothing, keeps nothing",
	      !e.hit && !e.len && !e.truncated);
	xr_chapters_free(&c);
	xr_entries_free(&e);

	ch_run(L, (int)(sizeof L / sizeof *L), a1, 1 << 20, &c, &e);
	CHECK("chapter: the first: its prompt, its call, its text, and the "
	      "result paired back from the next chapter",
	      e.hit && e.ord == 0 && ch_is(&e,
	      "{\"role\":\"user\",\"tool\":null,\"text\":\"first\",\"error\":false,"
	      "\"offset\":%lld},"
	      "{\"role\":\"tool\",\"tool\":\"Bash\",\"text\":\"ls\",\"error\":false,"
	      "\"offset\":%lld},"
	      "{\"role\":\"assistant\",\"tool\":null,\"text\":\"one\","
	      "\"error\":false,\"offset\":%lld},"
	      "{\"role\":\"output\",\"tool\":\"Bash\",\"text\":\"late\","
	      "\"error\":false,\"offset\":%lld}",
	      ch_off(L, 0), ch_off(L, 1), ch_off(L, 2), ch_off(L, 4)));
	xr_chapters_free(&c);
	xr_entries_free(&e);

	ch_run(L, (int)(sizeof L / sizeof *L), a2, 1 << 20, &c, &e);
	CHECK("chapter: the second: a quiet tool's error is none, an orphan "
	      "is tool null, a card is its sorted keys, no subagent text",
	      e.hit && e.ord == 1 && ch_is(&e,
	      "{\"role\":\"user\",\"tool\":null,\"text\":\"second\","
	      "\"error\":false,\"offset\":%lld},"
	      "{\"role\":\"tool\",\"tool\":\"Grep\",\"text\":\"pattern: x\","
	      "\"error\":false,\"offset\":%lld},"
	      "{\"role\":\"output\",\"tool\":\"Grep\",\"text\":\"none\","
	      "\"error\":false,\"offset\":%lld},"
	      "{\"role\":\"output\",\"tool\":null,\"text\":\"orphan\","
	      "\"error\":true,\"offset\":%lld},"
	      "{\"role\":\"tool\",\"tool\":\"Foo\",\"text\":\"a: {\\\"x\\\":1}\\n"
	      "b: 2\",\"error\":false,\"offset\":%lld}",
	      ch_off(L, 3), ch_off(L, 5), ch_off(L, 6), ch_off(L, 7),
	      ch_off(L, 8)));
	CHECK("chapter: the second's anchor is the index's",
	      c.n == 3 && !strcmp(xr_chapter_at(&c, 1)->anchor, a2));
	xr_chapters_free(&c);
	xr_entries_free(&e);

	ch_run(L, (int)(sizeof L / sizeof *L), "fabc:", 1 << 20, &c, &e);
	snprintf(a1, sizeof a1, "%s", c.n == 3 ? xr_chapter_at(&c, 2)->anchor
	                                       : "");
	xr_chapters_free(&c);
	xr_entries_free(&e);
	ch_run(L, (int)(sizeof L / sizeof *L), a1, 1 << 20, &c, &e);
	CHECK("chapter: a slash command is /name args", e.hit &&
	      ch_is(&e, "{\"role\":\"user\",\"tool\":null,\"text\":"
	            "\"/clear all\",\"error\":false,\"offset\":%lld}",
	            ch_off(L, 10)));
	xr_chapters_free(&c);
	xr_entries_free(&e);
	snprintf(a1, sizeof a1, "%s", "fabc:0");

	/* K14.2 (mutant 10): an offset, inode or form not exactly the index's
	** is no chapter, never a seek */
	{
		static const char *const bad[] = {"fabc:1", "fabd:0", "fabc:00",
		                                  "fABC:0", "f0abc:0", "s0"};

		for (k = 0; k < (int)(sizeof bad / sizeof *bad); k++)
		{
			ch_run(L, (int)(sizeof L / sizeof *L), bad[k], 1 << 20, &c, &e);
			CHECK(bad[k], !e.hit && !e.len);
			xr_chapters_free(&c);
			xr_entries_free(&e);
		}
	}

	/* the object cap: entries cut whole, truncated set, nothing after */
	ch_run(L, (int)(sizeof L / sizeof *L), a1, 6 * (1 + 64) + 2048 + 100,
	       &c, &e);
	CHECK("chapter: a small cap keeps whole entries only, truncated",
	      e.hit && e.truncated && e.len <= e.cap && e.cap == 100 &&
	      ch_is(&e, "{\"role\":\"user\",\"tool\":null,\"text\":"
	            "\"first\",\"error\":false,\"offset\":%lld}",
	            ch_off(L, 0)));
	xr_chapters_free(&c);
	xr_entries_free(&e);

	/* print: the object, at null when the corpus has none */
	begin();
	xr_entries_begin(&e, "fabc:0", "s", 1 << 20);
	xr_claude_entries(D, &e, 0xabc);
	line(U("hi \\u0007"));
	end(&c);
	f = open_memstream(&mb, &ml);
	CHECK("print: the object, one line, escaped (K14.5)",
	      c.n == 1 && f && xr_chapter_print(f, "s", "id", xr_chapter_at(&c, 0),
	                                        &e) == 0 &&
	      fclose(f) == 0 && !strcmp(mb, "{\"schema\":1,\"session\":\"s\","
	      "\"session_id\":\"id\",\"anchor\":\"fabc:0\",\"title\":"
	      "\"hi \\u0007\",\"at\":null,\"kind\":\"prompt\",\"entries\":["
	      "{\"role\":\"user\",\"tool\":null,\"text\":\"hi \\u0007\","
	      "\"error\":false,\"offset\":0}],\"truncated\":false}\n"));
	free(mb);
	xr_chapters_free(&c);
	xr_entries_free(&e);

	/* shell: the command, then C..D joined at soft wraps, D's exit */
	memset(big, 'o', 4000);
	RN = 0;
	rec(RING_K_MARK, 0, "A");
	rec(RING_K_PROMPT, 0, "$");
	rec(RING_K_MARK, 0, "B");
	rec(RING_K_INPUT, 0, "make");
	rec(RING_K_MARK, RING_F_INPUT, "C");
	rec(RING_K_OUTPUT, 0, "ab");
	rec(RING_K_OUTPUT, RING_F_CONT, "cd");
	rec(RING_K_OUTPUT, 0, "ef");
	rec(RING_K_MARK, RING_F_EXIT, "D;2");
	rec(RING_K_OUTPUT, 0, "not the block's");
	rec(RING_K_MARK, 0, "A");
	rec(RING_K_PROMPT, 0, "$");
	rec(RING_K_MARK, 0, "B");
	rec(RING_K_INPUT, 0, "cat");
	rec(RING_K_MARK, RING_F_INPUT, "C");
	rec(RING_K_OUTPUT, 0, big);
	for (k = 0; k < 2; k++)
	{
		struct xr_shell s;
		size_t i;

		xr_shell_begin(&s, &c);
		xr_entries_begin(&e, k ? "s111" : "s101", "s", 1 << 20);
		s.want = &e;
		for (i = 0; i < RN; i++)
			xr_shell_feed(&s, &R[i]);
		xr_shell_end(&s);
		if (!k)
			CHECK("shell chapter: the command, rows WRAP-joined, error "
			      "from D;2", e.hit && c.n == 2 && !strcmp(ch_buf(&e),
			      "{\"role\":\"tool\",\"tool\":null,\"text\":\"make\","
			      "\"error\":false},{\"role\":\"output\",\"tool\":null,"
			      "\"text\":\"abcd\\nef\",\"error\":true}"));
		else
			CHECK("shell chapter: an open block's output at the end, "
			      "clipped to 3000 scalars", e.hit && e.len ==
			      strlen("{\"role\":\"tool\",\"tool\":null,\"text\":\"cat\","
			             "\"error\":false},{\"role\":\"output\",\"tool\":"
			             "null,\"text\":\"\",\"error\":false}") + 3000);
		xr_chapters_free(&c);
		xr_entries_free(&e);
	}
}

/* --chapter over a Codex rollout (3.5, #169): the turn's prompt, each call
** as its tool entry (a function_call its arguments' card, a non-object
** arguments string as is, a custom tool its input, a local shell call its
** action's card), each output named by its call_id's call (an unknown id:
** tool null), the assistant text; error never set; the compact chapter
** its summary; reasoning nothing */
static void
t_codex_chapter(void)
{
	static const char *const L[] = {
		CXI("{\"type\":\"message\",\"role\":\"user\",\"content\":[{\"type\":"
		    "\"input_text\",\"text\":\"go\"}]}"),
		CXI("{\"type\":\"function_call\",\"name\":\"exec_command\","
		    "\"arguments\":\"{\\\"cmd\\\":\\\"ls\\\"}\",\"call_id\":\"c1\"}"),
		CXI("{\"type\":\"local_shell_call\",\"call_id\":\"c2\",\"action\":"
		    "{\"type\":\"exec\",\"command\":[\"ls\"]}}"),
		CXI("{\"type\":\"custom_tool_call\",\"name\":\"exec\",\"input\":"
		    "\"make\",\"call_id\":\"c3\"}"),
		CXI("{\"type\":\"reasoning\",\"summary\":[{\"type\":\"summary_text\","
		    "\"text\":\"hm\"}]}"),
		CXI("{\"type\":\"function_call_output\",\"call_id\":\"c1\","
		    "\"output\":\"out1\"}"),
		CXI("{\"type\":\"custom_tool_call_output\",\"call_id\":\"c3\","
		    "\"output\":[{\"type\":\"input_text\",\"text\":\"out3\"}]}"),
		CXI("{\"type\":\"function_call_output\",\"call_id\":\"zz\","
		    "\"output\":\"orphan\"}"),
		CXI("{\"type\":\"function_call\",\"name\":\"f\",\"arguments\":"
		    "\"not json\"}"),
		CXI("{\"type\":\"message\",\"role\":\"assistant\",\"content\":["
		    "{\"type\":\"output_text\",\"text\":\"ok\"}]}"),
		"{\"type\":\"compacted\",\"payload\":{\"message\":\"sum\"}}",
		CXI("{\"type\":\"message\",\"role\":\"user\",\"content\":[{\"type\":"
		    "\"input_text\",\"text\":\"next\"}]}"),
		CXI("{\"type\":\"message\",\"role\":\"assistant\",\"content\":["
		    "{\"type\":\"output_text\",\"text\":\"two\"}]}"),
	};
	struct xr_chapters c;
	struct xr_entries e;
	char a[3][48];
	int k, i;

	for (i = 0; i < 4; i++)
	{
		xr_entries_begin(&e, i ? a[i - 1] : "-", "s", 1 << 20);
		begin();
		xr_claude_codex(D);
		xr_claude_entries(D, &e, 0xabc);
		for (k = 0; k < (int)(sizeof L / sizeof *L); k++)
			line(L[k]);
		end(&c);
		if (!i)
		{
			CHECK("codex chapter: three chapters", c.n == 3);
			for (k = 0; k < 3; k++)
				snprintf(a[k], sizeof a[k], "%s", (size_t)k < c.n
				         ? xr_chapter_at(&c, (size_t)k)->anchor : "");
		}
		else if (i == 1)
			CHECK("codex chapter: the turn, its calls, their outputs by "
			      "call_id, the text",
			      e.hit && e.ord == 0 && ch_is(&e,
			      "{\"role\":\"user\",\"tool\":null,\"text\":\"go\","
			      "\"error\":false,\"offset\":%lld},"
			      "{\"role\":\"tool\",\"tool\":\"exec_command\",\"text\":"
			      "\"cmd: ls\",\"error\":false,\"offset\":%lld},"
			      "{\"role\":\"tool\",\"tool\":null,\"text\":\"command: "
			      "[\\\"ls\\\"]\\ntype: exec\",\"error\":false,\"offset\":%lld},"
			      "{\"role\":\"tool\",\"tool\":\"exec\",\"text\":\"make\","
			      "\"error\":false,\"offset\":%lld},"
			      "{\"role\":\"output\",\"tool\":\"exec_command\",\"text\":"
			      "\"out1\",\"error\":false,\"offset\":%lld},"
			      "{\"role\":\"output\",\"tool\":\"exec\",\"text\":\"out3\","
			      "\"error\":false,\"offset\":%lld},"
			      "{\"role\":\"output\",\"tool\":null,\"text\":\"orphan\","
			      "\"error\":false,\"offset\":%lld},"
			      "{\"role\":\"tool\",\"tool\":\"f\",\"text\":\"not json\","
			      "\"error\":false,\"offset\":%lld},"
			      "{\"role\":\"assistant\",\"tool\":null,\"text\":\"ok\","
			      "\"error\":false,\"offset\":%lld}",
			      ch_off(L, 0), ch_off(L, 1), ch_off(L, 2), ch_off(L, 3),
			      ch_off(L, 5), ch_off(L, 6), ch_off(L, 7), ch_off(L, 8),
			      ch_off(L, 9)));
		else if (i == 2)
			CHECK("codex chapter: the compaction, its summary",
			      e.hit && e.ord == 1 && ch_is(&e,
			      "{\"role\":\"user\",\"tool\":null,\"text\":\"sum\","
			      "\"error\":false,\"offset\":%lld}", ch_off(L, 10)));
		else
			CHECK("codex chapter: the next turn, its own entries only",
			      e.hit && e.ord == 2 && ch_is(&e,
			      "{\"role\":\"user\",\"tool\":null,\"text\":\"next\","
			      "\"error\":false,\"offset\":%lld},"
			      "{\"role\":\"assistant\",\"tool\":null,\"text\":\"two\","
			      "\"error\":false,\"offset\":%lld}",
			      ch_off(L, 11), ch_off(L, 12)));
		xr_chapters_free(&c);
		xr_entries_free(&e);
	}
}

/* ---- resolvers (#159, XR6) ---------------------------------------------- */

static char self[PATH_MAX];	/* this binary, for the fake git's fd probe */
static char rd[256];	/* the resolver tests' temp dir (short: no snprintf cuts) */

static void
put(const char *rel, const char *body, size_t n)
{
	char p[PATH_MAX + 64];
	FILE *f;

	snprintf(p, sizeof p, "%s/%s", rd, rel);
	if ((f = fopen(p, "w")))
	{
		fwrite(body, 1, n, f);
		fclose(f);
	}
}

static void
dir(const char *rel)
{
	char p[PATH_MAX + 64];

	snprintf(p, sizeof p, "%s/%s", rd, rel);
	mkdir(p, 0700);
}

/* --ref text against cwd (relative to rd): 1 with *r */
static int
res(const char *text, const char *cwd, int live, struct xr_resolved *r)
{
	char c[PATH_MAX + 64];
	struct xr_span sp;

	snprintf(c, sizeof c, "%s%s%s", rd, *cwd ? "/" : "", cwd);
	memset(r, 0, sizeof *r);
	if (!xr_ref_parse(text, c, &sp))
		return -1;
	return xr_res_ref(&sp, text, c, live, r);
}

static int
is(const struct xr_resolved *r, const char *kind, const char *state)
{
	return r->kind && r->state && !strcmp(r->kind, kind) &&
	       !strcmp(r->state, state);
}

static void
t_res_file(void)
{
	struct xr_resolved r;
	char b[2000];
	static const char *const secret[] = {
		".env", ".env.local", ".ssh/config", ".gnupg/k", ".aws/credentials",
		".netrc", ".npmrc", ".pypirc", ".git-credentials", "a/k.pem",
		"k.key", "c.p12", "login.keychain", "login.keychain-db", "id_rsa",
		"keys/id_ed25519", NULL
	};
	char *buf;
	size_t k, n = 0;
	int ok;

	dir("proj");
	dir("proj/.git");
	dir("proj/src");
	dir("out");
	for (k = 1; k <= 40; k++)
		n += (size_t)snprintf(b + n, sizeof b - n, "line %zu\n", k);
	put("proj/src/a.c", b, n);
	CHECK("file: ok, title the name, subtitle path and line",
	      res("src/a.c:20", "proj", 1, &r) == 1 && is(&r, "file", "ok") &&
	      !strcmp(r.title, "a.c") &&
	      !strcmp(r.subtitle, "src/a.c \xc2\xb7 line 20"));
	CHECK("file: 14 lines around the line, it the seventh, first 14",
	      r.nlines == 14 && !strcmp(r.line[0], "line 14") &&
	      !strcmp(r.line[6], "line 20") && !strcmp(r.line[13], "line 27") &&
	      r.first == 14);
	CHECK("file: line 1 gives the first 14, first 1",
	      res("src/a.c:1", "proj", 1, &r) == 1 && r.nlines == 14 &&
	      !strcmp(r.line[0], "line 1") && r.first == 1);
	CHECK("file: line 5 (start clamp) gives the first 14, first 1",
	      res("src/a.c:5", "proj", 1, &r) == 1 && r.nlines == 14 &&
	      !strcmp(r.line[4], "line 5") && r.first == 1);
	CHECK("file: the last line gives the last 14, first 27",
	      res("src/a.c:40", "proj", 1, &r) == 1 && r.nlines == 14 &&
	      !strcmp(r.line[0], "line 27") && !strcmp(r.line[13], "line 40") &&
	      r.first == 27);
	CHECK("file: a line past the end gives the last 14, first 27",
	      res("src/a.c#L999", "proj", 1, &r) == 1 &&
	      !strcmp(r.line[13], "line 40") && r.first == 27);
	snprintf(b, sizeof b, "%s/proj/src/a.c", rd);
	CHECK("file: an absolute path without a line: the first 14, first 1",
	      res(b, "proj", 1, &r) == 1 && is(&r, "file", "ok") &&
	      !strcmp(r.line[0], "line 1") && !strcmp(r.subtitle, "src/a.c") &&
	      r.first == 1);
	put("proj/s.c", "s1\ns2\ns3\ns4\ns5\n", 15);
	CHECK("file: shorter than 14: all of it, first 1 whatever the line",
	      res("s.c:4", "proj", 1, &r) == 1 && r.nlines == 5 &&
	      !strcmp(r.line[3], "s4") && r.first == 1 &&
	      res("s.c:99", "proj", 1, &r) == 1 && r.first == 1);
	CHECK("file: :line:col reads the line",
	      res("src/a.c:20:3", "proj", 1, &r) == 1 &&
	      !strcmp(r.line[6], "line 20"));
	CHECK("file: from a subdir cwd, inside the git root: relative to the cwd",
	      res("a.c:2", "proj/src", 1, &r) == 1 && is(&r, "file", "ok") &&
	      !strcmp(r.subtitle, "a.c \xc2\xb7 line 2"));
	put("proj/top.c", "x\n", 2);
	CHECK("file: in the root, above the cwd: inside, relative to the root",
	      res("../top.c:1", "proj/src", 1, &r) == 1 && is(&r, "file", "ok") &&
	      !strcmp(r.subtitle, "top.c \xc2\xb7 line 1"));
	put("out/y.c", "y\n", 2);
	CHECK("file: outside the project: outside_project, path only, no first",
	      res("../out/y.c:1", "proj", 1, &r) == 1 &&
	      is(&r, "file", "outside_project") && r.nlines == 0 && !r.first);
	CHECK("file: no git root: the cwd is the boundary",
	      res("../y.c:1", "out", 1, &r) == 1 &&
	      is(&r, "file", "outside_project") &&
	      res("y.c:1", "out", 1, &r) == 1 && is(&r, "file", "ok"));
	/* a symlinked dir inside out of the project; a symlink as the name */
	snprintf(b, sizeof b, "%s/out", rd);
	{
		char l[PATH_MAX];

		snprintf(l, sizeof l, "%s/proj/sub", rd);
		ok = symlink(b, l) == 0;
		snprintf(l, sizeof l, "%s/proj/ln.c", rd);
		ok = ok && symlink("src/a.c", l) == 0;
		snprintf(l, sizeof l, "%s/proj/fifo.c", rd);
		ok = ok && mkfifo(l, 0600) == 0;
	}
	CHECK("file: a symlinked dir out of the project: outside_project",
	      ok && res("sub/y.c:1", "proj", 1, &r) == 1 &&
	      is(&r, "file", "outside_project") && r.nlines == 0);
	CHECK("file: a symlink as the name is no block (lstat: not regular)",
	      res("ln.c:1", "proj", 1, &r) == 0);
	CHECK("file: a FIFO is no block, and never opened (no hang)",
	      res("fifo.c:1", "proj", 1, &r) == 0);
	dir("proj/dir.c");
	CHECK("file: a directory is no block", res("dir.c:1", "proj", 1, &r) == 0);
	CHECK("file: a missing file is no block",
	      res("nope.c:1", "proj", 1, &r) == 0);
	for (k = 0; secret[k]; k++)
	{
		char t[400];

		snprintf(t, sizeof t, "%s/proj/%s:1", rd, secret[k]);
		snprintf(b, sizeof b, "file: secret name %s: secret_name, unread",
		         secret[k]);
		CHECK(b, xr_secret_name(secret[k]) && res(t, "proj", 1, &r) == 1 &&
		      is(&r, "file", "secret_name") && r.nlines == 0);
	}
	CHECK("file: id_rsa.pub, id_x.txt, env.c, a.key.c are not secret names",
	      !xr_secret_name("id_rsa.pub") && !xr_secret_name("id_x.txt") &&
	      !xr_secret_name("env.c") && !xr_secret_name("a.key.c") &&
	      !xr_secret_name("src/keys.c"));
	if ((buf = malloc(XR_RES_FILE + 1)))
	{
		memset(buf, 'a', XR_RES_FILE + 1);
		buf[10] = '\n';
		put("proj/big.c", buf, XR_RES_FILE + 1);
		CHECK("file: 2 MB + 1 is too_large, unread",
		      res("big.c:1", "proj", 1, &r) == 1 &&
		      is(&r, "file", "too_large") && r.nlines == 0);
		put("proj/big.c", buf, XR_RES_FILE);
		CHECK("file: exactly 2 MB is read",
		      res("big.c:1", "proj", 1, &r) == 1 && is(&r, "file", "ok"));
		free(buf);
	}
	put("proj/u.c", "ok \xff\xfe end\r\nno nul\n", 18);
	CHECK("file: invalid UTF-8 as U+FFFD, CR dropped",
	      res("u.c:1", "proj", 1, &r) == 1 && r.nlines == 2 &&
	      !strcmp(r.line[0], "ok \xef\xbf\xbd\xef\xbf\xbd end") &&
	      !strcmp(r.line[1], "no nul"));
	/* NIT-2: a NUL in the first 8000 bytes is binary: said, no lines */
	put("proj/bin.dat", "A\0B\xff\xfe\0C\n", 8);
	CHECK("file: a NUL early: ok, \"bin.dat \xc2\xb7 binary\", no lines",
	      res("bin.dat:1", "proj", 1, &r) == 1 && is(&r, "file", "ok") &&
	      r.nlines == 0 && r.first == 1 && !strcmp(r.title, "bin.dat") &&
	      !strcmp(r.subtitle, "bin.dat \xc2\xb7 binary"));
	/* the refusals keep their order before the binary test */
	put("out/b.bin", "A\0B\n", 4);
	put("proj/k.p12", "A\0B\n", 4);
	CHECK("file: a binary file outside: outside_project; with a secret "
	      "name: secret_name",
	      res("../out/b.bin:1", "proj", 1, &r) == 1 &&
	      is(&r, "file", "outside_project") &&
	      res("k.p12:1", "proj", 1, &r) == 1 &&
	      is(&r, "file", "secret_name"));
	if ((buf = malloc(XR_RES_FILE + 1)))
	{
		memset(buf, 0, XR_RES_FILE + 1);
		put("proj/big.bin", buf, XR_RES_FILE + 1);
		CHECK("file: a binary file over 2 MB: too_large",
		      res("big.bin:1", "proj", 1, &r) == 1 &&
		      is(&r, "file", "too_large") && r.nlines == 0);
		free(buf);
	}
	{
		static char late[8009];

		for (k = 0; k < 4000; k++)
			memcpy(late + 2 * k, "x\n", 2);
		memcpy(late + 8000, "nul\0here\n", 9);
		put("proj/late.c", late, sizeof late);
		CHECK("file: a NUL past 8000 bytes is text, the NUL as U+FFFD",
		      res("late.c:4001", "proj", 1, &r) == 1 && r.nlines == 14 &&
		      !strcmp(r.line[13], "nul\xef\xbf\xbdhere"));
	}
	memset(b, 'w', 900);
	b[900] = '\n';
	put("proj/w.c", b, 901);
	CHECK("file: a line cut to 200 scalars",
	      res("w.c:1", "proj", 1, &r) == 1 && strlen(r.line[0]) == 200);
	{
		const char *h = getenv("HOME");
		char hb[PATH_MAX], sv[PATH_MAX];

		snprintf(sv, sizeof sv, "%s", h ? h : "");
		snprintf(hb, sizeof hb, "%s", rd);	/* not the project (#178) */
		setenv("HOME", hb, 1);
		CHECK("file: ~/ is the querying process's HOME",
		      res("~/proj/src/a.c:3", "proj", 1, &r) == 1 &&
		      is(&r, "file", "ok") &&
		      !strcmp(r.line[2], "line 3"));
		if (h)
			setenv("HOME", sv, 1);
		else
			unsetenv("HOME");
	}
	CHECK("file: an ended session still resolves files",
	      res("src/a.c:5", "proj", 0, &r) == 1 && is(&r, "file", "ok"));
	CHECK("ref line: :12, :12:3, #L7, none",
	      xr_ref_line("a.c:12") == 12 && xr_ref_line("a.c:12:3") == 12 &&
	      xr_ref_line(" a.c#L7 ") == 7 && xr_ref_line("a/b.c") == 0);
}

/* #178 (QA 1.55.0 MED-1, LOW-2, NIT-1): a wide root is no project; the deny
** list, case-insensitive, on the typed and the real path; one link only.
** Every file below holds FAKE and would be read ("ok") on 1.55.0's base. */
static void
t_res_deny(void)
{
	static const char *const deny[] = {
		/* (b): the credential stores QA read in full */
		".claude/.credentials.json", ".codex/auth.json",
		".config/gh/hosts.yml",
		".config/gcloud/application_default_credentials.json",
		".kube/config", ".docker/config.json", ".pgpass", "credentials",
		"secrets.yaml", "c.pfx", "terraform.tfstate", ".vault-token",
		".htpasswd", ".zsh_history", ".bash_history", "fish_history",
		".git/config", ".claude.json", "a/.password-store/x.gpg",
		"run/secrets/token", ".config/sops/age/keys.txt",	/* #963 */
		/* (c): real upper-case names */
		"up/.ENV.production", "up/ID_ED25519", "up/SERVER.PEM",
		"up/.SSH/config", "up/.Npmrc", NULL
	};
	static const char *const mkd[] = {
		"dp", "dp/.git", "dp/.claude", "dp/.codex", "dp/.config",
		"dp/.config/gh", "dp/.config/gcloud", "dp/.kube", "dp/.docker",
		"dp/a", "dp/a/.password-store", "dp/up", "dp/up/.SSH", "dp/src",
		"dp/run", "dp/run/secrets", "dp/.config/sops",
		"dp/.config/sops/age",
		"dp/out", "home", "home/proj", "home2", "home2/.git", "home2/sub",
		"x", "x/.claude", "x/.claude/p", "x/.claude/p/.git", NULL
	};
	const char *h = getenv("HOME");
	char b[PATH_MAX + 64], l[PATH_MAX + 64], sv[PATH_MAX];
	struct xr_resolved r;
	struct xr_span sp;
	size_t k;
	int ok;

	for (k = 0; mkd[k]; k++)
		dir(mkd[k]);
	for (k = 0; deny[k]; k++)
	{
		snprintf(b, sizeof b, "dp/%s", deny[k]);
		put(b, "FAKE\n", 5);
		snprintf(b, sizeof b, "%s/dp/%s:1", rd, deny[k]);
		snprintf(l, sizeof l, "deny: %s: secret_name, unread", deny[k]);
		CHECK(l, xr_secret_name(deny[k]) && res(b, "dp", 1, &r) == 1 &&
		      is(&r, "file", "secret_name") && r.nlines == 0);
	}
	CHECK("deny: .github, .gitignore, credentials.ts, history.c, init.lua, "
	      "id_rsa.pub, a.key.c are not denied",
	      !xr_secret_name(".github/workflows/ci.yml") &&
	      !xr_secret_name(".gitignore") && !xr_secret_name(".gitattributes") &&
	      !xr_secret_name("src/credentials.ts") &&
	      !xr_secret_name("src/history.c") &&
	      !xr_secret_name(".config/nvim/init.lua") &&
	      !xr_secret_name("ID_RSA.pub") && !xr_secret_name("a.key.c"));
	/* symlinks: as the name, into a denied dir, a project inside one */
	snprintf(b, sizeof b, "%s/dp/notes.txt", rd);
	ok = symlink(".claude/.credentials.json", b) == 0;
	snprintf(b, sizeof b, "%s/dp/cfg", rd);
	ok = ok && symlink(".git", b) == 0;
	snprintf(b, sizeof b, "%s/dp/src/me", rd);
	ok = ok && symlink("../.claude", b) == 0;
	snprintf(b, sizeof b, "%s/x/.claude/p", rd);
	snprintf(l, sizeof l, "%s/xl", rd);
	ok = ok && symlink(b, l) == 0;
	put("x/.claude/p/a.txt", "FAKE\n", 5);
	CHECK("deny: a symlink to a credential file is no block, never read",
	      ok && res("notes.txt:1", "dp", 1, &r) == 0);
	snprintf(b, sizeof b, "%s/dp/cfg/config:1", rd);
	CHECK("deny: a symlinked dir into .git: secret_name (real path)",
	      res(b, "dp", 1, &r) == 1 &&
	      is(&r, "file", "secret_name") && r.nlines == 0);
	CHECK("deny: a nested symlinked dir into .claude: secret_name",
	      res("src/me/.credentials.json:1", "dp", 1, &r) == 1 &&
	      is(&r, "file", "secret_name") && r.nlines == 0);
	CHECK("deny: a project reached through a symlink, really in .claude: "
	      "secret_name (the whole real path)",
	      res("a.txt:1", "xl", 1, &r) == 1 &&
	      is(&r, "file", "secret_name") && r.nlines == 0);
	/* LOW-2: a hard link inside to a file outside */
	put("dp/out/o.txt", "FAKE OUT\n", 9);
	snprintf(b, sizeof b, "%s/dp/out/o.txt", rd);
	snprintf(l, sizeof l, "%s/dp/src/hard.txt", rd);
	ok = link(b, l) == 0;
	CHECK("deny: a hard link (nlink 2): outside_project, unread",
	      ok && res("src/hard.txt:1", "dp", 1, &r) == 1 &&
	      is(&r, "file", "outside_project") && r.nlines == 0);
	CHECK("deny: the same file with one link again is read",
	      unlink(b) == 0 && res("src/hard.txt:1", "dp", 1, &r) == 1 &&
	      is(&r, "file", "ok"));
	/* (a): $HOME, an ancestor of it, and / are no project */
	snprintf(sv, sizeof sv, "%s", h ? h : "");
	snprintf(b, sizeof b, "%s/home", rd);
	setenv("HOME", b, 1);
	put("home/notes.txt", "FAKE\n", 5);
	put("home/proj/n.txt", "FAKE\n", 5);
	put("top.txt", "FAKE\n", 5);
	CHECK("root: cwd $HOME, no git: outside_project, unread",
	      res("~/notes.txt:1", "home", 1, &r) == 1 &&
	      is(&r, "file", "outside_project") && r.nlines == 0);
	CHECK("root: cwd an ancestor of $HOME: outside_project",
	      res("top.txt:1", "", 1, &r) == 1 &&
	      is(&r, "file", "outside_project"));
	CHECK("root: cwd below $HOME, no git: the cwd is still the project",
	      res("n.txt:1", "home/proj", 1, &r) == 1 && is(&r, "file", "ok"));
	snprintf(b, sizeof b, "%s/home2", rd);
	setenv("HOME", b, 1);
	put("home2/sub/s.txt", "FAKE\n", 5);
	CHECK("root: a git root at $HOME: outside_project",
	      res("s.txt:1", "home2/sub", 1, &r) == 1 &&
	      is(&r, "file", "outside_project"));
	if (h)
		setenv("HOME", sv, 1);
	else
		unsetenv("HOME");
	snprintf(b, sizeof b, "%s/top.txt:1", rd);
	memset(&r, 0, sizeof r);
	CHECK("root: cwd /: outside_project, unread",
	      xr_ref_parse(b, "/", &sp) && xr_res_ref(&sp, b, "/", 1, &r) == 1 &&
	      is(&r, "file", "outside_project") && r.nlines == 0);
}

/* #184: a git root whose typed path lies in a denied directory (a Claude
** Code worktree in <repo>/.claude/worktrees/<name>) reads its own files;
** the denied dirs are matched below that root only, the home's always;
** ~/.config and ~/Library are no project but a git root below them; QA
** 1.55.0 LOW-14's names. Every file holds FAKE. */
static void
t_res_tree(void)
{
	static const char *const mkd[] = {
		"wr", "wr/.git", "wr/.claude", "wr/.claude/worktrees",
		"wr/.claude/worktrees/w", "wr/.claude/worktrees/w/.claude",
		"wr/.claude/worktrees/w/.ssh", "wr/.claude/worktrees/w/.kube",
		"wr/.claude/worktrees/w/.Claude", "wr/.claude/worktrees/w/sub",
		"wr/.claude/worktrees/w/sub/.codex", "nog", "nog/.claude",
		"nog/.claude/plain", "th", "th/.claude", "th/.claude/projects",
		"th/.claude/projects/x", "th/.claude/plugins",
		"th/.claude/plugins/m", "th/.claude/plugins/m/.git", "th/.config",
		"th/.config/rclone", "th/.config/x", "th/.config/nvim",
		"th/.config/nvim/.git", "th/.config/gh", "th/.config/gh/r",
		"th/.config/gh/r/.git", "th/Library", "th/Library/App", "lq",
		"lq/.git", "lq/.terraform.d", "lq/.config", "lq/.config/rclone",
		"lq/.config/op", "lq/.m2", "lq/.bash_sessions", "lq/.local",
		"lq/.local/share", "lq/.local/share/keyrings", "cfg", "cfg/.git",
		NULL
	};
	static const char *const in[] = {	/* inside w: refused */
		".env", ".claude/settings.json", ".ssh/config", ".kube/config",
		".Claude/s.json", "sub/.codex/auth.json", NULL
	};
	static const char *const low14[] = {
		".terraform.d/credentials.tfrc.json", ".config/hub", ".yarnrc.yml",
		".m2/settings.xml", "gradle.properties",
		".config/rclone/rclone.conf", ".boto", ".dockercfg",
		".config/op/config", ".Xauthority", ".bash_sessions/x.session",
		".local/share/keyrings/login.keyring", NULL
	};
	const char *h = getenv("HOME"), *w = "wr/.claude/worktrees/w";
	char b[PATH_MAX + 64], l[PATH_MAX + 64], sv[PATH_MAX];
	struct xr_resolved r;
	size_t k;
	int ok;

	for (k = 0; mkd[k]; k++)
		dir(mkd[k]);
	put("wr/.claude/worktrees/w/.git", "gitdir: ../../../.git/wt/w\n", 27);
	put("wr/.claude/worktrees/w/a.txt", "FAKE A\n", 7);
	put("wr/.claude/x.txt", "FAKE\n", 5);
	CHECK("tree: a worktree in .claude/worktrees reads its own a.txt",
	      res("a.txt:1", w, 1, &r) == 1 && is(&r, "file", "ok") &&
	      r.nlines == 1 && !strcmp(r.line[0], "FAKE A"));
	for (k = 0; in[k]; k++)
	{
		snprintf(b, sizeof b, "%s/%s", w, in[k]);
		put(b, "FAKE\n", 5);
		snprintf(b, sizeof b, "%s/%s/%s:1", rd, w, in[k]);
		snprintf(l, sizeof l, "tree: the worktree's own %s: secret_name, "
		         "unread", in[k]);
		CHECK(l, res(b, w, 1, &r) == 1 && is(&r, "file", "secret_name") &&
		      r.nlines == 0);
	}
	snprintf(b, sizeof b, "%s/%s/.env:1", rd, w);
	CHECK("tree: a trailing slash on the cwd: a.txt ok, .env secret_name",
	      res("a.txt:1", "wr/.claude/worktrees/w/", 1, &r) == 1 &&
	      is(&r, "file", "ok") &&
	      res(b, "wr/.claude/worktrees/w/", 1, &r) == 1 &&
	      is(&r, "file", "secret_name"));
	CHECK("tree: .. up into the repo's .claude: outside_project, unread",
	      res("../../x.txt:1", w, 1, &r) == 1 &&
	      is(&r, "file", "outside_project") && r.nlines == 0);
	snprintf(b, sizeof b, "%s/%s/sub/../.kube/config:1", rd, w);
	CHECK("tree: sub/../.kube/config folds to .kube/config: secret_name",
	      res(b, w, 1, &r) == 1 &&
	      is(&r, "file", "secret_name"));
	CHECK("tree: the repo's own root still refuses .claude/ below it",
	      res(".claude/x.txt:1", "wr", 1, &r) == 1 &&
	      is(&r, "file", "secret_name") &&
	      res(".claude/worktrees/w/a.txt:1", "wr", 1, &r) == 1 &&
	      is(&r, "file", "secret_name"));
	/* symlinks: a dir out of the root, a name into a denied dir below it */
	snprintf(b, sizeof b, "%s/wr/.claude", rd);
	snprintf(l, sizeof l, "%s/%s/up", rd, w);
	ok = symlink(b, l) == 0;
	snprintf(l, sizeof l, "%s/%s/k", rd, w);
	ok = ok && symlink(".kube", l) == 0;
	CHECK("tree: a symlinked dir up to the repo's .claude: outside_project",
	      ok && res("up/x.txt:1", w, 1, &r) == 1 &&
	      is(&r, "file", "outside_project") && r.nlines == 0);
	snprintf(b, sizeof b, "%s/%s/k/config:1", rd, w);
	CHECK("tree: a symlinked dir onto the worktree's .kube: secret_name "
	      "(real path below the root)",
	      res(b, w, 1, &r) == 1 &&
	      is(&r, "file", "secret_name") && r.nlines == 0);
	/* a root reached through a symlink that hides the denied dir */
	snprintf(b, sizeof b, "%s/%s", rd, w);
	snprintf(l, sizeof l, "%s/wl", rd);
	CHECK("tree: the worktree reached through a symlink (wl): secret_name, "
	      "the whole real path",
	      symlink(b, l) == 0 && res("a.txt:1", "wl", 1, &r) == 1 &&
	      is(&r, "file", "secret_name") && r.nlines == 0);
	/* a hard link to the repo's .claude/x.txt */
	snprintf(b, sizeof b, "%s/wr/.claude/x.txt", rd);
	snprintf(l, sizeof l, "%s/%s/h.txt", rd, w);
	CHECK("tree: a hard link out of the worktree: outside_project, unread",
	      link(b, l) == 0 && res("h.txt:1", w, 1, &r) == 1 &&
	      is(&r, "file", "outside_project") && r.nlines == 0);
	put("nog/.claude/plain/a.txt", "FAKE\n", 5);
	CHECK("tree: a cwd in a denied dir with no git root: secret_name",
	      res("a.txt:1", "nog/.claude/plain", 1, &r) == 1 &&
	      is(&r, "file", "secret_name"));
	/* the home's denied dirs, whatever the root; ~/.config, ~/Library */
	snprintf(sv, sizeof sv, "%s", h ? h : "");
	snprintf(b, sizeof b, "%s/th", rd);
	setenv("HOME", b, 1);
	put("th/.claude/projects/x/a.txt", "FAKE\n", 5);
	put("th/.claude/plugins/m/a.txt", "FAKE\n", 5);
	put("th/.config/gh/r/a.txt", "FAKE\n", 5);
	put("th/.config/rclone/r.conf", "FAKE\n", 5);
	put("th/.config/x/token.json", "FAKE\n", 5);
	put("th/.config/nvim/init.lua", "FAKE\n", 5);
	put("th/Library/App/s.json", "FAKE\n", 5);
	CHECK("home: a cwd in ~/.claude, no git root: secret_name",
	      res("a.txt:1", "th/.claude/projects/x", 1, &r) == 1 &&
	      is(&r, "file", "secret_name") && r.nlines == 0);
	CHECK("home: a git root in ~/.claude: secret_name (the home's dir, "
	      "whatever the root)",
	      res("a.txt:1", "th/.claude/plugins/m", 1, &r) == 1 &&
	      is(&r, "file", "secret_name") && r.nlines == 0);
	CHECK("home: a git root in ~/.config/gh: secret_name",
	      res("a.txt:1", "th/.config/gh/r", 1, &r) == 1 &&
	      is(&r, "file", "secret_name") && r.nlines == 0);
	CHECK("home: cwd ~/.config, no git root: outside_project, unread",
	      res("x/token.json:1", "th/.config", 1, &r) == 1 &&
	      is(&r, "file", "outside_project") && r.nlines == 0);
	CHECK("home: cwd ~/.config/rclone, no git root: outside_project",
	      res("r.conf:1", "th/.config/rclone", 1, &r) == 1 &&
	      is(&r, "file", "outside_project") && r.nlines == 0);
	CHECK("home: cwd ~/Library/App, no git root: outside_project",
	      res("s.json:1", "th/Library/App", 1, &r) == 1 &&
	      is(&r, "file", "outside_project") && r.nlines == 0);
	CHECK("home: a git root below ~/.config (nvim) is a project: ok",
	      res("init.lua:1", "th/.config/nvim", 1, &r) == 1 &&
	      is(&r, "file", "ok"));
	snprintf(l, sizeof l, "%s/th/.config/.git", rd);
	CHECK("home: a git root at ~/.config itself: outside_project",
	      mkdir(l, 0700) == 0 &&
	      res("x/token.json:1", "th/.config", 1, &r) == 1 &&
	      is(&r, "file", "outside_project"));
	snprintf(b, sizeof b, "%s/TH", rd);
	setenv("HOME", b, 1);
	CHECK("home: HOME given in another case still guards ~/.claude",
	      res("a.txt:1", "th/.claude/plugins/m", 1, &r) == 1 &&
	      is(&r, "file", "secret_name"));
	if (h)
		setenv("HOME", sv, 1);
	else
		unsetenv("HOME");
	/* #205 (QA 1.57.0 MED-D1): only a worktree in .claude/worktrees lifts */
	CHECK("home: the same git root, HOME elsewhere: no worktree, secret_name",
	      res("a.txt:1", "th/.claude/plugins/m", 1, &r) == 1 &&
	      is(&r, "file", "secret_name") && r.nlines == 0);
	/* LOW-14: each name, in a project and by name */
	for (k = 0; low14[k]; k++)
	{
		snprintf(b, sizeof b, "lq/%s", low14[k]);
		put(b, "FAKE\n", 5);
		snprintf(b, sizeof b, "%s/lq/%s:1", rd, low14[k]);
		snprintf(l, sizeof l, "LOW-14: %s: secret_name, unread", low14[k]);
		CHECK(l, xr_secret_name(low14[k]) && res(b, "lq", 1, &r) == 1 &&
		      is(&r, "file", "secret_name") && r.nlines == 0);
	}
	CHECK("LOW-14: settings.xml, properties, hubble.c, op.c, a.keyrings "
	      "are not denied",
	      !xr_secret_name("src/settings.xml") &&
	      !xr_secret_name("app.properties") &&
	      !xr_secret_name(".config/hubble.c") &&
	      !xr_secret_name("op/config") && !xr_secret_name("a.keyrings"));
	dir("cfg/.config");
	put("cfg/.config/x.txt", "FAKE\n", 5);
	CHECK("LOW-14: a project's own .config dir (not the home's) is read",
	      res(".config/x.txt:1", "cfg", 1, &r) == 1 && is(&r, "file", "ok"));
	/* #205 (QA 1.57.0 LOW-D3, LOW-D1) */
	CHECK("LOW-D3: the new names are denied, their neighbours not",
	      xr_secret_name(".zsh_sessions/x.session") &&
	      xr_secret_name("a/.credentials.json") &&
	      xr_secret_name(".TERRAFORMRC") && xr_secret_name("terraform.rc") &&
	      xr_secret_name(".config/github-copilot/apps.json") &&
	      xr_secret_name(".databrickscfg") &&
	      xr_secret_name(".composer/auth.json") &&
	      xr_secret_name("gdm/Xauthority") &&
	      xr_secret_name(".ICEauthority") &&
	      !xr_secret_name(".composer/composer.json") &&
	      !xr_secret_name("main.tf") && !xr_secret_name(".zsh_sessions.c"));
	CHECK("#228: .yarnrc in any part and a bare auth.json, not their kin",
	      xr_secret_name(".yarnrc") && xr_secret_name("a/.YARNRC") &&
	      xr_secret_name("src/auth.json") && xr_secret_name("Auth.JSON") &&
	      !xr_secret_name("yarnrc") && !xr_secret_name("oauth.json") &&
	      !xr_secret_name("auth.json.example") &&
	      !xr_secret_name("auth.json/x.txt"));
	CHECK("LOW-D1: a .git file counts only as \"gitdir: <path>\"",
	      xr_gitfile("gitdir: x\n", 10) && xr_gitfile("gitdir: /a/b", 12) &&
	      !xr_gitfile("gitdir: ", 8) && !xr_gitfile("gitdir: \n", 9) &&
	      !xr_gitfile("gitdir:x", 8) && !xr_gitfile("GITDIR: x", 9) &&
	      !xr_gitfile("", 0) && !xr_gitfile("ref: refs/heads/m", 17));
}

/* QA 1.58.0 NIT-D2: the worktree exception takes a git file only as git
** writes it for a worktree of a repo above it: "gitdir: " into <P>/.git/,
** P the .claude's dir or above, whole or as ../ (no "." or ".." part after
** .git/), and <P>/.git a directory. NIT-D3: a .git that is a symlink to a
** git file in the dir that holds it makes a root, as git takes it; one out
** of that dir, dangling, or to a FIFO does not. Every file holds FAKE. */
static void
t_res_wt(void)
{
	static const char *const mkd[] = {
		"wg", "wg/.git", "wg/.claude", "wg/.claude/worktrees",
		"wg/.claude/worktrees/w", "wg/.claude/worktrees/w/.claude",
		"wg/.claude/worktrees/w/.claude/worktrees",
		"wg/.claude/worktrees/w/.claude/worktrees/y", "wo", "wo/.git",
		"wn", "wn/.claude", "wn/.claude/worktrees", "wn/.claude/worktrees/w",
		"sl", "sl/store", "sl/sub", "so", "so/sub", "sd", "sd/sub", "sf",
		"sf/sub", "sp", "sp/sub", NULL
	};
	static const struct { const char *body, *state, *why; } g[] = {
		{ "gitdir: @/wg/.git/worktrees/w\n", "ok", "whole, into P/.git" },
		{ "gitdir: ../../../.git/worktrees/w\n", "ok", "relative" },
		{ "gitdir: @/wg/.git/worktrees/w\r\n", "ok", "a CR before the LF" },
		{ "gitdir: @/wg/.git/wt/w", "ok", "any dir in .git, no LF" },
		{ "gitdir: /nonexistent/x\n", "secret_name", "pointing nowhere" },
		{ "gitdir: @/wo/.git/worktrees/w\n", "secret_name",
		  "into another repo's .git" },
		{ "gitdir: @/wg/.claude/.git/w\n", "secret_name",
		  "into the .claude" },
		{ "gitdir: ../../.git/w\n", "secret_name", "2 up: in the .claude" },
		{ "gitdir: ../../../.git/../../x\n", "secret_name", "a .. part" },
		{ "gitdir: @/wg/.git/./w\n", "secret_name", "a . part" },
		{ "gitdir: @/wg/.git//w\n", "secret_name", "an empty part" },
		{ "gitdir: @/wg/.git/\n", "secret_name", "the repo's own .git" },
		{ "gitdir: @/wg/.git\n", "secret_name", "no part after .git" },
		{ "gitdir: @/wg/.git/worktrees/w\nx\n", "secret_name",
		  "a second line" },
		{ "gitdir: @/wg/.gitx/w\n", "secret_name", "not .git" },
		{ "gitdir: @/wg/.git/worktrees/w \n", "secret_name",
		  "a space at the end (git keeps it: another dir)" },
		{ NULL, NULL, NULL }
	};
	const char *w = "wg/.claude/worktrees/w";
	char b[PATH_MAX + 64], l[PATH_MAX + 256], body[PATH_MAX + 64];
	struct xr_resolved r;
	const char *at;
	size_t k;
	int ok;

	for (k = 0; mkd[k]; k++)
		dir(mkd[k]);
	put("wg/.claude/worktrees/w/a.txt", "FAKE W\n", 7);
	put("wg/.claude/worktrees/w/.claude/worktrees/y/a.txt", "FAKE Y\n", 7);
	for (k = 0; g[k].body; k++)
	{
		at = strchr(g[k].body, '@');
		snprintf(body, sizeof body, "%.*s%s%s", at ? (int)(at - g[k].body)
		         : (int)strlen(g[k].body), g[k].body, at ? rd : "",
		         at ? at + 1 : "");
		put("wg/.claude/worktrees/w/.git", body, strlen(body));
		snprintf(l, sizeof l, "NIT-D2: a worktree's git file %s: a.txt %s",
		         g[k].why, g[k].state);
		CHECK(l, res("a.txt:1", w, 1, &r) == 1 &&
		      is(&r, "file", g[k].state) &&
		      (strcmp(g[k].state, "ok") ? r.nlines == 0 :
		       r.nlines == 1 && !strcmp(r.line[0], "FAKE W")));
	}
	snprintf(body, sizeof body, "gitdir: %s/wg/.git/worktrees/w\n", rd);
	put("wg/.claude/worktrees/w/.git", body, strlen(body));
	snprintf(body, sizeof body, "gitdir: %s/wg/.git/worktrees/y\n", rd);
	put("wg/.claude/worktrees/w/.claude/worktrees/y/.git", body,
	    strlen(body));
	CHECK("NIT-D2: a nested worktree into its main repo's .git: a.txt ok",
	      res("a.txt:1", "wg/.claude/worktrees/w/.claude/worktrees/y", 1,
	          &r) == 1 && is(&r, "file", "ok"));
	put("wg/.claude/worktrees/w/.claude/worktrees/y/.git",
	    "gitdir: ../../../../../../.git/worktrees/y\n", 42);
	CHECK("NIT-D2: the same, relative (6 up): a.txt ok",
	      res("a.txt:1", "wg/.claude/worktrees/w/.claude/worktrees/y", 1,
	          &r) == 1 && is(&r, "file", "ok"));
	snprintf(body, sizeof body, "gitdir: %s/wn/.git/worktrees/w\n", rd);
	put("wn/.claude/worktrees/w/.git", body, strlen(body));
	put("wn/.claude/worktrees/w/a.txt", "FAKE\n", 5);
	CHECK("NIT-D2: a repo with no .git dir: secret_name",
	      res("a.txt:1", "wn/.claude/worktrees/w", 1, &r) == 1 &&
	      is(&r, "file", "secret_name") && r.nlines == 0);

	/* NIT-D3: .git a symlink to a git file */
	put("sl/store/gf", "gitdir: /x/.git\n", 16);
	put("sl/a.c", "FAKE SL\n", 8);
	snprintf(b, sizeof b, "%s/sl/.git", rd);
	ok = symlink("store/gf", b) == 0;
	snprintf(b, sizeof b, "%s/sl/a.c:1", rd);
	CHECK("NIT-D3: .git a symlink to a git file in its dir: a root (a.c "
	      "from sub ok)", ok && res(b, "sl/sub", 1, &r) == 1 &&
	      is(&r, "file", "ok") && r.nlines == 1 &&
	      !strcmp(r.line[0], "FAKE SL"));
	put("so/a.c", "FAKE\n", 5);
	snprintf(b, sizeof b, "%s/so/.git", rd);
	snprintf(l, sizeof l, "%s/sl/store/gf", rd);
	ok = symlink(l, b) == 0;
	snprintf(b, sizeof b, "%s/so/a.c:1", rd);
	CHECK("NIT-D3: a symlink to a git file out of its dir: no root "
	      "(outside_project)", ok && res(b, "so/sub", 1, &r) == 1 &&
	      is(&r, "file", "outside_project") && r.nlines == 0);
	put("sd/a.c", "FAKE\n", 5);
	snprintf(b, sizeof b, "%s/sd/.git", rd);
	ok = symlink("nonexistent", b) == 0;
	snprintf(b, sizeof b, "%s/sd/a.c:1", rd);
	CHECK("NIT-D3: a dangling .git symlink: no root", ok &&
	      res(b, "sd/sub", 1, &r) == 1 &&
	      is(&r, "file", "outside_project"));
	put("sf/a.c", "FAKE\n", 5);
	snprintf(b, sizeof b, "%s/sf/f", rd);
	ok = mkfifo(b, 0600) == 0;
	snprintf(b, sizeof b, "%s/sf/.git", rd);
	ok = ok && symlink("f", b) == 0;
	snprintf(b, sizeof b, "%s/sf/a.c:1", rd);
	CHECK("NIT-D3: a .git symlink to a FIFO: no root, never opened", ok &&
	      res(b, "sf/sub", 1, &r) == 1 &&
	      is(&r, "file", "outside_project"));
	put("sp/a.c", "FAKE\n", 5);
	put("sp/plain", "ref: refs/heads/m\n", 18);
	snprintf(b, sizeof b, "%s/sp/.git", rd);
	ok = symlink("plain", b) == 0;
	snprintf(b, sizeof b, "%s/sp/a.c:1", rd);
	CHECK("NIT-D3: a .git symlink to a file that is no git file: no root",
	      ok && res(b, "sp/sub", 1, &r) == 1 &&
	      is(&r, "file", "outside_project"));
}

/* A fake git: records its argv and env, then acts as $D/mode says. */
static void
fake_git(void)
{
	char s[4000];
	int n = snprintf(s, sizeof s,
	    "#!/bin/sh\n"
	    "D='%s'\n"
	    "printf '%%s\\n' \"$@\" >> \"$D/argv\"; echo -- >> \"$D/argv\"\n"
	    "/usr/bin/env > \"$D/env\"\n"
	    "m=$(/bin/cat \"$D/mode\")\n"
	    "case \"$*\" in *rev-parse*)\n"
	    "  [ \"$m\" = notrepo ] && { echo false; exit 0; }\n"
	    "  [ \"$m\" = notgit ] && { echo 'fatal: not a git repository (or any"
	    " of the parent directories): .git' >&2; exit 128; }\n"
	    "  [ \"$m\" = dubious ] && { echo 'fatal: detected dubious ownership"
	    " in repository at /x' >&2; exit 128; }\n"
	    "  [ \"$m\" = slowrev ] || { echo true; exit 0; } ;;\n"
	    "*merge-base*)\n"
	    "  case \"$m\" in offhead) exit 1 ;; mberr) exit 128 ;;"
	    " slowmb) exec /bin/sleep 5 ;; esac; exit 0 ;;\n"
	    "*--get-regexp*)\n"
	    "  [ \"$m\" = cfgerr ] && { echo 'fatal: bad config' >&2; exit 3; }\n"
	    "  [ \"$m\" = cfgslow ] && { /bin/sleep 30; exit 0; }\n"
	    "  [ -s \"$D/remotes\" ] || exit 1; /bin/cat \"$D/remotes\"; exit 0 ;;\n"
	    "esac\n"
	    "case \"$m\" in\n"
	    "ok|offhead|mberr|slowmb) printf '0123456789abcdef0123456789abcdef01234567\\000Ann B\\0001700000000"
	    "\\000a subject\\n\\n f | 1 +\\n 1 file changed\\n'; exit 0 ;;\n"
	    "amb) echo 'error: short object ID abcdef1 is ambiguous' >&2; exit 128 ;;\n"
	    "bad) echo \"fatal: bad object\" >&2; exit 128 ;;\n"
	    "unknown) echo \"fatal: ambiguous argument 'abcdef1^{commit}': unknown"
	    " revision or path not in the working tree.\" >&2; exit 128 ;;\n"
	    "tree) echo \"error: abcdef1^{commit}: expected commit type, but the"
	    " object dereferences to tree type\" >&2; exit 128 ;;\n"
	    "flood) /usr/bin/yes | /usr/bin/head -c 10000000; "
	    "/usr/bin/yes e | /usr/bin/head -c 10000000 >&2; exit 0 ;;\n"
	    "slow|slowrev) echo $$ > \"$D/pid\"; /bin/sleep 30 & /bin/sleep 30 ;;\n"
	    "fds) '%s' --fds > \"$D/fds\"; exit 1 ;;\n"
	    "stuck) echo $$ > \"$D/pid\"; exec '%s' --stuck ;;\n"
	    "kidholds) (trap '' TERM; exec /bin/sleep 30) & echo $! > \"$D/kid\";"
	    " exit 0 ;;\n"
	    "kidbg) (exec /bin/sleep 30) > /dev/null 2>&1 & echo $! > \"$D/kid\";"
	    " printf '0123456789abcdef0123456789abcdef01234567\\000A\\0001700000000"
	    "\\000s\\n'; exit 0 ;;\n"
	    "esac\n", rd, self, self);

	put("git", s, (size_t)n);
	snprintf(s, sizeof s, "%s/git", rd);
	chmod(s, 0700);
}

static void
mode(const char *m)
{
	put("mode", m, strlen(m));
	put("argv", "", 0);
}

static char *
slurp(const char *rel)
{
	static char b[8192];
	char p[PATH_MAX + 64];
	FILE *f;
	size_t n = 0;

	snprintf(p, sizeof p, "%s/%s", rd, rel);
	if ((f = fopen(p, "r")))
	{
		n = fread(b, 1, sizeof b - 1, f);
		fclose(f);
	}
	b[n] = '\0';
	return b;
}

static void
t_res_git(void)
{
	char git[PATH_MAX], cwd[PATH_MAX], want[4000], gb[PATH_MAX], *e;
	const char *probe[3] = {"/nonexistent/git", git, NULL};
	const char *none[2] = {"/nonexistent/git", NULL};
	struct xr_resolved r;
	struct xr_span sp;
	unsigned long s0;
	long long t0;
	pid_t pid;
	int k;

	snprintf(git, sizeof git, "%s/git", rd);
	snprintf(cwd, sizeof cwd, "%s/proj", rd);
	fake_git();
#ifdef __APPLE__
	CHECK("git probe: never /usr/bin/git on macOS",
	      !xr_git_bin(gb, sizeof gb) || strcmp(gb, "/usr/bin/git"));
#endif
	xr_git_probe = none;
	s0 = xr_res_spawned;
	CHECK("git: none found: no_git, \"git is not installed\", 0 spawns",
	      res("abcdef1", "proj", 1, &r) == 1 && is(&r, "commit", "no_git") &&
	      !strcmp(r.title, "git is not installed") && xr_res_spawned == s0);
	xr_git_probe = probe;
	CHECK("git probe: the first executable in order",
	      xr_git_bin(gb, sizeof gb) && !strcmp(gb, git));
	mode("ok");
	s0 = xr_res_spawned;
	CHECK("git: an ended session: ended, \"Session ended\", 0 spawns",
	      res("abcdef1", "proj", 0, &r) == 1 && is(&r, "commit", "ended") &&
	      !strcmp(r.title, "Session ended") &&
	      !strcmp(r.subtitle, "abcdef1") && xr_res_spawned == s0);
	memset(&sp, 0, sizeof sp);
	sp.shape = XR_COMMIT;
	snprintf(sp.key, sizeof sp.key, "commit:abcdef1");
	for (k = 0; k < 4; k++)
	{
		static const char *const bad[] = {"ABCDEF1", "-cfoo=1", "abc",
		                                  "abcdef1 x"};

		snprintf(sp.full, sizeof sp.full, "%s", bad[k]);
		CHECK("git: a SHA not 7-40 lowercase hex never spawns",
		      xr_res_ref(&sp, bad[k], cwd, 1, &r) == 0 &&
		      xr_res_spawned == s0);
	}
	CHECK("git: ok: subject, \"author \xc2\xb7 age \xc2\xb7 short\", the stat",
	      res("abcdef1234", "proj", 1, &r) == 1 && is(&r, "commit", "ok") &&
	      !strcmp(r.title, "a subject") && r.nlines == 2 &&
	      !strcmp(r.line[0], " f | 1 +") &&
	      !strncmp(r.subtitle, "Ann B \xc2\xb7 ", 8) &&
	      strstr(r.subtitle, "d ago \xc2\xb7 0123456 \xc2\xb7 on HEAD") &&
	      xr_res_spawned == s0 + 3);
	snprintf(want, sizeof want,
	         "--no-pager\n-c\ncore.fsmonitor=\n-c\ncore.hooksPath=/dev/null\n"
	         "-c\nprotocol.allow=never\n-c\ndiff.external=\n-c\ncolor.ui=never\n"
	         "-c\nlog.showSignature=false\n-C\n%s\nrev-parse\n"
	         "--is-inside-work-tree\n--\n"
	         "--no-pager\n-c\ncore.fsmonitor=\n-c\ncore.hooksPath=/dev/null\n"
	         "-c\nprotocol.allow=never\n-c\ndiff.external=\n-c\ncolor.ui=never\n"
	         "-c\nlog.showSignature=false\n-C\n%s\nshow\n--no-color\n"
	         "--no-ext-diff\n--no-textconv\n--stat=80\n--stat-count=14\n"
	         "--format=%%H%%x00%%an%%x00%%at%%x00%%s\n--end-of-options\n"
	         "abcdef1234^{commit}\n--\n"
	         "--no-pager\n-c\ncore.fsmonitor=\n-c\ncore.hooksPath=/dev/null\n"
	         "-c\nprotocol.allow=never\n-c\ndiff.external=\n-c\ncolor.ui=never\n"
	         "-c\nlog.showSignature=false\n-C\n%s\nmerge-base\n"
	         "--is-ancestor\n--end-of-options\nabcdef1234^{commit}\nHEAD\n--\n",
	         cwd, cwd, cwd);
	CHECK("git: argv exactly 8.3's (plus log.showSignature=false), the SHA "
	      "after --end-of-options", !strcmp(slurp("argv"), want));
	mode("offhead");
	CHECK("git #502: merge-base exits 1: \" \xc2\xb7 not on HEAD\"",
	      res("abcdef1234", "proj", 1, &r) == 1 && is(&r, "commit", "ok") &&
	      strstr(r.subtitle, "0123456 \xc2\xb7 not on HEAD"));
	mode("mberr");
	CHECK("git #502: merge-base fails (no HEAD): ok, neither said",
	      res("abcdef1234", "proj", 1, &r) == 1 && is(&r, "commit", "ok") &&
	      !strstr(r.subtitle, "HEAD"));
	/* QA LOW-UO2: a slow merge-base holds light for 300 ms, --full for 3 s */
	{
		struct xr_scan *x;
		struct xr_span lsp;
		char *ob = NULL;
		size_t obl = 0;
		FILE *of = open_memstream(&ob, &obl);
		int ok, mb;

		mode("slowmb");
		memset(&lsp, 0, sizeof lsp);
		lsp.shape = XR_COMMIT;
		snprintf(lsp.key, sizeof lsp.key, "commit:abcdef1234");
		snprintf(lsp.full, sizeof lsp.full, "abcdef1234");
		/* rev-parse and show must be done inside light's shared 300 ms
		** for merge-base to start; a busy machine that stalls them past
		** it gives no line, not this row's subject: only then is it run
		** again (#956), at most 20 times */
		for (k = 0, mb = 0, x = NULL; of && k < 20 && !mb; k++)
		{
			xr_scan_free(x);
			put("argv", "", 0);
			x = xr_scan_new(of, "k", "s", "", 1, 0, 0, 300, xr_now_ms());
			t0 = xr_now_ms();
			if (x)
				xr_scan_light(x, &lsp, "abcdef1234", cwd, 1);
			t0 = xr_now_ms() - t0;
			mb = strstr(slurp("argv"), "merge-base") != NULL;
		}
		if (of)
			fflush(of);
		/* 2 s: CI-load headroom, still under the 3 s full deadline this
		 * guards; #UQ1's 1 s catches a 1200 ms light deadline instead */
		ok = x && mb && t0 < 2000 && ob &&
		     strstr(ob, "\"state\":\"ok\"") && strstr(ob, "a subject") &&
		     !strstr(ob, "HEAD");
		CHECK("git #UO2: a slow merge-base: light is back in under 2 s, "
		      "the ok line, no on/not-on-HEAD label", ok);
		if (!ok)
			printf("       merge-base %s, %lld ms, %d tries, said [%s]\n",
			       mb ? "ran" : "never ran", t0, k, ob ? ob : "");
		xr_scan_free(x);
		if (of)
			fclose(of);
		free(ob);
		/* the row needs rev-parse and show done inside the shared 3 s so
		** merge-base starts (the fake logs its argv first); a runner that
		** stalls them past it gets the product's own timeout, not this
		** row's subject: only then is it run again, at most 3 times */
		for (k = 0, mb = 0; k < 3 && !mb; k++)
		{
			put("argv", "", 0);
			t0 = xr_now_ms();
			ok = res("abcdef1234", "proj", 1, &r);
			t0 = xr_now_ms() - t0;
			mb = strstr(slurp("argv"), "merge-base") != NULL;
		}
		ok = ok && mb;
		CHECK("git #UO2: a slow merge-base: --full keeps the 3 s deadline",
		      ok == 1 && is(&r, "commit", "ok") &&
		      !strstr(r.subtitle, "HEAD") && t0 >= XR_GIT_MS - 50);
		if (ok != 1 || t0 < XR_GIT_MS - 50 || !is(&r, "commit", "ok"))
			printf("       state %s, subtitle \"%s\", %lld ms, %d tries\n",
			       r.state ? r.state : "(none)", r.subtitle, t0, k);
	}
	/* QA LOW-UQ1: a slow rev-parse holds light for ~300 ms, --full for 3 s */
	{
		struct xr_scan *x;
		struct xr_span lsp;
		char *ob = NULL;
		size_t obl = 0;
		FILE *of = open_memstream(&ob, &obl);

		mode("slowrev");
		put("pid", "", 0);
		memset(&lsp, 0, sizeof lsp);
		lsp.shape = XR_COMMIT;
		snprintf(lsp.key, sizeof lsp.key, "commit:abcdef1234");
		snprintf(lsp.full, sizeof lsp.full, "abcdef1234");
		x = of ? xr_scan_new(of, "k", "s", "", 1, 0, 0, 300, xr_now_ms())
		       : NULL;
		t0 = xr_now_ms();
		if (x)
			xr_scan_light(x, &lsp, "abcdef1234", cwd, 1);
		t0 = xr_now_ms() - t0;
		CHECK("git #UQ1: a slow rev-parse: light is back in under 1 s "
		      "(one 300 ms deadline for every git call)", x && t0 < 1000);
		xr_scan_free(x);
		if (of)
			fclose(of);
		free(ob);
		t0 = xr_now_ms();
		CHECK("git #UQ1: a slow rev-parse: --full still times out at 3 s",
		      res("abcdef1234", "proj", 1, &r) == 1 &&
		      is(&r, "commit", "timeout") && xr_now_ms() - t0 >= XR_GIT_MS - 50);
	}
	mode("ok");
	e = slurp("env");
	{
		static const char *const env[] = {
			"GIT_CONFIG_NOSYSTEM=1\n", "GIT_CONFIG_GLOBAL=/dev/null\n",
			"GIT_OPTIONAL_LOCKS=0\n", "GIT_TERMINAL_PROMPT=0\n",
			"GIT_NO_LAZY_FETCH=1\n", "PATH=/usr/bin:/bin\n",
			"LANG=en_US.UTF-8\n", "HOME=", NULL
		};
		int all = 1, extra = 0;
		char *l;

		for (k = 0; env[k]; k++)
			all &= strstr(e, env[k]) != NULL;
		/* what /bin/sh adds itself */
		for (l = e; *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : l + strlen(l))
			if (strncmp(l, "GIT_", 4) && strncmp(l, "PATH=", 5) &&
			    strncmp(l, "LANG=", 5) && strncmp(l, "HOME=", 5) &&
			    strncmp(l, "PWD=", 4) && strncmp(l, "SHLVL=", 6) &&
			    strncmp(l, "_=", 2) && strncmp(l, "OLDPWD=", 7) &&
			    strncmp(l, "__CF_USER_TEXT_ENCODING=", 24))
				extra = 1;
		CHECK("git: env exactly 8.3's list, nothing else inherited",
		      all && !extra && !strstr(e, "GIT_CONFIG_PARAMETERS"));
		if (!all || extra)
			printf("%s\n", e);
	}
	CHECK("git: a 40-hex SHA reaches git whole, ^{commit} after it",
	      res("0123456789abcdef0123456789abcdef01234567", "proj", 1, &r) == 1 &&
	      is(&r, "commit", "ok") &&
	      strstr(slurp("argv"), "\n--end-of-options\n"
	             "0123456789abcdef0123456789abcdef01234567^{commit}\n--\n"));
	mode("notrepo");
	CHECK("git: rev-parse says false: not_repo, show never runs",
	      res("abcdef1", "proj", 1, &r) == 1 && is(&r, "commit", "not_repo") &&
	      !strcmp(r.title, "Not in a git repository") &&
	      !strstr(slurp("argv"), "show\n"));
	mode("amb");
	CHECK("git: \"is ambiguous\": ambiguous",
	      res("abcdef1", "proj", 1, &r) == 1 && is(&r, "commit", "ambiguous") &&
	      !strcmp(r.title, "Ambiguous short SHA"));
	mode("unknown");
	CHECK("git: \"unknown revision\": not_commit, named by the git root",
	      res("abcdef1", "proj/src", 1, &r) == 1 &&
	      is(&r, "commit", "not_commit") &&
	      !strcmp(r.title, "Not a commit in proj"));
	mode("tree");
	CHECK("git: \"expected commit type\" (a tree SHA): not_commit",
	      res("abcdef1", "proj", 1, &r) == 1 &&
	      is(&r, "commit", "not_commit") &&
	      !strcmp(r.title, "Not a commit in proj"));
	/* LOW-4: a git that failed otherwise is no line, never a wrong state */
	mode("bad");
	CHECK("git: show fails otherwise (\"bad object\"): no line",
	      res("abcdef1", "proj/src", 1, &r) == 0);
	mode("notgit");
	CHECK("git: rev-parse's \"not a git repository\": not_repo",
	      res("abcdef1", "proj", 1, &r) == 1 && is(&r, "commit", "not_repo"));
	mode("dubious");
	CHECK("git: rev-parse fails otherwise (dubious ownership): no line, "
	      "show never runs", res("abcdef1", "proj", 1, &r) == 0 &&
	      !strstr(slurp("argv"), "show\n"));
	/* LOW-1: a commit URL answers only in a clone of its repo */
	mode("ok");
	put("remotes", "", 0);
	s0 = xr_res_spawned;
	CHECK("git: a commit URL, no remote: not_commit, show never runs",
	      res("https://github.com/o/r/commit/abcdef1234", "proj", 1, &r) == 1
	      && is(&r, "commit", "not_commit") &&
	      !strcmp(r.title, "Not a commit in proj") &&
	      xr_res_spawned == s0 + 2 && !strstr(slurp("argv"), "show\n"));
	snprintf(want, sizeof want, "-C\n%s\nconfig\n-z\n--get-regexp\n"
	         "^(remote\\..*\\.url|url\\..*\\.insteadof)$\n--\n", cwd);
	CHECK("git: the URL's remotes: config -z --get-regexp, same flags",
	      strstr(slurp("argv"), want) != NULL);
	{
		static const char rm[] = "remote.up.url\nhttps://github.com/o/r2\0"
			"remote.origin.url\nhttps://github.com/x/r.git\0";

		put("remotes", rm, sizeof rm - 1);
	}
	put("argv", "", 0);
	s0 = xr_res_spawned;
	CHECK("git: a commit URL, other repos' remotes: not_commit, show never "
	      "runs", res("https://github.com/o/r/commit/abcdef1234", "proj", 1,
	                  &r) == 1 && is(&r, "commit", "not_commit") &&
	      xr_res_spawned == s0 + 2 && !strstr(slurp("argv"), "show\n"));
	put("argv", "", 0);
	s0 = xr_res_spawned;
	CHECK("git: a commit URL with a full 40-hex SHA, no matching remote: "
	      "resolves as a bare SHA, config never runs",
	      res("https://github.com/o/r/commit/"
	          "0123456789abcdef0123456789abcdef01234567", "proj", 1, &r) == 1
	      && is(&r, "commit", "ok") && xr_res_spawned == s0 + 3 &&
	      !strstr(slurp("argv"), "--get-regexp"));
	{
		static const char rm[] = "remote.up.url\nhttps://github.com/o/r2\0"
			"remote.origin.url\ngit@github.com:O/R.git\0";

		put("remotes", rm, sizeof rm - 1);
	}
	s0 = xr_res_spawned;
	CHECK("git: a commit URL, a remote names it: ok, 4 spawns",
	      res("https://github.com/o/r/commit/abcdef1234", "proj", 1, &r) == 1
	      && is(&r, "commit", "ok") && xr_res_spawned == s0 + 4 &&
	      strstr(slurp("argv"), "abcdef1234^{commit}\n"));
	{
		static const char rm[] = "remote.origin.url\n"
			"https://x-access-token:ghp_FAKE179SECRET@github.com/o/r.git\0";

		put("remotes", rm, sizeof rm - 1);
	}
	CHECK("git: a remote with userinfo matches; no byte of it in the block",
	      res("https://github.com/o/r/commit/abcdef1234", "proj", 1, &r) == 1
	      && is(&r, "commit", "ok") && !strstr(r.title, "FAKE179") &&
	      !strstr(r.subtitle, "FAKE179") && !strstr(r.subtitle, "x-access") &&
	      (r.nlines < 1 || !strstr(r.line[0], "FAKE179")) &&
	      (r.nlines < 2 || !strstr(r.line[1], "FAKE179")));
	mode("cfgerr");
	CHECK("git: config fails: no line",
	      res("https://github.com/o/r/commit/abcdef1234", "proj", 1, &r) == 0);
	mode("cfgslow");
	t0 = xr_now_ms();
	CHECK("git: config times out: no line, never the timeout state",
	      res("https://github.com/o/r/commit/abcdef1234", "proj", 1, &r) == 0
	      && xr_now_ms() - t0 >= XR_GIT_MS - 50);
	put("remotes", "", 0);
	CHECK("git: a relative or empty cwd: not_repo, no spawn",
	      (s0 = xr_res_spawned, 1) &&
	      xr_ref_parse("abcdef1", NULL, &sp) &&
	      xr_res_ref(&sp, "abcdef1", "", 1, &r) == 1 &&
	      is(&r, "commit", "not_repo") && xr_res_spawned == s0);
	mode("fds");
	put("fds", "", 0);
	{
		/* an fd of ours without CLOEXEC; the probe execs, so the shell's
		** own close-on-exec fds are gone there: what it sees came from us */
		int x = open("/dev/null", O_RDONLY);

		CHECK("git: no fd of the querying process reaches git (one without "
		      "CLOEXEC open), only 0 1 2",
		      x >= 3 && self[0] && res("abcdef1", "proj", 1, &r) == 0 &&
		      !strcmp(slurp("fds"), "0 1 2\n"));
		if (strcmp(slurp("fds"), "0 1 2\n"))
			printf("  fds: [%s] fd %d\n", slurp("fds"), x);
		if (x >= 0)
			close(x);
	}
	mode("flood");
	t0 = xr_now_ms();
	CHECK("git: a 10 MB flood on both pipes is drained, git exits, no "
	      "block from it", res("abcdef1", "proj", 1, &r) == 0 &&
	      xr_now_ms() - t0 < XR_GIT_MS);
	for (k = 0; k < 2; k++)
	{
		mode(k ? "slowrev" : "slow");
		put("pid", "", 0);
		t0 = xr_now_ms();
		CHECK(k ? "git: a slow rev-parse: timeout" :
		      "git: a slow show: timeout, \"git timed out after 3 s\"",
		      res("abcdef1", "proj", 1, &r) == 1 &&
		      is(&r, "commit", "timeout") &&
		      !strcmp(r.title, "git timed out after 3 s"));
		t0 = xr_now_ms() - t0;
		CHECK("git: the timeout is 3 s (one deadline for both runs)",
		      t0 >= XR_GIT_MS - 50 && t0 < XR_GIT_MS + 1500);
		pid = (pid_t)atoi(slurp("pid"));
		t0 = xr_now_ms();
		while (pid > 0 && !(kill(-pid, 0) == -1 && errno == ESRCH) &&
		       xr_now_ms() - t0 < 5000)
			usleep(10000);
		CHECK("git: the timeout ends git's whole group (kill(-pgid, 0): ESRCH)",
		      pid > 0 && kill(-pid, 0) == -1 && errno == ESRCH);
	}
	/* LOW-3: a git that outlives SIGKILL holds dch at most 1 s past the
	** grace, then is left (here reaped by the test) */
	mode("stuck");
	put("pid", "", 0);
	t0 = xr_now_ms();
	CHECK("git: a git SIGKILL cannot end: timeout, by 3 s + 1 s grace + 1 s",
	      res("abcdef1", "proj", 1, &r) == 1 && is(&r, "commit", "timeout") &&
	      xr_now_ms() - t0 < XR_GIT_MS + 2500);
	if ((pid = (pid_t)atoi(slurp("pid"))) > 0)
	{
		kill(pid, SIGKILL);
		(void)waitpid(pid, NULL, 0);
	}
	/* QA 1.57.0 LOW-D4: what git leaves in its group, holding a pipe (the
	** timeout) or not (git exited 0), ends with it */
	for (k = 0; k < 2; k++)
	{
		int n = 0, ok;

		/* a busy machine can stall the fakes past the 3 s before one
		** has a kid: only then again (#956), at most 5 times */
		do
		{
			mode(k ? "kidbg" : "kidholds");
			put("kid", "", 0);
			t0 = xr_now_ms();
			ok = res("abcdef1", "proj", 1, &r) == 1 &&
			     is(&r, "commit", k ? "ok" : "timeout");
			t0 = xr_now_ms() - t0;
			pid = (pid_t)atoi(slurp("kid"));
		} while (pid <= 0 && ++n < 5);
		CHECK(k ? "git: a kid git left behind, its pipes closed: ok" :
		      "git: the leader exits, its kid holds the pipe: timeout", ok);
		if (!ok || pid <= 0)
			printf("       state %s, title \"%s\", kid %ld, %lld ms, "
			       "%d without a kid\n", r.state ? r.state : "(none)",
			       r.title, (long)pid, t0, n);
		t0 = xr_now_ms();
		while (pid > 0 && !(kill(pid, 0) == -1 && errno == ESRCH) &&
		       xr_now_ms() - t0 < 2000)
			usleep(10000);
		CHECK(k ? "git: ... and that kid is ended with git's group" :
		      "git: ... and that kid (it ignores SIGTERM) is ended",
		      pid > 0 && kill(pid, 0) == -1 && errno == ESRCH);
		if (pid > 0)
			kill(pid, SIGKILL);	/* base: the sleep this test started */
	}
	/* 3.7: SIGTERM to the querying process takes git's group with it */
	mode("slow");
	put("pid", "", 0);
	if ((pid = fork()) == 0)
	{
		(void)res("abcdef1", "proj", 1, &r);
		_exit(0);
	}
	{
		pid_t g = 0;
		int st = 0;

		t0 = xr_now_ms();
		while (pid > 0 && !(g = (pid_t)atoi(slurp("pid"))) &&
		       xr_now_ms() - t0 < 10000)
			usleep(10000);
		usleep(50000);	/* the slow show itself, past the pid write */
		if (pid > 0)
			kill(pid, SIGTERM);
		if (pid > 0)
			waitpid(pid, &st, 0);
		/* killed at once; EPERM while init holds the zombies, then gone */
		t0 = xr_now_ms();
		while (g > 0 && !(kill(-g, 0) == -1 && errno == ESRCH) &&
		       xr_now_ms() - t0 < 15000)
			usleep(10000);
		CHECK("git: SIGTERM ends the querying process, git's group with it",
		      g > 0 && WIFSIGNALED(st) && WTERMSIG(st) == SIGTERM &&
		      kill(-g, 0) == -1 && errno == ESRCH);
	}
	xr_git_probe = NULL;
}

static void
t_res_parse(void)
{
	struct xr_resolved r;
	char b[4000];
	size_t n, k;

	n = (size_t)snprintf(b, sizeof b, "%s", "0123456789abcdef0123456789abcdef"
	                     "01234567");
	memcpy(b + n, "\0A\0" "100\0sub\xff\n\n", 13);
	n += 13;
	for (k = 0; k < 16; k++)
		n += (size_t)snprintf(b + n, sizeof b - n, " f%zu | 1 +\n", k);
	n += (size_t)snprintf(b + n, sizeof b - n, " 16 files changed\n");
	CHECK("git parse: past 14 stat lines, the first 13 and the summary",
	      xr_git_parse(b, n, 100 + 7200, &r) == 1 && r.nlines == 14 &&
	      !strcmp(r.line[12], " f12 | 1 +") &&
	      !strcmp(r.line[13], " 16 files changed") &&
	      !strcmp(r.title, "sub\xef\xbf\xbd") &&
	      !strcmp(r.subtitle, "A \xc2\xb7 2h ago \xc2\xb7 0123456"));
	CHECK("git parse: age now, minutes, days",
	      xr_git_parse(b, n, 100, &r) && strstr(r.subtitle, " now ") &&
	      xr_git_parse(b, n, 100 + 300, &r) && strstr(r.subtitle, "5m ago") &&
	      xr_git_parse(b, n, 100 + 3 * 86400, &r) &&
	      strstr(r.subtitle, "3d ago"));
	/* git config -z: "<key>\n<value>\0" (QA 1.57.0 NIT-D1) */
#define GR(s) xr_git_remote(s, sizeof s - 1, "o/r")
	CHECK("git remote: https, /, ssh, scp form, a token, case, 2nd entry",
	      GR("remote.o.url\nhttps://github.com/o/r.git\0") &&
	      GR("remote.o.url\nhttps://github.com/o/r/\0") &&
	      GR("remote.o.url\nhttps://github.com/o/r.git/\0") &&
	      GR("remote.o.url\nSSH://git@GitHub.com/O/R\0") &&
	      GR("remote.o.url\ngit@github.com:o/r.git\0") &&
	      GR("remote.o.url\nhttps://u:t@github.com/o/r\0") &&
	      GR("remote.a.url\nx\0remote.b.url\nhttps://github.com/o/r\0") &&
	      GR("remote.a b.url\nhttps://github.com/o/r\0"));
	CHECK("git remote: another repo, owner, host, a path, a cut: no",
	      !GR("remote.o.url\nhttps://github.com/o/r2\0") &&
	      !GR("remote.o.url\nhttps://github.com/x/r\0") &&
	      !GR("remote.o.url\nhttps://github.com/o/r.git2\0") &&
	      !GR("remote.o.url\nhttps://github.com/o/r/x\0") &&
	      !GR("remote.o.url\nhttps://notgithub.com/o/r\0") &&
	      !GR("remote.o.url\nhttps://e.com/github.com/o/r\0") &&
	      !GR("remote.o.url\nhttps://github.com.e/o/r\0") &&
	      !GR("remote.o.url\nhttps://github.com:o/r\0") &&
	      !GR("remote.o.url\nhttps://github.com/o/r") &&
	      !GR("remote.o.url\0") && !GR("github.com/o/r") && !GR(""));
	CHECK("git remote: github.com further in than the host: no (NIT-D1)",
	      !GR("remote.o.url\nhttps://evil.com//github.com/o/r\0") &&
	      !GR("remote.o.url\nhttps://evil.com/x@github.com/o/r\0") &&
	      !GR("remote.o.url\nhttps://evil.com/?u=//github.com/o/r\0") &&
	      !GR("remote.o.url\nhttps://evil.com/x git@github.com:o/r\0") &&
	      !GR("remote.o.url\n\ngit@github.com:o/r\0") &&
	      !GR("remote.//github.com/o/r.url\nhttps://e.com/\0"));
	CHECK("git remote: github.com outside the authority: no (LOW-X7)",
	      !GR("remote.o.url\nhttps://evil.com?@github.com/o/r\0") &&
	      !GR("remote.o.url\nhttps://evil.com#@github.com/o/r\0") &&
	      !GR("remote.o.url\nevil.com:x@github.com:o/r\0") &&
	      !GR("remote.o.url\nhttps://github.com@evil.com/o/r\0") &&
	      !GR("remote.o.url\nhttps://github.com:x@evil.com/o/r\0") &&
	      !GR("remote.o.url\nhttps://a@b@github.com/o/r\0") &&
	      !GR("remote.o.url\nhttps://evilgithub.com/o/r\0") &&
	      !GR("remote.o.url\nevilgithub.com:o/r\0") &&
	      !GR("remote.o.url\nhttps://github.com.evil.com/o/r\0") &&
	      !GR("remote.o.url\ngit@github.com.evil.com:o/r\0") &&
	      !GR("remote.o.url\nhttps://github.com:44x/o/r\0") &&
	      !GR("remote.o.url\nx/y@github.com:o/r\0"));
	CHECK("git remote: http, git, a port, any host case: yes (NIT-X1)",
	      GR("remote.o.url\nhttp://github.com/o/r\0") &&
	      GR("remote.o.url\ngit://github.com/o/r.git\0") &&
	      GR("remote.o.url\nHTTPS://GitHub.com/o/r\0") &&
	      GR("remote.o.url\nhttps://github.com:443/o/r\0") &&
	      GR("remote.o.url\nssh://git@github.com:22/o/r.git\0") &&
	      GR("remote.o.url\nssh://git@github.com/o/r\0") &&
	      GR("remote.o.url\ngithub.com:o/r.git/\0"));
	CHECK("git remote: an empty port, git+ssh, ssh+git: yes (NIT-X2)",
	      GR("remote.o.url\nhttps://github.com:/o/r\0") &&
	      GR("remote.o.url\nssh://github.com:/o/r\0") &&
	      GR("remote.o.url\ngit+ssh://git@github.com/o/r\0") &&
	      GR("remote.o.url\nSSH+GIT://github.com:22/o/r.git\0") &&
	      !GR("remote.o.url\ngit+ssh://evil.com?@github.com/o/r\0") &&
	      !GR("remote.o.url\nhttps://github.com::/o/r\0") &&
	      !GR("remote.o.url\ngit+https://github.com/o/r\0"));
	CHECK("git remote: url.<base>.insteadOf, the longest prefix, once: "
	      "git's URL (LOW-X15)",
	      !GR("remote.o.url\nhttps://github.com/o/r\0"
	          "url.https://evil.com/.insteadof\nhttps://github.com/\0") &&
	      !GR("url.https://evil.com/.insteadof\nhttps://github.com/\0"
	          "remote.o.url\nhttps://github.com/o/r\0") &&
	      GR("url.https://github.com/.insteadof\ngh:\0"
	         "remote.o.url\ngh:o/r\0") &&
	      !GR("url.https://github.com/.insteadof\nhttps://\0"
	          "url.https://evil.com/.insteadof\nhttps://github.com/\0"
	          "remote.o.url\nhttps://github.com/o/r\0") &&
	      GR("url.https://evil.com/.insteadof\nhttps://\0"
	         "url.https://github.com/.insteadof\nhttps://github.com/\0"
	         "remote.o.url\nhttps://github.com/o/r\0") &&
	      GR("url.https://evil.com/.insteadof\nhttps://github.com/o/r2\0"
	         "remote.o.url\nhttps://github.com/o/r\0") &&
	      !GR("url.https://github.com/.insteadof\ngh:\0"
	          "url.gh:.insteadof\nhttps://github.com/\0"
	          "remote.o.url\nhttps://github.com/o/r\0") &&
	      !GR("url..insteadof\nhttps://\0"
	          "remote.o.url\nhttps://github.com/o/r\0") &&
	      !GR("url.https://evil.com/.insteadof\n\0"
	          "remote.o.url\nhttps://github.com/o/r\0") &&
	      GR("url.https://evil.com/.pushinsteadof\nhttps://github.com/\0"
	         "remote.o.url\nhttps://github.com/o/r\0"));
	CHECK("git remote: an empty insteadOf starts every URL, a tie goes to "
	      "the base git read first, past 64 rules none (LOW-X20)",
	      !GR("url.https://evil.com/.insteadof\n\0"
	          "url.https://github.com/.insteadof\n\0"
	          "remote.o.url\nhttps://github.com/o/r\0") &&
	      GR("url..insteadof\n\0"
	         "url.https://evil.com/.insteadof\n\0"
	         "remote.o.url\nhttps://github.com/o/r\0") &&
	      GR("url.https://evil.com/.insteadof\n\0"
	         "url.https://github.com/.insteadof\nhttps://github.com/\0"
	         "remote.o.url\nhttps://github.com/o/r\0") &&
	      !GR("url.https://evil.com/.insteadof\ny:\0"
	          "url.https://github.com/.insteadof\nx:\0"
	          "url.https://evil.com/.insteadof\nx:\0"
	          "remote.o.url\nx:o/r\0") &&
	      GR("url.https://github.com/.insteadof\ny:\0"
	         "url.https://evil.com/.insteadof\nx:\0"
	         "url.https://github.com/.insteadof\nx:\0"
	         "remote.o.url\nx:o/r\0") &&
	      GR("url.https://github.com/.insteadof\nx:\0"
	         "url.https://github.com/.insteadof\nx:\0"
	         "remote.o.url\nx:o/r\0"));
	{
		char big[64 * 32 + 64];
		int i, bn = 0;

		for (i = 0; i < 65; i++)
			bn += snprintf(big + bn, sizeof big - (size_t)bn,
			               "url.u%d.insteadof\nq%d", i, i) + 1;
		bn += snprintf(big + bn, sizeof big - (size_t)bn,
		               "remote.o.url\nhttps://github.com/o/r") + 1;
		CHECK("git remote: 64 insteadOf rules read, a 65th: no match",
		      !xr_git_remote(big, (size_t)bn, "o/r") &&
		      xr_git_remote(big + strlen(big) + 1,
		                    (size_t)bn - strlen(big) - 1, "o/r"));
	}
	CHECK("git remote: scp path with ':' or '@', empty owner or repo, "
	      "3 segments: no",
	      !GR("remote.o.url\ngit@github.com:o/r:x\0") &&
	      !GR("remote.o.url\ngit@github.com:o@r\0") &&
	      !GR("remote.o.url\ngit@github.com:x@github.com:o/r\0") &&
	      !GR("remote.o.url\nhttps://github.com//r\0") &&
	      !GR("remote.o.url\nhttps://github.com/o/\0") &&
	      !GR("remote.o.url\ngit@github.com:/r\0") &&
	      !GR("remote.o.url\nhttps://github.com/x/o/r\0") &&
	      !GR("remote.o.url\nhttps://github.com/o/r/x.git\0"));
	CHECK("git remote: a value with an escaped newline is one URL: no",
	      !GR("remote.x.url\nhttps://evil/x\nremote.y.url "
	          "https://github.com/o/r\0") &&
	      !GR("remote.x.url\nhttps://evil/x\nhttps://github.com/o/r\0") &&
	      !GR("remote.o.url https://github.com/o/r\n"));
#undef GR
	CHECK("git parse: a short hash, a missing field, a non-digit time: no",
	      !xr_git_parse("abc\0A\0" "1\0s\n", 10, 0, &r) &&
	      !xr_git_parse(b, 45, 0, &r) &&
	      !xr_git_parse("0123456789abcdef0123456789abcdef01234567\0A\0x\0s",
	                    46, 0, &r));
}

/* The git messages res_commit keys on, pinned against every git the probe
** can pick on this host (QA 1.55.0 LOW-4 ruling): a later wording change
** must show here, and in dch it degrades to no line, never a wrong state. */
static void
t_res_git_pin(void)
{
#ifdef __APPLE__
	static const char *const cand[] = {
		"/Library/Developer/CommandLineTools/usr/bin/git",
		"/var/db/xcode_select_link",
		"/Applications/Xcode.app/Contents/Developer/usr/bin/git",
		"/opt/homebrew/bin/git", "/usr/local/bin/git"
	};
#else
	static const char *const cand[] = {"/usr/bin/git", "/usr/local/bin/git"};
#endif
	static char seen[5][PATH_MAX], cmd[4 * PATH_MAX];
	char gb[PATH_MAX], rp[PATH_MAX], name[PATH_MAX + 200], head[64] = "";
	char tree[64] = "", pin[32], plain[32];
	const char *probe[2] = {NULL, NULL};
	struct xr_resolved r;
	size_t k, j, ns = 0;
	int inside;
	FILE *f;

	for (k = 0; k < sizeof cand / sizeof *cand; k++)
	{
		probe[0] = cand[k];
		xr_git_probe = probe;
		if (!xr_git_bin(gb, sizeof gb) || !realpath(gb, rp))
		{
			printf("  skip git pin: %s (none here)\n", cand[k]);
			continue;
		}
		for (j = 0; j < ns && strcmp(seen[j], rp); j++)
			;
		if (j < ns)
		{
			printf("  skip git pin: %s (the same git as %s)\n", cand[k], rp);
			continue;
		}
		snprintf(seen[ns++], sizeof *seen, "%s", rp);
		snprintf(pin, sizeof pin, "pin%zu", k);
		snprintf(plain, sizeof plain, "plain%zu", k);
		snprintf(cmd, sizeof cmd,
		         "cd '%s' && mkdir -p %s %s && cd %s && G='%s' && "
		         "export GIT_CONFIG_NOSYSTEM=1 GIT_CONFIG_GLOBAL=/dev/null "
		         "GIT_AUTHOR_NAME=A GIT_AUTHOR_EMAIL=a@b GIT_COMMITTER_NAME=A "
		         "GIT_COMMITTER_EMAIL=a@b && \"$G\" init -q . && echo x > f && "
		         "\"$G\" add f && \"$G\" commit -qm pinned && "
		         "\"$G\" rev-parse HEAD 'HEAD^{tree}' > ../%s.out && "
		         "{ \"$G\" -C ../%s rev-parse --git-dir >/dev/null 2>&1 && "
		         "echo inside >> ../%s.out; true; }",
		         rd, pin, plain, pin, gb, pin, plain, pin);
		snprintf(name, sizeof name, "%s/%s.out", rd, pin);
		head[0] = tree[0] = '\0';
		inside = 0;
		if (system(cmd) == 0 && (f = fopen(name, "r")))
		{
			if (fscanf(f, "%40s %40s", head, tree) != 2)
				head[0] = '\0';
			inside = fscanf(f, "%8s", name) == 1;
			fclose(f);
		}
		snprintf(name, sizeof name, "git pin %s: ok; \"unknown revision\" "
		         "and \"expected commit type\" (a tree): not_commit", rp);
		CHECK(name, strlen(head) == 40 && strlen(tree) == 40 &&
		      res(head, pin, 1, &r) == 1 && is(&r, "commit", "ok") &&
		      !strcmp(r.title, "pinned") &&
		      res("abcdef1234", pin, 1, &r) == 1 &&
		      is(&r, "commit", "not_commit") &&
		      res(tree, pin, 1, &r) == 1 && is(&r, "commit", "not_commit"));
		if (inside)
		{
			printf("  skip git pin not_repo: %s/%s is in a work tree\n", rd,
			       plain);
			continue;
		}
		snprintf(name, sizeof name, "git pin %s: \"not a git repository\": "
		         "not_repo", rp);
		CHECK(name, res("abcdef1234", plain, 1, &r) == 1 &&
		      is(&r, "commit", "not_repo"));
	}
	xr_git_probe = NULL;
}

static void
t_resolve(void)
{
	char d[] = "/tmp/xray_res.XXXXXX", cmd[PATH_MAX + 16], real[PATH_MAX];

	if (!mkdtemp(d) || !realpath(d, real) ||
	    snprintf(rd, sizeof rd, "%s", real) >= (int)sizeof rd)
	{
		CHECK("resolve: temp dir", 0);
		return;
	}
	t_res_parse();
	t_res_file();
	t_res_deny();
	t_res_tree();
	t_res_wt();
	t_res_git();
	t_res_git_pin();
	snprintf(cmd, sizeof cmd, "rm -rf '%s'", rd);
	(void)!system(cmd);
}

/* ---- definition exclusions on the command (#1, #3, #4; #164) ------------- */

static void
rule_hit(void *ctx, const struct xr_hit *h)
{
	if (h->rule && h->rule[0] == 'D' && h->rule[1] >= '1' && h->rule[1] <= '4')
		*(int *)ctx |= 1 << (h->rule[1] - '1');
}

/* A paired Bash call of cmd in /home/demo/proj into k, its output out
** (JSON-escaped; NULL: the heading "# #831 Title"), failed: is_error */
static int
paired(const char *cmd, const char *out, int failed, struct xr_sink *k)
{
	char res[400], *b = malloc(strlen(cmd) * 2 + 200), *o;
	struct xr_chapters ch;

	if (!b)
		return -1;
	snprintf(res, sizeof res, "{\"type\":\"user\",\"cwd\":\"/home/demo/proj\","
	         "\"message\":{\"content\":[{\"type\":\"tool_result\","
	         "\"tool_use_id\":\"b1\",%s\"content\":\"%s\"}]}}",
	         failed ? "\"is_error\":true," : "",
	         out ? out : "# #831 Title\\nbody");
	o = b + sprintf(b, "{\"type\":\"assistant\",\"cwd\":\"/home/demo/proj\","
	                "\"message\":{\"content\":[{\"type\":\"tool_use\","
	                "\"id\":\"b1\",\"name\":\"Bash\",\"input\":{\"command\":\"");
	for (; *cmd; cmd++)
	{
		if (strchr("\"\\\n\t\r", *cmd))
			*o++ = '\\';
		*o++ = *cmd == '\n' ? 'n' : *cmd == '\t' ? 't' : *cmd == '\r' ? 'r' :
		       *cmd;
	}
	strcpy(o, "\"}}]}}");
	begin();
	xr_claude_refs(D, k, 1, NULL, NULL);
	line(b);
	line(res);
	end(&ch);
	xr_chapters_free(&ch);
	free(b);
	return 0;
}

/* The rules (D1 1, D2 2, D3 4, D4 8) a paired Bash call defines by */
static int
defines_out(const char *cmd, const char *out)
{
	int rules = 0;
	struct xr_sink k = { rule_hit, &rules };

	return paired(cmd, out, 0, &k) ? -1 : rules;
}

static int
defines(const char *cmd)
{
	return defines_out(cmd, NULL);
}

static void
t_excl(void)
{
	static const char *const stop[] = {
		/* MED-1: a newline ends a command, like ';' */
		"echo x\ncat ../x", "echo x\nrg 831", "cd /etc\ncat notes.md",
		"true\ngit diff", "true\r\ngit diff", "cd /etc && \\\n  cat notes.md",
		"echo x; \\\nrg 831",
		/* MED-1: a wrapper by its basename */
		"/usr/bin/env rg x", "/usr/bin/env cat /etc/x", "/usr/bin/xargs rg x",
		"/usr/bin/sudo cat /etc/x",
		/* LOW-5: wrappers */
		"nohup cat ../x", "timeout 5 cat ../x", "timeout -s KILL 5 rg x",
		"doas cat ../x", "doas -u root rg x", "exec cat ../x",
		"exec -a n rg x", "eval cat ../x", "eval 'rg x'",
		"eval 'cd /etc; cat notes.md'", "stdbuf -oL cat ../x",
		"stdbuf -o L rg x", "watch cat ../x", "watch -n 1 git diff",
		"env -S 'rg x'", "env -S 'cat /etc/x'",
		/* LOW-5: reserved words, a { } group */
		"{ cat ../x; }", "! cat ../x", "if true; then cat ../x; fi",
		"for f in a; do cat ../x; done", "while true; do rg x; done",
		/* LOW-5: command substitution in quotes, backticks */
		"echo \"$(cat ../x)\"", "echo \"x $(rg 831) y\"", "echo `cat ../x`",
		"echo \"`rg x`\"", "cd /etc && echo \"$(cat notes.md)\"",
		"sh -c 'echo \"$(cat ../x)\"'",
		/* LOW-5: pushd is followed like cd */
		"pushd /etc && cat notes.md", "pushd /etc >/dev/null; cat notes.md",
		"pushd +1 && cat notes.md",
		/* a here-doc's body is skipped, the command after it is not */
		"cat <<EOF\nbody\nEOF\nrg x", "cat <<-EOF\n\tbody\n\tEOF\ngit diff",
		/* ruling 1: printers of #1 beyond v2.1's list, a file outside */
		"sed 's/a/b/' ../x.md", "sed -e 's/a/b/' /etc/x", "jq . ../x.json",
		"jq -r .title /etc/x.json", "tac ../x", "sort ../x", "cut -f1 ../x",
		"zcat /etc/x.gz", "gzcat ../x.gz", "batcat /etc/x",
		"glow ../README.md", "yq '.a' /etc/x.yaml", "uniq ../x", "rev ../x",
		"column -t /etc/x", "fold -w 80 ../x", "fmt ../x",
		/* #183 1: a < before the command word, or with none */
		"echo \"$(< /etc/x)\"", "echo $(< /etc/x)", "< /etc/x cat", "< /etc/x",
		"2</dev/null cat /etc/x", "jq < /etc/x.json",
		/* #183 2: a < on a compound command */
		"while read l; do echo \"$l\"; done < /etc/x", "{ cat; } < /etc/x",
		"(cat) < /etc/x", "if true; then cat; fi < /etc/x",
		/* #183 3: a printer under xargs reads files from its input */
		"echo /etc/x | xargs cat", "xargs cat < list.txt",
		"printf /etc/x | xargs -I{} sh -c 'cat {}'",
		"xargs -I{} sh -c 'cd /home/demo/proj && cat {}'",
		/* #183 4: a here-doc delimiter line ending in CR closes */
		"cat <<EOF\r\nx\r\nEOF\r\nrg x", "cat <<EOF\r\nx\r\nEOF\r\ncat /etc/x",
		/* #183 5: a quote in a comment hides nothing */
		"# don't\ncat /etc/x", "cat notes.md # it's\ncat /etc/x",
		"cat notes.md\r# ; cat /etc/x",
		/* #183 6: two here-docs on one line, each body in order */
		"cat <<A <<B\nB\ndon't\nA\nb\nB\ncat /etc/x",
		"cat <<'A' <<-B\nx\nA\n\ty\n\tB\ncat /etc/x",
		/* #183 7: fish -c, env -S'…', env --split-string */
		"fish -c 'cat /etc/x'", "env -S'cat /etc/x'", "env -iS'cat /etc/x'",
		"env --split-string='cat /etc/x'", "env --split-string 'cat /etc/x'",
		/* #183: \ newline joins a word; <<- by adjacency, tabs only for it;
		** a body sh expands is not read */
		"ca\\\nt /etc/x", "\"ca\\\nt\" /etc/x",
		"cat <<- EOF\n\tdon't\n\tEOF\ncat /etc/x", "cat << -X\nb\n-X\ncat /etc/x",
		"cat <<'-X'\nb\n-X\ncat /etc/x", "cat <<EOF\n\tEOF\ndon't\nEOF\ncat /etc/x",
		"cat <<EOF\n$(cat /etc/x)\nEOF",
		/* #181: >&, <&, &>, >| are one redirect (no & split) */
		"cat 2>&1 /etc/x", "cat 2>&1 ../x", ">&2 cat /etc/x", "cat >&2 ../x",
		"cat <&3 3< /etc/x", "cat &>/dev/null ../x", "cat >| o ../x",
		/* #181: a wrap's long option or option cluster takes a value */
		"sudo --user root cat ../x", "sudo -iu root cat ../x",
		"timeout --signal KILL 5 cat ../x", "timeout --kill-after 1 5 cat ../x",
		"echo a | xargs --max-args 1 rg x", "env --unset FOO cat ../x",
		"env -iu FOO cat ../x", "nice --adjustment 5 cat ../x",
		"stdbuf --output L cat ../x", "watch --interval 1 cat ../x",
		"doas -nu root cat ../x",
		/* #181: GNU names on macOS; coproc, builtin, function */
		"gtimeout 5 cat ../x", "gstdbuf -oL cat ../x", "ggrep x", "gcat ../x",
		"gsed 's/a/b/' ../x", "echo /etc/x | gxargs cat", "coproc cat ../x",
		"coproc N { cat ../x; }", "builtin cd /etc; cat notes.md",
		"function f { cat ../x; }",
		/* #181: << in (( )) is a shift, no here-doc */
		"echo $((1<<2))\ncat ../x", "(( 1<<2 ))\ncat ../x",
		"x=$((1<<2)) y=$((3<<1))\ncat ../x",
		/* #181: $'…', $\"…\"; sh -c with options or -- after -c */
		"$'cat' ../x", "$\"cat\" ../x", "echo $'it\\'s'; cat ../x",
		"echo $'it\\'s' \"$(cat ../x)\"", "sh -c -- 'cat ../x'",
		"bash -c -e 'cat /etc/x'", "bash -c -o pipefail 'cat ../x'",
		"bash -c - 'cat ../x'",
		/* #239 LOW-X1: <> opens its file to read */
		"cat <> ../x", "cat 0<>../x", "head -n1 <>/etc/x",
		/* #239 LOW-X2: a shell's script from a here-doc, a here-string or a
		** pipe */
		"sh <<'EOF'\ncat ../x\nEOF", "bash -s <<EOF\ncat ../x\nEOF",
		"sh <<A <<B\nA\ncat ../x\nB", "bash <<< 'cat ../x'",
		"echo 'cat ../x' | sh", "printf x | bash -s",
		/* #239 LOW-X3: more wraps; env -C, sudo -D run it elsewhere */
		"setsid -w cat ../x", "flock -w 5 /tmp/l cat ../x",
		"flock /tmp/l -c 'cat ../x'", "ionice -c 3 cat ../x",
		"chrt -f 10 cat ../x", "taskset -c 0 cat ../x", "taskset 1 rg x",
		"busybox sh -c 'cat ../x'", "env -C /etc cat notes.md",
		"env --chdir=/etc cat notes.md", "env -iC/etc cat notes.md",
		"sudo -D /etc cat notes.md", "sudo --chdir /etc cat notes.md",
		"env -C .. cat proj/../x",
		/* #239 LOW-X4: a # in a word after $(…), $((…)), in ${…} */
		"echo $(echo a)#b; cat ../x", "echo $((1))#; cat ../x",
		"x=abc; echo ${x/(#/y}; cat ../x",
		/* #239 LOW-X5: << in $[…], ${a[…]}, a[…]= is a shift */
		"echo $[1<<2]\ncat ../x", "echo $[ 1 << 2 ]\ncat ../x",
		"a=(1 2 3); echo ${a[1<<1]}\ncat ../x", "a[1<<1]=5\ncat ../x",
		/* #239 review: <(…) in ${…}; an unclosed ${ or $[; |& into sh */
		"echo ${x:-<(cat ../x)}", "echo ${x:->(cat ../x)} y",
		"echo $[1 + ${a[<(cat ../x)]}]", "echo ${x; cat ../x",
		"echo $[1; cat ../x", "echo ${x:-a\ncat ../x",
		"echo 'cat ../x' |& sh", "printf x |& bash -s",
		/* #276 LOW-X8: a shell's script from a file, a substitution, a
		** grouped pipe, /dev/stdin, an xargs input or a $ word */
		"echo 'cat ../x' | (sh)", "echo 'cat ../x' | (cd sub && sh)",
		"sh < s.sh", "< s.sh bash -o pipefail", "sh < <(echo 'cat ../x')",
		"bash <(echo 'cat ../x')", "source <(echo 'cat ../x')",
		". <(echo 'cat ../x')", "source /dev/stdin <<< 'cat ../x'",
		". /dev/stdin <<'EOF'\ncat ../x\nEOF",
		"echo 'cat ../x' | source /dev/stdin",
		"echo 'cat ../x' | xargs -I{} sh -c '{}'",
		"echo 'cat ../x' | while read l; do eval \"$l\"; done",
		"x='cat ../x'; sh -c \"$x\"", "sh -c '$0' 'cat ../x'",
		"echo 'cat ../x' | sh -c 'sh'", "xargs -a ../x echo",
		"xargs -0a ../x echo", "xargs --arg-file=../x echo",
		"xargs --arg-file ../x", "env -C .. xargs -a proj/../x echo",
		/* #276 LOW-X9: sudo -i, --login run it in the target's home */
		"sudo -i cat notes.md", "sudo --login cat notes.md",
		"sudo -iu bob cat notes.md",
		/* #276 LOW-X10: <(…)#x is one word; x=1 a[1<<1]=5 a shift; bash
		** 5.3's ${ cmd; } runs cmd */
		"cat <(echo a)#x; cat ../x", "tee >(cat)#x; cat ../x",
		"x=1 a[1<<1]=5\ncat ../x", "x=1 y=2 a[1<<1]=5\ncat ../x",
		"echo ${ cat ../x; }", "echo \"${ cat ../x; }\"",
		"echo ${| cat ../x; }",
		/* #316 LOW-X17: more shells; a group's pipe or < ; su -c,
		** script -c and su's login home */
		"echo 'cat ../x' | tcsh", "echo 'cat ../x' | csh",
		"echo 'cat ../x' | ash", "echo 'cat ../x' | busybox ash",
		"echo 'cat ../x' | mksh", "echo 'cat ../x' | yash",
		"echo 'cat ../x' | rbash", "tcsh -c 'cat ../x'",
		"mksh <<< 'cat ../x'", "(sh) < s.sh", "{ sh; } < s.sh",
		"( cd sub; sh ) < s.sh", "while true; do sh; done < s.sh",
		"echo 'cat ../x' | if true; then sh; fi", "sh 0< s.sh",
		"sh 2>/dev/null < s.sh", "su bob -c 'cat ../x'",
		"su -c 'cat ../x' bob", "su --command='cat ../x'",
		"sudo su -c 'cat ../x'", "su - bob -c 'cat notes.md'",
		"su -lc 'cat notes.md' bob", "script -c 'cat ../x' /dev/null",
		"script -q /dev/null sh -c 'cat ../x'",
		"script -q /dev/null cat ../x",
		/* #335 LOW-X26: su and script options after their word (getopt
		** permutes); macOS script -t 0; case … esac < f */
		"su bob -c'cat ../x'", "su bob -lc 'cat notes.md'",
		"su bob --login -c 'cat notes.md'", "su bob -s /bin/sh -c 'cat ../x'",
		"su bob --command='cat ../x'", "sudo su bob -l -c 'cat notes.md'",
		"script -t 0 /dev/null sh -c 'cat ../x'",
		"script -q -t 0 /dev/null sh -c 'cat ../x'",
		"script -q /dev/null -qc 'cat ../x'",
		"case x in x) sh;; esac < s.sh", "case x in (x) sh ;; esac <s.sh",
		0
	};
	static const char *const keep[] = {
		/* quoted newlines and substitutions stay one word */
		"echo \"a\nrg x\"", "echo 'x\ncat ../x'", "echo '$(cat ../x)'",
		"echo \"\\$(cat ../x)\"", "echo \"$(true)\" ok",
		/* the shipped reading (#148) is unchanged */
		"cat notes.md", "cd sub && cat ../n.md", "sed -n '/pat/p' notes.md",
		"cat sub/../x", "time -p cat notes.md", "\n\ncat notes.md\n\n",
		"gh issue view 12 \\\n  --json title",
		/* a here-doc's body is no command; its delimiter is no file */
		"gh pr create --title Fix --body \"$(cat <<'EOF'\n## Summary\n"
		"rg is used\ngit diff shows\ncat /etc/x\nEOF\n)\"",
		"cat <<EOF | gh issue create --title X --body-file -\nls a\nEOF",
		"cd $X && cat <<EOF\nbody\nEOF",
		/* wrappers with nothing to run, a here-string */
		"timeout 5", "eval", "env -S", "cat <<< \"x\"",
		/* ruling 1: a printer of a file inside the cwd still defines */
		"sed 's/a/b/' notes.md", "jq . x.json", "sort notes.md",
		/* #183: the same shapes with a file inside the cwd; a comment and a
		** here-doc body are no command */
		"< notes.md cat", "2>/dev/null cat notes.md",
		"while read l; do echo \"$l\"; done < notes.md",
		"cat <<EOF\r\nx\r\nEOF\r\ncat notes.md", "cat notes.md # ; rg x",
		"cat notes.md # /etc/x", "cat <<A <<B\nB\nrg q\nA\nb\nB",
		"env -S'cat notes.md'", "cat <<- EOF\n\tx\n\tEOF\ncat notes.md",
		"cat <<'EOF'\n$(cat /etc/x)\nEOF", "cat <<EOF\n$HOME ${x}\nEOF\ncat notes.md",
		/* #177: a body with no delimiter line ends at its slice; the `
		** that closes the substitution is not the body's */
		"cat notes.md; echo \"`cat <<E\nx`\"",
		/* #181: the same shapes with a file inside the cwd */
		"cat 2>&1 notes.md", ">&2 cat notes.md", "cat <&3 3< notes.md",
		"sudo --user root cat notes.md", "sudo --preserve-env cat notes.md",
		"gcat notes.md", "function f { cat notes.md; }",
		"echo $((1<<2))\ncat notes.md", "$'cat' notes.md",
		"sh -c -- 'cat notes.md'", "echo $'it\\'s'; cat notes.md",
		"gh issue view 831 2>&1 | head -5", "todo.py get dch 831 2>&1",
		/* #239: the same shapes inside the cwd; < and > apart; a non-shell's
		** body and sh -c's stdin are data; || is no pipe; a comment after a
		** subshell's ) or a blank; a real here-doc after a[ */
		"cat <> notes.md", "cat < notes.md > out", "cat <notes.md >o",
		"sh <<'EOF'\ncat notes.md\nEOF", "bash <<< 'cat notes.md'",
		"cat <<EOF\ncat ../x\nEOF", "sh -c 'cat notes.md' <<EOF\ncat ../x\nEOF",
		"cat notes.md || sh", "setsid cat notes.md", "flock /tmp/l cat notes.md",
		"taskset 1 cat notes.md", "ionice -c3 cat notes.md",
		"env -C sub cat ../notes.md", "env -C /etc true; cat notes.md",
		"sudo -D /home/demo/proj cat notes.md", "(echo hi)#x; cat ../x",
		"echo $(true) #; cat ../x", "echo $(echo a)#b; cat notes.md",
		"cat a[<<EOF\ncat ../x\nEOF", "echo $[1<<2]\ncat notes.md",
		"echo ${x/(#/y}; cat notes.md", "echo ${a[1<<1]}\ncat notes.md",
		"echo ${x:-<} y; cat notes.md", "echo \"${x:-<(y)}\"; cat notes.md",
		"cat notes.md & sh", "echo a & sh -c 'echo hi'; cat notes.md",
		/* #276: the same shapes inside the cwd; a script by name; sudo
		** without -i; a here-doc after an argument a[ */
		"source env.sh; cat notes.md", ". ./env.sh && cat notes.md",
		"source /dev/stdin <<< 'cat notes.md'", "xargs -a list.txt echo",
		"sudo -u root cat notes.md", "sudo -i gh issue view 831",
		"cat <(echo a) notes.md", "x=1 echo a[1<<EOF]\nx\nEOF\ncat notes.md",
		"bash script.sh; cat notes.md", "echo ${x}; cat notes.md",
		/* #316 NIT-X4: a script named reads only its input from stdin; an
		** earlier command's | is not this one's; su and script -c alike */
		"bash scripts/build.sh < input.txt",
		"make 2>&1 | tail -5; bash scripts/build.sh",
		"npm test | tee out.log; sh scripts/x.sh",
		"cat in.txt | bash scripts/build.sh", "a | b && sh scripts/x.sh",
		"(cd sub && make) | tail; sh scripts/x.sh",
		"su bob -c 'cat notes.md'", "script -c 'cat notes.md' /dev/null",
		"flock f -c 'cat notes.md' extra",
		/* #335: the same shapes inside the cwd */
		"su bob -s /bin/sh -c 'cat notes.md'", "su bob -c'cat notes.md'",
		"script -t 0 /dev/null cat notes.md", "script -t log -c 'cat notes.md'",
		"case x in x) cat notes.md;; esac", "case x in x) sh;; esac; cat notes.md",
		0
	};
	/* change (a): a reader or search only inside $(…) or backquotes
	** leaves D3 (argv) to the outer command; D1, D2, D4 stay off */
	static const char *const d3[] = {
		"gh pr create --title \"T\" --body \"$(cat /abs/outside/body.md)\"",
		"gh pr create --title \"T\" --body \"`cat /etc/body.md`\"",
		"gh pr create --title \"T\" --body \"$(rg -l x)\"",
		"gh pr create --title T --body \"$(git diff)\"",
		"gh pr create --title T --body \"$(< /etc/b.md)\"",
		"gh pr create --title T --body \"$(cat <<EOF\n$(git log)\nEOF\n)\"",
		0
	};
	static const char *const d3no[] = {
		"cat /etc/x; gh pr create --title \"T\" --body \"$(cat /etc/b.md)\"",
		"gh pr create --title T --body \"$(cat /etc/b.md)\" && rg x",
		"gh pr create --title T --body \"`rg x`\"\ncat ../x",
		0
	};
	static const char url[] = "https://github.com/o/r/pull/12";
	char m[200], *p, *big = malloc(257 * 4 + 2);
	size_t i;

	for (i = 0; stop[i]; i++)
	{
		snprintf(m, sizeof m, "excl: stops defining: %s", stop[i]);
		for (p = m; (p = strpbrk(p, "\n\t\r")); )
			*p = '|';
		CHECK(m, defines(stop[i]) == 0);
	}
	for (i = 0; keep[i]; i++)
	{
		snprintf(m, sizeof m, "excl: still defines: %s", keep[i]);
		for (p = m; (p = strpbrk(p, "\n\t\r")); )
			*p = '|';
		CHECK(m, defines(keep[i]) & 1);
	}
	for (i = 0; d3[i]; i++)
	{
		snprintf(m, sizeof m, "excl: D3 only: %s", d3[i]);
		CHECK(m, defines_out(d3[i], url) == 4 && defines(d3[i]) == 4);
	}
	for (i = 0; d3no[i]; i++)
	{
		snprintf(m, sizeof m, "excl: no D3 with an outer reader: %s", d3no[i]);
		for (p = m; (p = strpbrk(p, "\n\t\r")); )
			*p = '|';
		CHECK(m, defines_out(d3no[i], url) == 0);
	}
	CHECK("excl: `todo.py get … | jq .` (no file) defines by D2",
	      defines_out("todo.py get dch 831 | jq .",
	                  "{\\\"number\\\": 831, \\\"title\\\": \\\"Fix\\\"}") == 2);
	/* change (b): 256 words are read, a 257th excludes the command whole */
	if (big)
	{
		strcpy(big, "cat");
		for (i = 1; i < 256; i++)
			strcat(big, " a");
		CHECK("excl: 256 words are read (cat a … a)", defines(big) == 1);
		strcat(big, "\n");
		CHECK("excl: 256 words and a trailing newline are read",
		      defines(big) == 1);
		big[strlen(big) - 1] = '\0';
		strcat(big, " a");
		CHECK("excl: 257 words exclude the command whole", defines(big) == 0);
		free(big);
	}
}

/* #214: every D-rule definition of a paired Bash call, "key=title;" each */
static void
def_hit(void *ctx, const struct xr_hit *h)
{
	char *b = ctx;
	size_t l = strlen(b);

	if (h->rule)
		snprintf(b + l, 512 - l, "%s=%s;", h->sp->key, h->title);
}

/* #214 (QA 1.55.0 LOW-13, ruling R1/R2): a create command defines from its
** output only; elsewhere a command-line ref is a word by itself after no
** option. The ruling's rows 1-12, then the forms. */
static void
t_d3(void)
{
	static const struct { const char *cmd, *out; int failed; const char *want; }
	row[] = {
#define PR "https://github.com/o/r/pull/12"
		/* 1-5: the new PR's URL, never the body's or the title's ref */
		{ "gh pr create --title \"Real\" --body \"Fixes #999\"", PR, 0,
		  "pull:o/r#12=Real;" },
		{ "gh pr create --body \"Fixes #999\" --title \"Real\"", PR, 0,
		  "pull:o/r#12=Real;" },
		{ "gh pr create --title \"Real\" --body \"Some text. Fixes #999 and "
		  "#998.\"", PR, 0, "pull:o/r#12=Real;" },
		{ "gh pr create --title \"Real\" --body \"no refs\"", PR, 0,
		  "pull:o/r#12=Real;" },
		{ "gh pr create --title \"Fix #999 crash\"", PR, 0,
		  "pull:o/r#12=Fix #999 crash;" },
		/* 6, 7: the printed issue; nothing printed, nothing defined */
		{ "gh issue create --title T --body \"dup of #7\"",
		  "https://github.com/o/r/issues/13", 0, "pull:o/r#13=T;" },
		{ "gh issue create --title T --body \"dup of #77\"",
		  "https://github.com/o/r/issues/13", 0, "pull:o/r#13=T;" },
		{ "gh pr create --title T --web",
		  "Opening github.com/o/r/compare in your browser.", 0, "" },
		/* 8, 9: an edit's whole-word URL, the body's ref not counted */
		{ "gh pr edit " PR " --title New", PR, 0, "pull:o/r#12=New;" },
		{ "gh pr edit " PR " --title New", "", 0, "pull:o/r#12=New;" },
		{ "gh pr edit " PR " --title New --body \"Fixes #999\"", PR, 0,
		  "pull:o/r#12=New;" },
		/* 10: --notes' #12 neither defines nor counts; the output rule
		** (a release URL; the PR URL the rows assume) is unchanged */
		{ "gh release create v1.2 --title \"Release 1.2\" --notes \"Fixes "
		  "#12\"", "https://github.com/o/r/releases/tag/v1.2", 0,
		  "url:https://github.com/o/r/releases/tag/v1.2=Release 1.2;" },
		{ "gh release create v1.2 --title \"Release 1.2\" --notes \"Fixes "
		  "#12\"", "", 0, "" },
		{ "gh release create v1.2 --title \"Release 1.2\" --notes \"Fixes "
		  "#12\"", PR, 0, "pull:o/r#12=Release 1.2;" },
		/* 11: a failed command */
		{ "gh pr create --title Real --body \"Fixes #999\"", PR, 1, "" },
		{ "gh pr edit " PR " --title New", PR, 1, "" },
		/* 12: a reader only in $(…) leaves D3 (D1 off: #831's heading
		** gets T); an outer reader stops it */
		{ "gh pr create --title T --body \"$(cat /etc/b.md) Fixes #999\"", PR,
		  0, "pull:o/r#12=T;" },
		{ "gh pr create --title T --body \"$(cat /etc/b.md)\"", NULL, 0,
		  "issue:#831=T;" },
		{ "cat /etc/x; gh pr create --title T --body \"Fixes #999\"", PR, 0,
		  "" },
		/* R1: new, issue, a path or a prefix to gh; a whole word too */
		{ "gh pr new --title Real --body \"Fixes #999\"", PR, 0,
		  "pull:o/r#12=Real;" },
		{ "gh issue new --title T -b \"Fixes #999\"",
		  "https://github.com/o/r/issues/13", 0, "pull:o/r#13=T;" },
		{ "gh pr create --title T --body x o/r#5", PR, 0, "pull:o/r#12=T;" },
		{ "/usr/local/bin/gh pr create --title T --body x o/r#5", PR, 0,
		  "pull:o/r#12=T;" },
		{ "GH_REPO=o/r gh issue create --title T --body x o/r#5", PR, 0,
		  "pull:o/r#12=T;" },
		{ "gh pr create --title T --body-file - <<EOF\nFixes #999\nEOF", PR,
		  0, "pull:o/r#12=T;" },
		/* R2: a whole word after no option, quoted or not (a bare number is
		** no ref: the output rule) */
		{ "gh pr edit o/r#12 --title New", "", 0, "pull:o/r#12=New;" },
		{ "gh pr edit \"#12\" --title New", "", 0, "issue:#12=New;" },
		{ "gh pr edit 12 --title New", PR, 0, "pull:o/r#12=New;" },
		{ "dch meta PROJ-71 --title=\"Own title\"", "ok", 0,
		  "ticket:PROJ-71=Own title;" },
		{ "gh pr edit o/r#12 o/r#13 --title New", PR, 0, "" },
		/* R2a: an option word with = carries its own value */
		{ "dch meta --title=\"Own title\" PROJ-71", "ok", 0,
		  "ticket:PROJ-71=Own title;" },
		{ "gh pr edit --opt=x o/r#9 --title T", "", 0, "pull:o/r#9=T;" },
		{ "gh pr edit -R o/r#9 --title T", "", 0, "" },
		{ "gh pr edit 12 --title T --opt=#99", "", 0, "" },
		/* R2: after an option, inside a word, in a comment or a here-doc
		** body: not counted */
		{ "gh pr edit -R o/r#12 --title New", "", 0, "" },
		{ "gh pr edit 12 --title New --opt=#99", "", 0, "" },
		{ "gh pr edit 12 --title \"#99\"", "", 0, "" },
		{ "gh pr edit 12 --title New # see #77", "", 0, "" },
		{ "gh pr edit 12 --title New --body-file - <<EOF\nFixes #999\nEOF",
		  PR, 0, "pull:o/r#12=New;" },
		{ "gh pr edit " PR " --title New --body \"see "
		  "https://github.com/o/r/pull/13\"", PR, 0, "pull:o/r#12=New;" },
		/* #229: gh's repo flag before or after the kind is still a create
		** (the URL names the repo); no value, or another flag, is not */
		{ "gh -R o/r pr create --title T --body x o/r#5", PR, 0,
		  "pull:o/r#12=T;" },
		{ "gh --repo o/r issue create --title T --body x o/r#5",
		  "https://github.com/o/r/issues/13", 0, "pull:o/r#13=T;" },
		{ "gh --repo=o/r pr create --title T --body x o/r#5", PR, 0,
		  "pull:o/r#12=T;" },
		{ "gh -R=o/r pr new --title T --body x o/r#5", PR, 0,
		  "pull:o/r#12=T;" },
		{ "gh -Ro/r pr create --title T --body x o/r#5", PR, 0,
		  "pull:o/r#12=T;" },
		{ "gh pr -R o/r create --title T --body x o/r#5", PR, 0,
		  "pull:o/r#12=T;" },
		{ "gh -R o/r pr view --title T --body x o/r#5", PR, 0,
		  "pull:o/r#5=T;" },
		{ "gh -R pr create --title T --body x o/r#5", PR, 0,
		  "pull:o/r#5=T;" },
		{ "gh --hostname h pr create --title T --body x o/r#5", PR, 0,
		  "pull:o/r#5=T;" },
		{ "gh -R o/r; pr create --title T --body x o/r#5", PR, 0,
		  "pull:o/r#5=T;" },
		/* a gh alias is no create: R2 */
		{ "gh alias-create --title T --body \"Fixes #999\"", PR, 0,
		  "pull:o/r#12=T;" },
		/* #240 (QA 1.59.0 LOW-X6): a title goes with its own command's
		** words; the line's output only to the one titled command left
		** without a ref of its own */
		{ "gh pr edit o/r#9 --title Old; gh pr create --title New", PR, 0,
		  "pull:o/r#9=Old;pull:o/r#12=New;" },
		{ "gh pr edit o/r#9 --title Old; gh pr create --title New", "", 0,
		  "pull:o/r#9=Old;" },
		{ "gh issue close o/r#7; gh pr edit 12 --title New", PR, 0,
		  "pull:o/r#12=New;" },
		{ "gh pr create --title New && gh pr edit o/r#9 --title Old", PR, 0,
		  "pull:o/r#9=Old;pull:o/r#12=New;" },
		{ "gh pr edit o/r#9 --title Old | gh pr create --title New", PR, 0,
		  "pull:o/r#9=Old;pull:o/r#12=New;" },
		{ "gh pr edit o/r#9 --title Old\ngh pr create --title New", PR, 0,
		  "pull:o/r#9=Old;pull:o/r#12=New;" },
		{ "echo $(gh pr edit o/r#9 --title Old) && gh pr create --title New",
		  PR, 0, "pull:o/r#9=Old;pull:o/r#12=New;" },
		{ "gh pr edit o/r#9 --title=Old; gh pr create --title=New", PR, 0,
		  "pull:o/r#9=Old;pull:o/r#12=New;" },
		{ "gh pr create --title A; gh pr create --title B", PR, 0, "" },
		{ "gh pr create --fill; gh pr edit o/r#9 --title X", PR, 0,
		  "pull:o/r#9=X;" },
		{ "gh pr edit o/r#12 --title Old; gh pr create --title New", PR, 0,
		  "pull:o/r#12=Old;" },
		/* #240 review: gh pr edit prints the PR it edited; that ref is
		** the edit's, so the one left is the create's */
		{ "gh pr edit o/r#9 --title Old; gh pr create --title New",
		  "https://github.com/o/r/pull/9\\n" PR, 0,
		  "pull:o/r#9=Old;pull:o/r#12=New;" },
		{ "gh pr edit o/r#9 --title Old; gh pr create --title New",
		  PR "\\nhttps://github.com/o/r/pull/9", 0,
		  "pull:o/r#9=Old;pull:o/r#12=New;" },
		{ "gh pr edit o/r#9 --title Old; gh pr create --title New",
		  "https://github.com/o/r/pull/9\\n" PR
		  "\\nhttps://github.com/o/r/pull/30", 0, "pull:o/r#9=Old;" },
		/* an untitled command defines nothing, so its ref still counts */
		{ "gh pr view o/r#9; gh pr create --title New",
		  "https://github.com/o/r/pull/9\\n" PR, 0, "" },
		{ "gh issue close o/r#7; gh pr edit o/r#9 --title New", "", 0,
		  "pull:o/r#9=New;" },
		{ "sh -c 'gh pr edit o/r#9 --title Old; gh pr create --title New'",
		  PR, 0, "" },
		/* #276 LOW-X11: a backquote ends a command, as $( does; a title
		** sh expands is no title, and the output goes to nobody */
		{ "gh pr edit 12 --title New --body `gh pr view o/r#9 --json body`",
		  PR, 0, "pull:o/r#12=New;" },
		{ "echo `gh pr edit o/r#9 --title Old`; gh pr create --title New", PR,
		  0, "pull:o/r#9=Old;pull:o/r#12=New;" },
		{ "echo `gh pr create --title A`; gh pr create --title B", PR, 0, "" },
		{ "gh pr create --title 'Fix `x` crash'", PR, 0,
		  "pull:o/r#12=Fix `x` crash;" },
		{ "gh pr create --title \"Fix `x` crash\"", PR, 0, "" },
		{ "gh pr create --title \"$T\"", PR, 0, "" },
		{ "gh pr create --title 'Fix $x'", PR, 0,
		  "pull:o/r#12=Fix $x;" },
		{ "gh pr create --title \"Fix $'x'\"", PR, 0, "pull:o/r#12=Fix $'x';" },
		{ "gh pr edit o/r#9 --title \"$(cat t)\"", PR, 0, "" },
		/* #316 LOW-X18: an unquoted $(…), $((…)) is shell-filled too */
		{ "gh pr create --title $(cat t)", PR, 0, "" },
		{ "gh pr create --title=$(cat t)", PR, 0, "" },
		{ "gh pr create --title x$(cat t)", PR, 0, "" },
		{ "gh pr create --title $((1+1))", PR, 0, "" },
		{ "gh pr edit o/r#9 --title $(cat t)", "", 0, "" },
		/* #316 LOW-X19: the last --title, as gh's; -t is gh's --title */
		{ "gh pr create --title Fine --title Other", PR, 0,
		  "pull:o/r#12=Other;" },
		{ "gh pr create --title Fine --title \"$T\"", PR, 0, "" },
		{ "gh pr create --title \"$T\" --title Fine", PR, 0,
		  "pull:o/r#12=Fine;" },
		{ "gh pr create --title Fine -t \"$T\"", PR, 0, "" },
		{ "gh pr edit o/r#9 --title Fine --title \"$T\"", "", 0, "" },
		{ "gh pr create -t T -b \"Fixes #999\"", PR, 0, "pull:o/r#12=T;" },
		{ "gh issue edit o/r#9 -tNew", "", 0, "pull:o/r#9=New;" },
		{ "gh pr edit o/r#9 -t=New", "", 0, "pull:o/r#9=New;" },
		{ "foo -t X o/r#9", "", 0, "" },
		/* #335 LOW-X27: on gh pr merge -t is the commit subject; no flag
		** past -- */
		{ "gh pr merge o/r#9 -t 'Merge subject'", "", 0, "" },
		{ "gh pr merge 12 -t 'Merge subject'", PR, 0, "" },
		{ "gh pr merge o/r#9 --squash -tSubject -b body", "", 0, "" },
		{ "gh pr create -t Fine -- -t x", PR, 0, "pull:o/r#12=Fine;" },
		{ "gh pr create --title Fine -- --title x", PR, 0,
		  "pull:o/r#12=Fine;" },
#undef PR
	};
	char got[512], m[300], *p;
	size_t i;

	for (i = 0; i < sizeof row / sizeof *row; i++)
	{
		struct xr_sink k = { def_hit, got };

		got[0] = '\0';
		snprintf(m, sizeof m, "d3: %s%s -> %s", row[i].cmd,
		         row[i].failed ? " (failed)" : "", row[i].want);
		for (p = m; (p = strpbrk(p, "\n\t\r")); )
			*p = '|';
		CHECK(m, !paired(row[i].cmd, row[i].out, row[i].failed, &k) &&
		      !strcmp(got, row[i].want));
		if (strcmp(got, row[i].want))
			fprintf(stderr, "  got: %s\n", got);
	}
}

/* ---- --search (#297) ------------------------------------------------------ */

static int search_raw;	/* set: search_of keeps #505/#506's keys */

/* b as before #505/#506, in place: no hit's "answer", no "first"/"latest"
** (their rows are search: first, latest and answer below and the CLI's) */
static char *
search_v1(char *b)
{
	char *p, *q;

	if (!b)
		return b;
	while ((p = strstr(b, ",\"answer\":")))
	{
		q = p + 10 + (p[10] == 't' ? 4 : 5);
		memmove(p, q, strlen(q) + 1);
	}
	if ((p = strstr(b, ",\"first\":")))
		strcpy(p, "}\n");
	return b;
}

/* body into an unlinked temp file searched for text: the printed object
** (malloc'd), NULL on a failure */
static char *
search_of(const char *body, size_t n, const char *text, int codex)
{
	char path[] = "/tmp/xray_unit.XXXXXX", *b = NULL;
	struct xr_search *s;
	size_t bl = 0;
	int fd = mkstemp(path), rc = -1;
	FILE *f;

	if (fd < 0)
		return NULL;
	unlink(path);
	if (write(fd, body, n) == (ssize_t)n &&
	    (s = xr_search_new(text, xr_now_ms())))
	{
		if (xr_search_file(s, fd, n, 0x1f, codex) == 0 &&
		    (f = open_memstream(&b, &bl)))
		{
			rc = xr_search_print(f, s, "s", "id", "claude", NULL);
			fclose(f);
		}
		xr_search_free(s);
	}
	close(fd);
	if (rc != 0)
	{
		free(b);
		return NULL;
	}
	return search_raw ? b : search_v1(b);
}

static int
u8_ok(const unsigned char *p)
{
	int k;

	for (; *p; p += k + 1)
	{
		k = *p < 0x80 ? 0 : (*p & 0xe0) == 0xc0 ? 1 : (*p & 0xf0) == 0xe0
		    ? 2 : (*p & 0xf8) == 0xf0 ? 3 : -1;
		if (k < 0)
			return 0;
		for (int i = 1; i <= k; i++)
			if ((p[i] & 0xc0) != 0x80)
				return 0;
	}
	return 1;
}

/* query q over t (#499): exact (1, 0, -1 for no match), at m, ml long */
static int
sm(const char *q, const char *t, int exact, size_t m, size_t ml)
{
	struct xr_search *s = xr_search_new(q, 0);
	size_t gm, gl;
	int ge, ok;

	if (!s)
		return 0;
	gm = xr_search_match(s, t, strlen(t), &gl, &ge);
	ok = exact < 0 ? gm == SIZE_MAX
	     : gm == m && gl == ml && ge == exact;
	if (!ok)
		fprintf(stderr, "sm(%s, %s): %zd %zu %d\n", q, t, (ssize_t)gm, gl,
		        ge);
	xr_search_free(s);
	return ok;
}

#define SU(t, ts) "{\"type\":\"user\",\"timestamp\":\"" ts "\"," \
	"\"message\":{\"content\":\"" t "\"}}\n"

static void
t_search(void)
{
	char *o, big[80000], line[512];
	size_t n = 0, k;
	int f0;
	struct xr_limits l0 = xr_lim;

	/* the needle's length: 2 to 200 bytes */
	{
		char t[202];
		struct xr_search *s;

		memset(t, 'a', sizeof t - 1);
		t[201] = '\0';
		CHECK("search: 201 bytes is no needle", !xr_search_new(t, 0));
		t[200] = '\0';
		CHECK("search: 200 bytes is a needle", (s = xr_search_new(t, 0)));
		xr_search_free(s);
		CHECK("search: 2 bytes is a needle", (s = xr_search_new("ab", 0)));
		xr_search_free(s);
		CHECK("search: 1 byte and none are no needle",
		      !xr_search_new("a", 0) && !xr_search_new("", 0));
	}

	/* xr_find: ASCII letters fold, nothing else */
	CHECK("search: xr_find folds ASCII letters",
	      xr_find("xx NeEdLe", 9, "needle", 6) == 3 &&
	      xr_find("NEEDLE", 6, "nEEDLe", 6) == 0);
	CHECK("search: xr_find does not fold past ASCII, nor [ and {",
	      xr_find("\xc3\x89", 2, "\xc3\xa9", 2) == SIZE_MAX &&
	      xr_find("a[", 2, "a{", 2) == SIZE_MAX &&
	      xr_find("ab", 2, "abc", 3) == SIZE_MAX);

	/* #499: words in any order, stem folding, the phrase exact, quotes */
	CHECK("search words: retry backoff finds backoff between retries, not "
	      "exact, at the first word in the text",
	      sm("retry backoff", "a backoff between retries", 0, 2, 7));
	CHECK("search words: the phrase is exact, at the phrase",
	      sm("retry backoff", "no; RETRY BACKOFF", 1, 4, 13) &&
	      sm("needle", "x Needle", 1, 2, 6));
	CHECK("search words: a word missing is no match",
	      sm("retry backoff", "retries only", -1, 0, 0));
	CHECK("search words: -s -es -ies -ied -ing -ed fold both ways",
	      sm("retry", "retried", 0, 0, 7) && sm("retries", "retrying", 0, 0, 8) &&
	      sm("pushing", "pushes", 0, 0, 6) && sm("pushes", "pushed", 0, 0, 6) &&
	      sm("files", "the file", 0, 4, 4) && sm("making", "make", 0, 0, 4) &&
	      sm("stopped", "stop", 0, 0, 4) && sm("running", "run", 0, 0, 3) &&
	      sm("boxes", "box", 0, 0, 3) && sm("matches", "match", 0, 0, 5));
	CHECK("search words: short and odd words do not fold",
	      sm("this", "thi", -1, 0, 0) && sm("is", "i", -1, 0, 0) &&
	      sm("string", "str", -1, 0, 0) && sm("class", "clas", -1, 0, 0) &&
	      sm("status", "statu", -1, 0, 0) && sm("speed", "spe", -1, 0, 0) &&
	      sm("uses", "us", -1, 0, 0) && sm("ties", "ty", -1, 0, 0));
	CHECK("search words: a word under 3 bytes matches whole only (#503)",
	      sm("a fix", "a quick fix", 0, 0, 1) &&
	      sm("a fix", "fixing that", -1, 0, 0) &&
	      sm("to do list", "todo list", -1, 0, 0) &&
	      sm("to do list", "list: to do", 0, 0, 4) &&
	      sm("\"to do\"", "todo", -1, 0, 0) && sm("to", "todo", -1, 0, 0) &&
	      sm("\"to\"", "todo", 1, 0, 2));
	CHECK("search words: a folded word is the stem, not a prefix (pushing: "
	      "not pushover); a word as typed still is a substring",
	      sm("pushing", "pushover", -1, 0, 0) &&
	      sm("push", "a pushover", 1, 2, 4) && sm("ush", "pushing", 1, 1, 3));
	CHECK("search words: a quoted query is literal, its quotes not searched",
	      sm("\"push retry\"", "a PUSH retry", 1, 2, 10) &&
	      sm("\"push retry\"", "retry push", -1, 0, 0) &&
	      sm("\"pushes\"", "push", -1, 0, 0));
	CHECK("search words: blanks around and between words are no word",
	      sm("  retry \t backoff ", "backoff retried", 0, 0, 7));

	/* case folding through a transcript, newest first, one hit a record
	** a kind, and what never counts */
	{
		static const char t[] =
		    SU("where is the Needle?", "2026-11-10T10:00:00Z")
		    "{\"type\":\"assistant\",\"timestamp\":\"2026-11-10T10:00:01Z\","
		    "\"message\":{\"content\":[{\"type\":\"thinking\",\"thinking\":"
		    "\"needle think1\"},{\"type\":\"text\",\"text\":\"NEEDLE one, "
		    "needle two\"},{\"type\":\"tool_use\",\"id\":\"t1\",\"name\":"
		    "\"Grep\",\"input\":{\"pattern\":\"needle\",\"path\":\"x\"}}]}}\n"
		    "{\"type\":\"user\",\"toolUseResult\":{\"stdout\":\"needle "
		    "tur1\"},\"message\":{\"content\":[{\"type\":\"tool_result\","
		    "\"tool_use_id\":\"t1\",\"content\":[{\"type\":\"text\","
		    "\"text\":\"x:1 needle\"}]}]}}\n"
		    "{\"type\":\"user\",\"isSidechain\":true,\"message\":"
		    "{\"content\":\"needle side1\"}}\n"
		    "{\"type\":\"user\",\"isCompactSummary\":true,\"message\":"
		    "{\"content\":\"needle sum1\"}}\n"
		    "{\"type\":\"summary\",\"summary\":\"needle sum2\"}\n"
		    "{\"type\":\"user\",\"needle\":\"meta1\",\"message\":"
		    "{\"content\":\"plain\"}}\n";

		o = search_of(t, sizeof t - 1, "nEeDlE", 0);
		f0 = fails;
		CHECK("search: folded, newest first: the result (its call's name), "
		      "the answer once, the call's input, the prompt",
		      o && strstr(o, "\"hits\":[{\"chapter\":\"f1f:0\",\"offset\":"
		                  "355,\"at\":null,\"who\":\"tool\",\"tool\":\"Grep\","
		                  "\"snippet\":\"x:1 needle\"},{\"chapter\":\"f1f:0\","
		                  "\"offset\":96,\"at\":1794304801,\"who\":"
		                  "\"assistant\",\"tool\":null,\"snippet\":\"NEEDLE "
		                  "one, needle two\"},{\"chapter\":\"f1f:0\",\"offset\":"
		                  "96,\"at\":1794304801,\"who\":\"tool\",\"tool\":"
		                  "\"Grep\",\"snippet\":\"needle\"},{\"chapter\":"
		                  "\"f1f:0\",\"offset\":0,\"at\":1794304800,\"who\":"
		                  "\"user\",\"tool\":null,\"snippet\":\"where is the "
		                  "Needle?\"}],\"more\":false,\"partial\":false,"
		                  "\"why\":null,\"bytes\":"));
		if (fails > f0)
			fprintf(stderr, "  got: %s", o ? o : "(null)\n");
		free(o);
		search_raw = 1;
		o = search_of(t, sizeof t - 1, "nEeDlE", 0);
		search_raw = 0;
		CHECK("search: answer, first, latest: the assistant's text the one "
		      "answer of four hits, the ends after the groups",
		      o && count_of(o, "\"answer\":true") == 1 &&
		      count_of(o, "\"answer\":false") == 3 &&
		      strstr(o, "\"snippet\":\"NEEDLE one, needle two\","
		                "\"answer\":true}") &&
		      strstr(o, ",\"first\":{") && strstr(o, ",\"latest\":{"));
		free(o);
		static const char *const never[] = {"think1", "tur1", "side1",
		                                    "sum1", "sum2", "meta1"};
		for (k = 0; k < sizeof never / sizeof never[0]; k++)
		{
			o = search_of(t, sizeof t - 1, never[k], 0);
			snprintf(line, sizeof line, "search: a match only in %s is no "
			         "hit", never[k]);
			CHECK(line, o && strstr(o, "\"hits\":[],"));
			free(o);
		}
	}

	/* escaped forms: \" \\ \n \/ and é, as written and raw */
	{
		static const char t[] =
		    SU("say \\\"hi\\\" a\\\\b c\\nd e\\/f caf\\u00e9", "x")
		    SU("caf\xc3\xa9 raw", "x");
		static const struct { const char *text; int hits; } row[] = {
			{ "\"hi\"", 1 }, { "a\\b", 1 }, { "e/f", 1 },
			{ "caf\xc3\xa9", 2 }, { "CAF\xc3\xa9", 2 },
			{ "caf\xc3\x89", 0 }, { "\xc3\xa9", 2 },
			{ "c\\nd", 0 }, { "\"c d\"", 0 }, { "c d", 1 },
			{ "\\u00e9", 0 },
		};

		for (k = 0; k < sizeof row / sizeof row[0]; k++)
		{
			o = search_of(t, sizeof t - 1, row[k].text, 0);
			snprintf(line, sizeof line, "search: escapes decoded: %s gives "
			         "%d hit(s)", row[k].text, row[k].hits);
			CHECK(line, o && count_of(o, "\"who\":") == row[k].hits);
			free(o);
		}
		o = search_of(t, sizeof t - 1, "say", 0);
		f0 = fails;
		CHECK("search: the snippet decoded, its newline a space",
		      o && count_of(o, "\"who\":") == 1 &&
		      strstr(o, "\"snippet\":\"say \\\"hi\\\" a\\\\b c d e/f caf"
		             "\xc3\xa9\""));
		if (fails > f0)
			fprintf(stderr, "  got: %s", o ? o : "(null)\n");
		free(o);
	}

	/* a needle across the backward read's windows: lines of ~100 bytes
	** in windows of 258; each line is whole in one window */
	xr_lim.line = 256;
	n = 0;
	for (k = 0; k < 40; k++)
		n += (size_t)snprintf(big + n, sizeof big - n,
		                      "{\"type\":\"user\",\"message\":{\"content\":"
		                      "\"%.*sxyzzy turn %02zu\"}}\n" A("ok") "\n",
		                      (int)(k * 7 % 60), "................................"
		                      "............................", k);
	o = search_of(big, n, "XYZZY TURN", 0);
	f0 = fails;
	{
		const char *p = o;
		long long last = -1, off, ch;
		char *e;
		size_t seen = 0;
		int order = 1;

		/* each hit: "chapter":"f1f:<ch>","offset":<off> */
		while (p && (p = strstr(p, "\"chapter\":\"f1f:")))
		{
			ch = strtoll(p + 15, &e, 10);
			off = strncmp(e, "\",\"offset\":", 11) ? -2
			      : strtoll(e + 11, NULL, 10);
			order &= (last < 0 || off < last) && ch == off;
			last = off;
			seen++;
			p = e;
		}
		CHECK("search: every line found across 258-byte windows, newest "
		      "first, each its own chapter", o && seen == 40 && order &&
		      strstr(o, "xyzzy turn 39\"},{") &&
		      strstr(o, "xyzzy turn 00\"}]") &&
		      !strstr(o, "\"chapter\":null") &&
		      strstr(o, "\"more\":false,\"partial\":false"));
		if (fails > f0)
			fprintf(stderr, "  got: %s", o ? o : "(null)\n");
	}
	free(o);
	/* a line past xr_lim.line is skipped, the rest still found */
	memset(big + n, 'z', 300);
	memcpy(big + n, "{\"x\":\"xyzzy turn", 16);
	big[n + 299] = '\n';
	o = search_of(big, n + 300, "xyzzy turn", 0);
	CHECK("search: a line over the cap is skipped, the older still found",
	      o && count_of(o, "\"who\":") == 40);
	free(o);
	xr_lim = l0;

	/* past the range (3.8): a head of 400 and a tail of 600 bytes; a hit
	** in the middle --json never reads has no chapter, nor one on the line
	** the head's end cuts (360, its '\n' at 406; #299), the others theirs */
	xr_lim.head = 400;
	xr_lim.tail = 600;
	n = 0;
	for (k = 0; k < 20; k++)
		n += (size_t)snprintf(big + n, sizeof big - n,
		                      "{\"type\":\"user\",\"message\":{\"content\":"
		                      "\"mid %02zu\"}}\n" A("ok") "\n", k);
	o = search_of(big, n, "mid ", 0);
	{
		const char *p = o;
		long long ch, off;
		char *e;
		int good = 1, nulls = 0, seen = 0;

		while (p && (p = strstr(p, "{\"chapter\":")))
		{
			p += 11;
			if (!strncmp(p, "null,\"offset\":", 14))
			{
				off = strtoll(p + 14, NULL, 10);
				good &= off + 46 >= 400 && (size_t)off < n - 600;
				nulls++;
			}
			else
			{
				ch = strtoll(p + 5, &e, 10);
				off = strtoll(e + 11, NULL, 10);
				good &= ch == off &&
				        (off + 46 < 400 || (size_t)off >= n - 600);
			}
			seen++;
		}
		CHECK("search: past the range, a hit in the unread middle has a "
		      "null chapter, the head's and the tail's their own",
		      o && seen == 20 && good && nulls > 0 && nulls < 20 &&
		      strstr(o, "\"partial\":false"));
	}
	free(o);
	xr_lim = l0;

	/* the cap: 60 turns (a prompt each) keep the newest 50, more */
	n = 0;
	for (k = 0; k < 60; k++)
		n += (size_t)snprintf(big + n, sizeof big - n,
		                      "{\"type\":\"user\",\"cwd\":\"/x\",\"message\":"
		                      "{\"content\":\"hit %02zu\"}}\n{\"type\":"
		                      "\"assistant\",\"message\":{\"content\":[{"
		                      "\"type\":\"text\",\"text\":\"ok\"}]}}\n", k);
	o = search_of(big, n, "hit ", 0);
	CHECK("search: 60 hits: the newest 50 (59 down to 10), more",
	      o && count_of(o, "\"who\":") == 50 &&
	      strstr(o, "\"hits\":[{") && strstr(o, "\"snippet\":\"hit 59\"") &&
	      strstr(o, "\"snippet\":\"hit 10\"") &&
	      !strstr(o, "\"snippet\":\"hit 09\"") &&
	      strstr(o, "\"snippet\":\"hit 59\"") <
	      strstr(o, "\"snippet\":\"hit 10\"") && strstr(o, "\"more\":true"));
	free(o);

	/* NIT-UC2: 60 turns of 12 hits stop at 500 hits: 41 whole turns (492
	** hits), more, the partly read 42nd dropped */
	for (n = 0, k = 0; k < 720; k++)
		n += (size_t)snprintf(big + n, sizeof big - n, k % 12 ?
		                      "{\"type\":\"assistant\",\"message\":{"
		                      "\"content\":[{\"type\":\"text\",\"text\":"
		                      "\"hit %03zu\"}]}}\n" :
		                      "{\"type\":\"user\",\"cwd\":\"/x\",\"message\":"
		                      "{\"content\":\"hit %03zu\"}}\n", k);
	o = search_of(big, n, "hit ", 0);
	CHECK("search: the 500-hit cap keeps whole turns (41 x 12), more",
	      o && count_of(o, "\"who\":") == 492 &&
	      strstr(o, "\"snippet\":\"hit 719\"") &&
	      strstr(o, "\"snippet\":\"hit 228\"") &&
	      !strstr(o, "\"snippet\":\"hit 227\"") &&
	      strstr(o, "\"more\":true"));
	free(o);

	/* NIT-UC2 with the turn cap: 60 turns of 9 hits stop at 500 hits; the
	** cut turn is past the newest 50, so all 50 stay whole (450 hits) */
	for (n = 0, k = 0; k < 540; k++)
		n += (size_t)snprintf(big + n, sizeof big - n, k % 9 ?
		                      "{\"type\":\"assistant\",\"message\":{"
		                      "\"content\":[{\"type\":\"text\",\"text\":"
		                      "\"hit %03zu\"}]}}\n" :
		                      "{\"type\":\"user\",\"cwd\":\"/x\",\"message\":"
		                      "{\"content\":\"hit %03zu\"}}\n", k);
	o = search_of(big, n, "hit ", 0);
	CHECK("search: at both caps the 50 newest turns stay whole (50 x 9), more",
	      o && count_of(o, "\"who\":") == 450 &&
	      strstr(o, "\"snippet\":\"hit 090\"") &&
	      !strstr(o, "\"snippet\":\"hit 089\"") &&
	      strstr(o, "\"more\":true"));
	free(o);

	/* NIT-UF1: 40 turns of 25 hits: the cap lands on a turn boundary, hit
	** 501 is under an older turn, so 20 whole turns (500 hits) stay, more */
	for (n = 0, k = 0; k < 1000; k++)
		n += (size_t)snprintf(big + n, sizeof big - n, k % 25 ?
		                      "{\"type\":\"assistant\",\"message\":{"
		                      "\"content\":[{\"type\":\"text\",\"text\":"
		                      "\"hit %03zu\"}]}}\n" :
		                      "{\"type\":\"user\",\"cwd\":\"/x\",\"message\":"
		                      "{\"content\":\"hit %03zu\"}}\n", k);
	o = search_of(big, n, "hit ", 0);
	CHECK("search: the cap on a turn boundary keeps 20 whole turns "
	      "(20 x 25), more (NIT-UF1)",
	      o && count_of(o, "\"who\":") == 500 &&
	      strstr(o, "\"snippet\":\"hit 999\"") &&
	      strstr(o, "\"snippet\":\"hit 500\"") &&
	      !strstr(o, "\"snippet\":\"hit 499\"") &&
	      strstr(o, "\"more\":true"));
	free(o);

	/* #457: one turn of 600 answers keeps its newest 500 (the hard cap),
	** more; 2 turns of 30 hits keep all 60, no more */
	n = (size_t)snprintf(big, sizeof big, "{\"type\":\"user\",\"cwd\":"
	                     "\"/x\",\"message\":{\"content\":\"go\"}}\n");
	for (k = 0; k < 600; k++)
		n += (size_t)snprintf(big + n, sizeof big - n,
		                      "{\"type\":\"assistant\",\"message\":{"
		                      "\"content\":[{\"type\":\"text\",\"text\":"
		                      "\"hit %03zu\"}]}}\n", k);
	o = search_of(big, n, "hit ", 0);
	CHECK("search: one turn of 600 hits: its newest 500 (599 down to 100), "
	      "more (#457)",
	      o && count_of(o, "\"who\":") == 500 &&
	      strstr(o, "\"snippet\":\"hit 599\"") &&
	      strstr(o, "\"snippet\":\"hit 100\"") &&
	      !strstr(o, "\"snippet\":\"hit 099\"") &&
	      strstr(o, "\"more\":true"));
	free(o);
	for (n = 0, k = 0; k < 60; k++)
		n += (size_t)snprintf(big + n, sizeof big - n, k % 30 ?
		                      "{\"type\":\"assistant\",\"message\":{"
		                      "\"content\":[{\"type\":\"text\",\"text\":"
		                      "\"hit %02zu\"}]}}\n" :
		                      "{\"type\":\"user\",\"cwd\":\"/x\",\"message\":"
		                      "{\"content\":\"hit %02zu\"}}\n", k);
	o = search_of(big, n, "hit ", 0);
	CHECK("search: 2 turns of 30 hits: all 60, no more (#457)",
	      o && count_of(o, "\"who\":") == 60 &&
	      strstr(o, "\"more\":false"));
	free(o);

	/* the snippet: about 160 bytes on UTF-8 boundaries, controls as one
	** space */
	n = (size_t)snprintf(big, sizeof big, "{\"type\":\"user\",\"message\":"
	                     "{\"content\":\"");
	for (k = 0; k < 150; k++)
		n += (size_t)snprintf(big + n, sizeof big - n, "\xc3\xa9");
	n += (size_t)snprintf(big + n, sizeof big - n,
	                      "\\t\\u0001 \\u0085 FOUNDIT");
	for (k = 0; k < 150; k++)
		n += (size_t)snprintf(big + n, sizeof big - n, "\xe2\x82\xac");
	n += (size_t)snprintf(big + n, sizeof big - n, "\"}}\n");
	o = search_of(big, n, "foundit", 0);
	{
		const char *a = o ? strstr(o, "\"snippet\":\"") : NULL;
		const char *z = a ? strstr(a + 11, "\"}") : NULL;

		/* #456: a window starting inside the é run moves to the next
		** word and leads with "… " */
		CHECK("search: the snippet is cut at words, never more than "
		      "160 bytes, controls as one space",
		      a && z && z - (a + 11) <= 164 &&
		      u8_ok((const unsigned char *)o) &&
		      !strstr(o, "\xef\xbf\xbd") &&
		      !strncmp(a + 11, "\xe2\x80\xa6 FOUNDIT\xe2\x82\xac", 14));
	}
	free(o);

	/* NIT-UC3: NBSP and U+0085 are word breaks; a head word longer than
	** the window is dropped like the tail's */
	n = (size_t)snprintf(big, sizeof big, "{\"type\":\"user\",\"message\":"
	                     "{\"content\":\"");
	for (k = 0; k < 40; k++)
		n += (size_t)snprintf(big + n, sizeof big - n,
		                      "w%03zu\xc2\xa0", k);
	n += (size_t)snprintf(big + n, sizeof big - n, "ZEBRA");
	for (k = 0; k < 40; k++)
		n += (size_t)snprintf(big + n, sizeof big - n,
		                      "\xc2\x85w%03zu", k);
	n += (size_t)snprintf(big + n, sizeof big - n, "\"}}\n");
	o = search_of(big, n, "zebra", 0);
	{
		const char *a = o ? strstr(o, "\"snippet\":\"") : NULL;
		const char *z = a ? strstr(a + 11, "\"}") : NULL;

		CHECK("search: NBSP and U+0085 are word breaks: the snippet "
		      "starts and ends on a whole word",
		      a && z && !strncmp(a + 11, "\xe2\x80\xa6 w0", 6) &&
		      z[-4] == 'w' && z[-1] >= '0' && z[-1] <= '9' &&
		      !strstr(o, "\xc2\xa0") && !strstr(o, "\xc2\x85"));
	}
	free(o);
	n = (size_t)snprintf(big, sizeof big, "{\"type\":\"user\",\"message\":"
	                     "{\"content\":\"");
	for (k = 0; k < 300; k++)
		big[n++] = 'x';
	n += (size_t)snprintf(big + n, sizeof big - n, " QUOKKA tail\"}}\n");
	o = search_of(big, n, "quokka", 0);
	{
		const char *a = o ? strstr(o, "\"snippet\":\"") : NULL;

		CHECK("search: a head word longer than the window is dropped, "
		      "the match kept whole",
		      a && !strncmp(a + 11, "\xe2\x80\xa6 QUOKKA tail\"", 16));
	}
	free(o);

	/* Codex: a call's output names its call; the argument values */
	{
		static const char t[] =
		    "{\"timestamp\":\"2026-11-10T10:00:00.000Z\",\"type\":"
		    "\"response_item\",\"payload\":{\"type\":\"function_call\","
		    "\"name\":\"shell\",\"call_id\":\"c9\",\"arguments\":"
		    "\"{\\\"command\\\":[\\\"ls\\\",\\\"Quux\\\"]}\"}}\n"
		    "{\"timestamp\":\"2026-11-10T10:00:01.000Z\",\"type\":"
		    "\"response_item\",\"payload\":{\"type\":"
		    "\"function_call_output\",\"call_id\":\"c9\",\"output\":"
		    "\"quux.c\"}}\n"
		    "{\"timestamp\":\"2026-11-10T10:00:02.000Z\",\"type\":"
		    "\"response_item\",\"payload\":{\"type\":\"reasoning\","
		    "\"summary\":[{\"type\":\"summary_text\",\"text\":\"quux\"}]}}\n";

		o = search_of(t, sizeof t - 1, "QUUX", 1);
		CHECK("search: Codex: the output under its call's name, then the "
		      "call's argument; reasoning never",
		      o && count_of(o, "\"who\":") == 2 &&
		      strstr(o, "\"who\":\"tool\",\"tool\":\"shell\",\"snippet\":"
		             "\"quux.c\"},{") &&
		      strstr(o, "\"who\":\"tool\",\"tool\":\"shell\",\"snippet\":"
		             "\"Quux\"}]"));
		free(o);
	}
	/* #499: Codex, words in any order; the phrase's hit ranks first */
	{
		static const char t[] =
		    "{\"timestamp\":\"2026-11-10T10:00:00.000Z\",\"type\":"
		    "\"response_item\",\"payload\":{\"type\":\"message\",\"role\":"
		    "\"assistant\",\"content\":[{\"type\":\"output_text\",\"text\":"
		    "\"the retry backoff\"}]}}\n"
		    "{\"timestamp\":\"2026-11-10T10:00:01.000Z\",\"type\":"
		    "\"response_item\",\"payload\":{\"type\":\"message\",\"role\":"
		    "\"assistant\",\"content\":[{\"type\":\"output_text\",\"text\":"
		    "\"backoff between retries\"}]}}\n";

		o = search_of(t, sizeof t - 1, "retry backoff", 1);
		CHECK("search words: Codex, the phrase first, then the newer "
		      "reordered one",
		      o && count_of(o, "\"who\":") == 2 &&
		      strstr(o, "\"snippet\":\"the retry backoff\"},{") &&
		      strstr(o, "\"snippet\":\"backoff between retries\"}]"));
		free(o);
	}

	/* the shell ring: commands as user, rows as tool under the block's
	** chapter, newest first; 2 blocks are 2 turns: all their hits (#457) */
	{
		static struct xr_rec r[200];
		static char rows[60][8];
		struct xr_chapters c;
		struct xr_shell sh;
		struct xr_search *s = xr_search_new("ROW", 0);
		char *b = NULL;
		size_t bl = 0, rn = 0;
		FILE *f;
		static const struct { int kind, flags; const char *t; } h[] = {
			{ RING_K_MARK, 0, "A" }, { RING_K_PROMPT, 0, "row$" },
			{ RING_K_MARK, 0, "B" }, { RING_K_INPUT, 0, "seq row" },
			{ RING_K_MARK, RING_F_INPUT, "C" },
		};

		for (int blk = 0; blk < 2; blk++)
		{
			for (k = 0; k < 5; k++, rn++)
			{
				r[rn].kind = h[k].kind;
				r[rn].flags = h[k].flags;
				r[rn].text = h[k].t;
			}
			for (k = 0; k < 30; k++, rn++)
			{
				snprintf(rows[blk * 30 + k], sizeof rows[0], "row %02zu",
				         blk * 30 + k);
				r[rn].kind = RING_K_OUTPUT;
				r[rn].text = rows[blk * 30 + k];
			}
			r[rn].kind = RING_K_MARK;
			r[rn].flags = RING_F_EXIT;
			r[rn++].text = "D;0";
		}
		for (k = 0; k < rn; k++)
		{
			r[k].seq = 500 + k;
			r[k].t = 2000 + (uint32_t)k;
			r[k].len = strlen(r[k].text);
		}
		xr_shell_begin(&sh, &c);
		for (k = 0; s && k < rn; k++)
		{
			xr_shell_feed(&sh, &r[k]);
			xr_search_rec(s, &sh, &r[k]);
		}
		xr_shell_end(&sh);
		xr_chapters_free(&c);
		if (s)
		{
			xr_search_ring_end(s);
			if ((f = open_memstream(&b, &bl)))
			{
				xr_search_print(f, s, "s", "m1", "shell", NULL);
				fclose(f);
				search_v1(b);
			}
		}
		/* the second block's prompt record is r[37]: s537 */
		CHECK("search: shell: 62 hits in 2 blocks, all kept (row 59 "
		      "down), the rows under their block, the command under its "
		      "own; the prompt never; no more",
		      b && count_of(b, "\"who\":") == 62 &&
		      strstr(b, "\"snippet\":\"row 00\"") &&
		      strstr(b, "\"hits\":[{\"chapter\":\"s537\",\"offset\":570,"
		             "\"at\":2070,\"who\":\"tool\",\"tool\":null,"
		             "\"snippet\":\"row 59\"}") &&
		      strstr(b, "{\"chapter\":\"s537\",\"offset\":539,\"at\":2039,"
		             "\"who\":\"user\",\"tool\":null,\"snippet\":"
		             "\"seq row\"}") &&
		      strstr(b, "{\"chapter\":\"s501\",\"offset\":534,\"at\":2034,"
		             "\"who\":\"tool\",\"tool\":null,\"snippet\":"
		             "\"row 29\"}") &&
		      !strstr(b, "row$") && strstr(b, "\"more\":false"));
		if (b && !strstr(b, "\"offset\":570,"))
			fprintf(stderr, "  got: %.400s\n", b);
		free(b);
		xr_search_free(s);
	}
	/* #457: 60 blocks of 2 hits (the command, its output): the newest 50
	** blocks' 100 hits, more */
	{
		static struct xr_rec r[60 * 7];
		static char rows[60][8];
		struct xr_chapters c;
		struct xr_shell sh;
		struct xr_search *s = xr_search_new("ROW", 0);
		char *b = NULL;
		size_t bl = 0, rn = 0;
		FILE *f;

		for (k = 0; k < 60; k++)
		{
			snprintf(rows[k], sizeof rows[0], "row %02zu", k);
			r[rn].kind = RING_K_MARK, r[rn++].text = "A";
			r[rn].kind = RING_K_PROMPT, r[rn++].text = "$";
			r[rn].kind = RING_K_MARK, r[rn++].text = "B";
			r[rn].kind = RING_K_INPUT, r[rn++].text = "cmd row";
			r[rn].kind = RING_K_MARK, r[rn].flags = RING_F_INPUT;
			r[rn++].text = "C";
			r[rn].kind = RING_K_OUTPUT, r[rn++].text = rows[k];
			r[rn].kind = RING_K_MARK, r[rn].flags = RING_F_EXIT;
			r[rn++].text = "D;0";
		}
		for (k = 0; k < rn; k++)
		{
			r[k].seq = 500 + k;
			r[k].t = 2000 + (uint32_t)k;
			r[k].len = strlen(r[k].text);
		}
		xr_shell_begin(&sh, &c);
		for (k = 0; s && k < rn; k++)
		{
			xr_shell_feed(&sh, &r[k]);
			xr_search_rec(s, &sh, &r[k]);
		}
		xr_shell_end(&sh);
		xr_chapters_free(&c);
		if (s)
		{
			xr_search_ring_end(s);
			if ((f = open_memstream(&b, &bl)))
			{
				xr_search_print(f, s, "s", "m1", "shell", NULL);
				fclose(f);
				search_v1(b);
			}
		}
		CHECK("search: shell: 60 blocks of 2 hits: the newest 50 blocks' "
		      "100 (row 59 down to 10), newest first, more (#457)",
		      b && count_of(b, "\"who\":") == 100 &&
		      count_of(b, "\"snippet\":\"cmd row\"") == 50 &&
		      strstr(b, "\"snippet\":\"row 59\"") &&
		      strstr(b, "\"snippet\":\"row 10\"") &&
		      !strstr(b, "\"snippet\":\"row 09\"") &&
		      strstr(b, "\"snippet\":\"row 59\"") <
		      strstr(b, "\"snippet\":\"row 10\"") &&
		      strstr(b, "\"more\":true"));
		if (b && count_of(b, "\"who\":") != 100)
			fprintf(stderr, "  got: %.600s\n", b);
		free(b);
		xr_search_free(s);
	}
	/* NIT-UF1: 40 blocks of 25 hits (the command, 24 rows): the ring cap
	** is on a block boundary: 20 whole blocks (500 hits), more */
	{
		static struct xr_rec r[40 * 30];
		static char rows[40 * 24][12];
		struct xr_chapters c;
		struct xr_shell sh;
		struct xr_search *s = xr_search_new("ROW", 0);
		char *b = NULL;
		size_t bl = 0, rn = 0, q = 0;
		FILE *f;

		for (k = 0; k < 40; k++)
		{
			r[rn].kind = RING_K_MARK, r[rn++].text = "A";
			r[rn].kind = RING_K_PROMPT, r[rn++].text = "$";
			r[rn].kind = RING_K_MARK, r[rn++].text = "B";
			r[rn].kind = RING_K_INPUT, r[rn++].text = "cmd ROW";
			r[rn].kind = RING_K_MARK, r[rn].flags = RING_F_INPUT;
			r[rn++].text = "C";
			for (size_t j = 0; j < 24; j++, q++, rn++)
			{
				snprintf(rows[q], sizeof rows[0], "ROW %04zu", q);
				r[rn].kind = RING_K_OUTPUT, r[rn].text = rows[q];
			}
			r[rn].kind = RING_K_MARK, r[rn].flags = RING_F_EXIT;
			r[rn++].text = "D;0";
		}
		for (k = 0; k < rn; k++)
		{
			r[k].seq = 500 + k;
			r[k].t = 2000 + (uint32_t)k;
			r[k].len = strlen(r[k].text);
		}
		xr_shell_begin(&sh, &c);
		for (k = 0; s && k < rn; k++)
		{
			xr_shell_feed(&sh, &r[k]);
			xr_search_rec(s, &sh, &r[k]);
		}
		xr_shell_end(&sh);
		xr_chapters_free(&c);
		if (s)
		{
			xr_search_ring_end(s);
			if ((f = open_memstream(&b, &bl)))
			{
				xr_search_print(f, s, "s", "m1", "shell", NULL);
				fclose(f);
				search_v1(b);
			}
		}
		CHECK("search: shell: the cap on a block boundary keeps 20 whole "
		      "blocks (500 hits), more (NIT-UF1)",
		      b && count_of(b, "\"who\":") == 500 &&
		      count_of(b, "\"snippet\":\"cmd ROW\"") == 20 &&
		      strstr(b, "\"snippet\":\"ROW 0959\"") &&
		      strstr(b, "\"snippet\":\"ROW 0480\"") &&
		      !strstr(b, "\"snippet\":\"ROW 0479\"") &&
		      strstr(b, "\"more\":true"));
		if (b && count_of(b, "\"who\":") != 500)
			fprintf(stderr, "  got: %.300s\n", b);
		free(b);
		xr_search_free(s);
	}
}

/* ---- #299: a light window's chapter anchors ----------------------------- */

/* CT-12's hits as (offset, chapter) by a full read or light's windows */
struct an_hit { uint64_t off; char ch[48]; };
struct an_set { struct an_hit v[600]; int n; };

static void
an_sink(void *ctx, const struct xr_hit *h)
{
	struct an_set *a = ctx;

	if (strcmp(h->sp->key, "ticket:CT-12") || a->n == 600)
		return;
	a->v[a->n].off = h->off;
	snprintf(a->v[a->n++].ch, 48, "%s", h->chapter ? h->chapter : "");
}

/* body read by --full (light 0) or light (1): its hits in a; full also
** gives its chapters in c (else NULL) */
static void
an_read(const char *body, size_t n, int light, struct an_set *a,
        struct xr_chapters *c)
{
	char path[] = "/tmp/xray_unit.XXXXXX";
	struct xr_sink k = { an_sink, a };
	struct xr_chapters none;
	int fd = mkstemp(path), capped;

	a->n = 0;
	if (fd < 0)
		return;
	unlink(path);
	if (write(fd, body, n) == (ssize_t)n)
	{
		D = xr_claude_new();
		xr_claude_refs(D, &k, 0x1f, NULL, NULL);
		if (light)
			(void)xr_claude_newest(D, fd, n, &capped);
		else
			(void)xr_claude_read(D, fd, n, &capped);
		xr_claude_end(D, 0x1f, c ? c : &none);
		xr_claude_free(D);
		if (!c)
			xr_chapters_free(&none);
	}
	close(fd);
}

static const char *
an_at(const struct an_set *a, uint64_t off)
{
	for (int k = 0; k < a->n; k++)
		if (a->v[k].off == off)
			return a->v[k].ch;
	return NULL;
}

/* search's hits: "chapter":<null|"a">,"offset":<o>; the one at off, "" null,
** NULL none */
static const char *
an_sr(const char *o, uint64_t off, char out[48])
{
	char want[40];
	const char *p, *e;

	snprintf(want, sizeof want, ",\"offset\":%llu,", (unsigned long long)off);
	for (p = o; p && (p = strstr(p, "{\"chapter\":")); p++)
	{
		p += 11;
		e = *p == '"' ? strchr(p + 1, '"') + 1 : p + 4;
		if (strncmp(e, want, strlen(want)))
			continue;
		snprintf(out, 48, "%.*s", *p == '"' ? (int)(e - p - 2) : 0, p + 1);
		return out;
	}
	return NULL;
}

/* light's anchors and search's that differ from --full's at that offset or
** name no chapter --full has (each must be null or the full read's) */
static int
an_wrong(const char *body, size_t n, int search)
{
	static struct an_set f, l;
	struct xr_chapters c;
	int k, bad = 0;
	size_t i;
	char s[48];
	char *o = search ? search_of(body, n, "CT-12", 0) : NULL;

	an_read(body, n, 0, &f, &c);
	an_read(body, n, 1, &l, NULL);
	for (k = 0; k < (search ? f.n : l.n); k++)
	{
		uint64_t off = search ? f.v[k].off : l.v[k].off;
		const char *got = search ? an_sr(o, off, s) : l.v[k].ch;
		const char *fc = an_at(&f, off);
		int known = 0;

		if (!got || !got[0])
			continue;
		for (i = 0; i < c.n; i++)
			known |= !strcmp(xr_chapter_at(&c, i)->anchor, got);
		bad += !known || !fc || strcmp(got, fc);
	}
	xr_chapters_free(&c);
	free(o);
	return bad;
}

/* a line of exactly 100 bytes with its '\n': a prompt or an answer */
static size_t
an_line(char *b, int prompt, const char *t)
{
	int n = prompt
	        ? snprintf(b, 101, "{\"type\":\"user\",\"message\":{\"content\":"
	                   "\"%s %s", t, "")
	        : snprintf(b, 101, "{\"type\":\"assistant\",\"message\":{\"content"
	                   "\":[{\"type\":\"text\",\"text\":\"%s %s", t, "");
	const char *z = prompt ? "\"}}" : "\"}]}}";

	memset(b + n, 'z', (size_t)(99 - n) - strlen(z));
	memcpy(b + 99 - strlen(z), z, strlen(z));
	b[99] = '\n';
	return 100;
}

static void
t_anchors(void)
{
	/* 16 lines of 100 bytes; light windows of 200 bytes and --search's of
	** 300 (xr_lim.line 298) both hold lines 2k and 2k+1 */
	static const struct { int prompt; const char *t; } L[] = {
		{ 0, "a0 CT-12" }, { 1, "q1" }, { 0, "a2 CT-12" },
		{ 1, "q3 CT-12" }, { 1, "q4 CT-12" }, { 0, "a5 CT-12" },
		{ 0, "a6" }, { 1, "q7 CT-12" }, { 0, "a8" }, { 1, "q9" },
		{ 1, "q10 CT-12" }, { 0, "a11 CT-12" }, { 0, "a12" },
		{ 0, "a13" }, { 1, "q14 CT-12" }, { 0, "a15" },
	};
	static struct an_set f, l;
	static char body[40000];
	char s[48];
	size_t n = 0, k;
	struct xr_limits l0 = xr_lim;
	struct xr_chapters c;
	const char *o;
	char *sr;
	unsigned seed = 299;
	int bad;

	for (k = 0; k < 16; k++)
		n += an_line(body + n, L[k].prompt, L[k].t);
	xr_lim.chunk = 200;
	xr_lim.line = 298;
	an_read(body, n, 0, &f, &c);
	xr_chapters_free(&c);
	an_read(body, n, 1, &l, NULL);
	CHECK("anchors: --full: a0 f1f:0, a2 under q1, q4 and a5 merged into "
	      "q3's, q10 into q9's, q14 its own",
	      f.n == 9 && !strcmp(an_at(&f, 0), "f1f:0") &&
	      !strcmp(an_at(&f, 200), "f1f:100") &&
	      !strcmp(an_at(&f, 400), "f1f:300") &&
	      !strcmp(an_at(&f, 500), "f1f:300") &&
	      !strcmp(an_at(&f, 1000), "f1f:900") &&
	      !strcmp(an_at(&f, 1400), "f1f:1400"));
	CHECK("anchors: light, the window at offset 0 keeps its partial "
	      "chapter", l.n == 9 && (o = an_at(&l, 0)) && !strcmp(o, "f1f:0"));
	CHECK("anchors: light, a mention before its window's first prompt has "
	      "no chapter", (o = an_at(&l, 200)) && !o[0]);
	CHECK("anchors: light, a mention after a prompt its window opened past "
	      "a step keeps the anchor (q3, q7)",
	      (o = an_at(&l, 300)) && !strcmp(o, "f1f:300") &&
	      (o = an_at(&l, 700)) && !strcmp(o, "f1f:700"));
	CHECK("anchors: light, a prompt merged across a window boundary has no "
	      "chapter, nor the line after it (q4, a5, q10, a11)",
	      (o = an_at(&l, 400)) && !o[0] && (o = an_at(&l, 500)) && !o[0] &&
	      (o = an_at(&l, 1000)) && !o[0] && (o = an_at(&l, 1100)) && !o[0]);
	CHECK("anchors: light, a window's first prompt after a step is null too "
	      "(its window cannot tell)", (o = an_at(&l, 1400)) && !o[0]);
	sr = search_of(body, n, "CT-12", 0);
	CHECK("anchors: --search, a prompt merged across a window boundary: the "
	      "older chapter, never its window's own (q4, a5, q10)",
	      an_sr(sr, 400, s) && !strcmp(s, "f1f:300") &&
	      an_sr(sr, 500, s) && !strcmp(s, "f1f:300") &&
	      an_sr(sr, 1000, s) && !strcmp(s, "f1f:900"));
	CHECK("anchors: --search, a window's first prompt after a step in the "
	      "older window keeps its own (q14)",
	      an_sr(sr, 1400, s) && !strcmp(s, "f1f:1400"));
	free(sr);
	CHECK("anchors: every light and --search anchor is --full's",
	      !an_wrong(body, n, 0) && !an_wrong(body, n, 1));

	/* past the range: head 400 (lines 0-3, q3's lead open), tail 600 from
	** q10 (light's window there starts at the tail range's first line):
	** --full reads on from the head, so q10 and a11 are q3's */
	xr_lim.head = 400;
	xr_lim.tail = 600;
	an_read(body, n, 0, &f, &c);
	xr_chapters_free(&c);
	an_read(body, n, 1, &l, NULL);
	sr = search_of(body, n, "CT-12", 0);
	CHECK("anchors: a window at the tail range's first line: --full gives "
	      "the head's chapter, light none, --search none",
	      (o = an_at(&f, 1000)) && !strcmp(o, "f1f:300") &&
	      (o = an_at(&l, 1000)) && !o[0] &&
	      (o = an_at(&l, 1100)) && !o[0] &&
	      an_sr(sr, 1000, s) && !s[0]);
	free(sr);
	CHECK("anchors: past the range, every light and --search anchor is "
	      "--full's", !an_wrong(body, n, 0) && !an_wrong(body, n, 1));
	/* a tail from a11 (a step): --search's window holds q10 in the
	** middle, which the full read never sees */
	xr_lim.tail = 500;
	CHECK("anchors: a tail from a step, light's and --search's anchors are "
	      "--full's", !an_wrong(body, n, 0) && !an_wrong(body, n, 1));
	xr_lim = l0;

	/* random turns (prompts, back-to-back prompts, images, answers) under
	** windows of several sizes: no anchor --full does not give */
	bad = 0;
	for (int r = 0; r < 40; r++)
	{
		n = 0;
		for (k = 0; k < 150; k++)
		{
			unsigned x = (seed = seed * 1103515245u + 12345u) >> 16;
			const char *m = x % 7 < 1 ? " CT-12" : "";

			if (n > sizeof body - 200)
				break;
			n += (size_t)snprintf(body + n, sizeof body - n,
			     x % 10 < 3 ? "{\"type\":\"user\",\"message\":{\"content\":"
			                  "\"q%zu%s %.*s\"}}\n"
			     : x % 10 < 4 ? "{\"type\":\"user\",\"message\":{\"content\":"
			                    "[{\"type\":\"image\"}]},\"x\":\"%zu%s%.*s\"}\n"
			     : "{\"type\":\"assistant\",\"message\":{\"content\":[{"
			       "\"type\":\"text\",\"text\":\"a%zu%s %.*s\"}]}}\n",
			     k, m, (int)(x / 10 % 40), "zzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzz");
		}
		xr_lim.chunk = 150 + (size_t)r * 37;
		xr_lim.line = 200 + (size_t)r * 37;
		bad += an_wrong(body, n, 0) + an_wrong(body, n, 1);
	}
	xr_lim = l0;
	CHECK("anchors: 40 random transcripts, windows of 150 to 1643 bytes: "
	      "every light and --search anchor is --full's", bad == 0);
	if (bad)
		fprintf(stderr, "  %d wrong anchors\n", bad);
}

/* ---- #303: light keeps the newest 200; a window's cwd; the head's end -- */

/* key's --ref lines over body, scope project, no clock: light (full 0) or
** --full; the first and progress lines out */
static char *
nw_scan(const char *body, size_t n, const char *key, int cx, int full)
{
	char path[] = "/tmp/xray_unit.XXXXXX", *o = NULL, *p, *q, *w;
	size_t ol = 0;
	FILE *f = open_memstream(&o, &ol);
	int fd = mkstemp(path), capped = 0;
	struct xr_scan *x = NULL;
	struct xr_claude *d = NULL;
	struct xr_chapters ch;
	struct xr_sink k;

	if (fd >= 0)
		unlink(path);
	xr_noclock = 1;
	if (f && fd >= 0 && write(fd, body, n) == (ssize_t)n &&
	    (x = xr_scan_new(f, key, "s", "", 1, full, 0, 300, xr_now_ms())))
	{
		xr_scan_scope(x, 1);
		if (xr_scan_first(x, "11111111-2222-4333-8444-555555555555",
		                  XR_TICKET, key) == 0 && (d = xr_claude_new()))
		{
			if (cx)
				xr_claude_codex(d);
			xr_scan_sink(x, &k);
			xr_claude_refs(d, &k, 0x1f, xr_scan_tick, x);
			if (full)
				(void)xr_claude_read(d, fd, n, &capped);
			else
				(void)xr_claude_newest(d, fd, n, &capped);
			xr_claude_end(d, 0x1f, &ch);
			xr_chapters_free(&ch);
			xr_scan_file(x, n, xr_claude_too_long(d), capped, 0);
			(void)xr_scan_done(x);
		}
	}
	xr_claude_free(d);
	xr_scan_free(x);
	if (fd >= 0)
		close(fd);
	if (f)
		fclose(f);
	xr_noclock = 0;
	for (p = w = o; p && *p; p = q)
	{
		q = strchr(p, '\n');
		q = q ? q + 1 : p + strlen(p);
		if (strncmp(p, "{\"schema\":1,\"first\"", 19) &&
		    strncmp(p, "{\"schema\":1,\"progress\"", 22))
		{
			memmove(w, p, (size_t)(q - p));
			w += q - p;
		}
	}
	if (w)
		*w = '\0';
	return o;
}

/* the mention lines' offsets in o, in order (at most max); how many */
static int
nw_offs(const char *o, uint64_t *v, int max)
{
	const char *p;
	int m = 0;

	for (p = o; p && (p = strstr(p, "{\"schema\":1,\"mention\"")); p++)
	{
		const char *e = strchr(p, '\n'), *q = strstr(p, "\"offset\":");

		if (q && (!e || q < e) && m < max)
			v[m++] = strtoull(q + 9, NULL, 10);
	}
	return m;
}

/* the tally's count, -1 none */
static long long
nw_count(const char *o)
{
	const char *p = o ? strstr(o, "\"tally\":") : NULL;

	return p && (p = strstr(p, "\"count\":")) ? atoll(p + 8) : -1;
}

static int
nw_cmp(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;

	return x < y ? -1 : x > y;
}

/* light and --full agree on key over body: the count, and the mention
** lines (as sets) when both keep them all; *cnt the count */
static int
nw_same(const char *body, size_t n, const char *key, int cx, long long *cnt)
{
	static uint64_t a[256], b[256];
	char *l = nw_scan(body, n, key, cx, 0), *f = nw_scan(body, n, key, cx, 1);
	long long c = nw_count(f);
	int na = nw_offs(l, a, 256), nb = nw_offs(f, b, 256), ok;

	qsort(a, (size_t)na, sizeof *a, nw_cmp);
	qsort(b, (size_t)nb, sizeof *b, nw_cmp);
	ok = c >= 0 && nw_count(l) == c && na == nb &&
	     (c > 200 || !memcmp(a, b, (size_t)na * sizeof *a));
	if (!ok)
		fprintf(stderr, "  %s: light %lld (%d lines), full %lld (%d)\n",
		        key, nw_count(l), na, c, nb);
	*cnt = c;
	free(l);
	free(f);
	return ok;
}

/* a Claude line of exactly w bytes (with '\n', w >= 120): an answer with t,
** or with cwd c (a user entry; esc: its key written "cwd") */
static size_t
nw_line(char *b, size_t w, const char *t, const char *c, int esc)
{
	int n = c ? snprintf(b, w + 1, "{\"type\":\"user\",\"%s\":\"%s\","
	                     "\"message\":{\"content\":\"%s ",
	                     esc ? "c\\u0077d" : "cwd", c, t)
	        : snprintf(b, w + 1, "{\"type\":\"assistant\",\"message\":"
	                   "{\"content\":[{\"type\":\"text\",\"text\":\"%s ", t);
	const char *z = c ? "\"}}" : "\"}]}}";

	memset(b + n, 'z', w - 1 - (size_t)n - strlen(z));
	memcpy(b + w - 1 - strlen(z), z, strlen(z));
	b[w - 1] = '\n';
	return w;
}

static void
t_newest(void)
{
	static char body[400000];
	static uint64_t v[300];
	struct xr_limits l0 = xr_lim;
	size_t n = 0, k;
	long long c = 0, c2 = 0;
	unsigned seed = 303;
	char *o;
	int m, ok, bad;

	/* MED-X1: 260 answers of 100 bytes naming CT-12 */
	for (k = 0; k < 260; k++)
		n += an_line(body + n, 0, "CT-12");
	o = nw_scan(body, n, "ticket:CT-12", 0, 0);
	m = nw_offs(o, v, 300);
	for (ok = m == 200, k = 0; ok && k < 200; k++)
		ok = v[k] == (60 + k) * 100;
	CHECK("newest: light, 260 mention lines in one window: the newest 200, "
	      "in file order, 60 dropped (#303)",
	      ok && o && strstr(o, "\"count\":260,") &&
	      strstr(o, "\"mentions_dropped\":60}"));
	free(o);
	/* windows of 30: lines 230-259 first, ..., 80-109, then 60-79 of the
	** window 50-79 (its newest, not its oldest) */
	xr_lim.chunk = 3000;
	o = nw_scan(body, n, "ticket:CT-12", 0, 0);
	m = nw_offs(o, v, 300);
	for (ok = m == 200, k = 0; ok && k < 200; k++)
		ok = v[k] == (k < 180 ? 230 - k / 30 * 30 + k % 30 : k - 120) * 100;
	CHECK("newest: light, windows of 30 of them: the newest 200, the newest "
	      "window first, file order within one (#303)", ok);
	if (!ok && m > 0)
		fprintf(stderr, "  %d lines, the first at %llu\n", m,
		        (unsigned long long)v[0]);
	free(o);
	o = nw_scan(body, n, "ticket:CT-12", 0, 1);
	m = nw_offs(o, v, 300);
	for (ok = m == 200 && v[0] == 0, k = 1; ok && k < 200; k++)
		ok = v[k] == (60 + k) * 100;
	CHECK("newest: --full still gives the first and the newest 199", ok);
	free(o);

	/* MED-X2: a cwd only on the first line, src/main.c:12 every 10th line,
	** windows of 10 lines */
	n = nw_line(body, 200, "start", "/w/p", 0);
	for (k = 1; k < 400; k++)
		n += nw_line(body + n, 100, k % 10 ? "pad" : "edit src/main.c:12", NULL,
		             0);
	CHECK("cwd: a window with no cwd line resolves a relative path with the "
	      "cwd the full read has there (39, as --full)",
	      nw_same(body, n, "file:/w/p/src/main.c", 0, &c) && c == 39);
	/* the key written with an escape: the full read takes it */
	n = nw_line(body, 200, "start", "/w/p", 1);
	for (k = 1; k < 400; k++)
		n += nw_line(body + n, 100, k % 10 ? "pad" : "edit src/main.c:12", NULL,
		             0);
	CHECK("cwd: a cwd key written \"c\\u0077d\" is found too",
	      nw_same(body, n, "file:/w/p/src/main.c", 0, &c) && c == 39);
	/* the cwd line 3000 bytes long, past a window, then a long line with no
	** cwd between it and the mentions */
	n = nw_line(body, 3000, "start", "/w/p", 0);
	n += nw_line(body + n, 2500, "long", NULL, 0);
	for (k = 2; k < 400; k++)
		n += nw_line(body + n, 100, k % 10 ? "pad" : "edit src/main.c:12", NULL,
		             0);
	CHECK("cwd: a cwd line longer than a window, a long line after it",
	      nw_same(body, n, "file:/w/p/src/main.c", 0, &c) && c == 39);
	/* the cwd changes: /w/a, then /w/p from line 200 on (19 each) */
	n = nw_line(body, 200, "start", "/w/a", 0);
	for (k = 1; k < 400; k++)
		n += k == 200 ? nw_line(body + n, 200, "moved", "/w/p", 0)
		     : nw_line(body + n, 100, k % 10 ? "pad" : "edit src/main.c:12",
		               NULL, 0);
	ok = nw_same(body, n, "file:/w/a/src/main.c", 0, &c);
	ok &= nw_same(body, n, "file:/w/p/src/main.c", 0, &c2);
	CHECK("cwd: after a change of cwd, each window has the one in force at "
	      "its start (not the file's first, not a newer window's)",
	      ok && c == 19 && c2 == 19);
	/* past the range: the head (lines 0-9) has /w/a, the middle /w/p from
	** line 200 (#301: --ref reads it), the tail (lines 380-399, 2
	** mentions) none: --full reads on there from the head's, as --json */
	xr_lim.head = 1100;
	xr_lim.tail = 2000;
	ok = nw_same(body, n, "file:/w/a/src/main.c", 0, &c);
	ok &= nw_same(body, n, "file:/w/p/src/main.c", 0, &c2);
	CHECK("cwd: past the range, the middle has its own cwd, a tail window "
	      "the head's", ok && c == 21 && c2 == 17);
	xr_lim = l0;
	xr_lim.chunk = 1000;
	/* #293 meets #303: mentions only on lines 100 and 350, so the windows
	** between them are skipped, the one with the change to /w/p too */
	{
		size_t n2 = nw_line(body, 200, "start", "/w/a", 0);
		unsigned long sk = xr_skipped;

		for (k = 1; k < 400; k++)
			n2 += k == 200 ? nw_line(body + n2, 200, "moved", "/w/p", 0)
			      : nw_line(body + n2, 100, k == 100 || k == 350 ?
			                "edit src/main.c:12" : "pad", NULL, 0);
		ok = nw_same(body, n2, "file:/w/a/src/main.c", 0, &c);
		ok &= nw_same(body, n2, "file:/w/p/src/main.c", 0, &c2);
		CHECK("cwd: a cwd line in a skipped window still seeds the decoded "
		      "windows after it (#293 prefilter on)",
		      ok && c == 1 && c2 == 1 && xr_skipped - sk >= 60);
	}
	/* Codex: the cwd from session_meta and turn_context only; /w/p from
	** line 250 (35 mentions before, 7 after) */
	n = (size_t)snprintf(body, sizeof body, "{\"type\":\"session_meta\","
	                     "\"payload\":{\"id\":\"x\",\"cwd\":\"/w/a\"}}\n");
	for (k = 1; k < 300; k++)
		n += (size_t)snprintf(body + n, sizeof body - n, k % 100 == 50
		     ? "{\"type\":\"turn_context\",\"payload\":{\"cwd\":\"%s\"}}\n"
		     : CXI("{\"type\":\"message\",\"role\":\"assistant\",\"content\":"
		           "[{\"type\":\"output_text\",\"text\":\"%s\"}]}") "\n",
		     k % 100 == 50 ? (k < 200 ? "/w/a" : "/w/p")
		     : k % 7 ? "nothing to see in this line, padding it out"
		     : "edit src/main.c:42");
	ok = nw_same(body, n, "file:/w/a/src/main.c", 1, &c);
	ok &= nw_same(body, n, "file:/w/p/src/main.c", 1, &c2);
	CHECK("cwd: a Codex rollout, its cwd only in session_meta and "
	      "turn_context: light counts as --full",
	      ok && c == 35 && c2 == 7);
	xr_lim = l0;

	/* NIT-X3: 40 lines of 100 bytes, the head's end (1050) in line 10 */
	n = 0;
	for (k = 0; k < 40; k++)
		n += an_line(body + n, 0, k == 2 || k == 10 || k == 39 ? "CT-12"
		             : "x");
	xr_lim.head = 1050;
	xr_lim.tail = 1000;
	xr_lim.chunk = 300;
	o = nw_scan(body, n, "ticket:CT-12", 0, 0);
	m = nw_offs(o, v, 300);
	/* #301: --ref reads past the range, the cut line (10) and all */
	CHECK("head end: --ref reads past the range, light as --full",
	      nw_same(body, n, "ticket:CT-12", 0, &c) && c == 3 &&
	      m == 3 && v[0] == 3900 && v[1] == 1000 && v[2] == 200);
	free(o);
	xr_lim = l0;

	/* random transcripts, Claude and Codex: cwd lines (some escaped, some
	** relative, some long), mentions, fillers of any length, windows and
	** ranges of several sizes: light counts and lines as --full */
	bad = 0;
	for (int r = 0; r < 60; r++)
	{
		int cx = r % 3 == 2;
		static const char *const keys[] = { "file:/w/a/src/main.c",
		                                     "file:/w/b/src/main.c",
		                                     "ticket:CT-12" };

		n = 0;
		for (k = 0; k < 300 && n < sizeof body - 9000; k++)
		{
			unsigned x = (seed = seed * 1103515245u + 12345u) >> 8;
			const char *cw = x % 3 ? "/w/a" : x % 9 ? "/w/b" : "rel";
			const char *t = x % 5 == 0 ? "src/main.c:3 and CT-12"
			                : x % 5 == 1 ? "see main.c" : "pad";
			size_t w = 120 + x / 16 % (x % 13 ? 300 : 4000);

			if (cx)
				n += (size_t)snprintf(body + n, sizeof body - n, x % 11 == 0
				     ? "{\"type\":\"turn_context\",\"payload\":{\"cwd\":"
				       "\"%s\"}}\n"
				     : CXI("{\"type\":\"message\",\"role\":\"assistant\","
				           "\"content\":[{\"type\":\"output_text\",\"text\":"
				           "\"%s\"}]}") "\n", x % 11 == 0 ? cw : t);
			else
				n += nw_line(body + n, w, t, x % 11 == 0 ? cw : NULL,
				             x % 4 == 0);
		}
		xr_lim.chunk = 64 + (size_t)r * 41;
		xr_lim.line = r % 4 ? XR_LINE_MAX : 2000;
		if (r % 5 == 4)
			xr_lim.head = n / 3, xr_lim.tail = n / 3;
		for (k = 0; k < 3; k++)
			bad += !nw_same(body, n, keys[k], cx, &c);
		xr_lim = l0;
	}
	CHECK("cwd: 60 random transcripts x 3 keys, windows of 64 to 2483 bytes: "
	      "every light count and line as --full's", bad == 0);
	if (bad)
		fprintf(stderr, "  %d differ\n", bad);
}

/* json.c's dch_json_quote (QA 1.55.0 LOW-7): every code point a terminal
** acts on as \u, its neighbours raw */
static int
quoted(const char *s, const char *want)
{
	char b[64];

	return dch_json_quote(b, sizeof b, s) != SIZE_MAX && !strcmp(b, want);
}

static void
t_quote(void)
{
	CHECK("quote: U+061C, U+2028, U+2029 as \\u",
	      quoted("a\xd8\x9c" "b\xe2\x80\xa8" "c\xe2\x80\xa9",
	             "\"a\\u061cb\\u2028c\\u2029\""));
	CHECK("quote: C1, LRM, RLE, RLO, LRI, PDI as \\u, as before",
	      quoted("\xc2\x85\xe2\x80\x8e\xe2\x80\xab\xe2\x80\xae"
	             "\xe2\x81\xa6\xe2\x81\xa9",
	             "\"\\u0085\\u200e\\u202b\\u202e\\u2066\\u2069\""));
	CHECK("quote: U+061B, U+2027, U+202F, U+00A0 stay raw",
	      quoted("\xd8\x9b\xe2\x80\xa7\xe2\x80\xaf\xc2\xa0",
	             "\"\xd8\x9b\xe2\x80\xa7\xe2\x80\xaf\xc2\xa0\""));
}

/* #293: light --ref over body (a Codex rollout with cx) for key, its
** prefilter off (noskip) or on, the clock off: the lines but first (its
** elapsed_ms) and progress, malloc'd; *skipped the windows not decoded */
static char *
pf_scan(const char *body, size_t n, const char *key, int cx, int noskip,
        unsigned long *skipped)
{
	char path[] = "/tmp/xray_unit.XXXXXX", *o = NULL, *p, *q, *w;
	size_t ol = 0;
	unsigned long s0 = xr_skipped;
	FILE *f = open_memstream(&o, &ol);
	int fd = mkstemp(path), capped = 0;
	struct xr_scan *x = NULL;
	struct xr_claude *d = NULL;
	struct xr_chapters ch;
	struct xr_sink k;

	if (fd >= 0)
		unlink(path);
	xr_noclock = 1;
	xr_noskip = noskip;
	if (f && fd >= 0 && write(fd, body, n) == (ssize_t)n &&
	    (x = xr_scan_new(f, key, "s", "", 1, 0, 0, 300, xr_now_ms())) &&
	    xr_scan_first(x, "11111111-2222-4333-8444-555555555555", XR_TICKET,
	                  key) == 0 && (d = xr_claude_new()))
	{
		if (cx)
			xr_claude_codex(d);
		xr_scan_sink(x, &k);
		xr_claude_refs(d, &k, 0x1f, xr_scan_tick, x);
		(void)xr_claude_newest(d, fd, n, &capped);
		xr_claude_end(d, 0x1f, &ch);
		xr_chapters_free(&ch);
		xr_scan_file(x, n, xr_claude_too_long(d), capped, 0);
		(void)xr_scan_done(x);
	}
	xr_claude_free(d);
	xr_scan_free(x);
	if (fd >= 0)
		close(fd);
	if (f)
		fclose(f);
	xr_noclock = xr_noskip = 0;
	*skipped = xr_skipped - s0;
	for (p = w = o; p && *p; p = q)
	{
		q = strchr(p, '\n');
		q = q ? q + 1 : p + strlen(p);
		if (strncmp(p, "{\"schema\":1,\"first\"", 19) &&
		    strncmp(p, "{\"schema\":1,\"progress\"", 22))
		{
			memmove(w, p, (size_t)(q - p));
			w += q - p;
		}
	}
	if (w)
		*w = '\0';
	return o;
}

/* json (one object) padded to 255 bytes at out, and its '\n' */
static void
pf_pad(char *out, const char *json)
{
	size_t l = strlen(json);

	if (l > 248)
		abort();	/* a row's line must fit */
	sprintf(out, "%.*s,\"x\":\"%.*s\"}\n", (int)(l - 1), json,
	        (int)(248 - l), "zzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzz"
	        "zzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzz"
	        "zzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzz"
	        "zzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzz");
}

#define PF_FILL "{\"type\":\"assistant\",\"message\":{\"content\":[{\"type\":" \
                "\"text\",\"text\":\"filler %d: line 4242 of 7 in fa11\"}]}}"

/* 40 lines of 256 bytes (xr_lim.chunk 512: a window is 2 lines), fillers
** but lines 4 and 5 (window 2 of 20, so 17 newer): a and b, NULL a filler */
static size_t
pf_body(char *body, const char *a, const char *b)
{
	char t[300];
	int k;

	for (k = 0; k < 40; k++)
	{
		snprintf(t, sizeof t, PF_FILL, k);
		pf_pad(body + k * 256, k == 4 && a ? a : k == 5 && b ? b : t);
	}
	return 40 * 256;
}

/* body's light --ref for key, on and off: the same lines, the on run's
** skipped windows, and want in them */
static int
pf_same(const char *body, size_t n, const char *key, int cx, const char *want,
        unsigned long skip)
{
	unsigned long on, off;
	char *a = pf_scan(body, n, key, cx, 0, &on), *b = pf_scan(body, n, key,
	                                                          cx, 1, &off);
	int ok = a && b && !strcmp(a, b) && off == 0 && on == skip &&
	         strstr(a, want);

	if (!ok)
		fprintf(stderr, "  %s: skipped %lu (want %lu), off %lu\n  on:  %s\n"
		        "  off: %s\n", key, on, skip, off, a ? a : "", b ? b : "");
	free(a);
	free(b);
	return ok;
}

/* the prefilter of light --ref (#293): a window whose raw bytes cannot
** hold the key is not decoded, and every line is as with it off */
static void
t_prefilter(void)
{
	static char body[400 * 256 + 1];	/* pf_pad ends each line with a NUL */
	struct xr_limits l0 = xr_lim;
	size_t n;
	unsigned long on, off, skips = 0;
	unsigned seed = 293;
	int bad = 0, r, k;
	char *a, *b;

#define PF_A(t) "{\"type\":\"assistant\",\"cwd\":\"/home/demo/proj\"," \
                "\"message\":{\"content\":[{\"type\":\"text\",\"text\":\"" t \
                "\"}]}}"
	xr_lim.chunk = 512;
	/* one row per shape: the 17 newer windows skipped, the ref found */
	n = pf_body(body, PF_A("see CT-12 now"), NULL);
	CHECK("prefilter: ticket CT-12: 17 windows skipped, found, the same lines",
	      pf_same(body, n, "ticket:CT-12", 0, "\"count\":1", 17));
	n = pf_body(body, PF_A("fixes #4242 today"), NULL);
	CHECK("prefilter: issue #4242 (a filler's \"line 4242\" is no id "
	      "value): skipped, found, the same lines",
	      pf_same(body, n, "issue:#4242", 0, "\"count\":1", 17));
	n = pf_body(body, PF_A("see Prosper#12 here"), NULL);
	CHECK("prefilter: issue repo#N, any case (prosper#12): skipped, found",
	      pf_same(body, n, "issue:prosper#12", 0, "\"count\":1", 17));
	n = pf_body(body, PF_A("see Payhawk/Solution#77 here"), NULL);
	CHECK("prefilter: pull o/r#N, any case: skipped, found",
	      pf_same(body, n, "pull:payhawk/solution#77", 0, "\"count\":1", 17));
	n = pf_body(body, PF_A("see https://github.com/Payhawk/Solution/pull/77 "
	                       "and https://github.com/payhawk/solution/issues/77"),
	            NULL);
	CHECK("prefilter: pull from its URLs (r/pull/N, r/issues/N): skipped, "
	      "both found", pf_same(body, n, "pull:payhawk/solution#77", 0,
	                            "\"count\":2", 17));
	n = pf_body(body, PF_A("landed in fa11ba1c0de1 then"), NULL);
	CHECK("prefilter: commit (its 7 hex in a longer SHA; a filler's fa11 "
	      "is not): skipped, found",
	      pf_same(body, n, "commit:fa11ba1", 0, "\"count\":1", 17));
	n = pf_body(body, PF_A("edit src/parser.c now"), NULL);
	CHECK("prefilter: file, relative to the line's cwd (its last part "
	      "parser.c raw): skipped, found",
	      pf_same(body, n, "file:/home/demo/proj/src/parser.c", 0,
	              "\"count\":1", 17));
	n = pf_body(body, PF_A("open https://example.com/a/b?x=1 now"), NULL);
	CHECK("prefilter: url: skipped, found",
	      pf_same(body, n, "url:https://example.com/a/b?x=1", 0,
	              "\"count\":1", 17));
	/* D2: #4242's definition is on a line with no raw #4242 */
	n = pf_body(body, "{\"type\":\"assistant\",\"message\":{\"content\":[{"
	            "\"type\":\"tool_use\",\"id\":\"b1\",\"name\":\"Bash\","
	            "\"input\":{\"command\":\"todo.py get dch 4242 | jq .\"}}]}}",
	            "{\"type\":\"user\",\"message\":{\"content\":[{\"type\":"
	            "\"tool_result\",\"tool_use_id\":\"b1\",\"content\":"
	            "\"{\\\"number\\\": 4242, \\\"title\\\": \\\"Fix the "
	            "parser\\\"}\"}]}}");
	CHECK("prefilter: issue #4242 as D2's id value (\"number\": 4242, no raw "
	      "#4242): decoded, defined, the same lines",
	      pf_same(body, n, "issue:#4242", 0, "\"rule\":\"D2\"", 17));

	/* the fallbacks: the key not raw in its window, which is decoded */
	n = pf_body(body, PF_A("see C\\u0054-12 now"), NULL);
	CHECK("prefilter: escape: C\\u0054-12 is decoded and found",
	      pf_same(body, n, "ticket:CT-12", 0, "\"count\":1", 17));
	n = pf_body(body, PF_A("see https:\\/\\/github.com\\/o\\/repo\\/pull\\/7"),
	            NULL);
	CHECK("prefilter: escape: \\/ in a pull URL is decoded and found",
	      pf_same(body, n, "pull:o/repo#7", 0, "\"count\":1", 17));
	n = pf_body(body, CXI("{\"type\":\"function_call\",\"name\":\"shell\","
	                      "\"arguments\":\"{\\\"command\\\":\\\"git "
	                      "log o/rep\\\\u006f#7\\\"}\",\"call_id\":\"c1\"}"),
	            NULL);
	CHECK("prefilter: escape: a Codex call's arguments decoded twice "
	      "(o/rep\\\\u006f#7, an even run) is decoded and found",
	      pf_same(body, n, "pull:o/repo#7", 1, "\"count\":1", 17));
	n = pf_body(body, "{\"type\":\"user\",\"message\":{\"content\":\"C"
	            "<pasted_content id=\\\"1\\\">T-12</pasted_content "
	            "id=\\\"1\\\"> ok\"}}", NULL);
	CHECK("prefilter: junction: a pasted content's unwrap is decoded and "
	      "found", pf_same(body, n, "ticket:CT-12", 0, "\"count\":1", 17));
	n = pf_body(body, "{\"type\":\"system\",\"content\":\"C<b>T-12</b> "
	            "done\"}", NULL);
	CHECK("prefilter: junction: a system notice's tags out is decoded and "
	      "found", pf_same(body, n, "ticket:CT-12", 0, "\"count\":1", 17));
	n = pf_body(body, CXI("{\"type\":\"message\",\"role\":\"user\","
	                      "\"content\":[{\"type\":\"input_text\",\"text\":"
	                      "\"C\"},{\"type\":\"input_text\",\"text\":"
	                      "\"T-12 ok\"}]}"), NULL);
	CHECK("prefilter: junction: a Codex message's two parts joined is "
	      "decoded and found",
	      pf_same(body, n, "ticket:CT-12", 1, "\"count\":1", 17));
	/* a window's first line and its last: whole lines, nothing split */
	n = pf_body(body, PF_A("CT-12 first"), NULL);
	CHECK("prefilter: a ref on a window's first line is found",
	      pf_same(body, n, "ticket:CT-12", 0, "\"offset\":1024", 17));
	n = pf_body(body, NULL, PF_A("last CT-12"));
	CHECK("prefilter: a ref on a window's last line is found",
	      pf_same(body, n, "ticket:CT-12", 0, "\"offset\":1280", 17));

	/* a skipped window's long line: one window of a 511-byte line */
	xr_lim.line = 400;
	n = pf_body(body, PF_A("see CT-12 now"), NULL);
	memset(body + 30 * 256, 'z', 511);
	CHECK("prefilter: a skipped window's line over xr_lim.line is in "
	      "lines_too_long, as decoded",
	      pf_same(body, n, "ticket:CT-12", 0, "\"lines_too_long\":1", 17));
	xr_lim.line = l0.line;
	/* the byte cap in a skipped window: its 11th line, mid-window 6 */
	xr_lim.bytes = 2600;
	CHECK("prefilter: the byte cap stops a skipped window at the line it "
	      "stops a decoded one",
	      pf_same(body, n, "ticket:CT-12", 0, "\"why\":\"bytes\",\"files\":1,"
	              "\"bytes\":2816,", 6));
	xr_lim.bytes = l0.bytes;

	/* an old window: the ref at offset 0 of 200 windows */
	n = 0;
	for (k = 0; k < 400; k++)
	{
		char t[300];

		snprintf(t, sizeof t, PF_FILL, k);
		pf_pad(body + n, k ? t : PF_A("CT-12 at the start"));
		n += 256;
		if (n + 256 > sizeof body)
			break;
	}
	CHECK("prefilter: a ref only in the oldest of 200 windows: the 199 "
	      "newer skipped, found at offset 0",
	      pf_same(body, n, "ticket:CT-12", 0, "\"offset\":0", n / 512 - 1));
	xr_lim = l0;

	/* random transcripts and windows: every shape the same on and off */
	for (r = 0; r < 60; r++)
	{
		static const char *const keys[] = {
			"ticket:CT-12", "issue:#4242", "pull:o/repo#7",
			"commit:fa11ba1", "file:/w/src/parser.c",
			"url:https://example.com/a",
		};
		static const char *const bits[] = {
			"CT-12", "C\\u0054-12", "#4242", "\\\"number\\\":4242",
			"o/repo#7", "https:\\/\\/github.com\\/o\\/repo\\/pull\\/7",
			"fa11ba1c0", "src/parser.c", "parser.c",
			"https://example.com/a", "C<b>T-12</b>", "zz",
		};
		n = 0;
		for (k = 0; k < 120 && n + 600 < sizeof body; k++)
		{
			unsigned x = (seed = seed * 1103515245u + 12345u) >> 16;

			n += (size_t)snprintf(body + n, sizeof body - n,
			     x % 5 == 0 ? "{\"type\":\"system\",\"content\":\"%s %.*s\"}\n"
			     : x % 5 == 1 ? "{\"type\":\"user\",\"cwd\":\"/w\",\"message\":"
			                    "{\"content\":\"%s %.*s\"}}\n"
			     : "{\"type\":\"assistant\",\"cwd\":\"/w\",\"message\":"
			       "{\"content\":[{\"type\":\"text\",\"text\":\"%s %.*s\"}]}}\n",
			     x / 8 % 3 ? "zz" : bits[x / 32 % 12], (int)(x / 512 % 200),
			     "zzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzz"
			     "zzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzz"
			     "zzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzz"
			     "zzzzzzzzzzzzzzzzzzzz");
		}
		xr_lim.chunk = 64 + (size_t)r * 41;
		xr_lim.line = r % 3 ? XR_LINE_MAX : 180;
		for (k = 0; k < 6; k++)
		{
			a = pf_scan(body, n, keys[k], 0, 0, &on);
			b = pf_scan(body, n, keys[k], 0, 1, &off);
			bad += !a || !b || strcmp(a, b) || off;
			skips += on;
			free(a);
			free(b);
		}
	}
	xr_lim = l0;
	CHECK("prefilter: 60 random transcripts x 6 shapes, windows of 64 to "
	      "2483 bytes: every line the same with it on and off",
	      bad == 0 && skips > 0);
#undef PF_A
}

/* ---- --chapter's seek (#300) ----------------------------------------------- */

/* --chapter on fd as dch.c answers it: the seek first, the whole read when
** it is not sure (seek 0: the whole read alone). The printed object, else
** "gone" or "failed"; malloc'd. *how: the seek's return, -9 not tried. */
static char *
sk_answer(int fd, int codex, const char *anchor, int seek, int *how)
{
	struct xr_chapters ch = {0};
	struct xr_entries e;
	struct xr_claude *d;
	struct stat st;
	char *o = NULL;
	size_t ol = 0, k;
	int rc = 0, capped = 0, any = 0;
	FILE *m;

	*how = -9;
	if (fstat(fd, &st) != 0)
		return NULL;
	xr_entries_begin(&e, anchor, "u", XR_CH_OUT);
	if (seek)
		rc = *how = xr_chapter_seek(fd, &st, codex, &e, &ch);
	if (rc == 0 && (d = xr_claude_new()))
	{
		if (codex)
			xr_claude_codex(d);
		xr_claude_entries(d, &e, (uint64_t)st.st_ino);
		rc = xr_claude_read(d, fd, (uint64_t)st.st_size, &capped);
		xr_claude_end(d, (uint64_t)st.st_ino, &ch);
		xr_claude_free(d);
	}
	if ((m = open_memstream(&o, &ol)))
	{
		for (k = 0; rc >= 0 && !e.failed && !any && k < ch.n; k++)
			if (!strcmp(xr_chapter_at(&ch, k)->anchor, anchor) && e.hit &&
			    e.ord == ch.total - ch.n + k)
				any = xr_chapter_print(m, "u", "s", xr_chapter_at(&ch, k),
				                       &e) == 0;
		if (!any)
			fputs(rc < 0 || e.failed ? "failed" : "gone", m);
		fclose(m);
	}
	xr_chapters_free(&ch);
	xr_entries_free(&e);
	return o;
}

/* One random line of a small vocabulary (seed): prompts, replies, calls and
** results with ids from small pools (so some pair late, some are orphans,
** some repeat), subagent threads, compactions, images, auto prompts, pads,
** long and escaped ids, junk. */
static size_t
sk_line(char *b, unsigned *seed, int codex)
{
	unsigned r = (unsigned)rand_r(seed), i = (r >> 8) % 12;
	int pad = 100 + (int)((r >> 12) % 700);

	if (codex)
		switch (r % 9)
		{
		case 0: case 1:
			return (size_t)sprintf(b, "{\"type\":\"response_item\",\"payload\":"
			    "{\"type\":\"message\",\"role\":\"user\",\"content\":[{\"type\":"
			    "\"input_text\",\"text\":\"ask %u\"}]}}\n", r % 1000);
		case 2:
			return (size_t)sprintf(b, "{\"type\":\"response_item\",\"payload\":"
			    "{\"type\":\"message\",\"role\":\"assistant\",\"content\":[{"
			    "\"type\":\"output_text\",\"text\":\"%*s\"}]}}\n", pad, "r");
		case 3: case 4:
			return (size_t)sprintf(b, "{\"type\":\"response_item\",\"payload\":"
			    "{\"type\":\"function_call\",\"name\":\"shell\",\"arguments\":"
			    "\"{\\\"command\\\":[\\\"ls\\\"]}\",\"call_id\":\"c%u\"}}\n", i);
		case 5: case 6:
			return (size_t)sprintf(b, "{\"type\":\"response_item\",\"payload\":"
			    "{\"type\":\"function_call_output\",\"call_id\":\"c%u\","
			    "\"output\":\"out %u\"}}\n", i, r % 100);
		case 7:
			return (size_t)sprintf(b, "{\"type\":\"compacted\",\"payload\":"
			    "{\"message\":\"sum %u\"}}\n", r % 100);
		default:
			return (size_t)sprintf(b, "{\"type\":\"turn_context\",\"payload\":"
			    "{\"cwd\":\"/w/%u\"}}\n", i);
		}
	switch (r % 18)
	{
	case 0: case 1: case 2:
		return (size_t)sprintf(b, "{\"type\":\"user\",\"message\":{\"content\":"
		                       "\"p%u\"}}\n", r % 1000);
	case 3:
		return (size_t)sprintf(b, "{\"type\":\"assistant\",\"message\":{"
		                       "\"content\":[{\"type\":\"text\",\"text\":\"a%u\"}]}}\n",
		                       r % 100);
	case 4: case 5:
		return (size_t)sprintf(b, "{\"type\":\"assistant\",\"message\":{"
		    "\"content\":[{\"type\":\"tool_use\",\"id\":\"toolu_%u\",\"name\":"
		    "\"Bash\",\"input\":{\"command\":\"c%u\"}}]}}\n", i, r % 100);
	case 6: case 7:
		return (size_t)sprintf(b, "{\"type\":\"user\",\"message\":{\"content\":"
		    "[{\"type\":\"tool_result\",\"tool_use_id\":\"toolu_%u\",\"is_error\""
		    ":%s,\"content\":\"o%u\"}]}}\n", i, r & 1 << 20 ? "true" : "false",
		    r % 100);
	case 8:
		return (size_t)sprintf(b, "{\"type\":\"assistant\",\"isSidechain\":true,"
		    "\"agentId\":\"ag%u\",\"message\":{\"content\":[{\"type\":\"text\","
		    "\"text\":\"t\"}]}}\n", i % 4);
	case 9:
		return (size_t)sprintf(b, "{\"type\":\"user\",\"isSidechain\":true,"
		    "\"agentId\":\"ag%u\",\"message\":{\"content\":[{\"type\":"
		    "\"tool_result\",\"tool_use_id\":\"toolu_%u\",\"content\":\"s\"}]}}\n",
		    i % 4, i);
	case 10:
		return (size_t)sprintf(b, "{\"type\":\"system\",\"subtype\":"
		                       "\"compact_boundary\"}\n");
	case 11:
		return (size_t)sprintf(b, "{\"type\":\"user\",\"isCompactSummary\":"
		                       "true,\"message\":{\"content\":\"sum%u\"}}\n", i);
	case 12:
		return (size_t)sprintf(b, "{\"type\":\"user\",\"message\":{\"content\":"
		                       "[{\"type\":\"image\"}]}}\n");
	case 13:
		return (size_t)sprintf(b, "{\"type\":\"user\",\"origin\":{\"kind\":"
		    "\"task-notification\"},\"message\":{\"content\":\"<task-notification>"
		    "<summary>job %u</summary></task-notification>\"}}\n", i);
	case 14:
		return (size_t)sprintf(b, "{\"type\":\"assistant\",\"message\":{"
		    "\"content\":[{\"type\":\"text\",\"text\":\"%*s\"}]}}\n", pad, "x");
	case 15:	/* a long id (its key is a hash) or an escaped one */
		return (size_t)sprintf(b, r & 1 << 21
		    ? "{\"type\":\"user\",\"message\":{\"content\":[{\"type\":"
		      "\"tool_result\",\"tool_use_id\":\"toolu_%u%070d\",\"content\":"
		      "\"long\"}]}}\n"
		    : "{\"type\":\"user\",\"message\":{\"content\":[{\"type\":"
		      "\"tool_result\",\"tool_use_id\":\"\\u0074oolu_%u\",\"content\":"
		      "\"esc\"}]}}\n", i, 0);
	case 16:
		return (size_t)sprintf(b, "{\"type\":\"assistant\",\"message\":{"
		    "\"content\":[{\"type\":\"tool_use\",\"id\":\"toolu_%u%070d\","
		    "\"name\":\"Read\",\"input\":{\"file_path\":\"/f\"}}]}}\n", i, 0);
	default:
		return (size_t)sprintf(b, r & 1 << 22 ? "  \n" : "not json %u\n", i);
	}
}

/* Every line start of body as an anchor (and a few that are not): the seek
** answers exactly as the whole read. *seeks: answers the seek gave. */
static int
sk_same(const char *body, size_t n, int codex, int *seeks, int *tried)
{
	char path[] = "/tmp/xray_unit.XXXXXX", a[64], *x, *y;
	struct stat st;
	size_t i;
	int fd = mkstemp(path), ok = 1, how, h2;

	if (fd < 0)
		return 0;
	unlink(path);
	if (write(fd, body, n) != (ssize_t)n || fstat(fd, &st) != 0)
	{
		close(fd);
		return 0;
	}
	for (i = 0; i <= n && ok; i++)
	{
		if (i && i < n && body[i - 1] != '\n' && i % 97)
			continue;	/* line starts, and every 97th byte */
		snprintf(a, sizeof a, "f%llx:%zu", (unsigned long long)st.st_ino, i);
		x = sk_answer(fd, codex, a, 1, &how);
		y = sk_answer(fd, codex, a, 0, &h2);
		ok = x && y && !strcmp(x, y);
		*seeks += how == 1;
		++*tried;
		if (!ok)
			fprintf(stderr, "  anchor %s (seek %d):\n   seek  %s\n   whole %s\n",
			        a, how, x ? x : "-", y ? y : "-");
		if (!ok && getenv("SK_DUMP"))
			fprintf(stderr, "%.*s\n", (int)(i > 3000 ? 3000 : i), body + (i > 3000 ? i - 3000 : 0));
		free(x);
		free(y);
	}
	close(fd);
	return ok;
}

static void
t_seek(void)
{
	static char body[200000];
	struct xr_limits l0 = xr_lim;
	unsigned seed;
	size_t n;
	int k, ok = 1, seeks = 0, tried = 0, cx, capped;

	/* random transcripts, windows of 400..1400 bytes, every line start;
	** some past a lowered range (head and tail), so the read crosses it */
	for (k = 0; k < 48 && ok; k++)
	{
		seed = 300u + (unsigned)k;
		cx = k % 4 == 3;
		capped = k % 3 == 2;
		for (n = 0; n < 30000;)
			n += sk_line(body + n, &seed, cx);
		xr_lim.chunk = 400 + (size_t)(k % 5) * 250;
		if (capped)
		{
			xr_lim.head = n / 4;
			xr_lim.tail = n / 3;
		}
		ok = sk_same(body, n, cx, &seeks, &tried);
		if (!ok)
			fprintf(stderr, "  transcript %d (%zu bytes, chunk %zu%s)\n", k,
			        n, xr_lim.chunk, capped ? ", capped" : "");
		xr_lim = l0;
	}
	CHECK("seek: 48 random transcripts (Claude and Codex, some past a "
	      "lowered range): every line start and every 97th byte answers as "
	      "the whole read", ok);
	CHECK("seek: and most answers come from the seek, not the fallback",
	      seeks * 10 > tried * 8);
	if (seeks * 10 <= tried * 8)
		fprintf(stderr, "  %d of %d by the seek\n", seeks, tried);

	/* past XR_THREADS (1024) the whole read takes every block of a thread
	** it holds no more as a step; a seek that started after the first 1024
	** knows that thread and merges the next prompt: not sure, read whole */
	{
		static const char *const tail[] = {
			U("A"), A("x"), "{\"type\":\"assistant\",\"isSidechain\":true,"
			"\"agentId\":\"ag1029\",\"message\":{\"content\":\"t\"}}",
			U("B"), "{\"type\":\"assistant\",\"isSidechain\":true,"
			"\"agentId\":\"ag1029\",\"message\":{\"content\":\"t\"}}",
			U("C"), A("y"),
		};
		char path[] = "/tmp/xray_unit.XXXXXX", an[64], *x, *y;
		uint64_t off[8];
		int fd, how, h2, same = 1, whole = 1;

		for (n = 0, k = 0; k < 1030; k++)
			n += (size_t)sprintf(body + n, "{\"type\":\"assistant\","
			    "\"isSidechain\":true,\"agentId\":\"ag%d\",\"message\":"
			    "{\"content\":\"t\"}}\n", k);
		for (k = 0; k < 40; k++)
			n += (size_t)sprintf(body + n, A("pad %d") "\n", k);
		for (k = 0; k < 7; k++)
		{
			off[k] = n;
			n += (size_t)sprintf(body + n, "%s\n", tail[k]);
		}
		xr_lim.chunk = 400;
		if ((fd = mkstemp(path)) >= 0)
		{
			struct stat st;

			unlink(path);
			if (write(fd, body, n) == (ssize_t)n && fstat(fd, &st) == 0)
				for (k = 3; k <= 5; k += 2)	/* B, C */
				{
					snprintf(an, sizeof an, "f%llx:%llu",
					         (unsigned long long)st.st_ino,
					         (unsigned long long)off[k]);
					x = sk_answer(fd, 0, an, 1, &how);
					y = sk_answer(fd, 0, an, 0, &h2);
					same &= x && y && !strcmp(x, y) && strcmp(y, "gone");
					whole &= how == 0;
					free(x);
					free(y);
				}
			else
				same = 0;
			close(fd);
		}
		else
			same = 0;
		xr_lim = l0;
		CHECK("seek: past 1024 subagents, a known thread's block between "
		      "two prompts: B and C answer as the whole read (two chapters), "
		      "by the whole read", same && whole);
	}
}

/* ---- --tasks (#319) ------------------------------------------------------ */

struct tk_feed
{
	struct xr_claude *d;
	struct xr_tasks *t;
	uint64_t off;
};

static void
tk_begin(struct tk_feed *f, int codex)
{
	f->d = xr_claude_new();
	f->t = xr_tasks_new();
	f->off = 0;
	if (codex)
		xr_claude_codex(f->d);
	xr_claude_tasks(f->d, f->t, 0x1f);
}

static void tk_feed(struct tk_feed *f, const char *fmt, ...)
	__attribute__((format(printf, 2, 3)));

static void
tk_feed(struct tk_feed *f, const char *fmt, ...)
{
	static char l[1 << 16];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(l, sizeof l, fmt, ap);
	va_end(ap);
	xr_claude_line(f->d, l, (size_t)n, f->off, 0);
	f->off += (uint64_t)n + 1;
}

/* the lines, malloc'd; f is ended */
static char *
tk_end(struct tk_feed *f, int partial)
{
	char *b = NULL;
	size_t bl = 0;
	FILE *m = open_memstream(&b, &bl);

	if (m)
	{
		if (xr_tasks_print(m, f->t, "s", "id", partial, NULL, "tasks") != 0)
			fails++;
		fclose(m);
	}
	xr_claude_free(f->d);
	xr_tasks_free(f->t);
	return b ? b : calloc(1, 1);
}

#define TK_USE "{\"type\":\"assistant\",\"timestamp\":\"2026-11-14T07:00:%02dZ\"," \
	"\"message\":{\"content\":[{\"type\":\"tool_use\",\"id\":\"%s\"," \
	"\"name\":\"%s\",\"input\":%s}]}}"
#define TK_RES "{\"type\":\"user\",\"timestamp\":\"2026-11-14T07:00:%02dZ\"," \
	"\"toolUseResult\":{\"task\":{\"id\":\"%s\",\"subject\":\"x\"}}," \
	"\"message\":{\"content\":[{\"type\":\"tool_result\"," \
	"\"tool_use_id\":\"%s\",\"content\":\"ok\"}]}}"
#define TK_ASK "{\"type\":\"user\",\"timestamp\":\"2026-11-14T07:00:%02dZ\"," \
	"\"message\":{\"content\":\"%s\"}}"

static void
t_tasks(void)
{
	struct tk_feed f;
	char *o, todos[256];
	struct timespec a, b;
	double ms;
	int k;

	o = tk_end((tk_begin(&f, 0), &f), 0);
	CHECK("tasks: none read: source none, no task line, done 0",
	      !strcmp(o, "{\"schema\":1,\"block\":\"tasks\",\"session\":\"s\","
	              "\"session_id\":\"id\","
	              "\"source\":\"none\",\"title\":null,\"partial\":false}\n"
	              "{\"done\":true,\"count\":0,\"dropped\":0}\n"));
	free(o);
	{
		char *w = NULL;
		size_t bl = 0;
		FILE *m = open_memstream(&w, &bl);

		if (m)
		{
			xr_tasks_print(m, NULL, "s", "id", 0, "", NULL);
			xr_tasks_print(m, NULL, "s", "id", 0, "tasks_command: \"x\"",
			               "tasks");
			fclose(m);
		}
		CHECK("tasks: warn (#321): left out when empty, else a string "
		      "after partial",
		      w && strstr(w, "\"partial\":false}\n{\"done\"") &&
		      strstr(w, "\"partial\":false,\"warn\":\"tasks_command: "
		             "\\\"x\\\"\"}\n{\"done\":true,"));
		free(w);
	}

	/* a create, its result, an update; a create still waiting */
	tk_begin(&f, 0);
	tk_feed(&f, TK_ASK, 0, "go");				/* chapter f1f:0 */
	tk_feed(&f, TK_USE, 1, "tu1", "TaskCreate", "{\"subject\":\"Fix  it\","
	        "\"description\":\"why\\nmore\",\"activeForm\":\"Fixing\"}");
	tk_feed(&f, TK_RES, 2, "12", "tu1");
	tk_feed(&f, TK_USE, 3, "tu2", "TaskCreate", "{\"subject\":\"Later\"}");
	o = tk_end(&f, 1);
	CHECK("tasks: the result's id, the subject's title, the description's "
	      "first line; a create with no result yet: pending, ?2",
	      strstr(o, "\"source\":\"claude\",\"title\":null,\"partial\":true}\n"
	             "{\"task\":{\"id\":\"12\",\"title\":\"Fix it\",\"status\":"
	             "\"pending\",\"label\":\"pending\",\"active\":\"Fixing\","
	             "\"note\":\"why\",\"description\":\"why\\nmore\",\"created\":\"2026-11-14T07:00:01Z\","
	             "\"updated\":\"2026-11-14T07:00:01Z\",\"chapter\":\"f1f:0\","
	             "\"created_chapter\":\"f1f:0\",\"blocked_by\":[],\"url\":null,"
	             "\"group\":null}}\n{\"task\":{\"id\":\"?2\",\"title\":"
	             "\"Later\",\"status\":\"pending\"") &&
	      strstr(o, "{\"done\":true,\"count\":2,\"dropped\":0}\n"));
	free(o);

	/* updates: statuses, an unknown id, a number id, dependencies */
	tk_begin(&f, 0);
	tk_feed(&f, TK_ASK, 0, "go");
	tk_feed(&f, TK_USE, 1, "tu1", "TaskCreate", "{\"subject\":\"A\"}");
	tk_feed(&f, TK_RES, 1, "1", "tu1");
	tk_feed(&f, TK_USE, 1, "tu2", "TaskCreate", "{\"subject\":\"B\"}");
	tk_feed(&f, TK_RES, 1, "2", "tu2");
	tk_feed(&f, TK_USE, 1, "tu3", "TaskCreate", "{\"subject\":\"C\"}");
	tk_feed(&f, "{\"type\":\"user\",\"message\":{\"content\":[{\"type\":"
	        "\"tool_result\",\"tool_use_id\":\"tu3\",\"is_error\":true,"
	        "\"content\":\"failed\"}]}}");
	k = (int)f.off;
	tk_feed(&f, TK_ASK, 5, "next");
	tk_feed(&f, TK_USE, 6, "tu4", "TaskUpdate", "{\"taskId\":1,\"status\":"
	        "\"in_progress\",\"addBlocks\":[\"2\",\"9\"]}");
	tk_feed(&f, TK_USE, 7, "tu5", "TaskUpdate", "{\"taskId\":\"9\","
	        "\"status\":\"completed\"}");
	tk_feed(&f, TK_USE, 8, "tu6", "TaskUpdate", "{\"taskId\":\"2\","
	        "\"addBlockedBy\":[\"1\",\"1\",5],\"owner\":\"x\"}");
	tk_feed(&f, TK_USE, 9, "tu7", "TaskUpdate", "{\"taskId\":\"1\","
	        "\"status\":\"deleted\",\"subject\":\"A2\",\"activeForm\":null}");
	tk_feed(&f, TK_USE, 9, "tu8", "TaskUpdate", "{\"taskId\":\"2\","
	        "\"status\":\"halfway\",\"metadata\":{}}");
	o = tk_end(&f, 0);
	{
		char w1[400], w2[400];

		snprintf(w1, sizeof w1, "{\"task\":{\"id\":\"1\",\"title\":\"A2\","
		         "\"status\":\"dropped\",\"label\":\"deleted\",\"active\":null,"
		         "\"note\":null,\"description\":null,\"created\":\"2026-11-14T07:00:01Z\","
		         "\"updated\":\"2026-11-14T07:00:09Z\",\"chapter\":\"f1f:%d\","
		         "\"created_chapter\":\"f1f:0\",\"blocked_by\":[]", k);
		snprintf(w2, sizeof w2, "{\"task\":{\"id\":\"2\",\"title\":\"B\","
		         "\"status\":\"pending\",\"label\":\"pending\",\"active\":null,"
		         "\"note\":null,\"description\":null,\"created\":\"2026-11-14T07:00:01Z\","
		         "\"updated\":\"2026-11-14T07:00:08Z\",\"chapter\":\"f1f:%d\","
		         "\"created_chapter\":\"f1f:0\",\"blocked_by\":[\"1\",\"5\"]",
		         k);
		CHECK("tasks: deleted is dropped and stays; addBlocks lists the task "
		      "on the other; addBlockedBy once each, a number id as written; "
		      "an unknown id, an unknown status, owner and metadata change "
		      "nothing; a failed create is no task",
		      strstr(o, w1) && strstr(o, w2) && !strstr(o, "\"C\"") &&
		      strstr(o, "{\"done\":true,\"count\":2,\"dropped\":0}\n"));
	}
	free(o);

	/* a sidechain, a bad line, an oversized one; a resumed transcript's
	** replayed create keeps one row and its first times */
	tk_begin(&f, 0);
	tk_feed(&f, TK_ASK, 0, "go");
	tk_feed(&f, TK_USE, 1, "tu1", "TaskCreate", "{\"subject\":\"A\"}");
	tk_feed(&f, TK_RES, 1, "1", "tu1");
	tk_feed(&f, "{\"type\":\"assistant\",\"isSidechain\":true,\"message\":"
	        "{\"content\":[{\"type\":\"tool_use\",\"id\":\"s1\",\"name\":"
	        "\"TaskUpdate\",\"input\":{\"taskId\":\"1\",\"status\":"
	        "\"completed\"}}]}}");
	tk_feed(&f, "{\"type\":\"assistant\",\"isSidechain\":true,\"message\":"
	        "{\"content\":[{\"type\":\"tool_use\",\"id\":\"s2\",\"name\":"
	        "\"TaskCreate\",\"input\":{\"subject\":\"side\"}}]}}");
	tk_feed(&f, "{\"type\":\"assistant\",\"message\":{\"content\":[{\"type\":"
	        "\"tool_use\",\"id\":\"tu9\",\"name\":\"TaskCreate\",\"input\":");
	xr_claude_line(f.d, "", 0, f.off, 1);
	tk_feed(&f, TK_USE, 30, "tu2", "TaskCreate", "{\"subject\":\"A\"}");
	tk_feed(&f, TK_RES, 30, "1", "tu2");
	tk_feed(&f, TK_USE, 31, "tu3", "TaskUpdate", "{\"taskId\":\"1\","
	        "\"status\":\"in_progress\"}");
	o = tk_end(&f, 0);
	CHECK("tasks: a sidechain's create and update, a cut line and an "
	      "oversized one change nothing; an id created again is one row, "
	      "its first created time kept",
	      strstr(o, "{\"task\":{\"id\":\"1\",\"title\":\"A\",\"status\":"
	             "\"active\",\"label\":\"in_progress\",\"active\":null,"
	             "\"note\":null,\"description\":null,\"created\":\"2026-11-14T07:00:01Z\","
	             "\"updated\":\"2026-11-14T07:00:31Z\"") &&
	      !strstr(o, "side") &&
	      strstr(o, "{\"done\":true,\"count\":1,\"dropped\":0}\n"));
	free(o);

	/* TodoWrite: the whole list each call; the kind used last wins */
#define TODO(c1, s1, c2, s2) "{\"todos\":[{\"content\":\"" c1 "\",\"status\":\"" \
	s1 "\",\"activeForm\":\"" c1 "ing\"},{\"content\":\"" c2 "\"," \
	"\"status\":\"" s2 "\",\"activeForm\":\"" c2 "ing\"}]}"
	tk_begin(&f, 0);
	tk_feed(&f, TK_ASK, 0, "go");
	tk_feed(&f, TK_USE, 1, "tw1", "TodoWrite", TODO("a", "pending", "b",
	                                                "pending"));
	k = (int)f.off;
	tk_feed(&f, TK_ASK, 10, "next");
	tk_feed(&f, TK_USE, 11, "tw2", "TodoWrite", TODO("a", "in_progress", "b",
	                                                 "pending"));
	tk_feed(&f, TK_USE, 12, "tw3", "TodoWrite", TODO("a", "in_progress", "c",
	                                                 "odd_word"));
	o = tk_end(&f, 0);
	snprintf(todos, sizeof todos, "{\"task\":{\"id\":\"1\",\"title\":\"a\","
	         "\"status\":\"active\",\"label\":\"in_progress\",\"active\":"
	         "\"aing\",\"note\":null,\"description\":null,\"created\":\"2026-11-14T07:00:01Z\","
	         "\"updated\":\"2026-11-14T07:00:11Z\",\"chapter\":\"f1f:%d\","
	         "\"created_chapter\":\"f1f:0\"", k);
	CHECK("tasks: TodoWrite: rows by position; a row keeps created while its "
	      "text stands, updated until its status changes; a new text is a "
	      "new row; an unknown status word is pending, the word its label",
	      strstr(o, todos) &&
	      strstr(o, "{\"task\":{\"id\":\"2\",\"title\":\"c\",\"status\":"
	             "\"pending\",\"label\":\"odd_word\",\"active\":\"cing\","
	             "\"note\":null,\"description\":null,\"created\":\"2026-11-14T07:00:12Z\"") &&
	      strstr(o, "{\"done\":true,\"count\":2,\"dropped\":0}\n"));
	free(o);
	tk_begin(&f, 0);
	tk_feed(&f, TK_USE, 1, "tw1", "TodoWrite", TODO("a", "pending", "b",
	                                                "pending"));
	tk_feed(&f, TK_USE, 2, "tu1", "TaskCreate", "{\"subject\":\"T\"}");
	tk_feed(&f, TK_RES, 2, "1", "tu1");
	o = tk_end(&f, 0);
	CHECK("tasks: a Task tool after TodoWrite: the Task list wins",
	      strstr(o, "\"title\":\"T\"") && !strstr(o, "\"title\":\"a\"") &&
	      strstr(o, "\"count\":1,"));
	free(o);
	tk_begin(&f, 0);
	tk_feed(&f, TK_USE, 1, "tu1", "TaskCreate", "{\"subject\":\"T\"}");
	tk_feed(&f, TK_RES, 1, "1", "tu1");
	tk_feed(&f, TK_USE, 2, "tw1", "TodoWrite", "{\"todos\":[]}");
	o = tk_end(&f, 0);
	CHECK("tasks: an empty TodoWrite after a Task tool: the empty list wins, "
	      "source claude",
	      strstr(o, "\"source\":\"claude\"") && !strstr(o, "\"title\":\"T\"") &&
	      strstr(o, "{\"done\":true,\"count\":0,\"dropped\":0}\n"));
	free(o);

	/* Codex: update_plan's arguments, a JSON string */
	tk_begin(&f, 1);
	tk_feed(&f, "{\"timestamp\":\"2026-11-14T07:00:00Z\",\"type\":"
	        "\"response_item\",\"payload\":{\"type\":\"message\",\"role\":"
	        "\"user\",\"content\":[{\"type\":\"input_text\",\"text\":\"go\"}]}}");
	tk_feed(&f, "{\"timestamp\":\"2026-11-14T07:00:01Z\",\"type\":"
	        "\"response_item\",\"payload\":{\"type\":\"function_call\","
	        "\"name\":\"update_plan\",\"call_id\":\"c1\",\"arguments\":"
	        "\"{\\\"explanation\\\":\\\"e\\\",\\\"plan\\\":[{\\\"step\\\":"
	        "\\\"read\\\",\\\"status\\\":\\\"completed\\\"},{\\\"step\\\":"
	        "\\\"write\\\",\\\"status\\\":\\\"in_progress\\\"}]}\"}}");
	tk_feed(&f, "{\"timestamp\":\"2026-11-14T07:00:02Z\",\"type\":"
	        "\"response_item\",\"payload\":{\"type\":\"function_call\","
	        "\"name\":\"update_plan\",\"call_id\":\"c2\",\"arguments\":"
	        "\"{\\\"plan\\\":[\"}}");
	tk_feed(&f, "{\"timestamp\":\"2026-11-14T07:00:03Z\",\"type\":"
	        "\"response_item\",\"payload\":{\"type\":\"function_call\","
	        "\"name\":\"shell\",\"call_id\":\"c3\",\"arguments\":"
	        "\"{\\\"plan\\\":[{\\\"step\\\":\\\"x\\\"}]}\"}}");
	tk_feed(&f, "{\"timestamp\":\"2026-11-14T07:00:04Z\",\"type\":"
	        "\"event_msg\",\"payload\":{\"type\":\"plan_update\",\"plan\":[]}}");
	o = tk_end(&f, 0);
	CHECK("tasks: Codex update_plan: source codex, plan order, ids by "
	      "position; bad arguments, another tool, an event change nothing",
	      strstr(o, "\"source\":\"codex\"") &&
	      strstr(o, "{\"task\":{\"id\":\"1\",\"title\":\"read\",\"status\":"
	             "\"done\",\"label\":\"completed\",\"active\":null,\"note\":"
	             "null,\"description\":null,\"created\":\"2026-11-14T07:00:01Z\"") &&
	      strstr(o, "{\"task\":{\"id\":\"2\",\"title\":\"write\",\"status\":"
	             "\"active\",\"label\":\"in_progress\"") &&
	      strstr(o, "{\"done\":true,\"count\":2,\"dropped\":0}\n"));
	free(o);

	/* the cap: 50003 creates, each updated: the newest 50000, through the
	** hash (a scan per update would take minutes) */
	clock_gettime(CLOCK_MONOTONIC, &a);
	tk_begin(&f, 0);
	for (k = 1; k <= XR_TASKS + 3; k++)
	{
		char id[16], tu[24];

		snprintf(id, sizeof id, "%d", k);
		snprintf(tu, sizeof tu, "tu%d", k);
		tk_feed(&f, TK_USE, 1, tu, "TaskCreate", "{\"subject\":\"t\"}");
		tk_feed(&f, TK_RES, 1, id, tu);
	}
	for (k = 1; k <= XR_TASKS + 3; k++)
	{
		char in[64];

		snprintf(in, sizeof in, "{\"taskId\":\"%d\",\"status\":\"%s\"}",
		         k, k % 2 ? "completed" : "in_progress");
		tk_feed(&f, TK_USE, 2, "tv", "TaskUpdate", in);
	}
	o = tk_end(&f, 0);
	clock_gettime(CLOCK_MONOTONIC, &b);
	ms = (double)(b.tv_sec - a.tv_sec) * 1e3 +
	     (double)(b.tv_nsec - a.tv_nsec) / 1e6;
	{
		char line[200];
		size_t lines = 0;

		for (k = 0; o[k]; k++)
			lines += o[k] == '\n';
		snprintf(line, sizeof line, "tasks: 50003 creates and updates: the "
		         "newest 50000 (4 to 50003), dropped 3, in %.0f ms", ms);
		CHECK(line, lines == XR_TASKS + 2 &&
		      strstr(o, "}\n{\"task\":{\"id\":\"4\",") &&
		      strstr(o, "{\"task\":{\"id\":\"50003\",\"title\":\"t\","
		             "\"status\":\"done\"") &&
		      strstr(o, "{\"task\":{\"id\":\"50002\",\"title\":\"t\","
		             "\"status\":\"active\"") &&
		      strstr(o, "{\"done\":true,\"count\":50000,\"dropped\":3}\n"));
	}
	free(o);
}

/* #359: a peer's record by its "origin" alone: a hand-back is auto with
** "subagent <name>: <first line>"; a cross-session message a prompt titled
** and read by its body, its sender in peer ("" for an id or a path); a typed
** look-alike and a hostile origin stay as before */
#define PEER(o, c) "{\"type\":\"user\",\"isMeta\":true,\"origin\":" o \
	",\"message\":{\"content\":\"" c "\"}}"
#define XS "Another Claude session sent a message:\\n<cross-session-message " \
	"from=\\\"uds:/tmp/cc-socks/1.sock\\\" from-name=\\\"qa\\\">\\nhi there" \
	"\\n</cross-session-message>\\n\\nAdvice."

static void
t_peer(void)
{
	static const char *const L[] = {
		PEER("{\"kind\":\"peer\",\"from\":\"a0c9e72b4fd05827e\","
		     "\"name\":\"worker-a\",\"body\":\"[Subagent hand-back] PASS."
		     "\\nmore\",\"handback\":true}", "x"),
		A("ok"),
		PEER("{\"kind\":\"peer\",\"from\":\"uds:/tmp/cc-socks/1.sock\","
		     "\"name\":\"qa\",\"body\":\"hi there\"}", XS),
		A("thanks"),
		PEER("{\"kind\":\"peer\",\"name\":\"a0c9e72b4fd05827e\","
		     "\"body\":\"\\u0007bell\\u0000 x\"}", "y"),
		A("ok"),
		U(XS),
		A("ok"),
		PEER("{\"kind\":\"peer\",\"body\":{\"x\":1}}", "hidden"),
		PEER("[\"peer\"]", "hidden"),
		A("ok"),
	};
	struct xr_chapters c;
	struct xr_entries e;
	const struct xr_chapter *x;

	ch_run(L, (int)(sizeof L / sizeof *L), "-", 1 << 20, &c, &e);
	CHECK("peer: 4 chapters (meta with a hostile origin: hidden)", c.n == 4);
	if (c.n == 4)
	{
		x = xr_chapter_at(&c, 0);
		CHECK("peer: a hand-back: auto, its summary clean, peer its name",
		      x->harness && !strcmp(x->summary, "subagent worker-a: PASS.") &&
		      !strcmp(x->title, "PASS.") && x->peer &&
		      !strcmp(x->peer, "worker-a"));
		x = xr_chapter_at(&c, 1);
		CHECK("peer: cross-session: a prompt titled by its body",
		      !x->harness && !strcmp(x->title, "hi there") && x->peer &&
		      !strcmp(x->peer, "qa"));
		x = xr_chapter_at(&c, 2);
		CHECK("peer: a hex id for a name: peer \"\"; the body as a title "
		      "(NUL to U+FFFD)", x->peer && !x->peer[0] &&
		      !strcmp(x->title, "\x07" "bell\xef\xbf\xbd x"));
		x = xr_chapter_at(&c, 3);
		CHECK("peer: a typed look-alike is a plain prompt", !x->harness &&
		      !x->peer && !strncmp(x->title, "Another Claude", 14));
	}
	xr_chapters_free(&c);
	xr_entries_free(&e);
	{
		char a[48];

		snprintf(a, sizeof a, "fabc:%lld", ch_off(L, 2));
		ch_run(L, (int)(sizeof L / sizeof *L), a, 1 << 20, &c, &e);
		CHECK("peer: the reader's text is the body alone",
		      e.hit && ch_is(&e,
		      "{\"role\":\"user\",\"tool\":null,\"text\":\"hi there\","
		      "\"error\":false,\"offset\":%lld},"
		      "{\"role\":\"assistant\",\"tool\":null,\"text\":\"thanks\","
		      "\"error\":false,\"offset\":%lld}", ch_off(L, 2),
		      ch_off(L, 3)));
		xr_chapters_free(&c);
		xr_entries_free(&e);
	}
}

/* ---- --schedules (#684) -------------------------------------------------- */

#define SC_T0 1795766400LL	/* 2026-11-27T08:00:00Z */

struct sc_feed
{
	struct xr_claude *d;
	struct xr_scheds *s;
	uint64_t off;
};

static void
sc_begin(struct sc_feed *f, int codex)
{
	f->d = xr_claude_new();
	f->s = xr_scheds_new();
	f->off = 0;
	if (codex)
		xr_claude_codex(f->d);
	xr_claude_scheds(f->d, f->s, 0x1f);
}

static void sc_feed(struct sc_feed *f, const char *fmt, ...)
	__attribute__((format(printf, 2, 3)));

static void
sc_feed(struct sc_feed *f, const char *fmt, ...)
{
	static char l[1 << 17];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(l, sizeof l, fmt, ap);
	va_end(ap);
	xr_claude_line(f->d, l, (size_t)n, f->off, 0);
	f->off += (uint64_t)n + 1;
}

/* the lines, malloc'd; f is ended */
static char *
sc_end(struct sc_feed *f, int live, long long now)
{
	char *b = NULL;
	size_t bl = 0;
	FILE *m = open_memstream(&b, &bl);

	if (m)
	{
		if (xr_scheds_print(m, f->s, "s", "id", 0, NULL, live, now) != 0)
			fails++;
		fclose(m);
	}
	xr_claude_free(f->d);
	xr_scheds_free(f->s);
	return b ? b : calloc(1, 1);
}

/* 1 when id's schedule line holds every fragment (NULL-ended) */
static int
sc_row(const char *o, const char *id, ...)
{
	char key[160], *line;
	const char *a, *e, *frag;
	va_list ap;
	int ok = 1;

	snprintf(key, sizeof key, "{\"schedule\":{\"id\":\"%s\",", id);
	if (!(a = strstr(o, key)))
		return 0;
	e = strchr(a, '\n');
	line = strndup(a, e ? (size_t)(e - a) : strlen(a));
	va_start(ap, id);
	while ((frag = va_arg(ap, const char *)))
		ok &= line && strstr(line, frag) != NULL;
	va_end(ap);
	free(line);
	return ok;
}

static int
sc_lines(const char *o)
{
	int n = 0;

	for (; (o = strstr(o, "{\"schedule\":")); o++)
		n++;
	return n;
}

/* m: minutes past SC_T0 */
#define SC_USE "{\"type\":\"assistant\",\"timestamp\":\"2026-11-27T08:%02d:00Z\"," \
	"\"message\":{\"content\":[{\"type\":\"tool_use\",\"id\":\"%s\"," \
	"\"name\":\"%s\",\"input\":%s}]}}"
#define SC_RES "{\"type\":\"user\",\"timestamp\":\"2026-11-27T08:%02d:00Z\"," \
	"\"toolUseResult\":%s,\"message\":{\"content\":[{\"type\":" \
	"\"tool_result\",\"tool_use_id\":\"%s\",\"content\":\"ok\"%s}]}}"
#define SC_FIRE "{\"type\":\"system\",\"subtype\":\"scheduled_task_fire\"," \
	"\"timestamp\":\"2026-11-27T08:%02d:00Z\",\"taskId\":\"%s\"," \
	"\"cron\":\"* * * * *\",\"prompt\":\"fired\",\"isMeta\":true%s}"
#define SC_SNAP "{\"type\":\"attachment\",\"timestamp\":" \
	"\"2026-11-27T08:%02d:00Z\",\"attachment\":{\"type\":" \
	"\"session_cron_carry\",%s}}"
#define SC_CC(m, tu, id, rec) \
	sc_feed(&f, SC_USE, m, tu, "CronCreate", "{\"cron\":\"*/10 * * * *\"," \
	        "\"prompt\":\"check CI\",\"recurring\":" rec "}"); \
	sc_feed(&f, SC_RES, m, "{\"id\":\"" id "\",\"humanSchedule\":" \
	        "\"every 10 minutes\",\"recurring\":" rec ",\"durable\":false," \
	        "\"nextFireAt\":1795767000000}", tu, "")

static void
t_scheds(void)
{
	struct sc_feed f;
	char *o, *big;
	size_t bl;
	int k;

	/* create, then its result: pending, with next and the 7-day expiry */
	sc_begin(&f, 0);
	SC_CC(0, "tu1", "3f9a12bc", "true");
	o = sc_end(&f, 1, SC_T0 + 300);
	CHECK("schedules: create then result: one pending cron, the header",
	      !strncmp(o, "{\"schema\":1,\"block\":\"schedules\",\"session\":"
	               "\"s\",\"session_id\":\"id\","
	               "\"source\":\"claude\",\"live\":true,\"title\":null,"
	               "\"partial\":false}\n", 123) && sc_lines(o) == 1 &&
	      sc_row(o, "3f9a12bc", "{\"schedule\":{\"id\":\"3f9a12bc\","
	             "\"kind\":\"cron\",\"status\":\"pending\",\"recurring\":true,"
	             "\"cron\":\"*/10 * * * *\",\"human\":\"every 10 minutes\","
	             "\"durable\":false,\"prompt\":\"check CI\",\"reason\":null,"
	             "\"created\":\"2026-11-27T08:00:00Z\",\"next\":"
	             "\"2026-11-27T08:10:00Z\",\"jitter_s\":0,"
	             "\"last_fired\":null,\"expires\":"
	             "\"2026-12-04T08:00:00Z\",\"fires\":0,\"noop_streak\":null,"
	             "\"chapter\":", NULL) &&
	      strstr(o, "{\"done\":true,\"count\":1,\"dropped\":0}\n"));
	free(o);

	/* delete */
	sc_begin(&f, 0);
	SC_CC(0, "tu1", "3f9a12bc", "true");
	sc_feed(&f, SC_USE, 1, "tu2", "CronDelete", "{\"id\":\"3f9a12bc\"}");
	sc_feed(&f, SC_RES, 1, "{\"id\":\"3f9a12bc\"}", "tu2", "");
	o = sc_end(&f, 1, SC_T0 + 300);
	CHECK("schedules: CronDelete: deleted, next null",
	      sc_row(o, "3f9a12bc", "\"status\":\"deleted\"", "\"next\":null",
	             NULL));
	free(o);

	/* a one-shot's fire; a recurring one's fire */
	sc_begin(&f, 0);
	SC_CC(0, "tu1", "aaaa0001", "false");
	SC_CC(0, "tu2", "bbbb0002", "true");
	sc_feed(&f, SC_FIRE, 10, "aaaa0001", "");
	sc_feed(&f, SC_FIRE, 10, "bbbb0002", "");
	sc_feed(&f, SC_FIRE, 20, "bbbb0002", "");
	o = sc_end(&f, 1, SC_T0 + 1500);
	CHECK("schedules: a one-shot's fire: fired, fires 1, last_fired",
	      sc_row(o, "aaaa0001", "\"status\":\"fired\"", "\"fires\":1,",
	             "\"last_fired\":\"2026-11-27T08:10:00Z\"",
	             "\"expires\":null", NULL));
	CHECK("schedules: a recurring one's fires: still pending, fires 2, "
	      "next cleared",
	      sc_row(o, "bbbb0002", "\"status\":\"pending\"", "\"fires\":2,",
	             "\"next\":null", "\"last_fired\":\"2026-11-27T08:20:00Z\"",
	             NULL));
	free(o);

	/* 7 days on: expired */
	sc_begin(&f, 0);
	SC_CC(0, "tu1", "3f9a12bc", "true");
	o = sc_end(&f, 1, SC_T0 + 7 * 86400);
	sc_begin(&f, 0);
	SC_CC(0, "tu1", "3f9a12bc", "true");
	big = sc_end(&f, 1, SC_T0 + 7 * 86400 - 1);
	CHECK("schedules: a recurring cron 7 days old: expired, at created+7d; "
	      "a second before: pending",
	      sc_row(o, "3f9a12bc", "\"status\":\"expired\"",
	             "\"expires\":\"2026-12-04T08:00:00Z\"", NULL) &&
	      sc_row(big, "3f9a12bc", "\"status\":\"pending\"", NULL));
	free(o);
	free(big);

	/* a snapshot only (a resumed session): pending, created from it */
	sc_begin(&f, 0);
	sc_feed(&f, SC_SNAP, 5, "\"tasks\":[{\"id\":\"cccc0003\",\"cron\":"
	        "\"0 9 * * *\",\"prompt\":\"daily\",\"createdAt\":1795762800000,"
	        "\"recurring\":true}],\"ended\":[]");
	o = sc_end(&f, 1, SC_T0 + 600);
	CHECK("schedules: a snapshot-only id: pending, created from createdAt",
	      sc_row(o, "cccc0003", "\"status\":\"pending\"",
	             "\"cron\":\"0 9 * * *\"", "\"prompt\":\"daily\"",
	             "\"created\":\"2026-11-27T07:00:00Z\"", NULL));
	free(o);

	/* snapshot ended; a later snapshot without the id; a create after it */
	sc_begin(&f, 0);
	SC_CC(0, "tu1", "aaaa0001", "true");
	SC_CC(0, "tu2", "bbbb0002", "true");
	sc_feed(&f, SC_SNAP, 1, "\"tasks\":[{\"id\":\"aaaa0001\",\"cron\":"
	        "\"* * * * *\",\"prompt\":\"x\",\"createdAt\":1795766400000,"
	        "\"recurring\":true},{\"id\":\"bbbb0002\",\"cron\":\"* * * * *\","
	        "\"prompt\":\"y\",\"createdAt\":1795766400000,\"recurring\":true}"
	        "],\"ended\":[]");
	sc_feed(&f, SC_SNAP, 2, "\"tasks\":[{\"id\":\"bbbb0002\",\"cron\":"
	        "\"* * * * *\",\"prompt\":\"y\",\"createdAt\":1795766400000,"
	        "\"recurring\":true}],\"ended\":[\"aaaa0001\"]");
	sc_feed(&f, SC_SNAP, 3, "\"tasks\":[],\"ended\":[]");
	SC_CC(4, "tu3", "dddd0004", "true");
	o = sc_end(&f, 1, SC_T0 + 600);
	CHECK("schedules: snapshot ended: deleted; left out of a later "
	      "snapshot: ended; created after it: pending",
	      sc_row(o, "aaaa0001", "\"status\":\"deleted\"", NULL) &&
	      sc_row(o, "bbbb0002", "\"status\":\"ended\"", NULL) &&
	      sc_row(o, "dddd0004", "\"status\":\"pending\"", NULL));
	free(o);

	/* the wake-up slot: replaced, a loop fire, a stop */
	sc_begin(&f, 0);
	sc_feed(&f, SC_USE, 0, "w1", "ScheduleWakeup", "{\"delaySeconds\":1200,"
	        "\"reason\":\"r1\",\"prompt\":\"p1\",\"noop\":true}");
	sc_feed(&f, SC_RES, 0, "{\"scheduledFor\":1795767600000,"
	        "\"clampedDelaySeconds\":1200,\"wasClamped\":false}", "w1", "");
	sc_feed(&f, SC_USE, 1, "w2", "ScheduleWakeup", "{\"delaySeconds\":30,"
	        "\"reason\":\"r2\",\"prompt\":\"p2\",\"noop\":true}");
	sc_feed(&f, SC_RES, 1, "{\"scheduledFor\":1795766520000,"
	        "\"clampedDelaySeconds\":60,\"wasClamped\":true}", "w2", "");
	o = sc_end(&f, 1, SC_T0 + 90);
	CHECK("schedules: a newer wake-up replaces the slot: one row, pending, "
	      "its next, human from the clamped delay, noop 2",
	      sc_lines(o) == 1 &&
	      sc_row(o, "wakeup", "\"kind\":\"wakeup\"", "\"status\":\"pending\"",
	             "\"cron\":null", "\"human\":\"in 1m\"", "\"prompt\":\"p2\"",
	             "\"reason\":\"r2\"", "\"next\":\"2026-11-27T08:02:00Z\"",
	             "\"noop_streak\":2", NULL));
	free(o);
	sc_begin(&f, 0);
	sc_feed(&f, SC_USE, 0, "w1", "ScheduleWakeup", "{\"delaySeconds\":1200,"
	        "\"reason\":\"r1\",\"prompt\":\"p1\",\"noop\":false}");
	sc_feed(&f, SC_RES, 0, "{\"scheduledFor\":1795767600000,"
	        "\"clampedDelaySeconds\":1200,\"wasClamped\":false}", "w1", "");
	sc_feed(&f, SC_FIRE, 20, "zz99", ",\"taskKind\":\"loop\",\"cronKind\":"
	        "\"loop\",\"noOpStreak\":5");
	big = sc_end(&f, 1, SC_T0 + 1300);
	sc_begin(&f, 0);
	sc_feed(&f, SC_USE, 0, "w1", "ScheduleWakeup", "{\"delaySeconds\":1200,"
	        "\"reason\":\"r1\",\"prompt\":\"p1\",\"noop\":false}");
	sc_feed(&f, SC_RES, 0, "{\"scheduledFor\":1795767600000,"
	        "\"clampedDelaySeconds\":1200,\"wasClamped\":false}", "w1", "");
	sc_feed(&f, SC_USE, 1, "w3", "ScheduleWakeup", "{\"delaySeconds\":60,"
	        "\"reason\":\"done\",\"prompt\":\"p\",\"noop\":false,"
	        "\"stop\":true}");
	sc_feed(&f, SC_RES, 1, "{\"stopped\":true,\"cancelledWakeups\":1}", "w3",
	        "");
	o = sc_end(&f, 1, SC_T0 + 90);
	CHECK("schedules: a loop fire: the wake-up fired, fires 1, noop from "
	      "noOpStreak; a stop: deleted; no cron row for the fire's id",
	      sc_lines(big) == 1 &&
	      sc_row(big, "wakeup", "\"status\":\"fired\"", "\"fires\":1,",
	             "\"last_fired\":\"2026-11-27T08:20:00Z\"",
	             "\"noop_streak\":5", "\"human\":\"in 20m\"", NULL) &&
	      sc_lines(o) == 1 && sc_row(o, "wakeup", "\"status\":\"deleted\"",
	                                 "\"next\":null", NULL));
	free(o);
	free(big);

	/* error results change nothing */
	sc_begin(&f, 0);
	SC_CC(0, "tu1", "aaaa0001", "true");
	sc_feed(&f, SC_USE, 1, "tu2", "CronCreate", "{\"cron\":\"bad\","
	        "\"prompt\":\"x\",\"recurring\":true}");
	sc_feed(&f, SC_RES, 1, "\"Error: invalid cron\"", "tu2", "");
	sc_feed(&f, SC_USE, 1, "tu3", "CronCreate", "{\"cron\":\"* * * * *\","
	        "\"prompt\":\"x\",\"recurring\":true}");
	sc_feed(&f, SC_RES, 1, "{\"id\":\"eeee0005\"}", "tu3",
	        ",\"is_error\":true");
	sc_feed(&f, SC_USE, 2, "tu4", "CronDelete", "{\"id\":\"aaaa0001\"}");
	sc_feed(&f, SC_RES, 2, "\"Error: no such job\"", "tu4", "");
	sc_feed(&f, SC_USE, 2, "tu5", "ScheduleWakeup", "{\"delaySeconds\":60,"
	        "\"reason\":\"r\",\"prompt\":\"p\",\"noop\":false}");
	sc_feed(&f, SC_RES, 2, "{\"scheduledFor\":1795766520000}", "tu5",
	        ",\"is_error\":true");
	o = sc_end(&f, 1, SC_T0 + 300);
	CHECK("schedules: error results (a string toolUseResult, is_error) "
	      "change nothing",
	      sc_lines(o) == 1 &&
	      sc_row(o, "aaaa0001", "\"status\":\"pending\"", NULL));
	free(o);

	/* a malformed snapshot, an oversized one: skipped whole */
	sc_begin(&f, 0);
	SC_CC(0, "tu1", "aaaa0001", "true");
	sc_feed(&f, SC_SNAP, 1, "\"tasks\":{\"id\":\"x\"},\"ended\":[]");
	sc_feed(&f, SC_SNAP, 1, "\"tasks\":[{\"id\":\"ffff0006\"},{\"cron\":"
	        "\"* * * * *\"}],\"ended\":[]");
	sc_feed(&f, SC_SNAP, 1, "\"tasks\":[],\"ended\":[\"aaaa0001\"],"
	        "\"wakeup\":\"soon\"");
	big = malloc(300 * 40 + 64);
	bl = big ? (size_t)sprintf(big, "\"tasks\":[") : 0;
	for (k = 0; big && k < 257; k++)
		bl += (size_t)sprintf(big + bl, "%s{\"id\":\"g%07d\"}", k ? "," : "",
		                      k);
	if (big)
	{
		strcpy(big + bl, "],\"ended\":[]");
		sc_feed(&f, SC_SNAP, 2, big);
	}
	free(big);
	o = sc_end(&f, 1, SC_T0 + 300);
	CHECK("schedules: a malformed snapshot (tasks no list, a task without "
	      "an id, wakeup no object) or one of 257 tasks is skipped whole",
	      sc_lines(o) == 1 &&
	      sc_row(o, "aaaa0001", "\"status\":\"pending\"", NULL));
	free(o);

	/* past XR_PENDING open calls the oldest is not waited for */
	sc_begin(&f, 0);
	for (k = 0; k < 257; k++)
	{
		char tu[16];

		snprintf(tu, sizeof tu, "t%d", k);
		sc_feed(&f, SC_USE, 0, tu, "CronCreate",
		        "{\"cron\":\"* * * * *\",\"prompt\":\"x\"}");
	}
	for (k = 0; k < 257; k++)
	{
		char tu[16], r[64];

		snprintf(tu, sizeof tu, "t%d", k);
		snprintf(r, sizeof r, "{\"id\":\"c%07d\"}", k);
		sc_feed(&f, SC_RES, 1, r, tu, "");
	}
	o = sc_end(&f, 1, SC_T0);
	CHECK("schedules: 257 open calls: the oldest's result is dropped, 256 "
	      "rows",
	      sc_lines(o) == 256 && !strstr(o, "\"c0000000\"") &&
	      sc_row(o, "c0000256", "\"status\":\"pending\"",
	             "\"recurring\":false", NULL));
	free(o);

	/* past XR_SCHEDS rows the oldest go, counted */
	sc_begin(&f, 0);
	big = malloc(256 * 40 + 64);
	for (k = 0; big && k < 21; k++)
	{
		int j;

		bl = (size_t)sprintf(big, "\"tasks\":[");
		for (j = 0; j < 250; j++)
			bl += (size_t)sprintf(big + bl, "%s{\"id\":\"h%07d\"}",
			                      j ? "," : "", k * 250 + j);
		strcpy(big + bl, "]");
		sc_feed(&f, SC_SNAP, 1, big);
	}
	free(big);
	o = sc_end(&f, 1, SC_T0);
	CHECK("schedules: 5250 rows: the newest 5000 kept, dropped 250",
	      sc_lines(o) == 5000 && !strstr(o, "\"h0000249\"") &&
	      strstr(o, "\"h0000250\"") &&
	      strstr(o, "{\"done\":true,\"count\":5000,\"dropped\":250}\n"));
	free(o);

	/* not live: a pending session row is ended */
	sc_begin(&f, 0);
	SC_CC(0, "tu1", "aaaa0001", "true");
	sc_feed(&f, SC_USE, 0, "w1", "ScheduleWakeup", "{\"delaySeconds\":600,"
	        "\"reason\":\"r\",\"prompt\":\"p\",\"noop\":false}");
	sc_feed(&f, SC_RES, 0, "{\"scheduledFor\":1795767000000,"
	        "\"clampedDelaySeconds\":600,\"wasClamped\":false}", "w1", "");
	o = sc_end(&f, 0, SC_T0 + 60);
	CHECK("schedules: not live: pending cron and wake-up are ended, next "
	      "null, live false",
	      strstr(o, "\"live\":false") &&
	      sc_row(o, "aaaa0001", "\"status\":\"ended\"", "\"next\":null",
	             NULL) &&
	      sc_row(o, "wakeup", "\"status\":\"ended\"", NULL));
	free(o);

	/* order: pending by next, the wake-up, the rest newest first */
	sc_begin(&f, 0);
	SC_CC(0, "tu1", "aaaa0001", "false");
	sc_feed(&f, SC_USE, 1, "tu2", "CronCreate", "{\"cron\":\"* * * * *\","
	        "\"prompt\":\"x\",\"recurring\":true}");
	sc_feed(&f, SC_RES, 1, "{\"id\":\"bbbb0002\",\"recurring\":true,"
	        "\"nextFireAt\":1795766460000}", "tu2", "");
	SC_CC(2, "tu3", "cccc0003", "false");
	sc_feed(&f, SC_USE, 3, "w1", "ScheduleWakeup", "{\"delaySeconds\":60,"
	        "\"reason\":\"r\",\"prompt\":\"p\",\"noop\":false}");
	sc_feed(&f, SC_RES, 3, "{\"scheduledFor\":1795766640000,"
	        "\"clampedDelaySeconds\":60,\"wasClamped\":false}", "w3", "");
	sc_feed(&f, SC_RES, 3, "{\"scheduledFor\":1795766640000,"
	        "\"clampedDelaySeconds\":60,\"wasClamped\":false}", "w1", "");
	sc_feed(&f, SC_FIRE, 5, "aaaa0001", "");
	sc_feed(&f, SC_FIRE, 6, "cccc0003", "");
	SC_CC(7, "tu4", "dddd0004", "true");
	o = sc_end(&f, 1, SC_T0 + 60);
	{
		const char *a = strstr(o, "\"bbbb0002\""),
		           *b = strstr(o, "\"dddd0004\""),
		           *w = strstr(o, "\"id\":\"wakeup\""),
		           *c = strstr(o, "\"cccc0003\""),
		           *x = strstr(o, "\"aaaa0001\"");

		CHECK("schedules: order: pending by next soonest, the wake-up, "
		      "then the rest newest first",
		      a && b && w && c && x && a < b && b < w && w < c && c < x);
	}
	free(o);

	/* Codex: heartbeats; none gives the warn */
	sc_begin(&f, 1);
	for (k = 0; k < 2; k++)
		sc_feed(&f, "{\"timestamp\":\"2026-11-27T08:%02d:01Z\",\"type\":"
		        "\"response_item\",\"payload\":{\"type\":\"message\","
		        "\"role\":\"user\",\"content\":[{\"type\":\"input_text\","
		        "\"text\":\"<heartbeat>\\n  <automation_id>auto-1"
		        "</automation_id>\\n  <current_time_iso>2026-11-27T08:%02d:"
		        "00Z</current_time_iso>\\n  <instructions>\\nCheck the "
		        "build\\n  </instructions>\\n</heartbeat>\"}]}}", k * 30,
		        k * 30);
	sc_feed(&f, "{\"timestamp\":\"2026-11-27T09:00:00Z\",\"type\":"
	        "\"response_item\",\"payload\":{\"type\":\"message\",\"role\":"
	        "\"user\",\"content\":[{\"type\":\"input_text\",\"text\":"
	        "\"<heartbeat><automation_id>a b</automation_id></heartbeat>\"}"
	        "]}}");
	o = sc_end(&f, 1, SC_T0 + 3600);
	big = sc_end((sc_begin(&f, 1), &f), 1, SC_T0);
	CHECK("schedules: Codex: a heartbeat envelope gives a heartbeat row "
	      "(fired, fires 2, last_fired its time), a bad id none; none at "
	      "all: source codex and the warn",
	      strstr(o, "\"source\":\"codex\"") && sc_lines(o) == 1 &&
	      sc_row(o, "auto-1", "\"kind\":\"heartbeat\"", "\"status\":\"fired\"",
	             "\"fires\":2,", "\"prompt\":\"Check the build\"",
	             "\"last_fired\":\"2026-11-27T08:30:00Z\"",
	             "\"created\":\"2026-11-27T08:00:00Z\"", NULL) &&
	      strstr(big, "\"source\":\"codex\",\"live\":true,\"title\":null,"
	             "\"partial\":false,\"warn\":\"Codex CLI has no session "
	             "scheduler; Codex app automations show when they fire\"}") &&
	      strstr(big, "{\"done\":true,\"count\":0,\"dropped\":0}"));
	free(o);
	free(big);
	{
		char *w = NULL;
		size_t wl = 0;
		FILE *m = open_memstream(&w, &wl);

		if (m)
		{
			xr_scheds_print(m, NULL, "s", "id", 0, NULL, 0, SC_T0);
			fclose(m);
		}
		CHECK("schedules: none (a shell): source none, done 0",
		      w && !strcmp(w, "{\"schema\":1,\"block\":\"schedules\","
		                   "\"session\":\"s\","
		                   "\"session_id\":\"id\",\"source\":\"none\","
		                   "\"live\":false,\"title\":null,\"partial\":false}\n"
		                   "{\"done\":true,\"count\":0,\"dropped\":0}\n"));
		free(w);
	}
}

/* #689: durable crons against <cwd>/.claude/scheduled_tasks.json */
static char *
sc_durable(const char *cwd, const char *body, char *warn, size_t cap,
           long long now)
{
	struct sc_feed f;
	char p[PATH_MAX], *b = NULL;
	size_t bl = 0;
	FILE *m;

	snprintf(p, sizeof p, "%s/.claude/scheduled_tasks.json", cwd);
	if (body)
	{
		unlink(p);
		if ((m = fopen(p, "w")))
		{
			fputs(body, m);
			fclose(m);
		}
	}
	sc_begin(&f, 0);
	sc_feed(&f, SC_USE, 0, "d1", "CronCreate", "{\"cron\":\"* * * * *\","
	        "\"prompt\":\"x\",\"recurring\":true,\"durable\":true}");
	sc_feed(&f, SC_RES, 0, "{\"id\":\"dddd0001\",\"recurring\":true,"
	        "\"durable\":true,\"nextFireAt\":1795767000000}", "d1", "");
	sc_feed(&f, SC_USE, 0, "d2", "CronCreate", "{\"cron\":\"* * * * *\","
	        "\"prompt\":\"y\",\"durable\":true}");
	sc_feed(&f, SC_RES, 0, "{\"id\":\"dddd0002\",\"durable\":true}", "d2", "");
	warn[0] = '\0';
	xr_scheds_durable(f.s, cwd, warn, cap);
	if ((m = open_memstream(&b, &bl)))
	{
		if (xr_scheds_print(m, f.s, "s", "id", 0, warn, 0, now) != 0)
			fails++;
		fclose(m);
	}
	xr_claude_free(f.d);
	xr_scheds_free(f.s);
	return b ? b : calloc(1, 1);
}

static void
t_scheds_durable(void)
{
	char d[] = "/tmp/xray_dur.XXXXXX", p[PATH_MAX], q[PATH_MAX], w[128];
	char *o, *big;
	FILE *m;

	if (!mkdtemp(d))
	{
		CHECK("durable: a temp dir", 0);
		return;
	}
	snprintf(p, sizeof p, "%s/.claude", d);
	mkdir(p, 0700);
	o = sc_durable(d, NULL, w, sizeof w, SC_T0);
	CHECK("durable: no file: the transcript's (pending, not live), no warn",
	      sc_row(o, "dddd0001", "\"status\":\"pending\"",
	             "\"durable\":true", NULL) &&
	      sc_row(o, "dddd0002", "\"status\":\"pending\"", NULL) &&
	      !strstr(o, "\"warn\""));
	free(o);
	o = sc_durable(d, "{\"tasks\":[{\"id\":\"dddd0001\",\"lastFiredAt\":"
	               "1795767600000},{\"id\":\"ffff0009\"},7,{\"id\":3}]}",
	               w, sizeof w, SC_T0);
	CHECK("durable: listed: pending, its lastFiredAt, the past next "
	      "cleared; not listed: ended; a file-only id: no row",
	      sc_lines(o) == 2 &&
	      sc_row(o, "dddd0001", "\"status\":\"pending\"", "\"next\":null",
	             "\"last_fired\":\"2026-11-27T08:20:00Z\"", NULL) &&
	      sc_row(o, "dddd0002", "\"status\":\"ended\"", NULL) &&
	      !strstr(o, "ffff0009") && !strstr(o, "\"warn\""));
	free(o);
	o = sc_durable(d, "{\"tasks\":{}}", w, sizeof w, SC_T0);
	CHECK("durable: malformed (tasks no list): unchanged, the warn",
	      sc_row(o, "dddd0002", "\"status\":\"pending\"", NULL) &&
	      strstr(o, "\"warn\":\".claude/scheduled_tasks.json: not readable "
	             "JSON"));
	free(o);
	o = sc_durable(d, "{\"tasks\":[", w, sizeof w, SC_T0);
	CHECK("durable: malformed (cut short): unchanged, the warn",
	      sc_row(o, "dddd0001", "\"status\":\"pending\"", NULL) && w[0]);
	free(o);
	snprintf(q, sizeof q, "%s/other.json", d);
	if ((m = fopen(q, "w")))
	{
		fputs("{\"tasks\":[]}", m);
		fclose(m);
	}
	snprintf(p, sizeof p, "%s/.claude/scheduled_tasks.json", d);
	unlink(p);
	CHECK("durable: a symlink: refused, unchanged, no warn",
	      symlink(q, p) == 0 &&
	      (o = sc_durable(d, NULL, w, sizeof w, SC_T0)) &&
	      sc_row(o, "dddd0001", "\"status\":\"pending\"", NULL) && !w[0]);
	free(o);
	unlink(p);
	big = malloc((1 << 20) + 64);
	if (big)
	{
		memset(big, ' ', (1 << 20) + 63);
		memcpy(big, "{\"tasks\":[]}", 12);
		big[(1 << 20) + 63] = '\0';
	}
	o = sc_durable(d, big, w, sizeof w, SC_T0);
	CHECK("durable: over 1 MiB: refused, unchanged, no warn",
	      big && sc_row(o, "dddd0002", "\"status\":\"pending\"", NULL) &&
	      !w[0]);
	free(o);
	free(big);
	o = sc_durable(d, "{\"tasks\":[{\"id\":\"dddd0001\",\"permanent\":"
	               "true},{\"id\":\"dddd0002\",\"permanent\":true}]}", w,
	               sizeof w, SC_T0 + 8 * 86400);
	CHECK("durable: a permanent recurring cron 8 days on: pending, expires "
	      "null",
	      sc_row(o, "dddd0001", "\"status\":\"pending\"", "\"expires\":null",
	             NULL) == 1 && strstr(o, "\"live\":false"));
	free(o);
	o = sc_durable(d, "{\"tasks\":[{\"id\":\"dddd0001\"}]}", w, sizeof w,
	               SC_T0 + 8 * 86400);
	CHECK("durable: listed without permanent, 8 days on: expired",
	      sc_row(o, "dddd0001", "\"status\":\"expired\"",
	             "\"expires\":\"2026-12-04T08:00:00Z\"", NULL));
	free(o);
	o = sc_durable(d, "{\"tasks\":[]}", w, sizeof w, SC_T0);
	CHECK("durable: an empty list: both ended",
	      sc_row(o, "dddd0001", "\"status\":\"ended\"", NULL) &&
	      sc_row(o, "dddd0002", "\"status\":\"ended\"", NULL));
	free(o);
	unlink(p);
	unlink(q);
	snprintf(p, sizeof p, "%s/.claude", d);
	rmdir(p);
	rmdir(d);
}

int
main(int argc, char **argv)
{
	/* the fake git's fd probe: the fds this process was started with */
	if (argc == 2 && !strcmp(argv[1], "--fds"))
	{
		int fd, n = 0;

		for (fd = 0; fd < 1024; fd++)
			if (fcntl(fd, F_GETFD) != -1)
				printf("%s%d", n++ ? " " : "", fd);
		printf("\n");
		return 0;
	}
	/* the fake git SIGKILL cannot end: out of its group, as a git stuck in
	** uninterruptible I/O is to waitpid (QA 1.55.0 LOW-3) */
	if (argc == 2 && !strcmp(argv[1], "--stuck"))
	{
		(void)setpgid(0, getpgid(getppid()));
		signal(SIGTERM, SIG_IGN);
		sleep(20);
		return 0;
	}
	if (!realpath(argv[0], self))
		self[0] = '\0';
	t_seam();
	t_title();
	t_key();
	t_ids();
	t_claude();
	t_time();
	t_tokens();
	t_read();
	t_shell();
	t_screen_seam();
	t_walk();
	t_print();
	t_grammar();
	t_ref();
	t_index();
	t_caps();
	t_held();
	t_rooms();
	t_follow_cut();
	t_out_cap_order();
	t_auto();
	t_peer();
	t_queued_list();
	t_auto_cap();
	t_responses();
	t_responses_cap();
	t_tell_held();
	t_summary_held();
	t_result_pack();
	t_dec_pack();
	t_excl();
	t_d3();
	t_cancel();
	t_scan_caps();
	t_scan_scope();
	t_lookup();
	t_chapter();
	t_resolve();
	t_codex();
	t_codex_responses();
	t_codex_chapter();
	t_codex_lookup();
	t_quote();
	t_search();
	t_tasks();
	t_scheds();
	t_scheds_durable();
	t_anchors();
	t_newest();
	t_prefilter();
	t_seek();
	printf("%s: %d failed\n", fails ? "FAIL" : "ok", fails);
	return fails != 0;
}
