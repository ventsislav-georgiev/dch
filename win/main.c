/*
** dch.exe (#077): the dch client for remote hosts on Windows. It lists the
** sessions of the user's other machines and attaches to one; it hosts none,
** so every row, every attach and every control verb (#114) is remote, and
** -ls implies --remote. The
** hosts, discovery, the probes and the attach's checks are remote.c's, as
** on POSIX. dch alone is the picker (#090), picker.c's, on the console.
*/
#include "win/win.h"
#include "picker.h"
#include "rframe.h"

#include <shellapi.h>

static void
usage(FILE *f)
{
	fprintf(f,
	    "dch " DCH_VERSION " - the Windows client: sessions on your other "
	    "hosts\n"
	    "Usage:\n"
	    "  dch              the picker: the remote sessions; Enter attaches\n"
	    "  dch -ls, --ls    list the remote sessions, host:name (--remote is\n"
	    "                   implied: this machine hosts none)\n"
	    "  dch -lj          host:name<TAB>alias<TAB>0 per line\n"
	    "  dch --ls-json    a JSON array, each row with a \"host\"\n"
	    "  dch -a host:name attach to a session on a remote host\n"
	    "  dch --host <h> -a <name>  attach to <name> on host h\n"
	    "  dch --hosts <h1,h2,...>   the remote hosts, [label=]host[:port],\n"
	    "                   instead of your online tailnet peers\n"
	    "  dch [--host <h>] [--cwd <dir>] <verb> host:name ...  a control verb\n"
	    "                   run on that host (dch serve 1.41+): --read,\n"
	    "                   --send, --run, --keys, --follow, --status, -k, -m,\n"
	    "                   -d, --spawn, --history, --revive, --pin, --unpin,\n"
	    "                   --forget, --stop, --say, --xray with --json,\n"
	    "                   --restart --include-agents, --group-set,\n"
	    "                   --stop-shell, --view-agent, --read-file, --tail\n"
	    "                   with --json (dch -h on the host)\n"
	    "  dch --spawn host:name --say-stdin --json <cmd> < text  start a session\n"
	    "                   and type a first prompt (dch serve 1.308.0+)\n"
	    "  dch --say host:name --say-stdin --json < text  --say, its text from\n"
	    "                   stdin and in no argv (dch serve 1.320.0+)\n"
	    "  dch --revive host:name ... [--model <m>] [--effort <e>] --json\n"
	    "                   (dch serve 1.320.0+)\n"
	    "  dch --put-file <host> <name> --json < file  a file into a new\n"
	    "                   private folder there, its path back (1.310.0+)\n"
	    "  dch --host <h> --list-dirs [<path>] --json  the folders in one folder\n"
	    "                   there (dch serve 1.317.0+ --allow-create)\n"
	    "  dch --tell host:name --id <id> --kind <kind> - --json < text  a text\n"
	    "                   into a live Claude's own inbox (1.315.0+)\n"
	    "  dch --interrupt host:name --json  one Escape to a working Claude,\n"
	    "                   never into an open prompt (1.316.0+)\n"
	    "  dch --block describe|call|act|wait|close <h>:<id> ...  a block there,\n"
	    "                   and with --host <h> before it list and new (1.321.0+)\n"
	    "  dch --host <h> --group-rename <old> <new> --json\n"
	    "  dch --host <h> --group-edit <name> --add|--delete|--pattern <re>|\n"
	    "                   --color <#rrggbb|none> --json  change a group of the\n"
	    "                   Prosper on host h (no dch serve has it)\n"
	    "  dch --host <h> --ls-json  what --ls-json prints on host h (its\n"
	    "                   dch serve 1.227.0+)\n"
	    "  dch -h, --help   this help\n"
	    "  dch -V, --version\n"
	    "Ctrl-\\ detaches; the session lives on. Twice, quickly: back to\n"
	    "  the picker.\n"
	    "Config: %%DCH_CONFIG%%, else %%APPDATA%%\\dch\\config: remote_hosts =\n"
	    "  [label=]host[:port],... (empty: your tailnet peers; off: none).\n"
	    "Env: DCH_NO_REMOTE=1 lists no remote hosts (but --hosts);\n"
	    "  DCH_REMOTE_BOX_MS the listing's time box (default 1000).\n");
}

/* s as a JSON string on stdout. */
static void
put_json_str(const char *s)
{
	size_t cap = strlen(s) * 6 + 3;
	char *q = malloc(cap);

	fputs(q && dch_json_quote(q, cap, s) != (size_t)-1 ? q : "\"\"", stdout);
	free(q);
}

enum { A_NONE, A_LS, A_LJ, A_JSON, A_ATTACH };

/* The remote rows as -ls, -lj or --ls-json print them (dch.c's), every
** name a peer sent escaped, or JSON-quoted. */
static int
list(int action)
{
	struct dch_rrow *rr;
	int n = dch_remote_rows(&rr, 1), k;
	char en[1100], ea[1100];

	if (action == A_JSON)
		putchar('[');
	for (k = 0; k < n; k++)
	{
		dch_remote_esc(en, sizeof en, rr[k].name);
		dch_remote_esc(ea, sizeof ea, rr[k].alias);
		if (action == A_LJ)
			printf("%s:%s\t%s\t0\n", rr[k].host, en, ea);
		else if (action == A_LS && ea[0])
			printf("%s (%s:%s)%s\n", ea, rr[k].host, en,
			       rr[k].stale ? " [stale]" : "");
		else if (action == A_LS)
			printf("%s:%s%s\n", rr[k].host, en,
			       rr[k].stale ? " [stale]" : "");
		else
		{
			printf("%s{\"name\":", k ? "," : "");
			put_json_str(rr[k].name);
			fputs(",\"alias\":", stdout);
			put_json_str(rr[k].alias);
			fputs(",\"host\":", stdout);
			put_json_str(rr[k].host);
			printf(",\"state\":\"%s\",\"stale\":%s%s,\"cwd\":",
			       rr[k].state, rr[k].stale ? "true" : "false",
			       rr[k].more ? rr[k].more : "");
			if (rr[k].cwd[0])
				put_json_str(rr[k].cwd);
			else
				fputs("null", stdout);
			putchar('}');
		}
	}
	if (action == A_JSON)
		puts("]");
	dch_remote_rfree(rr, n);
	return fflush(stdout) ? 1 : 0;
}

/* ---- the picker's host (picker.h): remote rows only, no actions ---- */

void
pk_load(struct pk *p)
{
	struct dch_rrow *rr;
	char sel[PK_TABS][600];
	int n = dch_remote_rows(&rr, 0), k;

	pk_selnames(p, sel);
	free(p->r[0]);
	p->n[0] = 0;
	if ((p->r[0] = calloc((size_t)n + 1, sizeof **p->r)))
		for (k = 0; k < n; k++)
			pk_rrow(&p->r[0][p->n[0]++], &rr[k]);
	dch_remote_rfree(rr, n);
	pk_sort(p, sel);
}

int
pk_do(struct pk *p, int fd, int c, char *out, size_t outsz)
{
	int k = pk_nav(p, c);

	(void)fd;
	if (k)
		return k < 0 ? -1 : 0;
	return (c == '\r' || c == '\n') && p->sel[0] < p->n[0] &&
	       (size_t)snprintf(out, outsz, "%s", p->r[0][p->sel[0]].name)
	       < outsz;
}

void
pk_reap(struct pk *p)
{
	(void)p;
}

/* The picker on the console, as dch -l's: 0 and host:name in out, 1 when
** quit or there is nothing to pick, -1 with no console. */
static int
pick(const char *header, char *out, size_t outsz)
{
	static const char on[] = "\033[?1049h\033[?7l\033[H\033[2J";
	struct pk p;
	int rc = 1, k;

	if (pk_open(&p, 1, 1) == 0)
	{
		if (con_raw() < 0)
		{
			fprintf(stderr, "dch: the picker needs a console "
			        "(dch -ls lists, dch -a host:name attaches)\n");
			rc = -1;
		}
		else
		{
			pk_write(0, on, sizeof on - 1);
			rc = pk_run(&p, 0, header, out, outsz);
			pk_write(0, "\033[0m", 4);
			con_restore();	/* the cursor, wrap, the main screen */
		}
	}
	dch_remote_stop();
	for (k = 0; k < 3; k++)
		free(p.r[k]);
	return rc;
}

/* Attach to host's name, or with none the picker's pick; when the detach
** key's double tap (ATTACH_SWITCH) ends one, the picker again. Quitting it
** leaves that session detached, as on POSIX. */
static int
pick_attach(const char *host, const char *name)
{
	char chosen[1100], left[1200], *c;
	int rc;

	for (;;)
	{
		if (!host)
		{
			if ((rc = pick("", chosen, sizeof chosen)))
				return rc < 0;
			/* pk_rrow's host:name; a host has no ':' */
			if (!(c = strchr(chosen, ':')))
				return 1;
			*c = '\0';
			host = chosen;
			name = c + 1;
		}
		if ((rc = dch_remote_attach(host, name)) != ATTACH_SWITCH)
			return rc;
		/* the picker opens on the session just left (#098) */
		if ((size_t)snprintf(left, sizeof left, "%s:%s", host, name)
		    < sizeof left)
			pk_focus(left);
		host = NULL;
	}
}

static UINT out_cp;

static void
cp_back(void)
{
	SetConsoleOutputCP(out_cp);
}

static char **u_argv;	/* the process's, kept for its life */

/* The command line as UTF-8 (a session name goes on the wire as that),
** NULL-terminated; *argc its count. NULL when it cannot be had. */
static char **
utf8_argv(int *argc)
{
	LPWSTR *w = CommandLineToArgvW(GetCommandLineW(), argc);
	int i, k = 0;

	if (!w || !(u_argv = calloc((size_t)*argc + 1, sizeof *u_argv)))
	{
		LocalFree(w);
		return NULL;
	}
	for (i = 0; i < *argc; i++)
		if ((k = WideCharToMultiByte(CP_UTF8, 0, w[i], -1, NULL, 0, NULL,
		                             NULL)) <= 0 ||
		    !(u_argv[i] = malloc((size_t)k)) ||
		    !WideCharToMultiByte(CP_UTF8, 0, w[i], -1, u_argv[i], k, NULL,
		                         NULL))
			break;
	LocalFree(w);
	return i == *argc ? u_argv : NULL;
}

/* --xray's one-shot --json forms and --follow (#959), av[0] "--xray": the
** name, wherever it stands among the flags, right after it, as the ctl takes
** it. ctl_check and the host check the rest. No view, no --requests and no
** --answer (its text off stdin) here. */
static int
xray(const char *host, int ac, char **av)
{
	static const char *const val[] = { "--ref", "--scope", "--budget-ms",
	                                   "--chapter", "--search", "--since",
	                                   "--limit" };
	char *n;
	int k, ni = 0;
	size_t v;

	for (k = 1; k < ac; k++)
	{
		if (!strcmp(av[k], "--answer") || !strcmp(av[k], "--requests"))
		{
			fprintf(stderr, "dch: --xray %s is not on Windows yet\n",
			        av[k]);
			return 2;
		}
		for (v = 0; v < sizeof val / sizeof *val; v++)
			if (!strcmp(av[k], val[v]))
				break;
		if (v < sizeof val / sizeof *val)
			k++;	/* its value, even "-x" */
		else if (!ni && av[k][0] != '-')
			ni = k;
	}
	if (!ni || (host && strchr(av[ni], ':')))
	{
		fprintf(stderr, "dch: bad session%s\n", ni ? ": with --host a "
		        "session name takes no ':'" : "");
		return 2;
	}
	n = av[ni];
	memmove(av + 2, av + 1, (size_t)(ni - 1) * sizeof *av);
	av[1] = n;
	return dch_remote_ctl(host, ac, av, NULL);
}

int
main(int argc, char **argv)
{
	const char *aname = NULL, *host = NULL, *cwd = NULL;
	char hbuf[512], *lsj[] = { "--ls-json", NULL };
	int action = A_NONE, i, more = 0;	/* more: args but --host, --hosts */
	WSADATA wd;

	if (!(argv = utf8_argv(&argc)))
	{
		fprintf(stderr, "dch: cannot read the command line\n");
		return 1;
	}
	/* LF, not CRLF: -lj and --ls-json are for scripts, as on POSIX */
	_setmode(_fileno(stdout), _O_BINARY);
	_setmode(_fileno(stderr), _O_BINARY);
	if ((out_cp = GetConsoleOutputCP()) && out_cp != CP_UTF8 &&
	    SetConsoleOutputCP(CP_UTF8))
		atexit(cp_back);
	if (dch_ls_json_host_bad(argc, argv))
		return 2;
	for (i = 1; i < argc; i++)
	{
		const char *a = argv[i];

		more += strcmp(a, "--host") && strcmp(a, "--hosts");
		if (!strcmp(a, "-h") || !strcmp(a, "--help"))
		{
			usage(stdout);
			return 0;
		}
		if (!strcmp(a, "-V") || !strcmp(a, "--version"))
		{
			printf("dch %s\n", DCH_VERSION);
			return 0;
		}
		if (!strcmp(a, "-ls") || !strcmp(a, "--ls"))
			action = A_LS;
		else if (!strcmp(a, "-lj"))
			action = A_LJ;
		else if (!strcmp(a, "--ls-json"))
			action = A_JSON;
		else if (!strcmp(a, "--remote"))
			;	/* implied */
		else if (ctl_known(a) || !strcmp(a, "--xray"))
			break;	/* #114: the rest is a control verb's, as typed */
		else if (!strcmp(a, "--cwd"))
		{
			if (++i >= argc || !argv[i][0])
			{
				fprintf(stderr, "dch: --cwd needs a directory\n");
				return 1;
			}
			cwd = argv[i];
		}
		else if (!strcmp(a, "-a") || !strcmp(a, "--host") ||
		         !strcmp(a, "--hosts"))
		{
			if (++i >= argc || !argv[i][0])
			{
				fprintf(stderr, "dch: %s needs a %s\n", a,
				        a[1] == 'a' ? "name" : "value");
				return 1;
			}
			if (a[1] == 'a')
			{
				aname = argv[i];
				action = A_ATTACH;
			}
			else if (a[6] == 's')
			{
				if (dch_remote_set_hosts(argv[i]) < 0)
					return 1;
			}
			else if (strchr(argv[i], ':'))
			{
				fprintf(stderr, "dch: --host takes a host's "
				        "label, no ':'\n");
				return 1;
			}
			else
				host = argv[i];
		}
		else if (a[0] == '-')
		{
			fprintf(stderr, "dch: unknown flag %s\n", a);
			return 1;
		}
		else
		{
			fprintf(stderr, "dch: %s: on Windows dch runs no command "
			        "(dch -h)\n", a);
			return 1;
		}
	}
	if (i < argc && action != A_NONE)
	{
		fprintf(stderr, "dch: %s does not go with -a or a listing\n",
		        argv[i]);
		return 1;
	}
	if (cwd && (i == argc || strcmp(argv[i], "--spawn")))
	{
		fprintf(stderr, "dch: --cwd only works with --spawn\n");
		return 1;
	}
	if (host && action == A_JSON && more > 1)
		return dch_ls_json_host_usage();
	if (host && action != A_ATTACH && action != A_JSON && i == argc)
	{
		fprintf(stderr, "dch: --host only works with -a <name>, --xray, "
		        "--ls-json and the control verbs\n");
		return 1;
	}
	if (WSAStartup(MAKEWORD(2, 2), &wd))
	{
		fprintf(stderr, "dch: Winsock would not start\n");
		return 1;
	}
	if (host && action == A_JSON)	/* the host's own list (#959) */
		return dch_remote_ctl(host, 1, lsj, NULL);
	if (i < argc && !strcmp(argv[i], "--put-file"))
	{
		char *av[4];
		const char *to = NULL;

		if (host || put_words(argc - i, argv + i, av, &to) < 0 || !to)
		{
			fputs("dch: usage: dch --put-file <host> <name> --json "
			      "< file\n", stderr);
			return 1;
		}
		return dch_remote_ctl(to, 3, av, NULL);
	}
	if (i < argc && !strcmp(argv[i], "--xray"))
		return xray(host, argc - i, argv + i);
	if (i < argc && !strcmp(argv[i], "--block"))
		return dch_remote_block(host, argc - i - 1, argv + i + 1);
	if (i < argc)
		return dch_remote_ctl(host, argc - i, argv + i, cwd);
	if (action == A_NONE)
		return pick_attach(NULL, NULL);
	if (action != A_ATTACH)
		return list(action);
	/* host:name, or --host h with a name; no local names here */
	if (!host)
	{
		const char *c = strchr(aname, ':');

		if (!c || c == aname || (size_t)(c - aname) >= sizeof hbuf)
		{
			fprintf(stderr, "dch: -a takes host:name on Windows (it "
			        "hosts no sessions)\n");
			return 1;
		}
		memcpy(hbuf, aname, (size_t)(c - aname));
		hbuf[c - aname] = '\0';
		host = hbuf;
		aname = c + 1;
	}
	if (strlen(aname) > 1000)
	{
		fprintf(stderr, "dch: name is too long\n");
		return 1;
	}
	return pick_attach(host, aname);
}
