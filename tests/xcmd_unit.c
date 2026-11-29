/* Units for X-ray's command source, xcmd.c (#321): the argv split (quotes,
** ~/, no shell words) and the line validator (bare and wrapped rows, the
** title line, status and id rules, cuts, escapes, caps). Also the driver
** tests/xcmd_test.py runs the runner through:
**
**   xcmd_unit                                     the units
**   xcmd_unit run task|memory CMD [CWD [SESSION [AGENT [SID]]]]
**       rows to stdout as they arrive, then one JSON result line to stderr;
**       XCMD_STOP_AFTER=n: the callback ends the run after n rows;
**       XCMD_QUIET=1: rows counted, not printed; XCMD_EINTR=1: a 1 ms
**       interval timer interrupts every blocking call
**
**   cc -I. -o xcmd_unit tests/xcmd_unit.c xcmd.c xray.c json.c && ./xcmd_unit
*/
#include <errno.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>
#include "xcmd.h"
#include "bridge.h"

static int fails;

#ifdef XCMD_T_NOMEM
/* xcmd_test.py builds with -Drealloc=xcmd_t_realloc: realloc fails on
** demand (the define hold's, #417) */
#undef realloc
void *realloc(void *, size_t);
void *xcmd_t_realloc(void *, size_t);
static int nomem;
void *
xcmd_t_realloc(void *p, size_t n)
{
	return nomem ? NULL : realloc(p, n);
}
#endif

void dch_trace(const char *fmt, ...);
void
dch_trace(const char *fmt, ...)
{
	(void)fmt;
}

#define CHECK(msg, cond) do { if (cond) printf("  ok   %s\n", msg); \
	else { printf("  FAIL %s (line %d)\n", msg, __LINE__); fails++; } } while (0)

static char buf[4096], *av[XCMD_ARGS_MAX + 1];

static int
split(const char *s, const char *home)
{
	return xcmd_argv(s, home, buf, sizeof buf, av, XCMD_ARGS_MAX + 1);
}

static void
t_argv(void)
{
	char big[200];
	int k;

	CHECK("argv: blanks separate, runs collapse",
	      split("  a\tb   c ", NULL) == 3 && !strcmp(av[0], "a") &&
	      !strcmp(av[1], "b") && !strcmp(av[2], "c") && !av[3]);
	CHECK("argv: single and double quotes, parts join, no escapes inside",
	      split("'a b' \"c 'd\" e'f'\"g\" 'x\\'", NULL) == 4 &&
	      !strcmp(av[0], "a b") && !strcmp(av[1], "c 'd") &&
	      !strcmp(av[2], "efg") && !strcmp(av[3], "x\\"));
	CHECK("argv: an empty quoted word stays a word",
	      split("p \"\" ''", NULL) == 3 && !*av[1] && !*av[2]);
	CHECK("argv: a leading unquoted ~/ is home, nowhere else",
	      split("~/bin/t ~/ '~/q' a~/b ~x ~", "/h") == 6 &&
	      !strcmp(av[0], "/h/bin/t") && !strcmp(av[1], "/h/") &&
	      !strcmp(av[2], "~/q") && !strcmp(av[3], "a~/b") &&
	      !strcmp(av[4], "~x") && !strcmp(av[5], "~"));
	CHECK("argv: ~/ with no home or an empty one is refused",
	      split("~/t", NULL) == -1 && split("~/t", "") == -1);
	CHECK("argv: shell words are plain bytes ($HOME ; `id` * | > &&)",
	      split("t $HOME ; `id` * | >o && $(x)", "/h") == 9 &&
	      !strcmp(av[1], "$HOME") && !strcmp(av[2], ";") &&
	      !strcmp(av[3], "`id`") && !strcmp(av[4], "*") &&
	      !strcmp(av[8], "$(x)"));
	CHECK("argv: an open quote is refused",
	      split("t 'a", NULL) == -1 && split("t \"a", NULL) == -1);
	CHECK("argv: empty and blank lines are refused",
	      split("", NULL) == -1 && split(" \t ", NULL) == -1);
	for (k = 0; k < 65; k++)
		memcpy(big + k * 2, "a ", 2);
	big[130] = '\0';
	CHECK("argv: 65 words are refused, 64 taken",
	      split(big, NULL) == -1 && (big[128] = '\0', split(big, NULL) == 64));
	CHECK("argv: a buffer too small is refused, never overrun",
	      xcmd_argv("abcdef", NULL, buf, 6, av, 4) == -1 &&
	      xcmd_argv("abcde", NULL, buf, 6, av, 4) == 1 &&
	      xcmd_argv("~/abc", "/home", buf, 8, av, 4) == -1 &&
	      xcmd_argv("~/ab", "/home", buf, 9, av, 4) == 1 &&
	      !strcmp(av[0], "/home/ab"));
	/* a word filling the buffer exactly, then "": no NUL past cap */
	memset(buf, 'S', sizeof buf);
	CHECK("argv: a full word then an empty word is refused, no byte past cap",
	      xcmd_argv("abcde \"\"", NULL, buf, 6, av, 4) == -1 &&
	      buf[6] == 'S' &&
	      xcmd_argv("abcd \"\"", NULL, buf, 6, av, 4) == 2);
}

static char out[XCMD_LINE_MAX + 1];

static enum xcmd_line_kind
line(enum xcmd_kind k, const char *s, int first)
{
	return xcmd_line(k, s, strlen(s), first, 3, out, sizeof out);
}

#define NULLS "\"active\":null,\"note\":null,\"description\":null,\"created\":null," \
	"\"updated\":null,\"chapter\":null,\"created_chapter\":null"

static void
t_task(void)
{
	char *big;
	size_t k;

	CHECK("task: a bare row, every contract field, in order",
	      line(XCMD_TASK, "{\"id\":7,\"title\":\"Fix\",\"status\":"
	           "\"in_progress\",\"x\":{\"y\":1}}", 0) == XCMD_ROW &&
	      !strcmp(out, "{\"task\":{\"id\":\"7\",\"title\":\"Fix\",\"status\":"
	              "\"active\",\"label\":\"in_progress\"," NULLS
	              ",\"blocked_by\":[],\"url\":null,\"group\":null}}"));
	CHECK("task: the wrapped row reads the same",
	      line(XCMD_TASK, " {\"task\":{\"id\":\"7\",\"title\":\"Fix\","
	           "\"status\":\"in_progress\"}}\r", 0) == XCMD_ROW &&
	      !strcmp(out, "{\"task\":{\"id\":\"7\",\"title\":\"Fix\",\"status\":"
	              "\"active\",\"label\":\"in_progress\"," NULLS
	              ",\"blocked_by\":[],\"url\":null,\"group\":null}}"));
	CHECK("task: every field kept, label wins over the status word",
	      line(XCMD_TASK, "{\"id\":\"a\",\"title\":\"T\",\"status\":\"done\","
	           "\"label\":\"PARKED\",\"active\":\"Doing\",\"note\":\"n\","
	           "\"description\":\"d\",\"cut\":true,\"created\":\"2026-11-14T07:01:02Z\",\"updated\":\"u\","
	           "\"chapter\":\"x\",\"blocked_by\":[1,\"b\",true,null,{},[]],"
	           "\"url\":\"https://e.x/1?a=b\",\"group\":\"g\"}", 0) == XCMD_ROW &&
	      !strcmp(out, "{\"task\":{\"id\":\"a\",\"title\":\"T\",\"status\":"
	              "\"done\",\"label\":\"PARKED\",\"active\":\"Doing\",\"note\":"
	              "\"n\",\"description\":\"d\",\"cut\":true,\"created\":"
	              "\"2026-11-14T07:01:02Z\",\"updated\":"
	              "\"u\",\"chapter\":null,\"created_chapter\":null,"
	              "\"blocked_by\":[\"1\",\"b\"],\"url\":\"https://e.x/1?a=b\","
	              "\"group\":\"g\"}}"));
	CHECK("task: no status is pending, label null",
	      line(XCMD_TASK, "{\"title\":\"T\",\"id\":1}", 0) == XCMD_ROW &&
	      strstr(out, "\"status\":\"pending\",\"label\":null"));
	CHECK("task: an unknown status is pending, the word kept in label",
	      line(XCMD_TASK, "{\"title\":\"T\",\"status\":\"PARKED\"}", 0) ==
	      XCMD_ROW && strstr(out, "\"status\":\"pending\",\"label\":\"PARKED\""));
	CHECK("task: status words without case, ' ' and '-' as '_'",
	      line(XCMD_TASK, "{\"title\":\"T\",\"status\":\"DONE\"}", 0) ==
	      XCMD_ROW && strstr(out, "\"status\":\"done\",\"label\":\"DONE\"") &&
	      line(XCMD_TASK, "{\"title\":\"T\",\"status\":\"In Progress\"}", 0) ==
	      XCMD_ROW && strstr(out, "\"status\":\"active\"") &&
	      line(XCMD_TASK, "{\"title\":\"T\",\"status\":\"in-progress\"}", 0) ==
	      XCMD_ROW && strstr(out, "\"status\":\"active\"") &&
	      line(XCMD_TASK, "{\"title\":\"T\",\"status\":\"deleted\"}", 0) ==
	      XCMD_ROW && strstr(out, "\"status\":\"dropped\"") &&
	      line(XCMD_TASK, "{\"title\":\"T\",\"status\":\"completed\"}", 0) ==
	      XCMD_ROW && strstr(out, "\"status\":\"done\""));
	CHECK("task: a status that is no string is pending, label null",
	      line(XCMD_TASK, "{\"title\":\"T\",\"status\":5}", 0) == XCMD_ROW &&
	      strstr(out, "\"status\":\"pending\",\"label\":null"));
	CHECK("task: no id, or one that is no string or number: the row's place",
	      line(XCMD_TASK, "{\"title\":\"T\"}", 0) == XCMD_ROW &&
	      !strncmp(out, "{\"task\":{\"id\":\"3\",", 18) &&
	      line(XCMD_TASK, "{\"title\":\"T\",\"id\":true}", 0) == XCMD_ROW &&
	      !strncmp(out, "{\"task\":{\"id\":\"3\",", 18) &&
	      line(XCMD_TASK, "{\"title\":\"T\",\"id\":-1.5e3}", 0) == XCMD_ROW &&
	      !strncmp(out, "{\"task\":{\"id\":\"-1.5e3\",", 23));
	CHECK("task: no title, a blank one or one that is no string: skipped",
	      line(XCMD_TASK, "{\"id\":1}", 0) == XCMD_SKIP &&
	      line(XCMD_TASK, "{\"title\":\" \\n\\t\"}", 0) == XCMD_SKIP &&
	      line(XCMD_TASK, "{\"title\":3}", 0) == XCMD_SKIP && !*out);
	CHECK("task: a duplicated title is no title",
	      line(XCMD_TASK, "{\"title\":\"a\",\"title\":\"b\"}", 0) ==
	      XCMD_SKIP);
	CHECK("task: not an object, broken JSON, bad UTF-8: skipped",
	      line(XCMD_TASK, "[{\"title\":\"a\"}]", 0) == XCMD_SKIP &&
	      line(XCMD_TASK, "\"title\"", 0) == XCMD_SKIP &&
	      line(XCMD_TASK, "{\"title\":\"a\"", 0) == XCMD_SKIP &&
	      line(XCMD_TASK, "{\"title\":\"a\"} x", 0) == XCMD_SKIP &&
	      line(XCMD_TASK, "{\"title\":\"a\xff\"}", 0) == XCMD_SKIP &&
	      line(XCMD_TASK, "{\"title\":\"\\u0000a\"}", 0) == XCMD_SKIP);
	CHECK("task: a NUL inside the line: skipped",
	      xcmd_line(XCMD_TASK, "{\"title\":\"a\"}\0x", 15, 0, 1, out,
	                sizeof out) == XCMD_SKIP);
	CHECK("task: blanks only is blank, not skipped",
	      line(XCMD_TASK, "", 0) == XCMD_BLANK &&
	      line(XCMD_TASK, " \t\r", 1) == XCMD_BLANK);
	CHECK("task: another kind's wrapper is a row with no title",
	      line(XCMD_TASK, "{\"memory\":{\"title\":\"a\"}}", 0) == XCMD_SKIP);
	CHECK("task: the title cut like an engine title (first line, 120)",
	      line(XCMD_TASK, "{\"title\":\"\\n  one\\ttwo  \\nthree\"}", 0) ==
	      XCMD_ROW && strstr(out, "\"title\":\"one two\""));
	big = malloc(XCMD_LINE_MAX + 64);
	strcpy(big, "{\"title\":\"");
	for (k = 0; k < 300; k++)
		strcat(big, "\xc3\xa9");
	strcat(big, "\",\"note\":\"");
	for (k = 0; k < 300; k++)
		strcat(big, "n");
	strcat(big, "\"}");
	CHECK("task: title and note cut at 120 scalars",
	      line(XCMD_TASK, big, 0) == XCMD_ROW && strstr(out, "\xc3\xa9\",") &&
	      strlen(strstr(out, "\"note\":\"")) == 8 + 120 + 1 +
	      strlen(",\"description\":null,\"created\":null,\"updated\":null,\"chapter\":null,"
	             "\"created_chapter\":null,\"blocked_by\":[],\"url\":null,"
	             "\"group\":null}}"));
	CHECK("task: control characters and bidi marks written as \\u",
	      line(XCMD_TASK, "{\"title\":\"a\\u0001b\\u202ec\\u001bd\"}", 0) ==
	      XCMD_ROW && strstr(out, "\"title\":\"a\\u0001b\\u202ec\\u001bd\""));
	CHECK("task: a url with a space or a control byte is null",
	      line(XCMD_TASK, "{\"title\":\"T\",\"url\":\"a b\"}", 0) ==
	      XCMD_ROW && strstr(out, "\"url\":null") &&
	      line(XCMD_TASK, "{\"title\":\"T\",\"url\":\"a\\u0007\"}", 0) ==
	      XCMD_ROW && strstr(out, "\"url\":null"));
	/* a line at the cap */
	memset(big, ' ', XCMD_LINE_MAX + 1);
	memcpy(big, "{\"title\":\"T\"}", 13);
	CHECK("task: a line of XCMD_LINE_MAX is read, one byte more skipped",
	      xcmd_line(XCMD_TASK, big, XCMD_LINE_MAX, 0, 1, out, sizeof out) ==
	      XCMD_ROW &&
	      xcmd_line(XCMD_TASK, big, XCMD_LINE_MAX + 1, 0, 1, out,
	                sizeof out) == XCMD_SKIP);
	/* 1, ids grow to "1", past the row line cap */
	strcpy(big, "{\"title\":\"T\",\"blocked_by\":[");
	for (k = strlen(big); k < XCMD_LINE_MAX - 8; k += 2)
		memcpy(big + k, "1,", 2);
	strcpy(big + k, "1]}");
	CHECK("task: a row line past XCMD_LINE_MAX is skipped",
	      line(XCMD_TASK, big, 0) == XCMD_SKIP && !*out);
	{
		/* the row's first put cannot fit: key() must not read out[-1]
		** (the ASan build of this unit catches that read) */
		char *tiny = malloc(9);
		size_t c;
		int ok = tiny != NULL;

		for (c = 2; ok && c <= 9; c++)
			ok = xcmd_line(XCMD_TASK, "{\"title\":\"T\"}", 13, 0, 1,
			               tiny, c) == XCMD_SKIP && !*tiny &&
			     xcmd_line(XCMD_MEMORY, "{\"title\":\"T\"}", 13, 0, 1,
			               tiny, c) == XCMD_SKIP && !*tiny;
		CHECK("task: an out smaller than the wrapper: skipped, nothing read "
		      "before it", ok);
		free(tiny);
	}
	CHECK("task: a small out is refused, never overrun",
	      xcmd_line(XCMD_TASK, "{\"title\":\"T\"}", 13, 0, 1, out, 40) ==
	      XCMD_SKIP && !*out);
	free(big);
}

static void
t_title(void)
{
	CHECK("title: {\"title\":...} alone on the first line names the list",
	      line(XCMD_TASK, "{\"title\":\"My  list\\nx\"}", 1) == XCMD_TITLE &&
	      !strcmp(out, "My list"));
	CHECK("title: not first, it is a row",
	      line(XCMD_TASK, "{\"title\":\"My list\"}", 0) == XCMD_ROW);
	CHECK("title: with another field, it is a row",
	      line(XCMD_TASK, "{\"title\":\"a\",\"id\":1}", 1) == XCMD_ROW);
	CHECK("title: memory rows take it too",
	      line(XCMD_MEMORY, "{\"title\":\"m\"}", 1) == XCMD_TITLE);
}

static void
t_memory(void)
{
	char *big;
	size_t k;

	CHECK("memory: a bare row, every contract field, in order",
	      line(XCMD_MEMORY, "{\"id\":\"dch-stays-c\",\"title\":\"dch stays C\","
	           "\"note\":\"no rewrite\",\"kind\":\"feedback\",\"scope\":"
	           "\"project\",\"updated\":\"2026-11-10T09:00:00Z\",\"path\":"
	           "\"/m/a b.md\",\"session\":\"wrote\",\"chapter\":\"c\","
	           "\"body\":\"line1\\nline2\",\"zz\":1}", 0) == XCMD_ROW &&
	      !strcmp(out, "{\"memory\":{\"id\":\"dch-stays-c\",\"title\":"
	              "\"dch stays C\",\"note\":\"no rewrite\",\"kind\":\"feedback\","
	              "\"scope\":\"project\",\"updated\":\"2026-11-10T09:00:00Z\","
	              "\"path\":\"/m/a b.md\",\"session\":\"wrote\",\"chapter\":null,"
	              "\"body\":\"line1\\nline2\"}}"));
	CHECK("memory: wrapped, session only wrote or loaded, no body is null",
	      line(XCMD_MEMORY, "{\"memory\":{\"title\":\"t\",\"session\":\"x\"}}",
	           0) == XCMD_ROW &&
	      strstr(out, "\"session\":null,\"chapter\":null,\"body\":null}}") &&
	      line(XCMD_MEMORY, "{\"title\":\"t\",\"session\":\"loaded\"}", 0) ==
	      XCMD_ROW && strstr(out, "\"session\":\"loaded\""));
	CHECK("memory: a task wrapper is no memory row",
	      line(XCMD_MEMORY, "{\"task\":{\"title\":\"a\"}}", 0) == XCMD_SKIP);
	big = malloc(XCMD_LINE_MAX);
	strcpy(big, "{\"title\":\"t\",\"body\":\"");
	k = strlen(big);
	memset(big + k, 'b', XCMD_BODY_MAX - 1);
	k += XCMD_BODY_MAX - 1;
	memcpy(big + k, "\xc3\xa9zz\"}", 7);
	CHECK("memory: a body past 16 KB cut on a character, cut: true",
	      line(XCMD_MEMORY, big, 0) == XCMD_ROW &&
	      strstr(out, "b\",\"cut\":true}}") &&
	      strlen(strstr(out, "\"body\":\"")) ==
	      8 + XCMD_BODY_MAX - 1 + strlen("\",\"cut\":true}}"));
	free(big);
}

/* #405: escapes come out before the title's length is taken; the length of
** the unsanitized text read stale bytes past the new end (gcc, CI 1.81.0) */
static int
starts(const char *p)
{
	return !strncmp(out, p, strlen(p));
}

static void
t_define(void)
{
	static const char raw[] = "\n\x1b[1mPlain \xff title\x1b[0m\nmore text\n";

	CHECK("define: escapes and BEL out of a JSON title and body",
	      line(XCMD_DEFINE, "{\"title\":\"\\u001b[31mred\\u001b[0m T\\u0007x\","
	           "\"body\":\"a\\u001b]0;pwn\\u0007b \\u001b[1mc\"}", 1) ==
	      XCMD_ROW && starts("{\"title\":\"red Tx\",") &&
	      strstr(out, "\"passage\":\"ab c\""));
	CHECK("define: a JSON status, escapes out, nothing past its end",
	      line(XCMD_DEFINE, "{\"title\":\"t\",\"status\":\"\\u001b[1mopen"
	           "\\u001b[0m\"}", 1) == XCMD_ROW &&
	      strstr(out, "\"status\":\"open\"}"));
	CHECK("define: a plain first line, escapes out, bad UTF-8 as U+FFFD",
	      xcmd_line(XCMD_DEFINE, raw + 1, strcspn(raw + 1, "\n"), 1, 3, out,
	                sizeof out) == XCMD_ROW &&
	      starts("{\"title\":\"Plain \xef\xbf\xbd title\","));
}

/* #412: a first line of escapes only is blank (the next can be first); a
** '{' line that does not parse is no title; C1, NEL and bidi controls out */
static void
t_define_412(void)
{
	CHECK("define: a first line of escapes only is blank, not a skip",
	      line(XCMD_DEFINE, "\x1b[0m\x1b[?25l", 1) == XCMD_BLANK && !out[0]);
	CHECK("define: a first '{' line that does not parse (bad UTF-8) is "
	      "skipped, never its raw text as the title",
	      line(XCMD_DEFINE, "{\"title\":\"t\",\"body\":\"ok \xff bad\"}", 1)
	      == XCMD_SKIP && !out[0]);
	CHECK("define: C1, NEL and bidi controls out of a JSON title, body, "
	      "status", line(XCMD_DEFINE, "{\"title\":\"T\\u009b31mC\\u0085"
	                     "x\\u202ey\",\"body\":\"B\\u009b2J\\u2066b\","
	                     "\"status\":\"s\\u202e\\u0080\"}", 1) == XCMD_ROW &&
	      starts("{\"title\":\"T31mCxy\",\"passage\":\"B2Jb\",") &&
	      strstr(out, "\"status\":\"s\"}"));
	CHECK("define: C1 and bidi bytes out of a plain first line",
	      line(XCMD_DEFINE, "P\xc2\x9b" "1m\xe2\x80\xaeq\xd8\x9cz", 1) ==
	      XCMD_ROW && starts("{\"title\":\"P1mqz\","));
	CHECK("define: bad bytes a removed control brings together form no "
	      "control (E2 80 CR AE: three U+FFFD, no U+202E; fuzz)",
	      line(XCMD_DEFINE, "a\xe2\x80\r\xae" "b", 1) == XCMD_ROW &&
	      starts("{\"title\":\"a\xef\xbf\xbd\xef\xbf\xbd\xef\xbf\xbd" "b\","));
}

/* #417: a BOM and colour codes round a JSON line leave it JSON; a url
** loses C1 and bidi controls; out of memory for the held rows: none, a warn */
static int
t_count(const char *l, void *arg)
{
	(void)l;
	++*(int *)arg;
	return 0;
}

static void
t_define_417(void)
{
	CHECK("define: a BOM before a JSON first line: JSON",
	      line(XCMD_DEFINE, "\xef\xbb\xbf{\"title\":\"bom\"}", 1) ==
	      XCMD_ROW && starts("{\"title\":\"bom\","));
	CHECK("define: colour codes then a BOM then JSON: JSON",
	      line(XCMD_DEFINE, "\x1b[32m\xef\xbb\xbf{\"title\":\"cb\"}", 1) ==
	      XCMD_ROW && starts("{\"title\":\"cb\","));
	CHECK("define: space, tab, colour+space before a BOM: JSON",
	      line(XCMD_DEFINE, " \xef\xbb\xbf{\"title\":\"sb\"}", 1) ==
	      XCMD_ROW && starts("{\"title\":\"sb\",") &&
	      line(XCMD_DEFINE, "\t\xef\xbb\xbf{\"title\":\"tb\"}", 1) ==
	      XCMD_ROW && starts("{\"title\":\"tb\",") &&
	      line(XCMD_DEFINE, "\x1b[32m \xef\xbb\xbf{\"title\":\"cs\"}", 1) ==
	      XCMD_ROW && starts("{\"title\":\"cs\","));
	CHECK("define: blank, BOM, blank, BOM, JSON: JSON; many BOMs too",
	      line(XCMD_DEFINE, " \xef\xbb\xbf \xef\xbb\xbf{\"title\":\"bb\"}", 1) ==
	      XCMD_ROW && starts("{\"title\":\"bb\",") &&
	      line(XCMD_DEFINE, "\xef\xbb\xbf\xef\xbb\xbf\xef\xbb\xbf{\"title\":\"mb\"}", 1) ==
	      XCMD_ROW && starts("{\"title\":\"mb\","));
	CHECK("define: BOMs only: blank",
	      line(XCMD_DEFINE, "\xef\xbb\xbf \xef\xbb\xbf", 1) == XCMD_BLANK &&
	      line(XCMD_DEFINE, "\xef\xbb\xbf", 0) == XCMD_BLANK);
	CHECK("define: colour codes round a JSON line: JSON, first or not",
	      line(XCMD_DEFINE, "\x1b[32m{\"title\":\"g\"}\x1b[0m", 1) ==
	      XCMD_ROW && starts("{\"title\":\"g\",") &&
	      line(XCMD_DEFINE, "\x1b[1m{\"title\":\"h\"}", 0) == XCMD_ROW);
	CHECK("define: a later line of escapes only is blank, not a skip",
	      line(XCMD_DEFINE, "\x1b[0m \x1b]0;t\x07", 0) == XCMD_BLANK);
	CHECK("define: C1, NEL and bidi controls out of a url",
	      line(XCMD_DEFINE, "{\"title\":\"t\",\"url\":\"https://x/"
	           "\\u202ea\\u0085b\\u009bc\"}", 1) == XCMD_ROW &&
	      strstr(out, "\"url\":\"https://x/abc\""));
#ifdef XCMD_T_NOMEM
	{
		struct xcmd_ctx c = { "/bin/echo plain title", NULL, NULL, "",
		                      "", NULL, NULL, NULL };
		struct xcmd_result r;
		int n = 0;

		nomem = 1;
		xcmd_rows(XCMD_DEFINE, &c, t_count, &n, &r);
		nomem = 0;
		CHECK("define: no memory to hold a row: none handed over, warn "
		      "out of memory", r.ran && !r.rows && !n &&
		      !strcmp(r.warn, "define_command: out of memory"));
	}
#endif
}

/* ---- the driver --------------------------------------------------------- */

static long stop_after, seen;
static int quiet;
static long long t0, first_ms = -1;

static int
row(const char *l, void *arg)
{
	(void)arg;
	if (first_ms < 0)
		first_ms = xr_now_ms() - t0;
	seen++;
	if (!quiet)
	{
		fputs(l, stdout);
		fputc('\n', stdout);
		fflush(stdout);
	}
	return stop_after && seen >= stop_after;
}

static void
tick(int s)
{
	(void)s;
}

static void
q(const char *k, const char *v)
{
	static char b[4 * XCMD_WARN_MAX];

	dch_json_quote(b, sizeof b, v);
	fprintf(stderr, ",\"%s\":%s", k, b);
}

static int
drive(int argc, char **argv)
{
	struct xcmd_ctx c = { argv[1], argc > 3 ? argv[3] : "",
	                      argc > 2 ? argv[2] : NULL,
	                      argc > 4 ? argv[4] : "", argc > 5 ? argv[5] : "",
	                      NULL, NULL, NULL };
	struct xcmd_result r;
	struct rusage ru;
	const char *e;
	int ret, left;
	long kb;

	if ((e = getenv("XCMD_STOP_AFTER")))
		stop_after = atol(e);
	quiet = getenv("XCMD_QUIET") != NULL;
	if (getenv("XCMD_EINTR"))
	{
		struct sigaction sa;
		struct itimerval it = { { 0, 1000 }, { 0, 1000 } };

		memset(&sa, 0, sizeof sa);
		sa.sa_handler = tick;	/* no SA_RESTART: every call sees EINTR */
		sigaction(SIGALRM, &sa, NULL);
		setitimer(ITIMER_REAL, &it, NULL);
	}
	t0 = xr_now_ms();
	ret = xcmd_rows(!strcmp(argv[0], "memory") ? XCMD_MEMORY : XCMD_TASK, &c,
	                row, NULL, &r);
	{
		struct itimerval off = { { 0, 0 }, { 0, 0 } };

		setitimer(ITIMER_REAL, &off, NULL);
	}
	/* no child left unreaped: a zombie would answer here */
	left = waitpid(-1, NULL, WNOHANG) != -1 || errno != ECHILD;
	getrusage(RUSAGE_SELF, &ru);
	kb = (long)ru.ru_maxrss;
#ifdef __APPLE__
	kb /= 1024;
#endif
	fprintf(stderr, "{\"ret\":%d,\"rows\":%lu,\"skipped\":%lu,\"ran\":%d,"
	        "\"stopped\":%d,\"code\":%d,\"seen\":%ld,\"first_ms\":%lld,"
	        "\"total_ms\":%lld,\"maxrss_kb\":%ld,\"children\":%d", ret, r.rows,
	        r.skipped, r.ran, r.stopped, r.code, seen, first_ms,
	        xr_now_ms() - t0, kb, left);
	q("err", r.err);
	q("title", r.title);
	q("warn", r.warn);
	fprintf(stderr, "}\n");
	return 0;
}

int
main(int argc, char **argv)
{
	if (argc >= 4 && !strcmp(argv[1], "run"))
		return drive(argc - 2, argv + 2);
	t_argv();
	t_task();
	t_title();
	t_memory();
	t_define();
	t_define_412();
	t_define_417();
	printf(fails ? "%d FAILED\n" : "all ok\n", fails);
	return fails != 0;
}
