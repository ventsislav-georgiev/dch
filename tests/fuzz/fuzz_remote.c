/* libFuzzer target: the dch client for remote hosts' pure parts (#087).
** The first byte picks a parser, the rest is its input: the --hosts list,
** `tailscale status --json` (discovery's peer filter), a 0x18 hello, a 0x11
** list or the cache, attach.c's packet stream (as frames, which must parse
** back as a client's), a server's frame stream into the probe and into the
** relay (each cut into reads of a size the input picks; #231's alt_scan on
** what the relay holds), and logsafe at a
** small cap; #114's ctl stream (ctl_in) and a hello's ops (hello_op,
** #118's ctl-cancel too); #115's history: a host's --history --json reply,
** the history cache, and a history probe's hello and ctl frames; #158's
** --requests: a stdin line (rq_parse, then rq_check's request forms), a
** host's output and a hello wrapped as NDJSON; #103's --ls-json --follow:
** the server frames of case 5 again as a host's 0x2e stream (fh_frames). Every peer
** string, once escaped, must hold no
** control byte: C0, DEL, C1 or a bidi control. Linked with the rest of dch
** minus remote.o, and dch.c built with -Dmain=dch_main. */
#include "../../remote.c"

int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n);

#define NOW 1700000000LL	/* the cache's "now" */

/* Valid UTF-8 (logsafe writes any other byte as \xNN) holding nothing a
** terminal acts on: C0, DEL, C1 (U+0080-009F), the bidi embeddings,
** overrides and isolates (U+202A-202E, U+2066-2069), the bidi marks
** (U+200E, U+200F, U+061C) and U+2028/U+2029 (#167). The ranges are
** spelled out here, not cp_ctl's, so a regression there shows. */
static void
inert(const char *s)
{
	const unsigned char *u = (const unsigned char *)s;
	unsigned cp;
	int k;

	for (; *u; u += k)
		if (!(k = utf8_at(u, &cp)) || cp < 0x20 ||
		    (cp >= 0x7f && cp < 0xa0) || (cp >= 0x202a && cp <= 0x202e) ||
		    (cp >= 0x2066 && cp <= 0x2069) || cp == 0x200e ||
		    cp == 0x200f || cp == 0x061c || cp == 0x2028 || cp == 0x2029)
			abort();
}

static void
printable(const char *s)
{
	char e[2048];

	dch_remote_esc(e, sizeof e, s);
	inert(e);
}

/* BackendState is "Running", as JSON: a raw-text search misses an escaped
** letter ("Runn\u0069ng") that peers_from rightly decodes. */
static int
running(const char *js)
{
	struct json_parser jp;
	char bs[32];
	int r = dch_json_parse(&jp, js) == 0 && jp.ntok > 0 &&
	        jp.tok[0].kind == JSON_OBJECT &&
	        jstr(&jp, 0, "BackendState", bs, sizeof bs) == 1 &&
	        !strcmp(bs, "Running");

	dch_json_free(&jp);
	return r;
}

static void
label_ok(const char *l, size_t cap, const char *extra)
{
	if (!l[0] || strlen(l) >= cap || !plain(l, strlen(l), extra))
		abort();
}

/* A remote history record (#115): every field inert once escaped, json an
** object that parses back with no "host" or "stale" key of its own, still
** strict and with no key read twice (#167), and nothing raw a terminal
** acts on; a cached one's host a plain label that
** answered in (0, now + 60]. */
static void
hrec_ok(const struct dch_rrec *r, int cached)
{
	struct json_parser jp;
	int ok;

	if (!r->name[0] || !r->file[0] || !r->host[0] || !r->json ||
	    r->when < 0 || r->when >= 0x7fffffffL || (r->pinned & ~1) ||
	    r->stale)
		abort();
	printable(r->name);
	printable(r->file);
	printable(r->alias);
	printable(r->aname);
	printable(r->end);
	printable(r->cwd);
	printable(r->argv);
	printable(r->sid);
	inert(r->json);
	ok = dch_json_parse(&jp, r->json) == 0 && jp.ntok > 0 &&
	     jp.tok[0].kind == JSON_OBJECT &&
	     dch_json_field(&jp, 0, "host") == -1 &&
	     dch_json_field(&jp, 0, "stale") == -1 &&
	     hist_strict(&jp, 0) && !hist_dup(&jp, 0);	/* #167 */
	dch_json_free(&jp);
	if (!ok || (cached && (!plain(r->host, strlen(r->host), "-._") ||
	                       r->at <= 0 || r->at > NOW + 60)) ||
	    (!cached && (strcmp(r->host, "h") || r->at != NOW)))
		abort();
}

int
LLVMFuzzerTestOneInput(const uint8_t *d, size_t n)
{
	struct rhost hv[RM_HOSTS];
	char *t, bad[400], proto[32];
	int k, i, j;

	if (n < 1 || !(t = malloc(n)))
		return 0;
	memcpy(t, d + 1, n - 1);
	t[n - 1] = '\0';
	switch (d[0] % 11)
	{
	case 0:		/* --hosts */
		k = hosts_parse(t, hv, RM_HOSTS, bad, sizeof bad);
		if (k < 0)
			printable(bad);
		for (i = 0; i < k; i++)
		{
			label_ok(hv[i].label, DCH_RHOST_MAX, "-._");
			label_ok(hv[i].addr, sizeof hv[i].addr, "-.");
			if (!hv[i].port)
				abort();
			for (j = 0; j < i; j++)
				if (!strcasecmp(hv[i].label, hv[j].label))
					abort();
		}
		break;
	case 1:		/* discovery */
	{
		long long me;

		k = peers_from(t, hv, RM_HOSTS, &me);
		for (i = 0; i < k; i++)
		{
			label_ok(hv[i].label, DCH_RHOST_MAX, "-");
			if (!ip_cgnat4(hv[i].addr) || hv[i].port != RM_PORT ||
			    !hv[i].found || me < 0 || !running(t))
				abort();
		}
		break;
	}
	case 2:		/* 0x18 */
		k = hello_major(t, proto, sizeof proto);
		if (k < -1 || strlen(proto) >= sizeof proto)
			abort();
		break;
	case 3:		/* 0x11, and the cache */
	{
		struct rlist l = {0};

		(void)rows_doc(t, "h", 1, &l);
		k = l.n;
		(void)rows_doc(t, NULL, NOW, &l);
		for (i = 0; i < l.n; i++)
		{
			struct dch_rrow *r = &l.v[i];

			if (!r->name[0] || !r->host[0] ||
			    (r->state[0] && strcmp(r->state, "working") &&
			     strcmp(r->state, "idle") && strcmp(r->state, "blocked") &&
			     strcmp(r->state, "done")))
				abort();
			printable(r->name);
			printable(r->alias);
			if (r->more)	/* printed and cached as it is */
				inert(r->more);
			/* the picker prints a cached host raw: a plain label,
			** answered in (0, now + 60], so the TTL sums cannot
			** overflow (UBSan) */
			if (i >= k && (!plain(r->host, strlen(r->host), "-._") ||
			               r->at <= 0 || r->at > NOW + 60 ||
			               (r->at < NOW - RM_TTL_S) !=
			               (NOW - r->at > RM_TTL_S)))
				abort();
		}
		rl_free(&l);
		break;
	}
	case 4:		/* attach.c's packets as frames */
	{
		struct sb out = {0};
		struct packet pk;
		struct rf_state rs = {0, 0, 0};
		struct rf_frame f;
		size_t off = 0, used = 0;
		int redraws = 0, r;

		while (pkt_next(d + 1 + off, n - 1 - off, &pk, &used) > 0)
		{
			if (!used || used > n - 1 - off)
				abort();
			pkt_frames(&pk, &redraws, &out);
			off += used;
		}
		for (off = 0; !out.bad && off < out.n; off += used)
		{
			r = rf_parse(&rs, (const unsigned char *)out.p + off,
			             out.n - off, (size_t)-1, &f, &used);
			if (r == RF_CLOSE || r == RF_NEED || !used)
				abort();	/* what we send, whole and in bounds */
		}
		free(out.p);
		break;
	}
	case 5:		/* a server's frames into a probe, in reads of c */
	{
		struct probe *p = calloc(1, sizeof *p);
		size_t c = n > 1 ? (size_t)d[1] % 64 + 1 : 1, off;

		if (!p)
			break;
		p->fd = -1;
		p->st = PR_WAIT;
		p->keep = n > 1 && d[1] & 0x80;
		p->rs.from_server = 1;
		for (off = 2; off < n && p->st == PR_WAIT; off += c)
			pr_feed(p, d + off, n - off < c ? n - off : c);
		inert(p->why);
		if (p->st == PR_OK && !p->list)
			abort();
		if (p->st == PR_REFUSED && (!p->why[0] || p->fd >= 0))
			abort();	/* a refusal says why, and is closed */
		{
			/* #095: "busy" is transient, a failure (1), never a
			** refusal; "taken" its own class (#102); any other
			** code a refusal */
			static const char busy[] = "{\"code\":\"busy\","
			    "\"message\":\"m\"}", other[] = "{\"code\":"
			    "\"busyx\",\"message\":\"m\"}", taken[] =
			    "{\"code\":\"taken\",\"message\":\"m\"}";
			char m[64];

			if (err_text((const unsigned char *)busy,
			             sizeof busy - 1, m, sizeof m) != 1 ||
			    err_text((const unsigned char *)other,
			             sizeof other - 1, m, sizeof m) !=
			    DCH_EXIT_REFUSED ||
			    err_text((const unsigned char *)taken,
			             sizeof taken - 1, m, sizeof m) !=
			    DCH_EXIT_TAKEN)
				abort();
		}
		if (p->in.n > n)
			abort();	/* what is held came from the input */
		probes_free(p, 1);
		{
			/* #103: the same bytes as a host's 0x2e stream */
			struct fhost *h = calloc(1, sizeof *h);

			if (!h)
				break;
			h->p.fd = -1;
			h->live = 1;
			h->p.rs.from_server = 1;
			copy_str(h->p.h.label, sizeof h->p.h.label, "h");
			for (off = 2; off < n && h->live; off += c)
			{
				sb_add(&h->p.in, d + off, n - off < c ? n - off : c);
				(void)fh_frames(h, 0, 1000);
			}
			inert(h->p.why);
			if ((!h->live && !h->p.why[0]) || h->p.in.n > n ||
			    h->rows.n > RM_ROWS)
				abort();	/* an end says why; bounded */
			for (i = 0; i < h->rows.n; i++)
			{
				if (!h->rows.v[i].name[0] ||
				    strcmp(h->rows.v[i].host, "h"))
					abort();
				printable(h->rows.v[i].name);
				printable(h->rows.v[i].alias);
				printable(h->rows.v[i].cwd);
			}
			fh_close(h);
			rl_free(&h->rows);
			free(h);
		}
		break;
	}
	case 6:		/* the relay's server side, in reads of c */
	{
		struct rf_state rs = { 0, 0, 1 };
		struct sb tin = {0}, to_sp = {0};
		size_t c = n > 1 ? (size_t)d[1] % 64 + 1 : 1, off;
		char msg[400] = "";
		int exited = 0, r = 0, code = 1, st = 0, alt = 0;

		for (off = 2; off < n && r == 0; off += c)
		{
			size_t n0 = to_sp.n, at;

			sb_add(&tin, d + off, n - off < c ? n - off : c);
			r = relay_in(&rs, &tin, &to_sp, &exited, &code, msg,
			             sizeof msg);
			/* #231: a re-arm's start is a mode set, whole in
			** what the relay holds, its ESC[?1049h after it */
			at = alt_scan(&to_sp, n0, &st, &alt);
			if (st < 0 || st > 7 || (alt & ~1) ||
			    (at != (size_t)-1 && (to_sp.n < at + 8 ||
			                          memcmp(to_sp.p + at, "\033[?",
			                                 3))))
				abort();
		}
		inert(msg);
		if (code != 1 && code != DCH_EXIT_REFUSED && code != DCH_EXIT_TAKEN)
			abort();	/* only dch -a's documented codes (#102) */
		{
			/* #217: a 0x12 says a detach only by "why":"detach" */
			static const char det[] = "{\"code\":0,\"why\":\"detach\"}",
			    end[] = "{\"code\":0,\"why\":\"detached\"}";

			if (exited < 0 || exited > 2 ||
			    end_detach((const unsigned char *)det,
			               sizeof det - 1) != 1 ||
			    end_detach((const unsigned char *)end,
			               sizeof end - 1) != 0)
				abort();
		}
		if (tin.n >= RF_HDR + RF_LIST_MAX && r == 0)
			abort();	/* a held frame past its cap closes */
		free(tin.p);
		free(to_sp.p);
		break;
	}
	case 8:		/* #114: a ctl's frames, in reads of c; a hello's ops;
			** a host's --xray --json bytes through ctl_esc */
	{
		struct rf_state rs = { 0, 0, 1 };
		struct sb tin = {0}, out = {0}, err = {0}, e = {0};
		struct json_parser jp;
		size_t c = n > 1 ? (size_t)d[1] % 64 + 1 : 1, off, got = 0;
		char msg[400] = "", why[100] = "";
		int r = 0, xit = 1, code = 1, split = n > 1 && d[1] & 0x40;

		for (off = 2; off < n && (r == 0 || r == 2); off += c)
		{
			size_t k = n - off < c ? n - off : c;

			sb_add(&tin, d + off, k);
			got += k;
			/* split (NIT-4): 2 until the other stream's bytes are
			** taken, each call taking some */
			while ((r = ctl_in(&rs, &tin, &out, &err, &xit, why,
			                   sizeof why, msg, sizeof msg, &code,
			                   split)) == 2 && !split)
				abort();
		}
		inert(msg);
		inert(why);
		if (xit < 0 || xit > 255 ||
		    (code != 1 && code != DCH_EXIT_REFUSED &&
		     code != DCH_EXIT_TAKEN) ||
		    out.n + err.n + tin.n > got)
			abort();	/* bytes out came from bytes in */
		if (tin.n >= RF_HDR + RF_CTRL_MAX && r == 0)
			abort();	/* a held frame past its cap closes */
		/* QA 1.55.0 LOW-6: escaped, a host's bytes hold nothing a
		** terminal acts on but newlines and tabs, and JSON text stays
		** JSON, a raw CR (JSON space) too (QA 1.56.0 NIT-R-A) */
		ctl_esc(&e, out.p ? out.p : "", out.n);
		ctl_esc(&e, err.p ? err.p : "", err.n);
		ctl_esc(&e, t, strlen(t));
		if (e.bad)
			abort();
		k = dch_json_parse(&jp, t) == 0;
		dch_json_free(&jp);
		if (k)
		{
			struct sb j = {0};

			ctl_esc(&j, t, strlen(t));
			if (dch_json_parse(&jp, j.p ? j.p : "") != 0)
				abort();
			dch_json_free(&jp);
			free(j.p);
		}
		for (off = 0; off < e.n; off++)
			if (e.p[off] == '\n' || e.p[off] == '\t')
				e.p[off] = ' ';
		inert(e.p ? e.p : "");
		free(e.p);
		free(tin.p);
		free(out.p);
		free(err.p);
		(void)hello_op(t, "ctl");
		(void)hello_op(t, "ctl-cancel");	/* #118 */
		break;
	}
	case 9:		/* #115: --history --json, the cache; a history probe */
	{
		struct hlist l = {0};
		struct probe *p;
		size_t c = n > 1 ? (size_t)d[1] % 64 + 1 : 1, off;
		int sv[2];

		/* the document after d[1], as the seeds have it (#167) */
		(void)hist_doc(n > 1 ? t + 1 : t, "h", NOW, &l);
		k = l.n;
		(void)hist_cdoc(n > 1 ? t + 1 : t, NOW, &l);
		if (k > RM_HRECS)
			abort();
		for (i = 0; i < l.n; i++)
			hrec_ok(&l.v[i], i >= k);
		dch_remote_hfree(l.v, l.n);
		/* the frames after the hello: ctl_in's, into hout */
		if (!(p = calloc(1, sizeof *p)) ||
		    socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0)
		{
			free(p);
			break;
		}
		p->fd = sv[0];
		p->st = PR_WAIT;
		p->hist = 1;
		p->rs.from_server = 1;
		for (off = 2; off < n && p->st == PR_WAIT; off += c)
			pr_feed(p, d + off, n - off < c ? n - off : c);
		inert(p->why);
		if ((p->st == PR_OK && (!p->hello || p->hout.n > RM_HIST_MAX)) ||
		    (p->st == PR_REFUSED && !p->why[0]) ||
		    (p->st != PR_WAIT && p->fd >= 0))
			abort();	/* OK only after a hello, closed once done */
		if (p->st == PR_OK && p->hout.p)
		{
			struct hlist h = {0};

			(void)hist_doc(p->hout.p, "h", NOW, &h);
			for (i = 0; i < h.n; i++)
				hrec_ok(&h.v[i], 0);
			dch_remote_hfree(h.v, h.n);
		}
		close(sv[1]);
		probes_free(p, 1);
		break;
	}
	case 10:	/* #158: a --requests line; a host's lines wrapped */
	{
		static const char *const never[] = { "--follow", "--requests",
		                                     "--all", NULL };
		struct sb o = {0}, b = {0};
		long long req;
		char **av, msg[400];
		int ac, kind = rq_parse(t, &req, &av, &ac), ok;

		if (kind != RQ_BAD && kind != RQ_REQ && kind != RQ_CANCEL)
			abort();
		if ((kind != RQ_BAD && (req < 1 || req > 0x7fffffff)) ||
		    (kind != RQ_REQ && (av || ac)) || (ac && !av) || ac < 0)
			abort();
		if (kind == RQ_REQ)
		{
			char x[] = "x";

			msg[0] = '\0';
			ok = rq_check(x, ac, av, msg, sizeof msg) == 0;
			/* refused: dch's own stderr line; else --json is
			** there and nothing that streams or is client-only */
			if (!ok && strncmp(msg, "dch: ", 5))
				abort();
			for (i = 0, j = 0; ok && i < ac; i++)
			{
				j |= !strcmp(av[i], "--json");
				for (k = 0; never[k]; k++)
					if (!strcmp(av[i], never[k]) &&
					    (i == 0 || (strcmp(av[i - 1], "--ref") &&
					                strcmp(av[i - 1], "--chapter"))))
						abort();
			}
			if (ok && !j)
				abort();
		}
		free(av);
		/* t as a host's stdout, then stderr, then a hello: each line
		** out is one JSON object of req's, whatever the host sent, and
		** parses at its depth (a host object 1024 deep, wrapped) */
		for (k = 0; k < 2; k++)
		{
			sb_add(&b, t, n - 1);
			if (rq_wrap(&o, 7, k, &b, 1) < 0)
				abort();	/* a line under the bound always goes */
		}
		rq_ready(&o, t);
		if (b.n || o.bad)
			abort();
		for (i = 0; o.p && o.p[i];)
		{
			struct json_parser jp;
			char *nl = strchr(o.p + i, '\n');
			long long v = 0;

			if (!nl)
				abort();	/* every line ends */
			*nl = '\0';
			inert(o.p + i);	/* no raw control a host sent */
			if (dch_json_parse(&jp, o.p + i) != 0 || jp.ntok < 1 ||
			    jp.tok[0].kind != JSON_OBJECT ||
			    (jint(&jp, 0, "req", &v) != 1 &&
			     dch_json_field(&jp, 0, "ready") < 0) ||
			    (dch_json_field(&jp, 0, "req") >= 0 && v != 7))
				abort();
			dch_json_free(&jp);
			i = (int)(nl - o.p) + 1;
		}
		free(o.p);
		free(b.p);
		break;
	}
	case 7:		/* logsafe cut short */
	{
		char out[16];
		size_t cap = n > 1 ? (size_t)d[1] % sizeof out + 1 : 1;

		memset(out, 'Z', sizeof out);
		logsafe(out, cap, n > 2 ? t + 1 : "");
		if (strlen(out) >= cap || (cap < sizeof out && out[cap] != 'Z'))
			abort();
		inert(out);
		break;
	}
	}
	free(t);
	return 0;
}
