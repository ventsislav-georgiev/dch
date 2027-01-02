/* libFuzzer target: dch serve's pure parts (#073). The input is a client's
** TCP byte stream. rf_parse takes it whole, then again in pieces whose sizes
** come from the input, through a buffer the size of the handler's: both
** passes must see the same frames and the same streamed bytes, and a full
** buffer must never stall. The same bytes as text go through rows_wire
** (its output must parse as JSON), the whois/status readers and the peer
** gate, the pull-url allowlist, the name check and an attach request's
** JSON (size and #101's scrollback); #114's ctl allowlist, over a 0x30's
** JSON (ctl_request) and over the input's lines as an argv (ctl_check):
** what passes starts with an allowlisted verb, its names pass name_ok and
** no forbidden word sits outside free text. #118: the input's frames as one
** connection's sequence through ctl_action (0x30, 0x34, and a streamed 0x33
** or 0x3f standing for the running ctl's exit or timeout): each 0x30 that
** runs gets exactly one 0x33, busy changes nothing, a 0x34 cancels only a
** running ctl not yet cut; each cut's grace (ctl_grace, #124/#126) is the
** long one only for a CTL_LONG verb cut by a 0x34 or the close, never
** while the server stops. LOW-XN1: an accepted --xray's --search or --ref
** text is the one ctl_secret moves to the child's stdin, and it comes back
** whole through a pipe and ctl_text_read; the input's own bytes through
** that pipe come back exactly when 256 or fewer with no NUL, else NULL.
** Linked with the rest of dch minus
** serve.o, and dch.c built with -Dmain=dch_main. */
#include "../../serve.c"

int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n);

#define NODE_OK "abcdefghijklmnopqrstuvwxyz" \
                "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_."

/* Every event of a parse, as bytes: two parses of one stream must match. */
static struct sb ev;

static void
note(int r, const struct rf_frame *f)
{
	unsigned char h[6];

	if (r == RF_FRAME || (r == RF_CHUNK && f->data && !f->len))
	{
		h[0] = r == RF_FRAME ? 'F' : 'S';
		h[1] = f->type;
		h[2] = (unsigned char)(f->len >> 24);
		h[3] = (unsigned char)(f->len >> 16);
		h[4] = (unsigned char)(f->len >> 8);
		h[5] = (unsigned char)f->len;
		sb_add(&ev, h, sizeof h);
	}
	if (f->len)
		sb_add(&ev, f->data, f->len);
	if (r == RF_CHUNK && f->end)
		sb_add(&ev, "E", 1);
	if (r == RF_CLOSE)
		sb_add(&ev, "X", 1);
}

/* The whole stream at once: its event log in *out. */
static void
parse_whole(const uint8_t *d, size_t n, struct sb *out)
{
	struct rf_state st = {0, 0};
	struct rf_frame f;
	size_t off = 0, used;
	int r;

	ev.n = 0;
	for (;;)
	{
		memset(&f, 0, sizeof f);
		r = rf_parse(&st, d + off, n - off, (size_t)-1, &f, &used);
		if (used > n - off || (r == RF_NEED && used))
			abort();
		if (r == RF_NEED)
			break;
		note(r, &f);
		if (r == RF_CLOSE)
			break;
		if (!used)
			abort();	/* no progress on a frame or chunk */
		off += used;
	}
	*out = ev;
	memset(&ev, 0, sizeof ev);
}

/* In pieces, through a handler-sized buffer, 0x10 limited to `room`. */
static void
parse_pieces(const uint8_t *d, size_t n, size_t room, struct sb *out)
{
	static unsigned char buf[RF_HDR + RF_CTRL_MAX];
	struct rf_state st = {0, 0};
	struct rf_frame f;
	size_t in = 0, len = 0, used, step = 1;
	int r = RF_NEED;

	ev.n = 0;
	while (r != RF_CLOSE)
	{
		size_t off = 0, k = n - in;

		if (k > sizeof buf - len)
			k = sizeof buf - len;
		if (k > step)
			k = step;
		memcpy(buf + len, d + in, k);
		len += k;
		in += k;
		step = step * 3 + 1;	/* 1, 4, 13, ... then wraps */
		if (step > 70000)
			step = in % 7 + 1;
		for (;;)
		{
			memset(&f, 0, sizeof f);
			r = rf_parse(&st, buf + off, len - off, room, &f, &used);
			if (r == RF_NEED || r == RF_CLOSE)
				break;
			note(r, &f);
			off += used;
		}
		if (r == RF_CLOSE)
			note(r, &f);
		memmove(buf, buf + off, len - off);
		len -= off;
		if (r == RF_NEED && len == sizeof buf)
			abort();	/* a full buffer that takes nothing stalls */
		if (in == n && !k)
			break;
	}
	*out = ev;
	memset(&ev, 0, sizeof ev);
}

/* An --xray ctl_check let through (#157, spec #832 4.4), as ctl_xray: the
** name right after the verb; its 21 flags only, each once, --json among
** them; at most one of --follow, --clear, --ref, --chapter, --search,
** --tasks, --memory, --since, --questions, --schedules, --answer,
** --prompts, --refs, but --follow takes --tasks, --memory and --schedules
** (#446, #686); --since with no --scope, --full, --budget-ms; --limit only
** with --prompts or --refs (#767); --full, --budget-ms, --no-github only
** with --ref (#518); --scope with --ref or --search (#501); --notify only
** with --answer (#693). Values: --scope, --budget-ms, --limit, --notify
** and --answer's qid CK_VALUE, the rest CK_TEXT; each checked by the rule
** ctl_xray applies (--limit: none, the host's dch checks it). No timeout
** and no cap for --follow alone. */
static void
xray_inv(int ac, char **av, const unsigned char *kind, int fl)
{
	static const char *const opt[] = { "--json", "--follow", "--clear",
	                                   "--full", "--ref", "--chapter",
	                                   "--scope", "--budget-ms", "--search",
	                                   "--tasks", "--memory", "--since",
	                                   "--no-github", "--questions",
	                                   "--schedules", "--answer", "--notify",
	                                   "--prompts", "--refs", "--limit",
	                                   "--recent" };
	unsigned seen = 0, k, one;
	int i;

	if (kind[1] != CK_NAME)
		abort();
	for (i = 2; i < ac; i++)
	{
		for (k = 0; k < 21 && strcmp(av[i], opt[k]); k++)
			;
		if (k == 21 || kind[i] != CK_FLAG || seen & 1u << k)
			abort();
		seen |= 1u << k;
		if (k == 15)
		{
			if (i + 2 >= ac || kind[i + 1] != CK_VALUE ||
			    kind[i + 2] != CK_TEXT || !xray_qid_ok(av[i + 1]) ||
			    !xray_answer_ok(av[i + 2]))
				abort();
			i += 2;
			continue;
		}
		if (!((k >= 4 && k <= 8) || k == 11 || k == 16 || k == 19))
			continue;
		if (++i >= ac ||
		    kind[i] != (k == 6 || k == 7 || k >= 16 ? CK_VALUE : CK_TEXT) ||
		    (k == 5 && !xray_anchor_ok(av[i])) ||
		    (k == 8 && !xray_search_ok(av[i])) ||
		    (k == 6 && !xray_scope_ok(av[i])) ||
		    (k == 7 && xray_budget(av[i]) < 0) ||
		    (k == 11 && xray_since(av[i], 0) < 0) ||
		    (k == 16 && !xray_notify_ok(av[i])))
			abort();
	}
	one = seen & (2 | 4 | 16 | 32 | 256 | 512 | 1024 | 2048 | 8192 |
	              16384 | 32768 | 1u << 17 | 1u << 18);
	if (seen & 2)	/* --follow takes --tasks, --memory, --schedules */
		one &= ~(512u | 1024u | 16384u);
	if (!(seen & 1) || one & (one - 1) ||
	    (seen & 2048 && seen & (8 | 64 | 128)) ||
	    (seen & (1u << 19) && !(seen & (1u << 17 | 1u << 18))) ||
	    (seen & (8 | 128 | 4096) && !(seen & 16)) ||
	    (seen & 64 && !(seen & (16 | 256))) ||
	    (seen & 65536 && !(seen & 32768)) ||
	    (seen & 1u << 20 && one & ~2u) ||
	    fl != ((seen & 2 ? CTL_FOREVER | CTL_NOCAP : 0) |
	           (seen & 1u << 20 ? CTL_RECENT : 0)))
		abort();
}

/* d[0..n) (n <= 512: a pipe takes it whole) through a pipe and
** ctl_text_read, as a ctl child reads its --search or --ref text. */
static void
text_rt(const void *d, size_t n)
{
	char b[257], *r;
	int p[2];

	if (pipe(p) < 0)
		abort();
	if (write(p[1], d, n) != (ssize_t)n)
		abort();
	close(p[1]);
	r = ctl_text_read(p[0], b, 5000);
	close(p[0]);
	if (!r != (n > 256 || memchr(d, '\0', n) != NULL) ||
	    (r && (strlen(r) != n || memcmp(r, d, n))))
		abort();
}

/* LOW-XN1: ctl_secret names the text of an --xray's --search or --ref
** flag, or --answer's text after its qid (#692), the only text it names,
** and that text survives the pipe (--answer's through ctl_text_readn). */
static void
secret_inv(int ac, char **av, const unsigned char *kind)
{
	int s = ctl_secret(ac, av), i, ans;

	for (i = 1; i + 1 < ac; i++)
		if (kind[i] == CK_FLAG && !strcmp(av[0], "--xray") &&
		    (((!strcmp(av[i], "--search") || !strcmp(av[i], "--ref")) &&
		      s != i + 1) ||
		     (!strcmp(av[i], "--answer") && s != i + 2)))
			abort();
	ans = s >= 4 && !strcmp(av[s - 2], "--answer") &&
	      kind[s - 2] == CK_FLAG;
	if (s >= 0 && (s < 3 || s >= ac || kind[s] != CK_TEXT ||
	               (!ans && strcmp(av[s - 1], "--search") &&
	                strcmp(av[s - 1], "--ref")) ||
	               strlen(av[s]) > (ans ? XRAY_ANSWER_MAX : 256)))
		abort();
	if (s >= 0 && !ans)
		text_rt(av[s], strlen(av[s]));
	if (ans)
	{
		static char b[XRAY_ANSWER_MAX + 1];
		size_t n = strlen(av[s]);
		char *r;
		int p[2];

		if (pipe(p) < 0 || write(p[1], av[s], n) != (ssize_t)n)
			abort();
		close(p[1]);
		r = ctl_text_readn(p[0], b, XRAY_ANSWER_MAX, 5000);
		close(p[0]);
		if (!r || strcmp(r, av[s]))
			abort();
	}
}

/* What ctl_check let through (fl >= 0) is on the allowlist. */
static void
ctl_inv(int ac, char **av, const unsigned char *kind, int fl)
{
	int i;

	if (fl < 0)
		return;
	if (ac < 1 || (ac < 2 && strcmp(av[0], "--ls-json")) ||
	    ac > CTL_ARGV_MAX ||
	    (!ctl_known(av[0]) && strcmp(av[0], "--xray")) ||
	    kind[0] != CK_VERB ||
	    (fl & ~(CTL_CREATE | CTL_LONG | CTL_FOREVER | CTL_NOCAP |
	            CTL_GROUP | CTL_MANAGE | CTL_FINISH | CTL_STDIN |
	            CTL_FILES | CTL_TAIL | CTL_PUT | CTL_GROUPS |
	            CTL_TELL | CTL_INTERRUPT | CTL_RECENT | CTL_DIRS |
	            CTL_SAYIN | CTL_MODEL | CTL_BLOCK | CTL_BLOCK_ACT)) ||
	    (fl & CTL_STDIN && !(fl & (CTL_TELL | CTL_BLOCK)) &&
	                       ((strcmp(av[0], "--spawn") &&
	                         strcmp(av[0], "--say") &&
	                         strcmp(av[0], "--put-file")) ||
	                        !(fl & CTL_LONG))) ||
	    (fl & CTL_NOCAP && strcmp(av[0], "--xray")) ||
	    (fl & CTL_GROUP && strcmp(av[0], "--spawn")))
		abort();
	if (!strcmp(av[0], "--xray"))
		xray_inv(ac, av, kind, fl);
	/* the verbs that wait on an agent get the long timeout (#122: --run) */
	if (!(fl & CTL_LONG) &&
	    (!strcmp(av[0], "--say") || !strcmp(av[0], "--stop") ||
	     !strcmp(av[0], "--revive") || !strcmp(av[0], "--run") ||
	     !strcmp(av[0], "--restart") || !strcmp(av[0], "--view-agent")))
		abort();
	/* #960: --restart alone is behind the create gate and finishes */
	i = !strcmp(av[0], "--restart");
	if (!!(fl & CTL_FINISH) != i || (i && !(fl & CTL_CREATE)) ||
	    !!(fl & CTL_MANAGE) != (i || !strcmp(av[0], "--group-set") ||
	                            !strcmp(av[0], "--stop-shell") ||
	                            !strcmp(av[0], "--view-agent")) ||
	    (fl & CTL_MANAGE && (ac != 4 || kind[1] != CK_NAME)))
		abort();
	/* #997: --say takes bytes or a text, never both, and has its flag */
	if (!!(fl & CTL_SAYIN) != (!strcmp(av[0], "--say") && fl & CTL_STDIN) ||
	    (fl & CTL_MODEL && strcmp(av[0], "--revive")))
		abort();
	for (i = 1; fl & CTL_SAYIN && i < ac; i++)
		if (kind[i] == CK_TEXT || !strcmp(av[i], "--"))
			abort();
	for (i = 1; i + 1 < ac && !strcmp(av[0], "--revive"); i++)
		if (kind[i] == CK_FLAG && (!strcmp(av[i], "--model") ||
		                           !strcmp(av[i], "--effort")) &&
		    (!(fl & CTL_MODEL) || kind[i + 1] != CK_TEXT ||
		     !ctl_model_ok(av[i + 1])))
			abort();
	/* #963: --read-file, a name and a path of one safe line */
	if (!!(fl & CTL_FILES) != !strcmp(av[0], "--read-file") ||
	    (fl & CTL_FILES && (fl != CTL_FILES || ac != 4 ||
	                        kind[1] != CK_NAME)))
		abort();
	for (i = 2; fl & CTL_FILES && i < ac; i++)
		if (kind[i] == CK_TEXT ? !av[i][0] || av[i][0] == '-' ||
		                         !text_ok(av[i], 4096)
		    : strcmp(av[i], "--json"))
			abort();
	/* #987: --list-dirs, behind the create gate, --json and at most one
	** path from / or ~ */
	if (!!(fl & CTL_DIRS) != !strcmp(av[0], "--list-dirs") ||
	    (fl & CTL_DIRS && (fl != (CTL_DIRS | CTL_CREATE) || ac > 3)))
		abort();
	for (i = 1; fl & CTL_DIRS && i < ac; i++)
		if (kind[i] == CK_TEXT ? (av[i][0] != '/' &&
		                          strcmp(av[i], "~") &&
		                          strncmp(av[i], "~/", 2)) ||
		                         !text_ok(av[i], 4096)
		    : strcmp(av[i], "--json"))
			abort();
	/* #969: --tail, a name and one id behind --shell or --agent */
	if (!!(fl & CTL_TAIL) != !strcmp(av[0], "--tail") ||
	    (fl & CTL_TAIL && (fl != CTL_TAIL || ac != 5 ||
	                       kind[1] != CK_NAME)))
		abort();
	if (fl & CTL_TAIL)
	{
		i = 2 + !strcmp(av[2], "--json");
		if ((strcmp(av[i], "--shell") && strcmp(av[i], "--agent")) ||
		    kind[i + 1] != CK_TEXT || !av[i + 1][0] ||
		    av[i + 1][0] == '-' || strlen(av[i + 1]) > 63 ||
		    strpbrk(av[i + 1], "/: ") ||
		    strcmp(av[i == 2 ? 4 : 2], "--json"))
			abort();
	}
	/* #967: --put-file, one name of a file and --json, never a host */
	if (!!(fl & CTL_PUT) != !strcmp(av[0], "--put-file") ||
	    (fl & CTL_PUT && (fl != (CTL_PUT | CTL_STDIN | CTL_LONG) || ac != 3)))
		abort();
	if (fl & CTL_PUT)
	{
		i = 1 + !strcmp(av[1], "--json");
		if (kind[i] != CK_TEXT || strcmp(av[3 - i], "--json") ||
		    !av[i][0] || av[i][0] == '-' || strlen(av[i]) > 255 ||
		    strchr(av[i], '/') || !strcmp(av[i], ".") ||
		    !strcmp(av[i], "..") || !text_ok(av[i], 255))
			abort();
	}
	/* #979: --tell, a name, an id, a kind, "-" and --json, each once: no
	** word that could be the text */
	if (!!(fl & CTL_TELL) != !strcmp(av[0], "--tell") ||
	    (fl & CTL_TELL && (fl != (CTL_TELL | CTL_STDIN) || ac != 8 ||
	                       kind[1] != CK_NAME)))
		abort();
	for (i = 2; fl & CTL_TELL && i < ac; i++)
		if (!strcmp(av[i], "--id") || !strcmp(av[i], "--kind"))
		{
			if (kind[++i] != CK_VALUE || !xray_qid_ok(av[i]))
				abort();
		}
		else if (strcmp(av[i], "-") && strcmp(av[i], "--json"))
			abort();
	/* #981: --interrupt, a name and --json, nothing else */
	if (!!(fl & CTL_INTERRUPT) != !strcmp(av[0], "--interrupt") ||
	    (fl & CTL_INTERRUPT &&
	     (fl != CTL_INTERRUPT || ac != 3 || kind[1] != CK_NAME ||
	      strcmp(av[2], "--json"))))
		abort();
	/* #1000: --block, no word that could be params; act has its own op, new
	** is behind the create gate, wait has its short timeout */
	if (!!(fl & CTL_BLOCK) != !strcmp(av[0], "--block") ||
	    (fl & CTL_BLOCK_ACT && !(fl & CTL_BLOCK)))
		abort();
	if (fl & CTL_BLOCK)
	{
		int in = 0, tmo = 0, two = !strcmp(av[1], "call") ||
		                           !strcmp(av[1], "act");
		long long v;

		if (!!(fl & CTL_BLOCK_ACT) != !strcmp(av[1], "act") ||
		    !!(fl & CTL_CREATE) != !strcmp(av[1], "new") ||
		    !!(fl & CTL_LONG) != two || ac < 2 + two ||
		    (fl & ~(CTL_BLOCK | CTL_BLOCK_ACT | CTL_CREATE | CTL_LONG |
		            CTL_STDIN)) ||
		    (strcmp(av[1], "list") && (ac < 3 || strlen(av[2]) > 48 ||
		                               strpbrk(av[2], ":/. {\n"))) ||
		    (two && (strlen(av[3]) > 64 || av[3][0] < 'a' ||
		             av[3][0] > 'z' || strpbrk(av[3], ":/ {\n"))))
			abort();
		for (i = 2; i < ac; i++)
			if (kind[i] == CK_FLAG && !strcmp(av[i], "-"))
				in++;
			else if (kind[i] == CK_FLAG &&
			         !strcmp(av[i], "--timeout"))
				tmo = ctl_num(av[i + 1], 1, two ? 600 : 45, &v);
			else if (kind[i] == CK_FLAG && strncmp(av[i], "--", 2))
				abort();
			else if (kind[i] != CK_FLAG && !text_ok(av[i], 255))
				abort();
		if (in != !!(fl & CTL_STDIN) ||
		    (!strcmp(av[1], "wait") && !tmo))
			abort();
	}
	/* #975: a group's verbs, no session in them, --json last */
	if (!!(fl & CTL_GROUPS) != (!strcmp(av[0], "--group-rename") ||
	                            !strcmp(av[0], "--group-edit")) ||
	    (fl & CTL_GROUPS && (fl != CTL_GROUPS || ac < 4 || ac > 5 ||
	                         strcmp(av[ac - 1], "--json"))))
		abort();
	for (i = 1; fl & CTL_GROUPS && i < ac - 1; i++)
	{
		int name = i == 1 || !strcmp(av[0], "--group-rename");

		if ((kind[i] == CK_FLAG) != (i == 2 && !name) ||
		    (kind[i] != CK_FLAG && kind[i] != CK_TEXT) ||
		    !text_ok(av[i], name ? 32 : 512) ||
		    (name && (!av[i][0] || av[i][0] == '-' ||
		              strlen(av[i]) > 32 || strchr(av[i], '='))) ||
		    strlen(av[i]) > 512)
			abort();
	}
	for (i = 1; i < ac; i++)
	{
		const char *a = av[i];

		if (kind[i] < CK_FLAG || kind[i] > CK_TEXT ||
		    (kind[i] == CK_NAME && !name_ok(a)))
			abort();
		if (kind[i] != CK_TEXT &&
		    (!strcmp(a, "--config") || !strcmp(a, "serve") ||
		     !strcmp(a, "-h") || !strcmp(a, "--help") || !strcmp(a, "-f") ||
		     (!strcmp(a, "--all") && strcmp(av[0], "--forget"))))
			abort();
		/* --revive's --env/--unset are local only (#466) */
		if (kind[i] == CK_FLAG &&
		    (!strcmp(a, "--env") || !strcmp(a, "--unset")))
			abort();
	}
}

int
LLVMFuzzerTestOneInput(const uint8_t *d, size_t n)
{
	struct sb a = {0}, b = {0}, rows = {0};
	struct json_parser jp;
	struct gate g;
	char *text, repo[128], login[64];
	char node[NODE_ID_MAX];
	long long num, uid;
	int tagged;

	parse_whole(d, n, &a);
	parse_pieces(d, n, n ? (size_t)d[0] % 9 + 1 : 1, &b);
	if (a.bad || b.bad || a.n != b.n || (a.n && memcmp(a.p, b.p, a.n)))
		abort();
	free(a.p);
	free(b.p);

	if (!(text = malloc(n + 1)))
		return 0;
	memcpy(text, d, n);
	text[n] = '\0';
	if (rows_wire(text, &rows) == 0)
	{
		if (dch_json_parse(&jp, rows.p) < 0 ||
		    jp.tok[0].kind != JSON_ARRAY)
			abort();
		dch_json_free(&jp);
	}
	free(rows.p);
	/* a node id, when there is one, is plain (ASan checks it fits) */
	if (whois_user(text, &uid, node, login, sizeof login, &tagged) == 0 &&
	    node[strspn(node, NODE_OK)])
		abort();
	if (status_self(text, &uid, node, &tagged) == 0 &&
	    node[strspn(node, NODE_OK)])
		abort();
	memset(&g, 0, sizeof g);
	g.self_uid = n ? d[0] : -1;
	if (n > 2 && d[2] & 1)
		snprintf(g.self_node, sizeof g.self_node, "n%uCNTRL",
		         (unsigned)d[2]);
	g.allow[g.nallow++] = "7";
	g.allow[g.nallow++] = "me@example.com";
	g.whois_optional = n > 1 && d[1] & 1;
	if (serve_gate(&g, 0x64400001u, 0, text, 0) == G_RANGE ||
	    serve_gate(&g, 0x0a000001u, 0, text, 0) != G_RANGE ||
	    serve_gate(&g, 0x64400001u, 1, text, 0) != G_SELF ||
	    serve_gate(&g, 0x64400001u, 0, NULL, 1) != G_NOTNODE)
		abort();
	{
		/* #094: every refusal of a tailnet peer has a code and a
		** message, an accept none; the owner/allow-list split follows
		** the host's taggedness */
		const char *m = NULL, *code;
		int v = serve_gate(&g, 0x64400001u, 0, text, 0);

		code = gate_code(v, &m);
		if ((v > G_RANGE) != (code != NULL) || (code && !m) ||
		    gate_code(G_RANGE, &m) ||
		    (v == G_OWNER && g.self_uid < 0) ||
		    (v == G_NOTALLOWED && g.self_uid >= 0) ||
		    /* #095: busy is the parent's limits, never a verdict */
		    v == G_BUSY || !gate_code(G_BUSY, &m) ||
		    strcmp(gate_code(G_BUSY, &m), "busy"))
			abort();
	}
	{
		/* logsafe leaves no byte a terminal acts on */
		char out[512];
		const unsigned char *q;
		unsigned cp;
		int k;

		logsafe(out, sizeof out, text);
		for (q = (const unsigned char *)out; *q; q += k)
			if (!(k = utf8_at(q, &cp)) || cp_ctl(cp))
				abort();
		/* a name that passes name_ok is logged as it is */
		if (name_ok(text) && strcmp(out, text))
			abort();
	}
	{
		/* #970: a cleaned text is never longer, holds no control byte
		** but LF and tab and no C1, raw or as UTF-8, and cleaning it
		** again changes nothing */
		char *t = strdup(text), *u;
		const unsigned char *q = (const unsigned char *)t;
		size_t l = t ? say_clean(t) : 0;
		unsigned cp;
		int k;

		if (!t || l > strlen(text) || l != strlen(t))
			abort();
		for (; *q; q += k ? k : 1)
			if ((*q < 0x20 && *q != '\n' && *q != '\t') ||
			    *q == 0x7f || (*q == 0xc2 && q[1] >= 0x80 &&
			                   q[1] <= 0x9f) ||
			    (!(k = utf8_at(q, &cp)) && *q >= 0x80 && *q <= 0x9f))
				abort();
		if (!(u = strdup(t)) || say_clean(u) != l || strcmp(u, t))
			abort();
		free(u);
		free(t);
	}
	if (gh_pull(text, repo, sizeof repo, &num) == 0 &&
	    (num < 0 || num > 999999999 || strlen(repo) > 100))
		abort();
	if (name_ok(text) && (text[0] == '-' || strchr(text, '/')))
		abort();
	if (n <= RF_CTRL_MAX && rq_json(&jp, rq_text, d, n) == 0)
	{
		/* an attach request (0x01) as on_attach reads it: the size and
		** #101's optional scrollback always land in range */
		int cols, rows, sb = rq_scrollback(&jp);

		rq_size(&jp, &cols, &rows);
		dch_json_free(&jp);
		if (cols < 1 || cols > 1000 || rows < 1 || rows > 1000 ||
		    sb < 0 || sb > DCH_SCROLLBACK_MAX)
			abort();
	}
	if (n <= RF_CTRL_MAX)
	{
		/* #114: a 0x30 as on_ctl reads it; ctl_check agrees on argv */
		static unsigned char kind[CTL_ARGV_MAX];
		char **av, cwd[PATH_MAX], why[200];
		long long nin;
		int ac, fl = ctl_request(d, n, &av, &ac, cwd, &nin, why,
		                         sizeof why);

		if (fl < 0 ? av != NULL || !why[0]
		           : !av || (cwd[0] && cwd[0] != '/') ||
		             ctl_check(ac, av, nin, kind, why, sizeof why) != fl ||
		             (fl & CTL_STDIN ? nin < 1 || nin > (long long)
		                               (fl & CTL_PUT ? PUT_MAX : fl &
		                                CTL_TELL ? TELL_MAX + 1 : SAY_IN_MAX)
		                             : nin != CTL_IN_NONE))
			abort();
		if (fl >= 0 && fl & CTL_GROUPS)
			abort();	/* #975: serve never runs these */
		if (fl >= 0)
			ctl_inv(ac, av, kind, fl);
		/* #157: an --xray --ref that serve runs has 3.1's text */
		for (int i = 2; fl >= 0 && !strcmp(av[0], "--xray") && i + 1 < ac;
		     i++)
		{
			struct xr_span sp;

			if (kind[i] == CK_FLAG && !strcmp(av[i], "--ref") &&
			    (!xr_ref_ok(av[i + 1]) ||
			     !xr_ref_parse(av[i + 1], NULL, &sp)))
				abort();
		}
		if (fl >= 0)
			secret_inv(ac, av, kind);
		free(av);
	}
	text_rt(d, n < 512 ? n : 512);
	{
		/* the input's lines as an argv */
		unsigned char kind[64];
		char *v[64], *c = strdup(text), *q = c, why[200];
		int ac = 0, fl;

		while (q && ac < 64)
		{
			v[ac++] = q;
			if ((q = strchr(q, '\n')))
				*q++ = '\0';
		}
		fl = c ? ctl_check(ac, v, CTL_IN_LATER, kind, why, sizeof why)
		       : -1;
		if (c && fl < 0 && !why[0])
			abort();
		if (c)
			ctl_inv(ac, v, kind, fl);
		free(c);
	}
	{
		/* #118: the frames as on_frame and ctl_tick take them */
		struct rf_state st = {0, 0};
		struct rf_frame f;
		size_t off = 0, used;
		pid_t ctl = 0;		/* a stand-in: never signalled */
		const char *why = NULL;
		int r, a, ac, runs = 0, ends = 0, lg = n ? d[0] % 3 : 0;
		char cwd[PATH_MAX], w[200], **av;
		struct conn k;		/* the ctl's stdin (#962): never written */
		size_t most = 0, was, skip;	/* its N */
		long long nin;

		memset(&k, 0, sizeof k);
		k.ctl_in = -1;

		while ((r = rf_parse(&st, d + off, n - off, (size_t)-1, &f,
		                     &used)) != RF_NEED && r != RF_CLOSE)
		{
			off += used;
			if (r == RF_CHUNK && f.end && ctl > 0 &&
			    (f.type == 0x33 || (f.type == 0x3f && !why)))
			{
				if (f.type == 0x3f)
					why = "timeout";	/* ctl_cut */
				else
				{
					ctl = -1;	/* reaped: its one 0x33 */
					ends++;
				}
				continue;
			}
			if (r == RF_FRAME && f.type == RF_STDIN)
			{
				/* never over N held, none for a verb without
				** stdin; refused only past N; dropped once cut */
				was = k.in_need;
				skip = k.in_skip;
				k.ctl = ctl;
				k.ctl_why = why;
				if (ctl_take(&k, f.data, f.len) < 0)
				{
					if (f.len <= was || f.len <= skip ||
					    ctl <= 0 || why)
						abort();
					why = "input";
					ctl_in_end(&k);
					continue;
				}
				if (in_held(&k) + k.in_need != (ctl > 0 && !why
				    ? most : in_held(&k) + was))
					abort();
				continue;
			}
			if (r != RF_FRAME || (f.type != 0x30 && f.type != 0x34))
				continue;
			a = ctl_action(f.type, ctl, why);
			if ((f.type == 0x30) != (a == CA_RUN || a == CA_BUSY) ||
			    (a == CA_RUN && ctl > 0) ||
			    ((a == CA_BUSY || a == CA_CANCEL) && ctl <= 0) ||
			    (a == CA_CANCEL && why) ||
			    (f.type == 0x34 && ctl > 0 && !why && a != CA_CANCEL))
				abort();
			if (a == CA_CANCEL)
				why = "cancel";
			else if (a == CA_BUSY && k.in_need)
			{
				if (!why)
					why = "input";
				ctl_in_end(&k);
			}
			else if (a == CA_BUSY)
				k.in_skip = busy_in(f.data, f.len);
			else if (a == CA_RUN)
			{
				if (ctl_request(f.data, f.len, &av, &ac, cwd, &nin, w,
				                sizeof w) < 0 || !av)
					break;	/* refused: the 0x13, the FIN */
				free(av);
				ctl_in_end(&k);
				k.in_need = most = nin > 0 ? (size_t)nin : 0;
				ctl = ++runs;
				why = NULL;
			}
			if (why && (ctl_grace(lg, why, 1) != (lg == 2
			            ? CTL_LONG_MS : CTL_GRACE_MS) ||
			            ctl_grace(lg, why, 0) != (lg == 2 || (lg &&
			            (!strcmp(why, "cancel") || !strcmp(why, "closed")))
			            ? CTL_LONG_MS : CTL_GRACE_MS) ||
			            ctl_grace(lg, "closed", 0) != (lg ? CTL_LONG_MS
			            : CTL_GRACE_MS) ||
			            ctl_grace(lg, "cap", 0) != (lg == 2 ? CTL_LONG_MS
			            : CTL_GRACE_MS)))
				abort();
		}
		ctl_in_end(&k);
		if (runs != ends + (ctl > 0))
			abort();
	}
	cut_scalars(text, 3);
	free(text);
	return 0;
}
