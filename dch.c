/*
    dch — detachable terminal session manager. Built on dtach core
    (attach_main/master_main/push_main from upstream) with the bash-wrapper
    features merged in: auto-named sessions, static-TUI picker for -l/-k/-d,
    nesting refuse, orphan reap, server/client split so closing the VSCode
    terminal kills only the client and the session survives.

    Originally GPLv2 from dtach by Ned T. Crigler. This file is the dch
    entry point that replaces upstream main.c.
*/
#include "cargv.h"
#include "dtach.h"
#include "picker.h"
#include "rframe.h"
#include "ring.h"
#include "xray.h"
#include "xmem.h"
#include "xcmd.h"
#include "pathuse.h"

#include <ctype.h>
#include <dirent.h>
#include <poll.h>
#include <pthread.h>
#include <regex.h>
#include <stdarg.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <pwd.h>
#include <sys/types.h>
#include <sys/un.h>
#ifdef __APPLE__
#include <libproc.h>
#include <mach/mach_time.h>
#include <sys/sysctl.h>
#endif
#include "vendor/zstd/zstd.h"	/* Codex's compressed rollouts (#656) */
#ifdef __linux__
#include <sys/inotify.h>	/* --xray --follow's tail (#136) */
#ifdef __GLIBC__
#include <linux/stat.h>	/* --path-use: statx, a folder's birth time */
#endif
#include <sys/syscall.h>
#else
#include <sys/event.h>
#endif

/* DCH_VERSION lives in dtach.h — the master needs it for the .ver sidecar. */

/* printf-style checking for our variadic formatters (fmt at f, args at a). */
#define DCH_PRINTF(f, a) __attribute__((format(printf, f, a)))

/* Shared globals (declared in dtach.h, used by attach.c/master.c). */
const char copyright[] = "dch " DCH_VERSION " - based on dtach"
                         " (C)Copyright 2004-2016 Ned T. Crigler";
char *progname;
char *sockname;
int detach_char = '\\' - 64;
int no_suspend;
int redraw_method = REDRAW_UNSPEC;
struct termios orig_term;
int dont_have_tty;
char *dch_exe;
char **dch_argv;

/* dch-local state. */
static char sock_dir[1024];
static char sock_path[1100];

/* The slow-operation log (#894, ring.h): the machine-wide rings' prefix,
** "<sock_dir>/", for <sock_dir>/.<op>.perf */
static const char *
pl_dir(void)
{
	static char b[sizeof sock_dir + 1];

	snprintf(b, sizeof b, "%s/", sock_dir);
	return b;
}
static char session_name[512];
static char client_pidfile[1200];
static pid_t client_pid;	/* the process that file names */
/* Remote hosts (#087), remote.c. remote_ok: an attach may name host:name
** (-a, and a pick from the attach pickers); attach_only: -a, which never
** creates; remote_host: --host; pk_remote: the picker lists remote rows. */
static int remote_ok, attach_only, pk_remote;
static const char *remote_host;
/* the picker's header: "kill session:" or "detach session:" where it does
** not attach (opens 0), what its Enter does there */
static const char *pk_header = "";
/* the host of an a:b name that stayed local only because the host is not
** known (#122): a failed verb names it in one hint line */
static char g_rhint[DCH_RHOST_MAX];
/* --xray: the stderr line a failed write exits 1 with (SIGPIPE ignored) */
static const char *write_fail_line;

/* Write a buffer or exit — used by attach.c and master.c (declared in
** dtach.h). Lives here to keep main.c-equivalent self-contained. */
void
write_buf_or_fail(int fd, const void *buf, size_t count)
{
	while (count != 0)
	{
		ssize_t ret = write(fd, buf, count);

		if (ret >= 0)
		{
			buf = (const char *)buf + ret;
			count -= ret;
		}
		else if (ret < 0 && errno == EINTR)
			continue;
		else
		{
			if (write_fail_line)
				fputs(write_fail_line, stderr);
			exit(1);
		}
	}
}

/* Payload byte count carried on the wire for a packet, derived from type.
** PUSH/KEYS/READ/WAIT/RESTART/RESPAWN/CMD/RING_READ = pkt->len bytes; WINCH/REDRAW = a
** winsize; ATTACH/DETACH/CMD = none. */
size_t
packet_payload_len(const struct packet *pkt)
{
	if (pkt->type == MSG_PUSH || pkt->type == MSG_KEYS ||
	    pkt->type == MSG_READ || pkt->type == MSG_WAIT ||
	    pkt->type == MSG_RESTART || pkt->type == MSG_RESPAWN ||
	    pkt->type == MSG_CMD || pkt->type == MSG_RING_READ ||
	    pkt->type == MSG_RESTART_CAPS || pkt->type == MSG_PASSIVE ||
	    pkt->type == MSG_SWITCH)
		return pkt->len;
	if (pkt->type == MSG_WINCH || pkt->type == MSG_REDRAW)
		return sizeof(struct winsize);
	return 0;
}

void
write_packet_or_fail(int fd, const struct packet *pkt)
{
	/* Serialize [type:1][len:2 host-order][payload]. Single writer per
	** socket, so two write_buf_or_fail calls can't interleave a frame. */
	unsigned char hdr[PKT_HDR];

	hdr[0] = pkt->type;
	hdr[1] = (unsigned char)(pkt->len & 0xff);
	hdr[2] = (unsigned char)((pkt->len >> 8) & 0xff);
	write_buf_or_fail(fd, hdr, PKT_HDR);

	{
		size_t plen = packet_payload_len(pkt);

		if (plen)
			write_buf_or_fail(fd, pkt->u.buf, plen);
	}
}

/* ---- helpers --------------------------------------------------------- */

static void
chomp(char *s)
{
	size_t n = strlen(s);
	while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r' ||
	                 s[n - 1] == ' '  || s[n - 1] == '\t'))
		s[--n] = '\0';
}

/* In-place sanitize: '/' and ' ' → '_'; keep [A-Za-z0-9._-]. */
static void
sanitize(char *s)
{
	char *r = s, *w = s;
	while (*r)
	{
		char c = *r++;
		if (c == '/' || c == ' ')
			c = '_';
		if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
		    (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-')
			*w++ = c;
	}
	*w = '\0';
}

/* popen `cmd`, capture first line of stdout (trimmed) into out. Returns 0
** on success and non-empty output, -1 otherwise. */
static int
run_capture(const char *cmd, char *out, size_t outsz)
{
	FILE *fp = popen(cmd, "r");
	if (!fp)
		return -1;
	if (!fgets(out, (int)outsz, fp))
	{
		out[0] = '\0';
		pclose(fp);
		return -1;
	}
	chomp(out);
	pclose(fp);
	return out[0] ? 0 : -1;
}

/* The user config: $DCH_CONFIG, else $XDG_CONFIG_HOME/dch/config, else
** ~/.config/dch/config. Into out[cap]; 0 when no path can be formed. */
int
dch_config_path(char *out, size_t cap)
{
	const char *e = getenv("DCH_CONFIG"), *x = getenv("XDG_CONFIG_HOME"),
	           *h = getenv("HOME");

	if (e && *e)
		return snprintf(out, cap, "%s", e) < (int)cap;
	if (x && *x)
		return snprintf(out, cap, "%s/dch/config", x) < (int)cap;
	return h && *h && snprintf(out, cap, "%s/.config/dch/config", h) <
	                  (int)cap;
}

/* The value of a config line that sets `key`, cut in place, else NULL. */
static char *
config_line(char *line, const char *key)
{
	char *p = line, *v, *e;
	size_t kl = strlen(key);

	while (*p == ' ' || *p == '\t')
		p++;
	if (strncmp(p, key, kl))
		return NULL;
	v = p + kl;
	while (*v == ' ' || *v == '\t')
		v++;
	if (*v++ != '=')
		return NULL;
	while (*v == ' ' || *v == '\t')
		v++;
	e = v + strlen(v);
	while (e > v && (e[-1] == '\n' || e[-1] == '\r' ||
	                 e[-1] == ' ' || e[-1] == '\t'))
		e--;
	*e = '\0';
	return v;
}

/* Every config line that sets `key` ("key = value" lines, '#' comments,
** blanks around both trimmed), in file order, to fn: its value, or NULL for
** a line over 1023 bytes (#344). Read fresh on every call: the file is
** tiny, and an edit (by hand, `dch --config`, or Prosper) takes effect on
** the next read. */
static void
config_each(const char *key, void (*fn)(void *, const char *), void *arg)
{
	char path[1024], line[1024], *v;
	int cut, c;
	FILE *f;

	if (!dch_config_path(path, sizeof(path)) || !(f = fopen(path, "r")))
		return;
	/* fgets zeroes the last byte only when it fills the buffer: a NUL in a
	** short line does not make it look over-long (#350) */
	for (line[sizeof(line) - 1] = 1; fgets(line, sizeof(line), f);
	     line[sizeof(line) - 1] = 1)
	{
		/* a line past the buffer: its rest skipped, never read as lines */
		cut = c = 0;
		if (!line[sizeof(line) - 1] && line[sizeof(line) - 2] != '\n' &&
		    (c = getc(f)) != EOF && c != '\n')
			for (cut = 1; (c = getc(f)) != EOF && c != '\n';)
				;
		if ((v = config_line(line, key)))
			fn(arg, cut ? NULL : v);
		if (c == EOF)
			break;	/* the file's end: no read after it */
	}
	fclose(f);
}

struct config_val
{
	char *out;
	size_t cap;
	int found;
};

static void
config_last(void *arg, const char *v)
{
	struct config_val *g = arg;

	g->found = !v || snprintf(g->out, g->cap, "%s", v) >= (int)g->cap
	           ? -1 : 1;
	if (g->found < 0)
		g->out[0] = '\0';
}

/* Value of `key` in the config (config_each's lines, the last one wins)
** into out[cap]. 1 when set, else 0; -1 when that line is over 1023 bytes
** or its value over cap - 1: out is "", never a cut value (#344). */
int
dch_config_get(const char *key, char *out, size_t cap)
{
	struct config_val g = { out, cap, 0 };

	config_each(key, config_last, &g);
	return g.found;
}

/* The keys `dch --config` and the picker's settings view know (picker.h
** has their struct and NCONF); bool ones take dch_config_bool's words,
** choice ones only their own. */
const struct dch_conf config_keys[] = {
	/* the master answers permission prompts */
	{ "auto_allow", 1, "false", NULL,
	  "Answer plain permission prompts with Yes" },
	/* the picker's Sidekicks group when no group line is set (#544);
	** empty: no group */
	{ "sidekick_pattern", 0, "-qa", NULL,
	  "Sessions listed under Sidekicks (a regex)" },
	/* the picker's sort, its s key */
	{ "picker_sort", 0, "activity", "activity|name",
	  "How the session list is ordered" },
	/* what one Ctrl-\ press does; two do the other (#082) */
	{ "detach_key", 0, "detach", "detach|switch",
	  "What one Ctrl-\\ press does; two do the other" },
	/* the remote hosts the picker (and --remote) lists (#087) */
	{ "remote_hosts", 0, "", NULL,
	  "Remote hosts: [label=]host[:port],...; empty: your tailnet "
	  "peers; off: none" },
	/* the attach client takes the session's size on focus-in (#100) */
	{ "focus_resize", 1, "true", NULL,
	  "The focused client sets the session's size" },
	/* the X-ray shell ring's size (#119), read when a session starts */
	{ "xray_ring", 0, "2M", NULL,
	  "Shell output kept for X-ray: 0 (off) to 16M" },
	/* X-ray's command sources (#321): run with no shell, read-only */
	{ "tasks_command", 0, "", NULL,
	  "X-ray's task list from a command; empty: the agent's own" },
	{ "memory_command", 0, "", NULL,
	  "X-ray's memory list from a command; empty: the agent's own" },
	/* #823: each named Claude launch's auto-memory folder */
	{ "memory_dir_command", 0, "", NULL,
	  "A named Claude's memory folder from a command; empty: Claude's own" },
	/* #405: a ref the transcripts do not define, from a command */
	{ "define_command", 0, "", NULL,
	  "X-ray's definition of a ref from a command; empty: none" },
	/* #652: open questions (--questions), from a command only */
	{ "questions_command", 0, "", NULL,
	  "X-ray's open questions from a command; empty: none" },
	/* #691: records an answer to an open question (--answer, #692) */
	{ "answer_command", 0, "", NULL,
	  "X-ray's answer to an open question, by a command; empty: none" },
	/* #856: the files questions_command reads; unchanged, no rerun */
	{ "questions_watch", 0, "", NULL,
	  "Files whose change reruns questions_command; empty: none" },
	/* #507: #N, o/r#N and issue/pull URLs resolved by gh (read-only) */
	{ "xray_github", 1, "true", NULL,
	  "X-ray looks up GitHub issues and pull requests with gh" },
	/* #928: --restart --include-agents, counted over all dch processes */
	{ "restart_agents_max", 0, "3", NULL,
	  "Agents relaunched at the same time, at most; 0: no limit" },
};
_Static_assert(sizeof config_keys / sizeof *config_keys == NCONF,
               "picker.h's NCONF counts config_keys");

static int
config_bool_word(const char *v)
{
	static const char *w[] = { "true", "false", "1", "0", "yes", "no",
	                           "on", "off" };
	size_t i;

	for (i = 0; i < sizeof w / sizeof *w; i++)
		if (!strcasecmp(v, w[i]))
			return 1;
	return 0;
}

/* v's place in choices ("a|b|c"), or NULL when it is not one of them. */
static const char *
config_choice(const char *choices, const char *v)
{
	size_t n = strlen(v), l;

	for (;;)
	{
		l = strcspn(choices, "|");
		if (l == n && !strncmp(choices, v, n))
			return choices;
		if (!choices[l])
			return NULL;
		choices += l + 1;
	}
}

/* The index of key in config_keys, or -1. */
static int
config_key(const char *key)
{
	size_t k;

	for (k = 0; k < NCONF; k++)
		if (!strcmp(key, config_keys[k].key))
			return (int)k;
	return -1;
}

/* Key k's value as `dch --config` shows it: a bool as true or false, the
** default when unset. *set: whether the file has it. */
const char *
config_show(int k, char *v, size_t cap, int *set)
{
	*set = dch_config_get(config_keys[k].key, v, cap);
	if (config_keys[k].is_bool)
		return (*set ? dch_config_bool(config_keys[k].key)
		             : !strcmp(config_keys[k].def, "true"))
		       ? "true" : "false";
	return *set ? v : config_keys[k].def;
}

/* What a number key takes, for the refusal; NULL: k is none (#934). */
static const char *
config_takes(int k)
{
	return !strcmp(config_keys[k].key, "restart_agents_max")
	       ? "a number, 0 for no limit"
	       : !strcmp(config_keys[k].key, "xray_ring")
	       ? "a size from 0 (off) to 16M" : NULL;
}

/* Set key k to s, or remove it (s NULL): `dch --config` and the picker's
** settings view both write here. Every other line stays (comments too), the
** key's first line is replaced and its later ones dropped, and it lands
** whole: a temp file renamed over the old (the target of a symlinked one).
** 0, or -1 with errno; EINVAL for a value the key does not take. */
static int
config_set(int k, const char *s)
{
	char path[1024], tmp[1100], *rp;
	const char *key = config_keys[k].key;
	int fd, done = 0, ok, e, mode = 0644;
	struct stat st;
	FILE *in, *out;

	if (s && (strpbrk(s, "\r\n") || strlen(s) > 900 ||
	          (config_keys[k].is_bool && !config_bool_word(s)) ||
	          (config_keys[k].choices &&
	           !config_choice(config_keys[k].choices, s)) ||
	          (!strcmp(key, "restart_agents_max") &&
	           (!*s || s[strspn(s, "0123456789")])) ||
	          (!strcmp(key, "xray_ring") && ring_parse_size(s) < 0)))
	{
		errno = EINVAL;
		return -1;
	}
	if (!dch_config_path(path, sizeof path))
	{
		errno = ENOENT;
		return -1;
	}
	if ((rp = realpath(path, NULL)))
		snprintf(path, sizeof path, "%s", rp);
	free(rp);
	/* mkdir -p the parent; a failure shows as the temp file's */
	for (rp = strchr(path + 1, '/'); rp; rp = strchr(rp + 1, '/'))
	{
		*rp = '\0';
		(void)mkdir(path, 0700);
		*rp = '/';
	}
	if (stat(path, &st) == 0)
		mode = st.st_mode & 07777;
	snprintf(tmp, sizeof tmp, "%s.%ld.tmp", path, (long)getpid());
	if ((fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW,
	               0600)) < 0)
		return -1;
	if (!(out = fdopen(fd, "w")))
	{
		e = errno;
		close(fd);
		unlink(tmp);
		errno = e;
		return -1;
	}
	fchmod(fd, (mode_t)mode);
	if ((in = fopen(path, "r")))
	{
		char *line = NULL, *cut;
		size_t lcap = 0;
		ssize_t ll;

		while ((ll = getline(&line, &lcap, in)) > 0)
		{
			if (!(cut = strdup(line)) || !config_line(cut, key))
			{
				fwrite(line, 1, (size_t)ll, out);
				if (line[ll - 1] != '\n')
					fputc('\n', out);
			}
			else if (!done++ && s)
				fprintf(out, "%s = %s\n", key, s);
			free(cut);
		}
		free(line);
		fclose(in);
	}
	if (!done && s)
		fprintf(out, "%s = %s\n", key, s);
	ok = fflush(out) == 0 && fsync(fd) == 0;
	e = errno;
	if (fclose(out) != 0 || !ok || rename(tmp, path) < 0)
	{
		if (ok)
			e = errno;	/* fclose's or rename's */
		unlink(tmp);
		errno = e;
		return -1;
	}
	return 0;
}

/* dch --shell-init zsh|bash|fish (#119): the OSC 133 A/B/C/D hooks for an
** rc file, so a shell inside dch marks its prompts, commands and exit codes
** for X-ray. Idempotent (sourcing twice adds nothing); a shell or terminal
** integration that already emits OSC 133 needs none of it. */
static const char shell_init_zsh[] =
"# dch --shell-init zsh: OSC 133 prompt marks for dch's X-ray\n"
"if [[ -z ${__dch_osc133-} ]]; then\n"
"  typeset -g __dch_osc133=1 __dch_ran=\n"
"  autoload -Uz add-zsh-hook\n"
"  __dch_precmd() {\n"
"    local ret=$?\n"
"    [[ -n $__dch_ran ]] && printf '\\033]133;D;%s\\007' $ret\n"
"    __dch_ran=\n"
"    printf '\\033]133;A\\007'\n"
"    [[ $PS1 == *'133;B'* ]] || PS1=$PS1$'%{\\e]133;B\\a%}'\n"
"    return $ret\n"
"  }\n"
"  __dch_preexec() { printf '\\033]133;C\\007'; __dch_ran=1; }\n"
"  add-zsh-hook precmd __dch_precmd\n"
"  add-zsh-hook preexec __dch_preexec\n"
"fi\n";
static const char shell_init_bash[] =
"# dch --shell-init bash: OSC 133 prompt marks for dch's X-ray (bash 4.4+)\n"
"if [[ -z ${__dch_osc133-} ]]; then\n"
"  __dch_osc133=1 __dch_ran=\n"
"  __dch_prompt() {\n"
"    local ret=$?\n"
"    [[ -n $__dch_ran ]] && printf '\\033]133;D;%s\\007' \"$ret\"\n"
"    __dch_ran=\n"
"    printf '\\033]133;A\\007'\n"
"    return $ret\n"
"  }\n"
"  __dch_ps1() {\n"
"    local ret=$?\n"
"    [[ $PS1 == *'133;B'* ]] || PS1=$PS1'\\[\\e]133;B\\a\\]'\n"
"    return $ret\n"
"  }\n"
"  PROMPT_COMMAND=\"__dch_prompt${PROMPT_COMMAND:+;$PROMPT_COMMAND};__dch_ps1\"\n"
"  # PS0 runs as a command starts; the subscript sets __dch_ran here (the\n"
"  # '-' keeps set -u quiet: an unset element is unbound, declared or not)\n"
"  PS0=${PS0-}'\\e]133;C\\a${__dch_nil[__dch_ran=1]-}'\n"
"fi\n";
static const char shell_init_fish[] =
"# dch --shell-init fish: OSC 133 prompt marks for dch's X-ray (fish 4\n"
"# emits them itself)\n"
"if not set -q __dch_osc133; and test (string split . $version)[1] -lt 4\n"
"  set -g __dch_osc133 1\n"
"  function __dch_prompt_start --on-event fish_prompt\n"
"    printf '\\033]133;A\\007'\n"
"  end\n"
"  functions -q fish_prompt; and functions -c fish_prompt __dch_fish_prompt\n"
"  function fish_prompt\n"
"    functions -q __dch_fish_prompt; and __dch_fish_prompt\n"
"    printf '\\033]133;B\\007'\n"
"  end\n"
"  function __dch_preexec --on-event fish_preexec\n"
"    printf '\\033]133;C\\007'\n"
"  end\n"
"  function __dch_postexec --on-event fish_postexec\n"
"    printf '\\033]133;D;%s\\007' $status\n"
"  end\n"
"end\n";

static int
shell_init_main(int argc, char **argv)
{
	const char *sh = argc == 1 ? argv[0] : "";

	if (!strcmp(sh, "zsh"))
		fputs(shell_init_zsh, stdout);
	else if (!strcmp(sh, "bash"))
		fputs(shell_init_bash, stdout);
	else if (!strcmp(sh, "fish"))
		fputs(shell_init_fish, stdout);
	else
	{
		fprintf(stderr, "usage: dch --shell-init zsh|bash|fish\n");
		return 2;
	}
	return 0;
}

/* dch --config [<key> [<value>|--unset]]: show the config, one key, or set
** or remove one (config_set). */
static int
config_main(int argc, char **argv)
{
	char path[1024], v[1024];
	const char *key = argc ? argv[0] : NULL, *sv;
	int k, set;

	if (!dch_config_path(path, sizeof path))
	{
		fprintf(stderr, "dch: no config path (set HOME or DCH_CONFIG)\n");
		return 1;
	}
	if (!key)
	{
		printf("%s\n", path);
		for (k = 0; k < (int)NCONF; k++)
		{
			sv = config_show(k, v, sizeof v, &set);
			printf("%s = %s\n", config_keys[k].key, sv);
		}
		return 0;
	}
	if ((k = config_key(key)) < 0 || argc > 2)
	{
		fprintf(stderr, argc > 2 ? "usage: dch --config [<key> "
		        "[<value>|--unset]]\n" : "dch: unknown config key: %s\n",
		        key);
		return 1;
	}
	if (argc == 1)
	{
		if (!dch_config_get(key, v, sizeof v))
			return 1;
		printf("%s\n", v);
		return 0;
	}
	if (config_set(k, strcmp(argv[1], "--unset") ? argv[1] : NULL) == 0)
		return 0;
	if (errno == EINVAL && config_keys[k].is_bool)
		fprintf(stderr, "dch: %s takes true or false\n", key);
	else if (errno == EINVAL && config_keys[k].choices)
		fprintf(stderr, "dch: %s takes %s\n", key,
		        config_keys[k].choices);
	else if (errno == EINVAL && config_takes(k))
		fprintf(stderr, "dch: %s takes %s\n", key, config_takes(k));
	else if (errno == EINVAL)
		fprintf(stderr, "dch: %s: one line, at most 900 bytes\n", key);
	else
		fprintf(stderr, "dch: write %s: %s\n", path, strerror(errno));
	return 1;
}

/* A boolean config key: "true"/"1"/"yes"/"on" is 1, anything else 0. */
int
dch_config_bool(const char *key)
{
	char v[16];

	return dch_config_get(key, v, sizeof(v)) &&
	       (!strcasecmp(v, "true") || !strcmp(v, "1") ||
	        !strcasecmp(v, "yes") || !strcasecmp(v, "on"));
}

/* A DCH_NO_* switch: unset, empty or "0" is off, anything else on. */
int
dch_env_on(const char *key)
{
	const char *e = getenv(key);

	return e && *e && strcmp(e, "0") != 0;
}

/* The session socket dir, for serve.c (once main() has computed it). */
const char *
dch_sock_dir(void)
{
	return sock_dir;
}

/* SOCK_DIR = $DCH_SOCKET_DIR, else $XDG_RUNTIME_DIR/dch-$UID, fallback
** /tmp/dch-$UID. mkdir 0700. DCH_SOCKET_DIR (when set) is used verbatim — a host
** process (e.g. a GUI app spawning sessions) can pin one deterministic dir so it
** and a shell-launched dch agree, regardless of the GUI-vs-shell environment
** split that otherwise leaves XDG_RUNTIME_DIR set in one but not the other. Only
** the leaf is created, same as the XDG path; the caller owns the parent. */
static int
compute_sock_dir(void)
{
	const char *dir = getenv("DCH_SOCKET_DIR");
	const char *xdg = getenv("XDG_RUNTIME_DIR");
	uid_t uid = getuid();
	if (dir && *dir)
		snprintf(sock_dir, sizeof(sock_dir), "%s", dir);
	else if (xdg && *xdg)
		snprintf(sock_dir, sizeof(sock_dir), "%s/dch-%u",
		         xdg, (unsigned)uid);
	else
		snprintf(sock_dir, sizeof(sock_dir), "/tmp/dch-%u",
		         (unsigned)uid);
	if (mkdir(sock_dir, 0700) < 0 && errno != EEXIST)
	{
		fprintf(stderr, "dch: mkdir %s: %s\n", sock_dir,
		        strerror(errno));
		return -1;
	}
	/* EEXIST is the common case, so the directory we just accepted may be
	** one somebody else created. Owning it means owning the names in it:
	** the socket, and now the resume blob a live restart hands to the next
	** image. Sockets and blobs are 0600 and validated, but a name an
	** attacker can unlink between save and exec still kills the session. */
	{
		struct stat st;

		/* Write access is the whole threat: the files in here are 0600
		** and validated on read, so being able to list the directory
		** costs nothing. Being able to create or unlink names in it is
		** what turns a restart into a lost session. */
		if (lstat(sock_dir, &st) < 0 || !S_ISDIR(st.st_mode) ||
		    st.st_uid != uid || (st.st_mode & (S_IWGRP | S_IWOTH)))
		{
			fprintf(stderr, "dch: %s must be a directory owned by "
			        "uid %u and not writable by group or other\n",
			        sock_dir, (unsigned)uid);
			return -1;
		}
	}
	return 0;
}

/* ---- debug tracing -------------------------------------------------- */

/* Opt-in trace sink, resolved once from DCH_DEBUG (see dtach.h). Off by
** default: when DCH_DEBUG is unset, the first call caches trace_fp = NULL and
** every call is a cheap early return. Each line is prefixed with a wall-clock
** timestamp and the pid so client/master interleaving is readable. */
int dch_trace_fd = -1;

void
dch_trace(const char *fmt, ...)
{
	static FILE *trace_fp;
	static int resolved;
	va_list ap;
	struct timeval tv;

	if (!resolved)
	{
		const char *e = getenv("DCH_DEBUG");
		char path[64];

		resolved = 1;
		if (e && *e)
		{
			if (strcmp(e, "1") == 0)
			{
				snprintf(path, sizeof(path),
				         "/tmp/dch.%u.trace",
				         (unsigned)getuid());
				e = path;
			}
			/* 0600, never through a symlink, only our own regular
			** file with one link: the trace goes into bug reports
			** and may sit in a shared /tmp. O_NONBLOCK: a FIFO
			** with no reader fails (ENXIO) instead of hanging.
			** O_NOCTTY: a tty path must not become our ctty. */
			int fd = open(e, O_WRONLY | O_CREAT | O_APPEND |
			              O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK | O_NOCTTY, 0600);
			struct stat tst;

			if (fd >= 0 && (fstat(fd, &tst) < 0 ||
			                !S_ISREG(tst.st_mode) ||
			                tst.st_uid != getuid() ||
			                tst.st_nlink != 1))
			{
				close(fd);
				fd = -1;
			}
			if (fd >= 0)
				(void)fcntl(fd, F_SETFL, O_APPEND);
			if (fd >= 0 && (tst.st_mode & 077))
				(void)!fchmod(fd, 0600);
			if (fd >= 0 && !(trace_fp = fdopen(fd, "a")))
				close(fd);
			if (trace_fp)
			{
				/* O_CLOEXEC: don't leak the sink across the
				** master re-exec into the inner program. */
				setvbuf(trace_fp, NULL, _IOLBF, 0);
				dch_trace_fd = fileno(trace_fp);
			}
		}
	}
	if (!trace_fp)
		return;

	gettimeofday(&tv, NULL);
	fprintf(trace_fp, "%ld.%06ld pid=%d ", (long)tv.tv_sec,
	        (long)tv.tv_usec, (int)getpid());
	va_start(ap, fmt);
	vfprintf(trace_fp, fmt, ap);
	va_end(ap);
	fputc('\n', trace_fp);
}

/* #892: sock_dir resolved, for the sidecar files read per --ls-json row:
** a path through a symlink (macOS /tmp -> private/tmp) costs ~16 us more
** per lookup. Never for a socket, canon_name or a recorded sock_dir. */
static const char *
sock_dirf(void)
{
	static char r[PATH_MAX];

	if (!*r && (!realpath(sock_dir, r) || strlen(r) >= sizeof sock_dir))
		snprintf(r, sizeof r, "%s", sock_dir);
	return r;
}

/* Normalize a session name to the on-disk basename. Long names that would
** overflow AF_UNIX sun_path are deterministically shortened (prefix + djb2
** hash) so create and attach agree. Every sidecar path (.act/.state/.alias)
** must derive from this same normalization or long-named sessions read the
** wrong sidecars (the master writes them under the hashed name). Returns
** `name` unchanged when it fits, else `buf`. */
static const char *
canon_name(const char *name, char *buf, size_t bufsz)
{
	struct sockaddr_un sa;

	if (strlen(sock_dir) + 7 >= sizeof(sa.sun_path))
		return name; /* pathological sock_dir; make_sock_path errors */
	/* Chars available for the name itself: "<sock_dir>/" + name + ".sock\0". */
	size_t budget = sizeof(sa.sun_path) - strlen(sock_dir) - 1 - 5 - 1;
	if (strlen(name) <= budget || budget <= 8)
		return name;
	/* djb2 hash of the full name -> 6 hex chars for uniqueness. */
	unsigned long h = 5381;
	for (const char *p = name; *p; p++)
		h = ((h << 5) + h) + (unsigned char)*p;
	int keep = (int)budget - 7; /* '-' + 6 hex */
	snprintf(buf, bufsz, "%.*s-%06lx", keep, name, h & 0xffffff);
	return buf;
}

/* Build sock_path. Long names are shortened via canon_name so it "just
** works" regardless of cwd/branch length. */
static int
make_sock_path(const char *name)
{
	struct sockaddr_un sa;
	char shortened[256];
	/* Guard before canon_name's subtraction underflows (size_t) on a
	** pathological sock_dir — the final snprintf check would still catch
	** it, but this is clearer and fails fast. */
	if (strlen(sock_dir) + 7 >= sizeof(sa.sun_path))
	{
		fprintf(stderr, "dch: socket directory path too long\n");
		return -1;
	}
	name = canon_name(name, shortened, sizeof(shortened));
	int n = snprintf(sock_path, sizeof(sock_path),
	                 "%s/%s.sock", sock_dir, name);
	if (n < 0 || (size_t)n >= sizeof(sock_path) ||
	    (size_t)n >= sizeof(sa.sun_path))
	{
		fprintf(stderr, "dch: socket path too long\n");
		return -1;
	}
	sockname = sock_path;
	return 0;
}

/* Build <sock_dir>/<canon(name)>.sock into buf (for existence checks that
** don't want to touch the global sock_path). */
static void
session_sock_path(const char *name, char *buf, size_t bufsz)
{
	char cb[256];
	snprintf(buf, bufsz, "%s/%s.sock", sock_dir,
	         canon_name(name, cb, sizeof(cb)));
}

/* host:name and no local session of that exact name: a remote one (#087). */
static int
name_is_remote(const char *name)
{
	char sp[1100];
	struct stat st;

	session_sock_path(name, sp, sizeof sp);
	return strchr(name, ':') && (stat(sp, &st) < 0 || !S_ISSOCK(st.st_mode));
}

/* Read first line of `path` (NUL-terminated, newline stripped) into out.
** Returns 0 on success and non-empty content. */
static int
read_first_line(const char *path, char *out, size_t outsz)
{
	int fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;
	ssize_t r;
	do {
		r = read(fd, out, outsz - 1);
	} while (r < 0 && errno == EINTR);
	close(fd);
	if (r <= 0)
		return -1;
	out[r] = '\0';
	char *nl = strchr(out, '\n');
	if (nl)
		*nl = '\0';
	chomp(out);
	return out[0] ? 0 : -1;
}

/* Walk parents from cwd looking for a .git directory or file (worktree).
** On hit, fills `root` with the repo toplevel (parent of .git) and `gitdir`
** with the actual git dir (resolves "gitdir: <path>" indirection). */
static int
find_git(char *root, size_t rootsz, char *gitdir, size_t gitdirsz)
{
	char cur[2048];
	if (!getcwd(cur, sizeof(cur)))
		return -1;

	while (1)
	{
		char dot[2200];
		int n = snprintf(dot, sizeof(dot), "%s/.git", cur);
		if (n < 0 || (size_t)n >= sizeof(dot))
			return -1;
		struct stat st;
		if (stat(dot, &st) == 0)
		{
			/* A cut path names another directory: fail instead. */
			if ((size_t)snprintf(root, rootsz, "%s", cur) >= rootsz)
				return -1;
			if (S_ISDIR(st.st_mode))
				return (size_t)snprintf(gitdir, gitdirsz, "%s",
				                        dot) < gitdirsz ? 0 : -1;
			/* .git file → "gitdir: <path>" (worktree/submodule). */
			char line[2048];
			if (read_first_line(dot, line, sizeof(line)) == 0 &&
			    strncmp(line, "gitdir: ", 8) == 0)
			{
				const char *p = line + 8;
				if (p[0] == '/')
					n = snprintf(gitdir, gitdirsz, "%s", p);
				else
					n = snprintf(gitdir, gitdirsz,
					             "%s/%s", cur, p);
				return (size_t)n < gitdirsz ? 0 : -1;
			}
			return -1;
		}
		char *slash = strrchr(cur, '/');
		if (!slash || slash == cur)
			return -1;
		*slash = '\0';
	}
}

/* Auto-name: <repo>-<branch> if cwd is a git repo, else cwd basename.
** Native: stat + open on .git/HEAD — no fork/popen. */
static void
auto_name(char *out, size_t outsz)
{
	/* base + "-" + branch fits a session name: a name, cut, is still a name */
	char root[2048], gitdir[2048], head[512], base[256], branch[256];

	if (find_git(root, sizeof(root), gitdir, sizeof(gitdir)) == 0)
	{
		const char *slash = strrchr(root, '/');
		const char *bn = slash ? slash + 1 : root;
		snprintf(base, sizeof(base), "%.*s", (int)sizeof base - 1, bn);
		sanitize(base);

		char headpath[2200];
		snprintf(headpath, sizeof(headpath), "%s/HEAD", gitdir);
		if (read_first_line(headpath, head, sizeof(head)) == 0)
		{
			if (strncmp(head, "ref: refs/heads/", 16) == 0)
				snprintf(branch, sizeof(branch), "%.*s",
				         (int)sizeof branch - 1, head + 16);
			else if (strncmp(head, "ref: ", 5) == 0)
			{
				/* Non-branch ref (tag, packed-ref, …). */
				const char *r = head + 5;
				const char *s = strrchr(r, '/');
				snprintf(branch, sizeof(branch), "%.*s",
				         (int)sizeof branch - 1, s ? s + 1 : r);
			}
			else
			{
				/* Detached HEAD: bare hash, use 7-char short. */
				snprintf(branch, sizeof(branch), "%.7s", head);
			}
		}
		else
			snprintf(branch, sizeof(branch), "detached");

		sanitize(branch);
		snprintf(out, outsz, "%s-%s", base, branch);
		if (out[0] == '-')	/* a dir named -x: no name starts so (#162) */
			out[0] = '_';
		return;
	}

	char cwd[2048];
	if (!getcwd(cwd, sizeof(cwd)))
		snprintf(cwd, sizeof(cwd), "session");
	const char *slash = strrchr(cwd, '/');
	const char *bn = slash ? slash + 1 : cwd;
	snprintf(out, outsz, "%.*s", (int)outsz - 1, bn);
	sanitize(out);
	if (out[0] == '-')
		out[0] = '_';
}

/* ---- client tracking (PID files) ------------------------------------ */
/*
** Bash dch used `pgrep -f 'dtach -a +<sock>'` to find live clients. We've
** merged dtach and dch into one binary, so pgrep can't distinguish client
** from server. Instead each client touches <sockdir>/<base>.client.<pid>
** at attach time and unlinks at exit. Liveness = file exists + kill(pid,0)
** + not orphaned (PPID=1 with no TTY = VSCode-helper-closed).
*/

/* Also from attach.c's die(), in a signal handler: unlink only. Not in a
** fork that exit()s (the file is its parent's). */
void
client_pidfile_unlink(void)
{
	if (client_pidfile[0] && getpid() == client_pid)
		unlink(client_pidfile);
}

static void
client_pidfile_create(const char *sockp)
{
	const char *slash = strrchr(sockp, '/');
	const char *bn = slash ? slash + 1 : sockp;
	/* A session switch calls this again in the same process: drop the
	** previous session's marker, or live_clients_on() counts us as still
	** attached there forever. */
	if (client_pidfile[0])
		unlink(client_pidfile);
	client_pid = getpid();
	if ((size_t)snprintf(client_pidfile, sizeof(client_pidfile),
	                     "%s/%s.client.%d", sock_dir, bn, (int)getpid()) >=
	    sizeof(client_pidfile))
	{
		client_pidfile[0] = '\0';	/* a cut name is another file */
		return;
	}
	int fd = open(client_pidfile, O_CREAT | O_WRONLY | O_TRUNC, 0600);
	if (fd >= 0)
		close(fd);
	{
		static int trapped;

		if (!trapped)
		{
			trapped = 1;
			atexit(client_pidfile_unlink);
		}
	}
}

/* Return 1 if pid has PPID=1 and no controlling TTY (VSCode-helper-orphan
** signature). Cross-platform via ps. */
static int
pid_is_orphan(int pid)
{
	char pscmd[128], psout[256];
	snprintf(pscmd, sizeof(pscmd),
	         "ps -o ppid=,tty= -p %d 2>/dev/null", pid);
	if (run_capture(pscmd, psout, sizeof(psout)) != 0)
		return 0;
	char *p = psout;
	while (*p == ' ')
		p++;
	long ppid = strtol(p, &p, 10);
	while (*p == ' ' || *p == '\t')
		p++;
	chomp(p);
	int no_tty = (*p == '\0' || strcmp(p, "??") == 0 ||
	              strcmp(p, "?") == 0 || strcmp(p, "-") == 0);
	return ppid == 1 && no_tty;
}

/* Live (non-orphan) client count for `<base>.sock`. Reaps stale entries. */
static int
live_clients_on(const char *sockp)
{
	const char *slash = strrchr(sockp, '/');
	const char *bn = slash ? slash + 1 : sockp;
	char prefix[600];
	/* a cut prefix would match (and reap) another session's clients */
	if ((size_t)snprintf(prefix, sizeof(prefix), "%s.client.", bn) >=
	    sizeof(prefix))
		return 0;
	size_t plen = strlen(prefix);
	DIR *d = opendir(sock_dir);
	if (!d)
		return 0;

	int count = 0;
	struct dirent *de;
	while ((de = readdir(d)))
	{
		if (strncmp(de->d_name, prefix, plen) != 0)
			continue;
		int pid = atoi(de->d_name + plen);
		char path[2200];
		snprintf(path, sizeof(path), "%s/%s", sock_dir, de->d_name);

		if (pid <= 0 || kill(pid, 0) != 0)
		{
			unlink(path); /* dead */
			continue;
		}
		if (pid_is_orphan(pid))
		{
			kill(pid, SIGTERM);
			unlink(path);
			continue;
		}
		count++;
	}
	closedir(d);
	return count;
}

/* Send SIGUSR1 to all live clients of `<base>.sock` (clean detach). */
static int
detach_all_clients_on(const char *sockp)
{
	const char *slash = strrchr(sockp, '/');
	const char *bn = slash ? slash + 1 : sockp;
	char prefix[600];
	if ((size_t)snprintf(prefix, sizeof(prefix), "%s.client.", bn) >=
	    sizeof(prefix))
		return 0;
	size_t plen = strlen(prefix);
	DIR *d = opendir(sock_dir);
	if (!d)
		return 0;

	int n = 0;
	struct dirent *de;
	while ((de = readdir(d)))
	{
		if (strncmp(de->d_name, prefix, plen) != 0)
			continue;
		int pid = atoi(de->d_name + plen);
		if (pid <= 0)
			continue;
		/* Liveness check first so we don't SIGUSR1 a recycled PID. */
		if (kill(pid, 0) != 0)
		{
			char path[2200];
			snprintf(path, sizeof(path), "%s/%s",
			         sock_dir, de->d_name);
			unlink(path);
			continue;
		}
		if (kill(pid, SIGUSR1) == 0)
			n++;
	}
	closedir(d);
	return n;
}

/* ---- session listing / picker --------------------------------------- */

struct slist
{
	char **v;       /* real session names (socket basenames) */
	char **alias;   /* display alias or NULL; parallel to v */
	char **harness; /* live Claude Code or Codex session name, or NULL */
	int n, cap;
};

static void
slist_push(struct slist *l, const char *s)
{
	if (l->n == l->cap)
	{
		l->cap = l->cap ? l->cap * 2 : 8;
		l->v = realloc(l->v, l->cap * sizeof(char *));
		l->alias = realloc(l->alias, l->cap * sizeof(char *));
		l->harness = realloc(l->harness, l->cap * sizeof(char *));
	}
	l->alias[l->n] = NULL;
	l->harness[l->n] = NULL;
	l->v[l->n++] = strdup(s);
}

static void
slist_free(struct slist *l)
{
	int i;
	for (i = 0; i < l->n; i++)
	{
		free(l->v[i]);
		free(l->alias[i]);
		free(l->harness[i]);
	}
	free(l->v);
	free(l->alias);
	free(l->harness);
	l->v = NULL;
	l->alias = NULL;
	l->harness = NULL;
	l->n = l->cap = 0;
}

/* Order a list for a person to read: by the shown label (alias, else
** harness name, else session name), case-insensitive, ties by name. */
static const char *
slist_label(struct slist *l, int i)
{
	return l->alias[i] ? l->alias[i] : l->harness[i] ? l->harness[i] : l->v[i];
}

static void
slist_sort(struct slist *l)
{
	/* ponytail: insertion sort, O(n^2); fine for a screenful of sessions */
	for (int i = 1; i < l->n; i++)
		for (int j = i; j > 0; j--)
		{
			int c = strcasecmp(slist_label(l, j - 1), slist_label(l, j));
			if (c < 0 || (c == 0 && strcmp(l->v[j - 1], l->v[j]) <= 0))
				break;
			char *t = l->v[j]; l->v[j] = l->v[j - 1]; l->v[j - 1] = t;
			t = l->alias[j]; l->alias[j] = l->alias[j - 1]; l->alias[j - 1] = t;
			t = l->harness[j]; l->harness[j] = l->harness[j - 1]; l->harness[j - 1] = t;
		}
}

/* List active session names (sockets in sock_dir). */
static int
list_sessions(struct slist *out)
{
	DIR *d = opendir(sock_dir);
	if (!d)
		return -1;
	struct dirent *de;
	while ((de = readdir(d)))
	{
		size_t n = strlen(de->d_name);
		if (n <= 5 || strcmp(de->d_name + n - 5, ".sock") != 0)
			continue;
		char nm[600];
		snprintf(nm, sizeof(nm), "%.*s", (int)(n - 5), de->d_name);
		slist_push(out, nm);
	}
	closedir(d);
	return 0;
}

/* Build the alias-sidecar path: <sock_dir>/<name>.sock.alias */
static int
alias_path(const char *name, char *out, size_t outsz)
{
	char cb[256];
	int n = snprintf(out, outsz, "%s/%s.sock.alias", sock_dirf(),
	                 canon_name(name, cb, sizeof(cb)));
	return (n < 0 || (size_t)n >= outsz) ? -1 : 0;
}

/* Last-activity epoch (mtime of <sock_dir>/<name>.sock.act, written by the
** master on pty output). 0 when the session has produced no output yet / no
** sidecar. Lets a watcher tell a detached-but-working session from an idle one. */
static long
activity_epoch(const char *name)
{
	char ap[1300], cb[256];
	struct stat st;
	int n = snprintf(ap, sizeof ap, "%s/%s.sock.act", sock_dirf(),
	                 canon_name(name, cb, sizeof(cb)));

	if (n < 0 || (size_t)n >= sizeof ap || stat(ap, &st) != 0)
		return 0;
	return (long)st.st_mtime;
}

/* A session is "working" when the master stamped pty output within this
** window, "idle" otherwise. The master throttles stamps to 1/s, so 5s
** gives headroom without hiding real activity. (v1.3 printed "active"
** here; collapsed into "working" so the busy concept has one name across
** heuristic, detection and reports. --wait keeps "active" as an alias.) */
#define DCH_ACTIVE_SECS 5

static const char *
state_of(long ep)
{
	return (ep && time(NULL) - ep <= DCH_ACTIVE_SECS) ? "working"
	                                                  : "idle";
}

/* Path of the reported-state sidecar (written by --report, e.g. from a
** harness hook). Returns 0 on success, -1 on truncation. */
static int
state_file_path(const char *name, char *buf, size_t bufsz)
{
	char cb[256];
	int n = snprintf(buf, bufsz, "%s/%s.sock.state", sock_dirf(),
	                 canon_name(name, cb, sizeof(cb)));
	return (n < 0 || (size_t)n >= bufsz) ? -1 : 0;
}

static long long wall_ms(void);
static long env_ms(const char *key, long dflt);

/* #919: how long a relaunched claude may stay without drawing a character
** before it counts as hung: the composer wait's default (DCH_AGENT_STEP_MS),
** env DCH_AGENT_DRAW_MS */
#define AG_DRAW_MS 60000L

/* The relaunch draw watch of the session at socket path sock (#919, the
** master's <sock>.relaunch): RL_NONE, RL_DRAWING ("relaunching": its
** relaunched child drew nothing yet) or RL_NEVER ("never_drew <reason>",
** written by a restart that gave up; the reason into why). *at: when a
** relaunching agent started, epoch ms from the second line, 0 unknown; why
** is then its kind, "claude" or "codex". */
enum { RL_NONE, RL_DRAWING, RL_NEVER };
static const char *const rl_word[] = { NULL, "relaunching", "never_drew" };

static int
relaunch_file(const char *sock, char *why, size_t whysz, long long *at)
{
	char p[1200], b[600];
	size_t l;
	int fd, n;

	*at = 0;
	if (whysz)
		why[0] = '\0';
	if (snprintf(p, sizeof p, "%s.relaunch", sock) >= (int)sizeof p ||
	    (fd = open(p, O_RDONLY | O_NOFOLLOW | O_CLOEXEC)) < 0)
		return RL_NONE;
	n = (int)read(fd, b, sizeof b - 1);
	close(fd);
	b[n > 0 ? n : 0] = '\0';
	l = strcspn(b, "\n");
	if (b[l] && (*at = atoll(b + l + 1)) > 0 && whysz)
		snprintf(why, whysz, "%s", strstr(b + l + 1, " codex")
		                           ? "codex" : "claude");
	b[l] = '\0';
	if (!strncmp(b, "never_drew", 10))
	{
		if (whysz)
			snprintf(why, whysz, "%s", b[10] ? b + 11 : "");
		return RL_NEVER;
	}
	return !strcmp(b, "relaunching") ? RL_DRAWING : RL_NONE;
}

/* relaunch_file for a reader of the state (#921): an agent started longer
** ago than a restart watches one and its retry (draw + step + draw) has
** nobody left to write never_drew, so it reads that. */
static int
relaunch_read(const char *sock, char *why, size_t whysz, long long *at)
{
	long long lim;
	int rl = relaunch_file(sock, why, whysz, at);

	if (rl != RL_DRAWING || *at <= 0)
		return rl;
	lim = 2LL * env_ms("DCH_AGENT_DRAW_MS", AG_DRAW_MS) +
	      env_ms("DCH_AGENT_STEP_MS", 60000);
	if (wall_ms() - *at <= lim)
		return rl;
	if (whysz)
		snprintf(why, whysz, "the relaunched %s drew nothing within "
		         "%llds and no dch command watches it any more",
		         strcmp(why, "codex") ? "claude" : "codex", lim / 1000);
	return RL_NEVER;
}

/* Path of the metadata sidecar (written by --meta, e.g. from a status line).
** Returns 0 on success, -1 on truncation. */
static int
meta_file_path(const char *name, char *buf, size_t bufsz)
{
	char cb[256];
	int n = snprintf(buf, bufsz, "%s/%s.sock.meta", sock_dirf(),
	                 canon_name(name, cb, sizeof(cb)));
	return (n < 0 || (size_t)n >= bufsz) ? -1 : 0;
}

/* Session metadata is one JSON object, at most this many bytes, no byte
** below 0x20 (keeps --ls-json one line per call). */
#define DCH_META_MAX 16384

static int
meta_bytes_ok(const char *s, size_t n)
{
	size_t i;
	if (n == 0 || n > DCH_META_MAX || s[0] != '{')
		return 0;
	for (i = 0; i < n; i++)
		if ((unsigned char)s[i] < 0x20)
			return 0;
	return 1;
}

/* Stored metadata, or NULL; *epoch gets the sidecar mtime (when the content
** last changed: --meta skips identical pushes) or 0. The file is validated
** in full again on read: a truncated, hand-edited or third-party-written
** sidecar printed verbatim would break the whole --ls-json array, not just
** this row. NOFOLLOW + NONBLOCK + S_ISREG + uid, as for .ver: the runtime dir
** is shared. Static buffer; valid until the next call. */
static const char *
session_meta(const char *name, long *epoch)
{
	static char buf[DCH_META_MAX + 1];
	char p[1300];
	struct stat st;
	ssize_t r = -1;
	int fd;

	*epoch = 0;
	if (meta_file_path(name, p, sizeof(p)) != 0 ||
	    (fd = open(p, O_RDONLY | O_NOFOLLOW | O_NONBLOCK)) < 0)
		return NULL;
	if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
	    st.st_uid == getuid() && st.st_size <= DCH_META_MAX)
		r = read(fd, buf, DCH_META_MAX + 1);
	close(fd);
	if (r <= 0 || !meta_bytes_ok(buf, (size_t)r))
		return NULL;
	buf[r] = '\0';
	if (!dch_json_is_object(buf))
		return NULL;
	*epoch = (long)st.st_mtime;
	return buf;
}

/* The prompt the master auto-allowed last (#074): <sock>.allowed holds its
** title, *epoch gets the mtime (when). NULL when there is none. Opened as
** session_meta opens .meta. Static buffer; valid until the next call. */
static const char *
session_allowed(const char *name, long *epoch)
{
	static char buf[1100];
	char p[1300], cb[256];
	struct stat st;
	ssize_t r = -1;
	int fd;

	*epoch = 0;
	if (snprintf(p, sizeof p, "%s/%s.sock.allowed", sock_dirf(),
	             canon_name(name, cb, sizeof cb)) >= (int)sizeof p ||
	    (fd = open(p, O_RDONLY | O_NOFOLLOW | O_NONBLOCK)) < 0)
		return NULL;
	if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
	    st.st_uid == getuid())
		r = read(fd, buf, sizeof buf - 1);
	close(fd);
	if (r <= 0)
		return NULL;
	buf[r] = '\0';
	buf[strcspn(buf, "\r\n")] = '\0';
	*epoch = (long)st.st_mtime;
	return buf;
}

/* ---- a block's marker (#927), dtach.h ---- */
const char *
dch_block_bad(const struct dch_block *b)
{
	size_t n = strlen(b->type);

	if (!n || n >= sizeof b->type ||
	    strspn(b->type, "abcdefghijklmnopqrstuvwxyz0123456789-") != n)
		return "--block needs a type: 1 to 32 of a-z, 0-9 and -";
	if (!text_ok(b->title, DCH_BLOCK_TITLE))
		return "--block-title takes at most 120 characters, no control "
		       "characters";
	if (b->beside[0] && !name_ok(b->beside))
		return "--block-beside needs a session name";
	return NULL;
}

int
dch_block_parse(const char *json, const char *object, struct dch_block *b)
{
	static const char *const key[] = { "type", "title", "beside" };
	char *out[] = { b->type, b->title, b->beside };
	size_t cap[] = { sizeof b->type, sizeof b->title, sizeof b->beside };
	int k, bad = 0;

	memset(b, 0, sizeof *b);
	for (k = 0; k < 3 && !bad; k++)
		bad = (object ? dch_json_nested_string(json, object, key[k], out[k],
		                                       cap[k])
		       : dch_json_string(json, key[k], out[k], cap[k])) < 0;
	if (!bad && !dch_block_bad(b))
		return 0;
	b->type[0] = '\0';
	return -1;
}

/* The sidecar at path into b, opened as session_meta opens .meta. */
int
dch_block_file(const char *path, struct dch_block *b)
{
	char buf[DCH_BLOCK_JSON + 1];
	struct stat st;
	ssize_t r = -1;
	int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);

	b->type[0] = '\0';
	if (fd < 0)
		return -1;
	if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
	    st.st_uid == getuid() && st.st_size <= DCH_BLOCK_JSON)
		r = read(fd, buf, DCH_BLOCK_JSON);
	close(fd);
	if (r <= 0)
		return -1;
	buf[r] = '\0';
	return dch_block_parse(buf, NULL, b);
}

const char *
dch_block_json(const struct dch_block *b)
{
	static char buf[DCH_BLOCK_JSON];
	char t[2 * sizeof b->title + 3], s[2 * sizeof b->beside + 3];

	/* no control in either, so a character doubles at most */
	(void)dch_json_quote(t, sizeof t, b->title);
	(void)dch_json_quote(s, sizeof s, b->beside);
	snprintf(buf, sizeof buf, "{\"type\":\"%s\",\"title\":%s,\"beside\":%s}",
	         b->type, t, s);
	return buf;
}

/* Is the session a block? Its marker into b. */
static int
session_block(const char *name, struct dch_block *b)
{
	char p[1300], cb[256];

	b->type[0] = '\0';
	return snprintf(p, sizeof p, "%s/%s.sock.block", sock_dirf(),
	                canon_name(name, cb, sizeof cb)) < (int)sizeof p &&
	       dch_block_file(p, b) == 0;
}

/* Dotted versions compared numerically: -1, 0, 1 as a is older than, equal
** to, newer than b; 2 when either has no leading number (unknown). A
** component's non-numeric tail ("1.267.0-rc1") is ignored, missing ones are
** 0. */
static int
dch_vercmp(const char *a, const char *b)
{
	int k;

	if (!isdigit((unsigned char)*a) || !isdigit((unsigned char)*b))
		return 2;
	for (k = 0; k < 8; k++)
	{
		unsigned long x = 0, y = 0;

		while (isdigit((unsigned char)*a))
			x = x * 10 + (unsigned long)(*a++ - '0');
		while (isdigit((unsigned char)*b))
			y = y * 10 + (unsigned long)(*b++ - '0');
		if (x != y)
			return x < y ? -1 : 1;
		a = *a == '.' ? a + 1 : "";
		b = *b == '.' ? b + 1 : "";
	}
	return 0;
}

/* A master on a dch newer than this one (-f overrides). */
static int
master_newer(const char *v)
{
	return v && dch_vercmp(v, DCH_VERSION) == 1;
}

/* dch version of the master serving this session, from the `<sock>.ver`
** sidecar it stamps at startup. Returns NULL when the file is missing or
** unreadable — i.e. the master predates the sidecar, so "older than us" is the
** only safe reading. Static buffer; valid until the next call. */
static const char *
session_version(const char *name)
{
	static char ver[64];
	char p[1300], cb[256];
	int fd, r, n;

	n = snprintf(p, sizeof(p), "%s/%s.sock.ver", sock_dirf(),
	             canon_name(name, cb, sizeof(cb)));
	if (n < 0 || (size_t)n >= sizeof(p))
		return NULL;
	/* NOFOLLOW+NONBLOCK+S_ISREG: the runtime dir is shared, and a symlink
	** or a FIFO planted at this name would otherwise redirect the read or
	** hang it forever. */
	fd = open(p, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
	if (fd < 0)
		return NULL;
	{
		struct stat st;

		if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode) ||
		    st.st_uid != getuid())
		{
			close(fd);
			return NULL;
		}
	}
	r = (int)read(fd, ver, sizeof(ver) - 1);
	close(fd);
	if (r <= 0)
		return NULL;
	ver[r] = '\0';
	r = (int)strcspn(ver, "\r\n");
	ver[r] = '\0';
	/* Reject anything that isn't a plain version token: this string ends up
	** in --ls-json, and the sidecar lives in a world-listable runtime dir. */
	if (r == 0 || (size_t)r != strspn(ver, "0123456789.-abcdefghijklmnop"
	                                       "qrstuvwxyz"))
		return NULL;
	return ver;
}

/* The open-questions count the master's tick left in <sock>.questions
** (#755), or with suf ".schedules" the pending schedules' (#766): its first
** line; -1 when missing or not a plain non-negative integer (the runtime
** dir is shared: same care as session_version). */
static long
session_count(const char *name, const char *suf)
{
	char p[1300], cb[256], b[32];
	struct stat st;
	int fd, r, n;

	n = snprintf(p, sizeof(p), "%s/%s.sock%s", sock_dirf(),
	             canon_name(name, cb, sizeof(cb)), suf);
	if (n < 0 || (size_t)n >= sizeof(p) ||
	    (fd = open(p, O_RDONLY | O_NOFOLLOW | O_NONBLOCK)) < 0)
		return -1;
	if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode) ||
	    st.st_uid != getuid())
		r = -1;
	else
		r = (int)read(fd, b, sizeof(b) - 1);
	close(fd);
	if (r <= 0)
		return -1;
	b[r] = '\0';
	r = (int)strcspn(b, "\r\n");
	b[r] = '\0';
	if (r == 0 || r > 9 || (size_t)r != strspn(b, "0123456789"))
		return -1;
	return atol(b);
}

static const char *
version_or_empty(const char *name)
{
	const char *v = session_version(name);

	return v ? v : "";
}

/* The closed set of reportable states (herdr's, plus done). A closed set
** keeps --status output a stable contract and --ls-json trivially valid. */
static int
valid_state_token(const char *tok)
{
	static const char *known[] = { "working", "idle", "blocked", "done" };
	size_t k;
	for (k = 0; k < sizeof(known) / sizeof(known[0]); k++)
		if (strcmp(tok, known[k]) == 0)
			return 1;
	return 0;
}

static const char *detect_state(const char *name, const char **cres,
                                int *cmp);
static const char *session_state(const char *name);

/* Fill sl->alias[i] from each session's sidecar file (NULL if none). */
static void
load_aliases(struct slist *sl)
{
	int i;
	for (i = 0; i < sl->n; i++)
	{
		char ap[1200], line[600];
		if (alias_path(sl->v[i], ap, sizeof(ap)) == 0 &&
		    read_first_line(ap, line, sizeof(line)) == 0)
		{
			free(sl->alias[i]);
			sl->alias[i] = strdup(line);
		}
	}
}

/* ---- harness session names ------------------------------------------ */

#ifdef __APPLE__
/* KERN_PROCARGS2 of a same-uid process: argc int, exec path, NULs, argv[],
** env[]. Static buffer, NUL-terminated; NULL on failure. */
static char *
procargs(long pid, size_t *lenp)
{
	static char *buf;
	static size_t bufsz;
	int mib[3] = { CTL_KERN, KERN_PROCARGS2, (int)pid };
	size_t len;

	if (!buf)
	{
		int am[2] = { CTL_KERN, KERN_ARGMAX };
		int argmax = 0;
		len = sizeof(argmax);
		if (sysctl(am, 2, &argmax, &len, NULL, 0) != 0 || argmax <= 0)
			argmax = 256 * 1024;
		bufsz = (size_t)argmax;
		buf = malloc(bufsz);
		if (!buf)
			return NULL;
	}
	len = bufsz;
	if (sysctl(mib, 3, buf, &len, NULL, 0) != 0 || len <= sizeof(int))
		return NULL;
	buf[len - 1] = '\0';
	*lenp = len;
	return buf;
}
#endif

/* Fetch one environment value from another same-uid process. macOS uses
** KERN_PROCARGS2; elsewhere /proc/<pid>/environ. */
#ifdef __APPLE__
/* key's value in procargs' buf (len bytes) into out: 0, -1 none. */
static int
procargs_env(const char *buf, size_t len, const char *key, char *out,
             size_t outsz)
{
	size_t keylen = strlen(key), i;

	/* Layout: argc int, exec path, NULs, argv[], env[]. Entries are
	** NUL-separated; scan each entry start for our prefix. */
	for (i = sizeof(int); i < len; )
	{
		if (len - i > keylen + 1 && memcmp(buf + i, key, keylen) == 0 &&
		    buf[i + keylen] == '=')
		{
			snprintf(out, outsz, "%s", buf + i + keylen + 1);
			return 0;
		}
		while (i < len && buf[i] != '\0')
			i++;
		while (i < len && buf[i] == '\0')
			i++;
	}
	return -1;
}
#endif

static int
proc_env_value(long pid, const char *key, char *out, size_t outsz)
{
#ifdef __APPLE__
	size_t len;
	char *buf = procargs(pid, &len);

	return buf ? procargs_env(buf, len, key, out, outsz) : -1;
#else
	size_t keylen = strlen(key);
	char p[64], buf[65536];
	int fd, r;
	size_t off = 0, i;

	snprintf(p, sizeof(p), "/proc/%ld/environ", pid);
	fd = open(p, O_RDONLY);
	if (fd < 0)
		return -1;
	while (off < sizeof(buf) - 1 &&
	       (r = (int)read(fd, buf + off, sizeof(buf) - 1 - off)) > 0)
		off += (size_t)r;
	close(fd);
	buf[off] = '\0';
	for (i = 0; i < off; i += strlen(buf + i) + 1)
	{
		if (strncmp(buf + i, key, keylen) == 0 && buf[i + keylen] == '=')
		{
			snprintf(out, outsz, "%s", buf + i + keylen + 1);
			return 0;
		}
	}
	return -1;
#endif
}

static int
proc_dch_session(long pid, char *out, size_t outsz)
{
	return proc_env_value(pid, "DCH_SESSION", out, outsz);
}

/* argv of a same-uid process as one malloc'd NULL-terminated block, or NULL.
** A script runs as `<interpreter> <script> args`: when argv[1] is an
** executable "#!" file the interpreter is dropped, so a shell-launched
** `headroom wrap claude` reads back as `/…/headroom wrap claude`, which
** retypes the same, not as `python3 /…/headroom wrap claude`. */
static char **
proc_argv(long pid)
{
	char **v, *s, hb[2];
	size_t len, i, start;
	int argc, k, fd;
#ifdef __APPLE__
	char *buf = procargs(pid, &len);

	if (!buf)
		return NULL;
	memcpy(&argc, buf, sizeof argc);
	for (i = sizeof(int); i < len && buf[i]; i++)
		;	/* the exec path */
	while (i < len && !buf[i])
		i++;
#else
	static char buf[65536];
	char p[64];
	ssize_t r;

	snprintf(p, sizeof p, "/proc/%ld/cmdline", pid);
	if ((fd = open(p, O_RDONLY)) < 0)
		return NULL;
	for (len = 0; len < sizeof buf - 1 &&
	     (r = read(fd, buf + len, sizeof buf - 1 - len)) > 0; )
		len += (size_t)r;
	close(fd);
	buf[len] = '\0';
	for (argc = 0, i = 0; i < len; i++)
		argc += buf[i] == '\0';
	i = 0;
#endif
	start = i;
	for (k = 0; k < argc && i < len; k++)
		i += strlen(buf + i) + 1;
	if (argc < 1 || k < argc ||
	    !(v = malloc((size_t)(argc + 1) * sizeof *v + (i - start))))
		return NULL;
	s = memcpy(v + argc + 1, buf + start, i - start);
	for (k = 0; k < argc; k++, s += strlen(s) + 1)
		v[k] = s;
	v[argc] = NULL;
	if (argc > 1 && v[1][0] == '/' && access(v[1], X_OK) == 0 &&
	    (fd = open(v[1], O_RDONLY | O_NONBLOCK)) >= 0)
	{
		int bang = read(fd, hb, 2) == 2 && hb[0] == '#' && hb[1] == '!';

		close(fd);
		if (bang)
			memmove(v, v + 1, (size_t)argc * sizeof *v);
	}
	return v;
}

/* The executable path of process pid (Linux: "… (deleted)" once replaced);
** 0, or -1. */
static int
proc_exe(long pid, char *path, size_t sz)
{
#ifdef __APPLE__
	return proc_pidpath((int)pid, path, (uint32_t)sz) > 0 ? 0 : -1;
#else
	char proc[64];
	ssize_t n;

	snprintf(proc, sizeof(proc), "/proc/%ld/exe", pid);
	n = readlink(proc, path, sz - 1);
	if (n <= 0)
		return -1;
	path[n] = '\0';
	return 0;
#endif
}

static int
proc_is_codex(long pid)
{
	char path[4096];
	const char *base;

	if (proc_exe(pid, path, sizeof path) < 0)
		return 0;
	base = strrchr(path, '/');
	base = base ? base + 1 : path;
	return strcmp(base, "codex") == 0 ||
	       strcmp(base, "codex-code-mode-host") == 0;
}

/* Claude Code's live-session records: $CLAUDE_CONFIG_DIR/sessions, else
** ~/.claude/sessions — as process `pid` sees them when its env can be read
** (a Claude under its own config dir or HOME, #062), else as we do. pid 0
** = ours. */
static int
claude_sessions_dir(long pid, char *dir, size_t dirsz)
{
	static char eb[1024], hb[1024];
	const char *base = getenv("CLAUDE_CONFIG_DIR"), *home = getenv("HOME");

#ifdef __APPLE__
	/* one read of its env for both keys (#851: a tree per live row) */
	size_t len;
	char *buf = pid > 0 ? procargs(pid, &len) : NULL;

	if (buf && procargs_env(buf, len, "CLAUDE_CONFIG_DIR", eb,
	                        sizeof eb) == 0 && *eb)
		base = eb;
	else if (buf && procargs_env(buf, len, "HOME", hb, sizeof hb) == 0 &&
	         *hb)
		base = NULL, home = hb;
#else
	if (pid > 0 && proc_env_value(pid, "CLAUDE_CONFIG_DIR", eb,
	                              sizeof eb) == 0 && *eb)
		base = eb;
	else if (pid > 0 && proc_env_value(pid, "HOME", hb, sizeof hb) == 0 &&
	         *hb)
		base = NULL, home = hb;
#endif
	if ((!base || !*base) && (!home || !*home))
		return -1;
	return snprintf(dir, dirsz, "%s%s/sessions", base && *base ? base : home,
	                base && *base ? "" : "/.claude") >= (int)dirsz ? -1 : 0;
}

/* Did the claude whose record the probe found at `rec` end cleanly? Claude
** Code removes its sessions/<pid>.json on a clean exit; a SIGKILLed one (out
** of memory) leaves it behind. The path, not the pid: the dir came from that
** claude's env (#062), gone with it. */
int
dch_claude_gone(const char *rec)
{
	return !*rec || access(rec, F_OK) != 0;
}

/* When process pid started, from dch_process_start's "%a %b %e %T %Y" in
** UTC; -1 when unknown. */
static time_t
proc_started(long pid)
{
	static const char mon[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
	char s[128], m[4];
	const char *p;
	struct tm tm;

	memset(&tm, 0, sizeof tm);
	if (dch_process_start(pid, s, sizeof s) < 0 ||
	    sscanf(s, "%*s %3s %d %d:%d:%d %d", m, &tm.tm_mday, &tm.tm_hour,
	           &tm.tm_min, &tm.tm_sec, &tm.tm_year) != 6 ||
	    strlen(m) != 3 || !(p = strstr(mon, m)) || (p - mon) % 3)
		return -1;
	tm.tm_mon = (int)(p - mon) / 3;
	tm.tm_year -= 1900;
	return timegm(&tm);
}

/* Every regular record in one sessions dir, to visit(). Claude Code
** rewrites its record in place (writeFile: truncate, then write), so a read
** in between finds it empty or changing: such a record is read again, at
** most 10 waits of 5ms per dir, so one unlucky read never drops a live
** Claude (#253). Empty, only a live <pid>.json's whose process started by
** the record's last write (2s for the clocks' rounding): one left empty by
** a Claude killed mid-write stays empty, and would cost every scan 50ms,
** also once its pid is reused (#274). One still empty or changing after
** the waits goes to visit() as "", len 0: a Claude there, id unknown.
** With wants, only the records of the pids it says 1 to are opened (#957):
** a record is named <pid>.json, and crec_parse takes no other name. */
static int
visit_records_in(const char *dir, int (*wants)(long pid, void *arg),
                 dch_claude_record_fn visit, void *arg)
{
	DIR *d;
	struct dirent *de;
	int waits = 0;

	if (!(d = opendir(dir)))
		return 0;
	while ((de = readdir(d)))
	{
		char path[1400], body[8192], extra, *e;
		struct stat before, after;
		size_t len, n = strlen(de->d_name);
		long rp;
		time_t t;
		int fd;
		if (n < 6 || strcmp(de->d_name + n - 5, ".json") ||
		    snprintf(path, sizeof path, "%s/%s", dir, de->d_name) >=
		        (int)sizeof path)
			continue;
		if (wants && ((rp = strtol(de->d_name, &e, 10)) <= 0 ||
		              strcmp(e, ".json") || !wants(rp, arg)))
			continue;
	again:
		len = 0;
		memset(&before, 0, sizeof before);
		fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
		if (fd < 0 || fstat(fd, &before) < 0 || !S_ISREG(before.st_mode) ||
		    before.st_uid != getuid() || (before.st_mode & 022) ||
		    before.st_size <= 0 || before.st_size >= (off_t)sizeof body)
		{
			if (fd >= 0) close(fd);
			if (fd >= 0 && S_ISREG(before.st_mode) &&
			    before.st_uid == getuid() && !(before.st_mode & 022) &&
			    before.st_size == 0 &&
			    (rp = strtol(de->d_name, &e, 10)) > 0 &&
			    !strcmp(e, ".json") &&
			    (kill((pid_t)rp, 0) == 0 || errno == EPERM) &&
			    (t = proc_started(rp)) >= 0 && t <= before.st_mtime + 2)
			{
				if (waits++ >= 10)
					goto found;
				dch_trace("claude record %s: empty, read again", path);
				usleep(5000);
				goto again;
			}
			continue;
		}
		while (len < (size_t)before.st_size)
		{
			ssize_t r = read(fd, body + len, (size_t)before.st_size - len);
			if (r > 0) len += (size_t)r;
			else if (r < 0 && errno == EINTR) continue;
			else break;
		}
		if (len != (size_t)before.st_size || read(fd, &extra, 1) != 0 ||
		    fstat(fd, &after) < 0 || after.st_size != before.st_size ||
		    after.st_dev != before.st_dev || after.st_ino != before.st_ino ||
		    memchr(body, '\0', len))
		{
			close(fd);
			if (!memchr(body, '\0', len))
			{
				if (waits++ >= 10)
				{
					len = 0;
					goto found;
				}
				dch_trace("claude record %s: changed, read again", path);
				usleep(5000);
				goto again;
			}
			continue;
		}
		close(fd);
	found:
		/* len 0: still empty or changing after the waits. Visited, not
		** skipped: skipped, another Claude would answer for it (#274) */
		if (!len)
			dch_trace("claude record %s: unread, id unknown", path);
		body[len] = '\0';
		if (visit(path, body, len, arg) < 0)
		{
			closedir(d);
			return -1;
		}
	}
	closedir(d);
	return 0;
}

int
dch_visit_claude_records(dch_claude_record_fn visit, void *arg)
{
	char dir[1100];

	return claude_sessions_dir(0, dir, sizeof dir) < 0 ? 0
	       : visit_records_in(dir, NULL, visit, arg);
}

/* Best-effort overlay of the Claude Code session name running inside each
** dch session. The harness writes ~/.claude/sessions/<pid>.json for every
** live claude process; that process's DCH_SESSION env names the dch session
** exactly, so the join needs no cwd heuristics. Auto-titled harness names
** ("nameSource":"derived") are skipped — "dch-28" beats no one. Explicit
** dch aliases still win in the picker. */
static int
load_harness_record(const char *path, const char *body, size_t body_len,
                    void *arg)
{
	struct slist *sl = arg;
	char sess[600], cb[256], nm[8192], src[32], *endp;
	const char *base = strrchr(path, '/'), *cn;
	long pid;
	int i;
	if (body_len >= 8192) return 0;
	base = base ? base + 1 : path;
	pid = strtol(base, &endp, 10);
	if (pid <= 0 || strcmp(endp, ".json")) return 0;
	/* decoded by the JSON parser: escapes, \" and spaced forms; a \u0000
	** cuts the C string there */
	if ((dch_json_string(body, "nameSource", src, sizeof src) == 0 &&
	     !strcmp(src, "derived")) ||
	    dch_json_string(body, "name", nm, sizeof nm) != 0 || !nm[0])
		return 0;
	/* body < 8192, so the decoded name always fits nm. Controls, C1 and
	** bidi controls become one space each (terminal escape injection). */
	{
		char *o = nm;
		for (const unsigned char *c = (unsigned char *)nm; *c;)
		{
			if (*c < 0x20 || *c == 0x7f) { *o++ = ' '; c++; }
			else if (c[0] == 0xc2 && c[1] >= 0x80 && c[1] <= 0x9f)
			{ *o++ = ' '; c += 2; }
			else if ((c[0] == 0xe2 && c[1] == 0x80 && c[2] >= 0xaa &&
			          c[2] <= 0xae) ||
			         (c[0] == 0xe2 && c[1] == 0x81 && c[2] >= 0xa6 &&
			          c[2] <= 0xa9))
			{ *o++ = ' '; c += 3; }
			else *o++ = (char)*c++;
		}
		*o = '\0';
		if (o - nm > 1000) nm[dch_utf8_trim(nm, 1000)] = '\0';
	}
	if (proc_dch_session(pid, sess, sizeof sess) != 0) return 0;
	cn = canon_name(sess, cb, sizeof cb);
	for (i = 0; i < sl->n; i++)
		if (!sl->harness[i] && strcmp(sl->v[i], cn) == 0)
		{
			sl->harness[i] = strdup(nm);
			break;
		}
	return 0;
}

static void
load_harness_names(struct slist *sl)
{
	if (sl->n) (void)dch_visit_claude_records(load_harness_record, sl);
}

/* Look up a Codex thread's current user-visible name. session_index.jsonl
** has no PID, so callers establish liveness separately and obtain the ID
** from the process environment or its shell snapshot. Codex does not record
** whether a title was auto-derived; only empty/malformed titles can be
** safely skipped. */
int
dch_codex_thread_name(const char *home, const char *id, char *out, size_t outsz)
{
	char path[1200], buf[65536], *line, *next;
	struct stat st;
	int fd, r, tail = 0;

	snprintf(path, sizeof(path), "%s/session_index.jsonl", home);
	fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
	if (fd < 0)
		return -1;
	if (fstat(fd, &st) == 0 && st.st_size >= (off_t)sizeof(buf) - 1)
	{
		(void)lseek(fd, -((off_t)sizeof(buf) - 1), SEEK_END);
		tail = 1;
	}
	r = (int)read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (r <= 0)
		return -1;
	buf[r] = '\0';
	out[0] = '\0';
	line = tail ? strchr(buf, '\n') : buf;
	if (tail && !line)
		return -1;
	if (tail)
		line++;
	for (; line && *line; line = next)
	{
		char *p, *q, *nm, *end;
		next = strchr(line, '\n');
		if (next)
			*next++ = '\0';
		p = strstr(line, "\"id\":\"");
		if (!p)
			continue;
		p += 6;
		q = strchr(p, '"');
		if (!q || (size_t)(q - p) != strlen(id) || strncmp(p, id, q - p))
			continue;
		nm = strstr(q, "\"thread_name\":\"");
		if (!nm)
			continue;
		nm += 15;
		end = strchr(nm, '"');
		if (!end || end == nm || strchr(nm, '\\') ||
		    (size_t)(end - nm) >= outsz)
			continue;
		memcpy(out, nm, (size_t)(end - nm));
		out[end - nm] = '\0';
	}
	return out[0] ? 0 : -1;
}

/* Every live pid, to fn until it returns nonzero; that value, else 0. */
static int
each_pid(int (*fn)(long, void *), void *arg)
{
	int r = 0;
#ifdef __APPLE__
	int pids[4096], n, i;
	n = proc_listpids(PROC_ALL_PIDS, 0, pids, sizeof(pids));
	for (i = 0; n > 0 && !r && i < n / (int)sizeof(pids[0]); i++)
		if (pids[i] > 0)
			r = fn(pids[i], arg);
#else
	DIR *d = opendir("/proc");
	struct dirent *de;
	if (!d)
		return 0;
	while (!r && (de = readdir(d)))
	{
		char *end;
		long pid = strtol(de->d_name, &end, 10);
		if (pid > 0 && *end == '\0')
			r = fn(pid, arg);
	}
	closedir(d);
#endif
	return r;
}

static long proc_ppid(long pid);

struct codex_carrier
{
	const char *sess, *marker;
};

/* A Codex binary that carries the session (and the marker, when given) but
** whose nearest dch master above it is not that session's — or that has no
** master above it at all, like the app-server daemon (ppid 1) a TUI without
** --no-daemon starts. Its shells snapshot the session's env for threads of
** whichever TUI asked, so their snapshots cannot be told from the TUI's. */
static int
codex_detached(long pid, void *arg)
{
	const struct codex_carrier *c = arg;
	char v[700];
	long up = pid;
	int d;

	if (!proc_is_codex(pid) || proc_dch_session(pid, v, sizeof v) != 0 ||
	    strcmp(v, c->sess) != 0 ||
	    (c->marker &&
	     (proc_env_value(pid, "DCH_NATIVE_BRIDGE_ID", v, sizeof v) != 0 ||
	      strcmp(v, c->marker) != 0)))
		return 0;
	for (d = 0; d < 64 && (up = proc_ppid(up)) > 1; d++)
	{
		char **a = proc_argv(up);
		int master = a && a[0] && a[1] && strcmp(a[1], "--master-of") == 0;

		free(a);
		if (master)
			return proc_dch_session(up, v, sizeof v) != 0 ||
			       strcmp(v, c->sess) != 0;
	}
	return 1;
}

/* 1 when a detached Codex (above) carries sess/marker: its snapshots would
** bind or name a thread this session's TUI may not be running, so callers
** refuse instead (#083). Sticky per marker, since the snapshots it wrote
** outlive it; one-shot callers (--ls) pass no marker or exit anyway.
** #812: proc_exe on every process (~9 ms on a busy Mac) per Codex row of
** an --ls-json was most of its cost. Each call still lists every pid and
** fully checks every Codex; whether a pid is a Codex is kept from the last
** walk for CODEX_PIDS_TTL s, a pid new since it checked at once.
** shortcut: a process that execs into codex under its pid is missed for
** up to that second; walk every call if a check must see it at once. */
#define CODEX_PIDS_TTL 1
struct pid_list
{
	long *pid;
	size_t n, cap;
};

static int
pid_list_add(long pid, void *arg)
{
	struct pid_list *l = arg;
	long *g;

	if (l->n == l->cap)
	{
		if (!(g = realloc(l->pid, (l->cap ? l->cap * 2 : 1024) *
		                          sizeof *g)))
			return 1;
		l->pid = g;
		l->cap = l->cap ? l->cap * 2 : 1024;
	}
	l->pid[l->n++] = pid;
	return 0;
}

static int
pid_cmp(const void *a, const void *b)
{
	long x = *(const long *)a, y = *(const long *)b;

	return (x > y) - (x < y);
}

int
dch_codex_shared(const char *sess, const char *marker)
{
	static char seen[700];
	/* the last walk's pids, sorted, and which of them ran codex */
	static struct pid_list known;
	static char *isc;
	static time_t at;
	struct pid_list now_l = {0};
	struct codex_carrier c = { sess, marker };
	time_t now = time(NULL);
	int r = 0, fresh;
	size_t i;

	if (marker && strcmp(seen, marker) == 0)
		return 1;
	if (each_pid(pid_list_add, &now_l))
	{
		free(now_l.pid);	/* out of memory: the plain walk */
		r = each_pid(codex_detached, &c);
		goto done;
	}
	fresh = !known.pid || !isc || now < at || now - at >= CODEX_PIDS_TTL;
	if (fresh)
	{
		char *g = realloc(isc, now_l.n + 1);

		if (!g)
		{
			free(now_l.pid);
			r = each_pid(codex_detached, &c);
			goto done;
		}
		isc = g;
		free(known.pid);
		known = now_l;
		qsort(known.pid, known.n, sizeof *known.pid, pid_cmp);
		for (i = 0; i < known.n; i++)
			isc[i] = (char)proc_is_codex(known.pid[i]);
		at = now;
		for (i = 0; !r && i < known.n; i++)
			r = isc[i] && codex_detached(known.pid[i], &c);
		goto done;
	}
	for (i = 0; !r && i < now_l.n; i++)
	{
		long *k = bsearch(&now_l.pid[i], known.pid, known.n,
		                  sizeof *known.pid, pid_cmp);

		if (!k || isc[k - known.pid])
			r = codex_detached(now_l.pid[i], &c);
	}
	free(now_l.pid);
done:
	if (!r)
		return 0;
	if (marker)
		snprintf(seen, sizeof seen, "%s", marker);
	return 1;
}

/* #812: a strict scan opens and reads every snapshot (~60 ms per 1000 on
** macOS, open() most of it), once per Codex row of an --ls-json. Each
** read snapshot's "export DCH_SESSION=" and "export DCH_NATIVE_BRIDGE_ID="
** lines are kept, "\n"-joined, so strstr on them matches as on the whole
** file; reused while an lstat shows the same file (dev, inode, size, mode,
** owner, mtime, ctime: any write or replace changes one), else read again.
** One dir at a time; a name gone from the dir is dropped at the scan's
** end; at most SNAP_MEMO_MAX files. Nothing runs in the background. */
#define SNAP_MEMO_MAX 4096
struct snap_memo
{
	char name[256];
	struct stat st;
	char *lines;
	int seen;
};
static struct snap_memo *smemo;
static size_t nsmemo, smemo_at;
static char smemo_dir[1200];

static int
snap_same(const struct stat *a, const struct stat *b)
{
#ifdef __APPLE__
	const struct timespec *am = &a->st_mtimespec, *bm = &b->st_mtimespec,
	                      *ac = &a->st_ctimespec, *bc = &b->st_ctimespec;
#else
	const struct timespec *am = &a->st_mtim, *bm = &b->st_mtim,
	                      *ac = &a->st_ctim, *bc = &b->st_ctim;
#endif
	return a->st_dev == b->st_dev && a->st_ino == b->st_ino &&
	       a->st_size == b->st_size && a->st_mode == b->st_mode &&
	       a->st_uid == b->st_uid && am->tv_sec == bm->tv_sec &&
	       am->tv_nsec == bm->tv_nsec && ac->tv_sec == bc->tv_sec &&
	       ac->tv_nsec == bc->tv_nsec;
}

/* the memo entry for name in dir (a new dir drops the old one's), from
** where the last hit left off: readdir's order holds between scans */
static struct snap_memo *
snap_memo_find(const char *dir, const char *name)
{
	size_t k, i;

	if (strcmp(smemo_dir, dir) != 0)
	{
		for (k = 0; k < nsmemo; k++)
			free(smemo[k].lines);
		nsmemo = smemo_at = 0;
		snprintf(smemo_dir, sizeof smemo_dir, "%s", dir);
	}
	for (k = 0; k < nsmemo; k++)
	{
		i = (smemo_at + k) % nsmemo;
		if (strcmp(smemo[i].name, name) == 0)
		{
			smemo_at = i + 1;
			smemo[i].seen = 1;
			return &smemo[i];
		}
	}
	return NULL;
}

/* keep buf's (a whole strict read, no NUL) matchable lines for name */
static void
snap_memo_put(struct snap_memo *e, const char *name, const struct stat *st,
              const char *buf)
{
	static const char *const pre[] = {"export DCH_SESSION=",
	                                  "export DCH_NATIVE_BRIDGE_ID="};
	const char *p, *q;
	char *l;
	size_t n = 1, k;

	if (strlen(name) >= sizeof e->name)
		return;
	if (!e)
	{
		struct snap_memo *g;

		if (nsmemo >= SNAP_MEMO_MAX ||
		    !(g = realloc(smemo, (nsmemo + 1) * sizeof *smemo)))
			return;
		smemo = g;
		e = &smemo[nsmemo++];
		memset(e, 0, sizeof *e);
		snprintf(e->name, sizeof e->name, "%s", name);
		e->seen = 1;
	}
	free(e->lines);
	e->lines = NULL;
	/* a line counts only after a "\n" and up to one, as in strstr */
	for (p = strchr(buf, '\n'); p && (q = strchr(p + 1, '\n')); p = q)
		for (k = 0; k < 2; k++)
			if (!strncmp(p + 1, pre[k], strlen(pre[k])))
				n += (size_t)(q - p);
	if (!(l = malloc(n + 1)))
		return;
	n = 0;
	for (p = strchr(buf, '\n'); p && (q = strchr(p + 1, '\n')); p = q)
		for (k = 0; k < 2; k++)
			if (!strncmp(p + 1, pre[k], strlen(pre[k])))
			{
				memcpy(l + n, p, (size_t)(q - p));
				n += (size_t)(q - p);
			}
	l[n++] = '\n';
	l[n] = '\0';
	e->lines = l;
	e->st = *st;
}

/* drop the entries of names the scan of smemo_dir did not see */
static void
snap_memo_prune(void)
{
	size_t k, j = 0;

	for (k = 0; k < nsmemo; k++)
		if (smemo[k].seen)
		{
			smemo[k].seen = 0;
			smemo[j++] = smemo[k];
		}
		else
			free(smemo[k].lines);
	nsmemo = j;
	smemo_at = 0;
}

/* Current Codex releases no longer export the thread ID to the long-lived
** process. Its shell snapshot still joins that ID (the filename prefix) to
** the inherited DCH_SESSION. Prefer the newest exact match. None at all
** while a detached Codex (the shared app-server daemon) carries the same
** session: then a match may be another TUI's thread. since > 0 (#811):
** a snapshot last written more than 2 s before since (the Codex's start)
** is an earlier Codex's (one writes its own at its first turn), skipped
** unless its id is keep (the thread this Codex was started to resume).
** keep "" (#814: a `codex resume --last`, strict only): with no match
** written since, the newest older one's id, ambiguous on an mtime tie of
** two ids. shortcut: the newest snapshot of the session is its last
** Codex's thread, not always the one --last picks (the newest updated in
** the cwd, any session's); its own snapshot at its first turn corrects
** it. A picker (`codex resume`, no id) gets no guess: nothing is picked
** yet and the user picks any thread. */
static int
snap_older(const struct stat *st, const char *name, size_t idlen,
           time_t since, const char *keep)
{
	return since > 0 && st->st_mtime + 2 < since &&
	       !(keep && strlen(keep) == idlen && !strncmp(keep, name, idlen));
}

static int
codex_snapshot_since(const char *home, const char *sess, const char *marker,
                     char *out, size_t outsz, int strict, time_t since,
                     const char *keep)
{
	char dir[1200], want[700], mark[700];
	struct dirent *de;
	struct stat best = {0};
	DIR *d;
	int ambiguous = 0;
	char strict_id[128] = "", old_id[128] = "";
	struct stat old_st = {0};
	int old_amb = 0, last = strict && keep && !*keep;
	/* a "\n" in sess or marker could match across kept lines */
	int memo = strict && !strchr(sess, '\n') &&
	           !(marker && strchr(marker, '\n'));

	if (snprintf(dir, sizeof(dir), "%s/shell_snapshots", home) >=
	    (int)sizeof(dir))
		return -1;
	snprintf(want, sizeof(want), "\nexport DCH_SESSION=%s\n", sess);
	if (marker)
		snprintf(mark, sizeof(mark), "\nexport %s=%s\n",
		         "DCH_NATIVE_BRIDGE_ID", marker);
	d = opendir(dir);
	if (!d)
		return -1;
	while ((de = readdir(d)))
	{
		char path[1500], buf[262144], *dot;
		const char *text = buf;
		struct snap_memo *e = NULL;
		struct stat st;
		int fd, r, older;
		size_t n = strlen(de->d_name);

		dot = strchr(de->d_name, '.');
		if (n < 4 || !dot || (size_t)(dot - de->d_name) >= outsz ||
		    strcmp(de->d_name + n - 3, ".sh") != 0)
			continue;
		if (strict)
		{
			int valid = (size_t)(dot - de->d_name) == 36;
			for (int j = 0; valid && j < 36; j++)
				if (j == 8 || j == 13 || j == 18 || j == 23)
					valid = de->d_name[j] == '-';
				else
					valid = isxdigit((unsigned char)de->d_name[j]);
			if (!valid)
				continue;
		}
		snprintf(path, sizeof(path), "%s/%s", dir, de->d_name);
		/* the memo's lstat applies the open path's checks first */
		if (memo &&
		    (lstat(path, &st) != 0 || !S_ISREG(st.st_mode) ||
		     st.st_uid != getuid() || (st.st_mode & 022) ||
		     st.st_size <= 0 || st.st_size >= (off_t)sizeof(buf)))
			continue;
		if (memo && (e = snap_memo_find(dir, de->d_name)) && e->lines &&
		    snap_same(&st, &e->st))
		{
			if ((older = snap_older(&st, de->d_name,
			                        (size_t)(dot - de->d_name), since,
			                        keep)) && !last)
				continue;
			text = e->lines;
			goto match;
		}
		fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
		if (fd < 0 || fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
		    st.st_uid != getuid() || (strict && (st.st_mode & 022)) ||
		    st.st_size <= 0 || st.st_size >= (off_t)sizeof(buf))
		{
			if (fd >= 0) close(fd);
			continue;
		}
		if ((older = snap_older(&st, de->d_name, (size_t)(dot - de->d_name),
		                        since, keep)) && !last)
		{
			close(fd);
			continue;
		}
		if (strict)
		{
			struct stat after;
			char extra;
			size_t off = 0;
			while (off < (size_t)st.st_size)
			{
				ssize_t got = read(fd, buf + off, (size_t)st.st_size - off);
				if (got > 0) off += (size_t)got;
				else if (got < 0 && errno == EINTR) continue;
				else break;
			}
			r = (int)off;
			if (off != (size_t)st.st_size || read(fd, &extra, 1) != 0 ||
			    fstat(fd, &after) < 0 || after.st_size != st.st_size ||
			    after.st_dev != st.st_dev || after.st_ino != st.st_ino ||
			    memchr(buf, '\0', off)) r = -1;
		}
		else
			r = (int)read(fd, buf, sizeof(buf) - 1);
		close(fd);
		if (r <= 0)
			continue;
		buf[r] = '\0';
		if (memo && r > 0)
			snap_memo_put(e, de->d_name, &st, buf);
	match:
		if (!strstr(text, want) || (marker && !strstr(text, mark)))
			continue;
		if (strict && older)	/* last: the newest older */
		{
			size_t idlen = (size_t)(dot - de->d_name);
#ifdef __APPLE__
			struct timespec a = st.st_mtimespec, b = old_st.st_mtimespec;
#else
			struct timespec a = st.st_mtim, b = old_st.st_mtim;
#endif
			if (old_id[0] && (a.tv_sec < b.tv_sec ||
			    (a.tv_sec == b.tv_sec && a.tv_nsec < b.tv_nsec)))
				continue;
			if (old_id[0] && a.tv_sec == b.tv_sec &&
			    a.tv_nsec == b.tv_nsec)
				old_amb |= strlen(old_id) != idlen ||
				           strncmp(old_id, de->d_name, idlen) != 0;
			else
				old_amb = 0;
			memcpy(old_id, de->d_name, idlen);
			old_id[idlen] = '\0';
			old_st = st;
			continue;
		}
		if (strict)
		{
			size_t idlen = (size_t)(dot - de->d_name);
			if (!strict_id[0])
			{
				memcpy(strict_id, de->d_name, idlen);
				strict_id[idlen] = '\0';
				memcpy(out, strict_id, idlen + 1);
				best = st;
			}
			else if (strlen(strict_id) != idlen ||
			         strncmp(strict_id, de->d_name, idlen) != 0)
				ambiguous = 1;
			continue;
		}
		if (best.st_mtime)
		{
#ifdef __APPLE__
			if (st.st_mtimespec.tv_sec < best.st_mtimespec.tv_sec ||
			    (st.st_mtimespec.tv_sec == best.st_mtimespec.tv_sec &&
			     st.st_mtimespec.tv_nsec < best.st_mtimespec.tv_nsec))
				continue;
			ambiguous = st.st_mtimespec.tv_sec == best.st_mtimespec.tv_sec &&
			            st.st_mtimespec.tv_nsec == best.st_mtimespec.tv_nsec;
#else
			if (st.st_mtim.tv_sec < best.st_mtim.tv_sec ||
			    (st.st_mtim.tv_sec == best.st_mtim.tv_sec &&
			     st.st_mtim.tv_nsec < best.st_mtim.tv_nsec))
				continue;
			ambiguous = st.st_mtim.tv_sec == best.st_mtim.tv_sec &&
			            st.st_mtim.tv_nsec == best.st_mtim.tv_nsec;
#endif
		}
		else
			ambiguous = 0;
		memcpy(out, de->d_name, (size_t)(dot - de->d_name));
		out[dot - de->d_name] = '\0';
		best = st;
	}
	closedir(d);
	if (memo)
		snap_memo_prune();
	if (!strict_id[0] && old_id[0] && !old_amb)
	{
		memcpy(out, old_id, strlen(old_id) + 1);
		best = old_st;
	}
	return best.st_mtime && !(strict && ambiguous) &&
	       !dch_codex_shared(sess, marker) ? 0 : -1;
}

int
dch_codex_snapshot_id(const char *home, const char *sess, const char *marker,
                      char *out, size_t outsz, int strict)
{
	return codex_snapshot_since(home, sess, marker, out, outsz, strict, 0,
	                            NULL);
}

/* The thread the Codex at pid runs, and the CODEX_HOME it runs under (its
** own, else its HOME's .codex), for the history record (#655): its shell
** snapshot's thread id. 0 with both set, else -1 and
** neither touched. */
int
dch_codex_thread(long pid, char *id, size_t idsz, char *home, size_t homesz)
{
	char h[1200], t[128], sess[600], mk[700];
	const char *marker = NULL;

	if (proc_env_value(pid, "CODEX_HOME", h, sizeof h) != 0 || !h[0])
	{
		/* room left for the "/.codex" it gains */
		if (proc_env_value(pid, "HOME", h, sizeof h - 8) != 0 || !h[0])
			return -1;
		strcat(h, "/.codex");
	}
	if (proc_env_value(pid, "DCH_NATIVE_BRIDGE_ID", mk, sizeof mk) == 0 &&
	    mk[0])
		marker = mk;
	/* Not CODEX_THREAD_ID/CODEX_SESSION_ID from its env: a Codex never
	** starts with its own id there, so one is always inherited (a parent
	** Codex's tool shell ran dch), another thread (#662). */
	if (proc_dch_session(pid, sess, sizeof sess) != 0 ||
	    dch_codex_snapshot_id(h, sess, marker, t, sizeof t, 1) != 0)
		return -1;
	if (strlen(t) >= idsz || strlen(h) >= homesz)
		return -1;
	snprintf(id, idsz, "%s", t);
	snprintf(home, homesz, "%s", h);
	return 0;
}

static int
load_codex_pid(long pid, void *arg)
{
	struct slist *sl = arg;
	char id[128], sess[600], title[600], cb[256], codexdir[1200], mk[700];
	const char *cn, *ch, *home = getenv("HOME"), *marker = NULL;
	int i, target = -1;

	if (!proc_is_codex(pid) ||
	    proc_dch_session(pid, sess, sizeof(sess)) != 0)
		return 0;
	cn = canon_name(sess, cb, sizeof(cb));
	for (i = 0; i < sl->n; i++)
		if (!sl->harness[i] && strcmp(sl->v[i], cn) == 0)
		{
			target = i;
			break;
		}
	if ((ch = getenv("CODEX_HOME")) && *ch)
		snprintf(codexdir, sizeof codexdir, "%s", ch);
	else
		snprintf(codexdir, sizeof codexdir, "%s/.codex", home);
	/* a bridged TUI's own snapshots also carry its bridge marker */
	if (proc_env_value(pid, "DCH_NATIVE_BRIDGE_ID", mk, sizeof mk) == 0 &&
	    mk[0])
		marker = mk;
	if (target < 0 ||
	    /* snapshot only: an env thread ID is inherited from a parent Codex */
	    dch_codex_snapshot_id(codexdir, sess, marker, id, sizeof(id), 0) !=
	        0 ||
	    dch_codex_thread_name(codexdir, id, title, sizeof(title)) != 0)
		return 0;
	for (char *c = title; *c; c++)
		if (*c == '\t' || *c == '\n' || *c == '\r')
			*c = ' ';
	sl->harness[target] = strdup(title);
	return 0;
}

/* A genuine live Codex process supplies DCH_SESSION; its environment or
** matching shell snapshot supplies the thread ID. The title index alone is
** never a liveness signal. */
static void
load_codex_names(struct slist *sl)
{
	const char *home = getenv("HOME");

	if (!sl->n || !home || !home[0])
		return;
#ifdef __APPLE__
	/* #892: only a process whose p_comm starts "codex" is asked for its
	** path (proc_pidpath on every pid took 7 ms). The kernel names p_comm
	** after the file exec'd, a symlink resolved (a link "cx" to a codex
	** binary runs as "codex"), cut to MAXCOMLEN: "codex-code-mode-". */
	{
		int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_ALL, 0 };
		struct kinfo_proc *kp = NULL;
		size_t len = 0, i;

		if (sysctl(mib, 4, NULL, &len, NULL, 0) == 0 &&
		    (len += len / 8 + sizeof *kp, kp = malloc(len)) &&
		    sysctl(mib, 4, kp, &len, NULL, 0) == 0)
		{
			for (i = 0; i < len / sizeof *kp; i++)
				if (!strncmp(kp[i].kp_proc.p_comm, "codex", 5) &&
				    kp[i].kp_proc.p_pid > 0 &&
				    load_codex_pid(kp[i].kp_proc.p_pid, sl))
					break;
			free(kp);
			return;
		}
		free(kp);
	}
#endif
	(void)each_pid(load_codex_pid, sl);
}

/* A session listed under exactly this name: on a case-insensitive file
** system (macOS) its socket path answers to every case variant too. */
static int
name_listed(const char *name)
{
	struct slist sl = {0};
	int k, hit = 0;

	(void)list_sessions(&sl);
	for (k = 0; k < sl.n && !hit; k++)
		hit = strcmp(sl.v[k], name) == 0;
	slist_free(&sl);
	return hit;
}

/* INFO-2 (#120): no new session or rename takes a name shaped like a live
** shell's session_id ("m" + 16 hex, in any case: QA 1.45.1 LOW-1), so
** `--xray <id> --clear` never meets a name that shadows an id. 1, the line
** printed, when refused. #162: nor a leading '-', which every verb would
** read as a flag. */
static int
refuse_id_name(const char *name)
{
	if (name[0] == '-')
	{
		fputs("dch: a session name cannot start with '-'\n", stderr);
		return 1;
	}
	if (!xr_label_id_shaped(name, strlen(name)))	/* the listing trims */
		return 0;
	fputs("dch: name looks like a session_id\n", stderr);
	return 1;
}

/* #203: a name the caller gives a new session (--spawn, --revive --as, -n) is
** one the store can hold: no '/' (a socket outside the socket dir), no
** control, at most NAME_CAP bytes. A leading '-' is refuse_id_name's. 1,
** the line printed, when refused. */
static int
refuse_path_name(const char *name)
{
	if (name[0] == '-' || name_ok(name))
		return 0;
	fputs("dch: bad session name (no '/' or control characters, at most "
	      "255 bytes)\n", stderr);
	return 1;
}

/* Write (or clear, when alias is empty) the sidecar for `name`. At most
** the 599 bytes the master reads into its record, cut on a character
** boundary (callers cut by bytes). */
static int
write_alias(const char *name, const char *alias)
{
	char ap[1200];
	size_t n = alias ? strlen(alias) : 0;

	n = dch_utf8_trim(alias, n > 599 ? 599 : n);
	if (n && xr_label_id_shaped(alias, n))
		return -2;
	if (alias_path(name, ap, sizeof(ap)) < 0)
		return -1;
	if (!n)
	{
		unlink(ap);
		return 0;
	}
	int fd = open(ap, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd < 0)
		return -1;
	(void)!write(fd, alias, n);
	(void)!write(fd, "\n", 1);
	close(fd);
	return 0;
}

/* ---- static TUI picker --------------------------------------------- */
/*
** Self-contained arrow-key picker over /dev/tty. No external deps. Keys:
**   up/down or k/j        move
**   enter                 select
**   q / esc / Ctrl-C      cancel
*/

static struct termios picker_saved_term;
static int picker_tty_fd = -1;
static int picker_term_saved;
static int picker_alt;	/* the picker (#075) is on the alternate screen */

static void
picker_restore(void)
{
	if (picker_tty_fd >= 0)
	{
		if (picker_term_saved)
			tcsetattr(picker_tty_fd, TCSANOW, &picker_saved_term);
		tty_stop_arm(-1, NULL);
		/* Cursor on + disable mouse/bracketed-paste/alt-screen we may
		** have inherited. dch itself never enables them but a previous
		** in-shell app could've. Safe to send unconditionally. Autowrap
		** back on (the picker turns it off); the alternate screen left
		** only when the picker entered it: leaving restores the saved
		** cursor, which would jump -rl's inline prompt. */
		(void)!write(picker_tty_fd,
		    "\033[?25h"
		    "\033[?1000l\033[?1002l\033[?1003l\033[?1006l\033[?1015l"
		    "\033[?2004l\033[?7h",
		    6 + 5 * 8 + 8 + 5);
		/* the kitty flags pushed on the alternate screen popped there:
		** Ghostty keeps a stack per screen (#132) */
		if (picker_alt)
			(void)!write(picker_tty_fd, "\033[<u\033[0m\033[?1049l", 16);
		picker_alt = 0;
		close(picker_tty_fd);
		picker_tty_fd = -1;
	}
}

static void
picker_sigint(int sig)
{
	(void)sig;
	xv_kill();	/* the X-ray view's children (#175) end with it */
	picker_restore();
	_exit(130);
}

/* Write fixed string; no errno fuss. */
static void
tw(int fd, const char *s)
{
	(void)!write(fd, s, strlen(s));
}

/* Erase the (header + N entries) block we drew at the bottom of the screen.
** Caller has previously written exactly `lines` lines ending with \r\n; cursor
** is on the line *after* the last entry. */
static void
picker_erase(int fd, int lines)
{
	char up[32];
	int n = snprintf(up, sizeof(up), "\033[%dA\r", lines);
	(void)!write(fd, up, n);
	for (int i = 0; i < lines; i++)
		tw(fd, "\033[2K\n");
	n = snprintf(up, sizeof(up), "\033[%dA\r", lines);
	(void)!write(fd, up, n);
}

static void
session_display_name(struct slist *sl, int i, char *out, size_t outsz)
{
	const char *dn = sl->alias[i] ? sl->alias[i] : sl->harness[i];

	if (dn)
		snprintf(out, outsz, "%s (%s)", dn, sl->v[i]);
	else
		snprintf(out, outsz, "%s", sl->v[i]);
}

/* Visible window: [top, top+win). Caller maintains top so sel stays in view. */
static void
picker_draw(int fd, const char *header, struct slist *sl, int sel,
            int top, int win)
{
	dprintf(fd, "\033[2K\033[1m%s\033[0m\r\n", header);
	int end = top + win;
	if (end > sl->n)
		end = sl->n;
	for (int i = top; i < end; i++)
	{
		char row[1300];
		session_display_name(sl, i, row, sizeof(row));
		if (i == sel)
			dprintf(fd, "\033[2K\033[7m> %s\033[0m\r\n", row);
		else
			dprintf(fd, "\033[2K  %s\r\n", row);
	}
}

static int
tty_rows(int fd)
{
	struct winsize ws;
	if (ioctl(fd, TIOCGWINSZ, &ws) == 0 && ws.ws_row > 0)
		return ws.ws_row;
	return 24;
}

/* The interactive picker (#075), defined after the history code it reads.
** 0 with the chosen session in out; 1 when none, no tty or cancelled. */
static int pick_session(const char *header, char *out, size_t outsz,
                        int opens);
static void pk_ended(const char *name, long since);

/* ---- interactive rename (alias sidecar) ---------------------------- */

/* Put the tty into the same raw mode the picker uses + hide cursor. */
static void
picker_raw_on(int fd)
{
	struct termios raw = picker_saved_term;
	raw.c_lflag &= ~(ICANON | ECHO | ISIG | IEXTEN);
	raw.c_iflag &= ~(IXON | ICRNL | INLCR | IGNCR);
	raw.c_cc[VMIN] = 1;
	raw.c_cc[VTIME] = 0;
	tcsetattr(fd, TCSANOW, &raw);
	/* a stop puts the shell's modes back first, as the attach's does
	** (QA 1.65.0 LOW-V24: dash reads its next line raw); pk_wait sets
	** raw mode again on the fg */
	tty_stop_arm(fd, &picker_saved_term);
	tty_stop_handlers();
	tw(fd, "\033[?25l"
	       "\033[?1000l\033[?1002l\033[?1003l\033[?1006l\033[?1015l"
	       "\033[?2004l");
	if (picker_alt)	/* back from prompt_line: Shift+Enter told apart */
		tw(fd, "\033[>1u");
}

/* Read one cooked line from the tty (echo on). Returns 0 with the trimmed
** line in `out` (possibly empty), -1 on EOF/error. Caller is responsible
** for re-entering raw mode afterwards. */
static int
prompt_line(int fd, const char *prompt, char *out, size_t outsz)
{
	tcsetattr(fd, TCSANOW, &picker_saved_term); /* cooked + echo */
	if (picker_alt)	/* the kitty flags off: ^D, ^U as the line editor's */
		tw(fd, "\033[<u");
	tw(fd, "\033[?25h\033[2K\r");
	tw(fd, prompt);
	ssize_t r;
	do {
		r = read(fd, out, outsz - 1);
	} while (r < 0 && errno == EINTR);
	if (r <= 0)
	{
		out[0] = '\0';
		return -1;
	}
	out[r] = '\0';
	chomp(out);
	return 0;
}

/* Interactive rename: pick a session, type a new alias, repeat until quit.
** Empty input clears the alias (reverts to the real name). */
static int
rename_sessions_interactive(void)
{
	struct slist sl = {0};
	if (list_sessions(&sl) < 0 || sl.n == 0)
	{
		fprintf(stderr, "no sessions\n");
		slist_free(&sl);
		return 0;
	}
	load_aliases(&sl);
	slist_sort(&sl);

	int fd = open("/dev/tty", O_RDWR);
	if (fd < 0)
	{
		fprintf(stderr, "dch: rename needs a terminal\n");
		slist_free(&sl);
		return 1;
	}
	if (tcgetattr(fd, &picker_saved_term) < 0)
	{
		close(fd);
		slist_free(&sl);
		return 1;
	}
	picker_tty_fd = fd;
	picker_term_saved = 1;
	signal(SIGINT, picker_sigint);
	signal(SIGTERM, picker_sigint);
	signal(SIGHUP, picker_sigint);
	picker_raw_on(fd);

	const char *header = "rename session (enter=edit, q=quit):";
	int sel = 0, top = 0, drawn = 0, prev_lines = 0;

	for (;;)
	{
		int rows = tty_rows(fd);
		int win = rows - 2;
		if (win < 1)
			win = 1;
		if (win > sl.n)
			win = sl.n;
		int lines = 1 + win;

		if (sel >= sl.n)
			sel = sl.n - 1;
		if (sel < top)
			top = sel;
		else if (sel >= top + win)
			top = sel - win + 1;

		if (drawn)
			picker_erase(fd, prev_lines);
		picker_draw(fd, header, &sl, sel, top, win);
		drawn = 1;
		prev_lines = lines;

		unsigned char c;
		ssize_t r;
		do {
			r = read(fd, &c, 1);
		} while (r < 0 && errno == EINTR);
		if (r <= 0)
			break;

		if (c == 'q' || c == 3 /*^C*/ || c == 4 /*^D*/)
			break;
		if (c == 'j')
		{
			if (sel < sl.n - 1)
				sel++;
			continue;
		}
		if (c == 'k')
		{
			if (sel > 0)
				sel--;
			continue;
		}
		if (c == 27) /* ESC / arrows */
		{
			fd_set rs;
			struct timeval tv = {0, 50 * 1000};
			FD_ZERO(&rs);
			FD_SET(fd, &rs);
			if (select(fd + 1, &rs, NULL, NULL, &tv) <= 0)
				break;
			unsigned char b1, b2;
			if (read(fd, &b1, 1) != 1 || b1 != '[')
				break;
			if (read(fd, &b2, 1) != 1)
				break;
			if (b2 == 'A' && sel > 0)
				sel--;
			else if (b2 == 'B' && sel < sl.n - 1)
				sel++;
			continue;
		}
		if (c == '\r' || c == '\n')
		{
			char prompt[700], in[600];
			int refused = 0;

			picker_erase(fd, prev_lines);
			snprintf(prompt, sizeof(prompt),
			         "new name for '%s' (empty=clear): ", sl.v[sel]);
			if (prompt_line(fd, prompt, in, sizeof(in)) == 0)
			{
				sanitize(in);
				refused = write_alias(sl.v[sel], in) == -2;
				if (!refused)
				{
					free(sl.alias[sel]);
					sl.alias[sel] = in[0] ? strdup(in) : NULL;
				}
			}
			picker_raw_on(fd);
			tw(fd, refused ? "\033[2K\rdch: name looks like a "
			   "session_id\r\n" : "\033[2K\r");
			drawn = 0; /* redraw fresh, nothing to erase */
			continue;
		}
	}

	if (drawn)
		picker_erase(fd, prev_lines);
	picker_restore();
	signal(SIGINT, SIG_DFL);
	signal(SIGTERM, SIG_DFL);
	signal(SIGHUP, SIG_DFL);
	slist_free(&sl);
	return 0;
}

/* ---- session kill --------------------------------------------------- */

/*
** Kill = SIGTERM the session's master + unlink socket file. The master runs
** as `<exe> --master-of <sock> -- <cmd...>`; a pid is signalled only when
** its argv[1..2] are exactly that, whatever the binary is called (#027) and
** whatever characters the name holds (#060) — or that socket by another
** spelling of its dir (/tmp vs /private/tmp, a symlink: #067), compared by
** realpath when argv[2] is absolute.
*/

static int
is_master_of(long pid, const char *sp)
{
	char **v = pid > 1 ? proc_argv(pid) : NULL, ra[PATH_MAX], rb[PATH_MAX];
	int ok = v && v[0] && v[1] && v[2] &&
	         strcmp(v[1], "--master-of") == 0 &&
	         (strcmp(v[2], sp) == 0 ||
	          (v[2][0] == '/' && realpath(v[2], ra) && realpath(sp, rb) &&
	           strcmp(ra, rb) == 0));

	free(v);
	return ok;
}

/* The pid at the other end of the connected local socket fd, as the kernel
** recorded it, or -1. */
long
fd_peer_pid(int fd)
{
	long pid = -1;
#if defined(LOCAL_PEERPID)
	pid_t p;
	socklen_t l = sizeof p;

	if (fd >= 0 && getsockopt(fd, SOL_LOCAL, LOCAL_PEERPID, &p, &l) == 0)
		pid = p;
#elif defined(SO_PEERCRED)
	/* struct ucred needs _GNU_SOURCE; its ABI is { pid, uid, gid }. */
	unsigned int cr[3];
	socklen_t l = sizeof cr;

	if (fd >= 0 && getsockopt(fd, SOL_SOCKET, SO_PEERCRED, cr, &l) == 0)
		pid = (long)cr[0];
#endif
	return pid;
}

/* The pid listening on sp, as the kernel recorded it, or -1. */
static long
sock_peer_pid(const char *sp)
{
	int s = control_connect_path(sp);
	long pid = fd_peer_pid(s);

	if (s >= 0)
		close(s);
	return pid;
}

#ifdef __APPLE__
/* Every pid, in *out (malloc'd, NULL when out of memory): how many. Sized
** by the kernel's count plus room for those born since, not a fixed 4096
** that missed the rest (QA 1.63.0 NIT-R6). */
static int
all_pids(int **out)
{
	int n = proc_listpids(PROC_ALL_PIDS, 0, NULL, 0) +
	        256 * (int)sizeof **out;

	if (!(*out = malloc((size_t)n)))
		return 0;
	n = proc_listpids(PROC_ALL_PIDS, 0, *out, n);
	return n > 0 ? n / (int)sizeof **out : 0;
}
#endif

/* Every process whose argv says it is the master of sp gets sig (0: none);
** how many there are. A zombie's argv is unreadable: it is not counted. */
static int
masters_of(const char *sp, int sig)
{
	int k = 0;
#ifdef __APPLE__
	int *pids, n = all_pids(&pids), i;

	for (i = 0; i < n; i++)
		if (is_master_of(pids[i], sp))
		{
			k++;
			if (sig)
				kill(pids[i], sig);
		}
	free(pids);
#else
	DIR *d = opendir("/proc");
	struct dirent *de;
	char *end;
	long pid;

	while (d && (de = readdir(d)))
		if ((pid = strtol(de->d_name, &end, 10)) > 0 && !*end &&
		    is_master_of(pid, sp))
		{
			k++;
			if (sig)
				kill((pid_t)pid, sig);
		}
	if (d)
		closedir(d);
#endif
	return k;
}

/* SIGTERM the master of sp: the socket's listener, or, when that is not one
** (dead socket, unreachable path, a stranger on it), every process whose
** argv says it is. */
static void
term_master(const char *sp)
{
	long pid = sock_peer_pid(sp);

	if (is_master_of(pid, sp))
	{
		kill((pid_t)pid, SIGTERM);
		return;
	}
	(void)masters_of(sp, SIGTERM);
}

/* mark: ".killed" (-k) or ".stopped" (--stop, which wrote it already). */
static int
end_session(const char *name, const char *mark)
{
	char sp[1100];
	session_sock_path(name, sp, sizeof(sp));
	struct stat st;
	if (stat(sp, &st) < 0 || !S_ISSOCK(st.st_mode))
	{
		fprintf(stderr, "no session: %s\n", name);
		return 1;
	}

	/* Mark the end as deliberate before the master hears of it: its
	** history record then ends "killed" or "stopped", which --revive
	** --all skips. */
	char pat[1200];
	int kfd;
	snprintf(pat, sizeof(pat), "%s%s", sp, mark);
	if ((kfd = open(pat, O_WRONLY | O_CREAT | O_NOFOLLOW, 0600)) >= 0)
		close(kfd);

	term_master(sp);

	/* Term any clients still attached. */
	DIR *d = opendir(sock_dir);
	if (d)
	{
		char prefix[600];
		snprintf(prefix, sizeof(prefix), "%s.sock.client.", name);
		size_t plen = strlen(prefix);
		struct dirent *de;
		while ((de = readdir(d)))
		{
			if (strncmp(de->d_name, prefix, plen) != 0)
				continue;
			int pid = atoi(de->d_name + plen);
			if (pid > 0)
				kill(pid, SIGTERM);
			char path[2200];
			snprintf(path, sizeof(path), "%s/%s",
			         sock_dir, de->d_name);
			unlink(path);
		}
		closedir(d);
	}

	unlink(sp);
	char ap[1200];
	if (alias_path(name, ap, sizeof(ap)) == 0)
		unlink(ap);
	/* Drop the activity + reported-state sidecars too (the master unlinks
	** them on a clean exit, but a SIGKILLed master never runs atexit). */
	char side[1300];
	if (snprintf(side, sizeof side, "%s/%s.sock.act", sock_dir, name) > 0)
		unlink(side);
	if (state_file_path(name, side, sizeof(side)) == 0)
		unlink(side);
	if (meta_file_path(name, side, sizeof(side)) == 0)
		unlink(side);
	if (snprintf(side, sizeof side, "%s/%s.sock.questions", sock_dir,
	             name) > 0)
		unlink(side);
	if (snprintf(side, sizeof side, "%s/%s.sock.questions.json", sock_dir,
	             name) > 0)
		unlink(side);
	if (snprintf(side, sizeof side, "%s/%s.sock.schedules", sock_dir,
	             name) > 0)
		unlink(side);
	/* #818: the title, version and auto-allow sidecars too; the master
	** is gone, nothing reads them (a gone .ver is how --send tells an
	** ended session); #859: the saved schedules decode. */
	static const char *const more[] = { ".title", ".ver", ".allowed",
	                                    ".memdir", ".questions.refresh",
	                                    ".schedules.state", ".xray.state",
	                                    ".xray.mem", ".perf", ".block" };
	for (size_t mi = 0; mi < sizeof more / sizeof more[0]; mi++)
		if (snprintf(side, sizeof side, "%s/%s.sock%s", sock_dir, name,
		             more[mi]) > 0)
			unlink(side);
	/* #896: the follow's saved decodes, one per set of blocks */
	for (int di = 0; di < 8; di++)
		if (snprintf(side, sizeof side, "%s/%s.sock.xray.dec.%d", sock_dir,
		             name, di) > 0)
			unlink(side);
	return 0;
}

static int
kill_session(const char *name)
{
	if (end_session(name, ".killed") != 0)
		return 1;
	printf("killed: %s\n", name);
	return 0;
}

static int
kill_all(void)
{
	struct slist sl = {0};
	int i;
	if (list_sessions(&sl) < 0 || sl.n == 0)
	{
		printf("no sessions\n");
		slist_free(&sl);
		return 0;
	}
	for (i = 0; i < sl.n; i++)
	{
		/* Skip entries that vanished between list and kill so we
		** don't spam "no session: X" on a race. */
		char sp[1100];
		snprintf(sp, sizeof(sp), "%s/%s.sock", sock_dir, sl.v[i]);
		struct stat st;
		if (stat(sp, &st) < 0 || !S_ISSOCK(st.st_mode))
			continue;
		kill_session(sl.v[i]);
	}
	slist_free(&sl);
	return 0;
}

/* ---- usage ---------------------------------------------------------- */

static void
usage(void)
{
	printf(
	    "dch " DCH_VERSION " — detachable terminal session\n"
	    "Usage:\n"
	    "  dch, dch -l      pick a session and attach (mirror)\n"
	    "  dch --           attach free auto-named session, else spawn new\n"
	    "  dch <cmd...>     attach-or-create, run cmd\n"
	    "  dch -k [name]    kill session; without name, pick interactively\n"
	    "  dch -kl          kill ALL sessions\n"
	    "  dch -ls, --ls    list local sessions (one per line)\n"
	    "  dch -lj          list sessions as name<TAB>alias<TAB>activity_epoch per line\n"
	    "  dch -a <name>    attach to a session, never create one;\n"
	    "                   host:name attaches to one on a remote host\n"
	    "  dch --host <h> -a <name>  attach to <name> on host h\n"
	    "  dch <verb> host:name ...  a control verb on a remote host (its\n"
	    "                   dch serve 1.41+): --read --send --run --keys\n"
	    "                   --follow --status -k -m -d --spawn --history\n"
	    "                   --revive --pin --unpin --forget --stop --say;\n"
	    "                   --host <h> also works (--history needs it);\n"
	    "                   exits 6 if the host lacks it, 7 if unreachable\n"
	    "  dch --cwd <dir> --spawn ...  the spawned session's start dir\n"
	    "  dch --spawn host:name --group <g> ...  in the host's group g\n"
	    "                   (its dch serve 1.202.0+ --allow-create)\n"
	    "  dch --scrollback <n>  with an attach: the last n lines of the\n"
	    "                   session's scrollback first (DCH_REPLAY_SCROLLBACK)\n"
	    "  dch --passive    with an attach: attach passive, a silent extra that\n"
	    "                   never sets the size or makes the session busy\n"
	    "  dch --hosts <h1,h2,...>   the remote hosts, [label=]host[:port],\n"
	    "                   instead of your online tailnet peers\n"
	    "  dch --put-image <host> [--json]  the image on stdin (32 MiB at\n"
	    "                   most) onto a remote host's clipboard; exits 6 if\n"
	    "                   it takes none, 7 if unreachable, 8 if too large\n"
	    "  dch --remote     with -ls, -lj, --ls-json, --history: remote rows\n"
	    "                   too, as host:name (the picker always shows them)\n"
	    "  dch -rl          interactively rename (alias) sessions\n"
	    "  dch -m <name> [alias]  set alias non-interactively (empty clears)\n"
	    "  dch -d [name]    detach all clients of session (sends SIGUSR1)\n"
	    "  dch -n <name>    override auto-name\n"
	    "  dch -f           force attach even if busy (mirror)\n"
	    "  dch -E           disable detach escape (Ctrl-\\); use -d instead\n"
	    "  dch -e <c>       set detach character (default ^\\)\n"
	    "  dch -h           this help\n"
	    "  dch -V           print version\n"
	    "  dch --build      print the build: full, or lite (no terminal mirror)\n"
	    "Agent/control verbs (no attach; safe to script):\n"
	    "  dch --spawn <name> [--size CxR] [--env K=V]... [--group <g>]\n"
	    "              [--block <type> [--block-title <text>]\n"
	    "              [--block-beside <session>]] [cmd...]\n"
	    "                                             start headless session\n"
	    "  dch --send <name> <text...>                type text into session\n"
	    "  dch --run <name> <text...>                 type text, press enter\n"
	    "  dch --keys <name> <key...>                 send keys (ctrl+c, up, f2, ...)\n"
	    "  dch --read <name> [--ansi] [--recent [N]]  print session screen\n"
	    "  dch --passive|--active <name> --pid <pid>  mark the attached client\n"
	    "                                             with that pid passive or\n"
	    "                                             active again (#566)\n"
	    "  dch --read <name> --cursor                 screen on stdout, plus\n"
	    "                                             `cursor <row> <col>\n"
	    "                                             <visible> <wrap>` (1-based)\n"
	    "                                             on stderr\n"
	    "  dch --follow <name>                        stream the screen on\n"
	    "                                             change (read-only):\n"
	    "                                             `dch-frame <len>\n"
	    "                                             <rows>x<cols> <crow>\n"
	    "                                             <ccol> <cvis>` + <len>\n"
	    "                                             bytes of --read --ansi\n"
	    "  dch --restart <name>|--all [-f]            re-exec the session's\n"
	    "                                             master onto this dch\n"
	    "                                             binary, in place; the\n"
	    "                                             program keeps running.\n"
	    "                                             --all skips sessions\n"
	    "                                             already current (-f\n"
	    "                                             restarts them anyway)\n"
	    "  dch --restart <name>|--all --include-agents [-f] [--json]\n"
	    "                                             then also restart stale\n"
	    "                                             Claude Code agents (-f:\n"
	    "                                             current ones too) run\n"
	    "                                             as the command, not\n"
	    "                                             typed into the shell;\n"
	    "                                             off by default, --all\n"
	    "                                             too; --json: NDJSON\n"
	    "  dch --respawn <name> [-- cmd...]           when the program exits,\n"
	    "                                             keep the session and\n"
	    "                                             start cmd in its place;\n"
	    "                                             no cmd = hold childless\n"
	    "                                             until a second --respawn\n"
	    "                                             brings one (one-shot)\n"
	    "  dch --respawn <name> --cancel              drop a pending respawn\n"
	    "  dch --cmd <name>                           JSON: child pid, state,\n"
	    "                                             argv, last exit status,\n"
	    "                                             output since the arm\n"
	    "  dch --wait <name> --match <str> [--timeout ms]  wait for output\n"
	    "  dch --wait <name> --state <s> [--timeout ms]    wait for state\n"
	    "  dch --status <name>                        print session state:\n"
	    "                                             working|idle|blocked|done\n"
	    "                                             (reported, else detected\n"
	    "                                             from screen, else output\n"
	    "                                             heuristic)\n"
	    "  dch --report <name> <state>                set state (optional hooks;\n"
	    "                                             `clear` reverts to auto)\n"
	    "  dch --meta <name> '<json object>'          attach metadata (status\n"
	    "                                             lines, hooks); `clear`\n"
	    "                                             drops it; shown by\n"
	    "                                             --ls-json as \"meta\"\n"
	    "  dch --history [--json]                     sessions that ended:\n"
	    "                                             name, when, how, cwd,\n"
	    "                                             command, claude session,\n"
	    "                                             pinned\n"
	    "  dch --pin|--unpin <name>... [--json]       keep a session's record\n"
	    "                                             past the 30-day prune\n"
	    "                                             (the pin follows the\n"
	    "                                             name), or stop keeping it\n"
	    "  dch --group-set <name> <group>|--auto [--json]\n"
	    "                                             set a session's picker\n"
	    "                                             group by hand, or let\n"
	    "                                             the patterns decide\n"
	    "  dch --group-rename <old> <new> [--json]\n"
	    "                                             rename a group in the\n"
	    "                                             config and every manual\n"
	    "                                             assignment\n"
	    "  dch --forget <name>... [-f] [--json]       delete ended sessions'\n"
	    "                                             records; never a live\n"
	    "                                             one, a pinned one only\n"
	    "                                             with -f\n"
	    "  dch --forget --all [--json]                delete every record\n"
	    "                                             neither live nor pinned\n"
	    "  dch --revive <name> [--as <new>] [--json]  start an ended session\n"
	    "                                             again: its cwd, its\n"
	    "                                             command, claude resumed\n"
	    "                                             and told to carry on\n"
	    "                                             (--no-message: resumed\n"
	    "                                             only, nothing typed)\n"
	    "  dch --revive --all [--json]                every session that died\n"
	    "                                             (not exit 0, -k or\n"
	    "                                             --stop)\n"
	    "                                             in the last 3 days\n"
	    "                                             after 5+ minutes;\n"
	    "                                             others by name\n"
	    "  dch --revive ... [--env K=V]... [--unset K]...\n"
	    "                                             set or drop env vars\n"
	    "                                             over the login shell's\n"
	    "                                             (local only)\n"
	    "  dch --revive|--restart --include-agents ... [--codex-drop-provider]\n"
	    "      [--codex-config K=V]...                a Codex's codex resume:\n"
	    "                                             drop its recorded\n"
	    "                                             model_provider(s) -c\n"
	    "                                             words, add -c K=V (16)\n"
	    "  dch --revive|--restart --include-agents ... [--model <m>]\n"
	    "      [--effort <e>]                         Claude's launch flags for\n"
	    "                                             the resumed Claude; no\n"
	    "                                             --effort: the one it last\n"
	    "                                             ran at\n"
	    "  dch --say <name>...|--all [--json] -- <text...>\n"
	    "                                             type a message into\n"
	    "                                             each session's Claude\n"
	    "                                             Code at an empty\n"
	    "                                             composer (busy: it is\n"
	    "                                             queued); one result\n"
	    "                                             per session: sent,\n"
	    "                                             skipped (prompt,\n"
	    "                                             draft, ...) or failed\n"
	    "  dch --view-agent <name> <id|main> [--json] switch the session's\n"
	    "                                             Claude Code view to\n"
	    "                                             subagent <id> (or main)\n"
	    "                                             via /tasks, gated like\n"
	    "                                             --say: switched,\n"
	    "                                             already_main or refused\n"
	    "  dch --stop <name>...|--all [--json]        pause each session's\n"
	    "                                             Claude Code, /exit it\n"
	    "                                             (as the command; typed\n"
	    "                                             into the shell it goes\n"
	    "                                             with the session), keep\n"
	    "                                             its resume id and\n"
	    "                                             end the session as\n"
	    "                                             \"stopped\"; dch --revive\n"
	    "                                             <name> wakes it resumed\n"
	    "  dch --stop-shell <name> <id> [--json]      end one Claude Bash\n"
	    "                                             tool shell or Monitor\n"
	    "                                             (an --ls-json shells id)\n"
	    "                                             and its tree\n"
	    "  dch --ls-json    like -lj but JSON, adds \"state\" and\n"
	    "                   \"program_status\" (OSC 7501); --remote\n"
	    "                   adds remote rows, each with a \"host\";\n"
	    "                   --follow: again, one line, on each change;\n"
	    "                   --remote --with-hosts: one object, the rows\n"
	    "                   and each remote host with its groups\n"
	    "  dch --path-use --json [--timeout <ms>] <folder>...\n"
	    "                                             which sessions still\n"
	    "                                             use each folder: by a\n"
	    "                                             current folder, shell,\n"
	    "                                             process or transcript;\n"
	    "                                             read only (60 s)\n"
	    "  dch --perf-log [--json]                    slow operations (over\n"
	    "                                             20 ms) the masters and\n"
	    "                                             clients logged, newest\n"
	    "                                             first\n"
	    "  dch --config [<key> [<value>|--unset]]     show the config file\n"
	    "                                             (path, then each key),\n"
	    "                                             one key, or set/remove\n"
	    "                                             it. Keys: auto_allow\n"
	    "                                             (the master answers\n"
	    "                                             Claude Code's plain\n"
	    "                                             permission prompts\n"
	    "                                             with Yes; not in lite),\n"
	    "                                             sidekick_pattern (the\n"
	    "                                             picker's Sidekicks\n"
	    "                                             group when the file has\n"
	    "                                             no `group = <name> =\n"
	    "                                             <regex>` line; those,\n"
	    "                                             8 at most, one tab each\n"
	    "                                             in order, a session in\n"
	    "                                             the first that matches,\n"
	    "                                             are kept, not set here;\n"
	    "                                             no group line and an\n"
	    "                                             empty sidekick_pattern:\n"
	    "                                             no group),\n"
	    "                                             picker_sort\n"
	    "                                             (activity|name),\n"
	    "                                             detach_key\n"
	    "                                             (detach|switch: what\n"
	    "                                             one Ctrl-\\ does),\n"
	    "                                             remote_hosts (off,\n"
	    "                                             or a --hosts list),\n"
	    "                                             xray_ring (shell output\n"
	    "                                             kept for X-ray, 0 to\n"
	    "                                             16M, default 2M); the\n"
	    "                                             picker's , key edits\n"
	    "                                             them too\n"
	    "  dch --shell-init zsh|bash|fish             print OSC 133 prompt\n"
	    "                                             hooks for your rc file\n"
	    "                                             (X-ray's command marks)\n"
	    "  dch --xray <n>                             the X-ray view: chapters,\n"
	    "                                             refs, on-screen hints\n"
	    "  dch --xray <n> [--clear] --json            a session's chapters as\n"
	    "                                             one JSON object; --clear\n"
	    "                                             empties a shell's ring\n"
	    "  dch --xray <n> --follow [--tasks] [--memory] [--schedules] --json\n"
	    "                                             that object, then its\n"
	    "                                             deltas as NDJSON; with\n"
	    "                                             the task, memory and\n"
	    "                                             schedule blocks and\n"
	    "                                             their deltas\n"
	    "  dch --xray <n> --ref <ref>|- [--scope session|project|all] [--full]\n"
	    "       [--budget-ms <ms>] [--no-github] --json\n"
	    "                                             one ref's mentions and\n"
	    "                                             definitions as NDJSON\n"
	    "                                             (-: read from stdin to\n"
	    "                                             its end, 5 s at most)\n"
	    "  dch --xray <n> --search <text>|- [--scope session|project|all]\n"
	    "       [--json]                              the newest 50 places a\n"
	    "                                             word or phrase was said\n"
	    "                                             (-: read from stdin to\n"
	    "                                             its end, 5 s at most);\n"
	    "                                             project|all: grouped by\n"
	    "                                             session\n"
	    "  dch --xray <n> --since <time> --json       the turns and refs since\n"
	    "                                             <time> (epoch s, ISO\n"
	    "                                             8601 UTC, <N>m|h|d),\n"
	    "                                             newest first\n"
	    "  dch --xray <n> --memory --json             its memories and\n"
	    "                                             instruction files as\n"
	    "                                             JSON lines\n"
	    "  dch --xray <n> --chapter <anchor> --json   one chapter's entries\n"
	    "                                             as one JSON object;\n"
	    "  dch --xray <n> --tasks --json              the session's task list\n"
	    "                                             as JSON lines;\n"
	    "  dch --xray <n> --schedules --json          its crons, /loop wake-up\n"
	    "                                             and Codex heartbeats as\n"
	    "                                             JSON lines;\n"
	    "  dch --xray <n> --questions --json          questions_command's open\n"
	    "                                             questions as JSON lines;\n"
	    "  dch --xray <n> --answer <qid> - --json     answer_command records\n"
	    "                                             the answer on stdin; one\n"
	    "                                             JSON result line;\n"
	    "                                             <n> as host:name runs\n"
	    "                                             on that host's dch serve\n"
	    "  dch --xray host:name --requests --json     one warm connection: X-ray\n"
	    "                                             requests as NDJSON on\n"
	    "                                             stdin, answers on stdout\n"
	    "  dch --xray --requests --json               the same for this host's\n"
	    "                                             sessions, one resident\n"
	    "                                             reader\n"
	    "  dch --agent-list [--json]                 list native Claude peers\n"
	    "  dch --agent-send <name> <message...>       message one native peer\n"
	    "  dch serve [--allow-create] [--allow-user <u>]...  serve sessions to\n"
	    "                                             the Prosper iPhone app\n"
	    "                                             over Tailscale (port\n"
	    "                                             8771; dch serve -h)\n"
	    "Env: DCH_NO_DETECT=1 disables screen-content state detection.\n"
	    "     DCH_CONFIG names the config file (else\n"
	    "     $XDG_CONFIG_HOME/dch/config, else ~/.config/dch/config).\n"
	    "     DCH_NO_HISTORY=1 at session start keeps no history record.\n"
	    "     DCH_NO_REMOTE=1 lists no remote hosts (but --hosts).\n"
	    "     DCH_NO_*: empty or 0 is off.\n"
	    "     DCH_DOUBLE_TAP_MS sets the switch double-press window\n"
	    "     (default 300; 0 disables it, one press acts at once).\n"
	    "Detach: Ctrl-\\  (or `dch -d` if the host swallows it).\n"
	    "Switch: Ctrl-\\ twice quickly — detach and pick another session.\n"
	    "        detach_key = switch swaps the two (one press: the picker).\n"
	    "Inside a session, only a pick switches the attached terminal\n"
	    "        to it; -a, -n, a command: refused, never nested.\n");
}

/* ---- subcommand: server-only sentinel ------------------------------- */
/*
** When we daemonize the master, we re-exec dch with `--master-of <sock>
** -- <cmd...>` so end_session can tell the master by its argv.
*/

static int
run_master_of(int argc, char **argv)
{
	if (argc < 1)
		return 1;
	sockname = argv[0];
	argc--; argv++;
	/* Optional "--" separator from caller's argv. */
	if (argc >= 1 && strcmp(argv[0], "--") == 0)
	{
		argc--; argv++;
	}
	if (argc < 1)
		return 1;
	if (tcgetattr(0, &orig_term) < 0)
	{
		memset(&orig_term, 0, sizeof(struct termios));
		dont_have_tty = 1;
	}
	/* Disable the default detach char; clients set their own. */
	return master_main(argv, 1, 1); /* waitattach=1, dontfork=1 */
}

/* ---- attach action -------------------------------------------------- */

/* Build a daemon-launching command vector. We fork+setsid here so the
** master survives the originating terminal closing. Returns 0 on parent
** success. */
static long long
wall_ms(void)
{
	struct timeval tv;

	gettimeofday(&tv, NULL);
	return (long long)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

/* ---- per-session memory folder (#823) ---------------------------------- */

/* The index of the entry holding the value of claude's last --settings
** after tok, before a bare --; *eq 1 for --settings=<value>. -1: none.
** shortcut: an option value that reads "--settings" counts as one, as
** dch_claude_strip's table does not know every option; upgrade when one
** turns up. */
static int
memdir_settings(char **v, int n, int tok, int *eq)
{
	int k, at = -1;

	for (k = tok + 1; k < n && strcmp(v[k], "--") != 0; k++)
		if (strcmp(v[k], "--settings") == 0 && k + 1 < n)
			at = ++k, *eq = 0;
		else if (strncmp(v[k], "--settings=", 11) == 0)
			at = k, *eq = 1;
	return at;
}

/* "\"autoMemoryDirectory\":<dir as a JSON string>", malloc'd; NULL */
static char *
memdir_pair(const char *dir)
{
	size_t ql = strlen(dir) * 6 + 3;
	char *q = malloc(ql), *o = NULL;

	if (q && dch_json_quote(q, ql, dir) != (size_t)-1 &&
	    asprintf(&o, "\"autoMemoryDirectory\":%s", q) < 0)
		o = NULL;
	free(q);
	return o;
}

int
dch_memdir_argv(char **v, int n, const char *dir, char **out, char **heap,
                const char **why)
{
	int tok = dch_claude_tok(v, n), at, eq = 0, k, m = 0;
	struct json_parser p;
	char *kv, *c, *s = NULL;
	const char *val;

	*heap = NULL;
	*why = NULL;
	memcpy(out, v, (size_t)n * sizeof *out);
	out[n] = NULL;
	if (tok >= n || !*dir)
		return n;
	if (!(kv = memdir_pair(dir)))
	{
		*why = "out of memory";
		return n;
	}
	if ((at = memdir_settings(v, n, tok, &eq)) < 0)
	{
		/* after the token: a trailing `-- <prompt>` would swallow it */
		if (asprintf(&s, "{%s}", kv) < 0)
			s = NULL, *why = "out of memory";
		else
		{
			for (k = 0; k <= tok; k++)
				out[m++] = v[k];
			out[m++] = "--settings";
			out[m++] = s;
			for (; k < n; k++)
				out[m++] = v[k];
			out[m] = NULL;
			n = m;
		}
		free(kv);
		*heap = s;
		return n;
	}
	val = v[at] + (eq ? 11 : 0);
	if (dch_json_parse(&p, val) != 0 || p.tok[0].kind != JSON_OBJECT)
		*why = "claude's --settings is no inline JSON object (a file?)";
	/* the user's own key wins: left alone */
	else if (dch_json_field(&p, 0, "autoMemoryDirectory") == -1 &&
	         (c = strrchr(v[at], '}')) &&
	         asprintf(&s, "%.*s%s%s%s", (int)(c - v[at]), v[at],
	                  p.ntok > 1 ? "," : "", kv, c) < 0)
		s = NULL, *why = "out of memory";
	dch_json_free(&p);
	free(kv);
	if (s)
		out[at] = s;
	*heap = s;
	return n;
}

void
dch_memdir_undo(char **v, const char *dir)
{
	int n, tok, at, eq = 0;
	char *kv, *pl = NULL, *c, *b;
	size_t kl;

	for (n = 0; v && v[n]; n++)
		;
	if (!v || (tok = dch_claude_tok(v, n)) >= n || !(kv = memdir_pair(dir)))
		return;
	kl = strlen(kv);
	if (asprintf(&pl, "{%s}", kv) >= 0 && tok + 2 < n &&
	    strcmp(v[tok + 1], "--settings") == 0 && strcmp(v[tok + 2], pl) == 0)
		memmove(v + tok + 1, v + tok + 3,
		        (size_t)(n - tok - 2) * sizeof *v);
	else if ((at = memdir_settings(v, n, tok, &eq)) >= 0 &&
	         (c = strrchr(v[at], '}')) && (size_t)(c - v[at]) > kl &&
	         memcmp((b = c - kl), kv, kl) == 0)
	{
		if (b[-1] == ',')
			b--;
		memmove(b, c, strlen(c) + 1);
	}
	free(pl);
	free(kv);
}

static char memdir_warn[512];	/* the last memdir_get's warning, "" none */

#ifdef HAVE_LIBGHOSTTY_VT
/* memory_dir_command is set (the agent hold, a full build only) */
static int
memdir_on(void)
{
	char cmd[1024];

	return dch_config_get("memory_dir_command", cmd, sizeof cmd) > 0 &&
	       cmd[0];
}
#endif

/* #823: memory_dir_command's folder for a launch of claude argv v[0..n) as
** dch session dname in cwd, into dir[cap]. The Claude name is v's
** -n/--name, else hint (a live or recorded explicit harness name); none:
** no call. 1: dir is set and v takes it; 0: none (no command, no claude, no
** name, an empty answer), memdir_warn set (and traced) on a failure. Never
** blocks a launch: 5 s at most (xcmd's wall), then without it. */
static int
memdir_get(char **v, int n, const char *hint, const char *dname,
           const char *cwd, char *dir, size_t cap)
{
	char cmd[1024], cname[1024] = "", **s, *h;
	const char *why = NULL;
	struct xcmd_result *res;
	struct xcmd_ctx c;
	struct stat st;
	int nm = -1;
	size_t off = 0;

	memdir_warn[0] = dir[0] = '\0';
	if (dch_config_get("memory_dir_command", cmd, sizeof cmd) <= 0 ||
	    !cmd[0] || dch_claude_tok(v, n) >= n)
		return 0;
	if ((s = calloc((size_t)n + 3, sizeof *s)))
	{
		dch_claude_strip_nm(v, n, s, 1, &nm, &off);
		if (nm >= 0)
			snprintf(cname, sizeof cname, "%s", s[nm] + off);
	}
	if (!cname[0] && hint)
		snprintf(cname, sizeof cname, "%s", hint);
	if (!cname[0] || !s || !(res = malloc(sizeof *res)))
	{
		free(s);
		return 0;
	}
	{
		char *args[] = { "--session", cname, "--dch", (char *)(uintptr_t)dname,
		                 "--cwd", (char *)(uintptr_t)cwd, NULL };

		memset(&c, 0, sizeof c);
		c.command = cmd;
		c.session = dname;
		c.cwd = cwd;
		c.agent = "claude";
		c.args = args;
		(void)xcmd_rows(XCMD_MEMDIR, &c, NULL, NULL, res);
	}
	if (res->warn[0])
		snprintf(memdir_warn, sizeof memdir_warn, "%s", res->warn);
	else if (!res->ran)
		snprintf(memdir_warn, sizeof memdir_warn, "memory_dir_command: "
		         "did not run");
	else if (!res->line[0])
		;	/* an empty answer: Claude's own folder */
	else if (!dch_utf8_ok((const unsigned char *)res->line,
	                      strlen(res->line)))
		snprintf(memdir_warn, sizeof memdir_warn, "memory_dir_command: "
		         "not valid UTF-8: %.300s", res->line);
	else if (res->line[0] != '/' || lstat(res->line, &st) != 0 ||
	         !S_ISDIR(st.st_mode) || st.st_uid != getuid() ||
	         strlen(res->line) >= cap)
		snprintf(memdir_warn, sizeof memdir_warn, "memory_dir_command: "
		         "not an absolute path to a directory of yours (no "
		         "symlink): %.300s", res->line);
	else
	{
		snprintf(dir, cap, "%s", res->line);
		(void)dch_memdir_argv(v, n, dir, s, &h, &why);
		if (!h)
			dir[0] = '\0';
		if (why)
			snprintf(memdir_warn, sizeof memdir_warn, "memory_dir_command:"
			         " not injected: %s", why);
		free(h);
	}
	free(res);
	free(s);
	if (memdir_warn[0])
		dch_trace("%s", memdir_warn);
	return dir[0] != '\0';
}

/* The hint memdir_get takes from a Claude record: its name unless Claude
** derived it; rec: a dch record, whose name_source must be there */
static const char *
memdir_hint(const char *name, const char *nsrc, int rec)
{
	return name[0] && (!rec || nsrc[0]) && strcmp(nsrc, "derived") != 0
	       ? name : NULL;
}

/* spawn_master's memdir_get hint (--revive's recorded name), and where its
** warning goes ("" none) */
static const char *spawn_mhint;
static struct dch_block spawn_block;	/* #927: the new session's marker */

static void strip_caller_agent(void);

static int
spawn_master(char *exe, const char *name, char *sockp,
             char **inner_argv)
{
	char msg[1024], md[PATH_MAX], cwd[PATH_MAX];
	size_t n = 0;
	ssize_t got;
	int fd[2], ic;
	pid_t pid;

	/* #823: the auto-memory folder, before the fork: the master takes it
	** from its env and gives it to its claude child only */
	for (ic = 0; inner_argv[ic]; ic++)
		;
	if (!getcwd(cwd, sizeof cwd) ||
	    !memdir_get(inner_argv, ic, spawn_mhint, name, cwd, md, sizeof md))
		md[0] = '\0';
	if (pipe(fd) < 0)
	{
		fprintf(stderr, "dch: pipe: %s\n", strerror(errno));
		return -1;
	}
	pid = fork();
	if (pid < 0)
	{
		fprintf(stderr, "dch: fork: %s\n", strerror(errno));
		close(fd[0]);
		close(fd[1]);
		return -1;
	}
	if (pid == 0)
	{
		/* Child: become session leader, drop tty, exec sentinel. Its
		** stdout is the status pipe: the master holds it until the
		** program is exec'd, and prints there whatever stops it. */
		setsid();
		close(fd[0]);
		dup2(fd[1], 1);
		if (fd[1] > 2)
			close(fd[1]);
		int nullfd = open("/dev/null", O_RDWR);
		if (nullfd >= 0)
		{
			dup2(nullfd, 0);
			dup2(nullfd, 2);
			if (nullfd > 2)
				close(nullfd);
		}
		/* Drop every other fd our caller left inheritable (#400): a
		** spawn from inside another session would pin its pty (and
		** hand it to the program) for this master's whole life. */
		{
			long cfd, cmax = sysconf(_SC_OPEN_MAX);

			/* shortcut: a 4096 cap on the sweep, like exec_prep */
			if (cmax < 0 || cmax > 4096)
				cmax = 4096;
			for (cfd = 3; cfd < cmax; cfd++)
				close((int)cfd);
		}
		if (md[0])
			setenv("DCH_MEMDIR", md, 1);
		else
			unsetenv("DCH_MEMDIR");
		if (spawn_block.type[0])
			setenv("DCH_SPAWN_BLOCK", dch_block_json(&spawn_block), 1);
		else
			unsetenv("DCH_SPAWN_BLOCK");
		/* Build argv: exe --master-of <sock> -- inner_argv... */
		char **av = malloc(sizeof(char *) * (ic + 5));
		int j = 0;
		av[j++] = exe;
		av[j++] = "--master-of";
		av[j++] = sockp;
		av[j++] = "--";
		int k;
		for (k = 0; k < ic; k++)
			av[j++] = inner_argv[k];
		av[j] = NULL;
		/* exe is absolute after main() resolved argv[0]; execvp only
		** matters for the bare-name fallback, when nothing on PATH
		** matched and exe is still the original argv[0]. */
		execvp(av[0], av);
		dprintf(1, "%s: %s\n", exe, strerror(errno));
		_exit(127);
	}
	dch_trace("spawn_master child=%d sock=%s", (int)pid, sockp);
	/* EOF on the status pipe: the program exec'd (or the master died,
	** which the probe below sees). Any text is why it did not start. */
	close(fd[1]);
	{
		long long left, end = wall_ms() + 10000;
		struct pollfd pf = { fd[0], POLLIN, 0 };

		for (;;)
		{
			if ((left = end - wall_ms()) <= 0)
			{
				fprintf(stderr, "dch: master did not accept "
				        "within 10s\n");
				close(fd[0]);
				return -1;
			}
			if (poll(&pf, 1, (int)left) <= 0)
				continue;
			got = read(fd[0], msg + n, sizeof msg - 1 - n);
			if (got < 0 && errno == EINTR)
				continue;
			if (got <= 0 || (n += (size_t)got) == sizeof msg - 1)
				break;
		}
	}
	close(fd[0]);
	if (n)
	{
		msg[n] = '\0';
		chomp(msg);
		fprintf(stderr, "dch: %s: %s\n", name, msg);
		return -1;
	}
	/* Parent: wait until the master accepts, so the caller's own connect
	** cannot land before bind() or between bind() and listen(). Poll on a
	** fine 5ms quantum against a 10s wall-clock cap (an iteration count
	** overran it under load): the master binds in a few ms, so a coarse
	** quantum just adds dead time to every cold start, while a slow runner
	** may need seconds to exec. The probe is a connect+close the master
	** drops as a plain EOF. Out of time is a failure (-1) with its own
	** message; the still-starting master is left alone. */
	int status = 0;
	long long end = wall_ms() + 10000;
	for (;;)
	{
		int probe = control_connect_path(sockp);
		if (probe >= 0)
		{
			close(probe);
			return 0;
		}
		if (wall_ms() >= end)
			break;
		struct timespec ts = {0, 5 * 1000 * 1000}; /* 5ms */
		nanosleep(&ts, NULL);
		pid_t r = waitpid(pid, &status, WNOHANG);
		if (r == pid)
		{
			dch_trace("spawn_master child=%d died early status=%d",
			          (int)pid, status);
			return -1;
		}
	}
	fprintf(stderr, "dch: master did not accept within 10s\n");
	return -1;
}

/* a control_connect_path EAGAIN: said by the verbs, the attach and the
** picker's status line */
#define STUCK_MSG "session %s is not accepting connections — its master " \
                  "may be stopped or wedged"
static const char stuck_fmt[] = "dch: " STUCK_MSG "\n";

static int attach_xray_view(void);
static int passive_clients_on(const char *path);
static int switch_outer(const char *in, const char *to);
static int attach_remote;	/* this attach is a host's: so is its chord's view */
/* The next attach's route as the picked row or the view is (#210), not as
** its name routes: 1 the host's, -1 local, 0 by the name. One attach. */
static int attach_route;

static int group_manual_put(const char *name, const char *g);
static char attach_group[33];	/* -n --group's, as the config spells it */

static int
do_attach(char *exe, int forced_name, int force, char **inner_argv,
          int inner_argc)
{
	/* Nesting refuse. */
	const char *nested = getenv("DCH_SESSION");
	int route = attach_route;

	attach_route = 0;
	/* #591: the terminal attached to this session switches instead, for
	** a picker's choice only (#594: -a, -n, --, a command keep the refusal) */
	if (nested && *nested && attach_end_back &&
	    switch_outer(nested, session_name) == 0)
		return 0;
	if (nested && *nested)
	{
		fprintf(stderr,
		    "dch: already inside session '%s'; nesting disabled\n",
		    nested);
		return 1;
	}

	attach_xray = attach_xray_view;	/* local and remote (#187, #189) */
	/* Remote (#087): --host names the host; else an exact local name
	** wins, and host:name is remote. */
	attach_remote = 1;	/* until the name turns out local, below */
	if (remote_host)
		return dch_remote_attach(remote_host, session_name);
	/* never with remote hosts off (#122); discovery still names hosts */
	if (remote_ok && dch_remote_on() &&
	    (route ? route > 0 && strchr(session_name, ':')
	     : name_is_remote(session_name)))
	{
		char host[512];
		char *colon = strchr(session_name, ':');

		snprintf(host, sizeof host, "%.*s", (int)(colon - session_name),
		         session_name);
		return dch_remote_attach(host, colon + 1);
	}
	attach_remote = 0;

	/* If auto-attaching and base is busy, advance to next free slot. */
	if (!forced_name && !force)
	{
		char base[512];
		snprintf(base, sizeof(base), "%s", session_name);
		int i;
		for (i = 1; i <= 999; i++)
		{
			char cand[600];
			if (i == 1)
				snprintf(cand, sizeof(cand), "%s", base);
			else
				snprintf(cand, sizeof(cand), "%s-%d",
				         base, i);
			char sp[1100];
			/* a candidate that does not fit is not free */
			if (strlen(cand) >= sizeof(session_name) ||
			    (size_t)snprintf(sp, sizeof(sp), "%s/%s.sock",
			                     sock_dir, cand) >= sizeof(sp))
				continue;
			struct stat st;
			int live;
			/* passive clients (#566) leave a session free */
			if (stat(sp, &st) != 0 || !S_ISSOCK(st.st_mode) ||
			    (live = live_clients_on(sp)) == 0 ||
			    live <= passive_clients_on(sp))
			{
				memcpy(session_name, cand, strlen(cand) + 1);
				break;
			}
		}
		if (i > 999)
		{
			fprintf(stderr,
			    "dch: 999 attached sessions for base '%s' — refusing\n",
			    base);
			return 1;
		}
	}

	if (make_sock_path(session_name) < 0)
		return 1;
	/* #203: a given name (-n, a pick) that fails name_ok creates
	** nothing; an auto-name is the caller's own and stays as it is */
	if (!attach_only && (session_name[0] == '-' ||
	                     xr_label_id_shaped(session_name,
	                                        strlen(session_name)) ||
	                     (forced_name && !name_ok(session_name))))
	{
		int probe = control_connect_path(sock_path);

		/* a session already named so is attached, by its exact name */
		if ((probe < 0 || !name_listed(session_name)) &&
		    (refuse_id_name(session_name) ||
		     refuse_path_name(session_name)))
			exit(2);	/* not 2 returned: that is ATTACH_SWITCH */
		close(probe);
	}
	{
		struct stat st;

		if (attach_only && (stat(sock_path, &st) < 0 ||
		                    !S_ISSOCK(st.st_mode)))
		{
			fprintf(stderr, "no session: %s\n", session_name);
			return 1;
		}
	}

	if (tcgetattr(0, &orig_term) < 0)
	{
		fprintf(stderr, "dch: attaching requires a terminal\n");
		return 1;
	}

	/* Hot path: if a socket node is present, attach to it directly — a single
	** connect(), no probe. attach_main() only RETURNS when connect() fails; a
	** live master never returns (it runs the session and exit()s). So a return
	** here means the node is a dead socket left by a crashed master whose
	** atexit unlink never ran — fall through and respawn. A stray non-socket
	** file (S_ISSOCK false) skips straight to the spawn path. This decides
	** spawn-vs-attach by LIVENESS (does connect() succeed?), which stat() alone
	** cannot — without it a dead socket looks attachable and a stray file makes
	** the master's bind() hit EADDRINUSE ("failed to spawn"). */
	{
	struct stat st;
	if (stat(sock_path, &st) == 0 && S_ISSOCK(st.st_mode))
	{
		dch_trace("attach hot-path sock=%s", sock_path);
		client_pidfile_create(sock_path);
		/* Returns only if connect() failed, or the user asked to
		** switch sessions — the latter is a live session, not a dead
		** socket, so it must not fall through to the respawn. */
		int rc = attach_main(1);

		if (rc == ATTACH_SWITCH || rc == ATTACH_ENDED ||
		    rc == ATTACH_TO)
			return rc;
		/* live but stuck: never respawned over (#269) */
		if (rc == 1 && errno == EAGAIN)
		{
			fprintf(stderr, stuck_fmt, session_name);
			return 1;
		}
		dch_trace("hot-path connect failed; dead socket, respawning");
	}
	}
	if (attach_only)
	{
		fprintf(stderr, "no session: %s\n", session_name);
		return 1;
	}

	/* No node, a stray non-socket file, or a dead socket: clear whatever is
	** there so bind() succeeds, then spawn a fresh master and attach. */
	unlink(sock_path);
	strip_caller_agent();
	setenv("DCH_SESSION", session_name, 1);
	{
	char *default_argv[] = { NULL, NULL };
	int rc;

	if (inner_argc == 0)
	{
		char *sh = getenv("SHELL");
		default_argv[0] = sh && *sh ? sh : "/bin/sh";
		inner_argv = default_argv;
	}
	rc = spawn_master(exe, session_name, sock_path, inner_argv);
	/* The master took DCH_SESSION with it; this client is not inside the
	** session, and a switch from it would hit the nesting refusal (#109). */
	unsetenv("DCH_SESSION");
	if (rc < 0)
	{
		fprintf(stderr, "dch: failed to spawn session\n");
		return 1;
	}
	/* #723: -n --group, only for a session this call created */
	if (attach_group[0] && group_manual_put(session_name, attach_group) < 0)
		fprintf(stderr, "dch: --group: %s\n", strerror(errno));
	}
	client_pidfile_create(sock_path);
	return attach_main(0);
}

/* do_attach(), plus the double-tap-detach session switcher: when the attached
** client returns ATTACH_SWITCH, show the same picker as `dch -l` and attach to
** whatever the user selects. Quitting the picker just ends the loop, leaving
** the previous session detached and running. picked: the first attach is
** the picker's (dch -l); a session the picker opened that ends goes back to
** it, on History (#133), where any other's end exits to the shell. */
static int
attach_with_switch(char *exe, int forced_name, int force, char **inner_argv,
                   int inner_argc, int picked)
{
	for (;;)
	{
		char chosen[sizeof session_name];
		long since = (long)time(NULL);
		int rc;

		attach_end_back = picked;
		rc = do_attach(exe, forced_name, force, inner_argv, inner_argc);
		attach_end_back = 0;
		attach_group[0] = '\0';	/* the first attach's only (#723) */
		if (rc == ATTACH_TO)
			snprintf(chosen, sizeof chosen, "%s", attach_to);
		else if (rc == ATTACH_ENDED)
			pk_ended(session_name, since);
		else if (rc != ATTACH_SWITCH)
			return rc;
		/* the picker opens on the session just left (#098) */
		else if (!remote_host)
			pk_focus(session_name);
		else if ((size_t)snprintf(chosen, sizeof chosen, "%s:%s",
		                          remote_host, session_name) < sizeof chosen)
			pk_focus(chosen);
		pk_remote = 1;
		attach_only = 0;	/* before the pick: a view's o sets it */
		if (rc != ATTACH_TO && pick_session("", chosen,
		                                    sizeof(chosen), 1) != 0)
			return 0;
		snprintf(session_name, sizeof(session_name), "%s", chosen);
		picked = 1;
		forced_name = 1;
		force = 1;
		remote_ok = 1;
		remote_host = NULL;
	}
}

/* ---- control verbs: --read --wait --keys --send --run --spawn ------- */
/*
** These open a CONTROL connection to the session master: request frames go
** out with the normal packet writer, responses come back framed as
** [type][len:2 LE][payload] (MSG_READ_DATA/READ_END/WAIT_HIT/ACK). A control
** connection never attaches, so reading a session can't perturb it.
*/

/* Inactivity deadline for --read/--keys responses. Generous: the master
** answers in microseconds; this only bounds a dead/ancient master. */
#define CTL_IDLE_MS 2000

static const char no_vt_msg[] =
    "dch: this session has no terminal mirror (dch-lite build or DCH_NO_VT)\n"
    "     — install full dch and restart the session to use this command\n";
/* A master that explicitly answers DCH_ST_UNSUP is provably old — it spoke
** the control protocol well enough to say "I don't know that verb". */
static const char old_master_msg[] =
    "dch: session master is older than this dch and does not support that\n"
    "     command — try `dch --restart <session>`; if that fails too, the\n"
    "     master predates live restart and the session must be recreated\n";
/* ctl_dead_exit's got_any==false case: total silence within CTL_IDLE_MS.
** That does NOT prove an old master — connect() succeeds via the kernel
** listen backlog even when the master never accept()s, so a wedged or
** stopped (SIGSTOP/App Nap) master looks identical on the wire. Name both
** causes instead of guessing. */
static const char no_reply_msg[] =
    "dch: session master is not answering — it may be wedged or stopped\n"
    "     (SIGSTOP, App Nap), or too old to speak this dch's control\n"
    "     protocol. Check whether its process is alive or stuck (e.g. ps)\n"
    "     before recreating anything; try `dch --restart <session>` first\n";

/* How long a connect waits on a full listen backlog: --ls-json's budget
** for a whole screen fetch (DET_DEADLINE_MS). A pending connect to a master
** that accepts, however loaded, connects at once; only a stopped or wedged
** master's full backlog waits (#265). */
#define CTL_CONNECT_MS 500

#ifdef __APPLE__
/* 1 when a unix listener of pid's has every backlog slot taken: why macOS
** refused a connect to it (#268). A master with room was refused at a node
** not its own: its own was unlinked and a dead replacement's took the name
** (QA 1.63.0 LOW-R12), which is a dead node. */
static int
backlog_full(int pid)
{
	struct socket_fdinfo si;
	struct proc_fdinfo *fd;
	int n = proc_pidinfo(pid, PROC_PIDLISTFDS, 0, NULL, 0), i, full = 0;

	if (n <= 0 || !(fd = malloc((size_t)n)))
		return 0;
	n = proc_pidinfo(pid, PROC_PIDLISTFDS, 0, fd, n) / (int)sizeof *fd;
	for (i = 0; i < n && !full; i++)
		full = fd[i].proc_fdtype == PROX_FDTYPE_SOCKET &&
		       proc_pidfdinfo(pid, fd[i].proc_fd, PROC_PIDFDSOCKETINFO,
		                      &si, sizeof si) == (int)sizeof si &&
		       si.psi.soi_kind == SOCKINFO_UN &&
		       (si.psi.soi_options & SO_ACCEPTCONN) &&
		       si.psi.soi_qlen >= si.psi.soi_qlimit;
	free(fd);
	return full;
}

/* A refused socket node is a stuck master's when a process whose argv says
** it is that node's master has a full listener (#268). One pass over every
** process's argv serves each node refused within CTL_CONNECT_MS: a pass per
** node made --ls-json pay 60 ms for each dead one (QA 1.63.0 LOW-R13).
** shortcut: a master born after the pass reads as dead until it expires;
** only one between its bind() and listen() can be refused that young. */
static int
stuck_master(const char *path)
{
	static int *pid, n;
	static char **arg;	/* each one's argv[2], by realpath when absolute */
	static long long at;
	long long now = wall_ms();
	char **v, rp[PATH_MAX], ra[PATH_MAX];
	const char *p = realpath(path, rp) ? rp : path;
	int i, k;

	if (!pid || now < at || now - at > CTL_CONNECT_MS)
	{
		for (i = 0; i < n; i++)
			free(arg[i]);
		free(arg);
		free(pid);
		n = all_pids(&pid);
		arg = pid ? malloc((size_t)n * sizeof *arg + 1) : NULL;
		for (i = k = 0; arg && i < n; i++)
		{
			v = pid[i] > 1 ? proc_argv(pid[i]) : NULL;
			if (v && v[0] && v[1] && v[2] &&
			    strcmp(v[1], "--master-of") == 0 &&
			    (arg[k] = strdup(v[2][0] == '/' && realpath(v[2], ra)
			                     ? ra : v[2])))
				pid[k++] = pid[i];
			free(v);
		}
		n = arg ? k : 0;
		at = now;
		dch_trace("master scan: %d masters", n);
	}
	for (i = 0; i < n; i++)
		if ((strcmp(arg[i], path) == 0 || strcmp(arg[i], p) == 0) &&
		    backlog_full(pid[i]))
			return 1;
	return 0;
}
#endif

/* -1 with errno EAGAIN: a listener is there, but its backlog stayed full
** for CTL_CONNECT_MS (Linux). macOS refuses that connect at once, as it
** does a dead master's socket: there a refused socket node whose master's
** argv still names it and whose listener is full is the same stuck master
** (#268, stuck_master). That is a live,
** stuck master, never a dead socket to unlink or revive over. */
int
control_connect_path(const char *path)
{
	struct sockaddr_un sa;
	/* Linux bounds a unix connect's wait for backlog room by SO_SNDTIMEO */
	struct timeval tv = {0, CTL_CONNECT_MS * 1000}, t0 = {0, 0};
	size_t l;
	int s, e;

	if (strlen(path) > sizeof(sa.sun_path) - 1)
	{
		errno = ENAMETOOLONG;	/* never a stale EAGAIN */
		return -1;
	}
	s = socket(PF_UNIX, SOCK_STREAM, 0);
	if (s < 0)
		return -1;
	memset(&sa, 0, sizeof(sa));
	sa.sun_family = AF_UNIX;
	/* #892: a socket of sock_dir by its resolved dir when that fits */
	l = strlen(sock_dir);
	if (strncmp(path, sock_dir, l) || path[l] != '/' ||
	    snprintf(sa.sun_path, sizeof sa.sun_path, "%s%s", sock_dirf(),
	             path + l) >= (int)sizeof sa.sun_path)
		strcpy(sa.sun_path, path);
	(void)setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
	if (connect(s, (struct sockaddr *)&sa, sizeof(sa)) < 0)
	{
		/* EINTR comes only from that wait: a full backlog too */
		e = errno == EINTR ? EAGAIN : errno;
#ifdef __APPLE__
		struct stat st;

		/* only after a refusal of a socket node: off the common path */
		if (e == ECONNREFUSED && lstat(path, &st) == 0 &&
		    S_ISSOCK(st.st_mode) && stuck_master(path))
			e = EAGAIN;
#endif
		close(s);
		errno = e;
		return -1;
	}
	(void)setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &t0, sizeof t0);
	return s;
}

static int
control_connect(const char *name, int quiet)
{
	int s, e;

	if (make_sock_path(name) < 0)
		return -1;
	s = control_connect_path(sock_path);
	e = errno;
	if (s < 0 && e == EAGAIN)
		fprintf(stderr, stuck_fmt, name);
	else if (s < 0 && !quiet)
		fprintf(stderr, "dch: no session: %s\n", name);
	errno = e;
	return s;
}

static void
send_ctl(int s, unsigned char type, const void *payload, size_t len)
{
	struct packet pkt;

	memset(&pkt, 0, sizeof(pkt));
	pkt.type = type;
	pkt.len = (unsigned short)len;
	if (len)
		memcpy(pkt.u.buf, payload, len);
	write_packet_or_fail(s, &pkt);
}

/* Reassembly state for master->client response frames. */
struct ctl_reader
{
	unsigned char buf[PKT_HDR + PKT_MAX];
	size_t fill;
	int got_any; /* any bytes ever (old-master detection) */
	int eof;     /* the peer hung up (EOF or a read error), not silence */
};

/* Next response frame. Returns 1 (frame), 0 (idle_ms of silence), -1 (EOF /
** error). The deadline is INACTIVITY-based: every received byte resets it,
** so a large response streaming slowly never false-trips. */
static int
ctl_next_frame(int s, struct ctl_reader *r, int idle_ms,
               unsigned char *type, unsigned char *payload, unsigned int *len)
{
	for (;;)
	{
		if (r->fill >= PKT_HDR)
		{
			unsigned int flen = (unsigned int)r->buf[1] |
			                    ((unsigned int)r->buf[2] << 8);
			unsigned int plen =
			    (r->buf[0] == MSG_READ_DATA ||
			     r->buf[0] == MSG_WAIT_HIT ||
			     r->buf[0] == MSG_READ_CURSOR ||
			     r->buf[0] == MSG_READ_META ||
			     r->buf[0] == MSG_CMD_STAT ||
			     r->buf[0] == MSG_CMD_STATUS ||
			     r->buf[0] == MSG_RING_HDR) ? flen : 0;

			if (plen > PKT_MAX)
				return -1; /* corrupt */
			if (r->fill >= PKT_HDR + plen)
			{
				*type = r->buf[0];
				*len = flen;
				if (plen)
					memcpy(payload, r->buf + PKT_HDR, plen);
				memmove(r->buf, r->buf + PKT_HDR + plen,
				        r->fill - PKT_HDR - plen);
				r->fill -= PKT_HDR + plen;
				return 1;
			}
		}

		struct pollfd pfd = { s, POLLIN, 0 };
		int rc = poll(&pfd, 1, idle_ms);
		if (rc == 0)
			return 0;
		if (rc < 0)
		{
			if (errno == EINTR)
				continue;
			return -1;
		}
		ssize_t n = read(s, r->buf + r->fill,
		                 sizeof(r->buf) - r->fill);
		if (n <= 0)
		{
			r->eof = 1;
			return -1;
		}
		r->fill += (size_t)n;
		r->got_any = 1;
	}
}

/* Map a READ_END/ACK status to an exit code + message. */
static int
ctl_status_exit(unsigned int status)
{
	switch (status)
	{
	case DCH_ST_OK:
		return 0;
	case DCH_ST_NOVT:
		fputs(no_vt_msg, stderr);
		return 3;
	case DCH_ST_TRUNC:
		fprintf(stderr, "dch: response truncated (over 2MB), "
		        "tail kept\n");
		return 0;
	case DCH_ST_BUSY:
		fprintf(stderr, "dch: session output queue busy, retry\n");
		return 1;
	case DCH_ST_UNSUP:
		fputs(old_master_msg, stderr);
		return 1;
	default:
		fprintf(stderr, "dch: session terminal mirror error\n");
		return 1;
	}
}

static int
ctl_dead_exit(struct ctl_reader *r, const char *verb)
{
	if (!r->got_any)
		fputs(no_reply_msg, stderr);
	else
		fprintf(stderr, "dch: truncated %s response\n", verb);
	return 1;
}

/* #591: a picker inside session `in` chose `to`. MSG_SWITCH asks in's master
** to hand the name to the terminal attached there, which leaves in for to.
** 0 when a client took it; -1 (no attached switchable client, a passive or
** remote one only, an older master) keeps the nesting refusal. */
static int
switch_outer(const char *in, const char *to)
{
	unsigned char payload[PKT_MAX], type;
	struct ctl_reader r = {0};
	unsigned int len;
	size_t n = strlen(to);
	int s, rc;

	if (strcmp(in, to) == 0)
		return 0;	/* already there */
	if (!n || n >= sizeof attach_to || make_sock_path(in) < 0 ||
	    (s = control_connect_path(sock_path)) < 0)
		return -1;
	send_ctl(s, MSG_SWITCH, to, n);
	rc = ctl_next_frame(s, &r, CTL_IDLE_MS, &type, payload, &len);
	close(s);
	return rc > 0 && type == MSG_ACK && len == DCH_ST_OK ? 0 : -1;
}

/* ---- Built-in agent-state detection (--status/--wait/--ls-json) ----
**
** Classifies the session's visible screen against a small table of UI
** strings the popular agent harnesses paint (permission prompts, "esc to
** interrupt" footers, spinner glyphs). Runs client-side over the existing
** MSG_READ protocol: zero master changes, so running sessions gain
** detection on a plain binary update. Any failure — lite/no-mirror
** master, busy, timeout, truncation, old master — silently falls back to
** the activity heuristic. DCH_NO_DETECT=1 disables detection. */

#define DET_CAP           (128 * 1024) /* tail-kept screen buffer */
#define DET_LINES         20           /* bottom non-empty lines scanned */
#define DET_DEADLINE_MS   500          /* wall-clock cap per fetch */
#define DET_WORK_ACT_SECS 30           /* "working" needs output this new */

/* Fetch the visible screen (plain, or with SGR when ansi) into buf (cap
** bytes + NUL). Keeps the TAIL when the stream exceeds cap — detection
** reads bottom lines (the master itself tail-caps at 2MB). The deadline is wall-clock:
** ctl_next_frame's timeout is inactivity-based, and a master trickling
** bytes must not stall --ls-json. flags: DCH_READ_F_* (0: a 4-byte request).
** st, when set: the reply's DCH_ST_*, -1 when none came (timeout, hang-up).
** Returns content length, -1 on any failure, -2 no mirror. */
static int
fetch_screen(const char *path, char *buf, size_t cap, int deadline_ms,
             int ansi, unsigned int flags, int *st)
{
	unsigned char req[5], payload[PKT_MAX], type;
	struct ctl_reader r = {0};
	struct timeval t0, now;
	unsigned int len;
	size_t used = 0;
	int s, rc;

	if (st)
		*st = -1;
	if (cap < PKT_MAX)
		return -1;
	s = control_connect_path(path);
	if (s < 0)
		return -1;
	req[0] = ansi ? DCH_READ_ANSI : DCH_READ_PLAIN;
	req[1] = DCH_READ_VISIBLE;
	req[2] = req[3] = 0;
	req[4] = (unsigned char)flags;
	send_ctl(s, MSG_READ, req, flags ? 5 : 4);
	gettimeofday(&t0, NULL);
	for (;;)
	{
		int left;

		gettimeofday(&now, NULL);
		left = deadline_ms -
		       (int)((now.tv_sec - t0.tv_sec) * 1000 +
		             (now.tv_usec - t0.tv_usec) / 1000);
		if (left <= 0)
			break;
		rc = ctl_next_frame(s, &r, left, &type, payload, &len);
		if (rc <= 0)
			break;
		if (type == MSG_READ_DATA)
		{
			/* len <= PKT_MAX <= cap: one frame never overflows buf */
			if (used + len > cap)
			{
				size_t drop = used + len - cap;
				memmove(buf, buf + drop, used - drop);
				used -= drop;
			}
			memcpy(buf + used, payload, len);
			used += len;
		}
		else if (type == MSG_READ_END)
		{
			close(s);
			if (st)
				*st = (int)len;
			if (len == DCH_ST_NOVT)
				return -2;
			if (len != DCH_ST_OK && len != DCH_ST_TRUNC)
				return -1;
			buf[used] = '\0';
			return (int)used;
		}
		else
			break; /* protocol violation */
	}
	close(s);
	return -1;
}

/* One rule: ANDed lowercase substrings (s2 optional). OR variants are
** separate rows. Strings are facts about the harnesses' own UIs (herdr
** is prior art for the approach; nothing is ported from it — AGPL).
** A leading '^' on s1 makes a line rule: only a line that starts with s1
** (after leading blanks) and contains s2 (if any) matches — the footer
** itself, not prose that quotes it. Any length: while background agents run, the
** footer runs to the screen width. A leading '$' on s1 makes a last-row
** rule: the last non-blank line contains s1 and s2. An s2 led by '$' must
** end its line, after a " (" on it (a busy row's parenthesis). */
struct det_rule
{
	const char *s1, *s2;
};

/* Screen shows history, not live state — abort detection entirely. */
static const struct det_rule det_suppress[] = {
	{ "showing detailed transcript", 0 },              /* claude ctrl-o */
	{ "pgup/pgdn to", "q to quit" },                   /* codex pager   */
	{ "$pgup/pgdn/", "close" },     /* codex 0.167 pager, its footer */
};
/* Waiting on a human. Checked before working: a stale spinner must not
** mask a live permission prompt. */
static const struct det_rule det_blocked[] = {
	{ "do you want to proceed?", 0 },                  /* claude,gemini */
	{ "enter to select", "esc to cancel" },            /* claude forms  */
	{ "^esc to cancel", "tab to amend" },              /* claude perms  */
	/* plan approval ("Ready to code?"): no esc footer; the question's
	** start, as it wraps at its end under ~90 columns */
	{ "^claude has written up a plan", 0 },            /* claude plan   */
	{ "^background work is running", 0 },              /* claude /exit  */
	/* codex 0.167 approvals (exec, patch, network, permissions, MCP) */
	{ "^press enter to confirm or esc to cancel", 0 },
	{ "^enter to submit | esc to cancel", 0 },  /* codex MCP form   */
	{ "enter to submit answer", 0 },                   /* codex forms   */
	{ "enter to submit all", 0 },                      /* codex forms   */
	{ "^trust this folder?", 0 },               /* codex startup    */
	{ "^hooks need review", 0 },                /* codex startup    */
	{ "^working directory \xc2\xb7 resume", 0 },  /* codex resume */
	{ "allow command?", 0 },        /* codex before 0.167 (not in it) */
	{ "permission required", 0 },                      /* opencode      */
	{ "waiting for approval", 0 },                     /* cursor        */
	{ "waiting for user confirmation", 0 },            /* gemini        */
	{ "allow execution", 0 },                          /* gemini        */
	{ "run this command?", 0 },                        /* cursor        */
	{ "proceed (y)", 0 },                              /* cursor        */
};
/* Busy right now (footer hints; spinner handled separately). */
static const struct det_rule det_working[] = {
	{ "esc to interrupt", 0 },                 /* claude,codex,opencode */
	{ "^\xe2\x80\xa2 ", "$ to interrupt)" },  /* codex busy row, any key */
	{ "ctrl+c to interrupt", 0 },                      /* opencode      */
};

/* Does [p, q) contain s? */
static int
det_in(const char *p, const char *q, const char *s)
{
	size_t n = strlen(s);

	for (; (size_t)(q - p) >= n; p++)
		if (!memcmp(p, s, n))
			return 1;
	return 0;
}

/* Line rule r ('^' or '$' s1) against the lines of hay. */
static int
det_line(const struct det_rule *r, const char *hay)
{
	const char *p = hay, *e, *nl, *q, *s1 = r->s1 + 1, *s2 = r->s2;
	size_t n;
	int m, last = 0;

	while (*p)
	{
		/* the loop ends on strchr's NULL, not on *e: the analyzer
		** cannot see that p + strlen(p) points at a NUL */
		nl = strchr(p, '\n');
		e = nl ? nl : p + strlen(p);
		q = e;
		while (p < e && (*p == ' ' || *p == '\t'))
			p++;
		while (q > p && (q[-1] == ' ' || q[-1] == '\t' ||
		                 q[-1] == '\r'))
			q--;
		if (p < q)
		{
			m = *r->s1 == '^' ? !strncmp(p, s1, strlen(s1))
			                  : det_in(p, q, s1);
			if (m && s2 && *s2 == '$')
				m = (n = strlen(s2 + 1)) <= (size_t)(q - p) &&
				    !memcmp(q - n, s2 + 1, n) &&
				    det_in(p, q - n, " (");
			else if (m && s2)
				m = det_in(p, q, s2);
			if (m && *r->s1 == '^')
				return 1;
			last = m;
		}
		if (!nl)
			break;
		p = nl + 1;
	}
	return last && *r->s1 == '$';
}

static int
det_match(const struct det_rule *t, size_t n, const char *hay)
{
	size_t i;
	for (i = 0; i < n; i++)
		if (t[i].s1[0] == '^' || t[i].s1[0] == '$' ?
		    det_line(&t[i], hay) :
		    strstr(hay, t[i].s1) &&
		    (!t[i].s2 || strstr(hay, t[i].s2)))
			return 1;
	return 0;
}

/* TUI spinner glyphs (the 10-frame braille set harnesses animate; the
** whole U+2800 block would false-positive on progress bars/sparklines).
** Counts only at the start of a line — after whitespace/box-drawing —
** and followed by space or line end. Scans raw bytes; the ASCII fold
** never touches multibyte sequences. */
static int
det_spinner(const char *scr)
{
	/* U+280B U+2819 U+2839 U+2838 U+283C U+2834 U+2826 U+2827 U+2807
	** U+280F -> UTF-8 E2 A0 <third byte>: */
	static const unsigned char third[] = {
		0x8B, 0x99, 0xB9, 0xB8, 0xBC, 0xB4, 0xA6, 0xA7, 0x87, 0x8F
	};
	const unsigned char *p = (const unsigned char *)scr;
	int at_start = 1;

	while (*p)
	{
		if (*p == '\n')
		{
			at_start = 1;
			p++;
			continue;
		}
		if (at_start)
		{
			if (*p == ' ' || *p == '\t')
			{
				p++;
				continue;
			}
			/* skip box-drawing U+2500-U+257F (e.g. table edges) */
			if (p[0] == 0xE2 && (p[1] == 0x94 || p[1] == 0x95) &&
			    p[2])
			{
				p += 3;
				continue;
			}
			if (p[0] == 0xE2 && p[1] == 0xA0 && p[2])
			{
				size_t k;
				for (k = 0; k < sizeof(third); k++)
					if (p[2] == third[k] &&
					    (p[3] == ' ' || p[3] == '\n' ||
					     p[3] == '\0'))
						return 1;
			}
			at_start = 0;
		}
		p++;
	}
	return 0;
}

/* The last DET_LINES non-empty lines of screen text raw[0..n), folded to
** lowercase ASCII (UTF-8 bytes untouched), or NULL. Caller frees. */
static char *
tail_fold(const char *raw, size_t n)
{
	const char *end, *p;
	char *fold;
	size_t rl, k;
	int lines;

	end = raw + n;
	p = end;
	lines = 0;
	while (p > raw && lines < DET_LINES)
	{
		const char *ls = p, *q;
		int nonblank = 0;

		while (ls > raw && ls[-1] != '\n')
			ls--;
		for (q = ls; q < p; q++)
			if (*q != ' ' && *q != '\t' && *q != '\n')
			{
				nonblank = 1;
				break;
			}
		if (nonblank)
			lines++;
		p = ls > raw ? ls - 1 : raw;
	}
	rl = (size_t)(end - p);
	fold = malloc(rl + 1);
	if (!fold)
		return NULL;
	for (k = 0; k < rl; k++)
	{
		char c = p[k];
		if (c == '\0')
			c = ' ';
		/* explicit ASCII fold: tolower() is locale-dependent and UB
		** on negative char; this leaves UTF-8 bytes untouched */
		fold[k] = (c >= 'A' && c <= 'Z') ? c + 32 : c;
	}
	fold[rl] = '\0';
	return fold;
}

static int scr_dead;	/* the last screen_tail got no answer (#556) */
/* #892: while scr_keep, one --ls-json row's screen is fetched once (its
** agents count and its state read the same screen); ls_row clears it */
static int scr_keep, scr_kn;
static char *scr_kraw, scr_kpath[1100];
static char scr_ask[256];	/* #920: scr_ask_note */
static int scr_ask_kind;
static int scr_foot;	/* #923: that screen ends in a prompt's hints (det_foot) */
static void scr_ask_note(char *fold, const char *rtail);

/* The last DET_LINES non-empty visible lines, folded (tail_fold), or NULL
** when there is no screen. *novt is set when the master has no terminal
** mirror. Caller frees. */
static char *
screen_tail(const char *path, int *novt)
{
	char *raw, *fold;
	int n;

	*novt = 0;
	scr_ask_kind = scr_foot = 0, scr_ask[0] = '\0';
	if (scr_keep && scr_kraw && !strcmp(path, scr_kpath))
		n = scr_kn, raw = NULL;
	else if (!(raw = malloc(DET_CAP + 1)))
		return NULL;
	else
		n = fetch_screen(path, raw, DET_CAP, DET_DEADLINE_MS, 0, 0, NULL);
	scr_dead = n == -1;
	if (raw && scr_keep && snprintf(scr_kpath, sizeof scr_kpath, "%s", path)
	                       < (int)sizeof scr_kpath)
	{
		free(scr_kraw);
		scr_kraw = raw, scr_kn = n;
	}
	else if (!raw)
		raw = scr_kraw;
	if (n <= 0)
	{
		*novt = n == -2;
		if (raw != scr_kraw)
			free(raw);
		return NULL;
	}
	fold = tail_fold(raw, (size_t)n);
	if (fold)	/* #920: fold is raw's tail, byte for byte */
		scr_ask_note(fold, raw + n - strlen(fold));
	if (raw != scr_kraw)
		free(raw);
	return fold;
}

static int
is_rule(const char *l)
{
	while (*l == ' ')
		l++;
	return strncmp(l, "\xe2\x94\x80", 3) == 0;
}

/* The composer: the bottom-most row that starts with "❯", or "!" in bash
** mode (then a space, an NBSP or the end of the row) right under a "─" rule
** and running down to the next rule, its wrapped rows indented. Returns
** that row, *end = the closing rule; NULL when there is none. A permission
** prompt's "❯ 1. Yes" is indented and has no closing rule, so it never
** reads as one. */
static char *
composer_find(char *txt, char **end)
{
	char *ls, *nx, *comp = NULL, *prev = NULL;

	for (ls = txt; ls; prev = ls, ls = nx)
	{
		char *l, *g;

		nx = strchr(ls, '\n');
		nx = nx ? nx + 1 : NULL;
		g = ls + (*ls == '!' ? 1 : 3);
		if (!prev || !is_rule(prev) ||
		    (*ls != '!' && strncmp(ls, "\xe2\x9d\xaf", 3)) ||
		    !(*g == ' ' || *g == '\n' || *g == '\0' ||
		      strncmp(g, "\xc2\xa0", 2) == 0))
			continue;
		for (l = nx; l && !is_rule(l) && (*l == ' ' || *l == '\n'); )
		{
			l = strchr(l, '\n');
			l = l ? l + 1 : NULL;
		}
		if (l && is_rule(l))
		{
			comp = ls;
			*end = l;
		}
	}
	return comp;
}

/* Codex's composer (#658, spec A1): the bottom-most row starting "› "
** (blanks before it allowed), its wrapped rows indented two, up to the
** footer ("context left", "for shortcuts") or the first row that is not
** one. Returns the "›", *end where it ends; NULL none. An approval list's
** "› 1. Yes" matches too: callers check for dialogs first. */
static char *
codex_composer_find(char *txt, char **end)
{
	char *ls, *nx, *comp = NULL, *g;
	size_t w;

	for (ls = txt; ls; ls = nx)
	{
		nx = strchr(ls, '\n');
		nx = nx ? nx + 1 : NULL;
		g = ls + strspn(ls, " ");
		if (strncmp(g, "\xe2\x80\xba ", 4) == 0)
			comp = g;
	}
	if (!comp)
		return NULL;
	for (ls = comp; (nx = strchr(ls, '\n')); ls = nx)
	{
		char keep;
		int stop;

		nx++;
		w = strcspn(nx, "\n");
		keep = nx[w];
		nx[w] = '\0';	/* the row alone, for strstr */
		stop = strncmp(nx, "  ", 2) || !nx[strspn(nx, " ")] ||
		       strstr(nx, "context left") || strstr(nx, "for shortcuts");
		nx[w] = keep;
		if (stop)
			break;
	}
	*end = nx ? nx : ls + strlen(ls);
	return comp;
}

/* A blocker phrase on folded screen text. Claude Code's composer ("❯")
** and Codex's ("› ", not a dialog's "› 1." option) give way to a live
** prompt or form, so with a composer on screen only the rows below it
** count: text above it is transcript, and a reply quoting "Do you want to
** proceed?" is not a prompt. No composer (a dialog, another harness): the
** whole text counts. */
static char *
det_from(char *fold)
{
	char *end, *c, *from = fold;

	if (composer_find(fold, &end))
		from = end;
	else if ((c = codex_composer_find(fold, &end)) &&
	         !(c[4] >= '0' && c[4] <= '9' &&
	           c[4 + strspn(c + 4, "0123456789")] == '.'))
		from = end;
	return from;
}

/* #920: Claude Code's folder-trust prompt (2.1.355's strings: "Trust this
** folder?", "Trust this repository?", "Trust this repository and your home
** folder?", "Add and trust this folder?") and its model switch on a
** resumed conversation ("Switch model?" ... "the full history gets
** re-read"): the question alone on its row, then a "Yes..." and a
** "No..." option row (caret and "N." number optional) within ASK_ROWS rows
** below it. Enter or Esc answers
** either (the trust prompt's default, "No, exit", ends the session), so it
** waits for a human. Case-blind (folded or raw text): ask_kind's index,
** qs (when set) the question row, trimmed; 0 none. #933: a trust question
** may wrap over two rows, qs[0] and qs[1], only with foot, the caret row of
** the hints line below (det_foot), in its options: so it blocks nothing
** det_foot does not. */
#define ASK_ROWS 12
static const char *const ask_kind[] = { "", "trust", "model_switch",
                                        "resume_summary" };

/* p past blanks and a frame's "│"; caret too: a "❯"/"›"/">" */
static const char *
ask_skip(const char *p, const char *e, int caret)
{
	for (;;)
		if (p < e && (*p == ' ' || *p == '\t'))
			p++;
		else if (e - p >= 3 && (!memcmp(p, "\xe2\x94\x82", 3) ||
		                        (caret && (!memcmp(p, "\xe2\x9d\xaf", 3) ||
		                                   !memcmp(p, "\xe2\x80\xba", 3)))))
			p += 3;
		else if (caret && p < e && *p == '>')
			p++;
		else
			return p;
}

/* An option row's text: p past a selection caret ("❯"/"›"/">") and an "N."
** number, both optional: in 2.1.355 the trust prompt's rows are bare ("❯
** No, exit"), the model switch's numbered ("❯ 1. Yes, switch to ...")
** (#920). e when a number has no ".". */
static const char *
ask_text(const char *p, const char *e)
{
	const char *d;

	p = ask_skip(p, e, 1);
	for (d = p; p < e && *p >= '0' && *p <= '9'; p++)
		;
	if (p == d)
		return p;
	return p < e && *p == '.' ? ask_skip(p + 1, e, 0) : e;
}

/* [p, e) an option row: 1 "Yes...", 2 "No...", else 0 */
static int
ask_opt(const char *p, const char *e)
{
	p = ask_text(p, e);
	if (e - p >= 3 && !strncasecmp(p, "yes", 3) &&
	    (e - p == 3 || !isalpha((unsigned char)p[3])))
		return 1;
	if (e - p >= 2 && !strncasecmp(p, "no", 2) &&
	    (e - p == 2 || !isalpha((unsigned char)p[2])))
		return 2;
	return 0;
}

struct ask_part
{
	const char *p;
	size_t n;
};

static int
det_ask(const char *txt, const char *foot, struct ask_part qs[2])
{
	const char *p = txt, *e, *nl;
	/* the question, the hit's, and a row that may be a first half */
	struct ask_part q[2] = {{0}}, hq[2] = {{0}}, w = {0};
	int k = 0, hit = 0, seen = 0, rows = 0, o, trust, end;

	for (; *p; p = nl + 1)
	{
		nl = strchr(p, '\n');
		e = nl ? nl : p + strlen(p);
		while (e > p && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r'))
			e--;
		p = ask_skip(p, e, 0);
		if (e - p >= 3 && !memcmp(e - 3, "\xe2\x94\x82", 3))	/* "│" */
			for (e -= 3; e > p && e[-1] == ' '; e--)
				;
		trust = !strncasecmp(p, "trust ", 6) ||
		        !strncasecmp(p, "add and trust ", 14);
		end = p < e && e[-1] == '?';
		if (end && e - p <= 200 &&
		    (trust ||
		     (e - p == 13 && !strncasecmp(p, "switch model?", 13))))
		{
			k = p[0] == 's' || p[0] == 'S' ? 2 : 1;
			q[0].p = p, q[0].n = (size_t)(e - p);
			q[1].n = 0, seen = rows = 0;
		}
		else if (end && foot && w.p && w.n + 1 + (size_t)(e - p) <= 200)
		{
			k = 1;
			q[0] = w;
			q[1].p = p, q[1].n = (size_t)(e - p), seen = rows = 0;
		}
		else if (k && p < e && ++rows <= ASK_ROWS &&
		         (o = ask_opt(p, e)) && (seen |= o) == 3)
		{
			if (!q[1].n || (foot && foot > q[1].p && foot <= p))
				hit = k, memcpy(hq, q, sizeof hq);
			k = 0;
		}
		w.p = trust && p < e && !memchr(p, '?', (size_t)(e - p))
		      ? p : NULL;
		w.n = (size_t)(e - p);
		if (!nl)
			break;
	}
	if (hit && qs)
		memcpy(qs, hq, sizeof hq);
	return hit;
}

/* A whole hint of the "·"-separated hints line b? */
static int
foot_hint(const char *b, const char *hint)
{
	const char *p, *q;

	for (p = b; (p = strstr(p, hint)); p++)
	{
		q = p + strlen(hint);
		if ((p == b || (p - b >= 3 && !memcmp(p - 3, "\xc2\xb7 ", 3))) &&
		    (!*q || !strncmp(q, " \xc2\xb7", 3)))
			return 1;
	}
	return 0;
}

/* #923: any other Claude Code prompt, by what they share: the last non-empty
** row is the hints line "enter to confirm · esc to cancel" (other hints
** may stand beside them; word-wrapped over up to FOOT_ROWS rows on a
** narrow screen), and at most ASK_ROWS rows above it an option row holds
** the caret, indented: a shell prompt's "❯" is at column 0. Prose or a
** command's output that quotes the hints has no such row. txt is folded.
** That caret row, NULL none. */
#define FOOT_ROWS 4
static const char *
det_foot(const char *txt)
{
	const char *e = txt + strlen(txt), *ls, *p, *q;
	char b[512] = "", t[512];
	int rows = 0, up = 0, hit = 0;

	for (; e > txt; e = ls > txt ? ls - 1 : txt)
	{
		for (ls = e; ls > txt && ls[-1] != '\n'; ls--)
			;
		for (p = ls; p < e && (*p == ' ' || *p == '\t'); p++)
			;
		for (q = e; q > p && (q[-1] == ' ' || q[-1] == '\t' ||
		                      q[-1] == '\r'); q--)
			;
		if (hit)
		{
			if (p > ls && q - p > 4 && !memcmp(p, "\xe2\x9d\xaf ", 4))
				return ls;
			if (p < q && ++up >= ASK_ROWS)
				return NULL;
			continue;
		}
		if (p == q)
		{
			if (rows)
				return NULL;	/* the last block is no hints line */
			continue;
		}
		if (++rows > FOOT_ROWS ||
		    snprintf(t, sizeof t, "%.*s%s%s", (int)(q - p), p,
		             *b ? " " : "", b) >= (int)sizeof t)
			return NULL;
		memcpy(b, t, sizeof b);
		hit = foot_hint(b, "enter to confirm") &&
		      foot_hint(b, "esc to cancel");
	}
	return NULL;
}

/* #933: the menu on resuming a long conversation: "Resume from summary" and
** "Resume full session" rows among the options round foot, det_foot's caret
** row in txt (rows with no empty one between; 2.1.280 has a third, "Don't
** ask me again") */
static int
det_resume(const char *txt, const char *foot)
{
	static const char *const opt[] = { "resume from summary",
	                                   "resume full session" };
	const char *p = foot, *e, *t;
	size_t k, n;
	int seen = 0;

	if (!foot)
		return 0;
	for (; p > txt; p = e)
	{
		for (e = p - 1; e > txt && e[-1] != '\n'; e--)
			;
		if (e + strspn(e, " \t\r") >= p - 1)
			break;
	}
	for (; *p; p = *e ? e + 1 : e)
	{
		e = p + strcspn(p, "\n");
		if (p + strspn(p, " \t\r") >= e)
			break;
		t = ask_text(p, e);
		for (k = 0; k < 2; k++)
		{
			n = strlen(opt[k]);
			if ((size_t)(e - t) >= n && !strncmp(t, opt[k], n) &&
			    !isalnum((unsigned char)t[n]))
				seen |= 1 << k;
		}
	}
	return seen == 3;
}

static int
det_blocker(char *fold)
{
	char *from = det_from(fold);

	return det_match(det_blocked,
	                 sizeof(det_blocked) / sizeof(det_blocked[0]), from) ||
	       det_ask(from, NULL, NULL) || det_foot(from);
}

/* #920: the prompt on the screen the last screen_tail read (below its
** composer): its ask_kind index in scr_ask_kind, 0 none, and det_ask's
** question in the screen's own case, two rows joined with a blank, in
** scr_ask; "" for the resume menu, which asks none (#933) */
static void
scr_ask_note(char *fold, const char *rtail)
{
	struct ask_part q[2];
	const char *from = det_from(fold), *foot = det_foot(from);
	size_t n = 0;
	int k;

	scr_ask[0] = '\0';
	scr_foot = foot != NULL;
	if (det_resume(from, foot))
	{
		scr_ask_kind = 3;
		return;
	}
	if (!(scr_ask_kind = det_ask(from, foot, q)))
		return;
	for (k = 0; k < 2 && q[k].n; k++)	/* at most 200 bytes */
	{
		if (k)
			scr_ask[n++] = ' ';
		memcpy(scr_ask + n, rtail + (q[k].p - fold), q[k].n);
		n += q[k].n;
	}
	scr_ask[dch_utf8_trim(scr_ask, n)] = '\0';
}

#ifdef HAVE_LIBGHOSTTY_VT	/* only the agent restart and revive call it */
/* #920, #923: the prompt on the screen at path that waits for a human, for a
** result line: a trust or model-switch one by its question, any other
** "enter to confirm · esc to cancel" one by those hints; NULL none or no
** screen. Static buffer. */
static const char *
ask_on_screen(const char *path)
{
	static char b[sizeof scr_ask + 80];
	int novt;

	free(screen_tail(path, &novt));
	if (scr_ask[0])
		snprintf(b, sizeof b, "claude asks \"%s\" (%s prompt), which "
		         "waits for you", scr_ask, ask_kind[scr_ask_kind]);
	else if (scr_foot)
		snprintf(b, sizeof b, "claude shows a prompt (enter to confirm, "
		         "esc to cancel), which waits for you");
	else
		return NULL;
	return b;
}

/* #932: a relaunched claude can draw the old conversation first, whose end
** may quote a prompt, and its composer a moment later: one read does not
** make a prompt. Zeroed at first; one per session waited for. */
#define ASK_STAND_MS 1000
struct ask_seen
{
	long long at;		/* when ask was first read, 0 none */
	char ask[sizeof scr_ask + 80];
};

/* Read the screen at path. 0: no prompt; 1: one that may still go, so type
** nothing and read again; 2: s->ask, the same on every read for
** ASK_STAND_MS, or on the last one before deadline. */
static int
ask_stands(struct ask_seen *s, const char *path, long long deadline)
{
	const char *ask = ask_on_screen(path);
	long long now = wall_ms();

	if (!ask)
	{
		s->at = 0;
		return 0;
	}
	if (!s->at || strcmp(s->ask, ask) != 0)
	{
		s->at = now;
		snprintf(s->ask, sizeof s->ask, "%s", ask);
	}
	return now - s->at >= ASK_STAND_MS || now >= deadline ? 2 : 1;
}
#endif

/* ---- auto-allow: Claude Code's plain permission prompt (#074) ---------
**
** A port of Prosper's Always allow rule (AgentIslandPrompt.swift: parse,
** allowYes, isDontAskAgain): the master answers "1" into a prompt that is
** exactly Claude Code's "Do you want to proceed?" over "Yes", at most one
** "Yes, and don't ask again …" (never picked: it writes the user's
** settings; a curly ‘ or ’ reads as "'", #783) and a last "No…"; nothing
** else. The parse reads the plain
** screen bottom-up: the bottom-most numbered option, walked up through 1
** (at most AP_GAP other lines between two), exactly one "❯" caret, no
** checkboxes, the dialog the last thing on the screen (below it only rules
** and one "Esc to cancel" footer, then Claude Code's session-title rule).
** As in Prosper, a head off the screen top and hidden characters do not
** stop it: they guard what a human reads, and this approves any plain
** permission prompt. Prosper's preview forms are not parsed: never one.
** Never hook- or ask-rule-raised prompts either (Prosper #790, ap_hook:
** "Hook … requires confirmation for this", "Permission rule … requires
** confirmation for this", "Ask rule … overrides auto mode for this" and
** their footers); those wait for the human. */

#define AP_GAP 4	/* non-option lines allowed between two options */
#define AP_SLACK 2	/* a frame rule may end this many cells short */

/* Byte length of a blank (space, tab, NBSP) at p, else 0. */
static int
ap_ws(const char *p)
{
	return *p == ' ' || *p == '\t' ? 1 : !strncmp(p, "\xc2\xa0", 2) ? 2 : 0;
}

static const char *
ap_skip(const char *p)
{
	int w;

	while ((w = ap_ws(p)))
		p += w;
	return p;
}

/* Length of s with trailing blanks off. */
static size_t
ap_rtrim(const char *s, size_t n)
{
	while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' ||
	             (n >= 2 && !strncmp(s + n - 2, "\xc2\xa0", 2))))
		n -= s[n - 1] == '\xa0' ? 2 : 1;
	return n;
}

/* Code points in s[0..n). */
static int
ap_count(const char *s, size_t n)
{
	int c = 0;
	size_t i;

	for (i = 0; i < n; i++)
		c += ((unsigned char)s[i] & 0xC0) != 0x80;
	return c;
}

/* Is the code point at p one of the UTF-8 glyphs in set (concatenated)? */
static int
ap_in(const char *p, const char *set)
{
	int n, m;
	unsigned c = ap_cp(p, &n);

	for (; *set; set += m)
		if (ap_cp(set, &m) == c)
			return n;
	return 0;
}

static int
ap_blank(const char *l)
{
	return !*ap_skip(l);
}

/* Only rule glyphs, blanks around them: a frame or a rule. */
static int
ap_rule_of(const char *l, const char *glyphs)
{
	const char *p = ap_skip(l);
	int n, any = 0;

	while (*p && !ap_blank(p))
	{
		if (!(n = ap_in(p, glyphs)))
			return 0;
		p += n;
		any = 1;
	}
	return any && ap_blank(p);
}

#define AP_RULES "─━═╌┄╭╮╰╯┌┐└┘"

static int
ap_rule(const char *l)
{
	return ap_rule_of(l, AP_RULES);
}

static int
ap_blank_or_rule(const char *l)
{
	return ap_blank(l) || ap_rule(l);
}

/* "Esc to cancel · Tab to amend": one that starts with it at any length
** (Claude Code appends hints and cuts at the width), else at most 64. */
static int
ap_footer(const char *l)
{
	const char *p = ap_skip(l);
	size_t n = ap_rtrim(p, strlen(p)), i;
	char low[512];

	if (n >= sizeof low)
		n = sizeof low - 1;
	for (i = 0; i < n; i++)
		low[i] = p[i] >= 'A' && p[i] <= 'Z' ? p[i] + 32 : p[i];
	low[n] = '\0';
	const char *f = strstr(low, "esc to cancel");

	return f == low || (f && ap_count(low, n) <= 64);
}

/* An AskUserQuestion header-chip line at column 0 or 1. */
static int
ap_chip(const char *l)
{
	const char *p = l;

	while (*p == ' ')
		p++;
	if (p - l > 1 || !*p)
		return 0;
	if (ap_in(p, "☐☒✔"))
		return 1;
	if (!ap_in(p, "←"))
		return 0;
	for (; *p; p++)
		if (ap_in(p, "☐☒✔"))
			return 1;
	return 0;
}

/* "  ❯ 2. Yes, and …" -> 2, *label (trimmed, NUL-cut in place), *caret;
** 0 when not an option line. */
static int
ap_option(char *l, char **label, int *caret)
{
	char *p = l + (ap_skip(l) - l), *e;

	*caret = 0;
	if (!strncmp(p, "❯", 3))
	{
		*caret = 1;
		p += ap_skip(p + 3) - p;
	}
	if (*p < '1' || *p > '9' || p[1] != '.' || !ap_ws(p + 2))
		return 0;
	*label = p + (ap_skip(p + 2) - p);
	e = *label + ap_rtrim(*label, strlen(*label));
	if (e == *label)
		return 0;
	*e = '\0';
	return *p - '0';
}

/* An option label's trailing key hint, "(esc)", "(shift+tab)": its open
** paren, else NULL. Only esc, tab, enter or modifier+key, as Prosper. */
static const char *
ap_hint(const char *label)
{
	size_t n = strlen(label), k, kl;
	const char *o = strrchr(label, '('), *plus, *key;
	static const char *mods[] = { "ctrl", "shift", "alt", "cmd", "option" };
	char in[32];

	if (!n || label[n - 1] != ')' || !o || (size_t)(label + n - 1 - o - 1) >=
	    sizeof in)
		return NULL;
	for (k = 0; o + 1 + k < label + n - 1; k++)
		in[k] = o[1 + k] >= 'A' && o[1 + k] <= 'Z' ? o[1 + k] + 32
		                                            : o[1 + k];
	in[k] = '\0';
	if (!(plus = strchr(in, '+')))
		return !strcmp(in, "esc") || !strcmp(in, "tab") ||
		       !strcmp(in, "enter") ? o : NULL;
	key = plus + 1;
	if (strchr(key, '+') || (kl = strlen(key)) < 1 || kl > 5)
		return NULL;
	for (k = 0; k < kl; k++)
		if (!isascii((unsigned char)key[k]) ||
		    !isalnum((unsigned char)key[k]))
			return NULL;
	for (k = 0; k < sizeof mods / sizeof *mods; k++)
		if (strlen(mods[k]) == (size_t)(plus - in) &&
		    !strncmp(in, mods[k], (size_t)(plus - in)))
			return o;
	return NULL;
}

/* Leading characters of a raw row that are blanks or "│". */
static int
ap_lead(const char *r)
{
	int n = 0, w;

	for (;;)
		if ((w = ap_ws(r)))
			r += w, n++;
		else if (!strncmp(r, "│", 3))
			r += 3, n++;
		else
			return n;
}

/* The label without its key hint (ap_hint), into out[cap]; the hint's
** open paren in *hint, or NULL. */
static void
ap_unhint(const char *label, char *out, size_t cap, const char **hint)
{
	*hint = ap_hint(label);
	snprintf(out, cap, "%.*s", (int)(*hint ? ap_rtrim(label,
	         (size_t)(*hint - label)) : strlen(label)), label);
}

struct ap_screen
{
	int nl, width;
	char **raw;	/* the rows */
	char **ln;	/* the rows unframed (a 1.x "│ … │" box row loses its
			** bars), trailing blanks off */
};

/* Row r is a frame: a rule at column 0 or 1, as wide as the widest rule
** on the screen (AP_SLACK cells short still counts). */
static int
ap_frame(const struct ap_screen *s, int r)
{
	return ap_rule(s->ln[r]) && ap_lead(s->raw[r]) <= 1 &&
	       ap_count(s->raw[r], ap_rtrim(s->raw[r], strlen(s->raw[r]))) +
	       AP_SLACK >= s->width;
}

/* Claude Code's session-title rule under a dialog: "─"s, " <title> ", "─",
** from column 0 across the widest rule. */
static int
ap_title_rule(const char *t, int width)
{
	size_t len = strlen(t);
	const char *lbl = t, *h, *e = t + len - 4;
	int cells = 0, n;

	if (strncmp(t, "─", 3) || len < 4 || strcmp(e, " ─"))
		return 0;
	while (!strncmp(lbl, "─", 3))
		lbl += 3;
	if (lbl >= e || *lbl != ' ')
		return 0;
	for (h = lbl; h < e && ap_ws(h); h += ap_ws(h))
		;
	if (h >= e)
		return 0;	/* a blank label */
	for (h = t; *h; h += n)
		cells += ap_cells(ap_cp(h, &n));
	return cells + AP_SLACK >= width;
}

/* Claude Code's ticking "⚠ Claude Code will automatically block this
** request in 1:35, to avoid holding up an unattended session" over the
** question (Prosper #784): its M:SS becomes "m:ss" in s, in place, only
** where whole lines read exactly that (words split by spaces or wraps), so
** the loop guard sees one prompt, not a new one each second. */
static void
ap_countdown(char *s)
{
	static regex_t re;
	static int st;		/* 0 not compiled yet, 1 ok, -1 failed */
	regmatch_t m[4];
	int fl = 0;
	char *d, *t;

	if (!st)
		st = regcomp(&re, "^( *\xe2\x9a\xa0(\xef\xb8\x8f)?[ \n]+Claude"
		    "[ \n]+Code[ \n]+will[ \n]+automatically[ \n]+block[ \n]+this"
		    "[ \n]+request[ \n]+in[ \n]+)[0-9]{1,2}:[0-9]{2}(,[ \n]+to"
		    "[ \n]+avoid[ \n]+holding[ \n]+up[ \n]+an[ \n]+unattended"
		    "[ \n]+session)$", REG_EXTENDED | REG_NEWLINE) ? -1 : 1;
	while (st > 0 && regexec(&re, s, 4, m, fl) == 0)
	{
		d = s + m[1].rm_eo;
		t = s + m[3].rm_so;
		memcpy(d, "m:ss", 4);	/* "M:SS" or "MM:SS": never longer */
		memmove(d + 4, t, strlen(t) + 1);
		s = d + 4 + (m[3].rm_eo - m[3].rm_so);
		fl = REG_NOTBOL;
	}
}

/* A prompt raised by a hook or an ask rule (Prosper #790): rows lo..hi-1,
** frames aside, joined with every blank removed (a wrap anywhere still
** matches), hold one of ap_marks: a literal (b NULL), or a, then b
** starting 1..n characters after a ends (every a tried; n 0: any
** distance, as a managed-policy rule may be any length and draws no
** "/permissions" line to back it, Prosper 6fe8094). A hook is always backed
** by "to update hooks", so its bound stays. Claude Code
** 2.1.318 draws "Hook PreToolUse:Bash requires confirmation for this
** command:" over "settings.json to update hooks", "Permission rule <rule>
** requires confirmation for this <t>." (over "/permissions to update
** rules", missing for managed policy) and, in auto mode, "Ask rule <rule>
** overrides auto mode for this <t>." over "/permissions to let auto mode
** decide". "/permissions to update rules" alone is no marker: it is drawn
** under a working-directory reason too. Classifier asks are answered. */
static const struct { const char *a, *b; int n; } ap_marks[] = {
	{ "toupdatehooks", NULL, 0 },
	{ "/permissionstoletautomodedecide", NULL, 0 },
	{ "Hook", "requiresconfirmationforthis", 200 },
	{ "Permissionrule", "requiresconfirmationforthis", 0 },
	{ "Askrule", "overridesautomodeforthis", 0 },
};

static int
ap_hook(const struct ap_screen *s, int lo, int hi)
{
	char *b = NULL, *p, *q;
	const char *t;
	size_t n, al, m;
	int k, w, hit = 0;
	FILE *f;

	if (!(f = open_memstream(&b, &n)))
		return 1;	/* unsure: leave it to the human */
	for (k = lo; k < hi; k++)
		if (!ap_frame(s, k))
			for (t = s->ln[k]; *t; t += w ? w : 1)
				if (!(w = ap_ws(t)))
					fputc(*t, f);
	if (fclose(f) != 0)
		return free(b), 1;
	for (m = 0; !hit && m < sizeof ap_marks / sizeof ap_marks[0]; m++)
	{
		al = strlen(ap_marks[m].a);
		for (p = b; !hit && (p = strstr(p, ap_marks[m].a)); p++)
			if (!ap_marks[m].b)
				hit = 1;
			else if (p[al] && (q = strstr(p + al + 1, ap_marks[m].b)))
			{
				/* characters, as Prosper's regex */
				for (n = 0, t = p + al; t < q; t++)
					n += ((unsigned char)*t & 0xc0) != 0x80;
				hit = !ap_marks[m].n || n <= (size_t)ap_marks[m].n;
			}
	}
	free(b);
	return hit;
}

/* Is the screen (plain text, rows by '\n') showing a Claude Code
** permission prompt the auto-allow rule may answer with "1"? Never a
** hook- or ask-rule-raised one (ap_hook): those wait for the human. 1 with
** *ident (the whole dialog: question, context, options and their detail,
** the caret aside, a countdown masked (ap_countdown): the loop guard
** compares it) and *title (its first line,
** e.g. "Bash command"), both malloc'd; else 0. The screen must also read
** blocked as --status reads it (det_blocker: under a composer only). */
int
dch_allow_prompt(const char *screen, char **ident, char **title)
{
	struct ap_screen s = { 0, 0, NULL, NULL };
	char *buf, *p, *lab[9], *lb, word[512], sq[1024], *ctx = NULL;
	const char *h;
	int ro[9], hi[9], li[9], nf = 0, carets = 0, ok = 0;
	int i, j, k, d, c, col, last = -1, tail, gap, seen, end, a1 = -1, a2 = -1;
	int na = 0, edge[2] = { 0, 0 };
	size_t len, tl;
	FILE *f;

	*ident = *title = NULL;
	if (!(p = tail_fold(screen, strlen(screen))))
		return 0;
	k = !det_match(det_suppress, sizeof det_suppress /
	               sizeof det_suppress[0], p) && det_blocker(p);
	free(p);
	if (!k || !(buf = strdup(screen)))
		return 0;
	for (p = buf, i = 0; p; p = strchr(p, '\n'), p = p ? p + 1 : p)
		i++;
	s.raw = calloc((size_t)i, sizeof *s.raw);
	s.ln = calloc((size_t)i, sizeof *s.ln);
	if (!s.raw || !s.ln)
		goto out;
	/* s.nl counts the rows as they are filled (the same i rows) */
	for (p = buf; p; s.nl++)
	{
		s.raw[s.nl] = p;
		if ((p = strchr(p, '\n')))
			*p++ = '\0';
	}
	for (i = 0; i < s.nl; i++)
	{
		col = (int)strspn(s.raw[i], " ");
		if (col <= 1 && ap_in(s.raw[i] + col, "╭╰┌└") &&
		    ap_rule(s.raw[i]))
			edge[col] = 1;
	}
	for (i = 0; i < s.nl; i++)
	{
		char *l;

		if (!(l = s.ln[i] = strdup(s.raw[i])))
			goto out;
		l[ap_rtrim(l, strlen(l))] = '\0';
		col = (int)strspn(l, " ");
		len = strlen(l);
		if (col <= 1 && edge[col] && !strncmp(l + col, "│", 3) &&
		    len >= (size_t)col + 6 && !strcmp(l + len - 3, "│"))
		{
			l[len - 3] = '\0';
			memmove(l, l + col + 3, len - (size_t)col - 5);
			l[ap_rtrim(l, strlen(l))] = '\0';
			if (l[0] == ' ')
				memmove(l, l + 1, strlen(l));
		}
		if (ap_rule(l) && (k = ap_count(s.raw[i], ap_rtrim(s.raw[i],
		                   strlen(s.raw[i])))) > s.width)
			s.width = k;
	}
	for (i = s.nl - 1; i >= 0 && last < 0; i--)
		if (ap_option(s.ln[i], &lb, &c))
			last = i;
	if (last < 0)
		goto out;
	/* Under the last option: its detail (up to a blank or a rule), then
	** only rules and, last, a footer or a rule, then at most the
	** session-title rule, right under the footer. */
	for (tail = last + 1; tail < s.nl && !ap_blank_or_rule(s.ln[tail]);
	     tail++)
		;
	for (i = tail; i < s.nl; i++)
		if (!ap_blank(s.ln[i]))
			a2 = a1, a1 = i, na++;
	end = a1;
	if (na >= 2 && ap_title_rule(s.ln[a1], s.width) && ap_footer(s.ln[a2]))
		end = a2;
	for (i = tail; i < end; i++)
		if (!ap_blank(s.ln[i]) && !ap_rule(s.ln[i]))
			goto out;
	if (end >= 0 ? !ap_rule(s.ln[end]) && !ap_footer(s.ln[end])
	             : tail > last + 1)
		goto out;
	/* Up through option 1: consecutive digits, at most AP_GAP other rows
	** between two. An option's detail: its non-blank, non-rule rows down
	** to the next option (the last one's: down to `tail`). */
	for (i = last, gap = 0; i >= 0 && (!nf || li[nf - 1] != 1); i--)
		if ((d = ap_option(s.ln[i], &lb, &c)))
		{
			if (nf && d != li[nf - 1] - 1)
				goto out;
			hi[nf] = nf ? ro[nf - 1] : tail;
			ro[nf] = i;
			li[nf] = d;
			lab[nf++] = lb;
			carets += c;
			gap = 0;
		}
		else if (++gap > AP_GAP)
			goto out;
	if (!nf || li[nf - 1] != 1 || nf < 2 || carets != 1)
		goto out;
	for (k = 0; k < nf; k++)
	{
		int n;

		ap_cp(lab[k] + 1, &n);
		if (ap_in(lab[k], "☐☑☒") ||
		    (lab[k][0] == '[' && lab[k][1] && lab[k][1 + n] == ']'))
			goto out;	/* a checkbox: a digit toggles it */
	}
	/* Above option 1, past blanks and frames: the question. */
	while (i >= 0 && (ap_blank(s.ln[i]) || ap_frame(&s, i)))
		i--;
	if (i < 0 || strcmp(ap_skip(s.ln[i]), "Do you want to proceed?"))
		goto out;
	/* Above it up to the dialog's top: the first solid frame with
	** something under it (dashed inner frames are passed). The context is
	** every non-frame row between; a header chip makes it a question
	** form. j < 0: the top is off the screen, as Prosper allows. */
	for (j = i - 1, seen = 0; j >= 0; j--)
		if (!ap_frame(&s, j))
			seen |= !ap_blank(s.ln[j]);
		else if (!ap_rule_of(s.ln[j], "╌┄") && seen)
			break;
	for (k = j + 1; k < i; k++)
		if (!ap_frame(&s, k) && ap_chip(s.ln[k]))
			goto out;
	if (ap_hook(&s, j + 1, i))
		goto out;
	/* allowYes: 2 or 3 options; option 1 a bare "Yes"; the last a "No…";
	** neither with detail rows; a middle one only "Yes, and don't ask
	** again …" (never picked), and never a mode change. lab[0] is the
	** bottom option, lab[nf - 1] option 1. */
	if (nf > 3 || strcmp(lab[nf - 1], "Yes"))
		goto out;
	for (k = 0; k < nf; k += nf - 1)
		for (d = ro[k] + 1; d < hi[k]; d++)
			if (!ap_blank_or_rule(s.ln[d]))
				goto out;
	ap_unhint(lab[0], word, sizeof word, &h);
	if (strcmp(word, "No") && strncmp(word, "No,", 3) &&
	    strncmp(word, "No ", 3))
		goto out;
	if (nf == 3)
	{
		size_t n = 0;

		ap_unhint(lab[1], word, sizeof word, &h);
		if (h && !strcmp(h, "(shift+tab)"))
			goto out;
		for (d = ro[1]; d < hi[1]; d++)
		{
			const char *t = d == ro[1] ? word : s.ln[d];

			if (d > ro[1] && ap_blank_or_rule(t))
				continue;
			while (*t && n + 1 < sizeof sq)
				if ((c = ap_ws(t)))
					t += c;
				else if (!strncmp(t, "\xe2\x80\x98", 3) ||
				         !strncmp(t, "\xe2\x80\x99", 3))
					sq[n++] = '\'', t += 3;	/* ‘ ’ */
				else
					sq[n++] = *t++;
		}
		sq[n] = '\0';
		if (strncmp(sq, "Yes,anddon'taskagain", 20) ||
		    strstr(sq, "(shift+tab)"))
			goto out;
	}
	/* identity: context and question (a countdown masked), then the
	** options with detail */
	if (!(f = open_memstream(&ctx, &tl)))
		goto out;
	for (k = j + 1; k <= i; k++)
		if (!ap_frame(&s, k))
			fprintf(f, "%s\n", s.ln[k]);
	if (fclose(f) != 0)
		goto out;
	ap_countdown(ctx);
	if (!(f = open_memstream(ident, &tl)))
		goto out;
	fputs(ctx, f);
	for (k = nf - 1; k >= 0; k--)
	{
		fprintf(f, "%d. %s\n", li[k], lab[k]);
		for (d = ro[k] + 1; d < hi[k]; d++)
			if (!ap_blank_or_rule(s.ln[d]))
				fprintf(f, "\t%s\n", ap_skip(s.ln[d]));
	}
	if (fclose(f) != 0)
		goto out;
	/* the title: the context's first line, else the question */
	for (k = j + 1; ap_frame(&s, k) || ap_blank(s.ln[k]); k++)
		;
	ok = (*title = strdup(ap_skip(s.ln[k]))) != NULL;
out:
	if (!ok)
	{
		free(*ident);
		*ident = NULL;
	}
	for (i = 0; s.ln && i < s.nl; i++)
		free(s.ln[i]);
	free(s.ln);
	free(s.raw);
	free(buf);
	free(ctx);
	return ok;
}

/* First s in [p, e), or NULL. */
static const char *
det_find(const char *p, const char *e, const char *s)
{
	size_t n = strlen(s);

	for (; (size_t)(e - p) >= n; p++)
		if (!memcmp(p, s, n))
			return p;
	return NULL;
}

/* Claude Code's turn spinner row (#806, herdr's rule): a glyph of its
** spinner (* \u00b7 \u2722 \u2733 \u2736 \u273b \u273d) at column 0, a space,
** then an ellipsis and its timer, "(" digits "s", "m" or "h" (#809,
** #813): "\u273b Pondering\u2026 (3s \u00b7", "(1m 2s \u00b7", "(1h 2m 3s".
** The done row ("\u273b Worked for 3s") has no ellipsis. */
static int
det_claude_spin(const char *scr)
{
	static const char *glyph[] = { "*", "\xc2\xb7", "\xe2\x9c\xa2",
	                               "\xe2\x9c\xb3", "\xe2\x9c\xb6",
	                               "\xe2\x9c\xbb", "\xe2\x9c\xbd" };
	const char *p = scr, *e, *nl, *q;
	size_t g, n;

	while (*p)
	{
		nl = strchr(p, '\n');
		e = nl ? nl : p + strlen(p);
		for (g = 0; g < sizeof glyph / sizeof glyph[0]; g++)
		{
			n = strlen(glyph[g]);
			if ((size_t)(e - p) > n && !memcmp(p, glyph[g], n) &&
			    p[n] == ' ')
				break;
		}
		/* an ellipsis, then its timer: "(", digits, "s", "m" or "h" */
		if (g < sizeof glyph / sizeof glyph[0] &&
		    (q = det_find(p, e, "\xe2\x80\xa6")) &&
		    (q = memchr(q, '(', (size_t)(e - q))) && q + 1 < e &&
		    q[1] >= '0' && q[1] <= '9')
		{
			for (q++; q < e && *q >= '0' && *q <= '9'; q++)
				;
			if (q < e && (*q == 's' || *q == 'm' || *q == 'h'))
				return 1;
		}
		if (!nl)
			break;
		p = nl + 1;
	}
	return 0;
}

/* Claude Code only (#806): busy beyond det_working, its idle prompt box
** (the body line led by \u276f), and the hints that make that line a menu's. */
static const struct det_rule det_cworking[] = {
	{ "^waiting for ", "background agent" },
};
static const struct det_rule det_cidle[] = {
	{ "^\xe2\x9d\xaf", 0 },
};
static const struct det_rule det_cmenu[] = {
	{ "enter to select", 0 },
	{ "esc to cancel", 0 },
	{ "arrow keys to navigate", 0 },
};

/* Classify the visible screen: "blocked", "working", or NULL (no signal
** or no screen — caller falls back). Detected "working" additionally
** requires recent pty output: the covered harnesses animate their
** spinner/status line while working (continuous repaint = fresh .act),
** so a frozen frame with a stale footer must read idle, not working.
** *cres: the same with a Claude Code's own rules too (#806), where its
** prompt box with no busy sign reads "idle"; *cmp: the screen shows its
** "Compacting conversation". Both rule sets read one screen fetch. */
static const char *
detect_state(const char *name, const char **cres, int *cmp)
{
	const char *res = NULL;
	char *fold;
	int novt, busy, cbusy;

	*cmp = 0;
	*cres = NULL;

	if (dch_env_on("DCH_NO_DETECT") || make_sock_path(name) < 0)
		return NULL;
	fold = screen_tail(sock_path, &novt);
	if (!fold)
		return NULL;

	if (det_match(det_suppress,
	              sizeof(det_suppress) / sizeof(det_suppress[0]), fold))
		res = NULL;
	else if (det_blocker(fold))
		*cres = res = "blocked";
	else
	{
		long ep = activity_epoch(name);
		int fresh = ep && time(NULL) - ep <= DET_WORK_ACT_SECS;

		busy = det_match(det_working, sizeof(det_working) /
		                 sizeof(det_working[0]), fold) ||
		       det_spinner(fold);
		cbusy = busy || det_claude_spin(fold) ||
		        det_match(det_cworking, sizeof det_cworking /
		                  sizeof det_cworking[0], fold);
		if (busy && fresh)
			res = "working";
		if (cbusy && fresh)
			*cres = "working";
		else if (det_match(det_cidle, sizeof det_cidle /
		                   sizeof det_cidle[0], fold) &&
		         !det_match(det_cmenu, sizeof det_cmenu /
		                    sizeof det_cmenu[0], fold))
			*cres = "idle";
		*cmp = strstr(fold, "compacting conversation") != NULL;
	}
	free(fold);
	return res;
}

/* Byte length of a leading non-ASCII UTF-8 char at p (a status glyph), 0
** for ASCII or a sequence cut short by the NUL. */
static size_t
det_glyph(const char *p)
{
	unsigned char c = (unsigned char)p[0];
	size_t g = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 0, k;

	for (k = 1; k < g; k++)
		if (!p[k])
			return 0;
	return g;
}

/* Live subagents, counted off Claude Code's agent panel: a "<glyph> main"
** row, then one "<glyph> <agent-type> ..." row per running subagent, at
** the bottom of the screen. The panel exists only while subagents do, so
** no panel reads 0 — as does no screen or DCH_NO_DETECT.
** ponytail: screen-scraped, so the count is what the panel shows — a
** prompt covering it reads 0 until answered. Exact counts need
** SubagentStart/SubagentStop hooks reporting into a sidecar. */
static char det_panel[4096];	/* its rows, '\n' each (folded): #712 */
static int det_cut;	/* det_panel lost rows: no row is sure */

/* #796: what the composer's top rule says, read in the same pass. Claude
** Code (2.1.332) draws the viewed subagent's description (a named one's
** "@name") at the right end of that rule, "───── <label> ─"; on main the
** rule is bare, or holds the session's title or a mode tag (left of the
** label, two blanks apart). det_view: -1 unknown (no screen, no composer,
** a prompt or form up), 0 a bare rule (main), 1 det_vlab holds the label
** (folded, as the screen). */
static int det_view = -1;
static char det_vlab[512];

static void
det_view_read(char *fold)
{
	char *comp, *end, *ls, *e, *s;

	det_view = -1;
	if (det_match(det_suppress,
	              sizeof(det_suppress) / sizeof(det_suppress[0]), fold) ||
	    det_blocker(fold) || !(comp = composer_find(fold, &end)) ||
	    comp == fold)
		return;
	for (ls = comp - 1; ls > fold && ls[-1] != '\n'; ls--)
		;
	for (e = comp - 1; e > ls && e[-1] == ' '; e--)
		;
	if (e - ls >= 3 && !strncmp(e - 3, "\xe2\x94\x80", 3))
		e -= 3;	/* the rule's last "─", after the label */
	while (e > ls && e[-1] == ' ')
		e--;
	for (s = e; s - ls >= 3 && strncmp(s - 3, "\xe2\x94\x80", 3); s--)
		;
	while (s < e && *s == ' ')
		s++;
	if (s == e)
		det_view = 0;
	else if ((size_t)(e - s) < sizeof det_vlab)
	{
		memcpy(det_vlab, s, (size_t)(e - s));
		det_vlab[e - s] = '\0';
		det_view = 1;
	}
}

static int
detect_agents(const char *name)
{
	char *fold, *line, *next;
	int novt, in = 0, n = 0;
	size_t pl = 0;

	det_panel[0] = '\0';
	det_cut = 0;
	det_view = -1;
	if (dch_env_on("DCH_NO_DETECT") || make_sock_path(name) < 0)
		return 0;
	fold = screen_tail(sock_path, &novt);
	if (!fold)
		return 0;
	det_view_read(fold);	/* before the loop below cuts fold's lines */
	for (line = fold; line; line = next)
	{
		char *p = line, *q;
		size_t g;

		next = strchr(line, '\n');
		if (next)
			*next++ = '\0';
		while (*p == ' ')
			p++;
		g = det_glyph(p);
		if (!g || p[g] != ' ')
		{
			in = 0; /* prose or footer: not a panel row */
			continue;
		}
		p += g + 1;
		for (q = p + strlen(p); q > p && q[-1] == ' '; q--)
			;
		if (q - p == 4 && strncmp(p, "main", 4) == 0)
			in = 1, n = 0, pl = 0, det_cut = 0; /* the last panel wins */
		else if (in && n++ >= 0 && !det_cut &&
		         !(det_cut = pl + (size_t)(q - p) + 2 > sizeof det_panel))
			/* full: this row and later ones left out, det_cut set */
			pl += (size_t)snprintf(det_panel + pl, sizeof det_panel - pl,
			                       "%.*s\n", (int)(q - p), p);
		if (pl < sizeof det_panel)
			det_panel[pl] = '\0';
	}
	free(fold);
	return n;
}

/* Bridge sidecar gate for typing into the Codex TUI at socket `path`:
** 1 = the composer shows its empty placeholder, safe to type; 0 = an
** approval prompt, form or pager owns the keyboard; 2 = anything else (a
** draft in the composer, an unknown screen, a failed read); -1 = no
** terminal mirror or DCH_NO_DETECT, so there is no view at all. */
int
dch_pty_gate(const char *path)
{
	char *fold;
	int novt, res;

	if (dch_env_on("DCH_NO_DETECT"))
		return -1;
	fold = screen_tail(path, &novt);
	if (!fold)
		return novt ? -1 : 2;
	if (det_match(det_suppress,
	              sizeof(det_suppress) / sizeof(det_suppress[0]), fold) ||
	    det_blocker(fold))
		res = 0;
	else
		res = strstr(fold, "ask codex to do anything") ||
		      strstr(fold, "ask a follow-up question") ? 1 : 2;
	free(fold);
	return res;
}

/* Type `text` into the session at socket `path` as one bracketed paste, or
** press Enter when text is NULL. Codex folds a CR that arrives in the same
** burst as pasted text into the paste, so Enter is a separate, later call. */
int
dch_pty_push(const char *path, const char *text)
{
	int s = control_connect_path(path);
	size_t l, off;

	if (s < 0)
		return -1;
	if (!text)
		send_ctl(s, MSG_PUSH, "\r", 1);
	else
	{
		send_ctl(s, MSG_PUSH, "\033[200~", 6);
		for (l = strlen(text), off = 0; off < l; off += PKT_MAX)
			send_ctl(s, MSG_PUSH, text + off,
			         l - off > PKT_MAX ? PKT_MAX : l - off);
		send_ctl(s, MSG_PUSH, "\033[201~", 6);
	}
	close(s);
	return 0;
}

static int
do_read_verb(const char *name, int ansi, int recent_lines, int want_cursor)
{
	unsigned char req[5], payload[PKT_MAX], type;
	struct ctl_reader r = {0};
	unsigned int len;
	int s, rc, got_cursor = 0;

	s = control_connect(name, 0);
	if (s < 0)
		return 1;

	req[0] = ansi ? DCH_READ_ANSI : DCH_READ_PLAIN;
	req[1] = recent_lines >= 0 ? DCH_READ_RECENT : DCH_READ_VISIBLE;
	req[2] = recent_lines >= 0 ? (recent_lines & 0xff) : 0;
	req[3] = recent_lines >= 0 ? ((recent_lines >> 8) & 0xff) : 0;
	req[4] = want_cursor ? DCH_READ_F_CURSOR : 0;
	/* Stay on the 4-byte request unless a flag is actually set: a master
	** built before flags existed then sees the exact bytes it always did. */
	send_ctl(s, MSG_READ, req, want_cursor ? sizeof(req) : 4);

	for (;;)
	{
		rc = ctl_next_frame(s, &r, CTL_IDLE_MS, &type, payload, &len);
		if (rc <= 0)
		{
			close(s);
			return ctl_dead_exit(&r, "read");
		}
		if (type == MSG_READ_DATA)
			fwrite(payload, 1, len, stdout);
		else if (type == MSG_READ_CURSOR && len == DCH_READ_CURSOR_LEN)
		{
			/* stderr keeps the stdout screen dump byte-exact; 1-based
			** to match CUP (\e[row;colH) so callers can paste it in. */
			unsigned int row = (unsigned int)payload[0] |
			                   ((unsigned int)payload[1] << 8);
			unsigned int col = (unsigned int)payload[2] |
			                   ((unsigned int)payload[3] << 8);

			fprintf(stderr, "cursor %u %u %u %u\n", row + 1,
			        col + 1, payload[4], payload[5]);
			got_cursor = 1;
		}
		else if (type == MSG_READ_END)
		{
			close(s);
			/* end the screen dump on a newline for shells/agents */
			if (r.got_any)
				fputc('\n', stdout);
			rc = ctl_status_exit(len);
			/* No cursor frame despite asking: either the screen was
			** tail-cut (the row would point at the wrong line, so
			** the master withholds it) or the master predates the
			** flag and ignored it. Never let a caller that asked for
			** the caret mistake either case for "row 1, column 1". */
			if (rc == 0 && want_cursor && !got_cursor)
			{
				fputs(len == DCH_ST_TRUNC
				    ? "dch: screen too big to place the cursor "
				      "in the kept tail; caret not reported\n"
				    : "dch: session master predates --cursor; "
				      "restart the session to enable it\n",
				    stderr);
				return 1;
			}
			return rc;
		}
		else
		{
			close(s);
			return 1; /* protocol violation */
		}
	}
}

/* ---- --follow: the screen as a stream of self-delimited frames ----
**
**   dch-frame <len> <rows>x<cols> <crow> <ccol> <cvis>\n<len payload bytes>
**
** The payload is byte-for-byte what `dch --read <name> --ansi` prints, its
** trailing newline included. crow/ccol are 1-based like --cursor's (0 0 when
** the screen rendered over 2 MB and was tail-cut, so the caret has no row);
** cvis is 1/0. Every frame is whole: a caret-only change still carries the
** size and the full screen. A future incompatible format changes the first
** token. One MSG_READ per interval carries the generation of the last screen
** received; an idle session answers DCH_ST_SAME without rendering, so
** following costs a few syscalls per tick. A control connection never
** attaches: nothing is written to the pty, no size is sent. */
#define FOLLOW_MS_DEFAULT 150

struct follow_frame
{
	char *buf;
	size_t len, cap;
	unsigned int rows, cols, crow, ccol, cvis;
	unsigned long gen;
};

/* One round trip on control socket s. since = generation of the last screen
** received, or -1 for "render regardless". Returns 1 (new screen in *f), 0
** (unchanged or busy), -1 (connection lost or silent), 2 (refused, *status
** set). */
static int
follow_fetch(int s, struct ctl_reader *r, long long since,
             struct follow_frame *f, unsigned int *status)
{
	unsigned char req[PKT_HDR + DCH_READ_REQ_MAX], payload[PKT_MAX], type;
	unsigned int len, plen = since < 0 ? 5 : DCH_READ_REQ_MAX;
	int got_meta = 0;

	req[0] = MSG_READ;
	req[1] = (unsigned char)plen;
	req[2] = 0;
	req[3] = DCH_READ_ANSI;
	req[4] = DCH_READ_VISIBLE;
	req[5] = req[6] = 0;
	req[7] = DCH_READ_F_CURSOR | DCH_READ_F_META;
	if (since >= 0)
	{
		req[7] |= DCH_READ_F_SINCE;
		req[8] = (unsigned char)(since & 0xff);
		req[9] = (unsigned char)((since >> 8) & 0xff);
		req[10] = (unsigned char)((since >> 16) & 0xff);
		req[11] = (unsigned char)((since >> 24) & 0xff);
	}
	/* Not send_ctl: write_packet_or_fail exits 1 on a dead master, and a
	** session ending under us is a clean exit 0. One small write on a
	** stream socket is never split. */
	if (write(s, req, PKT_HDR + plen) != (ssize_t)(PKT_HDR + plen))
		return -1;
	f->len = 0;
	f->crow = f->ccol = f->cvis = 0;
	for (;;)
	{
		if (ctl_next_frame(s, r, CTL_IDLE_MS, &type, payload, &len) <= 0)
			return -1;
		if (type == MSG_READ_META && len == DCH_READ_META_LEN)
		{
			f->gen = (unsigned long)payload[0] |
			         ((unsigned long)payload[1] << 8) |
			         ((unsigned long)payload[2] << 16) |
			         ((unsigned long)payload[3] << 24);
			f->rows = (unsigned int)payload[4] |
			          ((unsigned int)payload[5] << 8);
			f->cols = (unsigned int)payload[6] |
			          ((unsigned int)payload[7] << 8);
			got_meta = 1;
		}
		else if (type == MSG_READ_CURSOR && len == DCH_READ_CURSOR_LEN)
		{
			f->crow = ((unsigned int)payload[0] |
			           ((unsigned int)payload[1] << 8)) + 1;
			f->ccol = ((unsigned int)payload[2] |
			           ((unsigned int)payload[3] << 8)) + 1;
			f->cvis = payload[4] ? 1 : 0;
		}
		else if (type == MSG_READ_DATA)
		{
			/* +1: room for --read's closing newline */
			if (f->len + len + 1 > f->cap)
			{
				size_t ncap = (f->len + len + 1) * 2;
				char *nb = realloc(f->buf, ncap);

				if (!nb)
					return -1;
				f->buf = nb;
				f->cap = ncap;
			}
			memcpy(f->buf + f->len, payload, len);
			f->len += len;
		}
		else if (type == MSG_READ_END)
		{
			/* busy: our own queue is drained, so this is the
			** screen outgrowing it — try again next tick */
			if ((len == DCH_ST_SAME && since >= 0) ||
			    len == DCH_ST_BUSY)
				return 0;
			if (len != DCH_ST_OK && len != DCH_ST_TRUNC)
			{
				*status = len;
				return 2;
			}
			if (!got_meta)
			{
				/* a master from before request flags ignores
				** them and answers a plain read */
				*status = DCH_ST_UNSUP;
				return 2;
			}
			if (!f->buf && !(f->buf = malloc(f->cap = 64)))
				return -1;
			f->buf[f->len++] = '\n';
			return 1;
		}
		else
			return -1; /* protocol violation */
	}
}

/* --follow's refusal: the --read statuses, except that a master which
** rejects the new request flags (DCH_ST_ERR) or ignores them (no meta frame,
** DCH_ST_UNSUP here) but still serves a plain read is simply too old. */
static int
follow_refused(unsigned int status)
{
	static char probe[PKT_MAX + 1];

	if ((status == DCH_ST_ERR &&
	     fetch_screen(sock_path, probe, PKT_MAX, CTL_IDLE_MS, 0, 0,
	                  NULL) >= 0) ||
	    status == DCH_ST_UNSUP)
	{
		fputs("dch: session master predates --follow; restart the "
		      "session (dch --restart <name>)\n", stderr);
		return 1;
	}
	return ctl_status_exit(status);
}

static int
do_follow_verb(const char *name)
{
	struct follow_frame a = {0}, b = {0}, *last = &a, *cur = &b, *t;
	struct ctl_reader r = {0};
	const char *e = getenv("DCH_FOLLOW_MS");
	long iv = e ? atol(e) : 0;
	long long since = -1, next;
	unsigned int status = 0;
	int s, rc, sent = 0, fails = 0, ret = 0;
	struct sigaction sa;

	if (iv <= 0)
		iv = FOLLOW_MS_DEFAULT;
	if (iv < 20)
		iv = 20;
	if (iv > 10000)
		iv = 10000;
	/* A reader closing the pipe ends us with exit 0: EPIPE, not a signal. */
	memset(&sa, 0, sizeof sa);
	sa.sa_handler = SIG_IGN;
	sigaction(SIGPIPE, &sa, NULL);

	s = control_connect(name, 0);
	if (s < 0)
		return 1;
	for (;;)
	{
		next = wall_ms() + iv;
		rc = follow_fetch(s, &r, since, cur, &status);
		if (rc < 0)
		{
			close(s);
			s = -1;
			/* Never answered at all, or keeps failing after
			** reconnects: a dead or wedged master. */
			if (!sent || ++fails > 3)
			{
				ret = ctl_dead_exit(&r, "follow");
				break;
			}
			/* Lost mid-stream: the session ended (connect fails:
			** exit 0) or `--restart` dropped control connections
			** (reconnect and render afresh). */
			memset(&r, 0, sizeof r);
			s = control_connect(name, 1);
			if (s < 0)
				break;
			since = -1;
			continue;
		}
		if (rc == 2)
		{
			ret = follow_refused(status);
			break;
		}
		fails = 0;
		if (rc == 1)
		{
			since = (long long)cur->gen;
			if (!sent || cur->len != last->len ||
			    cur->rows != last->rows || cur->cols != last->cols ||
			    cur->crow != last->crow || cur->ccol != last->ccol ||
			    cur->cvis != last->cvis ||
			    memcmp(cur->buf, last->buf, cur->len) != 0)
			{
				printf("dch-frame %zu %ux%u %u %u %u\n", cur->len,
				       cur->rows, cur->cols, cur->crow, cur->ccol,
				       cur->cvis);
				fwrite(cur->buf, 1, cur->len, stdout);
				if (fflush(stdout) != 0 || ferror(stdout))
					break; /* reader went away: exit 0 */
				sent = 1;
				t = last;
				last = cur;
				cur = t;
			}
		}
		/* Sleep out the tick, watching stdout: a reader that closes
		** the pipe while the session is idle must still end us. Linux
		** flags a reader-less pipe with POLLERR whatever was asked;
		** macOS only answers POLLHUP to a POLLOUT poll, which would
		** spin on a writable pipe, so that one is a per-tick probe. */
		for (;;)
		{
			struct pollfd pfd = { 1, 0, 0 };
			long long left = next - wall_ms();

			if (left <= 0)
			{
				pfd.events = POLLOUT;
				left = 0;
			}
			if (poll(&pfd, 1, (int)left) > 0 &&
			    (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)))
				goto out;
			if (pfd.events)
				break;
		}
	}
out:
	if (s >= 0)
		close(s);
	free(a.buf);
	free(b.buf);
	return ret;
}

static int
do_wait_verb(const char *name, const char *pattern, int timeout_ms)
{
	unsigned char payload[PKT_MAX], type;
	struct ctl_reader r = {0};
	unsigned int len;
	size_t plen = strlen(pattern);
	int s, rc;
	struct timeval start, now;

	if (plen == 0 || plen > DCH_WAIT_MAX)
	{
		fprintf(stderr, "dch: --match must be 1..%d bytes\n",
		        DCH_WAIT_MAX);
		return 1;
	}
	s = control_connect(name, 0);
	if (s < 0)
		return 1;
	send_ctl(s, MSG_WAIT, pattern, plen);

	gettimeofday(&start, NULL);
	for (;;)
	{
		int elapsed, left;

		gettimeofday(&now, NULL);
		elapsed = (int)((now.tv_sec - start.tv_sec) * 1000 +
		                (now.tv_usec - start.tv_usec) / 1000);
		left = timeout_ms - elapsed;
		if (left <= 0)
		{
			close(s);
			fprintf(stderr, "dch: wait timed out after %dms\n",
			        timeout_ms);
			return 2;
		}
		rc = ctl_next_frame(s, &r, left, &type, payload, &len);
		if (rc == 0)
			continue; /* loop re-checks the wall clock */
		if (rc < 0)
		{
			close(s);
			return ctl_dead_exit(&r, "wait");
		}
		if (type == MSG_WAIT_HIT)
		{
			fwrite(payload, 1, len, stdout);
			fputc('\n', stdout);
			close(s);
			return 0;
		}
		if (type == MSG_READ_END)
		{
			int e = ctl_status_exit(len);

			close(s);
			return e ? e : 1; /* a status frame here is never a hit */
		}
	}
}

/* Legacy fallback encoding for --keys against a mirror-less session: a
** fixed xterm-default table, blind to kitty/application modes. */
static int
legacy_keys(const char *combo, char *out, size_t outsz)
{
	static const struct { const char *name; const char *seq; } tab[] = {
		{"enter", "\r"}, {"esc", "\x1b"}, {"escape", "\x1b"},
		{"tab", "\t"}, {"space", " "}, {"backspace", "\x7f"},
		{"up", "\x1b[A"}, {"down", "\x1b[B"}, {"right", "\x1b[C"},
		{"left", "\x1b[D"}, {"home", "\x1b[H"}, {"end", "\x1b[F"},
		{"pgup", "\x1b[5~"}, {"pgdn", "\x1b[6~"},
		{"delete", "\x1b[3~"}, {"insert", "\x1b[2~"},
		{"f1", "\x1bOP"}, {"f2", "\x1bOQ"}, {"f3", "\x1bOR"},
		{"f4", "\x1bOS"}, {"f5", "\x1b[15~"}, {"f6", "\x1b[17~"},
		{"f7", "\x1b[18~"}, {"f8", "\x1b[19~"}, {"f9", "\x1b[20~"},
		{"f10", "\x1b[21~"}, {"f11", "\x1b[23~"}, {"f12", "\x1b[24~"},
	};
	size_t k;
	int alt = 0, ctrl = 0;
	char pos = 0;

	for (;;)
	{
		if (strncasecmp(combo, "ctrl+", 5) == 0)
		{
			ctrl = 1;
			combo += 5;
		}
		else if (strncasecmp(combo, "alt+", 4) == 0)
		{
			alt = 1;
			combo += 4;
		}
		else if (strncasecmp(combo, "shift+", 6) == 0)
			combo += 6; /* legacy table can't encode shift chords */
		else
			break;
	}
	if (ctrl && combo[0] && !combo[1])
	{
		char c = combo[0];
		if (c >= 'A' && c <= 'Z')
			c += 32;
		if (c >= 'a' && c <= 'z')
			pos = c & 037;
		else if (c == '[')
			pos = 0x1b;
		else
			return -1;
		snprintf(out, outsz, "%s%c", alt ? "\x1b" : "", pos);
		return 0;
	}
	if (combo[0] && !combo[1])
	{
		snprintf(out, outsz, "%s%c", alt ? "\x1b" : "", combo[0]);
		return 0;
	}
	for (k = 0; k < sizeof(tab) / sizeof(tab[0]); k++)
		if (strcasecmp(tab[k].name, combo) == 0)
		{
			snprintf(out, outsz, "%s%s", alt ? "\x1b" : "",
			         tab[k].seq);
			return 0;
		}
	return -1;
}

/* Ask the master to re-exec itself onto the current binary, in place. The ACK
** arrives on this very socket from the NEW image (the fd survives execvp), so
** an OK here means the new binary is serving; DCH_ST_ERR means the exec failed
** and the OLD one rolled back and is still serving. Either way the session,
** its child process and its scrollback are untouched. */
static int
do_restart_verb(const char *name, int no_version, int quiet)
{
	unsigned char payload[PKT_MAX], type;
	struct ctl_reader r = {0};
	unsigned int len;
	int s, rc;

	/* Returns 0 restarted, 1 tried and failed, 2 nothing answering (a dead
	** socket), 3 sidecar missing (age unknown, treated as not restartable
	** this run). --all treats 2 and 3 as "not this command's problem" — 3 is
	** the state of every session on the first upgrade to a dch that has
	** live restart, or any session whose sidecar tmp_cleaner has removed. */
	s = control_connect(name, quiet);
	if (s < 0)
		return 2;
	/* No version sidecar is UNKNOWN age, not proven old: macOS's
	** tmp_cleaner deletes idle sidecars from /tmp after 3 days (plain
	** files, unlike the socket node) even off a live, current master,
	** and the master's self-heal tick (default hourly, DCH_HEAL_MS
	** override) re-stamps a missing .ver on its own. Say so instead of
	** waiting out the idle timeout for silence. */
	if (no_version)
	{
		close(s);
		fprintf(stderr, "dch: %s: version sidecar missing — age unknown,"
		        " not\n     proven old (idle sidecars get cleaned from"
		        " /tmp; the master\n     re-stamps its own within a heal"
		        " tick). Retry shortly; if\n     restart keeps failing,"
		        " recreate the session\n", name);
		return 3;
	}
	/* First say this image takes the ring handover over (#121): a master
	** that hears no caps hands none over, as to a pre-1.43 dch. An older
	** master answers DCH_ST_UNSUP; any ACK will do. */
	{
		unsigned char caps = DCH_RESTART_F_RING;

		send_ctl(s, MSG_RESTART_CAPS, &caps, 1);
		rc = ctl_next_frame(s, &r, CTL_IDLE_MS, &type, payload, &len);
		if (rc <= 0)
		{
			close(s);
			return ctl_dead_exit(&r, "restart");
		}
	}
	/* Tell the master which binary to land on: its own dch_exe was
	** resolved when the session started, and on a versioned prefix
	** (Homebrew Cellar, Nix store) that path still points at the old
	** build after an upgrade — re-execing it would report success and
	** change nothing. dch_exe here is this process's own, i.e. the new
	** one. Over PKT_MAX it is dropped; the master falls back to its own. */
	{
		size_t elen = dch_exe ? strlen(dch_exe) : 0;

		if (elen > PKT_MAX)
			elen = 0;
		send_ctl(s, MSG_RESTART, (const unsigned char *)dch_exe,
		         (unsigned int)elen);
	}

	/* CTL_IDLE_MS is generous for this: the master answers after it has
	** re-execed and re-read its whole state, which is still microseconds. */
	rc = ctl_next_frame(s, &r, CTL_IDLE_MS, &type, payload, &len);
	if (rc <= 0)
	{
		close(s);
		return ctl_dead_exit(&r, "restart");
	}
	close(s);
	if (type != MSG_ACK)
		return 1;
	if (len == DCH_ST_OK)
	{
		/* The ACK proves a new image is serving, not that it is THIS
		** version — the master may have fallen back to its own path.
		** The sidecar is written by whoever is serving now, so it is
		** the only honest answer. */
		const char *v = session_version(name);

		if (v && strcmp(v, DCH_VERSION) != 0)
		{
			fprintf(stderr, "dch: %s: restarted, but still on dch "
			        "%s (expected %s)\n", name, v, DCH_VERSION);
			return 1;
		}
		return 0;	/* master_print() says so */
	}
	if (len == DCH_ST_ERR)
	{
		fprintf(stderr, "dch: %s: re-exec failed; the session is still "
		        "running on its old master\n", name);
		return 1;
	}
	if (len == DCH_ST_BUSY)
	{
		/* The resume blob does not carry an arm or a hold. */
		fprintf(stderr, "dch: %s: a respawn is pending (armed or held);"
		        " retry once it is done, or `dch --respawn %s --cancel`"
		        "\n", name, name);
		return 1;
	}
	return ctl_status_exit(len);
}

/* MSG_RESPAWN to the master at `path`: op 'a' with cmd, 'h' (hold) or 'c'
** (cancel). The MSG_ACK status (an old master answers DCH_ST_UNSUP), -3 when
** the argv does not fit one frame, -4 when nothing listens, else -1/-2 for a
** master that went quiet mid-answer / never answered (ctl_dead_exit's two
** cases). */
static int
respawn_req(const char *path, int op, char **cmd, int ncmd)
{
	unsigned char req[PKT_MAX], payload[PKT_MAX], type;
	struct ctl_reader r = {0};
	unsigned int len;
	size_t fill = 1, need = 1;
	int s, rc, k;

	req[0] = (unsigned char)op;
	for (k = 0; k < ncmd; k++)
		need += strlen(cmd[k]) + 1;
	/* One frame carries the whole argv; nothing reassembles more. */
	if (need > sizeof req)
		return -3;
	for (k = 0; k < ncmd; k++)
	{
		size_t l = strlen(cmd[k]) + 1;

		memcpy(req + fill, cmd[k], l);
		fill += l;
	}
	s = control_connect_path(path);
	if (s < 0)
		return -4;
	send_ctl(s, MSG_RESPAWN, req, fill);
	rc = ctl_next_frame(s, &r, CTL_IDLE_MS, &type, payload, &len);
	close(s);
	if (rc <= 0)
		return r.got_any ? -1 : -2;
	/* the status is a 16-bit wire field: never one of the codes above */
	return type == MSG_ACK && len <= 0xffff ? (int)len : DCH_ST_ERR;
}

/* dch --passive/--active <name> --pid <pid> (#566): MSG_PASSIVE marks the
** attached client with that peer pid. 0 done; 1 with a one-line reason. */
static int
do_passive_verb(const char *name, long pid, int on)
{
	unsigned char req[5], payload[PKT_MAX], type;
	struct ctl_reader r = {0};
	unsigned int len;
	int s, rc;

	if (pid <= 0)
	{
		fprintf(stderr, "dch: --%s needs --pid <pid>\n",
		        on ? "passive" : "active");
		return 1;
	}
	if (make_sock_path(name) < 0)
		return 1;
	if ((s = control_connect_path(sock_path)) < 0)
	{
		if (errno == EAGAIN)
			fprintf(stderr, stuck_fmt, name);
		else
			fprintf(stderr, "dch: no session: %s\n", name);
		return 1;
	}
	req[0] = (unsigned char)(on != 0);
	req[1] = (unsigned char)(pid & 0xff);
	req[2] = (unsigned char)((pid >> 8) & 0xff);
	req[3] = (unsigned char)((pid >> 16) & 0xff);
	req[4] = (unsigned char)((pid >> 24) & 0xff);
	send_ctl(s, MSG_PASSIVE, req, sizeof req);
	rc = ctl_next_frame(s, &r, CTL_IDLE_MS, &type, payload, &len);
	close(s);
	if (rc <= 0)
		return ctl_dead_exit(&r, on ? "passive" : "active");
	if (type == MSG_ACK && len == DCH_ST_ERR)
	{
		fprintf(stderr, "dch: %s: no attached client with pid %ld\n",
		        name, pid);
		return 1;
	}
	return ctl_status_exit(type == MSG_ACK ? len : DCH_ST_ERR);
}

/* Arm a respawn (or, on a held session, perform it now); no command = hold,
** cancel = drop the arm (and end a held session). */
static int
do_respawn_verb(const char *name, char **cmd, int ncmd, int cancel)
{
	struct ctl_reader dead = {0};
	size_t need = 1;
	int k, st;

	if (ncmd && !cmd[0][0])
	{
		fprintf(stderr, "dch: --respawn: empty command\n");
		return 1;
	}
	if (make_sock_path(name) < 0)
		return 1;
	st = respawn_req(sock_path, cancel ? 'c' : ncmd ? 'a' : 'h', cmd, ncmd);
	if (st == -3)
	{
		for (k = 0; k < ncmd; k++)
			need += strlen(cmd[k]) + 1;
		fprintf(stderr, "dch: --respawn: command is %zu bytes, the "
		        "limit is %d\n", need - 1, PKT_MAX - 1);
		return 1;
	}
	if (st == -4 && errno == EAGAIN)
	{
		fprintf(stderr, stuck_fmt, name);
		return 1;
	}
	if (st == -4)
	{
		fprintf(stderr, "dch: no session: %s\n", name);
		return 1;
	}
	if (st < 0)
	{
		dead.got_any = st == -1;
		return ctl_dead_exit(&dead, "respawn");
	}
	if (st == DCH_ST_ERR)
	{
		fprintf(stderr, "dch: %s: respawn request rejected\n", name);
		return 1;
	}
	return ctl_status_exit((unsigned int)st);
}

/* Print s[0..n) as a JSON string. Invalid UTF-8 becomes U+FFFD so the output
** always parses: the exit tail is raw pty bytes, maybe cut mid-character.
** ponytail: lead/continuation check only; overlongs past C0/C1 and encoded
** surrogates pass through. */
static void
json_bytes(const unsigned char *s, size_t n)
{
	size_t i = 0, k, l;

	putchar('"');
	while (i < n)
	{
		unsigned char c = s[i];

		if (c == '"' || c == '\\')
		{
			printf("\\%c", c);
			i++;
			continue;
		}
		if (c < 0x20 || c == 0x7f)
		{
			printf("\\u%04x", c);
			i++;
			continue;
		}
		l = c < 0x80 ? 1 : (c >= 0xc2 && c <= 0xdf) ? 2
		  : (c & 0xf0) == 0xe0 ? 3 : (c >= 0xf0 && c <= 0xf4) ? 4 : 0;
		for (k = 1; l && k < l; k++)
			if (i + k >= n || (s[i + k] & 0xc0) != 0x80)
				l = 0;
		if (!l)
		{
			fputs("\\ufffd", stdout);
			i++;
			continue;
		}
		fwrite(s + i, 1, l, stdout);
		i += l;
	}
	putchar('"');
}

/* Next NUL-terminated field of a MSG_CMD reply, or NULL when it runs out. */
static char *
cmd_field(unsigned char **p, const unsigned char *end)
{
	unsigned char *f = *p, *z = memchr(f, '\0', (size_t)(end - f));

	if (!z)
		return NULL;
	*p = z + 1;
	return (char *)f;
}

/* A parsed MSG_CMD reply. buf owns the strings; argv is malloc'd. */
struct cmd_info
{
	unsigned char *buf;
	long pid;			/* 0 while held */
	const char *state;		/* running | armed | held */
	int code, sig;			/* -1 / 0 until a child is reaped under an arm */
	int argc;
	char **argv;			/* argc entries + NULL */
	const unsigned char *tail;	/* raw output since the arm */
	size_t tail_len;
	int stat;			/* 1: the master sent MSG_CMD_STAT */
	unsigned int rows, cols, clients;	/* pty winsize, attached */
	unsigned int passive;		/* passive clients (#566); 0 from older */
	char ps[DCH_CMD_STATUS_MAX];	/* MSG_CMD_STATUS's payload (#938) */
	size_t ps_len;			/* 0: no record, or an older master */
};

static void
cmd_info_free(struct cmd_info *ci)
{
	free(ci->buf);
	free(ci->argv);
	memset(ci, 0, sizeof *ci);
}

/* MSG_CMD to the master at `path`. 0 = *ci filled; a positive master status
** (DCH_ST_UNSUP from an old one); -4 nothing listens; -1/-2 the master went
** quiet mid-answer / never answered; -3 a malformed reply. `flags` are
** DCH_CMD_F_*: with DCH_CMD_F_STAT a master that knows it fills ci->stat and
** the size fields; an older one ignores the byte. */
static int
cmd_query_f(const char *path, struct cmd_info *ci, unsigned char flags)
{
	unsigned char payload[PKT_MAX], type, *buf = NULL, *q;
	const unsigned char *end;
	const char *pid, *code, *sig, *ac;
	struct ctl_reader r = {0};
	unsigned int len;
	size_t fill = 0;
	int s, rc, k;

	memset(ci, 0, sizeof *ci);
	s = control_connect_path(path);
	if (s < 0)
		return -4;
	send_ctl(s, MSG_CMD, &flags, flags ? 1 : 0);
	for (;;)
	{
		rc = ctl_next_frame(s, &r, CTL_IDLE_MS, &type, payload, &len);
		if (rc <= 0)
		{
			close(s);
			free(buf);
			return r.got_any ? -1 : -2;
		}
		if (type == MSG_CMD_STAT)
		{
			if (len == DCH_CMD_STAT_LEN ||
			    len == DCH_CMD_STAT_LEN2)
			{
				ci->stat = 1;
				ci->rows = payload[0] | (unsigned int)payload[1] << 8;
				ci->cols = payload[2] | (unsigned int)payload[3] << 8;
				ci->clients = payload[4] |
				              (unsigned int)payload[5] << 8;
				ci->passive = len < DCH_CMD_STAT_LEN2 ? 0
				    : payload[6] | (unsigned int)payload[7] << 8;
			}
			continue;
		}
		if (type == MSG_CMD_STATUS)
		{
			if (len <= sizeof ci->ps)
			{
				memcpy(ci->ps, payload, len);
				ci->ps_len = len;
			}
			continue;
		}
		if (type != MSG_READ_DATA)
			break;
		if (!len)	/* realloc(buf, 0) may free buf and return NULL */
			continue;
		{
			unsigned char *nb = realloc(buf, fill + len);

			if (!nb)
			{
				close(s);
				free(buf);
				return -3;
			}
			buf = nb;
			memcpy(buf + fill, payload, len);
			fill += len;
		}
	}
	close(s);
	if (type != MSG_READ_END || len != DCH_ST_OK)
	{
		free(buf);
		return type == MSG_READ_END || type == MSG_ACK ? (int)len
		                                               : DCH_ST_ERR;
	}

	q = buf;
	end = buf + fill;
	pid = buf ? cmd_field(&q, end) : NULL;
	ci->state = pid ? cmd_field(&q, end) : NULL;
	code = ci->state ? cmd_field(&q, end) : NULL;
	sig = code ? cmd_field(&q, end) : NULL;
	ac = sig ? cmd_field(&q, end) : NULL;
	ci->buf = buf;
	if (!ac || atoi(ac) < 0 ||
	    !(ci->argv = calloc((size_t)atoi(ac) + 1, sizeof(char *))))
	{
		cmd_info_free(ci);
		return -3;
	}
	ci->pid = atol(pid);
	ci->code = atoi(code);
	ci->sig = atoi(sig);
	for (k = 0; k < atoi(ac); k++)
		if (!(ci->argv[k] = cmd_field(&q, end)))
		{
			cmd_info_free(ci);
			return -3;
		}
	ci->argc = k;
	ci->tail = q;
	ci->tail_len = (size_t)(end - q);
	return 0;
}

/* The passive clients attached at `path` (#566); 0 from a master before it
** or none listening. */
static int
passive_clients_on(const char *path)
{
	struct cmd_info ci;
	int n;

	if (cmd_query_f(path, &ci, DCH_CMD_F_STAT | DCH_CMD_F_PASSIVE) != 0)
		return 0;
	n = (int)ci.passive;
	cmd_info_free(&ci);
	return n;
}

/* --xray --perf (#853): one {"schema":1,"perf":{...}} line, each value
** ms from this process's exec (the kernel's start time, so a caller's
** spawn cost counts); -1 is a point this verb did not reach. */
static struct
{
	int on, sent;
	long long base;	/* the exec, CLOCK_MONOTONIC us */
	long long exec, res, query, load, snap, blk[3];	/* us from base */
	unsigned long long bytes;
} xr_pf;
static long long xr_pf_main;	/* main()'s entry, CLOCK_MONOTONIC us */
static unsigned long long xr_rd_bytes;	/* every transcript read's (#894) */

static long long
xr_pf_us(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long long)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

/* the exec's age now in us, from the kernel; -1 unknown */
static long long
xr_pf_age(void)
{
	struct timespec ts;
#ifdef __APPLE__
	struct proc_bsdinfo bi;

	if (proc_pidinfo(getpid(), PROC_PIDTBSDINFO, 0, &bi, sizeof bi) !=
	    (int)sizeof bi)
		return -1;
	clock_gettime(CLOCK_REALTIME, &ts);
	return ((long long)ts.tv_sec - (long long)bi.pbi_start_tvsec) * 1000000 +
	       ts.tv_nsec / 1000 - (long long)bi.pbi_start_tvusec;
#elif defined(__linux__)
	char b[1024], *p;
	unsigned long long st = 0;
	long hz = sysconf(_SC_CLK_TCK);
	FILE *fp = fopen("/proc/self/stat", "r");
	size_t n = fp ? fread(b, 1, sizeof b - 1, fp) : 0;
	int k;

	if (fp)
		fclose(fp);
	b[n] = '\0';
	/* field 22, counted after the comm's closing ")" (field 2) */
	if (!(p = strrchr(b, ')')) || hz <= 0)
		return -1;
	for (k = 2; k < 22 && p; k++)
		p = strchr(p + 1, ' ');
	if (!p || sscanf(p + 1, "%llu", &st) != 1)
		return -1;
	clock_gettime(CLOCK_BOOTTIME, &ts);
	return (long long)ts.tv_sec * 1000000 + ts.tv_nsec / 1000 -
	       (long long)(st * 1000000ULL / (unsigned long long)hz);
#else
	(void)ts;
	return -1;
#endif
}

static void
xr_pf_init(void)
{
	long long now = xr_pf_us(), age = xr_pf_age();
	int b;

	xr_pf.on = 1;
	/* no kernel start, or one past main's (a tick's rounding): main's */
	xr_pf.base = age < 0 || now - age > xr_pf_main ? xr_pf_main : now - age;
	xr_pf.exec = xr_pf_main - xr_pf.base;
	xr_pf.res = xr_pf.query = xr_pf.load = xr_pf.snap = -1;
	for (b = 0; b < 3; b++)
		xr_pf.blk[b] = -1;
}

/* *v, once: now */
static void
xr_pf_at(long long *v)
{
	if (xr_pf.on && *v < 0)
		*v = xr_pf_us() - xr_pf.base;
}

static void
xr_pf_put(FILE *o, const char *k, long long v, int *first)
{
	if (v >= 0)
		fprintf(o, "%s\"%s\":%lld.%lld", *first ? "" : ",", k, v / 1000,
		        v % 1000 / 100);
	if (v >= 0)
		*first = 0;
}

/* the line, once; fields only for the points reached */
static void
xr_pf_print(void)
{
	static const char *bn[3] = { "tasks", "memory", "schedules" };
	static const int order[3] = { 2, 0, 1 };
	int first = 1, bf = 1, i;

	if (!xr_pf.on || xr_pf.sent)
		return;
	xr_pf.sent = 1;
	fputs("{\"schema\":1,\"perf\":{", stdout);
	xr_pf_put(stdout, "exec_ms", xr_pf.exec, &first);
	xr_pf_put(stdout, "resolve_ms", xr_pf.res, &first);
	xr_pf_put(stdout, "query_ms", xr_pf.query, &first);
	xr_pf_put(stdout, "load_ms", xr_pf.load, &first);
	if (xr_pf.load >= 0)
		printf(",\"bytes\":%llu", xr_pf.bytes);
	for (i = 0; i < 3; i++)
	{
		if (xr_pf.blk[order[i]] < 0)
			continue;
		if (bf)
			printf("%s\"blocks\":{", first ? "" : ",");
		xr_pf_put(stdout, bn[order[i]], xr_pf.blk[order[i]], &bf);
		first = 0;
	}
	if (!bf)
		putchar('}');
	xr_pf_put(stdout, "snapshot_ms", xr_pf.snap, &first);
	fputs("}}\n", stdout);
	(void)fflush(stdout);
}

/* a transcript read's end: the first one's ms and bytes */
static void
xr_pf_read(uint64_t bytes)
{
	if (xr_pf.on && xr_pf.load < 0)
		xr_pf.bytes = bytes;
	xr_rd_bytes += bytes;
	xr_pf_at(&xr_pf.load);
}

/* #885 (XI120): --search/--since sum every window, overlaps and rounds;
** the perf bytes is the range covered, so never past the file */
static uint64_t
xr_pf_cap(uint64_t bytes, uint64_t size)
{
	return bytes < size ? bytes : size;
}

/* every whole read below stamps the perf line's load (3.8's range) */
static int
xr_pf_claude_read(struct xr_claude *d, int fd, uint64_t size, int *capped)
{
	int rc = xr_claude_read(d, fd, size, capped);
	uint64_t r = xr_lim.head + xr_lim.tail;

	if (rc == 0)
		xr_pf_read(size < r ? size : r);
	return rc;
}
#define xr_claude_read xr_pf_claude_read

/* #874 (XI105): the light read (--search, --since, --ref) is the same range
** as the whole one's; the tail read's bytes are [from, to), none when
** from >= to (a state hit with no growth reads nothing) */
static int
xr_pf_claude_newest(struct xr_claude *d, int fd, uint64_t size, int *capped)
{
	int rc = xr_claude_newest(d, fd, size, capped);
	uint64_t r = xr_lim.head + xr_lim.tail;

	if (rc == 0)
		xr_pf_read(size < r ? size : r);
	return rc;
}
#define xr_claude_newest xr_pf_claude_newest

/* the unwrapped tail read: the #define below is object-like, so
** (xr_claude_tail)(...) still runs the wrapper (#885, XI118) */
static int
xr_claude_tail_raw(struct xr_claude *d, int fd, uint64_t from, uint64_t to)
{
	return xr_claude_tail(d, fd, from, to);
}

static int
xr_pf_claude_tail(struct xr_claude *d, int fd, uint64_t from, uint64_t to)
{
	int rc = xr_claude_tail(d, fd, from, to);

	if (rc == 0 && to > from)
		xr_pf_read(to - from);
	return rc;
}
#define xr_claude_tail xr_pf_claude_tail

static int
cmd_query(const char *path, struct cmd_info *ci)
{
	int rc = cmd_query_f(path, ci, 0), e = errno;

	if (xr_pf.res >= 0)	/* the master's answer after the resolve */
		xr_pf_at(&xr_pf.query);
	errno = e;	/* callers read cmd_query's errno (EAGAIN: stuck) */
	return rc;
}

/* `dch --cmd`: what the session is running right now, as one JSON object:
** {"pid","state","argv","exit_code","exit_signal","tail"}. pid is null while
** held; exit_* are null until a child is reaped under an arm. */
static int
do_cmd_verb(const char *name)
{
	struct cmd_info ci;
	struct ctl_reader dead = {0};
	int k, st;

	if (make_sock_path(name) < 0)
		return 1;
	st = cmd_query(sock_path, &ci);
	if (st == -4 && errno == EAGAIN)
	{
		fprintf(stderr, stuck_fmt, name);
		return 1;
	}
	if (st == -4)
	{
		fprintf(stderr, "dch: no session: %s\n", name);
		return 1;
	}
	if (st == -1 || st == -2)
	{
		dead.got_any = st == -1;
		return ctl_dead_exit(&dead, "cmd");
	}
	if (st == -3)
	{
		fprintf(stderr, "dch: malformed cmd response\n");
		return 1;
	}
	if (st > 0)
		return ctl_status_exit((unsigned int)st);
	if (ci.pid > 0)
		printf("{\"pid\":%ld,\"state\":", ci.pid);
	else
		fputs("{\"pid\":null,\"state\":", stdout);
	json_bytes((const unsigned char *)ci.state, strlen(ci.state));
	fputs(",\"argv\":[", stdout);
	for (k = 0; k < ci.argc; k++)
	{
		if (k)
			putchar(',');
		json_bytes((const unsigned char *)ci.argv[k],
		           strlen(ci.argv[k]));
	}
	fputs("],\"exit_code\":", stdout);
	if (ci.code >= 0)
		printf("%d", ci.code);
	else
		fputs("null", stdout);
	fputs(",\"exit_signal\":", stdout);
	if (ci.sig > 0)
		printf("%d", ci.sig);
	else
		fputs("null", stdout);
	fputs(",\"tail\":", stdout);
	json_bytes(ci.tail, ci.tail_len);
	puts("}");
	cmd_info_free(&ci);
	return 0;
}

static int
do_keys_verb(const char *name, char **combos, int ncombos)
{
	unsigned char spec[PKT_MAX], payload[PKT_MAX], type;
	struct ctl_reader r = {0};
	unsigned int len;
	size_t fill = 0;
	int s, rc, k;

	if (ncombos <= 0)
	{
		fprintf(stderr, "dch: --keys needs at least one key\n");
		return 1;
	}
	for (k = 0; k < ncombos; k++)
	{
		size_t l = strlen(combos[k]);
		if (fill + l + 1 > sizeof(spec))
		{
			fprintf(stderr, "dch: too many keys in one call\n");
			return 1;
		}
		memcpy(spec + fill, combos[k], l);
		fill += l;
		spec[fill++] = '\0'; /* NUL-separated wire format */
	}

	s = control_connect(name, 0);
	if (s < 0)
		return 1;
	send_ctl(s, MSG_KEYS, spec, fill - 1); /* drop trailing NUL */

	rc = ctl_next_frame(s, &r, CTL_IDLE_MS, &type, payload, &len);
	if (rc <= 0)
	{
		close(s);
		return ctl_dead_exit(&r, "keys");
	}
	if (type != MSG_ACK)
	{
		close(s);
		return 1;
	}
	if (len == DCH_ST_NOVT || len == DCH_ST_ERR)
	{
		/* Mirror-less session: fall back to a fixed legacy table so
		** the common chords still land; warn that mode-aware apps
		** (kitty protocol, application cursor keys) may see the
		** wrong encoding. */
		char one[16];
		char bytes[PKT_MAX];
		size_t bfill = 0;

		for (k = 0; k < ncombos; k++)
		{
			if (legacy_keys(combos[k], one, sizeof(one)) < 0)
			{
				fprintf(stderr, "dch: unknown key: %s\n",
				        combos[k]);
				close(s);
				return 1;
			}
			size_t l = strlen(one);
			if (bfill + l > sizeof(bytes))
				break;
			memcpy(bytes + bfill, one, l);
			bfill += l;
		}
		send_ctl(s, MSG_PUSH, bytes, bfill);
		fprintf(stderr, "dch: session has no terminal mirror; sent "
		        "legacy key encoding (mode-aware apps may "
		        "misread modified keys)\n");
		close(s);
		return 0;
	}
	close(s);
	if (len != DCH_ST_OK)
		fprintf(stderr, "dch: unknown key in: %s...\n", combos[0]);
	return len == DCH_ST_OK ? 0 : 1;
}

static int
do_send_verb(const char *name, char **words, int nwords, int press_enter)
{
	unsigned char payload[PKT_MAX], type;
	struct ctl_reader r = {0};
	unsigned int len;
	int s, k;

	if (nwords == 0 && !press_enter)
	{
		fprintf(stderr, "dch: --send needs text\n");
		return 1;
	}
	s = control_connect(name, 0);
	if (s < 0)
		return 1;
	for (k = 0; k < nwords; k++)
	{
		const char *w = words[k];
		size_t l = strlen(w), off;

		for (off = 0; off < l; off += PKT_MAX)
		{
			size_t chunk = l - off > PKT_MAX ? PKT_MAX : l - off;
			send_ctl(s, MSG_PUSH, w + off, chunk);
		}
		if (k + 1 < nwords)
			send_ctl(s, MSG_PUSH, " ", 1);
	}
	if (press_enter)
		send_ctl(s, MSG_PUSH, "\r", 1);
	/* #307: did it all go in? A master before MSG_PUSH_END answers
	** DCH_ST_UNSUP (before 1.45.2 nothing): taken as yes, as before. */
	send_ctl(s, MSG_PUSH_END, NULL, 0);
	k = ctl_next_frame(s, &r, CTL_IDLE_MS, &type, payload, &len);
	close(s);
	if (k > 0 && type == MSG_ACK && len == DCH_ST_BUSY)
	{
		fprintf(stderr, "dch: %s: input dropped: the program is not "
		        "reading (4 MB held); the text's start may still be in "
		        "its input\n", name);
		return 1;
	}
	return 0;
}

/* --spawn --env KEY=VAL collected from argv (strings persist for putenv). */
#define SPAWN_ENV_MAX 32
static char *spawn_env[SPAWN_ENV_MAX];
static int spawn_env_n;
/* --revive --unset KEY (#466): removed after --env, before DCH_SESSION. */
static char *spawn_unset[SPAWN_ENV_MAX];
static int spawn_unset_n;

static int
do_spawn_verb(char *exe, const char *name, int cols, int rows,
              char **inner_argv, int inner_argc, int quiet)
{
	unsigned char payload[PKT_MAX], type;
	struct ctl_reader r = {0};
	struct winsize ws;
	unsigned char req[4] = { DCH_READ_PLAIN, DCH_READ_VISIBLE, 0, 0 };
	unsigned int len;
	struct packet pkt;
	char *default_argv[] = { NULL, NULL };
	struct stat st;
	int s, rc;

	if (refuse_id_name(name))
		return 2;
	if (make_sock_path(name) < 0)
		return 1;
	if (stat(sock_path, &st) == 0 && S_ISSOCK(st.st_mode))
	{
		/* Live master answers a connect; refuse to clobber it. A
		** stale socket (dead master) just gets unlinked below. */
		int probe = control_connect(name, 1);
		if (probe < 0 && errno == EAGAIN)
			return 1;	/* stuck, not dead: never unlinked (#265) */
		if (probe >= 0)
		{
			close(probe);
			fprintf(stderr, "dch: session already exists: %s\n",
			        name);
			return 1;
		}
	}
	unlink(sock_path);

	if (inner_argc == 0)
	{
		char *sh = getenv("SHELL");

		default_argv[0] = sh && *sh ? sh : "/bin/sh";
		inner_argv = default_argv;
	}
	/* Caller env first; DCH_SESSION is force-set after, so --env cannot
	** spoof session identity. (TERM below is only defaulted when absent
	** or dumb — a caller-supplied TERM legitimately wins.) */
	strip_caller_agent();
	{
		/* Socket-location keys are dch's own, like DCH_SESSION: --env/
		** --unset must not point the session's dch calls elsewhere (#471). */
		static const char *const keep[] = { "DCH_SOCKET_DIR", "XDG_RUNTIME_DIR" };
		char *own[2];
		int k;

		for (k = 0; k < 2; k++)
		{
			const char *v = getenv(keep[k]);

			own[k] = v ? strdup(v) : NULL;
		}
		for (rc = 0; rc < spawn_env_n; rc++)
			putenv(spawn_env[rc]);
		for (rc = 0; rc < spawn_unset_n; rc++)
			unsetenv(spawn_unset[rc]);
		for (k = 0; k < 2; k++)
		{
			if (own[k])
				setenv(keep[k], own[k], 1);
			else
				unsetenv(keep[k]);
			free(own[k]);
		}
	}
	setenv("DCH_SESSION", name, 1);
	/* Headless spawns often run where TERM is unset or "dumb" (cron, CI,
	** daemons); the mirror is xterm-compatible, so give TUIs a terminal
	** they will actually draw on. */
	{
		const char *term = getenv("TERM");

		if (!term || !*term || strcmp(term, "dumb") == 0)
			setenv("TERM", "xterm-256color", 1);
	}
	{
		char sz[32];

		snprintf(sz, sizeof sz, "%dx%d", cols, rows);
		setenv("DCH_SPAWN_SIZE", sz, 1);
	}
	rc = spawn_master(exe, name, sock_path, inner_argv);
	unsetenv("DCH_SPAWN_SIZE");
	if (rc < 0)
	{
		fprintf(stderr, "dch: failed to spawn session\n");
		return 1;
	}

	s = control_connect(name, 0);
	if (s < 0)
		return 1;

	/* Give the child a real grid immediately (headless: no attacher will
	** send a WINCH later). */
	memset(&ws, 0, sizeof(ws));
	ws.ws_col = cols;
	ws.ws_row = rows;
	memset(&pkt, 0, sizeof(pkt));
	pkt.type = MSG_WINCH;
	memcpy(&pkt.u.ws, &ws, sizeof(ws));
	write_packet_or_fail(s, &pkt);

	/* Throwaway read: a control verb opens the -w pty gate, so the
	** child's startup output flows into the mirror instead of blocking
	** on a full kernel pty buffer. The response doubles as "master is
	** alive and answering". */
	send_ctl(s, MSG_READ, req, sizeof(req));
	do
		rc = ctl_next_frame(s, &r, CTL_IDLE_MS, &type, payload, &len);
	while (rc == 1 && type == MSG_READ_DATA);
	close(s);

	/* No READ_END is not a failure: spawn_master saw the program exec,
	** and a master gone before it answered means it already exited
	** (`--spawn s true`). Its end is in the history record. */
	if (!quiet)
		printf("%s\n", name);
	return 0;
}

/* ---- agent-aware --restart --all (Claude Code) ----------------------
**
** After the master pass, `--restart --all` restarts the Claude Code agents
** that run AS a session's command once the installed CLI differs from the
** running one (-f: all of them). Per agent: type a pause message, wait until
** it is provably idle, arm a #021 hold and type /exit, read the session id
** from the `claude --resume <id>` line in the exit tail, respawn the same
** argv with --resume <id>, wait for the new composer, type a resume message.
** Every keystroke goes through a composer gate that wants the empty composer
** on screen — Enter on a permission prompt would approve a tool call — so
** the whole step needs the terminal mirror and dch-lite skips it. */

/* First regular, executable <dir>/<name> along path, the way execvp()
** searches it: an empty component means cwd. Leaves the hit in out and
** returns 0, or returns -1 with out empty. Shared with the master's record. */
int
path_lookup(const char *name, const char *path, const char *cwd,
            char *out, size_t outsz)
{
	const char *dir = path, *e;
	struct stat st;

	for (; dir; dir = e ? e + 1 : NULL)
	{
		int l;

		e = strchr(dir, ':');
		l = e ? (int)(e - dir) : (int)strlen(dir);
		snprintf(out, outsz, "%.*s/%s", l ? l : (int)strlen(cwd),
		         l ? dir : cwd, name);
		if (stat(out, &st) == 0 && S_ISREG(st.st_mode) &&
		    access(out, X_OK) == 0)
			return 0;
	}
	out[0] = '\0';
	return -1;
}

/* One Claude session record (~/.claude/sessions/<pid>.json). */
struct crec
{
	long pid, upd;		/* upd = statusUpdatedAt, epoch ms */
	int depth;		/* generations below the scan root */
	char sid[64], ver[64], status[32], cwd[1024], name[256];
	char nsrc[32];		/* nameSource, "" none (#823) */
	char wait[256];		/* waitingFor, with status "waiting" (#806) */
	char rec[1400];		/* the record's path */
};

struct crec_scan
{
	long root;
	int verify, n;		/* n = live Claudes under root, as joined */
	int all;		/* every live record under root */
	long pid[16];		/* the first 16 of them */
	struct crec best;	/* the shallowest of them */
	const char *want;	/* held: one of them runs this id (#314) */
	int held;
};

static long
env_ms(const char *key, long dflt)
{
	const char *e = getenv(key);
	long v = e ? atol(e) : 0;

	return v > 0 ? v : dflt;
}

/* Parent pid from the kernel's process table — never the env, which macOS
** redacts for platform binaries. -1 when the process is gone. With tpgid,
** also the foreground process group of its controlling terminal (<= 0:
** none), and with tdev that terminal's device number. */
#ifdef __APPLE__
/* #892: a batch's process snapshot (proc_tree's KERN_PROC_ALL read), by
** pid, so proc_stat in that batch costs no syscall: an --ls-json asked
** the kernel once per pid per generation of every proc_depth, about 1000
** sysctls for 24 rows. Valid while proc_tree_keep is 2; a pid not in it
** (born since) is asked of the kernel. */
struct psnap
{
	long pid, ppid, tpgid, tdev;
	char comm[MAXCOMLEN + 1];	/* p_comm */
};
static struct psnap *psnap;
static int npsnap;
static int proc_tree_keep;

static int
psnap_cmp(const void *a, const void *b)
{
	long x = ((const struct psnap *)a)->pid,
	     y = ((const struct psnap *)b)->pid;

	return (x > y) - (x < y);
}
#endif

static long
proc_stat(long pid, long *tpgid, long *tdev, int *stop)
{
#ifdef __APPLE__
	struct kinfo_proc kp;
	size_t len = sizeof kp;
	int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PID, (int)pid };
	struct psnap key = { pid, 0, 0, 0, "" }, *hit;

	if (proc_tree_keep == 2 && psnap &&
	    (hit = bsearch(&key, psnap, (size_t)npsnap, sizeof *psnap,
	                   psnap_cmp)))
	{
		if (tpgid)
			*tpgid = hit->tpgid;
		if (tdev)
			*tdev = hit->tdev;
		return hit->ppid;
	}
	if (sysctl(mib, 4, &kp, &len, NULL, 0) != 0 || len == 0)
		return -1;
	if (tpgid)
		*tpgid = kp.kp_eproc.e_tpgid;
	if (tdev)
		*tdev = kp.kp_eproc.e_tdev;
	if (stop)
		*stop = kp.kp_proc.p_stat == SSTOP;
	return kp.kp_eproc.e_ppid;
#else
	char p[64], buf[512], *rp;
	FILE *f;
	long pp = -1, tp = -1, td = 0;
	char st = 0;

	snprintf(p, sizeof p, "/proc/%ld/stat", pid);
	if (!(f = fopen(p, "r")))
		return -1;
	/* the comm field may hold spaces and parens: parse after the last ')' */
	if (fgets(buf, sizeof buf, f) && (rp = strrchr(buf, ')')))
		sscanf(rp + 1, " %c %ld %*d %*d %ld %ld", &st, &pp, &td, &tp);
	fclose(f);
	if (tpgid)
		*tpgid = tp;
	if (tdev)
		*tdev = td;
	if (stop)
		*stop = st == 'T';
	return pp;
#endif
}

static long
proc_ppid(long pid)
{
	return proc_stat(pid, NULL, NULL, NULL);
}

/* Now (pid 0), or when pid was forked (an exec keeps it), on one clock that
** no change of the date moves (#940): mach ticks on macOS; us since boot on
** Linux, a start cut to its clock tick (10 ms). 0 unknown. */
long long
proc_clock(long pid)
{
#ifdef __APPLE__
	struct rusage_info_v0 ri;

	if (pid == 0)
		return (long long)mach_absolute_time();
	return proc_pid_rusage((int)pid, RUSAGE_INFO_V0,
	                       (rusage_info_t *)&ri) == 0
	           ? (long long)ri.ri_proc_start_abstime : 0;
#else
	struct timespec ts;
	char p[64], buf[512], *rp;
	unsigned long long st = 0;
	long hz = sysconf(_SC_CLK_TCK);
	FILE *f;

	if (pid == 0)
		return clock_gettime(CLOCK_BOOTTIME, &ts) != 0 ? 0 :
		       (long long)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
	snprintf(p, sizeof p, "/proc/%ld/stat", pid);
	if (hz <= 0 || !(f = fopen(p, "r")))
		return 0;
	/* field 22; the comm (2) can hold spaces and parens */
	if (fgets(buf, sizeof buf, f) && (rp = strrchr(buf, ')')) &&
	    sscanf(rp + 1, " %*c %*s %*s %*s %*s %*s %*s %*s %*s %*s %*s %*s"
	           " %*s %*s %*s %*s %*s %*s %*s %llu", &st) != 1)
		st = 0;
	fclose(f);
	return (long long)(st * 1000000 / (unsigned long long)hz);
#endif
}

/* 1 when pid's controlling terminal (dev, from proc_stat) is raw with no
** echo and no signal keys (ICANON, ISIG and ECHO off), as every wrapper
** that forwards the keyboard sets it (script, unbuffer -p, ssh); 0 when it
** is not or cannot be read. A wrapper in front of any other mode does not
** read it (plain unbuffer: expect never reads the keyboard), and what is
** typed there waits for the shell that reads it once the wrapper exits
** (MED-AA1). shortcut: the kernel keeps no record of who set the mode or
** who reads, so a terminal the user left in that mode (stty raw -echo;
** macOS stty raw; stty -icanon -isig -echo) still passes (LOW-CW2, NIT-CW4);
** stty -icanon alone does not. */
static int
tty_raw(long pid, long dev)
{
	struct termios t;
	char p[64];
	int fd = -1, ok;
#ifdef __APPLE__
	const char *nm = dev != (long)NODEV ? devname((dev_t)dev, S_IFCHR) : NULL;

	(void)pid;
	if (nm && snprintf(p, sizeof p, "/dev/%s", nm) < (int)sizeof p)
		fd = open(p, O_RDONLY | O_NOCTTY | O_NONBLOCK);
#else
	struct stat st;
	int k;

	/* the terminal as the wrapper holds it: stat first, so no other
	** device is ever opened */
	for (k = 0; k < 3 && fd < 0 && dev > 0; k++)
		if (snprintf(p, sizeof p, "/proc/%ld/fd/%d", pid, k) <
		    (int)sizeof p && stat(p, &st) == 0 && S_ISCHR(st.st_mode) &&
		    (long)st.st_rdev == dev)
			fd = open(p, O_RDONLY | O_NOCTTY | O_NONBLOCK);
#endif
	ok = fd >= 0 && tcgetattr(fd, &t) == 0 &&
	     !(t.c_lflag & (ICANON | ISIG | ECHO));
	if (fd >= 0)
		close(fd);
	return ok;
}

/* 1 when the Claude at `pid` is in the foreground process group of its
** own terminal, and so is each wrapper with a pty of its own (script,
** unbuffer -p: #312) between it and `root` (a session's child, which the
** master made that pty's controlling process) on the terminal around it,
** that terminal reading key by key (tty_raw: the wrapper forwards it);
** 0 when one is not — suspended with Ctrl-Z or in the background, a shell
** or another job in front (#282), a wrapper that does not read the keys
** (plain unbuffer, MED-AA1) — -1 when the chain cannot be read. The
** kernel's own view, so an old master answers it as well as a new one. */
int
proc_fg(long root, long pid)
{
	long fg = -1, below = 0, up, dev = -1;
	pid_t g;
	int d;

	for (d = 0; d < 64 && pid > 1; d++)
	{
		if ((up = proc_stat(pid, &fg, &dev, NULL)) < 0 ||
		    (g = getpgid((pid_t)pid)) < 0)
			return -1;
		/* a terminal's foreground group is the same for all its
		** processes: a new one means a new terminal, checked once */
		if ((d == 0 || fg != below) && (fg <= 0 || g != (pid_t)fg))
			return 0;
		if (d > 0 && fg != below && !tty_raw(pid, dev))
			return 0;
		if (pid == root)
			return 1;
		below = fg;
		pid = up;
	}
	return -1;
}

/* While set, proc_depth asks each pid's parent once (#851: xr_corpus
** joins every record to every live row; the parents of one instant). */
static int proc_depth_keep;

static long
proc_ppid_kept(long pid)
{
	static long kp[256], kq[256];
	static int kn;
	int i;

	if (!proc_depth_keep)
		return kn = 0, proc_ppid(pid);
	for (i = 0; i < kn; i++)
		if (kp[i] == pid)
			return kq[i];
	if (kn == 256)
		return proc_ppid(pid);
	kp[kn] = pid;
	return kq[kn++] = proc_ppid(pid);
}

/* Generations from `anc` down to `pid` (0 = the same process), -1 when pid
** does not descend from it. */
static int
proc_depth(long pid, long anc)
{
	int d;

	for (d = 0; d < 64 && pid > 1; d++)
	{
		if (pid == anc)
			return d;
		pid = proc_ppid_kept(pid);
	}
	return -1;
}

/* dch_visit_claude_records callback: count the live interactive records
** whose pid descends from cs->root, keep the shallowest. With verify, the
** record's procStart must match the process's start time, so a record left
** by a dead Claude whose pid was recycled never joins. Claudes below
** another (a test's fake Claude under a supervisor's tool call, #253) count
** as that one: n is 1 while the shallowest is the ancestor of all. */
/* A record's row-independent facts (#892: an --ls-json joined every record
** to every row, parsing and asking the kernel 24 times per record): 0 with
** c filled (depth unset) when it is a live interactive Claude's, -1 not.
** len 0, a record caught mid-rewrite (visit_records_in): its live pid's
** Claude, sid "" (#274). */
static int
crec_parse(const char *path, const char *body, size_t len, struct crec *c)
{
	const char *base = strrchr(path, '/');
	char kind[32], *endp;
	long jpid;

	memset(c, 0, sizeof *c);
	base = base ? base + 1 : path;
	c->pid = strtol(base, &endp, 10);
	if (c->pid <= 0 || strcmp(endp, ".json") ||
	    (len && (dch_json_long(body, "pid", &jpid) < 0 || jpid != c->pid ||
	             dch_json_string(body, "kind", kind, sizeof kind) < 0 ||
	             strcmp(kind, "interactive"))) ||
	    kill((pid_t)c->pid, 0) < 0 ||
	    (len && (dch_json_string(body, "sessionId", c->sid,
	                             sizeof c->sid) < 0 ||
	             dch_json_string(body, "version", c->ver, sizeof c->ver) < 0 ||
	             dch_json_string(body, "status", c->status,
	                             sizeof c->status) < 0)))
		return -1;
	if (dch_json_string(body, "cwd", c->cwd, sizeof c->cwd) < 0)
		c->cwd[0] = '\0';
	if (dch_json_string(body, "name", c->name, sizeof c->name) < 0)
		c->name[0] = '\0';
	if (dch_json_string(body, "nameSource", c->nsrc, sizeof c->nsrc) < 0)
		c->nsrc[0] = '\0';
	if (dch_json_long(body, "statusUpdatedAt", &c->upd) < 0)
		c->upd = 0;
	if (dch_json_string(body, "waitingFor", c->wait, sizeof c->wait) < 0)
		c->wait[0] = '\0';
	snprintf(c->rec, sizeof c->rec, "%s", path);
	return 0;
}

/* The record's procStart names its pid's process: 1 yes, 0 no. */
static int
crec_started(const struct crec *c, const char *body, size_t len)
{
	char start[128];

	return !len || (dch_json_string(body, "procStart", start,
	                                sizeof start) == 0 &&
	                dch_process_start_is(c->pid, start));
}

/* Parsed record c (depth set, verified when cs->verify) joins cs. */
static void
crec_join(struct crec_scan *cs, const struct crec *c)
{
	int i, self, nested;

	if (cs->want && !strcmp(c->sid, cs->want))
		cs->held = 1;
	if (cs->all < 16)
		cs->pid[cs->all] = c->pid;
	if (cs->all++ == 0 || c->depth < cs->best.depth)
		cs->best = *c;
	/* over all of them, every time: records come in readdir order. The
	** best's pid twice (two config dirs) is two answers, not a nesting. */
	for (i = self = 0, nested = cs->all <= 16; nested && i < cs->all &&
	     i < 16; i++)
		nested = cs->pid[i] == cs->best.pid ? ++self == 1
		         : proc_depth(cs->pid[i], cs->best.pid) > 0;
	cs->n = nested ? 1 : cs->all;
}

/* dch_visit_claude_records callback: count the live interactive records
** whose pid descends from cs->root, keep the shallowest. With verify, the
** record's procStart must match the process's start time, so a record left
** by a dead Claude whose pid was recycled never joins. Claudes below
** another (a test's fake Claude under a supervisor's tool call, #253) count
** as that one: n is 1 while the shallowest is the ancestor of all. */
static int
crec_visit(const char *path, const char *body, size_t len, void *arg)
{
	struct crec_scan *cs = arg;
	struct crec c;

	if (crec_parse(path, body, len, &c) < 0 ||
	    (c.depth = proc_depth(c.pid, cs->root)) < 0 ||
	    (cs->verify && !crec_started(&c, body, len)))
		return 0;
	crec_join(cs, &c);
	return 0;
}

/* 1 opens a batch of proc_tree calls that share one process snapshot (the
** first call takes it, 2 then reuses it; 3 on macOS: none taken, each call
** asks the kernel); 0 closes the batch. */
#ifndef __APPLE__
static int proc_tree_keep;
#endif

/* Pids a walk collects, and a parent's children read at once (#679, #682).
** shortcut: a session with over 1024 processes can still hide an agent;
** report a cut walk on --stop/--restart if that is ever seen. */
#define PROC_TREE_MAX 1024

/* `root` and its descendants, breadth first, at most max: the pids. */
static int
proc_tree(long root, long *out, int max)
{
	int n = 1, i;
#ifdef __APPLE__
	int kids[PROC_TREE_MAX], c, k;
	/* in a batch (#851: xr_corpus, a tree per live row) one KERN_PROC_ALL
	** read serves them all: a parent's children asked of the kernel cost
	** a pass over every process each */
	static long pid[4096], pp[4096];
	static int np;

	out[0] = root;
	if (proc_tree_keep == 1)
	{
		int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_ALL, 0 };
		struct kinfo_proc *kp = NULL;
		size_t len = 0;

		np = -1;
		npsnap = 0;
		if (sysctl(mib, 4, NULL, &len, NULL, 0) == 0 &&
		    (len += len / 8 + sizeof *kp, kp = malloc(len)) &&
		    sysctl(mib, 4, kp, &len, NULL, 0) == 0)
		{
			struct psnap *g = realloc(psnap, (len / sizeof *kp + 1) *
			                                 sizeof *psnap);

			if (g)
				psnap = g;
			for (np = 0; np < 4096 && (size_t)np < len / sizeof *kp;
			     np++)
			{
				pid[np] = kp[np].kp_proc.p_pid;
				pp[np] = kp[np].kp_eproc.e_ppid;
				if (g)
				{
					psnap[npsnap] = (struct psnap){
						pid[np], pp[np],
						kp[np].kp_eproc.e_tpgid,
						kp[np].kp_eproc.e_tdev, "" };
					memcpy(psnap[npsnap++].comm,
					       kp[np].kp_proc.p_comm, MAXCOMLEN);
				}
			}
			if (np >= 4096)
				npsnap = 0;
			qsort(psnap, (size_t)npsnap, sizeof *psnap, psnap_cmp);
		}
		free(kp);
		/* over 4096: the kernel asked per parent, as unbatched */
		proc_tree_keep = np >= 0 && np < 4096 ? 2 : 3;
	}
	for (i = 0; proc_tree_keep == 2 && i < n && n < max; i++)
		for (k = 0; k < np && n < max; k++)
			if (pp[k] == out[i] && pid[k] > 0 && pid[k] != out[i])
				out[n++] = pid[k];
	for (i = 0; proc_tree_keep != 2 && i < n && n < max; i++)
	{
		c = proc_listpids(PROC_PPID_ONLY, (uint32_t)out[i], kids,
		                  sizeof kids) / (int)sizeof *kids;
		for (k = 0; k < c && n < max; k++)
			if (kids[k] > 0)
				out[n++] = kids[k];
	}
#else
	/* A pass reads every process's stat; in a batch (one --ls-json, a tree
	** per row) the first pass serves the rest. */
	static long pid[4096], pp[4096];
	static int np;
	int k;
	DIR *d;
	struct dirent *de;
	char *end;

	out[0] = root;
	if (proc_tree_keep != 2)
	{
		np = 0;
		if ((d = opendir("/proc")))
		{
			while (np < 4096 && (de = readdir(d)))
				if ((pid[np] = strtol(de->d_name, &end, 10)) > 0 &&
				    !*end)
					pp[np] = proc_ppid(pid[np]), np++;
			closedir(d);
		}
		if (proc_tree_keep)
			proc_tree_keep = 2;
	}
	for (i = 0; i < n && n < max; i++)
		for (k = 0; k < np && n < max; k++)
			if (pp[k] == out[i])
				out[n++] = pid[k];
#endif
	return n;
}

/* Could pid be a Codex (proc_is_codex)? In a batch (#892) only one whose
** p_comm starts "codex" is asked for its path, as in load_codex_names. */
static int
proc_maybe_codex(long pid)
{
#ifdef __APPLE__
	struct psnap key = { pid, 0, 0, 0, "" }, *hit;

	if (proc_tree_keep == 2 && psnap &&
	    (hit = bsearch(&key, psnap, (size_t)npsnap, sizeof *psnap,
	                   psnap_cmp)))
		return !strncmp(hit->comm, "codex", 5);
#endif
	(void)pid;
	return 1;
}

/* Could pid be a shell (a Bash tool's wrapper, mon_shells)? In a batch
** (#892) only one whose p_comm ends "sh" (zsh, bash, sh, ...) is asked for
** its argv: a Claude's other children (MCP servers) cost a KERN_PROCARGS2
** each per call. */
static int
proc_maybe_shell(long pid)
{
#ifdef __APPLE__
	struct psnap key = { pid, 0, 0, 0, "" }, *hit;
	size_t l;

	if (proc_tree_keep == 2 && psnap &&
	    (hit = bsearch(&key, psnap, (size_t)npsnap, sizeof *psnap,
	                   psnap_cmp)))
		return (l = strlen(hit->comm)) >= 2 &&
		       !strcmp(hit->comm + l - 2, "sh");
#endif
	(void)pid;
	return 1;
}

/* The sessions dirs to search for Claudes at or below `root`, added to
** dirs[nd..max) once each: ours first, then each process's in the tree,
** which may run under its own CLAUDE_CONFIG_DIR or HOME
** (`CLAUDE_CONFIG_DIR=~/.claude-work claude`, #062). Once by inode, not by
** string: `~/.claude/` and `~/.claude` read twice would count every record
** twice. The new count. *cx (when cx): the shallowest Codex in the same
** tree, 0 none (--ls-json's "agent", no second walk). */
static int
claude_dirs(long root, char (*dirs)[1100], int nd, int max, long *cx)
{
	struct stat st[16];
	long tree[PROC_TREE_MAX];
	int n = proc_tree(root, tree, PROC_TREE_MAX), i, j;

	if (cx)
		for (*cx = 0, i = 0; !*cx && i < n; i++)
			if (proc_maybe_codex(tree[i]) && proc_is_codex(tree[i]))
				*cx = tree[i];
	for (j = 0; j < nd && j < 16; j++)
		if (stat(dirs[j], &st[j]) < 0)
			memset(&st[j], 0, sizeof st[j]);
	for (i = -1; i < n && nd < max && nd < 16; i++)
	{
		if (claude_sessions_dir(i < 0 ? 0 : tree[i], dirs[nd],
		                        sizeof dirs[nd]) < 0 ||
		    stat(dirs[nd], &st[nd]) < 0 || !S_ISDIR(st[nd].st_mode))
			continue;
		for (j = 0; j < nd && (st[j].st_dev != st[nd].st_dev ||
		                       st[j].st_ino != st[nd].st_ino); j++)
			;
		if (j == nd)
			nd++;
	}
	return nd;
}

/* visit_records_in's wants for a search of one root (#957): crec_visit joins
** only a record whose pid is at or below it. Asked of the parents, not of
** claude_dirs' process list: that one is cut at PROC_TREE_MAX and older than
** the records, and a list would only save these few parent lookups. */
static int
crec_wants(long pid, void *arg)
{
	return proc_depth(pid, ((struct crec_scan *)arg)->root) >= 0;
}

/* The records of the live Claudes at or below cs->root, joined to cs (its
** verify and want set, the rest 0). */
static void
claude_scan(struct crec_scan *cs)
{
	char dirs[8][1100];
	int nd = claude_dirs(cs->root, dirs, 0, 8, NULL), i;

	dch_trace("claude_find %ld", cs->root);
	for (i = 0; i < nd; i++)
		(void)visit_records_in(dirs[i], crec_wants, crec_visit, cs);
}

/* Live Claudes at or below `root`, those below another counted as it (see
** crec_visit); *best = the shallowest; *held: one of them runs sid. */
static int
claude_find_sid(long root, int verify, const char *sid, struct crec *best,
                int *held)
{
	struct crec_scan cs;

	memset(&cs, 0, sizeof cs);
	cs.root = root;
	cs.verify = verify;
	cs.want = sid;
	claude_scan(&cs);
	*best = cs.best;
	*held = cs.held;
	return cs.n;
}

static int
claude_find(long root, int verify, struct crec *best)
{
	int held;

	return claude_find_sid(root, verify, NULL, best, &held);
}

/* --ls-json's Claude join (#079): one crec_scan per row, each record read
** once for all of them. */
struct crec_rows
{
	struct crec_scan *v;
	int n;
};

static void
crec_rows_join(struct crec_rows *m, struct crec *c, const char *body,
               size_t len)
{
	int i, ok = -1;	/* procStart checked: -1 not yet */

	for (i = 0; i < m->n; i++)
		if (m->v[i].root > 0 &&
		    (c->depth = proc_depth(c->pid, m->v[i].root)) >= 0 &&
		    (!m->v[i].verify ||
		     (ok < 0 ? (ok = crec_started(c, body, len)) != 0 : ok)))
			crec_join(&m->v[i], c);
}

static int
crec_visit_rows(const char *path, const char *body, size_t len, void *arg)
{
	struct crec c;

	if (crec_parse(path, body, len, &c) == 0)
		crec_rows_join(arg, &c, body, len);
	return 0;
}

/* #892: our own sessions dir's records, read once before --ls-json's rows
** fork (load_harness_names' pass) and parsed, with the body crec_started
** reads; lsr_st the dir (st_ino 0: none). */
struct lsrec
{
	struct crec c;
	char *body;
	size_t len;
};
static struct lsrec *lsr;
static int nlsr;
static struct stat lsr_st;

static int
lsr_visit(const char *path, const char *body, size_t len, void *arg)
{
	struct lsrec *g = realloc(lsr, (size_t)(nlsr + 1) * sizeof *lsr);

	(void)load_harness_record(path, body, len, arg);
	if (!g)
		return 0;
	lsr = g;
	if (crec_parse(path, body, len, &lsr[nlsr].c) == 0 &&
	    (lsr[nlsr].body = malloc(len + 1)))
	{
		memcpy(lsr[nlsr].body, body, len + 1);
		lsr[nlsr++].len = len;
	}
	return 0;
}

/* xr_corpus's join (#851): claude_find per row, each row over its own
** tree's sessions dirs (claude_dirs), every dir read once for all rows:
** dirs the union (by inode, at most 16), mask[k] row k's dirs in it, bit
** the dir being visited. */
struct crec_mask
{
	struct crec_scan *v;
	unsigned *mask, bit;
	int n, nd;
	char dirs[16][1100];
	struct stat st[16];
};

static int
crec_mask_add(struct crec_mask *m, int k, long root)
{
	char d[8][1100];
	struct stat s;
	int nd = claude_dirs(root, d, 0, 8, NULL), i, j;

	m->v[k].root = root;
	m->v[k].verify = 1;
	for (i = 0; i < nd; i++)
	{
		if (stat(d[i], &s) < 0)
			continue;	/* gone since: visit_records_in reads none */
		for (j = 0; j < m->nd && (m->st[j].st_dev != s.st_dev ||
		                          m->st[j].st_ino != s.st_ino); j++)
			;
		if (j == m->nd)
		{
			if (j == 16)
			{
				m->mask[k] = 0;	/* no room: a later round */
				return 1;
			}
			memcpy(m->dirs[j], d[i], sizeof m->dirs[j]);
			m->st[m->nd++] = s;
		}
		m->mask[k] |= 1u << j;
	}
	return 0;
}

static int
crec_visit_mask(const char *path, const char *body, size_t len, void *arg)
{
	struct crec_mask *m = arg;
	int i;

	for (i = 0; i < m->n; i++)
		if (m->v[i].root > 0 && (m->mask[i] & m->bit))
			(void)crec_visit(path, body, len, &m->v[i]);
	return 0;
}

/* A canonical UUID: 8-4-4-4-12 hex. A sessionId comes from a file and goes
** into a path. */
static int
uuid_shaped(const char *s)
{
	int k;

	for (k = 0; k < 36; k++)
		if (k == 8 || k == 13 || k == 18 || k == 23 ? s[k] != '-'
		                                            : !isxdigit((unsigned char)s[k]))
			return 0;
	return s[36] == '\0';
}

/* The transcript of the Claude whose record is c: the one regular
** <config>/projects/<any>/<sid>.jsonl, <config> being the record's
** <config>/sessions/<pid>.json less two components. 0 and out filled, -1
** when there is none or more than one: no guessing between them. */
static int
claude_transcript(const struct crec *c, char *out, size_t outsz)
{
	char cfg[1400], dir[1500], p[2000];
	struct dirent *de;
	struct stat st;
	DIR *d;
	char *s;
	int k, hits = 0;

	snprintf(cfg, sizeof cfg, "%s", c->rec);
	for (k = 0; k < 2 && (s = strrchr(cfg, '/')); k++)
		*s = '\0';
	if (k < 2 || cfg[0] != '/' || !uuid_shaped(c->sid) ||
	    snprintf(dir, sizeof dir, "%s/projects", cfg) >= (int)sizeof dir ||
	    !(d = opendir(dir)))
		return -1;
	while ((de = readdir(d)) && hits < 2)
	{
		if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..") ||
		    snprintf(p, sizeof p, "%s/%s/%s.jsonl", dir, de->d_name,
		             c->sid) >= (int)sizeof p ||
		    stat(p, &st) < 0 || !S_ISREG(st.st_mode))
			continue;
		if (hits++ == 0 && snprintf(out, outsz, "%s", p) >= (int)outsz)
			hits = 2;	/* cut short: no path beats a wrong one */
	}
	closedir(d);
	return hits == 1 ? 0 : -1;
}

/* claude's arguments (after argv[0]) say it never opens a composer:
** -p/--print before any `--`, or a subcommand first (`claude mcp serve`,
** `claude update`). By argv, not by a record kind: crec_visit takes only
** "interactive" records, so a batch run never has one to find, and a
** record that cannot be read is the very case this decides (#067). */
static int
claude_batch(char **v)
{
	static const char *const sub[] = {
		"mcp", "plugin", "plugins", "update", "upgrade", "doctor",
		"install", "setup-token", "migrate-installer", "config", "auth",
	};
	int k;

	for (k = 0; v[k] && strcmp(v[k], "--") != 0; k++)
		if (strcmp(v[k], "-p") == 0 || strcmp(v[k], "--print") == 0)
			return 1;
	for (k = 0; v[0] && k < (int)(sizeof sub / sizeof sub[0]); k++)
		if (strcmp(v[0], sub[k]) == 0)
			return 1;
	return 0;
}

/* A process at or below `root` that is plainly an interactive Claude Code
** — argv[0]'s basename is `claude` (a #! script's interpreter dropped),
** not a batch run (claude_batch) — whether or not its record can be found.
** Its pid, or 0. */
static long
claude_proc(long root)
{
	long tree[PROC_TREE_MAX];
	int n = proc_tree(root, tree, PROC_TREE_MAX), i, hit;

	for (i = 0; i < n; i++)
	{
		char **v = proc_argv(tree[i]);

		hit = v && dch_claude_tok(v, 1) == 0 && !claude_batch(v + 1);
		free(v);
		if (hit)
			return tree[i];
	}
	return 0;
}

/* Whether a Claude at or below `root` holds the foreground (proc_fg): 1
** when any one does, the record's `rec` (0 none) or one claude_proc's
** rule names; -1 when none does and one's chain cannot be read; 0 when
** none does or none runs there. One rule for --status and --ls-json
** (#813): with several Claudes under one shell the shallowest can be a
** suspended one while another is in front. */
static int
claude_any_fg(long root, long rec)
{
	long tree[PROC_TREE_MAX];
	int n = proc_tree(root, tree, PROC_TREE_MAX), i, r = 0, f, hit;

	if (rec > 0 && (r = proc_fg(root, rec)) == 1)
		return 1;
	for (i = 0; i < n; i++)
	{
		char **v = tree[i] == rec ? NULL : proc_argv(tree[i]);

		hit = v && dch_claude_tok(v, 1) == 0 && !claude_batch(v + 1);
		free(v);
		if (hit && (f = proc_fg(root, tree[i])) == 1)
			return 1;
		if (hit && f < 0)
			r = -1;
	}
	return r;
}

/* #922: --model and --effort of --revive and --restart --include-agents,
** NULL not given: launch flags for a relaunched Claude. */
static char *cl_model, *cl_effort;

/* ... and what a session that is up to date says of them */
#define CL_CURRENT "; --model and --effort were not used (-f restarts it)"

/* What a restarted or revived Codex's result says of them. */
static const char *
cl_unused(void)
{
	return cl_model || cl_effort ? "; --model and --effort were not used "
	                               "(they are Claude Code's)" : "";
}

/* argv for the relaunch: up to the claude token, then --resume <id>, then
** the rest minus any earlier session choice (--resume/-r [id], --resume=,
** --session-id, --continue/-c, --fork-session) and minus the one-shot
** prompt, which was the first message only (#138). Inserted after the
** token, not appended: a trailing `-- <prompt>` would swallow it.
** --resume/-r take an OPTIONAL value, so only a non-flag next token is
** theirs. tok == argc, no claude token: --resume goes last.
** #922: after the id --model (cl_model) and --effort (eff, NULL none), in
** place of the command's own. Without cl_model no model is passed: Claude
** keeps it when it resumes, and the transcript's model name lacks the [1m]
** suffix, so passing that one could shrink the context window. */
static char **
resume_argv(char **v, int argc, int tok, char *id, char *eff, int *outc)
{
	char **o = calloc((size_t)argc + 7, sizeof(char *));
	char **s = calloc((size_t)argc + 1, sizeof(char *));
	int k, n = 0, opts = 1, last = tok == argc;

	if (!o || !s)
	{
		free(o);
		free(s);
		return NULL;
	}
	/* only entries past the claude token go: tok still indexes it */
	argc = dch_claude_strip(v, argc, s, 1);
	v = s;
	if (cl_model)
		argc = dch_claude_unopt(v, argc, last ? 1 : tok + 1, "--model");
	if (eff)
		argc = dch_claude_unopt(v, argc, last ? 1 : tok + 1, "--effort");
	if (last)
	{
		/* the --resume <id> an earlier revive put there; no other word:
		** a launcher's -r or -c is its own */
		for (k = tok = 1; k < argc; k++)
			if (strcmp(v[k], "--resume") == 0 && k + 1 < argc &&
			    dch_codex_id_ok(v[k + 1]))
				k++;
			else
				v[tok++] = v[k];
		argc = tok--;
	}
	for (k = 0; k <= tok; k++)
		o[n++] = v[k];
	o[n++] = "--resume";
	o[n++] = id;
	if (cl_model)
	{
		o[n++] = "--model";
		o[n++] = cl_model;
	}
	if (eff)
	{
		o[n++] = "--effort";
		o[n++] = eff;
	}
	for (k = tok + 1; k < argc; k++)
	{
		const char *a = v[k];

		if (opts && strcmp(a, "--") == 0)
			opts = 0;
		else if (opts && (strcmp(a, "--resume") == 0 ||
		                  strcmp(a, "-r") == 0))
		{
			if (k + 1 < argc && v[k + 1][0] != '-')
				k++;
			continue;
		}
		else if (opts && strcmp(a, "--session-id") == 0)
		{
			if (k + 1 < argc)
				k++;
			continue;
		}
		else if (opts && (strncmp(a, "--resume=", 9) == 0 ||
		                  strncmp(a, "--session-id=", 13) == 0 ||
		                  strcmp(a, "--continue") == 0 ||
		                  strcmp(a, "-c") == 0 ||
		                  strcmp(a, "--fork-session") == 0))
			continue;
		o[n++] = v[k];
	}
	free(s);
	*outc = n;
	return o;
}

/* ---- session history (#042) ----------------------------------------- */

/* Where the masters keep one record per session:
** $XDG_STATE_HOME/dch/sessions/<slug>, else ~/.local/state/dch/sessions/<slug>
** — not the socket dir, the records must outlive a reboot. <slug> is the
** socket dir with '/' as '-' (/tmp/dch-502 -> -tmp-dch-502): a test run
** with its own runtime dir must never write, or revive, the real dir's
** sessions. sockdir NULL = the sessions/ root; a relative sockdir keeps no
** records (the slug would depend on the cwd). create = make what is
** missing, 0700. Like the socket dir it must be ours and closed to others:
** a planted record would be revived as a command. 0 ok, -1 not usable. */
int
dch_history_dir(char *out, size_t outsz, const char *sockdir, int create)
{
	const char *x = getenv("XDG_STATE_HOME"), *h = getenv("HOME");
	struct stat st;
	char *p;
	int n;

	if (sockdir && *sockdir != '/')
		return -1;
	if (x && *x == '/')
		n = snprintf(out, outsz, "%s/dch/sessions/", x);
	else if (h && *h)
		n = snprintf(out, outsz, "%s/.local/state/dch/sessions/", h);
	else
		return -1;
	if (n < 0 || (size_t)n >= outsz ||
	    snprintf(out + n, outsz - (size_t)n, "%s", sockdir ? sockdir : "") >=
	        (int)(outsz - (size_t)n))
		return -1;
	for (p = out + n; *p; p++)
		if (*p == '/')
			*p = '-';
	if (!sockdir)
		out[n - 1] = '\0';
	for (p = out; create && p; )
	{
		p = strchr(p + 1, '/');
		if (p)
			*p = '\0';
		if (mkdir(out, 0700) < 0 && errno != EEXIST &&
		    (stat(out, &st) < 0 || !S_ISDIR(st.st_mode)))
			create = 0;
		if (p)
			*p = '/';
	}
	return dch_dir_private(out);
}

/* 0 when dir is a real directory, ours, closed to group and other write. */
int
dch_dir_private(const char *dir)
{
	struct stat st;

	return lstat(dir, &st) == 0 && S_ISDIR(st.st_mode) &&
	       st.st_uid == getuid() && !(st.st_mode & 022) ? 0 : -1;
}

/* The Claude Code agent under a session's child, for the master's record:
** the shallowest live claude below `child`, and its launch argv — the
** outermost process on the way down to it, below the child: what was typed
** into a shell (`headroom wrap claude --chrome`), else claude itself. 0 and
** a filled *a (a->launch malloc'd), or -1 when there is none. */
int
dch_agent_probe(long child, struct dch_agent *a)
{
	struct crec_scan cs;
	struct crec r;
	long p, pp;
	const char *h = getenv("HOME");
	char def[1100], *s;
	int k;

	memset(a, 0, sizeof *a);
	memset(&cs, 0, sizeof cs);
	cs.root = child;
	cs.verify = 1;
	if (child > 0)
		claude_scan(&cs);
	r = cs.best;
	a->n = cs.n;
	memcpy(a->pids, cs.pid, sizeof a->pids);
	/* no sid: its record caught mid-rewrite, the caller keeps what it
	** had (#274) */
	if (a->n == 0 || !r.sid[0])
		return -1;
	for (p = r.pid; p != child && (pp = proc_ppid(p)) > 1 && pp != child;
	     p = pp)
		;
	a->pid = r.pid;
	snprintf(a->sid, sizeof a->sid, "%s", r.sid);
	snprintf(a->name, sizeof a->name, "%s", r.name);
	snprintf(a->nsrc, sizeof a->nsrc, "%s", r.nsrc);
	snprintf(a->cwd, sizeof a->cwd, "%s", r.cwd);
	snprintf(a->rec, sizeof a->rec, "%s", r.rec);
	/* Its config dir is the record's <dir>/sessions/<pid>.json less two
	** components, kept when it is not our ~/.claude: its own
	** CLAUDE_CONFIG_DIR or HOME, for --revive to resume under (#065). */
	snprintf(a->cfg, sizeof a->cfg, "%s", r.rec);
	for (k = 0; k < 2 && (s = strrchr(a->cfg, '/')); k++)
		*s = '\0';
	if (h && *h && snprintf(def, sizeof def, "%s/.claude", h) <
	    (int)sizeof def && strcmp(def, a->cfg) == 0)
		a->cfg[0] = '\0';
	a->launch = proc_argv(p);
	return 0;
}

/* dtach.h has the rule. Claude Code rewrites its record in place, which
** leaves its folder's time alone: that moves when a Claude there starts or
** quits, or a record is written by rename. */
void
dch_agent_look(const struct dch_agent *a, struct dch_agent_look *l)
{
	char dir[1400], *s;
	struct stat st;
	int i;

	memset(l, 0, sizeof *l);
	if (a->pid <= 0 || (l->start = proc_clock(a->pid)) == 0)
		return;
	/* not a number to compare: a may be newer than the look before it */
	for (i = 0; i < 16 && a->pids[i] > 0; i++)
		if (kill((pid_t)a->pids[i], 0) < 0)
		{
			l->start = 0;
			return;
		}
	for (i = 0; i < 3; i++)
	{
		if (i < 2)
			snprintf(dir, sizeof dir, "%s", a->rec);
		if (i == 1 && (s = strrchr(dir, '/')))
			*s = '\0';
		if ((i == 2 && claude_sessions_dir(0, dir, sizeof dir) < 0) ||
		    stat(dir, &st) < 0)
			continue;
		l->f[i].dev = (long long)st.st_dev;
		l->f[i].ino = (long long)st.st_ino;
		l->f[i].size = i ? 0 : (long long)st.st_size;
		l->f[i].sec = (long long)st.st_mtime;
#ifdef __APPLE__
		l->f[i].nsec = st.st_mtimespec.tv_nsec;
#else
		l->f[i].nsec = st.st_mtim.tv_nsec;
#endif
	}
}

/* The shallowest live Codex below (or at) `child`: the agent whose corpus
** is its rollout (7.4), so the ring pauses for it as for a Claude (7.3).
** 0 none. */
long
dch_codex_below(long child)
{
	long pids[PROC_TREE_MAX];
	int n, k;

	if (child <= 0)
		return 0;
	n = proc_tree(child, pids, PROC_TREE_MAX);
	for (k = 0; k < n; k++)
		if (proc_is_codex(pids[k]))
			return pids[k];
	return 0;
}

/* Both a Claude and a Codex under the session's program: the nearer one
** wins, a tie Claude (#680). cxd = the Codex's depth (-1 none), n/depth =
** claude_find's count and best.depth. */
static int
codex_wins(int cxd, int n, int depth)
{
	return cxd >= 0 && (n <= 0 || cxd < depth);
}

/* The agent the verbs act on below `root`, as --ls-json's "agent": -1 a
** Codex (*cx its pid, else 0), or claude_find's count (*r the shallowest
** Claude; 0 none). */
static int
agent_front(long root, struct crec *r, long *cx)
{
	int n = claude_find(root, 1, r);

	*cx = dch_codex_below(root);
	if (codex_wins(*cx > 0 ? proc_depth(*cx, root) : -1, n, r->depth))
		return -1;
	*cx = 0;
	return n;
}

/* The title signs (#808; herdr's distribution/agent-detection claude.toml
** and codex.toml) in the master's <sock>.title, the program's last OSC 0/2
** title: a Claude Code's leading spinner glyph and a space (U+2800-28FF to
** 2.1.227, U+25D0-25D3 since) working, "✳ " idle; a Codex's "Action
** Required" blocked, one of its spinner glyphs standing alone working.
** herdr's Codex idle, any other title, is not taken: a shell's stale title
** reads the same. NULL: no sign. Only for the agent in front (`claude`, or
** the Codex cx holding its terminal): an exited or suspended agent's last
** title stays until another program sets one. */
static const char *
title_state(const char *name, int claude, long cx)
{
	static const char *const spin[] = { "⠋", "⠙", "⠹", "⠸", "⠼", "⠴",
	                                    "⠦", "⠧", "⠇", "⠏" };
	char p[1300], t[260], cb[256];
	const unsigned char *u = (const unsigned char *)t;
	const char *h;
	size_t i;
	ssize_t r;
	int fd, n;

	if (!claude && !(cx > 0 && proc_fg(cx, cx) == 1))
		return NULL;
	n = snprintf(p, sizeof p, "%s/%s.sock.title", sock_dirf(),
	             canon_name(name, cb, sizeof cb));
	if (n < 0 || (size_t)n >= sizeof p ||
	    (fd = open(p, O_RDONLY | O_NOFOLLOW | O_CLOEXEC)) < 0)
		return NULL;
	r = read(fd, t, sizeof t - 1);
	close(fd);
	t[r > 0 ? r : 0] = '\0';
	if (claude)
		return u[0] == 0xe2 && ((u[1] >= 0xa0 && u[1] <= 0xa3 &&
		                         u[2] >= 0x80 && u[2] <= 0xbf) ||
		                        (u[1] == 0x97 && u[2] >= 0x90 &&
		                         u[2] <= 0x93)) && t[3] == ' '
		       ? "working" : !strncmp(t, "✳ ", 4) ? "idle" : NULL;
	if (strstr(t, "Action Required"))
		return "blocked";
	for (i = 0; i < sizeof spin / sizeof spin[0]; i++)
		for (h = t; (h = strstr(h, spin[i])); h += 3)
			if ((h == t || h[-1] == ' ') && (!h[3] || h[3] == ' '))
				return "working";
	return NULL;
}

/* Resolve a session's state. An explicit "done" report always wins; a
** detected on-screen blocker beats any other report (herdr's blocker-
** override — a stale "working" from a crashed harness hook must not
** stick until session death); then the reported state; then what the
** program in front says itself (#939, program_state); then, for a
** Claude Code holding the terminal's foreground, its own session record's
** status (#806: busy working, waiting blocked, idle/shell/... idle); then
** the agent's window title signs (#808, title_state); then
** screen detection, which knows an idle Claude Code's prompt box; the
** output heuristic last, for a program no rule knows. A Codex (cx its
** pid, #807) has its rollout's last turn event in the record's place.
** Sidecar content is
** re-validated on read so a hand-mangled file never leaks into
** --status/--ls-json. `claude`: the session's agent is a Claude Code; rec
** its foreground record, or NULL; cx the session's Codex when it is the
** agent, else 0. *src: "report", "restart" (the relaunch draw watch), "program", "claude", "codex", "title", "screen" or "output"; *why: the record's waitingFor, its idle-with-background status
** (shell, agent, monitor), "compacting", or NULL. */
static const struct crec *state_agent(const char *name, int *claude,
                                      long *cx);
static const char *codex_turn(long pid);

/* The state --report left, or NULL. Static buffer. */
static const char *
reported_state(const char *name)
{
	static char st[40];
	char p[1300];

	if (state_file_path(name, p, sizeof(p)) == 0)
	{
		int fd = open(p, O_RDONLY);
		if (fd >= 0)
		{
			int r = (int)read(fd, st, sizeof(st) - 1);
			close(fd);
			while (r > 0 && (st[r - 1] == '\n' || st[r - 1] == '\r'))
				r--;
			st[r > 0 ? r : 0] = '\0';
			if (r > 0 && valid_state_token(st))
				return st;
		}
	}
	return NULL;
}

/* A block's state (#927): the reported one, else idle. What its screen
** shows and how much it prints say nothing about it. */
static const char *
block_state(const char *name)
{
	const char *rep = reported_state(name);

	return rep ? rep : "idle";
}

/* The session's program status (#938) and program, from the MSG_CMD that
** state_agent or ls_prep makes anyway; len 0 none. */
static struct
{
	char b[DCH_CMD_STATUS_MAX];
	size_t len;
	long root;		/* 0 none, or held */
} ps_got;
enum { PS_STATE, PS_KIND, PS_PROGRESS, PS_SINCE, PS_CHILDREN, PS_APP, PS_MSG,
       PS_LIVE, PS_AT, PS_NF };

static void
ps_take(const struct cmd_info *ci)
{
	memcpy(ps_got.b, ci->ps, ci->ps_len);
	ps_got.len = ci->ps_len;
	ps_got.root = ci->pid > 0 && strcmp(ci->state, "held") != 0 ? ci->pid
	                                                            : 0;
}

/* ps_got's fields; how many there are (no PS_LIVE from 1.298.0,
** no PS_AT before #940). */
static int
ps_fields(char *f[PS_NF])
{
	unsigned char *q = (unsigned char *)ps_got.b;
	int i;

	for (i = 0; i < PS_NF; i++)
		if (!(f[i] = cmd_field(&q, (unsigned char *)ps_got.b +
		                           ps_got.len)))
			break;
	return i;
}

/* The session's program is a shell in front, and nothing else in its group is
** from before the report (at, 0 unknown): what reported there (sh -c 'agent;
** ...', one group for all) is gone. In doubt (the same clock tick, a start
** that cannot be read) a process counts as from before.
** shortcut: by its argv's name, so a "#!" script counts as a program;
** upgrade: the reporter's pid, if the protocol ever gives it. */
static int
shell_alone(long root, long long at)
{
	static const char *const sh[] = { "sh", "bash", "zsh", "fish", "dash",
	                                  "ksh" };
	long tree[PROC_TREE_MAX];
	char **v;
	const char *b;
	size_t i;
	int n, k, hit = 0;

	if (root <= 0 || proc_fg(root, root) != 1 || !(v = proc_argv(root)))
		return 0;
	if (v[0])
	{
		b = strrchr(v[0], '/') ? strrchr(v[0], '/') + 1 : v[0];
		b += *b == '-';
		for (i = 0; i < sizeof sh / sizeof *sh; i++)
			hit |= !strcmp(b, sh[i]);
	}
	free(v);
	n = hit ? proc_tree(root, tree, PROC_TREE_MAX) : 0;
	for (k = 0; k < n; k++)
		if (tree[k] != root &&
		    getpgid((pid_t)tree[k]) == getpgid((pid_t)root) &&
		    (at <= 0 || proc_clock(tree[k]) <= at))
			return 0;
	return hit;
}

/* What the program in front reported (#939), as a session state: its done
** is idle ("done" is --report's word alone), and so is an error: a turn that
** failed leaves Claude Code at its prompt. NULL without a record, or with a
** stale one: its reporter is not in front any more. *why: what a blocked one
** waits for, or the error. */
static const char *
program_state(const char **why)
{
	char *f[PS_NF];
	int n;

	if ((n = ps_fields(f)) <= PS_LIVE || strcmp(f[PS_LIVE], "1") != 0 ||
	    shell_alone(ps_got.root, n > PS_AT ? atoll(f[PS_AT]) : 0))
		return NULL;
	if (!strcmp(f[PS_STATE], "idle") || !strcmp(f[PS_STATE], "done"))
		return "idle";
	if (!strcmp(f[PS_STATE], "working"))
		return "working";
	if (!strcmp(f[PS_STATE], "error"))
	{
		*why = *f[PS_MSG] ? f[PS_MSG] : "error";
		return "idle";
	}
	if (strcmp(f[PS_STATE], "blocked") != 0)
		return NULL;
	*why = *f[PS_MSG] ? f[PS_MSG] : *f[PS_KIND] ? f[PS_KIND] : NULL;
	return "blocked";
}

static const char *
session_state_at(const char *name, int claude, const struct crec *rec,
                 long cx, const char **src, const char **why)
{
	const char *rep = reported_state(name), *det, *cdet, *res, *ct = NULL;
	const char *tt, *pw;
	char *f[PS_NF];
	int cmp, rl;
	long long at;

	*why = NULL;
	*src = "report";
	if (rep && strcmp(rep, "done") == 0)
		return rep;
	/* #919: a relaunch that never drew, even after its retry, needs you
	** whatever its record or blank screen say */
	{
		static char rw[600];
		char sp[1100];

		session_sock_path(name, sp, sizeof sp);
		if ((rl = relaunch_read(sp, rw, sizeof rw, &at)) == RL_NEVER)
		{
			*src = "restart";
			*why = rw[0] ? rw : NULL;
			return "blocked";
		}
	}
	scr_dead = 0;
	det = detect_state(name, &cdet, &cmp);
	/* claude < 0: look the agent up here, after the screen, and not when
	** the master left the screen query unanswered (a stopped master
	** would hold this query too, #556) */
	if (claude < 0)
	{
		claude = 0;
		ps_got.len = 0;
		rec = scr_dead ? NULL : state_agent(name, &claude, &cx);
	}
	if (claude)
		det = cdet;
	else
		cmp = 0;
	if (det && strcmp(det, "blocked") == 0)
	{
		res = det, *src = "screen";
		if (scr_ask[0])	/* #920: its question */
			*why = scr_ask;
		else if (program_state(&pw) && ps_fields(f) > PS_LIVE &&
		         !strcmp(f[PS_STATE], "blocked") && *f[PS_MSG])
			*why = f[PS_MSG];	/* #939: the program's words */
	}
	/* #921: an agent with nothing on screen yet, whatever its record says;
	** any other program (no start time) may stay silent for good */
	else if (rl == RL_DRAWING && (at > 0 || claude > 0 || cx > 0))
		res = "working", *src = "restart";
	else if (rep)
		res = rep;
	/* a Claude with a dialog open (/model) reports idle or working while
	** its record waits: the record, unless the report says blocked too */
	else if ((tt = program_state(why)) &&
	         (!strcmp(tt, "blocked") || !rec ||
	          strcmp(rec->status, "waiting") != 0))
	{
		res = tt, *src = "program";
		/* the record alone says what an idle Claude still runs */
		if (rec && !*why && !strcmp(res, "idle") &&
		    (!strcmp(rec->status, "shell") ||
		     !strcmp(rec->status, "agent") ||
		     !strcmp(rec->status, "monitor")))
			*why = rec->status;
	}
	else if (cx > 0 && (ct = codex_turn(cx)))
		res = ct, *src = "codex";
	else if (rec && (!strcmp(rec->status, "busy") ||
	                 !strcmp(rec->status, "waiting") ||
	                 !strcmp(rec->status, "idle") ||
	                 !strcmp(rec->status, "shell") ||
	                 !strcmp(rec->status, "agent") ||
	                 !strcmp(rec->status, "monitor")))
	{
		*src = "claude";
		if (!strcmp(rec->status, "busy"))
			res = "working";
		else if (!strcmp(rec->status, "waiting"))
		{
			res = "blocked";
			*why = rec->wait[0] ? rec->wait : NULL;
		}
		else
		{
			res = "idle";
			if (!strcmp(rec->status, "shell") ||
			    !strcmp(rec->status, "agent") ||
			    !strcmp(rec->status, "monitor"))
				*why = rec->status;
		}
	}
	else if ((tt = title_state(name, claude, cx)))
		res = tt, *src = "title";
	else if (det)
		res = det, *src = "screen";
	else
		res = state_of(activity_epoch(name)), *src = "output";
	if (cmp && !strcmp(res, "working"))
		*why = "compacting";
	return res;
}

/* The session's agent for session_state_at: *claude when it is a Claude
** Code (a Codex nearer the program is not; a Claude with no record is, for
** its screen), and its record while it is the only one and holds the
** terminal's foreground, else NULL; *cx that nearer Codex, else 0. The
** record is static: *why may point into it. */
static const struct crec *
state_agent(const char *name, int *claude, long *cx)
{
	static struct crec c;
	char sp[1100];
	struct cmd_info ci;
	long root = 0;
	int n;

	*claude = 0;
	*cx = 0;
	session_sock_path(name, sp, sizeof sp);
	if (cmd_query_f(sp, &ci, DCH_CMD_F_STATUS) == 0)
	{
		ps_take(&ci);
		root = ps_got.root;
		cmd_info_free(&ci);
	}
	if (root <= 0)
		return NULL;
	memset(&c, 0, sizeof c);
	n = agent_front(root, &c, cx);
	/* its screen rules only while one holds the foreground (#809, #813):
	** a suspended Claude's last frame stays above the shell's program */
	*claude = n >= 0 && claude_any_fg(root, n > 0 ? c.pid : 0) != 0;
	return *claude && n == 1 && proc_fg(root, c.pid) == 1 ? &c : NULL;
}

/* session_state_at with the session's agent looked up there (--status,
** --wait, the picker), or a block's state. */
static const char *
session_state(const char *name)
{
	const char *src, *why;
	struct dch_block b;

	if (session_block(name, &b))
		return block_state(name);
	return session_state_at(name, -1, NULL, 0, &src, &why);
}

/* ---- --stop: pause, /exit, end the session (#046) --------------------
**
** `--stop <name>...|--all` ends sessions for --revive to bring back: the
** session's Claude Code is paused the way --restart --include-agents does
** it. As the session's command it is /exit'ed, its resume id read from the
** exit line; typed into the shell it is never /exit'ed (the shell would run
** what followed it on the line), its id read from its session record. Then
** the session ends as `dch -k` ends one, but marked <sock>.stopped, holding
** the agent: the history record ends "stopped" with that agent. A session
** without a live Claude ends at once. */

static void
put_json_str(const char *s)
{
	size_t cap = strlen(s) * 6 + 3;
	char *q = malloc(cap);

	fputs(q && dch_json_quote(q, cap, s) != (size_t)-1 ? q : "\"\"", stdout);
	free(q);
}

/* s[0..n) into out: at most cap-1 bytes cut between UTF-8 scalars, each
** byte of a control character (C0, DEL, C1 U+0080-U+009F, as X-ray) and
** each byte that is no UTF-8 as a space (#481, #482, #487). */
static void
cut_text(const char *s, size_t n, char *out, size_t cap)
{
	const char *e = s + n;
	size_t o = 0, l;

	for (; s < e; s += l)
	{
		l = dch_utf8_len((const unsigned char *)s, (size_t)(e - s));
		if (o + (l ? l : 1) >= cap)
			break;
		if (!l)
			out[o++] = ' ', l = 1;
		else if ((unsigned char)*s < 0x20 || *s == 0x7f ||
		         ((unsigned char)*s == 0xc2 && (unsigned char)s[1] < 0xa0))
			memset(out + o, ' ', l), o += l;
		else
			memcpy(out + o, s, l), o += l;
	}
	out[o] = '\0';
}

/* A Bash tool shell's command (#481): the argument of the wrapper's
** `eval '…'` (zsh and bash alike), its quoting undone ('\'' and '"'"'),
** else argv joined (*ev 0 then); malloc'd, NULL out of memory. */
static char *
shell_eval(char **v, int *ev)
{
	size_t len = 0;
	char *j, *s, *w;
	int k;

	*ev = 0;
	if (!v[0])	/* an empty argv (a zombie's /proc cmdline): "" */
		return strdup("");
	for (k = 0; v[k]; k++)
		len += strlen(v[k]) + 1;
	if (!(j = malloc(len + 1)))
		return NULL;
	for (s = j, k = 0; v[k]; k++)
		s += sprintf(s, "%s%s", k ? " " : "", v[k]);
	if ((s = strstr(j, "eval '")))
		/* one shell word in place: '…' runs, \x and "…" between */
		for (s += 5, w = j; *s && *s != ' ' && *s != ';' && *s != '<'; )
			if (*s == '\'' || *s == '"')
			{
				char q = *s++;

				while (*s && *s != q)
					*w++ = *s++;
				s += *s == q;
			}
			else if (*s == '\\' && s[1])
				*w++ = s[1], s += 2;
			else
				*w++ = *s++;
	else
		w = j + strlen(j);
	*w = '\0';
	*ev = s != NULL;
	return j;
}

/* shell_eval cut by cut_text into out[cap]. */
static void
shell_command(char **v, char *out, size_t cap)
{
	char *j;
	int ev;

	out[0] = '\0';
	if ((j = shell_eval(v, &ev)))
		cut_text(j, strlen(j), out, cap);
	free(j);
}

/* ---- who started a shell (#482) -------------------------------------
** The kernel cannot tell (every shell is the one Claude's child, writing
** under the main session's tasks dir), the transcripts can: a background
** Bash call's result line, written right after its shell starts, holds
** toolUseResult.backgroundTaskId (the tasks/<id>.output name) and the
** tool_use_id of the call, whose input.description it names. Transcripts
** reach hundreds of MB, so only a window near the shell's start is read:
** a binary search by line "timestamp", then BACK + FWD bytes around it. */

/* The first `nd` (nl bytes) in [s, e), NULL none (memmem is no POSIX). */
static char *
mem_find(char *s, char *e, const char *nd, size_t nl)
{
	for (; s < e && (size_t)(e - s) >= nl &&
	     (s = memchr(s, *nd, (size_t)(e - s) - nl + 1)); s++)
		if (!memcmp(s, nd, nl))
			return s;
	return NULL;
}

/* Bytes line_ts and tx_shell read; shell_owner budgets subagent files'. */
static size_t tx_read;

static int iso_ms;	/* the last iso_epoch's ".mmm", 0 without */

/* The epoch of "YYYY-MM-DDTHH:MM:SS…" (UTC) at s, -1 none. */
static long
iso_epoch(const char *s)
{
	struct tm tm;
	int k = 0;

	memset(&tm, 0, sizeof tm);
	iso_ms = 0;
	if (sscanf(s, "%4d-%2d-%2dT%2d:%2d:%2d%n", &tm.tm_year, &tm.tm_mon,
	           &tm.tm_mday, &tm.tm_hour, &tm.tm_min, &tm.tm_sec, &k) != 6)
		return -1;
	if (s[k] == '.' && isdigit((unsigned char)s[k + 1]) &&
	    isdigit((unsigned char)s[k + 2]) && isdigit((unsigned char)s[k + 3]))
		iso_ms = (s[k + 1] - '0') * 100 + (s[k + 2] - '0') * 10 +
		         (s[k + 3] - '0');
	tm.tm_year -= 1900;
	tm.tm_mon--;
	return (long)timegm(&tm);
}

/* The epoch of the first "timestamp":"YYYY-MM-DDTHH:MM:SS…" (UTC) past
** `off`, reading at most 1 MB; -1 none. That of the line holding `off`
** when it is there: Claude Code writes a user line's last, after its
** content, so skipping to the next line start missed a run of big ones
** (#908). Lines are not parsed: this only places a window. */
static long
line_ts(int fd, off_t off)
{
	char b[8193], *t;
	ssize_t n;
	off_t o;

	for (o = off; o < off + (1 << 20); o += n - 40)
	{
		if ((n = pread(fd, b, sizeof b - 1, o)) <= 40)
			return -1;
		tx_read += (size_t)n;
		b[n] = '\0';
		/* a match in the last 40 bytes is read whole by the next chunk */
		if ((t = mem_find(b, b + n, "\"timestamp\":\"", 13)) &&
		    (t + 32 <= b + n || n < (ssize_t)sizeof b - 1))
			return iso_epoch(t + 13);
		if (n < (ssize_t)sizeof b - 1)
			return -1;
	}
	return -1;
}

/* dch_json_field, -1 for a missing object too. */
static int
jfield(const struct json_parser *p, int obj, const char *key)
{
	return obj < 0 ? -1 : dch_json_field(p, obj, key);
}

/* Whether token i is the literal true. */
static int
jtrue(const struct json_parser *p, int i)
{
	return i >= 0 && p->tok[i].kind == JSON_PRIMITIVE &&
	       p->tok[i].end - p->tok[i].start == 4 &&
	       !strncmp(p->text + p->tok[i].start, "true", 4);
}

/* String token `tok` decoded, then cut by cut_text into out[cap]; -1 when
** it is no string. */
static int
json_cut(const struct json_parser *p, int tok, char *out, size_t cap)
{
	size_t n;
	char *s;
	int r;

	if (tok < 0 || p->tok[tok].kind != JSON_STRING)
		return -1;
	n = (size_t)(p->tok[tok].end - p->tok[tok].start) + 1;
	if (!(s = malloc(n)))
		return -1;
	if ((r = dch_json_decode(p, tok, s, n)) == 0)
		cut_text(s, strlen(s), out, cap);
	free(s);
	return r;
}

/* The element of the message.content array of the JSON line [ls, le)
** whose `key` is the string `val` (the parser is left for the caller to
** free), -1 none. */
static int
content_with(struct json_parser *p, char *ls, char *le, const char *key,
             const char *val)
{
	char v[128], c = *le;
	int a, i, r = -1;

	*le = '\0';
	if (dch_json_parse(p, ls) == 0 &&
	    (a = jfield(p, jfield(p, 0, "message"), "content")) >= 0 &&
	    p->tok[a].kind == JSON_ARRAY)
		for (i = a + 1; i < p->tok[a].next && r < 0; i = p->tok[i].next)
			if (dch_json_decode(p, jfield(p, i, key), v, sizeof v) == 0 &&
			    !strcmp(v, val))
				r = i;
	*le = c;
	return r;
}

/* A line start before t - 10 s in the file fd of `size` bytes (or 0), to
** within 64 KB: a binary search by line "timestamp". A probe inside a
** line over 1 MB (a big tool result) sees no timestamp: it looks on past
** that line, as halving down from it can land far before t (#908). */
static off_t
ts_seek(int fd, off_t size, time_t t)
{
	off_t lo = 0, hi, mid, p;
	long ts;

	for (hi = size; hi - lo > 65536; )
	{
		mid = lo + (hi - lo) / 2;
		for (p = mid; (ts = line_ts(fd, p)) < 0 && p + (1 << 20) < hi; )
			p += 1 << 20;
		if (ts >= 0 && ts < (long)t - 10)
			lo = p;
		else
			hi = mid;
	}
	return lo;
}

/* The transcript at `path`: whether it holds the background Bash result of
** shell `id` started at `t`. 1 yes (*side its isSidechain, desc[dcap] its
** call's input.description, "" without one), 0 no. Only complete lines
** count: a line still being written, or cut by the window, is skipped.
** sub (a subagent file, #762): the window ends at the first STEP whose
** last complete line is past t + 10 s. */
static int
tx_shell(const char *path, const char *id, time_t t, int *side, char *desc,
         size_t dcap, int sub)
{
	enum { BACK = 64 << 10, FWD = 1 << 20, STEP = 64 << 10 };
	struct json_parser p;
	struct stat st;
	static char *b;	/* one window for every call, kept to the exit */
	char nd[96], tu[128], *m, *ls, *le, *u, *x, *y;
	off_t lo, at;
	ssize_t n, k;
	int fd, i, r = 0, past = 0;
	size_t nl = (size_t)snprintf(nd, sizeof nd, "\"backgroundTaskId\":\"%s\"",
	                             id);

	/* O_NONBLOCK: a FIFO must not hang the open (#487) */
	if (nl >= sizeof nd ||
	    (fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK)) < 0)
		return 0;
	if (fstat(fd, &st) || !S_ISREG(st.st_mode) ||
	    (!b && !(b = malloc(BACK + FWD + STEP + 1))))
		goto out;
	lo = ts_seek(fd, st.st_size, t);
	/* forward from there by STEP until the result line is read whole */
	at = lo > BACK ? lo - BACK : 0;
	for (n = 0, m = b; !r && !past && n < BACK + FWD &&
	     (k = pread(fd, b + n, STEP, at + n)) > 0; )
	{
		n += k;
		tx_read += (size_t)k;
		b[n] = '\0';
		while (!r && (m = mem_find(m, b + n, nd, nl)))
		{
			for (ls = m; ls > b && ls[-1] != '\n'; ls--)
				;
			if (!(le = memchr(m, '\n', (size_t)(b + n - m))))
				break;	/* not read whole yet, or still being written */
			if (ls > b || at == 0)
			{
				*le = '\0';
				r = dch_json_parse(&p, ls) == 0 &&
				    dch_json_decode(&p, jfield(&p, jfield(&p, 0,
				                    "toolUseResult"), "backgroundTaskId"),
				                    tu, sizeof tu) == 0 && !strcmp(tu, id);
				*side = r && (i = jfield(&p, 0, "isSidechain")) >= 0 &&
				        p.tok[i].end - p.tok[i].start == 4 &&
				        !memcmp(ls + p.tok[i].start, "true", 4);
				*le = '\n';
				dch_json_free(&p);
			}
			m += !r;
		}
		if (!m)	/* a match may start in the last nl - 1 bytes */
			m = (size_t)n >= nl ? b + n - nl + 1 : b;
		if (!sub || r)
			continue;
		/* lines are in time order: the last complete one past t + 10 s */
		for (y = b + n; y > b && y[-1] != '\n'; y--)
			;
		for (x = y > b ? y - 1 : b; x > b && x[-1] != '\n'; x--)
			;
		past = y > b && (x > b || at == 0) &&
		       (x = mem_find(x, y, "\"timestamp\":\"", 13)) &&
		       iso_epoch(x + 13) > (long)t + 10;
	}
	if (!r)
		goto out;
	*desc = '\0';
	i = content_with(&p, ls, le, "type", "tool_result");
	if (dch_json_decode(&p, jfield(&p, i, "tool_use_id"), tu, sizeof tu) < 0)
		tu[0] = '\0';
	dch_json_free(&p);
	/* its call: the last line before it naming that tool_use id */
	if (!*tu || (nl = (size_t)snprintf(nd, sizeof nd, "\"id\":\"%s\"", tu)) >=
	    sizeof nd)
		goto out;
	for (u = NULL, m = b; (m = mem_find(m, ls, nd, nl)); m++)
		u = m;
	if (!u)
		goto out;
	le = memchr(u, '\n', (size_t)(ls - u));
	for (ls = u; ls > b && ls[-1] != '\n'; ls--)
		;
	if (le && !(ls == b && at > 0))
	{
		i = content_with(&p, ls, le, "id", tu);
		(void)json_cut(&p, jfield(&p, jfield(&p, i, "input"), "description"),
		               desc, dcap);
		dch_json_free(&p);
	}
out:
	close(fd);
	return r;
}

/* A subagent transcript: <tp less .jsonl>/subagents/agent-<id>.jsonl. */
/* t0: its first line's timestamp (#762), 0 not read yet, -1 none */
struct sub { char id[64]; time_t mt; long t0; };

/* <dir>/agent-<id>.meta.json: desc[dcap] its "description" (cut_text), and
** with type, type[64] its "agentType", tu[128] its "toolUseId" ("" for
** any missing) and *fin the meta's mtime when it says "finished":true
** (Claude Code rewrites it so when the agent ends) or "stoppedByUser":true
** (*stop 1 then), else 0. -1 no readable meta. */
static int
sub_meta(const char *dir, const char *id, char *desc, size_t dcap,
         char *type, char *tu, time_t *fin, int *stop)
{
	char f[PATH_MAX + 100], meta[65536];
	struct json_parser p;
	struct stat st;
	ssize_t n = -1;
	int fd;

	*desc = '\0';
	if (type)
		*type = *tu = '\0', *fin = 0, *stop = 0;
	snprintf(f, sizeof f, "%s/agent-%s.meta.json", dir, id);
	if ((fd = open(f, O_RDONLY | O_CLOEXEC | O_NONBLOCK)) < 0)
		return -1;
	if (!fstat(fd, &st) && S_ISREG(st.st_mode) &&
	    (n = read(fd, meta, sizeof meta - 1)) > 0)
	{
		meta[n] = '\0';
		if (dch_json_parse(&p, meta) == 0)
		{
			(void)json_cut(&p, jfield(&p, 0, "description"), desc, dcap);
			if (type && dch_json_decode(&p, jfield(&p, 0, "agentType"),
			                            type, 64) < 0)
				*type = '\0';
			if (type && dch_json_decode(&p, jfield(&p, 0, "toolUseId"),
			                            tu, 128) < 0)
				*tu = '\0';
			if (type && ((*stop = jtrue(&p, jfield(&p, 0, "stoppedByUser"))) ||
			             jtrue(&p, jfield(&p, 0, "finished"))))
				*fin = st.st_mtime;
		}
		else
			n = -1;
		dch_json_free(&p);
	}
	close(fd);
	return n > 0 ? 0 : -1;
}

/* Who started shell `id` (started at t) of the conversation whose main
** transcript is `tp`: 1 the main conversation, 2 a subagent (agent[64]
** its agentId, adesc its agent-<agentId>.meta.json "description", "" with
** none), 3 a sidechain line of the main file (owner unknown), 0 unknown.
** desc as tx_shell. Only subagent files written since t can hold the
** result, finished subagents included (a background shell outlives its
** agent). sv[*ns] lists them once per conversation (*ns < 0: not yet),
** those written since tmin, the oldest shell's start. Their windows share
** one budget per process (one --ls-json): SUB_BUDGET bytes, then shells
** not found yet are left unknown (#487: shells x files x ~1 MB took 7 s). */
enum { SUB_BUDGET = 16 << 20 };
static size_t sub_read0, *sub_readp = &sub_read0;	/* #892: shared */

/* The agent-<id>.jsonl files of a subagents dir (#771), in readdir order:
** 700 to 5000 entries a session, read every --ls-json poll. The names are
** kept in <sock dir>/.subdirs keyed on the dir's device, inode, mtime and
** ctime (an entry added, removed or renamed changes both), so a warm call
** skips the readdir. Every file is still stat'ed: an append (a resumed
** agent) changes no time of the dir. A dir changed in the last 2 s is not
** kept, as a coarse clock could hide a second change in that tick. One
** --ls-json stats a dir once: sub_list and sub_collect share it (a
** longer-lived caller, the picker, stats it on every call). The file
** is only trusted as a regular file of ours, no symlink, under SD_MAX;
** anything it does not parse as is dropped whole (a full scan).
** #892: a file is "cold" when its meta says the agent finished (or was
** stopped) and both were last written over SD_COLD s ago. Claude Code
** writes a meta by rename (the dir's times change), and a finished agent
** revived gets "revivedAt" in its meta, "finished" dropped, before it
** writes again; its last lines land within ms of the finished meta. So
** while the dir key is unchanged every cold file is as last stat'ed: its
** facts (its line "id mt bt ino size mmt") are kept with its name, and it
** is stat'ed again only once its dir changes; then a cold one whose meta
** has the same mtime (mmt) stays cold on that stat alone, any other old
** one has its meta read. The file is .subdirs3, so a build still writing
** .subdirs or .subdirs2 (formats 1, 2; 2 has no found ends, #909) does
** not undo it. */
enum { SD_COLD = 660 };
struct sfile { char id[64]; time_t mt, bt, mmt, emt; long long ino, sz,
               esz; long end; int ok, reg, cold, est; };
struct sdir { char *path; long long key[6]; int n, used, stat, keep, ld, wr,
              rs; struct sfile *f; };	/* rs: read in this process */
/* SD_NAMES caps the names of one load (88 bytes each: 23 MB); a file
** declaring more is dropped whole, and sd_save writes no more */
enum { SD_MAX = 8 << 20, SD_NAMES = SD_MAX / 32 };
static struct sdir *sdv;
static int sdn, sd_state;	/* 1 loaded, 2 none or bad: to be written */
static int sd_pass;	/* in one --ls-json: a dir's stats are reused */

#ifdef __APPLE__
#define SD_MT(s) (s).st_mtimespec
#define SD_CT(s) (s).st_ctimespec
#else
#define SD_MT(s) (s).st_mtim
#define SD_CT(s) (s).st_ctim
#endif

/* a name line of .subdirs3 and of sd_send: "id", a cold one "id mt bt
** ino size mmt" (SD_COLD), one whose end sub_collect's second look found
** "id =state end mt size" (#909) */
static void
sd_fput(FILE *f, const struct sfile *x)
{
	if (x->cold)
		fprintf(f, "%s %lld %lld %lld %lld %lld\n", x->id, (long long)x->mt,
		        (long long)x->bt, x->ino, x->sz, (long long)x->mmt);
	else if (x->est)
		fprintf(f, "%s =%d %ld %lld %lld\n", x->id, x->est, x->end,
		        (long long)x->emt, x->esz);
	else
		fprintf(f, "%s\n", x->id);
}

/* the name line [s, nl) into x: 0, or -1 malformed */
static int
sd_fget(char *s, char *nl, struct sfile *x)
{
	char *sp = memchr(s, ' ', (size_t)(nl - s)), *ie = sp ? sp : nl, *q;

	if (ie == s || ie - s >= (int)sizeof x->id ||
	    memchr(s, '/', (size_t)(ie - s)))
		return -1;
	memset(x, 0, sizeof *x);
	memcpy(x->id, s, (size_t)(ie - s));
	if (!sp)
		return 0;
	if (sp[1] == '=')
	{
		x->est = (int)strtol(sp + 2, &q, 10);
		x->end = strtol(q, &q, 10);
		x->emt = (time_t)strtoll(q, &q, 10);
		x->esz = strtoll(q, &q, 10);
		return q == nl && x->est > 0 ? 0 : -1;
	}
	x->mt = (time_t)strtoll(sp, &q, 10);
	x->bt = (time_t)strtoll(q, &q, 10);
	x->ino = strtoll(q, &q, 10);
	x->sz = strtoll(q, &q, 10);
	x->mmt = (time_t)strtoll(q, &q, 10);
	x->cold = x->ok = x->reg = 1;
	return q == nl ? 0 : -1;
}

/* a dir no name line can carry (a newline in its path, a blank or newline
** in a name): never kept nor sent */
static int
sd_odd(const struct sdir *d)
{
	int j;

	for (j = 0; j < d->n && !strpbrk(d->f[j].id, " \n"); j++)
		;
	return j < d->n || strchr(d->path, '\n');
}

static void
sd_load(void)
{
	char p[PATH_MAX], *b = NULL, *s, *e, *nl;
	struct stat st;
	int fd, i, bad = 0, tot = 0;

	sd_state = 2;
	if (!*sock_dir ||
	    snprintf(p, sizeof p, "%s/.subdirs3", sock_dir) >= (int)sizeof p ||
	    (fd = open(p, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK)) < 0)
		return;
	if (!fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_uid == getuid() &&
	    st.st_size > 0 && st.st_size < SD_MAX &&
	    (b = malloc((size_t)st.st_size + 1)) &&
	    read(fd, b, (size_t)st.st_size) == st.st_size)
	{
		b[st.st_size] = '\0';
		e = b + st.st_size;
		bad = strncmp(b, "dch-subdirs 3\n", 14) != 0;
		for (s = b + 14; !bad && s < e; )
		{
			struct sdir d = { 0 }, *nv;
			char *q = s;
			long n;

			for (i = 0; i < 6; i++)
				d.key[i] = strtoll(q, &q, 10);
			n = strtol(q, &q, 10);	/* checked before the int cast */
			if (*q++ != ' ' || !(nl = strchr(q, '\n')) || nl == q ||
			    n < 0 || n > (e - q) / 2 || n > SD_NAMES - tot ||
			    !(nv = realloc(sdv, (size_t)(sdn + 1) * sizeof *sdv)))
			{
				bad = 1;
				break;
			}
			sdv = nv;
			d.n = (int)n;
			tot += d.n;
			*nl = '\0';
			d.path = strdup(q);
			d.f = calloc((size_t)d.n + 1, sizeof *d.f);
			d.keep = d.ld = 1;	/* ld: in the file (2 once rescanned) */
			sdv[sdn++] = d;
			if (!d.path || !d.f)
				bad = 1;
			/* s moves only past a good line: nl is NULL on a missing one */
			for (s = nl + 1, i = 0; !bad && i < d.n; i++)
				if (!(nl = memchr(s, '\n', (size_t)(e - s))) ||
				    sd_fget(s, nl, &d.f[i]))
					bad = 1;
				else
					s = nl + 1;
		}
		sd_state = bad ? 2 : 1;
	}
	close(fd);
	free(b);
	if (sd_state == 2)	/* unreadable or not ours: all scanned anew */
	{
		for (i = 0; i < sdn; i++)
			free(sdv[i].path), free(sdv[i].f);
		sdn = 0;
	}
}

/* --ls-json's end: the dirs it read, when one was scanned or dropped */
static void
sd_save(void)
{
	char tp[PATH_MAX], fp[PATH_MAX];
	size_t w = 0;
	FILE *f;
	int i, j, fd, nn = 0;

	sd_pass = 0;
	/* written only when the set to write differs from the file's (a dir
	** gone, rescanned or newly kept; #786: one past the caps, never in
	** the file, is no change) or the file did not load (sd_state 2) */
	for (i = 0; i < sdn; i++)
	{
		struct sdir *d = &sdv[i];
		size_t dw = strlen(d->path) + 64;

		for (j = 0; j < d->n; j++)
			dw += strlen(d->f[j].id) + 1;
		/* shortcut: dirs past SD_MAX bytes or SD_NAMES names in all are
		** left out (scanned every call), raise both if sessions ever keep
		** 200k+ agent files; a skipped dir does not count, so a
		** smaller later one is still kept */
		d->wr = d->used && d->keep && !sd_odd(d) &&
		        w + dw < SD_MAX - 64 && nn + d->n <= SD_NAMES;
		if (d->wr)
			w += dw, nn += d->n;
	}
	for (i = 0; i < sdn && sdv[i].wr == sdv[i].ld; i++)
		;
	if (sd_state == 1 && i == sdn)
		return;
	if (!sd_state || !*sock_dir ||
	    snprintf(tp, sizeof tp, "%s/.subdirs3.%ld.tmp", sock_dir,
	             (long)getpid()) >= (int)sizeof tp ||
	    snprintf(fp, sizeof fp, "%s/.subdirs3", sock_dir) >= (int)sizeof fp ||
	    (fd = open(tp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW,
	               0600)) < 0)
		return;
	if (!(f = fdopen(fd, "w")))
	{
		close(fd);
		unlink(tp);
		return;
	}
	fputs("dch-subdirs 3\n", f);
	for (i = 0; i < sdn; i++)
	{
		struct sdir *d = &sdv[i];

		if (!d->wr)
			continue;
		fprintf(f, "%lld %lld %lld %lld %lld %lld %d %s\n", d->key[0],
		        d->key[1], d->key[2], d->key[3], d->key[4], d->key[5],
		        d->n, d->path);
		for (j = 0; j < d->n; j++)
			sd_fput(f, &d->f[j]);
	}
	if (fclose(f) != 0 || rename(tp, fp) != 0)
		unlink(tp);
}

static int
sd_idcmp(const void *a, const void *b)
{
	return strcmp(((const struct sfile *)a)->id, ((const struct sfile *)b)->id);
}

/* whether agent id's meta (in dir fd) says it finished or was stopped */
static int
sub_fin(int dfd, const char *id)
{
	char f[100], meta[65536];
	struct json_parser p;
	ssize_t n;
	int fd, r = 0;

	snprintf(f, sizeof f, "agent-%s.meta.json", id);
	if ((fd = openat(dfd, f, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW))
	    < 0)
		return 0;
	if ((n = read(fd, meta, sizeof meta - 1)) > 0)
	{
		meta[n] = '\0';
		if (dch_json_parse(&p, meta) == 0)
			r = jtrue(&p, jfield(&p, 0, "stoppedByUser")) ||
			    jtrue(&p, jfield(&p, 0, "finished"));
		dch_json_free(&p);
	}
	close(fd);
	return r;
}

/* dir's agent files, each stat'ed once in this process, or NULL */
static struct sdir *
sd_scan(const char *dir)
{
	struct dirent *e;
	struct stat st;
	struct sdir *d = NULL, *nv;
	size_t el;
	long long k[6];
	int i, fd, dfd, fresh = 0, on = 0;
	time_t now = time(NULL);
	struct sfile *of = NULL, *o;	/* a rescanned dir's last facts */
	DIR *dd;

	if (!sd_state)
		sd_load();
	for (i = 0; i < sdn && strcmp(sdv[i].path, dir); i++)
		;
	if (i < sdn && sdv[i].stat && sd_pass)
		return &sdv[i];
	if ((fd = open(dir, O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NONBLOCK)) <
	    0 || fstat(fd, &st))
	{
		if (fd >= 0)
			close(fd);
		return NULL;
	}
	/* before the readdir: a change during it leaves a newer key */
	k[0] = (long long)st.st_dev, k[1] = (long long)st.st_ino;
	k[2] = SD_MT(st).tv_sec, k[3] = SD_MT(st).tv_nsec;
	k[4] = SD_CT(st).tv_sec, k[5] = SD_CT(st).tv_nsec;
	if (i < sdn && !memcmp(sdv[i].key, k, sizeof k))
		d = &sdv[i];
	else if ((dfd = dup(fd)) >= 0 && (dd = fdopendir(dfd)))
	{
		struct sdir n = { 0 };
		int cap = 0;

		if (!(n.path = strdup(dir)))
		{
			closedir(dd);
			close(fd);
			return NULL;
		}
		while ((e = readdir(dd)))
		{
			if ((el = strlen(e->d_name)) <= 12 ||
			    el - 12 >= sizeof n.f->id ||
			    strncmp(e->d_name, "agent-", 6) ||
			    strcmp(e->d_name + el - 6, ".jsonl"))
				continue;
			if (n.n == cap)
			{
				struct sfile *nf = realloc(n.f, (size_t)(cap = cap * 2 + 64)
				                           * sizeof *nf);

				if (!nf)
					break;
				n.f = nf;
			}
			memset(&n.f[n.n], 0, sizeof *n.f);
			memcpy(n.f[n.n++].id, e->d_name + 6, el - 12);
		}
		memcpy(n.key, k, sizeof k);
		n.rs = fresh = 1;
		n.keep = SD_MT(st).tv_sec < time(NULL) - 2 &&
		         SD_CT(st).tv_sec < time(NULL) - 2;
		if (i < sdn)	/* ld 2: in the file, now changed */
			n.ld = sdv[i].ld ? 2 : 0, of = sdv[i].f, on = sdv[i].n,
			free(sdv[i].path), sdv[i] = n;
		else if ((nv = realloc(sdv, (size_t)(sdn + 1) * sizeof *sdv)))
			(sdv = nv)[sdn++] = n;
		else
		{
			free(n.path), free(n.f);
			closedir(dd);
			close(fd);
			return NULL;
		}
		d = &sdv[i];
		closedir(dd);
	}
	else if (dfd >= 0)
		close(dfd);
	if (of)
		qsort(of, (size_t)on, sizeof *of, sd_idcmp);
	for (i = 0; d && i < d->n; i++)
	{
		struct sfile *x = &d->f[i];
		struct stat ms;
		char nm[80];

		if (x->cold && !fresh)
			continue;	/* as last stat'ed (SD_COLD) */
		snprintf(nm, sizeof nm, "agent-%s.meta.json", x->id);
		o = fresh && of ? bsearch(x, of, (size_t)on, sizeof *of,
		                          sd_idcmp) : NULL;
		ms.st_mtime = 0;
		if (o && o->cold && !fstatat(fd, nm, &ms, 0) &&
		    S_ISREG(ms.st_mode) && ms.st_mtime == o->mmt)
		{
			*x = *o;	/* the same finished meta: still cold */
			continue;
		}
		if (o && o->est)	/* its found end, checked against this stat */
			x->est = o->est, x->end = o->end, x->emt = o->emt,
			x->esz = o->esz;
		snprintf(nm, sizeof nm, "agent-%s.jsonl", x->id);
		x->ok = !fstatat(fd, nm, &st, 0);
		x->reg = x->ok && S_ISREG(st.st_mode);
		x->mt = st.st_mtime;
		x->ino = (long long)st.st_ino, x->sz = (long long)st.st_size;
#ifdef __APPLE__
		x->bt = st.st_birthtime;
#endif
		x->cold = 0;
		if (fresh && x->reg && x->mt < now - SD_COLD &&
		    (ms.st_mtime || (snprintf(nm, sizeof nm, "agent-%s.meta.json",
		                              x->id), !fstatat(fd, nm, &ms, 0))) &&
		    S_ISREG(ms.st_mode) && ms.st_mtime < now - SD_COLD)
			x->cold = sub_fin(fd, x->id), x->mmt = ms.st_mtime;
	}
	free(of);
	if (d)
		d->stat = d->used = 1;
	close(fd);
	return d;
}

/* The agent files of subagents dir written since tmin into sv[256], their
** count.
** shortcut: the first 256 files written since tmin; more leave an owner
** unknown, raise it if sessions ever keep that many alive */
static int
sub_list(const char *dir, struct sub *sv, time_t tmin)
{
	struct sdir *d = sd_scan(dir);
	int n = 0, i;

	for (i = 0; d && n < 256 && i < d->n; i++)
		if (d->f[i].ok && d->f[i].mt >= tmin)
		{
			memcpy(sv[n].id, d->f[i].id, sizeof sv->id);
			sv[n].t0 = 0;
			sv[n++].mt = d->f[i].mt;
		}
	return n;
}

/* Whether subagent file f (s) began more than 10 s after t, so it cannot
** hold a call or result of then (#762): its first line's timestamp, read
** once per list with one small read (into tx_read). */
static int
sub_late(const char *f, struct sub *s, time_t t)
{
	int fd;

	if (!s->t0)
	{
		s->t0 = -1;
		if ((fd = open(f, O_RDONLY | O_CLOEXEC | O_NONBLOCK)) >= 0)
		{
			s->t0 = line_ts(fd, 0);
			close(fd);
		}
	}
	return s->t0 > (long)t + 10;
}

/* #892: shell_owner's found answers, which never change (the result line
** stays where it was written), kept in <sock dir>/.shells: one line each,
** "dev ino size start own id<TAB>agent<TAB>adesc<TAB>desc", keyed on the
** transcript's identity, its id and start, and good while the file is at
** least that size (a shorter one was rewritten). Each new answer is one
** O_APPEND write, so the --ls-json children add theirs at once.
** shortcut: past SHC_MAX bytes the file starts over (each answer read
** again once); keep the newest instead if sessions hold that many shells */
enum { SHC_MAX = 256 << 10 };
static char *shc_b;	/* the file's text */
static size_t shc_n;
static int shc_state;	/* 1 loaded */
static int shc_ro;	/* --path-use: the file is read, never written */

static int
shc_path(char *p, size_t sz)
{
	return *sock_dir && snprintf(p, sz, "%s/.shells", sock_dir) < (int)sz;
}

static void
shc_load(void)
{
	char p[PATH_MAX];
	struct stat st;
	int fd;

	shc_state = 1;
	if (!shc_path(p, sizeof p) ||
	    (fd = open(p, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK)) < 0)
		return;
	if (!fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_uid == getuid() &&
	    st.st_size > 0)
	{
		if (st.st_size > SHC_MAX && !shc_ro)
			unlink(p);
		else if ((shc_b = malloc((size_t)st.st_size + 1)) &&
		         read(fd, shc_b, (size_t)st.st_size) == st.st_size)
			shc_b[shc_n = (size_t)st.st_size] = '\0';
	}
	close(fd);
}

/* the kept answer for shell id at t of the transcript st is of, 0 none */
static int
shc_get(const struct stat *st, const char *id, time_t t, char *agent,
        char *adesc, size_t adcap, char *desc, size_t dcap)
{
	char *s = shc_b, *e = shc_b + shc_n, *nl, *q, *f[4];
	long long k[4];
	int own, i;

	if (!shc_state)
		shc_load();
	for (; s && s < e && (nl = memchr(s, '\n', (size_t)(e - s))); s = nl + 1)
	{
		for (q = s, i = 0; i < 4; i++)
			k[i] = strtoll(q, &q, 10);
		own = (int)strtol(q, &q, 10);
		if (q >= nl || *q++ != ' ' || k[0] != (long long)st->st_dev ||
		    k[1] != (long long)st->st_ino || k[2] > (long long)st->st_size ||
		    k[3] != (long long)t || own < 1 || own > 3)
			continue;
		for (f[0] = q, i = 1; i < 4 && (q = memchr(q, '\t', (size_t)(nl - q)));
		     i++)
			f[i] = ++q;
		if (i < 4 || (size_t)(f[1] - f[0] - 1) != strlen(id) ||
		    memcmp(f[0], id, strlen(id)))
			continue;
		snprintf(agent, 64, "%.*s", (int)(f[2] - f[1] - 1), f[1]);
		snprintf(adesc, adcap, "%.*s", (int)(f[3] - f[2] - 1), f[2]);
		snprintf(desc, dcap, "%.*s", (int)(nl - f[3]), f[3]);
		return own;
	}
	return 0;
}

static void
shc_put(const struct stat *st, const char *id, time_t t, int own,
        const char *agent, const char *adesc, const char *desc)
{
	char p[PATH_MAX], b[1024];
	int fd, n;

	if (shc_ro || strpbrk(id, "\t\n") || strpbrk(agent, "\t\n") ||
	    strpbrk(adesc, "\t\n") || strpbrk(desc, "\t\n") || !shc_path(p, sizeof p) ||
	    (n = snprintf(b, sizeof b, "%lld %lld %lld %lld %d %s\t%s\t%s\t%s\n",
	                  (long long)st->st_dev, (long long)st->st_ino,
	                  (long long)st->st_size, (long long)t, own, id, agent,
	                  adesc, desc)) >= (int)sizeof b ||
	    (fd = open(p, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC | O_NOFOLLOW,
	               0600)) < 0)
		return;
	(void)!write(fd, b, (size_t)n);
	close(fd);
}

static int
shell_owner(const char *tp, const char *id, time_t t, time_t tmin,
            struct sub *sv, int *ns, char *agent, char *adesc, size_t adcap,
            char *desc, size_t dcap)
{
	char dir[PATH_MAX], f[PATH_MAX + 100];
	struct stat st;
	size_t l = strlen(tp), r0;
	int side, i, hit = 0, own, ok = !stat(tp, &st) && S_ISREG(st.st_mode);

	*agent = *adesc = *desc = '\0';
	if (ok && (own = shc_get(&st, id, t, agent, adesc, adcap, desc, dcap)))
		return own;
	if (tx_shell(tp, id, t, &side, desc, dcap, 0))
	{
		if (ok)
			shc_put(&st, id, t, side ? 3 : 1, "", "", desc);
		return side ? 3 : 1;
	}
	if (l < 7 || snprintf(dir, sizeof dir, "%.*s/subagents", (int)(l - 6),
	                      tp) >= (int)sizeof dir)
		return 0;
	if (*ns < 0)
		*ns = sub_list(dir, sv, tmin);
	for (i = 0; i < *ns && *sub_readp < SUB_BUDGET; i++)
		if (sv[i].mt >= t && snprintf(f, sizeof f, "%s/agent-%s.jsonl", dir,
		                              sv[i].id) < (int)sizeof f)
		{
			r0 = tx_read;
			hit = !sub_late(f, &sv[i], t) &&
			      tx_shell(f, id, t, &side, desc, dcap, 1);
			__atomic_fetch_add(sub_readp, tx_read - r0, __ATOMIC_RELAXED);
			if (hit)
				break;
		}
	if (!hit)
		return 0;
	memcpy(agent, sv[i].id, sizeof sv->id);
	(void)sub_meta(dir, agent, adesc, adcap, NULL, NULL, NULL, NULL);
	if (ok)
		shc_put(&st, id, t, 2, agent, adesc, desc);
	return 2;
}

/* ,"shells" (#481): the Bash tool shells of the Claude at `pid` whose
** session is `sid`, newest first. Claude Code runs each with fd 1 on
** <tmp>/claude-<uid>/<project>/<sid>/tasks/<id>.output; the shell's own
** children inherit that fd, so the Claude's child above the shallowest
** process per id (breadth first) is the shell. The kernel shows foreground and background shells
** alike (each a session leader with stdin /dev/null): owner, description
** and "background" come from the transcript at `tp` (#482), NULL none.
** claude_shells walks them into sh[64] (show: commands too), put_shells
** prints them; --stop-shell signals one (#711).
** Monitor tasks too (#725, "monitor":true): Claude Code starts one as its
** direct child in the same wrapper, stdout a pipe it copies to the .output
** itself, as a foreground Bash call looks. So only a child whose eval'd
** command equals a Monitor tool_use's input.command, started from that
** call's timestamp to 10 s past its result (which names the task id), is
** one; see mon_shells. A subagent's Monitor (#759): agent its agentId,
** adesc its meta's description ("" for a main one). */
struct shl { long pid, pgid; time_t t; int mon;
             char id[64], cmd[201], out[PATH_MAX], desc[201], agent[64],
                  adesc[201]; };

/* A Monitor tool_use of the main transcript (#725), or of a subagent's
** (#759, ag its agentId, "" main): tu its id, tsu its line's timestamp
** (ms), tsr its result's (s, -1 none yet), task the id that result names
** ("" none), cmd its input.command (malloc'd). */
struct mtu { long long tsu; long tsr; char tu[128], task[64], desc[201],
             ag[64]; char *cmd; };

/* 1 when a child running cmd, started at t, fits Monitor call m */
static int
mtu_fits(const struct mtu *m, const char *cmd, time_t t)
{
	return m->cmd && *m->task && !strcmp(m->cmd, cmd) &&
	       (long long)t >= m->tsu / 1000 && (long)t <= m->tsr + 10;
}

/* String token `tok` decoded into a malloc'd string, NULL none. */
static char *
json_dup(const struct json_parser *p, int tok)
{
	size_t n;
	char *s;

	if (tok < 0 || p->tok[tok].kind != JSON_STRING)
		return NULL;
	n = (size_t)(p->tok[tok].end - p->tok[tok].start) + 1;
	if ((s = malloc(n)) && dch_json_decode(p, tok, s, n) != 0)
		free(s), s = NULL;
	return s;
}

/* The entry of mv[*nm] (cap 64) for tool_use id tu, added when new and
** `add`; NULL when absent or full. */
static struct mtu *
mtu_of(struct mtu *mv, int *nm, const char *tu, int add)
{
	int i;

	for (i = 0; i < *nm && strcmp(mv[i].tu, tu); i++)
		;
	if (i == *nm)
	{
		if (!add || *nm >= 64)
			return NULL;
		memset(&mv[i], 0, sizeof mv[i]);
		mv[i].tsr = -1;
		snprintf(mv[i].tu, sizeof mv[i].tu, "%s", tu);
		(*nm)++;
	}
	return &mv[i];
}

/* The Monitor tool_uses and their results in the window of transcript tp
** around t, added to mv[*nm] once each: from 64 KB before 10 s ahead of t
** (ts_seek), at least 1 MB on, then in steps until a line is past t + 10 s,
** MAX bytes at most; a line longer than the buffer (an image) is skipped.
** Only complete lines count. A tool_use is kept only when its command is
** one of cm[ncm] and it is not after t (no child started at t fits it), a
** result only for a kept tool_use, so unrelated Monitor calls take no slot.
** A call of cm[j] dropped by the cap sets ov[j]: its children get null ids.
** shortcut: 64 kept calls (same-command Monitor calls); raise mv and c when
** a session arms more of one command. ag: the agentId a subagent file tp
** is of, kept calls get it ("" the main transcript); a subagent file's
** window ends at the first line past t + 10 s (#762). */
static void
tx_monitors(const char *tp, time_t t, struct mtu *mv, int *nm,
            char *const *cm, int ncm, char *ov, const char *ag)
{
	enum { BACK = 64 << 10, FWD = 1 << 20, MAX = 4 << 20, STEP = 64 << 10 };
	static char *b;	/* one window for every call, kept to the exit */
	struct json_parser p;
	struct stat st;
	struct mtu *m;
	char tu[128], ts[40], *ls, *le, *x, *y;
	long long tsu;
	off_t at;
	ssize_t n = 0, k;
	size_t got = 0;
	int fd, a, i, use, res, j, skip, past = 0;
	char *cmd;

	if ((fd = open(tp, O_RDONLY | O_CLOEXEC | O_NONBLOCK)) < 0)
		return;
	if (fstat(fd, &st) || !S_ISREG(st.st_mode) ||
	    (!b && !(b = malloc(BACK + FWD + 1))))
		goto out;
	at = ts_seek(fd, st.st_size, t);
	at = at > BACK ? at - BACK : 0;
	skip = at > 0;	/* a cut first line */
	/* b[0, n) holds the unparsed tail; refill it until past t + 10 s */
more:
	if (got >= MAX || (past && (*ag || got >= BACK + FWD)) ||
	    (k = pread(fd, b + n, (size_t)(BACK + FWD - n < STEP ? BACK + FWD - n
	                                   : STEP), at)) <= 0)
		goto out;
	at += k;
	got += (size_t)k;
	tx_read += (size_t)k;
	n += k;
	b[n] = '\0';
	ls = b;
	if (skip && (ls = memchr(b, '\n', (size_t)n)))
		ls++, skip = 0;
	for (; ls && (le = memchr(ls, '\n', (size_t)(b + n - ls))); ls = le + 1)
	{
		if (!past && (x = mem_find(ls, le, "\"timestamp\":\"", 13)) &&
		    iso_epoch(x + 13) > (long)t + 10)
			past = 1;
		use = mem_find(ls, le, "\"name\":\"Monitor\"", 16) != NULL;
		res = mem_find(ls, le, "Monitor started (task ", 22) != NULL;
		if (!use && !res)
			continue;
		*le = '\0';
		if (dch_json_parse(&p, ls) == 0 &&
		    dch_json_decode(&p, jfield(&p, 0, "timestamp"), ts, sizeof ts)
		    == 0 && (tsu = iso_epoch(ts)) >= 0 &&
		    (a = jfield(&p, jfield(&p, 0, "message"), "content")) >= 0 &&
		    p.tok[a].kind == JSON_ARRAY)
			for (tsu = tsu * 1000 + iso_ms, i = a + 1; i < p.tok[a].next;
			     i = p.tok[i].next)
			{
				if (dch_json_decode(&p, jfield(&p, i, "type"), tu, sizeof tu))
					continue;
				if (use && !strcmp(tu, "tool_use") &&
				    !dch_json_decode(&p, jfield(&p, i, "name"), tu, sizeof tu) &&
				    !strcmp(tu, "Monitor") &&
				    !dch_json_decode(&p, jfield(&p, i, "id"), tu, sizeof tu) &&
				    tsu / 1000 <= t &&
				    (cmd = json_dup(&p, jfield(&p, jfield(&p, i, "input"),
				                               "command"))))
				{
					for (j = 0; j < ncm && strcmp(cm[j], cmd); j++)
						;
					if (!(m = j < ncm ? mtu_of(mv, nm, tu, 1) : NULL) && j < ncm)
						ov[j] = 1;	/* full: a dropped call */
					if (!m || ov[j] || m->cmd)
					{
						free(cmd);
						continue;
					}
					m->tsu = tsu;
					m->cmd = cmd;
					snprintf(m->ag, sizeof m->ag, "%s", ag);
					(void)json_cut(&p, jfield(&p, jfield(&p, i, "input"),
					               "description"), m->desc, sizeof m->desc);
				}
				else if (res && !strcmp(tu, "tool_result") &&
				         !dch_json_decode(&p, jfield(&p, i, "tool_use_id"), tu,
				                          sizeof tu) &&
				         (m = mtu_of(mv, nm, tu, 0)) && !*m->task)
				{
					/* content: a string, or [{"type":"text","text":…}] */
					int c = jfield(&p, i, "content");

					if (c >= 0 && p.tok[c].kind == JSON_ARRAY)
						c = jfield(&p, c + 1 < p.tok[c].next ? c + 1 : -1,
						           "text");
					if ((x = json_dup(&p, c)) &&
					    !strncmp(x, "Monitor started (task ", 22))
					{
						y = x + 22 + strcspn(x + 22, ",) ");
						if (*y && y > x + 22 && y - x - 22 < (long)sizeof m->task)
						{
							snprintf(m->task, sizeof m->task, "%.*s",
							         (int)(y - x - 22), x + 22);
							m->tsr = (long)(tsu / 1000);
						}
					}
					free(x);
				}
			}
		dch_json_free(&p);
		*le = '\n';
	}
	if (!ls || (ls == b && n == BACK + FWD))	/* in a line too long */
		n = 0, skip = 1;
	else
		memmove(b, ls, (size_t)(n -= ls - b));
	goto more;
out:
	close(fd);
}

/* Add the Monitor tasks among the direct children of the Claude at `pid`
** (tree[n] its proc_tree) to sh[*ns] (newest first; transcript tp, NULL
** none). A child in the Bash tool's wrapper (an `eval '…'` after `-c`)
** whose eval'd command equals the input.command of a Monitor tool_use
** whose result names a task id, started at or after that tool_use's
** timestamp and at most 10 s after its result, is that task; a child
** matching none is left out (a foreground Bash call). Several tool_uses of
** one command pair with its children by start order (tool_use timestamp,
** child start then pid) when those children and the tool_uses they could
** be are as many and each k-th fits the k-th; else a child that fits only
** one tool_use no other child fits gets its id, the rest "" (null).
** A child no main call fits may be a subagent's (#759): the subagent
** files written since 10 s before its start are searched the same way,
** their reads charged to SUB_BUDGET, and every child is paired over the
** calls of all; a subagent's call sets the row's agent. */
static void
mon_shells(long pid, const char *sid, const char *tp, const long *tree, int n,
           struct shl *sh, int *ns, int show)
{
	static struct shl x;
	struct mtu mv[64];
	struct { long pid; time_t t; char *cmd; int u, fit; unsigned long long e; }
	    c[64];
	char root[PATH_MAX], f[PATH_MAX], rp[PATH_MAX], **v, *cm[64];
	char dir[PATH_MAX], af[PATH_MAX + 100];
	char ov[64] = {0};	/* a call of c[i]'s command dropped by the cap */
	struct sub sv[256];
	const char *sl, *se;
	time_t tl;
	size_t r0, l = tp ? strlen(tp) : 0;
	int nc = 0, nm = 0, nsv = -1, i, j, k, q, w, ev, ok;

	for (i = 1; tp && i < n && nc < 64; i++)
	{
		if (proc_ppid(tree[i]) != pid || !proc_maybe_shell(tree[i]))
			continue;
		for (j = 0; j < *ns && sh[j].pid != tree[i]; j++)
			;
		if (j < *ns || (c[nc].t = proc_started(tree[i])) < 0 ||
		    !(v = proc_argv(tree[i])))
			continue;	/* a Bash shell, or gone */
		c[nc].cmd = v[0] && v[1] && !strcmp(v[1], "-c") && v[2] && !v[3]
		            ? shell_eval(v, &ev) : NULL;
		free(v);
		if (c[nc].cmd && ev)
			c[nc].pid = tree[i], c[nc].u = -1, c[nc++].fit = 0;
		else
			free(c[nc].cmd);
	}
	for (i = 0; i < nc; i++)
		cm[i] = c[i].cmd;
	/* one window per distinct start, ascending: a call is kept before a
	** later window reads its result */
	for (tl = 0; ; )
	{
		for (j = -1, i = 0; i < nc; i++)
			if (c[i].t > tl && (j < 0 || c[i].t < c[j].t))
				j = i;
		if (j < 0)
			break;
		tx_monitors(tp, tl = c[j].t, mv, &nm, cm, nc, ov, "");
	}
	/* the subagents' calls (#759), for the starts of children no main
	** call fits, newest first as shells spend the budget; only its first
	** half (a window reads at most 4 MB), so foreground Bash calls
	** (children no call fits either) leave the shells' owners some */
	*dir = '\0';
	if (l > 6 && snprintf(dir, sizeof dir, "%.*s/subagents", (int)(l - 6),
	                      tp) >= (int)sizeof dir)
		*dir = '\0';
	for (tl = 0, i = 0; *dir && i < nc; i++)
	{
		for (k = 0; k < nm && !c[i].fit; k++)
			c[i].fit = mtu_fits(&mv[k], c[i].cmd, c[i].t);
		if (!c[i].fit && (!tl || c[i].t < tl))
			tl = c[i].t;	/* the oldest such start */
	}
	if (tl)
		nsv = sub_list(dir, sv, tl - 10);
	for (tl = 0; nsv > 0; )
	{
		for (j = -1, i = 0; i < nc; i++)
			if (!c[i].fit && (!tl || c[i].t < tl) &&
			    (j < 0 || c[i].t > c[j].t))
				j = i;
		if (j < 0)
			break;
		tl = c[j].t;
		for (k = 0; k < nsv && *sub_readp < SUB_BUDGET / 2; k++)
			if (sv[k].mt >= tl - 10 && snprintf(af, sizeof af,
			    "%s/agent-%s.jsonl", dir, sv[k].id) < (int)sizeof af)
			{
				r0 = tx_read;
				if (!sub_late(af, &sv[k], tl))
					tx_monitors(af, tl, mv, &nm, cm, nc, ov, sv[k].id);
				__atomic_fetch_add(sub_readp, tx_read - r0, __ATOMIC_RELAXED);
			}
	}
	for (i = 0; i < nc; i++)	/* a dropped call: no id guessed */
		for (j = 0; j < nc; j++)
			if (ov[j] && !strcmp(c[j].cmd, c[i].cmd))
				ov[i] = 1;
	/* the tool_uses each child fits: bit k for mv[k] */
	for (i = 0; i < nc; i++)
		for (c[i].e = 0, c[i].fit = 0, k = 0; k < nm; k++)
			if (mtu_fits(&mv[k], c[i].cmd, c[i].t))
				c[i].e |= 1ULL << k, c[i].fit++;
	for (i = 0; i < nc; i++)
	{
		unsigned long long all = 0;
		int cp[64], ncp = 0, uk[64], nu = 0;

		if (c[i].fit && ov[i])
			c[i].u = -2;
		if (!c[i].fit || c[i].u != -1)
			continue;
		/* its group: the children of the same command that fit any */
		for (j = i; j < nc; j++)
			if (c[j].fit && !strcmp(c[j].cmd, c[i].cmd))
			{
				for (q = ncp++; q > 0 && (c[cp[q - 1]].t > c[j].t ||
				     (c[cp[q - 1]].t == c[j].t && c[cp[q - 1]].pid > c[j].pid));
				     q--)
					cp[q] = cp[q - 1];
				cp[q] = j;
				all |= c[j].e;
			}
		for (k = 0; k < nm; k++)
			if (all >> k & 1)
			{
				for (q = nu++; q > 0 && mv[uk[q - 1]].tsu > mv[k].tsu; q--)
					uk[q] = uk[q - 1];
				uk[q] = k;
			}
		for (ok = nu == ncp, q = 0; ok && q < ncp; q++)
			ok = c[cp[q]].e >> uk[q] & 1;
		for (q = 0; q < ncp; q++)
		{
			j = cp[q];
			c[j].u = -2;	/* null */
			if (ok)
				c[j].u = uk[q];
			else if (c[j].fit == 1)
			{
				for (k = 0; !(c[j].e >> k & 1); k++)
					;
				for (w = 0; w < ncp && (w == q || !(c[cp[w]].e >> k & 1)); w++)
					;
				if (w == ncp)
					c[j].u = k;
			}
		}
	}
	/* the .output: <CLAUDE_CODE_TMPDIR or /tmp>/claude-<uid>/<the
	** transcript's project dir>/<sid>/tasks/<id>.output, as Claude Code
	** names it, when it exists */
	if (nc && proc_env_value(pid, "CLAUDE_CODE_TMPDIR", root, sizeof root))
		snprintf(root, sizeof root, "/tmp");
	for (se = tp ? strrchr(tp, '/') : NULL, sl = se; sl && sl > tp &&
	     sl[-1] != '/'; sl--)
		;
	for (i = 0; i < nc; i++)
	{
		if (c[i].u != -1 && *ns < 64)
		{
			memset(&x, 0, sizeof x);
			x.pid = c[i].pid;
			x.t = c[i].t;
			x.mon = 1;
			x.pgid = (long)getpgid((pid_t)x.pid);
			if (c[i].u >= 0)
			{
				snprintf(x.id, sizeof x.id, "%s", mv[c[i].u].task);
				snprintf(x.desc, sizeof x.desc, "%s", mv[c[i].u].desc);
				if (*mv[c[i].u].ag && *dir)
				{
					snprintf(x.agent, sizeof x.agent, "%s", mv[c[i].u].ag);
					(void)sub_meta(dir, x.agent, x.adesc, sizeof x.adesc,
					               NULL, NULL, NULL, NULL);
				}
				if (show && sl && snprintf(f, sizeof f, "%s/claude-%ld/%.*s/%s"
				    "/tasks/%s.output", root, (long)getuid(), (int)(se - sl),
				    sl, sid, x.id) < (int)sizeof f && realpath(f, rp))
					snprintf(x.out, sizeof x.out, "%s", rp);
			}
			if (show)
				cut_text(c[i].cmd, strlen(c[i].cmd), x.cmd, sizeof x.cmd);
			for (j = (*ns)++; j > 0 && (sh[j - 1].t < x.t ||
			     (sh[j - 1].t == x.t && sh[j - 1].pid < x.pid)); j--)
				sh[j] = sh[j - 1];
			sh[j] = x;
		}
		free(c[i].cmd);
	}
	for (k = 0; k < nm; k++)
		free(mv[k].cmd);
}

static int
claude_shells(long pid, const char *sid, const char *tp, struct shl *sh,
              int show)
{
	struct shl x;
	long tree[PROC_TREE_MAX], pp;
	char tail[128], path[PATH_MAX], **v;
	const char *b;
	int n = proc_tree(pid, tree, PROC_TREE_MAX), ns = 0, i, j;
	size_t tl = (size_t)snprintf(tail, sizeof tail, "/%s/tasks/", sid), pl;

	for (i = 1; i < n && ns < 64; i++)
	{
#ifdef __APPLE__
		struct vnode_fdinfowithpath vi;

		if (proc_pidfdinfo((int)tree[i], 1, PROC_PIDFDVNODEPATHINFO, &vi,
		                   sizeof vi) != (int)sizeof vi)
			continue;
		snprintf(path, sizeof path, "%s", vi.pvip.vip_path);
#else
		char fp[64];
		ssize_t r;

		snprintf(fp, sizeof fp, "/proc/%ld/fd/1", tree[i]);
		if ((r = readlink(fp, path, sizeof path - 1)) <= 0)
			continue;
		path[r] = '\0';
#endif
		pl = strlen(path);
		if (!(b = strrchr(path, '/')) || !*++b || pl < tl + 8 || strcmp(path + pl - 7, ".output") ||
		    (size_t)(b - path) < tl || memcmp(b - tl, tail, tl) ||
		    pl - (size_t)(b - path) - 7 < 1 ||
		    pl - (size_t)(b - path) - 7 >= sizeof x.id)
			continue;
		snprintf(x.id, sizeof x.id, "%.*s",
		         (int)(pl - (size_t)(b - path) - 7), b);
		/* the shell is the Claude's child: one running `cmd > f` has fd 1
		** on f for the while (dash moves it before the fork, bash for
		** `{ ...; } > f`), and only a child started before shows (#718) */
		x.pid = tree[i];
		for (j = 0; j < n && (pp = proc_ppid(x.pid)) > 1 && pp != pid; j++)
			x.pid = pp;
		for (j = 0; j < ns && strcmp(sh[j].id, x.id); j++)
			;
		if (j < ns || (x.t = proc_started(x.pid)) < 0)
			continue;	/* a shell's child, or gone */
		x.pgid = (long)getpgid((pid_t)x.pid);
		snprintf(x.out, sizeof x.out, "%s", path);
		x.cmd[0] = x.desc[0] = x.agent[0] = x.adesc[0] = '\0';
		x.mon = 0;
		if (show && (v = proc_argv(x.pid)))	/* the count needs no argv */
		{
			shell_command(v, x.cmd, sizeof x.cmd);
			free(v);
		}
		/* newest first; the same second, the higher pid */
		for (j = ns++; j > 0 && (sh[j - 1].t < x.t ||
		     (sh[j - 1].t == x.t && sh[j - 1].pid < x.pid)); j--)
			sh[j] = sh[j - 1];
		sh[j] = x;
	}
	mon_shells(pid, sid, tp, tree, n, sh, &ns, show);
	return ns;
}

/* show: also each owning agent's id into ag[0, *nag) (64 long, NULL
** none) for put_subagents' "background" (#758) */
static int
put_shells(long pid, const char *sid, const char *tp, int show,
           char (*ag)[64], int *nag)
{
	static struct shl sh[64];	/* 64 x PATH_MAX: off the stack */
	char agent[64], adesc[201], desc[201];
	struct sub sv[256];
	int own, nsv = -1, ns = claude_shells(pid, sid, tp, sh, show), i, j;
	time_t tmin = 0;

	for (i = 0; i < ns; i++)	/* newest first: the last Bash one is oldest */
		if (!sh[i].mon)
			tmin = sh[i].t;
	if (!show)	/* the picker's SHELLS count: the background ones (#557) */
	{
		/* a shell's background flag never changes: kept per id, oldest
		** out; an unknown owner is asked again after 10 s */
		static struct { char id[64]; time_t t, at; int own; } bc[128];
		static int bn, bnext;
		time_t now = time(NULL);
		int h;

		for (i = j = 0; tp && i < ns; i++)
		{
			if (sh[i].mon)	/* a monitor runs in the background */
			{
				j += *sh[i].id != '\0';
				continue;
			}
			for (h = 0; h < bn && (strcmp(bc[h].id, sh[i].id) ||
			     bc[h].t != sh[i].t); h++)
				;
			if (h == bn || (!bc[h].own && now - bc[h].at >= 10))
			{
				if (h == bn)
					h = bn < 128 ? bn++ : bnext++ % 128;
				snprintf(bc[h].id, sizeof bc[h].id, "%s", sh[i].id);
				bc[h].t = sh[i].t;
				bc[h].at = now;
				bc[h].own = shell_owner(tp, sh[i].id, sh[i].t, tmin,
				                        sv, &nsv, agent, adesc,
				                        sizeof adesc, desc, sizeof desc);
			}
			j += bc[h].own != 0;
		}
		return j;
	}
	fputs(",\"shells\":[", stdout);
	for (i = 0; i < ns; i++)
	{
		printf("%s{\"id\":", i ? "," : "");
		if (sh[i].mon && !*sh[i].id)
			fputs("null", stdout);
		else
			put_json_str(sh[i].id);
		printf(",\"pid\":%ld,\"started\":%ld,\"command\":", sh[i].pid,
		       (long)sh[i].t);
		put_json_str(sh[i].cmd);
		if (!sh[i].mon || *sh[i].out)
			fputs(",\"output\":", stdout), put_json_str(sh[i].out);
		printf(",\"pgid\":%ld", sh[i].pgid);
		if (sh[i].mon)
		{
			if (*sh[i].agent)	/* a subagent's (#759), as on a Bash shell */
			{
				fputs(",\"agent\":", stdout), put_json_str(sh[i].agent);
				if (ag && *nag < 64)
					snprintf(ag[(*nag)++], 64, "%s", sh[i].agent);
				if (*sh[i].adesc)
					fputs(",\"agent_description\":", stdout),
					put_json_str(sh[i].adesc);
			}
			if (*sh[i].desc)
				fputs(",\"description\":", stdout), put_json_str(sh[i].desc);
			fputs(",\"monitor\":true}", stdout);
			continue;
		}
		/* every key left out when unknown: no result line, no false */
		if (tp && (own = shell_owner(tp, sh[i].id, sh[i].t, tmin, sv, &nsv,
		    agent, adesc, sizeof adesc, desc, sizeof desc)))
		{
			if (own < 3)
				fputs(",\"agent\":", stdout);
			if (own == 1)
				fputs("null", stdout);
			else if (own == 2)
				put_json_str(agent);
			if (own == 2 && ag && *nag < 64)
				snprintf(ag[(*nag)++], 64, "%s", agent);
			if (own == 2 && *adesc)
				fputs(",\"agent_description\":", stdout),
				put_json_str(adesc);
			if (*desc)
				fputs(",\"description\":", stdout), put_json_str(desc);
			fputs(",\"background\":true", stdout);
		}
		putchar('}');
	}
	putchar(']');
	return ns;
}

#ifdef HAVE_LIBGHOSTTY_VT
/* #889: does agent id own a live shell of the Claude at pid, as put_shells
** finds the owners for --ls-json's "background"? Nothing printed. */
static int
shell_agent(long pid, const char *sid, const char *tp, const char *id)
{
	static struct shl sh[64];
	char agent[64], adesc[201], desc[201];
	struct sub sv[256];
	int nsv = -1, ns = claude_shells(pid, sid, tp, sh, 1), i;
	time_t tmin = 0;

	for (i = 0; i < ns; i++)	/* newest first: the last Bash one is oldest */
		if (!sh[i].mon)
			tmin = sh[i].t;
	for (i = 0; i < ns; i++)
		if (sh[i].mon ? !strcmp(sh[i].agent, id) : tp && shell_owner(tp,
		    sh[i].id, sh[i].t, tmin, sv, &nsv, agent, adesc, sizeof adesc,
		    desc, sizeof desc) == 2 && !strcmp(agent, id))
			return 1;
	return 0;
}
#endif

/* --- "subagents" (#712) ------------------------------------------------
** The ended state of subagent `id` (toolUseId tu) last written at mt, from
** the main transcript window b[0, n) read at file offset `at`: 1 done, 2
** failed, 0 none yet (*end its line's timestamp). The first complete line
** stamped since mt - 10 s that is either its Agent call's tool_result (a
** background agent's "async_launched" one is its launch, not its end;
** "is_error":true in that result block fails it) or a <task-notification> naming it as
** <task-id> (<status>completed</status> done, any other status failed). */
static int
sub_state(char *b, ssize_t n, off_t at, const char *id, const char *tu,
          time_t mt, long *end)
{
	char nd[2][200], *m, *ls, *le, *x, *y;
	struct json_parser p;
	size_t nl[2];
	long ts;
	int k, i, r = 0;
	char *best = NULL;

	nl[0] = (size_t)snprintf(nd[0], sizeof nd[0], "\"tool_use_id\":\"%s\"", tu);
	nl[1] = (size_t)snprintf(nd[1], sizeof nd[1], "<task-id>%s</task-id>", id);
	for (k = 0; k < 2; k++)
		for (m = b; nl[k] < sizeof nd[k] &&
		     (m = mem_find(m, best ? best : b + n, nd[k], nl[k])); m++)
		{
			for (ls = m; ls > b && ls[-1] != '\n'; ls--)
				;
			if (!(le = memchr(m, '\n', (size_t)(b + n - m))))
				break;	/* not read whole, or still being written */
			if ((ls == b && at > 0) ||
			    !(x = mem_find(ls, le, "\"timestamp\":\"", 13)) ||
			    (ts = iso_epoch(x + 13)) < (long)mt - 10)
				continue;
			if (k == 0)
			{
				if (mem_find(ls, le, "\"async_launched\"", 16))
					continue;
				/* its own result block's is_error: Claude Code writes it
				** before or after tool_use_id */
				i = content_with(&p, ls, le, "tool_use_id", tu);
				r = i < 0 ? 0 : jtrue(&p, jfield(&p, i, "is_error")) ? 2 : 1;
				dch_json_free(&p);
				if (!r)
					continue;	/* the id outside a result block */
			}
			else
			{
				if (!(x = mem_find(m, le, "<status>", 8)) ||
				    ((y = mem_find(m, le, "</task-notification>", 20)) &&
				     y < x))
					continue;
				r = strncmp(x + 8, "completed<", 10) ? 2 : 1;
			}
			best = m;
			*end = ts;
			break;
		}
	return best ? r : 0;
}

/* How the Agent call tu was launched, from b[0, n) (#792): 1 backgrounded
** (its tool_use block's input "run_in_background":true, or a line whose
** only tool_result is for tu saying "toolUseResult":{"status":
** "async_launched"}), 0 a blocking call (its tool_use block with neither),
** -1 unknown (no whole line in b holding either: one cut by the read is no
** fact, NIT-XI53). --ls-json's "run_in_background" and --view-agent's
** foreground refusal both read it, through sub_collect. */
static int
sub_launch(char *b, ssize_t n, const char *tu)
{
	char nd[160], v[32], *m, *ls, *le;
	struct json_parser p;
	size_t nl;
	int r = -1, k, i, a, c;

	for (k = 0; k < 2 && r < 1; k++)
	{
		nl = (size_t)(k ? snprintf(nd, sizeof nd, "\"id\":\"%s\"", tu)
		                : snprintf(nd, sizeof nd, "\"tool_use_id\":\"%s\"",
		                           tu));
		for (m = b; nl < sizeof nd && r < 1 &&
		     (m = mem_find(m, b + n, nd, nl)); m++)
		{
			for (ls = m; ls > b && ls[-1] != '\n'; ls--)
				;
			if (!(le = memchr(m, '\n', (size_t)(b + n - m))))
				break;	/* its end past the read */
			i = content_with(&p, ls, le, k ? "id" : "tool_use_id", tu);
			if (i >= 0 && k)
				r = jtrue(&p, jfield(&p, jfield(&p, i, "input"),
				                     "run_in_background"));
			else if (i >= 0)
			{
				a = jfield(&p, jfield(&p, 0, "message"), "content");
				for (c = 0, i = a + 1; i < p.tok[a].next;
				     i = p.tok[i].next)
					c += dch_json_decode(&p, jfield(&p, i, "type"), v,
					                     sizeof v) == 0 &&
					     !strcmp(v, "tool_result");
				if (c == 1 &&
				    dch_json_decode(&p, jfield(&p, jfield(&p, 0,
				                    "toolUseResult"), "status"), v,
				                    sizeof v) == 0 &&
				    !strcmp(v, "async_launched"))
					r = 1;
			}
			dch_json_free(&p);
			m = le;
		}
	}
	return r;
}

/* Whether listed agent type t (ASCII case ignored: the screen is folded)
** is panel row word w[wl]. */
static int
sub_type_is(const char *t, const char *w, size_t wl)
{
	return wl && strlen(t) == wl && !strncasecmp(t, w, wl);
}

/* Each listed agent's row (a[].row, -1 none) on the agent panel (det_panel,
** the last detect_agents read): the panel lists agents in launch order as
** "<agentType>  <activity>", the description never, and can keep one that
** just ended. ord[0, no) indexes a[] by start (key, ms) ascending. The running
** ones, if exactly the panel's types in order; else the one offset where
** the panel is a contiguous run of all listed ones, type by type, holding
** every running one; else (none, two, no panel, a cut one) every row -1. */
struct sag { char id[64], type[64], tu[128], desc[201];
             long started, end; long long key; time_t mt, fin;
             int stop, state, row, bg, rb, di; };
/* running, or ended but owning a live shell ("background", #758) */
#define SAG_LIVE(s) (!(s)->state || (s)->bg)
/* the stored desc was cut at its cap, so it matches only as a prefix */
#define SAG_CUT(s) ((s) && strlen(s) + 4 >= sizeof ((struct sag *)0)->desc)

static void
sub_rows(struct sag *a, const int *ord, int no)
{
	enum { PMAX = 256 };
	const char *w[PMAX], *r, *nx;
	size_t wl[PMAX];
	int m = 0, i, k, o, nr = 0, hit = -1, good;

	for (i = 0; i < no; i++)
		a[ord[i]].row = -1, nr += SAG_LIVE(&a[ord[i]]);
	if (det_cut)
		return;
	for (r = det_panel; *r && (nx = strchr(r, '\n')); r = nx + 1)
	{
		if (m == PMAX)
			return;	/* a panel this long: no alignment is sure */
		w[m] = r;
		wl[m++] = strcspn(r, " \n");
	}
	if (!m)
		return;
	if (nr == m)	/* the running ones alone */
	{
		for (good = 1, i = k = 0; good && i < no; i++)
			if (SAG_LIVE(&a[ord[i]]))
				good = k < m && sub_type_is(a[ord[i]].type, w[k],
				                            wl[k]), k++;
		if (good)
		{
			for (i = k = 0; i < no; i++)
				if (SAG_LIVE(&a[ord[i]]))
					a[ord[i]].row = k++;
			return;
		}
	}
	for (o = 0; o + m <= no; o++)
	{
		for (good = 1, i = 0; good && i < no; i++)
			good = i >= o && i < o + m
			       ? sub_type_is(a[ord[i]].type, w[i - o], wl[i - o])
			       : !SAG_LIVE(&a[ord[i]]);
		if (good && hit >= 0)
			return;	/* two offsets fit: don't guess */
		if (good)
			hit = o;
	}
	for (k = 0; hit >= 0 && k < m; k++)
		a[ord[hit + k]].row = k;
}

/* ,"subagents" (#712): the Claude's subagents whose transcript is `tp`
** (NULL none), newest first: every running one and those ended in the
** last SUB_WIN s, at most 64. From <tp less .jsonl>/subagents/: each
** agent-<id>.meta.json (agentType, description, toolUseId; an agent with
** no readable meta or toolUseId is left out) and agent-<id>.jsonl (its
** first line's timestamp starts it), its end from one window of the main
** transcript (sub_state), else from a second look at its last write when
** that is before the window, or its meta's "finished":true. Every agent
** file is stat'ed (700+ per session), the meta read only of those written
** in the last SUB_MAX_RUN s. shortcut: a running agent silent that long is
** missed; widen SUB_MAX_RUN if day-long silent agents ever matter. An agent with no end
** last written before its Claude started (cstart, -1 unknown) is a dead
** Claude's leftover: not listed. An ended agent named in ag[0, nag) (the
** owners of the row's live shells) is "background" (bg), read and listed
** whatever its age (#758). A listed one's launch (rb, sub_launch, #792)
** is read from that window, else, running and launched before it, from one
** LOOK read at its start. An end a second look found is final while
** the agent file keeps its mtime and size: it is kept with the file's
** name in .subdirs3 (sd_fput) and not looked for again (#909: two dead
** agents cost 7.6 MB per call on a 1.5 GB transcript). sub_collect fills
** a[] and ord[] (both
** SUB_CAND long) and returns how many are listed; put_subagents prints. */
#define SUB_CAND 128
static int
sub_collect(const char *tp, time_t cstart, struct sag *a, int *ord,
            char (*ag)[64], int nag)
{
	enum { SUB_WIN = 600, SUB_MAX_RUN = 86400, CAND = SUB_CAND,
	       FWD = 4 << 20, BACK2 = 1 << 20, BUDGET = 16 << 20,
	       CAP = FWD + BACK2 / 2, LOOK = 256 << 10 };
	char dir[PATH_MAX], f[PATH_MAX + 100], *b = NULL, *b2 = NULL;
	struct stat st;
	struct sdir *d = NULL;
	time_t now = time(NULL), tmin = now;
	size_t l = tp ? strlen(tp) : 0, r0 = tx_read;
	ssize_t n = 0;
	off_t at = 0, w0 = 0;
	ssize_t n2 = 0;
	int na = 0, no = 0, i, j, v, fd, vis[SUB_CAND], di;

	if (l > 6 && snprintf(dir, sizeof dir, "%.*s/subagents", (int)(l - 6),
	                      tp) < (int)sizeof dir && (d = sd_scan(dir)))
	{
		for (di = 0; na < CAND && di < d->n; di++)
		{
			struct sag *s = &a[na];
			struct sfile *sf = &d->f[di];
			int k;

			if (!sf->reg)
				continue;
			memcpy(s->id, sf->id, sizeof s->id);
			s->di = di;
			for (k = 0; k < nag && strcmp(ag[k], s->id); k++)
				;
			s->bg = k < nag;	/* owns a live shell: read whatever its age */
			/* a cold one (SD_COLD) finished over SUB_WIN + 60 s ago */
			if (!s->bg && (sf->mt < now - SUB_MAX_RUN || sf->cold))
				continue;
			/* finished well before the window: its end line can't be in it
			** (one-minute slack for the end line written after the meta) */
			if (sub_meta(dir, s->id, s->desc, sizeof s->desc, s->type,
			             s->tu, &s->fin, &s->stop) < 0 || !*s->tu ||
			    (!s->bg && s->fin && s->fin < now - SUB_WIN - 60))
				continue;
			s->mt = sf->mt;
			s->started = -1;
			iso_ms = 0;
			snprintf(f, sizeof f, "%s/agent-%s.jsonl", dir, s->id);
			if (tx_read - r0 < BUDGET &&
			    (fd = open(f, O_RDONLY | O_CLOEXEC | O_NONBLOCK)) >= 0)
			{
				s->started = line_ts(fd, 0);
				close(fd);
			}
#ifdef __APPLE__
			if (s->started < 0 && sf->bt > 0)
				s->started = (long)sf->bt;
#endif
			if (s->started < 0)
				s->started = (long)sf->mt;
			s->key = (long long)s->started * 1000 + iso_ms;
			if (s->mt < tmin)
				tmin = s->mt;
			na++;
		}
	}
	/* one window for all: from the oldest's last write, or SUB_WIN (and a
	** minute) ago if later, as an earlier end is dropped anyway; at most
	** the last FWD bytes (a busy session writes ~1 MB in 10 min) */
	if (tmin < now - SUB_WIN - 60)
		tmin = now - SUB_WIN - 60;
	fd = na ? open(tp, O_RDONLY | O_CLOEXEC | O_NONBLOCK) : -1;
	if (fd >= 0 && !fstat(fd, &st) && S_ISREG(st.st_mode) &&
	    (b = malloc(FWD + 1)))
	{
		at = ts_seek(fd, st.st_size, tmin);
		if (st.st_size - at > FWD)
			at = st.st_size - FWD;
		if ((n = pread(fd, b, FWD, at)) < 0)
			n = 0;
		tx_read += (size_t)n;
		b[n] = '\0';
	}
	/* the newest last write first: past BUDGET the second look below
	** goes to those most likely still listed */
	for (i = 0; i < na; i++)
	{
		for (j = i; j > 0 && a[vis[j - 1]].mt < a[i].mt; j--)
			vis[j] = vis[j - 1];
		vis[j] = i;
	}
	for (v = 0; v < na; v++)
	{
		off_t at2, e2;

		i = vis[v];
		struct sfile *x = &d->f[a[i].di];

		a[i].state = b ? sub_state(b, n, at, a[i].id, a[i].tu, a[i].mt,
		                           &a[i].end) : 0;
		if (!a[i].state && x->est && x->emt == x->mt && x->esz == x->sz)
			a[i].state = x->est, a[i].end = x->end;	/* found before */
		/* no end in the window, which starts after its last write: its
		** end line lands within seconds of that write, so look there too
		** (#748: a 10 h old agent stayed "running" for a day). b2 keeps
		** [w0, w0 + n2) of the file for the next, older, agents: it starts
		** BACK2 / 2 before the line before mt - 10 s (at2), grown back to
		** there when that costs at most BACK2 (a busy stretch holds
		** several agents), else read anew; then forward in BACK2 steps
		** until the end line, or to e2: 256 KB past the line before
		** mt + 10 s, at least BACK2 past at2 (an end at mt + 15 s, XI29),
		** at most FWD. So a look costs about the bytes from at2 to the
		** end line, not the traffic after it (#753); a read starts under
		** BUDGET, so it ends at most BACK2 past it. */
		if (!a[i].state && !a[i].fin && b && tx_read - r0 < BUDGET &&
		    (at2 = ts_seek(fd, st.st_size, a[i].mt)) < at &&
		    (b2 || (b2 = malloc(CAP + 1))))
		{
			off_t lo = at2 > BACK2 / 2 ? at2 - BACK2 / 2 : 0, sh = w0 - lo;
			ssize_t k, keep;

			e2 = ts_seek(fd, st.st_size, a[i].mt + 20) + BACK2 / 4;
			if (e2 < at2 + BACK2)
				e2 = at2 + BACK2;
			if (e2 > at2 + FWD)
				e2 = at2 + FWD;
			if (e2 > st.st_size)
				e2 = st.st_size;
			if (n2 > 0 && at2 < w0 && sh <= BACK2)
			{
				keep = n2 < CAP - sh ? n2 : CAP - (ssize_t)sh;
				memmove(b2 + sh, b2, (size_t)keep);
				k = pread(fd, b2, (size_t)sh, lo);
				tx_read += k > 0 ? (size_t)k : 0;
				n2 = k == sh ? sh + keep : 0;
				w0 = lo;
				b2[n2] = '\0';
			}
			else if (at2 < w0 || at2 >= w0 + n2)
				w0 = lo, n2 = 0;
			if (n2 > 0)
				a[i].state = sub_state(b2, n2, w0, a[i].id, a[i].tu,
				                       a[i].mt, &a[i].end);
			while (!a[i].state && w0 + n2 < e2 && n2 < CAP &&
			       tx_read - r0 < BUDGET)
			{
				k = e2 - w0 - n2;
				if (k > BACK2)
					k = BACK2;
				if (k > CAP - n2)
					k = CAP - n2;
				if ((k = pread(fd, b2 + n2, (size_t)k, w0 + n2)) <= 0)
					break;
				n2 += k;
				tx_read += (size_t)k;
				b2[n2] = '\0';
				if (w0 + n2 > at2)
					a[i].state = sub_state(b2, n2, w0, a[i].id, a[i].tu,
					                       a[i].mt, &a[i].end);
			}
			/* kept for the next call: rs sends the dir from a forked
			** row, ld 2 has sd_save write it */
			if (a[i].state)
				x->est = a[i].state, x->end = a[i].end, x->emt = x->mt,
				x->esz = x->sz, d->rs = 1, d->ld = d->ld ? 2 : 0;
		}
		if (!a[i].state && a[i].fin)	/* finished, no end line seen */
			a[i].state = a[i].stop ? 2 : 1, a[i].end = (long)a[i].fin;
		a[i].bg = a[i].bg && a[i].state;
		if (!a[i].bg && (a[i].state ? a[i].end < (long)(now - SUB_WIN)
		                            : cstart > 0 && a[i].mt < cstart))
			continue;
		/* its launch (#792): in the window, else, for a running one
		** launched before it, one LOOK-byte read from a line before its
		** start (its tool_use and launch result land within ms of it) */
		a[i].rb = b ? sub_launch(b, n, a[i].tu) : -1;
		if (a[i].rb < 0 && b && !a[i].state && tx_read - r0 < BUDGET &&
		    (b2 || (b2 = malloc(CAP + 1))) &&
		    (at2 = ts_seek(fd, st.st_size, (time_t)a[i].started)) < at)
		{
			ssize_t k = pread(fd, b2, LOOK, at2);

			n2 = 0;	/* b2 no longer holds [w0, w0 + n2) */
			if (k > 0)
			{
				tx_read += (size_t)k;
				b2[k] = '\0';
				a[i].rb = sub_launch(b2, k, a[i].tu);
			}
		}
		for (j = no++; j > 0 && a[ord[j - 1]].key > a[i].key; j--)
			ord[j] = ord[j - 1];
		ord[j] = i;
	}
	if (fd >= 0)
		close(fd);
	free(b);
	free(b2);
	return no;
}

#ifdef HAVE_LIBGHOSTTY_VT
static int va_title(const char *det, const char *d, int cut);
#endif

/* #796: is the composer rule's label lab (folded) description d? d whole
** or cut as va_title reads a pane title, from the label's start or after a
** two-blank gap (a mode tag before it). dch-lite reads no screen: never. */
static int
sub_view_is(const char *lab, const char *d)
{
#ifndef HAVE_LIBGHOSTTY_VT
	(void)lab, (void)d;
	return 0;
#else
	char low[sizeof ((struct sag *)0)->desc];
	size_t k;

	for (k = 0; d[k] && k + 1 < sizeof low; k++)
		low[k] = d[k] >= 'A' && d[k] <= 'Z' ? d[k] + 32 : d[k];
	low[k] = '\0';
	if (!*low)
		return 0;
	for (; lab; lab = (lab = strstr(lab, "  ")) ? lab + 2 : NULL)
		if (va_title(lab, low, SAG_CUT(d)))
			return 1;
	return 0;
#endif
}

/* --ls-json's "viewing" (#796), set by put_subagents: "" none */
static char ls_viewing[64];

/* #797: is the rule's label lab (folded) the session's own title t (its
** record's "name", derived ones too)? Claude Code draws it there on main, so
** the rule is bare only untitled. t whole, from the label's start or after a
** two-blank gap; #803: or cut, a stem of t then "…" (a title wider than the
** rule). */
static int
view_is_title(const char *lab, const char *t)
{
	size_t n;

	if (!t || !*t)
		return 0;
	for (; lab; lab = (lab = strstr(lab, "  ")) ? lab + 2 : NULL)
		if (!strcasecmp(lab, t) ||
		    ((n = strlen(lab)) > 3 &&
		     !strcmp(lab + n - 3, "\xe2\x80\xa6") &&
		     n - 3 < strlen(t) && !strncasecmp(lab, t, n - 3)))
			return 1;
	return 0;
}

/* returns how many it listed are running or "background" (#768) */
static int
put_subagents(const char *tp, time_t cstart, char (*ag)[64], int nag,
              const char *title)
{
	static struct sag a[SUB_CAND];
	int ord[SUB_CAND], no, i, j, live = 0;

	fputs(",\"subagents\":[", stdout);
	no = sub_collect(tp, cstart, a, ord, ag, nag);
	sub_rows(a, ord, no);
	for (i = 0; i < no; i++)	/* one type twice in one start ms: no order */
		for (j = 0; j < no; j++)
			if (j != i && a[ord[i]].key == a[ord[j]].key &&
			    !strcasecmp(a[ord[i]].type, a[ord[j]].type))
				a[ord[i]].row = -1;
	for (i = no - 1; i >= 0 && i >= no - 64; i--)	/* newest first */
	{
		struct sag *s = &a[ord[i]];

		live += SAG_LIVE(s);
		printf("%s{\"id\":", i < no - 1 ? "," : "");
		put_json_str(s->id);
		fputs(",\"type\":", stdout);
		put_json_str(s->type);
		fputs(",\"description\":", stdout);
		put_json_str(s->desc);
		printf(",\"started\":%ld,\"state\":\"%s\"", s->started,
		       s->bg ? "background" : s->state == 2 ? "failed"
		       : s->state ? "done" : "running");
		if (s->state)
			printf(",\"ended\":%ld", s->end);
		if (s->rb >= 0)	/* #792: none when its launch is unknown */
			printf(",\"run_in_background\":%s", s->rb ? "true" : "false");
		fputs(",\"row\":", stdout);
		if (s->row >= 0)
			printf("%d}", s->row);
		else
			fputs("null}", stdout);
	}
	putchar(']');
	/* #796: main on a bare rule; a label, the one listed agent it names */
	ls_viewing[0] = '\0';
	if (det_view == 0)
		strcpy(ls_viewing, "main");
	for (i = j = 0; det_view == 1 && i < no; i++)
		if (sub_view_is(det_vlab, a[ord[i]].desc) && j++ == 0)
			snprintf(ls_viewing, sizeof ls_viewing, "%s", a[ord[i]].id);
	if (j > 1)
		ls_viewing[0] = '\0';	/* two agents fit: don't guess */
	else if (!j && det_view == 1 && view_is_title(det_vlab, title))
		strcpy(ls_viewing, "main");	/* #797: the title, no agent */
	return live;
}

/* --ls-json's "shells" and "subagents" of Claude c: the live subagents */
static int
ls_subs(const struct crec *c, const char *tp)
{
	char ag[64][64];
	int nag = 0;

	(void)put_shells(c->pid, c->sid, tp, 1, ag, &nag);
	return put_subagents(tp, proc_started(c->pid), ag, nag, c->name);
}

/* --json (--stop, --restart, --revive): {"name","phase"} as a session
** reaches each step. */
static void
json_phase(const char *name, const char *phase, int json)
{
	if (!json)
		return;
	fputs("{\"name\":", stdout);
	put_json_str(name);
	printf(",\"phase\":\"%s\"}\n", phase);
	fflush(stdout);
}

/* #922: the effort the transcript tp last ran at: "effort" of its newest
** assistant entry that is no sidechain's and no <synthetic> one, in out;
** *at its time, -1 unknown. 0, or -1 when that entry has none that is
** [a-z]{1,16}, or there is no such entry in the last 64 MB. */
static int
transcript_effort(const char *tp, char out[17], long *at)
{
	enum { FIRST = 1 << 20, MOST = 64 << 20 };
	struct json_parser p;
	struct stat st;
	char *b, *ls, *le, m[32];
	size_t want;
	ssize_t n;
	int fd, i, r = 1;	/* 1: no such entry yet */

	if ((fd = open(tp, O_RDONLY | O_CLOEXEC | O_NONBLOCK)) < 0)
		return -1;
	if (fstat(fd, &st) || !S_ISREG(st.st_mode))
		st.st_size = 0;
	/* a bigger window only when a long last line hides the entry */
	for (want = FIRST; r == 1 && st.st_size > 0; want *= 4)
	{
		off_t lo = st.st_size > (off_t)want ? st.st_size - (off_t)want : 0;

		if (!(b = malloc((size_t)(st.st_size - lo) + 1)))
			break;
		n = pread(fd, b, (size_t)(st.st_size - lo), lo);
		for (le = b + (n > 0 ? n : 0); r == 1 && le > b;
		     le = ls > b ? ls - 1 : b)
		{
			for (ls = le; ls > b && ls[-1] != '\n'; ls--)
				;
			if (ls == b && lo > 0)
				break;	/* cut by the window */
			if (!mem_find(ls, le, "\"assistant\"", 11))
				continue;
			*le = '\0';
			if (dch_json_parse(&p, ls) == 0 &&
			    dch_json_decode(&p, jfield(&p, 0, "type"), m,
			                    sizeof m) == 0 && !strcmp(m, "assistant") &&
			    !jtrue(&p, jfield(&p, 0, "isSidechain")) &&
			    (dch_json_decode(&p, jfield(&p, jfield(&p, 0, "message"),
			                                "model"), m, sizeof m) != 0 ||
			     strcmp(m, "<synthetic>")))
			{
				r = dch_json_decode(&p, jfield(&p, 0, "effort"), out, 17);
				for (i = 0; !r && out[i]; i++)
					if (out[i] < 'a' || out[i] > 'z')
						r = -1;
				if (!r && !i)
					r = -1;
				*at = dch_json_decode(&p, jfield(&p, 0, "timestamp"), m,
				                      sizeof m) == 0 ? iso_epoch(m) : -1;
			}
			dch_json_free(&p);
		}
		free(b);
		if (!lo || want >= MOST)
			break;
	}
	close(fd);
	return r ? -1 : 0;
}

/* #922: the --effort to relaunch conversation sid with: the one given, else
** the one it last ran at, in out; NULL leaves the command v[0..argc) as it
** is. rec: a session record's path in its config dir (claude_transcript).
** since: when its Claude started: an --effort the command has is newer than
** a turn from before that, so it stays (one given to a relaunch that then
** ran no turn). */
static char *
relaunch_effort(const char *rec, const char *sid, char **v, int argc,
                long since, char out[17])
{
	struct crec c;
	char tp[2000];
	int tok = dch_claude_tok(v, argc), k;
	const char *own = NULL;
	long at;

	if (cl_effort)
		return cl_effort;
	if ((k = dch_claude_opt(v, argc, tok < argc ? tok + 1 : 1,
	                        "--effort")) >= 0)
		own = v[k][8] ? v[k] + 9 : k + 1 < argc ? v[k + 1] : "";
	/* a mode at any level, and the transcript has only the level */
	if (own && strcmp(own, "ultracode") == 0)
		return NULL;
	memset(&c, 0, sizeof c);
	if ((size_t)snprintf(c.rec, sizeof c.rec, "%s", rec) >= sizeof c.rec)
		return NULL;
	snprintf(c.sid, sizeof c.sid, "%s", sid);
	if (claude_transcript(&c, tp, sizeof tp) != 0 ||
	    transcript_effort(tp, out, &at) != 0 ||
	    (own && at >= 0 && at < since))
		return NULL;
	return out;
}

/* #696: --revive's and --restart --include-agents' --codex-drop-provider
** and --codex-config K=V words, for a Codex's resume argv only. */
static int cx_drop, cx_ncfg;
static char *cx_cfg[16];

/* #701: the codex words, a usage error (exit 2) in --say/--stop/--forget. */
static int
cx_word_refused(const char *a)
{
	if (strcmp(a, "--codex-config") && strcmp(a, "--codex-drop-provider"))
		return 0;
	fprintf(stderr, "dch: --codex-drop-provider and --codex-config only "
	        "work with --revive and --restart --include-agents\n");
	return 1;
}

/* --json's "codex_ignored": the codex options a session that is not a
** Codex left unused (#696), only when some were given. */
static void
cx_ignored_json(const char *ag)
{
	if ((cx_drop || cx_ncfg) && !(ag && strcmp(ag, "codex") == 0))
		printf(",\"codex_ignored\":%d", cx_drop + cx_ncfg);
}

/* --json's result object; xk/xv (when xk) one more string field after
** "name": --revive's "as", the master pass's "phase":"master". Left open
** for a caller that appends keys (--revive's "running"). */
/* #823: the launch's memory_dir_command warning for the line being written */
static const char *json_mwarn;

static void
json_final_open(const char *name, const char *xk, const char *xv,
                const char *res, const char *code, const char *detail,
                const char *sid)
{
	fputs("{\"name\":", stdout);
	put_json_str(name);
	if (xk)
	{
		printf(",\"%s\":", xk);
		put_json_str(xv);
	}
	printf(",\"result\":\"%s\",\"reason\":\"%s\",\"detail\":", res, code);
	put_json_str(detail);
	fputs(",\"session_id\":", stdout);
	put_json_str(sid);
	if (json_mwarn && *json_mwarn)	/* #823 */
	{
		fputs(",\"memory_warn\":", stdout);
		put_json_str(json_mwarn);
	}
}

static void
json_final(const char *name, const char *xk, const char *xv,
           const char *res, const char *code, const char *detail,
           const char *sid)
{
	json_final_open(name, xk, xv, res, code, detail, sid);
	fputs("}\n", stdout);
	fflush(stdout);
}

/* A --stop that ended `name` and found no record of it (DCH_NO_HISTORY,
** a failed write) promises no --revive: its ok line says so instead (L1,
** #067). 1 when it printed that line. */
/* The agent word in --stop's lines: "codex" while ag_say reports one. */
static const char *stop_who = "claude";
/* --json's "agent" on the --stop/--restart lines: "codex", "claude", or
** NULL (no agent known yet or none) */
static const char *stop_ag = NULL;

static void
stop_json(const char *name, const char *res, const char *code,
          const char *detail, const char *sid)
{
	json_final_open(name, NULL, NULL, res, code, detail, sid);
	cx_ignored_json(stop_ag);
	if (stop_ag)
		printf(",\"agent\":\"%s\"}\n", stop_ag);
	else
		fputs(",\"agent\":null}\n", stdout);
	fflush(stdout);
}

static int
stop_ok_norec(const char *name, const char *sid, int json)
{
	char dir[1024], p[1400], cb[256], d[600];
	struct stat st;

	if (dch_history_dir(dir, sizeof dir, sock_dir, 0) == 0 &&
	    snprintf(p, sizeof p, "%s/%s.json", dir,
	             canon_name(name, cb, sizeof cb)) < (int)sizeof p &&
	    lstat(p, &st) == 0)
		return 0;
	snprintf(d, sizeof d, "no session record kept, so dch --revive cannot "
	         "bring it back%s%s%s%s", *sid ? "; resume by hand: " : "",
	         *sid ? stop_who : "", !*sid ? "" : strcmp(stop_who, "codex") == 0
	         ? " resume " : " --resume ", sid);
	if (json)
		stop_json(name, "ok", "", d, sid);
	else
		printf("%s: stopped (%s)\n", name, d);
	fflush(stdout);
	return 1;
}

/* The one result line per session; res ok|skipped|failed|interrupted.
** Other than ok the text is `<name>: <res> — <detail>`, --restart's too. */
static void
stop_print(const char *name, const char *res, const char *code,
           const char *detail, const char *aname, const char *sid, int json)
{
	char hint[700];

	/* #162: no session takes a name starting with '-', not even back */
	if (name[0] == '-')
		snprintf(hint, sizeof hint, "a name starting with '-' is not "
		         "revived");
	else
		snprintf(hint, sizeof hint, "revive with dch --revive %s", name);
	if (json)
		stop_json(name, res, code, detail, sid);
	else if (strcmp(res, "ok") != 0)
		/* the id, once known, on every line: it may be all that is left */
		printf("%s: %s — %s%s%s%s%s%s\n", name, res, detail,
		       *sid && !strstr(detail, sid) ? " (" : "",
		       *sid && !strstr(detail, sid) ? stop_who : "",
		       *sid && !strstr(detail, sid) ? " " : "",
		       *sid && !strstr(detail, sid) ? sid : "",
		       *sid && !strstr(detail, sid) ? ")" : "");
	else
		printf("%s: stopped (%s%s%s%s%s%s%s)%s%s\n",
		       name, *sid ? stop_who : "", *sid ? " " : "", aname, *sid && *aname ? " " : "",
		       sid, *sid ? "; " : "", hint, *detail ? " " : "", detail);
	fflush(stdout);
}

/* <path>.stopped: the agent object (ag), or empty; ag NULL and drop =
** remove it. From the moment it is there the master's record keeps that
** agent. 0, or -1. */
static int
stop_mark(const char *path, const struct dch_agent *ag, int drop)
{
	char mk[1200], tmp[1300];
	FILE *f = NULL;
	int fd, ok;

	snprintf(mk, sizeof mk, "%s.stopped", path);
	if (drop)
		return unlink(mk);
	snprintf(tmp, sizeof tmp, "%s.%d", mk, (int)getpid());
	fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600);
	if (fd >= 0 && !(f = fdopen(fd, "w")))
		close(fd);
	ok = f != NULL;
	if (f && ag)
		dch_agent_json(f, ag);
	if (f && fclose(f) != 0)
		ok = 0;
	if (!ok || rename(tmp, mk) != 0)
	{
		unlink(tmp);
		return -1;
	}
	return 0;
}

/* Mark the session stopped (stop_mark), end it and wait for its master
** (mpid) to write the record. NULL, or why it did not end. */
static const char *
stop_end(const char *name, const char *path, long mpid,
         const struct dch_agent *ag)
{
	long long end;

	if (stop_mark(path, ag, 0) < 0)
	{
		stop_mark(path, NULL, 1);
		return "could not write its .stopped marker";
	}
	if (end_session(name, ".stopped") != 0)
	{
		stop_mark(path, NULL, 1);
		return "the session went away";
	}
	/* ponytail: 10 s for the master's exit, so the record is final when
	** we say stopped; a --revive right after reads "stopped". */
	for (end = wall_ms() + 10000; mpid > 1 && kill((pid_t)mpid, 0) == 0;
	     poll(NULL, 0, 50))
		if (wall_ms() >= end)
			return "its master did not exit within 10s";
	return NULL;
}

/* A process's cwd (the agent verbs, and --xray's live-shell label) */
static int
proc_cwd(long pid, char *out, size_t outsz)
{
#ifdef __APPLE__
	struct proc_vnodepathinfo vi;

	if (proc_pidinfo((int)pid, PROC_PIDVNODEPATHINFO, 0, &vi, sizeof vi)
	    != (int)sizeof vi)
		return -1;
	snprintf(out, outsz, "%s", vi.pvi_cdir.vip_path);
#else
	char p[64];
	ssize_t n;

	snprintf(p, sizeof p, "/proc/%ld/cwd", pid);
	n = readlink(p, out, outsz - 1);
	if (n <= 0)
		return -1;
	out[n] = '\0';
#endif
	return 0;
}

/* --say, --run and --revive under SIGINT, SIGTERM or SIGHUP (#126): the
** first one stops the verb at its next safe point. Nothing more is typed,
** text already typed is taken back out of the composer (never an Enter),
** and the verb says so. A second one exits at once. A --say parent forwards
** the first to its children as SIGUSR1, which only stops them: a child
** under a Ctrl-C to its whole group gets the tty's SIGINT and the forward,
** and must not read them as two (si_pid cannot tell them apart: macOS
** gives 0 for both when they are pending together). SIGPIPE is ignored: a
** cut dch serve ctl's reader may be gone. */
static volatile sig_atomic_t ty_sig;	/* stop: any of them, or SIGUSR1 */
static volatile sig_atomic_t ty_own;	/* an INT, TERM or HUP came */
static pid_t *ty_kids;		/* in a --say parent: its children */
static int ty_nkids;

static void
ty_set(sigset_t *set)
{
	sigemptyset(set);
	sigaddset(set, SIGINT);
	sigaddset(set, SIGTERM);
	sigaddset(set, SIGHUP);
	sigaddset(set, SIGUSR1);
}

static void
ty_on_sig(int sig)
{
	int k;

	if (sig == SIGUSR1)
	{
		ty_sig = 1;
		return;
	}
	if (ty_own)
		_exit(128 + sig);
	ty_own = ty_sig = 1;
	for (k = 0; k < ty_nkids; k++)
		if (ty_kids[k] > 0)
			kill(ty_kids[k], SIGUSR1);
}

static void
ty_arm(void)
{
	static const int sigs[] = { SIGINT, SIGTERM, SIGHUP, SIGUSR1 };
	struct sigaction sa;
	int k;

	memset(&sa, 0, sizeof sa);
	sa.sa_handler = ty_on_sig;
	sa.sa_flags = SA_RESTART;
	ty_set(&sa.sa_mask);	/* never nested: one body at a time */
	for (k = 0; k < 4; k++)
		sigaction(sigs[k], &sa, NULL);
	signal(SIGPIPE, SIG_IGN);
}

#ifdef HAVE_LIBGHOSTTY_VT

#define AG_POLL_MS  250
/* Paste, then Enter: Enter in the same burst can fold into the paste. */
#define AG_ENTER_MS 300
#define AG_REENTER  5	/* Enters after the first one that did not take */
#define AG_GONE_MS  1000	/* no composer this long after an Enter: sent */

static const char ag_pause_msg[] =
    "pause all work, i need to restart you. Paused means: stop every "
    "background shell and monitor (TaskStop), stop or finish your "
    "subagents, cancel any /loop, ScheduleWakeup and session crons, and "
    "note what you stopped so it can be re-armed after the restart. Then "
    "say that all work is paused and you are ready to be restarted.";
static const char ag_resume_msg[] =
    "resume all work. You were restarted: re-arm the shells, monitors, "
    "subagents, loops, wakeups and crons you stopped before the restart, "
    "then carry on where you left off.";
/* --stop's (#046); the resume one goes to an agent it gives up on. */
static const char stop_pause_msg[] =
    "pause all work, this session is being stopped by dch --stop and will "
    "be resumed later with --resume. Paused means: stop every background "
    "shell and monitor (TaskStop), stop or finish your subagents, cancel "
    "any /loop, ScheduleWakeup and session crons, and note what you "
    "stopped so it can be re-armed after the resume. Then say that all "
    "work is paused and you are ready to be stopped.";
static const char stop_resume_msg[] =
    "resume all work. dch --stop gave up and left this session running: "
    "re-arm the shells, monitors, subagents, loops, wakeups and crons you "
    "stopped for the pause, then carry on where you left off.";

/* What the screen lets us type into (claude_gate). */
enum { CG_NOVT = -1, CG_EMPTY, CG_DIALOG, CG_DRAFT, CG_QUEUED, CG_UNKNOWN };
static const char *const cg_why[] = {
	"the composer is empty", "a prompt or dialog is waiting for you",
	"the composer holds an unsent draft", "a queued message is pending",
	"the composer is not on screen",
};
static const char *const cg_code[] = {	/* --stop's reasons, as --say's */
	"", "prompt", "draft", "queued", "no_screen",
};
/* In a --say child (#658): the agent is Codex, and the key that submits
** (NULL: Enter; Tab queues into a busy Codex, where Enter would steer). */
static int ty_codex;
static const char *ty_key;

struct agent
{
	char name[600], path[1100];
	char **argv;		/* the session's argv (owned by ci) */
	struct cmd_info ci;
	int tok, argc, saw_busy, exit_ans;	/* exit_ans: exit prompt answered */
	char work[200];		/* what that prompt listed (exit_prompt) */
	long cpid, since;	/* since: when that Claude started (#922) */
	char rec[1400];		/* its session record's path (#922) */
	char ver[64], want[64], sid[64], id[64], note[480], why[120];
	enum { AG_WAIT, AG_EXIT, AG_START, AG_DONE } step;
	int slot, queued;	/* #928: its slot's fd, -1 none; told it waits,
				** 2: and that a holder is suspended (#934) */
	long long look;		/* no look at the holders before */
	long long t_sent, ok_since, deadline;
	/* --stop: no relaunch; the session ends instead */
	int stop, json;
	long mpid;		/* the master, to wait out its exit */
	struct dch_agent ag;	/* probed right before /exit */
	const char *res, *code;	/* the result, when not by failed/step */
	/* #659: the agent is a --no-daemon Codex (cpid): /quit, its exit
	** line's `codex resume <id>`, relaunched `codex resume <id> -C cwd
	** <resume message>`; scr: its last screen's hash, for the settle */
	int codex;
	unsigned long scr;
	char cwd[PATH_MAX];
	const char *rmsg;	/* the resume message: a Codex's PROMPT */
	char mwarn[512];	/* #823: memory_dir_command's warning, "" none */
	/* #919: when the relaunched claude must have drawn; the pid of the
	** one killed for drawing nothing (its one retry), 0 none */
	long long draw_by;
	long hung;
	struct ask_seen ask;	/* #932: the prompt its new claude shows */
};
#define AG_WHO(a)  ((a)->codex ? "codex" : "claude")
#define AG_QUIT(a) ((a)->codex ? "/quit" : "/exit")
#define AG_RCMD(a) ((a)->codex ? "codex resume" : "claude --resume")

/* The typing mode for agent a (one run mixes Claudes and Codexes): a
** Codex's composer and gate; sub: its messages submit with Tab, which
** queues into a busy Codex where Enter would steer (spec A5). */
static void
ag_mode(const struct agent *a, int sub)
{
	ty_codex = a->codex;
	ty_key = a->codex && sub ? "\t" : NULL;
}

#endif /* HAVE_LIBGHOSTTY_VT */

/* esc_len, sgr_dim and faint_text serve dch-lite too: the X-ray view reads
** a remote session's screen with them (#188, xv_plain) */

/* Length of the escape sequence at p (p[0] == ESC): CSI up to its final
** byte, OSC up to BEL or ST, else ESC + intermediates + one final byte. */
static size_t
esc_len(const unsigned char *p, size_t n)
{
	size_t i = 2;

	if (n < 2)
		return n;
	if (p[1] == '[')
	{
		while (i < n && (p[i] < 0x40 || p[i] > 0x7e))
			i++;
		return i < n ? i + 1 : n;
	}
	if (p[1] == ']')
	{
		for (; i < n; i++)
			if (p[i] == '\a')
				return i + 1;
			else if (p[i] == 0x1b && i + 1 < n && p[i + 1] == '\\')
				return i + 2;
		return n;
	}
	for (i = 1; i < n && p[i] >= 0x20 && p[i] <= 0x2f; i++)
		;
	return i < n ? i + 1 : n;
}

/* Faint (SGR 2) after the SGR parameters p[0..n), starting from `dim`. The
** extended colour forms are skipped whole: the 2 in 38;2;r;g;b is not dim. */
static int
sgr_dim(const unsigned char *p, size_t n, int dim)
{
	size_t i = 0;
	int skip = 0;

	if (n == 0)
		return 0;
	while (i <= n)
	{
		long v = 0;
		size_t j = i;

		while (j < n && p[j] != ';')
		{
			if (p[j] == ':')	/* 38:2:r:g:b is one parameter */
				v = -1;
			else if (v >= 0 && p[j] >= '0' && p[j] <= '9')
				/* capped: no SGR code is past 107 */
				v = v < 1000 ? v * 10 + (p[j] - '0') : v;
			j++;
		}
		if (skip > 0)
			skip--;
		else if (v == 38 || v == 48 || v == 58)
			skip = j + 1 < n && p[j + 1] == '5' ? 2 : 4;
		else if (v == 0 || v == 22)
			dim = 0;
		else if (v == 2)
			dim = 1;
		i = j + 1;
	}
	return dim;
}

/* raw[0..n) as plain text into txt with a per-byte faint flag in dim (both
** NULL: just count), CRs dropped. Cursor-forward (CSI n C) becomes n spaces:
** ghostty 1.4's formatter writes a run of blank cells that way, and Claude
** Code's composer is mostly blank cells — its wrapped rows start with one. */
static size_t
faint_text(const char *raw, size_t n, char *txt, char *dim)
{
	size_t i, k = 0;
	int d = 0;

	for (i = 0; i < n; )
	{
		const unsigned char *u = (const unsigned char *)raw + i;

		if (*u == 0x1b)
		{
			size_t l = esc_len(u, n - i), c = 0, j;

			if (l > 2 && u[1] == '[' && u[l - 1] == 'm')
				d = sgr_dim(u + 2, l - 3, d);
			else if (l > 2 && u[1] == '[' && u[l - 1] == 'C')
			{
				/* capped well past any row width: a huge
				** count must not wrap k or the buffers */
				for (j = 2; j < l - 1 && isdigit(u[j]); j++)
					c = c < 10000 ? c * 10 + (u[j] - '0') : c;
				c = j == l - 1 ? (c ? c : 1) : 0;
			}
			for (; c > 0; c--, k++)
				if (txt)
				{
					txt[k] = ' ';
					dim[k] = (char)d;
				}
			i += l;
			continue;
		}
		if (*u != '\r')
		{
			if (txt)
			{
				txt[k] = (char)*u;
				dim[k] = (char)d;
			}
			k++;
		}
		i++;
	}
	return k;
}

/* A remote session's screen, ctl `--read <name> --ansi`'s stdout
** (the host's bytes, hostile), as plain text the way faint_text reads a
** local one: escapes dropped, CSI n C as n blanks, CRs dropped, a NUL as
** '?'. Its tail
** as fetch_screen keeps one, the text within 8 times that. malloc'd, NULL
** when too big or out of memory (the X-ray view's screen refs, #188). */
char *
xv_plain(const char *raw, size_t n)
{
	char *txt, *dim;
	size_t k, i;

	if (n > DET_CAP)
	{
		raw += n - DET_CAP;
		n = DET_CAP;
	}
	k = faint_text(raw, n, NULL, NULL);
	if (k > 8 * DET_CAP || !(txt = malloc(k + 1)))
		return NULL;
	if (!(dim = malloc(k + 1)))
	{
		free(txt);
		return NULL;
	}
	(void)faint_text(raw, n, txt, dim);
	free(dim);
	/* a NUL is an invalid byte, '?': the rows after it still show (NIT-R1) */
	for (i = 0; i < k; i++)
		if (!txt[i])
			txt[i] = '?';
	txt[k] = '\0';
	return txt;
}

#ifdef HAVE_LIBGHOSTTY_VT

static int ty_let;	/* --view-agent's close rule: its keys pass a signal */

/* The screen at `path` as plain text plus a per-byte faint flag in *dimp
** (both malloc'd), CRs dropped. NULL on failure, *err = CG_NOVT when the
** session has no mirror, else CG_UNKNOWN. */
static char *
screen_faint(const char *path, char **dimp, int *err)
{
	char *raw, *txt, *dim;
	size_t k;
	int n;

	*err = CG_UNKNOWN;
	if (dch_env_on("DCH_NO_DETECT"))
	{
		*err = CG_NOVT;
		return NULL;
	}
	raw = malloc(DET_CAP + 1);
	if (!raw)
		return NULL;
	n = fetch_screen(path, raw, DET_CAP, DET_DEADLINE_MS, 1, 0, NULL);
	if (n <= 0)
	{
		free(raw);
		if (n == -2)
			*err = CG_NOVT;
		return NULL;
	}
	k = faint_text(raw, (size_t)n, NULL, NULL);
	/* calloc: the analyzer cannot pair the counting pass with the filling
	** one, and zeroed bytes cost nothing here */
	txt = calloc(k + 1, 1);
	dim = calloc(k + 1, 1);
	if (!txt || !dim)
	{
		free(raw);
		free(txt);
		free(dim);
		return NULL;
	}
	faint_text(raw, (size_t)n, txt, dim);
	txt[k] = '\0';
	free(raw);
	*dimp = dim;
	return txt;
}

/* A prompt or form (CG_DIALOG) or a queued message (CG_QUEUED) on the
** bottom lines of txt, else CG_UNKNOWN. */
static int
screen_modal(const char *txt)
{
	char *fold = tail_fold(txt, strlen(txt));
	int res = CG_UNKNOWN;

	if (fold && (det_match(det_suppress, sizeof(det_suppress) /
	                       sizeof(det_suppress[0]), fold) ||
	             det_blocker(fold)))
		res = CG_DIALOG;
	else if (fold && (strstr(fold, "press up to edit queued messages") ||
	                  strstr(fold, "ctrl+enter to send now") ||
	                  /* Codex's queue and steer blocks (spec A5) */
	                  (ty_codex &&
	                   (strstr(fold, "queued follow-up inputs") ||
	                    strstr(fold, "messages to be submitted")))))
		res = CG_QUEUED;
	free(fold);
	return res;
}

/* Is the Claude Code screen at `path` safe to type into? Positive evidence
** only: the composer must be on screen and empty (nothing after the glyph,
** or only Claude's dim placeholder: a typed draft is not dim), with no
** prompt or form up and — unless queue_ok — no queued message. Anything
** else is reported, never typed over: a trust dialog or release notes
** before the composer read UNKNOWN. queue_ok (--say): a message typed while
** others wait in Claude Code's queue joins them, so only the composer
** under them counts. gate_screen is the verdict on a fetched screen (pure,
** for the fuzzer); claude_gate_q fetches it. */
static int
gate_screen(char *txt, const char *dim, int queue_ok)
{
	char *comp, *end, *c;
	int res;

	if ((res = screen_modal(txt)) == CG_QUEUED && queue_ok)
		res = CG_UNKNOWN;
	/* Codex: empty is its main placeholder; the side conversation's
	** ("Ask a follow-up question") sends to a side thread, not the agent */
	if (res == CG_UNKNOWN && ty_codex &&
	    (comp = codex_composer_find(txt, &end)))
		return strncmp(comp + 4, "Ask Codex to do anything", 24) == 0
		       ? CG_EMPTY
		       : strncmp(comp + 4, "Ask a follow-up question", 24) == 0
		       ? CG_UNKNOWN : CG_DRAFT;
	if (ty_codex)
		return res;
	/* bash mode (a "!" prefix) is a human's: a /command would run there */
	if (res == CG_UNKNOWN && (comp = composer_find(txt, &end)) &&
	    *comp == '!')
		res = CG_DRAFT;
	else if (res == CG_UNKNOWN && comp)
	{
		for (c = comp + 3; ; )
			if (*c == ' ')
				c++;
			else if (strncmp(c, "\xc2\xa0", 2) == 0)
				c += 2;
			else
				break;
		res = (*c == '\n' || *c == '\0' || dim[c - txt]) &&
		      end == strchr(comp, '\n') + 1 ? CG_EMPTY : CG_DRAFT;
	}
	return res;
}

static int
claude_gate_q(const char *path, int queue_ok)
{
	char *txt, *dim;
	int res;

	if (!(txt = screen_faint(path, &dim, &res)))
		return res;
	res = gate_screen(txt, dim, queue_ok);
	free(txt);
	free(dim);
	return res;
}

static int
claude_gate(const char *path)
{
	return claude_gate_q(path, 0);
}

/* s without spaces, NBSPs and line breaks (wrapping moves them), at most
** cap bytes. */
static char *
squeeze(const char *s, size_t n, size_t cap)
{
	char *o = malloc(n + 1);
	size_t i, k = 0;

	if (!o)
		return NULL;
	for (i = 0; i < n && s[i] && k < cap; i++)	/* a NUL ends it too */
		if (i + 1 < n && (unsigned char)s[i] == 0xc2 &&
		    (unsigned char)s[i + 1] == 0xa0)
			i++;	/* an NBSP, never read past n */
		else if (s[i] != ' ' && s[i] != '\n' && s[i] != '\t')
			o[k++] = s[i];
	o[k] = '\0';
	return o;
}

/* Where the composer row's text starts: past the "❯", at a bash mode's "!"
** (the text typed there starts with it). */
static char *
composer_text(char *comp)
{
	return comp + (*comp == '!' ? 0 : 3);
}

/* The composer's text from comp to end, squeezed (none when the "❯ " runs
** past end). */
static char *
composer_squeeze(char *comp, const char *end)
{
	char *t = composer_text(comp);

	return squeeze(t, end > t ? (size_t)(end - t) : 0, (size_t)-1);
}

/* Did `text` land in the composer? Evidence counts only inside the composer
** rows — the transcript above routinely shows "[Pasted text #1 +3 lines]"
** and earlier messages: our text, or the placeholder Claude Code collapses
** a long paste into, leading the composer. Anything typed ahead of it is
** not ours, and an Enter would send it. composer_holds_at: 1 it does, 0
** not (a dialog, the composer empty or holding other text), -1 no composer
** on the screen read (Claude quit, or a repaint read halfway, #606), -2 no
** screen read. */
static int
composer_holds_at(const char *path, const char *text)
{
	char *txt, *dim, *comp, *end, *have = NULL, *want = NULL;
	int err, ok = 0;

	if (!(txt = screen_faint(path, &dim, &err)))
		return -2;
	if (screen_modal(txt) == CG_DIALOG)
		;
	else if (!(comp = ty_codex ? codex_composer_find(txt, &end)
	                           : composer_find(txt, &end)))
		ok = -1;
	else if ((have = composer_squeeze(comp, end)) &&
	         (want = squeeze(text, strlen(text), 32)))
		ok = *want && (strncmp(have, want, strlen(want)) == 0 ||
		               strncmp(have, "[Pastedtext#", 12) == 0 ||
		               /* Codex's past 1000 chars (spec A4) */
		               strncmp(have, "[PastedContent", 14) == 0);
	free(have);
	free(want);
	free(txt);
	free(dim);
	return ok;
}

static int
composer_holds(const char *path, const char *text)
{
	return composer_holds_at(path, text) == 1;
}

/* What is left of `text` in the composer, for ty_take_back: 0 nothing
** (only the placeholder), 1 a start of it (the rows Ctrl-U has not reached
** yet, or the "[Pasted text #" chip), 2 only bash mode's bare "!" (a "!"
** text typed as keys opened it), -1 anything else: a dialog, no
** composer, an unreadable screen, or text that is not a start of ours.
** Not composer_holds(): its 32-byte prefix misses a first row shorter
** than that (#128), which is all that is left before the last Ctrl-U. */
static int
composer_left(const char *path, const char *text)
{
	char *txt, *dim, *comp, *end, *have = NULL, *want = NULL;
	int err, res = -1, g;

	if (!(txt = screen_faint(path, &dim, &err)))
		return -1;
	if ((g = gate_screen(txt, dim, 1)) == CG_EMPTY)
		res = 0;
	else if (g == CG_DRAFT && (comp = ty_codex ? codex_composer_find(txt, &end)
	                                           : composer_find(txt, &end)) &&
	         (have = composer_squeeze(comp, end)) &&
	         (want = squeeze(text, strlen(text), (size_t)-1)) &&
	         (strncmp(want, have, strlen(have)) == 0 ||
	          strncmp(have, "[Pastedtext#", 12) == 0 ||
	          strncmp(have, "[PastedContent", 14) == 0))
		res = *comp == '!' && strcmp(have, "!") == 0 ? 2 : 1;
	free(have);
	free(want);
	free(txt);
	free(dim);
	return res;
}

/* A signal once our text is in the composer (#126): take it back out,
** never an Enter. Claude Code's Ctrl-U (2.1.318: deleteToLineStart) kills
** to the start of the cursor's visual (wrapped) row, and at its column 0
** the newline or row before it; on an empty composer it does nothing. So
** one Ctrl-U at a time, the screen re-read after each, while what is left
** is a start of the text, until the composer is empty: -5. -6 when it
** holds anything else (a dialog over it: the keys went to it and the text
** sits under it), or text is still there at the deadline (land ms) or
** after strlen + 2 of them (each kills at least a byte). Bash mode's bare
** "!" left gets a Backspace instead (2.1.322: it leaves bash mode on an
** empty query), so no bash mode stays behind.
** shortcut: an Enter Claude takes only after the signal still sends the
** text, read here as taken back; upgrade by watching for the turn. */
static int
ty_take_back(const char *path, const char *text, long land)
{
	long long end = wall_ms() + land;
	size_t n, max = strlen(text) + 2;
	int s, left;

	for (n = 0; ; n++)
	{
		if ((left = composer_left(path, text)) <= 0)
			return left == 0 ? -5 : -6;
		if (n == max || wall_ms() >= end ||
		    (s = control_connect_path(path)) < 0)
			return -6;
		send_ctl(s, MSG_PUSH, left == 2 ? "\x7f" : "\x15", 1);
		close(s);
		poll(NULL, 0, AG_POLL_MS / 5);
	}
}

/* Push text (NULL: an Enter) with INT, TERM, HUP and the forward blocked
** across the ty_sig check (#126): -4 once a signal was handled, so nothing
** is ever typed after one. Else 0, or -1 when it could not be pushed. */
static int
ty_push(const char *path, const char *text, int paste)
{
	sigset_t set, old;
	int s, r = -4, go;

	ty_set(&set);
	sigprocmask(SIG_BLOCK, &set, &old);
	go = !ty_sig || ty_let;
	if (go && (paste || !text))
		r = dch_pty_push(path, text) < 0 ? -1 : 0;
	else if (go)
	{
		r = (s = control_connect_path(path)) < 0 ? -1 : 0;
		if (s >= 0)
		{
			send_ctl(s, MSG_PUSH, text, strlen(text));
			close(s);
		}
	}
	sigprocmask(SIG_SETMASK, &old, NULL);
	return r;
}

/* Type text (paste = bracketed paste for messages; raw keystrokes for a
** slash command, which Claude's menu must see typed), then press Enter —
** only once the composer shows it. A prompt raised in between would take
** the Enter as an answer. Returns 0, -1 when nothing could be typed, -2
** when the text did not land (no Enter pressed), -3 when it landed but
** stayed in the composer through every Enter. Once ty_sig is set (#126):
** -4 before anything is typed; text typed waits to land, then
** ty_take_back's -5 or -6 instead of the next Enter; -6 too when it never
** landed (it may still paint). */
/* --view-agent's navigation deadline (#793): ag_type gives up there; 0 none */
static long long ag_cap;

static int
ag_type(const char *path, const char *text, int paste)
{
	/* How long typed text may take to show in the composer: a Claude that
	** has just resumed a long conversation took over a second to paint a
	** paste, one resumed at 230k context under load well over 3 s. Text
	** that shows after we gave up sits in the composer unsent for good, so
	** the wait is long: it ends the moment the text shows. */
	long land = env_ms("DCH_AGENT_LAND_MS", 30000);
	/* An Enter may not take: right after --resume, Claude Code 2.1.309
	** showed the paste but ignored an Enter and another ~6 s later; one
	** ~20 s after the spawn submitted. So Enter again while the text still
	** sits in the composer, AG_REENTER times at most, this far apart. A
	** dialog never gets one: composer_holds() reads it as not holding. */
	long gap = env_ms("DCH_AGENT_REENTER_MS", 5000);
	long long next, gone = 0;
	int t, n, h;

	if ((t = ty_push(path, text, paste)) < 0)
		return t;
	/* no composer read (a torn repaint): retry soon, as below (#738) */
	next = wall_ms();	/* land is wall-clock: reads cost time too */
	for (t = AG_ENTER_MS, h = 1; ;
	     t += h == -1 ? AG_POLL_MS / 5 : AG_POLL_MS / 2)
	{
		poll(NULL, 0, t == AG_ENTER_MS ? AG_ENTER_MS
		              : h == -1 ? AG_POLL_MS / 5 : AG_POLL_MS / 2);
		if ((h = composer_holds_at(path, text)) == 1)
			break;
		/* a prompt the paste raised: nothing lands until a human
		** answers it, so stop waiting */
		if (wall_ms() >= next + land || claude_gate(path) == CG_DIALOG ||
		    (ag_cap && wall_ms() >= ag_cap))
			return ty_sig ? -6 : -2;	/* it may paint later */
	}
	for (n = 0; ; n++)
	{
		if ((t = ty_push(path, ty_key, !ty_key)) == -4)
			return ty_take_back(path, text, land);
		if (t < 0)
			return -1;
		/* sent: the composer seen without it, or a dialog up (#606).
		** No composer counts once it stays off AG_GONE_MS (Claude quit),
		** never one read: a long draft's repaint spans pty chunks and a
		** read between them shows none. Only for typed keys (/exit): a
		** paste cannot quit Claude, and reads AG_POLL_MS apart can all
		** land on torn repaints for that long (#631), so a paste waits
		** up to land for a screen that shows the composer. No screen
		** read (-2) with the socket and its .ver sidecar both gone is
		** the session ended (the master's exit unlinks both): sent. A
		** gone socket alone is not an end, heal_tick re-binds it; like a
		** socket there, it is one failed read, which neither sends nor
		** resets the timer. Enter again only on a screen that shows the
		** text. A read with no composer is retried at once (#738): reads
		** a fixed AG_POLL_MS apart can alias with a repaint cycle and
		** land on its torn half every time, past land on a slow host. */
		for (next = wall_ms() + gap, h = 1; wall_ms() < next ||
		     (h < 0 && wall_ms() < next + (paste ? land : AG_GONE_MS)); )
		{
			poll(NULL, 0, h == -1 ? AG_POLL_MS / 5 : AG_POLL_MS);
			h = composer_holds_at(path, text);
			if (h == -2 && access(path, F_OK) < 0)
			{
				char vp[PATH_MAX + 8];

				snprintf(vp, sizeof vp, "%s.ver", path);
				if (access(vp, F_OK) < 0)
					return 0;
			}
			if (h >= 0)
				gone = 0;
			else if (h == -1 && !gone)
				gone = wall_ms();
			if (h == 0 ||
			    (!paste && gone && wall_ms() - gone >= AG_GONE_MS))
				return 0;
			if (ty_sig)
				return ty_take_back(path, text, land);
			if (ag_cap && wall_ms() >= ag_cap)
				return -3;
		}
		if (n == AG_REENTER || h != 1)
			return -3;
	}
}

/* Claude Code's prompt when /exit finds background work still running
** (seen on 2.1.280 and 2.1.322): "Background work is running", "The
** following will stop when you exit:", the work, then "1. Exit and stop
** tasks", "2. Move to background and exit", "3. Stay". 1 when it is on the
** screen at `path` with option 1 reading so; the work it lists goes to out,
** "; "-joined. */
static int
exit_prompt(const char *path, char *out, size_t outsz)
{
	char *raw = malloc(DET_CAP + 1), *l, *nx;
	size_t k = 0, w;
	int n, st = 0, ok = 0;

	out[0] = '\0';
	if (!raw)
		return 0;
	n = fetch_screen(path, raw, DET_CAP, DET_DEADLINE_MS, 0, 0, NULL);
	raw[n > 0 ? n : 0] = '\0';
	for (l = raw; l && !ok; l = nx)
	{
		nx = strchr(l, '\n');
		if (nx)
			*nx++ = '\0';
		l += ap_skip(l) - l;
		w = ap_rtrim(l, strlen(l));
		if (w && l[w - 1] == '\r')
			w--;
		l[w] = '\0';
		if (strncasecmp(l, "Background work is running", 26) == 0)
			st = 1, k = 0, out[0] = '\0';
		else if (st == 1 && strncasecmp(l, "The following will stop when "
		                                "you exit:", 38) == 0)
			st = 2;
		else if (st == 2 && strstr(l, "1. Exit and stop tasks"))
			ok = 1;
		else if (st == 2 && *l && k + 3 < outsz)
		{
			const unsigned char *u = (const unsigned char *)l;

			if (k)
				out[k++] = ';', out[k++] = ' ';
			/* screen text, later pasted into claude: no control byte
			** (ESC, so no paste end; C0, DEL, UTF-8 C1) gets through */
			for (; *u && k + 1 < outsz; u++)
				if (*u == 0xc2 && u[1] >= 0x80 && u[1] <= 0x9f)
					u++;
				else if (*u >= 0x20 && *u != 0x7f)
					out[k++] = (char)*u;
			/* cut at the cap: end on a character boundary; k stays
			** at the cap, so no later item is joined on */
			out[*u ? dch_utf8_trim(out, k) : k] = '\0';
		}
	}
	free(raw);
	return ok;
}

static int
is_uuid(const char *u)
{
	int i;

	for (i = 0; i < 36; i++)
		if (i == 8 || i == 13 || i == 18 || i == 23 ? u[i] != '-'
		                                            : !isxdigit((unsigned char)u[i]))
			return 0;
	return 1;
}

/* The id from the LAST `<key> <uuid>` (`--resume`, Codex's `codex resume`)
** in the exit tail. The tail is raw
** pty bytes: Ink dims the line and may style the id apart from the command,
** and a narrow pane hard-wraps it, so escapes and control bytes (CR/LF) go
** first and a split or wrapped id reads whole. */
static int
resume_id(const unsigned char *t, size_t n, const char *key, char *out,
          size_t outsz)
{
	char *p = malloc(n + 1), *q, *hit = NULL;
	size_t i = 0, k = 0;

	if (!p)
		return -1;
	while (i < n)
		if (t[i] == 0x1b)
			i += esc_len(t + i, n - i);
		else if (t[i] < 0x20 || t[i] == 0x7f)
			i++;
		else
			p[k++] = (char)t[i++];
	p[k] = '\0';
	for (q = p; (q = strstr(q, key)); q += strlen(key))
	{
		char *u = q + strlen(key);

		while (*u == ' ')
			u++;
		if (is_uuid(u))
			hit = u;
	}
	if (hit)
		snprintf(out, outsz, "%.36s", hit);
	free(p);
	return hit ? 0 : -1;
}

/* #921: the known launches, "<dev> <ino> <size> <mtime> <version> <path>"
** a line, the newest first. key is the first four with a space after; real
** the resolved path. */
#define CL_KNOWN_MAX 8192

static unsigned long long xr_fnv(unsigned long long h, const char *s);

/* A recorded launch of key's binary at real: 1, its version in out. */
static int
launch_known(const char *file, const char *key, const char *real, char *out,
             size_t outsz)
{
	char b[CL_KNOWN_MAX + 1], *l, *nx, *p;
	int fd = open(file, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
	ssize_t n;

	if (fd < 0)
		return 0;
	n = read(fd, b, sizeof b - 1);
	close(fd);
	b[n > 0 ? n : 0] = '\0';
	for (l = b; (nx = strchr(l, '\n')); l = nx + 1)
	{
		*nx = '\0';
		if (strncmp(l, key, strlen(key)) != 0 ||
		    !(p = strchr(l += strlen(key), ' ')) || strcmp(p + 1, real) != 0)
			continue;
		*p = '\0';
		snprintf(out, outsz, "%s", l);
		return 1;
	}
	return 0;
}

/* The record's own lock, for its read to its rename: another binary's line
** must not be lost. -1 when not had within 2 s: nothing is recorded then
** and the next restart asks again. */
static int
launch_rlock(const char *file)
{
	char p[PATH_MAX + 64];
	int fd, k;

	snprintf(p, sizeof p, "%s.lock", file);
	if ((fd = open(p, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600)) < 0)
		return -1;
	for (k = 0; flock(fd, LOCK_EX | LOCK_NB) != 0; k++)
	{
		if (k == 100)
		{
			close(fd);
			return -1;
		}
		poll(NULL, 0, 20);
	}
	return fd;
}

/* Record it, by rename; the lines that no longer fit go. Under
** launch_rlock. */
static void
launch_record(const char *file, const char *key, const char *real,
              const char *ver)
{
	char b[CL_KNOWN_MAX + 1], tmp[PATH_MAX + 32];
	int fd, n, ok;
	ssize_t r = 0;

	n = snprintf(b, sizeof b, "%s%s %s\n", key, ver, real);
	if (n >= (int)sizeof b || strchr(real, '\n') ||
	    snprintf(tmp, sizeof tmp, "%s.%d", file, (int)getpid()) >=
	        (int)sizeof tmp)
		return;
	if ((fd = open(file, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)) >= 0)
	{
		r = read(fd, b + n, sizeof b - 1 - (size_t)n);
		close(fd);
	}
	for (n += r > 0 ? (int)r : 0; b[n - 1] != '\n'; n--)
		;
	unlink(tmp);
	if ((fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
	               0600)) < 0)
		return;
	ok = write(fd, b, (size_t)n) == n;
	if (close(fd) != 0 || !ok || rename(tmp, file) != 0)
		unlink(tmp);
}

/* The stat key of the binary at real; 0, or -1. */
static int
launch_key(const char *real, char *key, size_t cap)
{
	struct stat st;
	const struct timespec *m;

	if (stat(real, &st) != 0)
		return -1;
#ifdef __APPLE__
	m = &st.st_mtimespec;
#else
	m = &st.st_mtim;
#endif
	snprintf(key, cap, "%llu %llu %lld %lld.%09ld ",
	         (unsigned long long)st.st_dev, (unsigned long long)st.st_ino,
	         (long long)st.st_size, (long long)m->tv_sec, (long)m->tv_nsec);
	return 0;
}

/* One wait step of claude_installed, begun at t0: past 2 s name's caller is
** told, once. 1 once the time is up. */
static int
launch_wait(const char *name, int json, long long t0, long long end,
            int *waited)
{
	if (!*waited && wall_ms() - t0 >= 2000)
	{
		*waited = 1;
		json_phase(name, "preparing", json);
		if (!json)
			printf("%s: waiting for the first launch of a new claude "
			       "binary\n", name);
		fflush(stdout);
	}
	return wall_ms() >= end;
}

/* `exe --version`, in its own process group, its first line's start into
** buf; lk, the lock, is not the child's. Its wait status, -1 when it could
** not be started, -2 when killed at `end`. */
static int
launch_run(char *exe, const char *mpath, const char *mcwd, int lk,
           const char *name, int json, long long t0, long long end,
           int *waited, char *buf, size_t bufsz)
{
	char junk[256];
	size_t got = 0;
	struct pollfd pfd;
	int fd[2], status = 0, k;
	pid_t pid, w = 0;
	ssize_t r;

	buf[0] = '\0';
	if (pipe(fd) < 0)
		return -1;
	if ((pid = fork()) < 0)
	{
		close(fd[0]);
		close(fd[1]);
		return -1;
	}
	if (pid == 0)
	{
		char *av[] = { exe, "--version", NULL };
		int nul = open("/dev/null", O_RDWR);

		/* not left to O_CLOEXEC: the exec itself may be held */
		if (lk >= 0)
			close(lk);
		setpgid(0, 0);
		/* a killed dch leaves nobody else to end it */
		signal(SIGALRM, SIG_DFL);
		alarm((unsigned)((end - t0) / 1000) + 2);
		dup2(fd[1], 1);
		if (nul >= 0)
		{
			dup2(nul, 0);
			dup2(nul, 2);
		}
		close(fd[0]);
		close(fd[1]);
		setenv("PATH", mpath, 1);
		if (chdir(mcwd) < 0)
			_exit(127);
		execv(exe, av);
		_exit(127);
	}
	setpgid(pid, pid);
	close(fd[1]);
	fcntl(fd[0], F_SETFL, O_NONBLOCK);
	pfd.fd = fd[0];
	pfd.events = POLLIN;
	for (;;)
	{
		/* asked first, so what it wrote before its exit is read below */
		w = waitpid(pid, &status, WNOHANG);
		while ((r = got < bufsz - 1 ? read(fd[0], buf + got, bufsz - 1 - got)
		                            : read(fd[0], junk, sizeof junk)) > 0)
			if (got < bufsz - 1)
				got += (size_t)r;
		if (w != 0 && !(w < 0 && errno == EINTR))
			break;
		if (launch_wait(name, json, t0, end, waited))
		{
			kill(-pid, SIGKILL);
			/* a launch the OS holds may not die at once: not waited for */
			for (k = 0; k < 100 && waitpid(pid, &status, WNOHANG) == 0; k++)
				poll(NULL, 0, 20);
			close(fd[0]);
			return -2;
		}
		/* at its end of file only the exit is left to wait for */
		poll(&pfd, r == 0 ? 0 : 1, r == 0 ? 20 : 100);
	}
	close(fd[0]);
	buf[got] = '\0';
	return w == pid ? status : -1;
}

/* The state dir, above sessions/, made when missing: 0, -1 not usable. */
static int
state_dir(char *dir, size_t cap)
{
	char *s;

	if (dch_history_dir(dir, cap, NULL, 1) < 0 || !(s = strrchr(dir, '/')))
		return -1;
	*s = '\0';
	return dch_dir_private(dir);
}

/* The version of the claude binary the relaunch will run: the token itself
** when it has a '/' (relative to the session's cwd), else the first match on
** the MASTER's PATH, which is the env the respawned argv gets.
** After it that binary has run once on this machine (#921): macOS endpoint
** security can hold a new binary's first exec for minutes, before main(),
** so that launch is this `claude --version`, the old claude running on
** untouched. One at a time per binary, machine-wide (a flock beside the
** record); the others wait, then read the record. Recorded, by path and
** stat, only when the resolved path names the version (.../versions/2.1.355,
** a Caskroom or mise dir): a wrapper or shim stays the same file while the
** claude behind it changes, so that one is asked each time.
** 0; -1 no version to be had; -2 the launch failed or outlasted
** DCH_AGENT_LAUNCH_MS, why says which. *waited, 0 at first: set, and said,
** once it takes over 2 s. */
static int
claude_installed(const char *tok, const char *mpath, const char *mcwd,
                 char *out, size_t outsz, const char *name, int json,
                 int *waited, char *why, size_t whysz)
{
	static char late[PATH_MAX + 128];	/* this run's one that timed out */
	char exe[2048], real[PATH_MAX], dir[PATH_MAX], file[PATH_MAX + 32];
	char lock[PATH_MAX + 64], key[128], key2[128], buf[256], *sp;
	char id[PATH_MAX + 128];
	long lim = env_ms("DCH_AGENT_LAUNCH_MS", 600000);
	long long t0 = wall_ms(), end = t0 + lim;
	int st, lk = -1, rl, up;

	exe[0] = file[0] = '\0';
	if (strchr(tok, '/'))
		snprintf(exe, sizeof exe, "%s%s%s", tok[0] == '/' ? "" : mcwd,
		         tok[0] == '/' ? "" : "/", tok);
	else
		path_lookup(tok, mpath, mcwd, exe, sizeof exe);
	if (!exe[0] || !realpath(exe, real) || launch_key(real, key, sizeof key))
		return -1;
	/* without the state dir no record and no lock */
	if (state_dir(dir, sizeof dir) == 0)
	{
		snprintf(file, sizeof file, "%s/claude-launched", dir);
		/* hashed: a path is too long for a file name */
		snprintf(lock, sizeof lock, "%s.%016llx.lock", file,
		         xr_fnv(1469598103934665603ULL, real));
		if (launch_known(file, key, real, out, outsz))
			return 0;
		lk = open(lock, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
	}
	/* the next sessions of an --all do not wait the limit out again */
	snprintf(id, sizeof id, "%s%s", key, real);
	up = strcmp(late, id) == 0;
	while (!up && lk >= 0 && flock(lk, LOCK_EX | LOCK_NB) != 0 &&
	       (errno == EWOULDBLOCK || errno == EINTR))
		if (!(up = launch_wait(name, json, t0, end, waited)))
			poll(NULL, 0, 100);
	if (!up && lk >= 0 && launch_known(file, key, real, out, outsz))
	{
		close(lk);
		return 0;
	}
	st = up ? -2 : launch_run(exe, mpath, mcwd, lk, name, json, t0, end,
	                          waited, buf, sizeof buf);
	/* "2.1.299 (Claude Code)" */
	sp = buf;
	if (st == 0)
	{
		sp += strspn(buf, " \t\r\n");
		sp[strcspn(sp, " \t\r\n")] = '\0';
		/* not one replaced while it ran */
		if (isdigit((unsigned char)sp[0]) && lk >= 0 && strstr(real, sp) &&
		    launch_key(real, key2, sizeof key2) == 0 &&
		    !strcmp(key, key2) && (rl = launch_rlock(file)) >= 0)
		{
			launch_record(file, key, real, sp);
			close(rl);
		}
	}
	if (lk >= 0)
		close(lk);
	if (st == -2)
	{
		snprintf(late, sizeof late, "%s", id);
		snprintf(why, whysz, "did not finish within %lds", lim / 1000);
		return -2;
	}
	if (st > 0)
	{
		snprintf(why, whysz, WIFSIGNALED(st) ? "died on signal %d"
		         : "exited with status %d", WIFSIGNALED(st) ? WTERMSIG(st)
		                                                    : WEXITSTATUS(st));
		return -2;
	}
	if (st < 0 || !isdigit((unsigned char)sp[0]))
		return -1;
	snprintf(out, outsz, "%s", sp);
	return 0;
}

/* A Codex's report line in its own words: the shared steps' texts name
** Claude's (`claude --resume`, /exit, claude). In place, cut at cap. */
static void
ag_codex_words(char *d, size_t cap)
{
	static const char *const w[][2] = {
		{ "claude --resume", "codex resume" }, { "/exit", "/quit" },
		{ "with --resume", "with codex resume" }, { "claude", "codex" },
	};
	char out[2048];
	const char *p = d;
	size_t o = 0, i, l;

	while (*p && o + 1 < sizeof out)
	{
		for (i = 0; i < 4 && strncmp(p, w[i][0], strlen(w[i][0])); i++)
			;
		if (i == 4)
		{
			out[o++] = *p++;
			continue;
		}
		if (o + (l = strlen(w[i][1])) >= sizeof out)
			break;
		memcpy(out + o, w[i][1], l);
		o += l;
		p += strlen(w[i][0]);
	}
	out[o] = '\0';
	snprintf(d, cap, "%s", out);
}

/* #928: at most restart_agents_max agents are between their /exit and the
** relaunched one's first draw, machine-wide for this user: each holds a
** flock on one of that many files, so a dead dch holds none. O_CLOEXEC and
** xcmd's close loop keep them from memory_dir_command's child, the only one
** forked meanwhile; the relaunch itself is the master's fork, not ours. */
#define SLOTS_DEF 3
#define SLOTS_MAX 64

/* The limit: 0 is none, over SLOTS_MAX is that, no number the default. */
static int
slot_limit(void)
{
	char v[64], *e;
	long n;

	if (dch_config_get("restart_agents_max", v, sizeof v) <= 0 ||
	    !isdigit((unsigned char)v[0]) || (n = strtol(v, &e, 10), *e))
		return SLOTS_DEF;
	return n > SLOTS_MAX ? SLOTS_MAX : (int)n;
}

/* #934: who holds the slots, as their files say, the suspended ones first */
struct holders
{
	int n, susp;
	struct { char name[256]; long pid; int susp; } v[SLOTS_MAX];
};

/* The holder that taken slot file fd names, into h. Left out: what is not
** whole and as slot_get writes it (an older dch writes nothing), and a pid
** that is gone (a dead holder's line, the new one's not written yet). */
static void
slot_holder(int fd, struct holders *h)
{
	char b[300], *nm;
	ssize_t n = pread(fd, b, sizeof b, 0);
	long pid;
	int st = 0;

	if (n <= 0 || b[n - 1] != '\n' || !isdigit((unsigned char)b[0]))
		return;
	b[n - 1] = '\0';
	pid = strtol(b, &nm, 10);
	if (pid <= 0 || pid > INT_MAX || *nm++ != ' ' ||
	    nm + strlen(nm) != b + n - 1 || !name_ok(nm) ||
	    (kill((pid_t)pid, 0) < 0 && errno == ESRCH))
		return;
	proc_stat(pid, NULL, NULL, &st);
	if (st)
	{
		h->v[h->n++] = h->v[h->susp];
		n = h->susp++;
	}
	else
		n = h->n++;
	snprintf(h->v[n].name, sizeof h->v[n].name, "%s", nm);
	h->v[n].pid = pid;
	h->v[n].susp = st;
}

/* Has a its slot? Never waits: 0 when all are taken, by whom in h (may be
** NULL). No limit, or no usable folder: yes, without one. */
static int
slot_get(struct agent *a, struct holders *h)
{
	char dir[PATH_MAX], p[PATH_MAX + 32], b[sizeof a->name + 32];
	int n, fd, e;

	if (h)
		h->n = h->susp = 0;
	if (a->stop || (n = slot_limit()) == 0 ||
	    state_dir(dir, sizeof dir) < 0)
		return 1;
	while (n-- > 0)
	{
		snprintf(p, sizeof p, "%s/restart-slot.%d", dir, n);
		if ((fd = open(p, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC,
		               0600)) < 0)
			return 1;
		if (flock(fd, LOCK_EX | LOCK_NB) == 0)
		{
			/* who has it, for those that wait; it need not land */
			e = snprintf(b, sizeof b, "%ld %s\n", (long)getpid(),
			             a->name);
			if (ftruncate(fd, 0) == 0)
				(void)!write(fd, b, (size_t)e);
			a->slot = fd;
			return 1;
		}
		e = errno;
		if (h && e == EWOULDBLOCK)
			slot_holder(fd, h);
		close(fd);
		if (e != EWOULDBLOCK && e != EINTR)
			return 1;
	}
	return 0;
}

static void
slot_free(struct agent *a)
{
	if (a->slot >= 0)
	{
		(void)!ftruncate(a->slot, 0);
		close(a->slot);
	}
	a->slot = -1;
}

/* a waits for a slot: the line, or --json's phase with "holders" (#934). */
static void
slot_waits(const struct agent *a, const struct holders *h)
{
	int i;

	if (a->json)
	{
		fputs("{\"name\":", stdout);
		put_json_str(a->name);
		fputs(",\"phase\":\"queued\",\"holders\":[", stdout);
		for (i = 0; i < h->n; i++)
		{
			fputs(i ? ",{\"name\":" : "{\"name\":", stdout);
			put_json_str(h->v[i].name);
			printf(",\"pid\":%ld,\"suspended\":%s}", h->v[i].pid,
			       h->v[i].susp ? "true" : "false");
		}
		puts("]}");
	}
	else
	{
		printf("%s: paused, waiting for other agent restarts to finish",
		       a->name);
		for (i = 0; i < h->n && i < 3; i++)
			printf("%s%s (dch pid %ld%s)", i ? ", " : ": ", h->v[i].name,
			       h->v[i].pid, h->v[i].susp ? ", suspended" : "");
		if (h->n > 3)
			printf(" and %d more", h->n - 3);
		putchar('\n');
	}
	fflush(stdout);
}

/* One report line per agent; done = it reached a terminal state. */
static DCH_PRINTF(3, 4) void
ag_say(struct agent *a, int failed, const char *fmt, ...)
{
	va_list ap;
	char d[2048];
	const char *res = a->res ? a->res : failed ? "failed" : "ok";

	va_start(ap, fmt);
	vsnprintf(d, sizeof d, fmt, ap);
	va_end(ap);
	if (a->codex)
	{
		ag_codex_words(d, sizeof d);
		if (strcmp(res, "skipped") != 0)
			snprintf(d + strlen(d), sizeof d - strlen(d), "%s",
			         cl_unused());
	}
	stop_who = stop_ag = AG_WHO(a);
	json_mwarn = a->mwarn;	/* #823 */
	if (a->stop && strcmp(res, "ok") == 0 &&
	    stop_ok_norec(a->name, a->id[0] ? a->id : a->sid, a->json))
		;
	else if (a->stop || a->json)
		stop_print(a->name, res, strcmp(res, "ok") == 0 ? ""
		           : a->code ? a->code : a->step == AG_WAIT ? "not_idle"
		                                                  : "exit_failed",
		           d, a->ag.name, a->id[0] || !a->stop ? a->id : a->sid,
		           a->json);
	else
	{
		printf("%s: %s%s\n", a->name, failed ? "NOT restarted — " : "", d);
		fflush(stdout);
	}
	stop_who = "claude";
	stop_ag = NULL;
	json_mwarn = NULL;
	a->step = AG_DONE;
	slot_free(a);
}

/* Type the resume message. After /exit's prompt stopped background work
** (exit_ans) it says what, so the agent can re-arm it. */
static int
ag_type_resume(struct agent *a, const char *resume)
{
	char *m;
	int t;

	if (!a->exit_ans)
		return ag_type(a->path, resume, 1);	/* ty_key: ag_mode */
	if (!(m = malloc(strlen(resume) + sizeof a->work + 120)))
		return -1;
	sprintf(m, "%s At exit, Claude Code stopped background work that was "
	        "still running%s%s. Re-arm what is still needed.", resume,
	        a->work[0] ? ": " : "", a->work);
	t = ag_type(a->path, m, 1);
	free(m);
	return t;
}

/* Type the resume message into an agent we give up on, if the composer
** lets us. Returns how it went, for the report line. */
static const char *
ag_resume(struct agent *a, const char *resume)
{
	ag_mode(a, 1);
	if (claude_gate(a->path) != CG_EMPTY)
		return "NOT typed";
	switch (ag_type_resume(a, resume))
	{
	case 0:
		return "typed";
	case -2:
		return "typed but NOT sent (it did not land in the composer)";
	case -3:
		return "typed but NOT sent (it stayed in the composer through "
		       "every Enter)";
	default:
		return "NOT typed";
	}
}

/* The last `want` non-blank lines of raw pty output, escapes dropped,
** joined with " / " into out: what a crashed claude said last. */
static void
tail_lines(const unsigned char *t, size_t n, int want, char *out,
           size_t outsz)
{
	char *p = malloc(n + 1), *l, *keep[8];
	size_t i = 0, k = 0;
	int c = 0, j;

	out[0] = '\0';
	if (!p || want > 8)
	{
		free(p);
		return;
	}
	while (i < n)
		if (t[i] == 0x1b)
		{
			size_t el = esc_len(t + i, n - i);

			/* cursor moves and clears end a line; SGR does not */
			if (t[i + el - 1] != 'm')
				p[k++] = '\n';
			i += el;
		}
		else if (t[i] == '\r' || t[i] == '\n')
			p[k++] = '\n', i++;
		else if (t[i] < 0x20 || t[i] == 0x7f)
			i++;
		else
			p[k++] = (char)t[i++];
	p[k] = '\0';
	for (l = strtok(p, "\n"); l; l = strtok(NULL, "\n"))
	{
		l += strspn(l, " ");
		if (*l)
			keep[c++ % want] = l;
	}
	for (j = c > want ? c - want : 0; j < c; j++)
		snprintf(out + strlen(out), outsz - strlen(out), "%s%s",
		         out[0] ? " / " : "", keep[j % want]);
	free(p);
}

/* A master that does not answer is not a gone session: -1/-2 it went
** quiet, -4 with the socket still there is a refused connect (a full
** listen backlog). Only a missing socket means the session ended. */
static int
ag_quiet(const char *path, int st)
{
	struct stat sb;

	return st == -1 || st == -2 ||
	       (st == -4 && (stat(path, &sb) == 0 || errno != ENOENT));
}

/* Respawn the held session as claude --resume <id>. A master that did not
** answer may or may not have taken it: AG_START sends it again while the
** session still reads held. Only a refusal cancels, which ends the
** session. Returns 1 when it failed. */
static int
ag_relaunch(struct agent *a)
{
	char **nv = NULL, *m = NULL, eff[17];
	int nc = 0, st;

	/* Codex: the resume message goes as its PROMPT, nothing typed */
	if (!a->codex &&
	    (nv = resume_argv(a->argv, a->argc, a->tok, a->id,
	                      relaunch_effort(a->rec, a->id, a->argv, a->argc,
	                                      a->since, eff), &nc)))
	{
		/* #823: the folder for this launch, recomputed: the master gives
		** it to the child only; "" clears an earlier one */
		char md[PATH_MAX], cw[PATH_MAX], *mv[1] = { md };

		/* the master's: the relaunched claude's own */
		if (a->mpid <= 1 || proc_cwd(a->mpid, cw, sizeof cw) < 0)
			snprintf(cw, sizeof cw, "%s", a->ag.cwd);
		(void)memdir_get(nv, nc, memdir_hint(a->ag.name, a->ag.nsrc, 0),
		                 a->name, cw, md, sizeof md);
		snprintf(a->mwarn, sizeof a->mwarn, "%s", memdir_warn);
		if (respawn_req(a->path, 'm', mv, 1) != DCH_ST_OK && md[0])
			snprintf(a->mwarn, sizeof a->mwarn, "memory_dir_command: "
			         "the master did not take the folder");
	}
	/* a Claude whose resume_argv fails (no memory) stays nv = NULL (#826) */
	else if (a->codex && (m = strdup(a->rmsg)) &&
	         (nv = calloc((size_t)a->argc + 7 + 2 * (size_t)cx_ncfg,
		                     sizeof *nv)))
		nc = dch_codex_resume(a->argv, a->argc, a->tok, a->id, a->cwd, m,
		                      nv, cx_drop, cx_cfg, cx_ncfg);
	st = nv ? respawn_req(a->path, 'a', nv, nc) : -3;
	free(nv);
	free(m);
	if (st == DCH_ST_OK || ag_quiet(a->path, st))
	{
		a->step = AG_START;
		a->draw_by = wall_ms() + env_ms("DCH_AGENT_DRAW_MS", AG_DRAW_MS);
		return 0;
	}
	respawn_req(a->path, 'c', NULL, 0);
	ag_say(a, 1, a->codex ? "relaunch with codex resume %s was refused "
	       "(%d); session ended" : "relaunch with --resume %s was refused "
	       "(%d); session ended", a->id, st);
	return 1;
}

/* /exit left unsent in a composer Claude stays in: a later Enter there
** would end the session with no hold, so take it back out. The report's
** suffix. */
static const char *
exit_back(const char *path, const char *quit)
{
	if (!composer_holds(path, quit))
		return "";
	return ty_take_back(path, quit, env_ms("DCH_AGENT_LAND_MS", 30000))
	       == -5 ? (quit[1] == 'q' ? "; /quit taken back out of the composer"
	                          : "; /exit taken back out of the composer")
	             : quit[1] == 'q' ? "; /quit may still sit in the composer"
	             : "; /exit may still sit in the composer";
}

/* The id to resume into: the exit line's is primary; the record's (read
** right before /exit, as /clear rotates it) is the fallback and the
** cross-check. */
static void
ag_read_id(struct agent *a, const struct cmd_info *ci)
{
	char tid[64];

	if (resume_id(ci->tail, ci->tail_len, a->codex ? "codex resume"
	              : "--resume", tid, sizeof tid) < 0)
	{
		snprintf(a->id, sizeof a->id, "%s", a->sid);
		snprintf(a->note + strlen(a->note), sizeof a->note -
		         strlen(a->note), a->codex ? " (no resume line in the exit "
		         "output; used the thread id of its shell snapshot)" : " (no resume line"
		         " in the exit output; used the session record's id)");
	}
	else
	{
		snprintf(a->id, sizeof a->id, "%s", tid);
		if (strcmp(tid, a->sid) != 0)
			snprintf(a->note + strlen(a->note), sizeof a->note -
			         strlen(a->note), !a->sid[0] ? " (exit line said %s; "
			         "no %s id to cross-check)%.0s" : " (exit line said %s,"
			         " %s said %s; used the exit line)", tid, a->codex ?
			         "shell snapshot" : "session record", a->sid);
	}
}

/* The hold is armed and /exit typed: wait for the exit, then relaunch. */
static int
ag_exited(struct agent *a, const char *step_s)
{
	struct cmd_info ci;
	int st;

	st = cmd_query(a->path, &ci);
	if (ag_quiet(a->path, st))
	{
		if (wall_ms() < a->deadline)
			return 0;
		/* No cancel: to a held master it would end the session. */
		ag_say(a, 1, "the master stopped answering after /exit (silent "
		       "at the %s limit); hold left as is, it ends after "
		       "DCH_HOLD_MS; resume by hand: claude --resume %s",
		       step_s, a->sid);
		return 1;
	}
	if (st != 0)
	{
		ag_say(a, 1, "the session went away during /exit; resume by "
		       "hand: claude --resume %s", a->sid);
		return 1;
	}
	if (strcmp(ci.state, "held") != 0)
	{
		if (strcmp(ci.state, "running") == 0)
			ag_say(a, 1, "the hold was dropped (expired or cancelled) "
			       "before claude exited (session %s)", a->sid);
		else if (wall_ms() >= a->deadline)
		{
			respawn_req(a->path, 'c', NULL, 0);
			ag_say(a, 1, "/exit did not end claude within %s; hold "
			       "cancelled, claude left running (session %s)%s%s",
			       step_s, a->sid, a->note, exit_back(a->path, AG_QUIT(a)));
		}
		cmd_info_free(&ci);
		return a->step == AG_DONE;
	}
	/* Crashed instead of a clean /exit: nothing to resume into. The
	** cancel ends the session, as the exit would have unarmed. */
	if (ci.sig > 0 || ci.code != 0)
	{
		char last[300];

		/* The session, and its screen, go with the cancel: keep what
		** claude said last in the report. */
		tail_lines(ci.tail, ci.tail_len, 3, last, sizeof last);
		respawn_req(a->path, 'c', NULL, 0);
		if (ci.sig > 0)
			ag_say(a, 1, "claude died on signal %d instead of exiting;"
			       " not relaunched, session ended%s%s%s; resume by "
			       "hand: claude --resume %s", ci.sig,
			       last[0] ? " (last output: " : "", last,
			       last[0] ? ")" : "", a->sid);
		else
			ag_say(a, 1, "claude exited with status %d instead of 0;"
			       " not relaunched, session ended%s%s%s; resume by "
			       "hand: claude --resume %s", ci.code,
			       last[0] ? " (last output: " : "", last,
			       last[0] ? ")" : "", a->sid);
		cmd_info_free(&ci);
		return 1;
	}
	ag_read_id(a, &ci);
	cmd_info_free(&ci);
	a->deadline = wall_ms() + env_ms("DCH_AGENT_STEP_MS", 60000);
	json_phase(a->name, "relaunching", a->json);
	a->code = "relaunch_failed";
	return ag_relaunch(a);
}

static int stop_recorded(const char *path, long since, char *sid,
                         size_t sidsz);

/* --stop, claude the session's command: the hold is armed and /exit
** typed. Once claude is gone — the session held, or claude gone under a
** wrapper that still runs — the exit line's id goes into the marker and the
** session ends. Not gone in time: disarmed, claude told to carry on. */
static int
stop_exited(struct agent *a, const char *step_s, const char *resume)
{
	struct cmd_info ci;
	const char *why;
	int st = cmd_query(a->path, &ci), held = 0, gone = 0;

	if (st == 0)
	{
		held = strcmp(ci.state, "held") == 0;
		gone = held || kill((pid_t)a->cpid, 0) < 0;
		if (!gone)
			cmd_info_free(&ci);
	}
	if (!gone && st == 0)
	{
		if (wall_ms() < a->deadline)
			return 0;
		/* Not held: this only disarms. Then the marker goes, but only
		** while claude provably runs: its session file stays, so the
		** record keeps tracking it (a /clear's new id too). One that quit
		** right after the check keeps the marker, and with it the id. */
		respawn_req(a->path, 'c', NULL, 0);
		if (kill((pid_t)a->cpid, 0) == 0)
			stop_mark(a->path, NULL, 1);
		why = exit_back(a->path, AG_QUIT(a));	/* before the resume message */
		ag_say(a, 1, "/exit did not end claude within %s%s%s; resume "
		       "message %s", step_s, a->note, why, ag_resume(a, resume));
		return 1;
	}
	if (!gone && ag_quiet(a->path, st))
	{
		if (wall_ms() < a->deadline)
			return 0;
		/* Claude may be gone already: the marker is all that keeps its
		** id, so it stays and the held master's end records "stopped"
		** with it. A claude still running gets a later --stop. */
		ag_say(a, 1, "the master stopped answering after /exit within %s;"
		       " its .stopped marker stays, so the record ends stopped "
		       "with the id; resume message %s; resume by hand: claude "
		       "--resume %s; if claude is still running, run dch --stop "
		       "%s again", step_s, ag_resume(a, resume), a->sid, a->name);
		return 1;
	}
	if (st != 0)
	{
		/* The master read the marker on its way out (it went first in
		** its atexit order): a record that ended stopped with an id is
		** a stop, whatever took the session down. */
		if (stop_recorded(a->path, (long)(a->t_sent / 1000), a->id,
		                  sizeof a->id) == 0)
		{
			a->res = "ok";
			a->code = "";
			ag_say(a, 0, "(the session ended on its own during /exit; "
			       "its record kept the id)");
			return 0;
		}
		ag_say(a, 1, "the session went away during /exit; resume by "
		       "hand: claude --resume %s", a->sid);
		return 1;
	}
	/* Under a wrapper, the exit line may still sit in the pty: give the
	** master a tick to read it into the tail. */
	if (!held && !a->ok_since)
	{
		cmd_info_free(&ci);
		a->ok_since = wall_ms();
		return 0;
	}
	ag_read_id(a, &ci);
	cmd_info_free(&ci);
	snprintf(a->ag.sid, sizeof a->ag.sid, "%s", a->id);
	json_phase(a->name, "ending", a->json);
	if ((why = stop_end(a->name, a->path, a->mpid, a->codex ? NULL : &a->ag)))
	{
		a->code = "end_failed";
		ag_say(a, 1, "claude quit (claude --resume %s), but %s", a->id,
		       why);
		return 1;
	}
	a->res = "ok";
	a->code = "";
	ag_say(a, 0, "%s", a->note[0] ? a->note + 1 : "");
	return 0;
}

/* Is the Codex of a provably idle on this read (#659)? Its empty main
** composer (gate: no dialog, draft, queue or steer block), no busy row
** (` to interrupt)`, spec A2), and the screen the same as the last read:
** a streaming answer hides the busy row but repaints. Held for the settle
** by the caller. shortcut: screen only, no rollout task_complete read;
** a turn silent between tool calls with its busy row hidden would pass
** after the settle; upgrade by reading the rollout's last task event. */
static int
codex_idle(struct agent *a)
{
	char *txt, *dim, *fold;
	unsigned long h = 5381;
	const char *c;
	int g, busy, steady;

	if (!(txt = screen_faint(a->path, &dim, &g)))
	{
		snprintf(a->why, sizeof a->why, "%s", g == CG_NOVT ? "no mirror"
		         : cg_why[CG_UNKNOWN]);
		a->scr = 0;
		return 0;
	}
	g = gate_screen(txt, dim, 0);
	fold = tail_fold(txt, strlen(txt));
	busy = !fold || det_match(det_working, sizeof(det_working) /
	                          sizeof(det_working[0]), fold);
	for (c = txt; *c; c++)
		h = h * 33 + (unsigned char)*c;
	free(fold);
	free(txt);
	free(dim);
	steady = h == a->scr;
	a->scr = h;
	snprintf(a->why, sizeof a->why, "%s", busy ? "working (its busy row is "
	         "on screen)" : g != CG_EMPTY ? cg_why[g] : !steady
	         ? "its screen is still changing" : "");
	return !busy && g == CG_EMPTY && steady;
}

/* Why the Codex at pid is not paused and /quit (#659), or NULL. Only a
** --no-daemon one ends its turn with the TUI: attached to the daemon or a
** --remote server, /quit leaves the turn running (spec B). */
static const char *
codex_daemon(long pid)
{
	char **v = proc_argv(pid);
	int k, nd = 0, rem = 0;

	for (k = 0; v && v[k] && strcmp(v[k], "--") != 0; k++)
	{
		nd |= strcmp(v[k], "--no-daemon") == 0;
		rem |= strcmp(v[k], "--remote") == 0 ||
		       strncmp(v[k], "--remote=", 9) == 0;
	}
	free(v);
	return !v ? "codex's command line cannot be read"
	       : rem ? "codex runs with --remote: /quit would leave its turn "
	               "running on the server"
	       : !nd ? "codex runs attached to its daemon (no --no-daemon): "
	               "/quit would leave its turn running"
	       : NULL;
}

/* Is the Codex at pid stale (#659)? Codex keeps no version record (spec
** G), so: its executable is gone, or was written (mtime) or replaced
** (ctime) after the process started. Unknown start: stale. */
static int
codex_stale(long pid)
{
	char path[4096];
	struct stat st;
	time_t t = proc_started(pid);

	return t < 0 || proc_exe(pid, path, sizeof path) < 0 ||
	       stat(path, &st) < 0 || st.st_mtime > t || st.st_ctime > t;
}

/* A Codex's word in the session argv (its index), argc when it runs inside
** the session's shell. */
static int
codex_tok(char **argv, int argc)
{
	int at = dch_codex_tui_word(argv);

	return at >= 0 && at < argc ? at : argc;
}

/* #919: the relaunched claude at pid drew nothing by its draw time. The
** first time: arm a hold, SIGTERM exactly that pid, and let AG_START's held
** path relaunch it with --resume (ag_relaunch, the one place a relaunch is
** armed: a pre-launch wait goes there). The resume message was never typed,
** so it is typed once, after the retry draws. Else, or when the kill does
** not take (stuck: why), the session needs you: its .relaunch turns
** "never_drew <reason>" (state blocked); only rewritten in place, so a
** claude that drew meanwhile (the master removed it) is waited for again.
** Stuck, the SIGTERM may still be pending (a launch the OS holds before it
** runs) and kill it later: the relaunch stays armed, so that exit starts
** claude --resume instead of ending the session. Limit: the arm lasts
** DCH_RESPAWN_TTL_MS (300 s); held longer than the draw time + the step
** limit + that, the session is still lost.
** Returns 1 when it ended in failure. */
static int
ag_nodraw(struct agent *a, long pid, long step, const char *stuck)
{
	char why[400], p[1200];
	long dw = env_ms("DCH_AGENT_DRAW_MS", AG_DRAW_MS) / 1000;
	long long at;
	int fd, refused = 0;

	if (!a->hung && !stuck)
	{
		int held = respawn_req(a->path, 'h', NULL, 0) == DCH_ST_OK;

		/* it drew while the hold was armed: never kill a process that
		** has anything on screen (a trust prompt, say) */
		if (held && relaunch_file(a->path, NULL, 0, &at) != RL_DRAWING)
		{
			respawn_req(a->path, 'c', NULL, 0);
			return 0;
		}
		if (held && kill((pid_t)pid, SIGTERM) == 0)
		{
			a->hung = pid;
			a->deadline = wall_ms() + step;
			snprintf(a->note + strlen(a->note), sizeof a->note -
			         strlen(a->note), " (the first relaunch, pid %ld, drew "
			         "nothing within %lds: killed it and relaunched once)",
			         pid, dw);
			return 0;
		}
		respawn_req(a->path, 'c', NULL, 0);	/* live: only disarms */
		snprintf(why, sizeof why, "pid %ld drew nothing within %lds and "
		         "could not be killed for a retry", pid, dw);
	}
	else if (stuck)
	{
		snprintf(why, sizeof why, "pid %ld drew nothing within %lds and %s",
		         pid, dw, stuck);
		/* Armed before the marker is written: an exit in between starts
		** the new claude, whose "relaunching" is then overwritten until
		** it draws (that removes the file). The other order could leave
		** "relaunching" with nobody to end it. A refusal is reported
		** there, under this code. */
		a->code = "never_drew";
		refused = ag_relaunch(a);
	}
	else
		snprintf(why, sizeof why, "it drew nothing within %lds, again after "
		         "pid %ld was killed and relaunched once", dw, a->hung);
	if (snprintf(p, sizeof p, "%s.relaunch", a->path) >= (int)sizeof p ||
	    (fd = open(p, O_WRONLY | O_TRUNC | O_NOFOLLOW | O_CLOEXEC)) < 0)
	{
		if (!stuck)
			return 0;	/* it drew: the composer wait goes on */
	}
	else
	{
		dprintf(fd, "never_drew %s\n", why);
		close(fd);
	}
	if (refused)
		return 1;
	a->code = "never_drew";
	ag_say(a, 1, "relaunched with --resume %s, but %s; needs you: kill pid "
	       "%ld, %s; resume message not typed%s", a->id, why, pid,
	       stuck ? "which relaunches it (after 5 min: resume with no message)"
	       : "then resume with no message", a->note);
	return 1;
}

/* One poll of one agent. Returns 1 when it ended in failure. */
static int
ag_tick(struct agent *a, long tmo, long settle, const char *resume)
{
	long step = env_ms("DCH_AGENT_STEP_MS", 60000);
	long long now = wall_ms(), at;
	char step_s[32];
	struct crec r;
	int g, ready, idle, busy, settled, slot, look;
	static struct holders h;

	snprintf(step_s, sizeof step_s, "%lds", step / 1000);
	ag_mode(a, 0);
	if (a->step == AG_EXIT)
	{
		/* Our /exit asked Claude to quit; with background work left it
		** asks first. The pause already told the agent to stop it all,
		** so confirm the exit, as /exit did before the prompt existed. */
		if (!a->codex && !a->exit_ans &&
		    exit_prompt(a->path, a->work, sizeof a->work) &&
		    ty_push(a->path, "1", 0) == 0)
		{
			a->exit_ans = 1;
			snprintf(a->note + strlen(a->note),
			         sizeof a->note - strlen(a->note), " (at /exit claude "
			         "stopped the background work it still ran: %s)",
			         a->work[0] ? a->work : "unlisted");
		}
		return a->stop ? stop_exited(a, step_s, resume)
		               : ag_exited(a, step_s);
	}
	if (a->step == AG_START)
	{
		struct cmd_info ci;
		int st = cmd_query(a->path, &ci);

		if (ag_quiet(a->path, st))
		{
			if (now < a->deadline)
				return 0;
			ag_say(a, 1, "relaunched with --resume %s, but the master "
			       "stopped answering (silent at the %s limit); resume "
			       "message not typed", a->id, step_s);
			return 1;
		}
		if (st != 0)
		{
			ag_say(a, 1, "relaunched with --resume %s, but it exited "
			       "and the session ended", a->id);
			return 1;
		}
		/* Still held: the relaunch went to a stalled master and never
		** applied (the relaunched claude is not armed, so it never reads
		** held). Send it again, within the same step limit. */
		if (strcmp(ci.state, "held") == 0)
		{
			cmd_info_free(&ci);
			if (now < a->deadline)
				return ag_relaunch(a);
			ag_say(a, 1, "relaunched with --resume %s, but claude did not "
			       "start within %s; hold left as is, it ends after "
			       "DCH_HOLD_MS", a->id, step_s);
			return 1;
		}
		/* dch never arms the relaunched claude, so "armed" here is a late
		** duplicate 'a': a relaunch that timed out, was re-sent above while
		** the session read held, then applied after all. Disarm it once,
		** or claude's next exit would relaunch it again. Not held, so 'c'
		** only disarms (a held session would end on it). */
		/* #919: the hung claude killed for its retry is not reaped yet;
		** the hold armed for it is ours, not a late duplicate */
		if (a->hung > 0 && ci.pid == a->hung)
		{
			cmd_info_free(&ci);
			if (now < a->deadline)
				return 0;
			return ag_nodraw(a, a->hung, step, "did not exit on SIGTERM");
		}
		if (strcmp(ci.state, "armed") == 0)
			respawn_req(a->path, 'c', NULL, 0);
		/* Codex: the resume message went as its PROMPT; it is back once
		** a Codex runs in the session again */
		if (a->codex)
		{
			long cx = ci.pid > 0 ? dch_codex_below(ci.pid) : 0;

			cmd_info_free(&ci);
			if (cx > 0)
			{
				ag_say(a, 0, "codex resumed %s, the resume message as its "
				       "prompt%s", a->id, a->note);
				return 0;
			}
			if (now < a->deadline)
				return 0;
			ag_say(a, 1, "relaunched with codex resume %s, but no codex "
			       "runs in the session within %s", a->id, step_s);
			return 1;
		}
		/* #919: the relaunched claude drew nothing (its master's draw
		** watch): kill it and relaunch once, or give up as needs-you */
		if ((now >= a->draw_by || now >= a->deadline) && ci.pid > 0 &&
		    relaunch_file(a->path, NULL, 0, &at) == RL_DRAWING)
		{
			long pid = ci.pid;

			cmd_info_free(&ci);
			return ag_nodraw(a, pid, step, NULL);
		}
		/* #928: it drew: the next restart may begin */
		if (relaunch_file(a->path, NULL, 0, &at) != RL_DRAWING)
			slot_free(a);
		/* #920: a trust or model-switch prompt takes Enter and Esc as an
		** answer (the trust one's default exits): stop, it is the human's */
		if ((g = ask_stands(&a->ask, a->path, a->deadline)) != 0)
		{
			cmd_info_free(&ci);
			if (g == 1)
				return 0;
			a->code = "prompt";
			ag_say(a, 1, "relaunched with --resume %s, but %s; nothing "
			       "typed, resume message not typed", a->id, a->ask.ask);
			return 1;
		}
		g = CG_UNKNOWN;
		busy = ci.pid > 0 && claude_find(ci.pid, 1, &r) > 0;
		if (busy && !(busy = strcmp(r.status, "idle") != 0) &&
		    (g = claude_gate(a->path)) == CG_EMPTY)
		{
			int old = strcmp(r.ver, a->want) != 0;
			int t;

			cmd_info_free(&ci);
			json_phase(a->name, "resuming", a->json);
			t = ag_type_resume(a, resume);
			a->code = t == -3 ? "not_submitted" : "not_typed";
			if (t == -1)
			{
				ag_say(a, 1, "relaunched with --resume %s on claude %s, "
				       "but could not type the resume message",
				       a->id, r.ver);
				return 1;
			}
			if (t != 0)
			{
				ag_say(a, 1, "relaunched with --resume %s on claude %s, "
				       "but the resume message %s", a->id, r.ver,
				       t == -3 ? "stayed in the composer through every "
				       "Enter" : "did not land in the composer; Enter "
				       "not pressed");
				return 1;
			}
			if (strcmp(r.sid, a->id) != 0)
				snprintf(a->note + strlen(a->note),
				         sizeof a->note - strlen(a->note),
				         " (the new record says session %s)", r.sid);
			a->code = "not_updated";
			if (old)
				ag_say(a, 1, "relaunched with --resume %s, but still "
				       "on claude %s (expected %s)%s", a->id, r.ver,
				       a->want, a->note);
			else
				ag_say(a, 0, "claude %s -> %s, resumed %s%s", a->ver,
				       r.ver, a->id, a->note);
			return old;
		}
		cmd_info_free(&ci);
		if (now < a->deadline)
			return 0;
		/* busy: the gate was never read, cg_why[g] would blame the screen */
		ag_say(a, 1, "relaunched with --resume %s, but no empty composer "
		       "within %s (%s%s); resume message not typed", a->id, step_s,
		       busy ? "claude is not idle, status " : g == CG_NOVT
		       ? "no mirror" : cg_why[g], busy ? r.status : "");
		return 1;
	}

	/* AG_WAIT: is the pause consumed and the agent idle, for a while? */
	/* #928: its slot first, so what is checked below holds at the /exit */
	settled = a->ok_since && now - a->ok_since >= settle;
	look = settled && a->queued < 2 && now >= a->look;
	slot = settled && slot_get(a, look ? &h : NULL);
	if (a->codex ? kill((pid_t)a->cpid, 0) < 0
	             : claude_find(a->cpid, 0, &r) == 0 || r.pid != a->cpid)
	{
		a->code = a->codex ? "codex_exited" : "claude_exited";
		ag_say(a, 1, "claude exited while pausing");
		return 1;
	}
	if (a->codex)
		ready = codex_idle(a);
	else
	{
		if (strcmp(r.status, "busy") == 0 && r.upd >= a->t_sent)
			a->saw_busy = 1;
		g = claude_gate(a->path);
		/* Busy after the push proves the message was taken; an idle stamp
		** newer than the push does too, unless the message sits queued —
		** a turn that ends with one queued is idle for a moment first. */
		/* "shell": idle, a background shell still running. The pause told the
		** agent to stop them; one still there DCH_AGENT_SHELL_MS after its
		** status says so is one it does not see (civ2-qa: "no background
		** shells" over Claude's "2 shells still running"), and /exit's prompt
		** stops it (ag_tick). */
		idle = strcmp(r.status, "idle") == 0 ||
		       (strcmp(r.status, "shell") == 0 && r.upd > a->t_sent &&
		        now - r.upd >= env_ms("DCH_AGENT_SHELL_MS", 60000));
		ready = (a->saw_busy || (r.upd > a->t_sent && g != CG_QUEUED)) &&
		        idle && g == CG_EMPTY;
		if (!ready && g == CG_EMPTY)
			snprintf(a->why, sizeof a->why, "status %s", r.status);
		else if (!ready)
			snprintf(a->why, sizeof a->why, "status %s, %s", r.status,
			         g == CG_NOVT ? "no mirror" : cg_why[g]);
	}
	if (!ready)
		;
	else if ((g = detect_agents(a->name)) > 0)
	{
		ready = 0;
		snprintf(a->why, sizeof a->why, "%d subagent%s running", g,
		         g == 1 ? "" : "s");
	}
	else
		snprintf(a->why, sizeof a->why, "idle, settling");
	if (!ready)
	{
		a->ok_since = 0;
		slot_free(a);
	}
	else if (!a->ok_since)
		a->ok_since = now;
	if (ready && settled && !slot)
	{
		/* not the agent's fault: its time limit starts over */
		a->deadline = now + tmo;
		if (look)
			a->look = now + 5000;
		/* once, and once more when a holder is suspended (#934): that
		** one needs a person */
		if (look && (!a->queued || h.susp))
		{
			a->queued = h.susp ? 2 : 1;
			slot_waits(a, &h);
		}
		return 0;
	}
	if (ready && settled)
	{
		const char *why;
		char cxh[1200], cxt[64];
		int st;

		a->code = "exit_failed";
		/* --stop keeps the agent for --revive: its launch command can
		** only be read while claude runs. */
		if (a->stop && !a->codex && dch_agent_probe(a->ci.pid, &a->ag) < 0)
		{
			ag_say(a, 1, "could not read claude's launch command; "
			       "resume message %s", ag_resume(a, resume));
			return 1;
		}
		/* #823: a relaunch's Claude name and cwd, read while it runs */
		if (!a->stop && !a->codex && memdir_on() &&
		    dch_agent_probe(a->ci.pid, &a->ag) == 0)
		{
			free(a->ag.launch);
			a->ag.launch = NULL;
		}
		/* Taken now, not at pause time: /clear rotates it. A Codex's
		** thread seen live (#655), the fallback to its exit line's; the
		** one seen before the pause stays when it cannot be read now. */
		if (!a->codex)
			snprintf(a->sid, sizeof a->sid, "%s", r.sid);
		else if (dch_codex_thread(a->cpid, cxt, sizeof cxt, cxh,
		                          sizeof cxh) == 0)
			snprintf(a->sid, sizeof a->sid, "%s", cxt);
		/* --stop, claude typed into the shell: no /exit, the shell would
		** run whatever followed claude on its line. The record's id goes
		** into the marker and the hangup ends shell and claude together. */
		if (a->stop && a->tok == a->argc)
		{
			snprintf(a->id, sizeof a->id, "%s", a->sid);
			snprintf(a->ag.sid, sizeof a->ag.sid, "%s", a->sid);
			json_phase(a->name, "ending", a->json);
			/* a Codex's marker is empty: the record keeps its thread */
			if ((why = stop_end(a->name, a->path, a->mpid,
			                    a->codex ? NULL : &a->ag)))
			{
				a->code = "end_failed";
				ag_say(a, 1, "%s; resume message %s", why,
				       ag_resume(a, resume));
				return 1;
			}
			a->res = "ok";
			a->code = "";
			ag_say(a, 0, "%s", "");
			return 0;
		}
		json_phase(a->name, "exiting", a->json);
		st = respawn_req(a->path, 'h', NULL, 0);
		if (st != DCH_ST_OK)
		{
			ag_say(a, 1, "could not arm the hold (%d); resume message "
			       "%s", st, ag_resume(a, resume));
			return 1;
		}
		/* --stop: a record refresh after /exit must keep the agent */
		if (a->stop && stop_mark(a->path, a->codex ? NULL : &a->ag, 0) < 0)
		{
			stop_mark(a->path, NULL, 1);
			respawn_req(a->path, 'c', NULL, 0);
			ag_say(a, 1, "could not write its .stopped marker; resume "
			       "message %s", ag_resume(a, resume));
			return 1;
		}
		/* -3 (still in the composer) goes on to AG_EXIT: claude may be
		** gone already, and a cancel would end a held session; AG_EXIT
		** cancels safely if it never exits. */
		if ((st = ag_type(a->path, AG_QUIT(a), 0)) != 0 && st != -3)
		{
			if (a->stop)
				stop_mark(a->path, NULL, 1);
			respawn_req(a->path, 'c', NULL, 0);
			ag_say(a, 1, "%s; hold cancelled%s%s", st == -2
			       ? "/exit did not land in the composer, Enter not "
			         "pressed" : "could not type /exit",
			       a->stop ? "; resume message " : "",
			       a->stop ? ag_resume(a, resume) : "");
			return 1;
		}
		a->step = AG_EXIT;
		a->deadline = now + step;
		a->ok_since = 0;
		return 0;
	}
	if (now < a->deadline)
		return 0;
	ag_say(a, 1, "not ready within %lds (%s); resume message %s", tmo / 1000,
	       a->why, ag_resume(a, resume));
	return 1;
}

/* SIGINT/SIGTERM/SIGHUP during the agent step: the first one is noted, so
** agents still waiting to pause get the resume message instead of staying
** paused; a second one stops the wait for the rest once the step in hand
** is through (an armed hold gets its /exit, a marker stays), each reported
** with its id; a third exits at once. */
static volatile sig_atomic_t ag_sig, ag_sig2;

static void
ag_on_sig(int sig)
{
	if (ag_sig2)
		_exit(128 + sig);
	if (ag_sig)
		ag_sig2 = sig;
	else
		ag_sig = sig;
}

/* The agent step of `--restart --include-agents`: every session, or only
** `only` when non-NULL; json = --json's NDJSON. Returns the number of
** agents that were attempted and failed. */
static int ag_run(struct agent *ag, int na, const char *pmsg,
                  const char *rmsg);

/* --stop's and --include-agents' skip for a Codex with no thread id. */
static const char cx_no_thread[] = "codex's thread id is unknown (no shell "
	"snapshot names it: no turn yet, or snapshots are off); left running, "
	"nothing typed";

static int
restart_agents(int force, const char *only, int json)
{
	struct slist sl = {0}, cur = {0};
	struct agent *ag;
	const char *pmsg = getenv("DCH_PAUSE_MSG"), *rmsg = getenv("DCH_RESUME_MSG");
	const char *self = getenv("DCH_SESSION");
	char selfb[256], onlyb[256], want[64] = "";
	int na = 0, k, fails, said = 0, again = -1, unready = 0;

	if (!pmsg || !*pmsg)
		pmsg = ag_pause_msg;
	if (!rmsg || !*rmsg)
		rmsg = ag_resume_msg;
	if (self && *self)
		self = canon_name(self, selfb, sizeof selfb);
	if (only)
		only = canon_name(only, onlyb, sizeof onlyb);
	list_sessions(&sl);
	ag = calloc((size_t)sl.n + 1, sizeof *ag);
	if (!ag)
	{
		slist_free(&sl);
		return 1;
	}
	for (k = 0; k < sl.n; k++)
	{
		struct agent *a = &ag[na];
		char mpath[8192], mcwd[PATH_MAX], jcwd[PATH_MAX], rc[PATH_MAX];
		const char *skip = NULL, *code = NULL;
		struct crec r;
		long mpid, cx = 0;
		int st, n;

		if (only && strcmp(sl.v[k], only) != 0)
			continue;
		/* an older dch does not drive a newer master's agents either */
		if (!force && master_newer(session_version(sl.v[k])))
			continue;
		memset(a, 0, sizeof *a);	/* a skipped session's slot is reused */
		stop_ag = NULL;
		snprintf(a->name, sizeof a->name, "%s", sl.v[k]);
		session_sock_path(sl.v[k], a->path, sizeof a->path);
		a->json = json;
		st = cmd_query(a->path, &a->ci);
		if (st == DCH_ST_UNSUP)
		{
			stop_print(a->name, "skipped", "old_master", "its master "
			           "predates agent restart (--respawn/--cmd)", "", "",
			           json);
			said++;
			continue;
		}
		if (st != 0 && again == k)
		{
			stop_print(a->name, "failed", "claude_exited", "the session "
			           "ended while its new claude binary was launched for "
			           "the first time; nothing typed", "", "", json);
			unready++;
			said++;
		}
		if (st != 0)
			continue;	/* dead socket: nothing to restart */
		a->argv = a->ci.argv;
		a->argc = a->ci.argc;
		a->tok = dch_claude_tok(a->argv, a->argc);
		n = a->ci.pid > 0 && strcmp(a->ci.state, "held") != 0
		    ? agent_front(a->ci.pid, &r, &cx) : 0;
		mpid = a->ci.pid > 0 ? proc_ppid(a->ci.pid) : -1;
		/* a Codex in front: paused, /quit and resumed (#659) */
		if (n < 0)
		{
			n = 0;
			a->codex = 1;
			a->tok = codex_tok(a->argv, a->argc);
		}
		if (n == 0 && !a->codex && a->tok == a->argc)
		{
			if (json)
				stop_print(a->name, "skipped", "not_claude", "no claude "
				           "runs in the session", "", "", 1);
			cmd_info_free(&a->ci);
			continue;	/* no Claude in this session */
		}
		if (strcmp(a->ci.state, "running") != 0)
		{
			/* Someone else's respawn owns the session's next exit. */
			snprintf(a->why, sizeof a->why, "a respawn is pending (%s)",
			         a->ci.state);
			stop_print(a->name, "skipped", "respawn_pending", a->why, "",
			           "", json);
			said++;
			cmd_info_free(&a->ci);
			continue;
		}
		said++;
		mpath[0] = mcwd[0] = '\0';
		if (mpid > 1 && proc_env_value(mpid, "PATH", mpath,
		                               sizeof mpath) < 0)
			snprintf(mpath, sizeof mpath, "%s",
			         getenv("PATH") ? getenv("PATH") : "");
		if (mpid > 1 && proc_cwd(mpid, rc, sizeof rc) == 0 &&
		    !realpath(rc, mcwd))
			mcwd[0] = '\0';
		/* Resumed in its own cwd (-C), so no cwd check. */
		if (cx > 0)
		{
			if ((skip = codex_daemon(cx)))
				code = "codex_daemon";
			else if (a->tok == a->argc)
				skip = "codex was started inside the session's shell, "
				       "not as its command", code = "in_shell";
			else if (proc_depth((long)getpid(), cx) >= 0 ||
			         (self && strcmp(self, a->name) == 0))
				skip = "run from outside dch to restart this one",
				code = "self";
			else if (proc_cwd(cx, rc, sizeof rc) < 0 ||
			         !realpath(rc, a->cwd))
				skip = "codex's cwd cannot be read",
				code = "cwd_unknown";
			/* never `codex resume ""`: known before anything is typed */
			else if (dch_codex_thread(cx, a->sid, sizeof a->sid, rc,
			                          sizeof rc) < 0)
				skip = cx_no_thread, code = "no_thread";
		}
		else if (n == 0)
			skip = "claude is its command, but no live claude "
			       "session record joins it", code = "no_record";
		/* No /exit there: the shell would run whatever followed claude
		** on its line (`claude && git push`, a loop). */
		else if (a->tok == a->argc)
			skip = "claude was started inside the session's shell, "
			       "not as its command", code = "in_shell";
		else if (proc_depth((long)getpid(), r.pid) >= 0 ||
		         (self && strcmp(self, a->name) == 0))
			skip = "run from outside dch to restart this one",
			code = "self";
		else if (!mcwd[0] || !realpath(r.cwd, jcwd) ||
		         strcmp(mcwd, jcwd) != 0)
			skip = "claude's cwd is not the session's launch cwd",
			code = "cwd_mismatch";
		else
		{
			char why[80];
			int waited = again == k;	/* told already */
			int v = claude_installed(a->argv[a->tok], mpath, mcwd,
			                         a->want, sizeof a->want,
			                         a->name, json, &waited, why,
			                         sizeof why);

			/* minutes may have passed: the session is looked at again,
			** once, before anything is typed into it */
			if (waited && v == 0 && again != k)
			{
				again = k--;
				said--;
				cmd_info_free(&a->ci);
				continue;
			}
			if (v == -2)
			{
				char d[300];

				snprintf(d, sizeof d, "the new claude binary is not ready: "
				         "its first `claude --version` %s; nothing typed, "
				         "claude %s keeps running", why, r.ver);
				stop_ag = "claude";
				stop_print(a->name, "failed", "binary_not_ready", d, "",
				           "", json);
				stop_ag = NULL;
				unready++;
				cmd_info_free(&a->ci);
				continue;
			}
			if (v < 0)
				skip = "cannot run `claude --version` as the session "
				       "would (its PATH and cwd)", code = "version_unknown";
		}
		stop_ag = cx > 0 ? "codex" : "claude";
		if (skip)
		{
			stop_print(a->name, "skipped", code, skip, "", "", json);
			stop_ag = NULL;
			cmd_info_free(&a->ci);
			continue;
		}
		if (cx > 0 && (force || codex_stale(cx)))
		{
			a->cpid = cx;
			na++;
			continue;
		}
		if (cx > 0)
		{
			/* as Claude's "current", in its own words: no version */
			snprintf(rc, sizeof rc, "%s%salready on the installed codex "
			         "(its binary is unchanged since it started)",
			         json ? "" : a->name, json ? "" : ": ");
			if (json)
				stop_print(a->name, "skipped", "current", rc, "", "", 1);
			else
				slist_push(&cur, rc);
			stop_ag = NULL;
			cmd_info_free(&a->ci);
			continue;
		}
		a->cpid = r.pid;
		a->since = (long)proc_started(r.pid);
		snprintf(a->rec, sizeof a->rec, "%s", r.rec);
		snprintf(a->ver, sizeof a->ver, "%s", r.ver);
		if (n > 1 && !json)
			printf("%s: %d claude processes in the session; "
			       "restarting the outermost (pid %ld)\n", a->name, n,
			       a->cpid);
		if (force || strcmp(a->ver, a->want) != 0)
		{
			na++;
			continue;
		}
		snprintf(rc, sizeof rc, "%s%salready on claude %s%s",
		         json ? "" : a->name, json ? "" : ": ", a->want,
		         cl_model || cl_effort ? CL_CURRENT : "");
		if (json)	/* no summary line: cur stays empty */
			stop_print(a->name, "skipped", "current", rc, "", "", 1);
		else
			slist_push(&cur, rc);
		stop_ag = NULL;
		snprintf(want, sizeof want, "%s", a->want);
		said -= n == 1;
		cmd_info_free(&a->ci);
	}
	stop_ag = NULL;
	slist_free(&sl);
	if (cur.n && !na && !said && !only)
		printf("all claude agents already on claude %s%s\n", want,
		       cl_model || cl_effort ? CL_CURRENT : "");
	else
		for (k = 0; k < cur.n; k++)
			puts(cur.v[k]);
	slist_free(&cur);
	fflush(stdout);
	fails = ag_run(ag, na, pmsg, rmsg);
	for (k = 0; k < na; k++)
		cmd_info_free(&ag[k].ci);
	free(ag);
	return fails + unready;
}

/* #921: minutes may lie between the check that listed a and its pause (the
** first launch of another session's new binary): is a->cpid still its
** agent? 0 yes, or a silent master (the gate's to report); 1 reported as
** skipped, 2 as failed, nothing typed. A replaced agent fails a --stop: the
** session it was to end still runs. */
static int
ag_changed(struct agent *a)
{
	struct cmd_info ci;
	const char *pre = a->stop || a->json ? "" : "skipped — ";
	int st = cmd_query(a->path, &ci), ran, same;

	if (ag_quiet(a->path, st))
		return 0;
	if (st != 0)
	{
		a->code = a->codex ? "codex_exited" : "claude_exited";
		ag_say(a, 1, "the session ended before its pause; nothing typed");
		return 2;
	}
	ran = strcmp(ci.state, "running") == 0;
	same = ci.pid > 0 && proc_depth(a->cpid, ci.pid) >= 0;
	if (!ran)
	{
		a->code = "respawn_pending";
		a->res = "skipped";
		ag_say(a, 0, "%sa respawn is pending (%s)", pre, ci.state);
	}
	else if (!same)
	{
		a->code = "agent_changed";
		a->res = a->stop ? "failed" : "skipped";
		ag_say(a, a->stop, "%sits %s (pid %ld) was replaced or exited "
		       "since it was checked; nothing typed", pre, AG_WHO(a),
		       a->cpid);
	}
	cmd_info_free(&ci);
	return !ran ? 1 : same ? 0 : a->stop ? 2 : 1;
}

/* Pause every agent in ag[0..na), then wait on them all at once: one slow
** agent must not hold up the rest. Returns how many failed. */
static int
ag_run(struct agent *ag, int na, const char *pmsg, const char *rmsg)
{
	long tmo = env_ms("DCH_AGENT_TIMEOUT_MS", 600000);
	long settle = env_ms("DCH_AGENT_SETTLE_MS", 3000);
	int k, fails = 0, live;
	static const int sigs[] = { SIGINT, SIGTERM, SIGHUP };
	struct sigaction sa, old[3], oldpipe;

	/* From the first pause on, a signal must not leave agents paused. */
	memset(&sa, 0, sizeof sa);
	sa.sa_handler = ag_on_sig;
	sa.sa_flags = SA_RESTART;
	sigemptyset(&sa.sa_mask);
	ag_sig = ag_sig2 = 0;
	for (k = 0; k < 3; k++)
		sigaction(sigs[k], &sa, &old[k]);
	/* A caller that stopped reading (a timed-out Bash tool, `| head`)
	** must not kill us mid-report, leaving the next agents paused. */
	sa.sa_handler = SIG_IGN;
	sigaction(SIGPIPE, &sa, &oldpipe);

	for (k = 0; k < na; k++)
	{
		struct agent *a = &ag[k];
		int g, ch;
		const char *ask;

		a->rmsg = rmsg;
		a->slot = -1;
		ag_mode(a, 1);	/* the pause message: Tab into a Codex */
		g = ag_sig ? CG_UNKNOWN : claude_gate(a->path);

		if (ag_sig)
		{
			a->res = "interrupted";
			a->code = "signal";
			ag_say(a, 1, "interrupted (signal %d) before its pause; "
			       "nothing typed", (int)ag_sig);
			fails++;
			continue;
		}
		/* before the gate's answer: a new claude's screen is not a's */
		if ((ch = ag_changed(a)) != 0)
		{
			fails += ch == 2;
			continue;
		}
		if (g != CG_EMPTY)
		{
			a->res = g == CG_NOVT ? "skipped" : NULL;
			a->code = cg_code[g == CG_NOVT ? CG_UNKNOWN : g];
			if (g == CG_DIALOG &&
			    (ask = ask_on_screen(a->path)))	/* #920 */
				ag_say(a, 1, "%s; nothing typed", ask);
			else
				ag_say(a, g != CG_NOVT, g == CG_NOVT ? "skipped — the "
				       "session has no terminal mirror"
				       : "%s; nothing typed",
				       g == CG_NOVT ? "" : cg_why[g]);
			fails += g != CG_NOVT;
			continue;
		}
		/* Stamped before the push: a status written after it proves
		** the agent has seen the message. */
		a->t_sent = wall_ms();
		a->deadline = a->t_sent + tmo;
		a->step = AG_WAIT;
		snprintf(a->why, sizeof a->why, "no status yet");
		json_phase(a->name, "pausing", a->json);
		if ((g = ag_type(a->path, pmsg, 1)) != 0)
		{
			a->code = "not_typed";
			ag_say(a, 1, g == -2 ? "the pause message did not land in the "
			       "composer; Enter not pressed" : g == -3 ? "the pause "
			       "message stayed in the composer through every Enter"
			       : "could not type the pause message");
			fails++;
			continue;
		}
		if (a->stop || a->json)
			continue;
		printf("%s: pause message sent; waiting for %s%s%s to go idle\n",
		       a->name, AG_WHO(a), a->ver[0] ? " " : "", a->ver);
		fflush(stdout);
	}
	do
	{
		live = 0;
		for (k = 0; k < na; k++)
			if (ag[k].step == AG_WAIT && ag_sig)
			{
				/* Past AG_WAIT the hold is armed: those finish, bounded
				** by DCH_AGENT_STEP_MS. */
				ag[k].res = "interrupted";
				ag[k].code = "signal";
				ag_say(&ag[k], 1, "interrupted (signal %d) while waiting "
				       "for it to pause; resume message %s%s", (int)ag_sig,
				       ag_resume(&ag[k], rmsg), ag[k].codex ? "; the pause "
				       "message cannot be taken back from codex and still "
				       "runs once its turn ends" : "");
				fails++;
			}
			else if (ag[k].step != AG_DONE && ag_sig2)
			{
				ag[k].res = "interrupted";
				ag[k].code = "signal";
				/* restart only: claude already runs again on the id */
				if (ag[k].step == AG_START)
					ag_say(&ag[k], 1, "interrupted (signal %d) after the "
					       "relaunch: claude --resume %s is started in the "
					       "session; resume message not typed", (int)ag_sig2,
					       ag[k].id);
				/* /exit is typed: a --stop's marker stays, so a claude
				** that quits ends the record "stopped" with the id; a
				** restart's armed hold runs out instead. */
				else
					ag_say(&ag[k], 1, "interrupted (signal %d) after /exit;"
					       " %s; resume by hand: claude --resume %s; if "
					       "claude is still running, %s %s%s", (int)ag_sig2,
					       ag[k].stop ? "hold and .stopped marker left as "
					       "they are, the record ends stopped with the id "
					       "once claude has quit" : "hold left armed, once "
					       "claude has quit the session stays held until "
					       "DCH_HOLD_MS runs out, then ends",
					       ag[k].id[0] ? ag[k].id : ag[k].sid, ag[k].stop
					       ? "run dch --stop" : "dch --respawn", ag[k].name,
					       ag[k].stop ? " again" : " --cancel disarms the "
					       "hold");
				fails++;
			}
			else if (ag[k].step != AG_DONE)
			{
				fails += ag_tick(&ag[k], tmo, settle, rmsg);
				live += ag[k].step != AG_DONE;
			}
		if (live)
			poll(NULL, 0, AG_POLL_MS);
	} while (live);
	for (k = 0; k < 3; k++)
		sigaction(sigs[k], &old[k], NULL);
	sigaction(SIGPIPE, &oldpipe, NULL);
	return fails;
}

#else /* !HAVE_LIBGHOSTTY_VT */

static int
restart_agents(int force, const char *only, int json)
{
	struct slist sl = {0};
	struct cmd_info ci;
	char path[1100], onlyb[256];
	struct crec r;
	long xp;
	int k, hit = 0, h, cx, ag;

	(void)force;
	if (only)
		only = canon_name(only, onlyb, sizeof onlyb);
	/* Only worth a word when some session runs claude; --json: a line
	** for each one that does. */
	list_sessions(&sl);
	for (k = 0; k < sl.n && (json || !hit); k++)
	{
		if (only && strcmp(sl.v[k], only) != 0)
			continue;
		session_sock_path(sl.v[k], path, sizeof path);
		if (cmd_query(path, &ci) == 0)
		{
			h = dch_claude_tok(ci.argv, ci.argc) < ci.argc;
			/* else the agent in front, as the full build */
			ag = !h && ci.pid > 0 && strcmp(ci.state, "held") != 0
			     ? agent_front(ci.pid, &r, &xp) : 0;
			cx = ag < 0;
			h |= ag > 0;
			cmd_info_free(&ci);
			if ((h || cx) && json)
			{
				stop_ag = cx ? "codex" : "claude";
				stop_print(sl.v[k], "skipped", "no_screen", "dch-lite "
				           "has no terminal mirror to watch it with", "",
				           "", 1);
				stop_ag = NULL;
			}
			else if (json)	/* as the full build's non-agent line */
				stop_print(sl.v[k], "skipped", "not_claude", "no claude "
				           "runs in the session", "", "", 1);
			hit |= h || cx;
		}
	}
	slist_free(&sl);
	if (hit && !json)
		puts("agents: not restarted — dch-lite has no terminal mirror to "
		     "watch them with");
	return 0;
}

#endif

/* ---- --say: one message to the Claude sessions (#045) --------------
**
** `--say <name>...|--all -- <text>` types text into each session's Claude
** Code at the moment of the call, busy or not: Enter in a busy Claude
** queues the message, it does not interrupt the turn. Never over a dialog
** (Enter would answer it) or a draft (ours would join it) — those are
** skipped and the caller retries. Every session types in a child of its
** own, so --all costs the slowest session, not the sum (ag_type alone may
** take ~25 s). A Codex session (#658) goes through the same gate and
** typing, its composer read by codex_composer_find, every text pasted, and
** Tab in place of Enter but for a "/" text (say_type). */

/* Outcomes; from SAY_NO_SESSION on they are failures. */
enum { SAY_OK, SAY_NOT_CLAUDE, SAY_SELF, SAY_PROMPT, SAY_DRAFT,
       SAY_NO_SCREEN, SAY_NO_SESSION, SAY_NOT_SUBMITTED,
       SAY_NOT_TYPED, SAY_OLD_MASTER, SAY_INTERRUPTED, SAY_WITHDRAWN,
       SAY_DRAFT_LEFT, SAY_NOT_FG, SAY_NOT_SUBMITTED_BACK, SAY_NOT_TYPED_BACK,
       SAY_NOT_SUBMITTED_ARMED, SAY_NOT_TYPED_ARMED, SAY_N };
static const char *const say_code[] = {
	"", "not_claude", "self", "prompt", "draft", "no_screen", "no_session",
	"not_submitted", "not_typed", "old_master", "interrupted", "withdrawn",
	"draft_left", "not_foreground", "not_submitted", "not_typed",
	"not_submitted", "not_typed",
};
static const char *const say_why[] = {
	"", "no claude runs in the session", "the session you are in",
	"a prompt or dialog is waiting for you",
	"the composer holds an unsent draft", "the composer is not on screen",
	"no such session",
	"the message stayed in the composer through every Enter",
	"the message could not be typed",
	"its master predates --cmd (dch --restart it)",
	"a signal came before anything was typed",
	"a signal came once it was typed: taken back out of the composer, "
	"not sent",
	"a signal came once it was typed: it may still sit in the composer, "
	"not sent",
	"claude is not in front: fg it if suspended with Ctrl-Z; under a "
	"wrapper that does not pass the keyboard on (plain unbuffer) nothing "
	"reaches it",
	"the message stayed in the composer through every Enter: taken back "
	"out, bash mode left, nothing run",
	"the message did not land in the composer whole: taken back out, bash "
	"mode left, nothing run",
	"the message stayed in the composer through every Enter: it may be "
	"left there in bash mode, so clear it before pressing Enter",
	"the message did not land in the composer whole: it may be left there "
	"in bash mode, so clear it before pressing Enter",
};
/* A child's exit status carries its outcome past exit(1) and the like. */
#define SAY_EXIT 100

/* --answer --notify (#693): the last outcome, and no line printed */
static int say_last = -1, say_quiet;

static void
say_print(const char *name, int c, int json)
{
	const char *res = c == SAY_OK ? "sent" : c < SAY_NO_SESSION ? "skipped"
	                                                           : "failed";
	size_t cap = strlen(name) * 6 + 3;
	char *q;

	say_last = c;
	if (say_quiet)
		return;
	if (!json)
		printf(c == SAY_OK ? "%s: %s\n" : "%s: %s — %s\n", name, res,
		       say_why[c]);
	else if ((q = malloc(cap)))
	{
		if (dch_json_quote(q, cap, name) == (size_t)-1)
			snprintf(q, cap, "\"\"");
		printf("{\"name\":%s,\"result\":\"%s\",\"reason\":\"%s\","
		       "\"detail\":\"%s\"}\n", q, c == SAY_OK ? "ok" : res,
		       say_code[c], say_why[c]);
		free(q);
	}
	fflush(stdout);
}

/* A '/' or '!' text with no control byte is typed as keys (the slash menu
** and bash mode open only on typed keys); a \r, ESC or Ctrl-C in it would
** be a live key, so any control byte keeps the paste. */
static int
say_raw(const char *t)
{
	if (t[0] != '/' && t[0] != '!')
		return 0;
	for (; *t; t++)
		if ((unsigned char)*t < 0x20 || *t == 0x7f ||
		    ((unsigned char)t[0] == 0xc2 && (unsigned char)t[1] >= 0x80 &&
		     (unsigned char)t[1] <= 0x9f)) /* UTF-8 C1 (CSI is U+009B) */
			return 0;
	return 1;
}

#ifdef HAVE_LIBGHOSTTY_VT
/* The gate and the typing, in the child. Busy or with messages queued,
** Claude Code queues ours: ag_type counts the text leaving the composer as
** sent, whether it started a turn or joined the queue above it. */
static int
say_type(const char *path, const char *text, int paste)
{
	int t;

	switch (claude_gate_q(path, 1))
	{
	case CG_EMPTY:
		break;
	case CG_DIALOG:
		return SAY_PROMPT;
	case CG_DRAFT:
		return SAY_DRAFT;
	default:
		return SAY_NO_SCREEN;
	}
	/* Codex: Tab, which queues into a running turn where Enter would steer
	** it, and submits on an idle composer as Enter does (spec A5); so no
	** busy read, which streaming would fool. A "/" text keeps Enter: the
	** slash popup takes Tab. */
	if (ty_codex && *text != '/')
		ty_key = "\t";
	t = ag_type(path, text, paste);
	/* a "!" text left behind is a loaded shell command: the person's next
	** Enter runs it with no permission prompt, so take it back (#635).
	** ty_take_back stops at anything that is not a start of our text: -6
	** then says the text may still be armed in bash mode (#639).
	** shortcut: -3 is a read that still showed the text; an Enter taken
	** right after leaves the composer empty, so "nothing run" can be wrong
	** (the signal path's limit); upgrade by watching for the turn. */
	if ((t == -2 || t == -3) && !paste && *text == '!')
	{
		int b = ty_take_back(path, text, env_ms("DCH_AGENT_LAND_MS", 30000));

		if (b == -5)
			return t == -3 ? SAY_NOT_SUBMITTED_BACK : SAY_NOT_TYPED_BACK;
		if (b == -6)
			return t == -3 ? SAY_NOT_SUBMITTED_ARMED : SAY_NOT_TYPED_ARMED;
	}
	switch (t)
	{
	case 0:
		return SAY_OK;
	case -3:
		return SAY_NOT_SUBMITTED;
	case -4:
		return SAY_INTERRUPTED;
	case -5:
		return SAY_WITHDRAWN;
	case -6:
		return SAY_DRAFT_LEFT;
	default:
		return SAY_NOT_TYPED;
	}
}
#endif

/* names NULL = every session. Exit status: 1 when any session failed. */
static int
do_say_verb(char **names, int nnames, char **words, int nwords, int json)
{
	struct slist sl = {0};
	const char *self = getenv("DCH_SESSION");
	char selfb[256], cb[256], path[1100], *text;
	pid_t *kids;
#ifdef HAVE_LIBGHOSTTY_VT
	sigset_t term, old;
#endif
	size_t len = 1;
	int k, c, st, live = 0, bad = 0, ws;

	for (k = 0; k < nwords; k++)
		len += strlen(words[k]) + 1;
	if (!(text = malloc(len)))
		return 1;
	for (text[0] = '\0', k = 0; k < nwords; k++)
		strcat(strcat(text, k ? " " : ""), words[k]);
	if (!text[strspn(text, " \t\r\n")])
	{
		fprintf(stderr, "dch: --say needs text after --\n");
		free(text);
		return 1;
	}
	if ((text[0] == '!' || text[0] == '/') &&
	    !text[1 + strspn(text + 1, " ")])
	{
		/* bash mode or the slash menu, opened and submitted empty */
		fprintf(stderr, "dch: --say: a bare %c is no command\n",
		        text[0]);
		free(text);
		return 1;
	}
	if (!names && say_raw(text))
	{
		/* a /clear to every agent is one typo away */
		fprintf(stderr, "dch: --say --all: a /command or !command is not "
		        "sent to every session; name them\n");
		free(text);
		return 1;
	}
	ty_arm();
#ifdef HAVE_LIBGHOSTTY_VT
	ty_set(&term);
#endif
	if (self && *self)
		self = canon_name(self, selfb, sizeof selfb);
	if (!names)
	{
		list_sessions(&sl);
		names = sl.v;
		nnames = sl.n;
	}
	kids = calloc((size_t)nnames + 1, sizeof *kids);
	ty_kids = kids;
	ty_nkids = kids ? nnames : 0;
	for (k = 0; kids && k < nnames; k++)
	{
		struct cmd_info ci;
		struct crec r;
		long cx = 0;
		int ag;

		session_sock_path(names[k], path, sizeof path);
		if (self && *self &&
		    strcmp(self, canon_name(names[k], cb, sizeof cb)) == 0)
			c = SAY_SELF;
		else if ((st = cmd_query(path, &ci)) == -4 && sl.v)
			continue;	/* --all: a stale socket, no session */
		else if (st == DCH_ST_UNSUP)
			c = SAY_OLD_MASTER;
		else if (st != 0)
			c = SAY_NO_SESSION;
		else
		{
			/* any status: a busy Claude queues the message. A
			** suspended one reads nothing: the shell in front would
			** (#282) */
			c = ci.pid <= 0 ? SAY_NOT_CLAUDE
			    : (ag = agent_front(ci.pid, &r, &cx)) == 0 ? SAY_NOT_CLAUDE
			    : proc_fg(ci.pid, ag < 0 ? cx : r.pid) == 0 ? SAY_NOT_FG
			    : -1;
			cmd_info_free(&ci);
		}
#ifdef HAVE_LIBGHOSTTY_VT
		/* blocked over the fork: a signal now is forwarded to this
		** child too, once kids[k] holds it */
		if (c < 0)
			sigprocmask(SIG_BLOCK, &term, &old);
		if (c < 0 && (kids[k] = fork()) == 0)
		{
			ty_kids = NULL;
			ty_nkids = 0;
			sigprocmask(SIG_SETMASK, &old, NULL);
			/* Codex: always pasted. A pasted "/cmd" still runs as
			** one, a pasted "!" opens no shell mode (spec A4) */
			ty_codex = cx > 0;
			_exit(SAY_EXIT + say_type(path, text,
			      ty_codex || !say_raw(text)));
		}
		if (c < 0)
			sigprocmask(SIG_SETMASK, &old, NULL);
		if (c < 0 && kids[k] > 0)
		{
			live++;
			continue;
		}
		if (c < 0)
			c = SAY_NOT_TYPED;
#else
		if (c < 0)
			c = SAY_NO_SCREEN;	/* dch-lite: no mirror to gate on */
#endif
		say_print(names[k], c, json);
		bad |= c >= SAY_NO_SESSION;
	}
	for (; live > 0; live--)
	{
		pid_t p = wait(&ws);

		if (p < 0 && errno == EINTR)
		{
			live++;
			continue;
		}
		if (p < 0)
			break;
		for (k = 0; k < nnames && kids[k] != p; k++)
			;
		if (k == nnames)
		{
			live++;		/* not one of ours */
			continue;
		}
		c = WIFEXITED(ws) && WEXITSTATUS(ws) >= SAY_EXIT &&
		    WEXITSTATUS(ws) < SAY_EXIT + SAY_N
		    ? WEXITSTATUS(ws) - SAY_EXIT : SAY_NOT_TYPED;
		say_print(names[k], c, json);
		bad |= c >= SAY_NO_SESSION;
	}
	bad |= !kids;
	ty_nkids = 0;
	free(kids);
	free(text);
	slist_free(&sl);
	return bad ? 1 : 0;
}

/* ---- --view-agent: switch Claude Code's main view (#713) -----------
**
** `--view-agent <name> <id|main>` makes the Claude Code in a session show
** one subagent (or main again) in its main view, by driving the /tasks
** dialog (2.1.332, #832: immediate; on a busy turn only on that version,
** the dialog the screen's bottom block, #831). --say's
** gate first, the id looked up in the session's subagents (sub_collect)
** before any key, then "/tasks" and one key at a time, the screen re-read
** after each: Down/Up to the row whose label is the agent's description (a
** label cut with "…" matches as a prefix), then f, which switches the view
** and closes the dialog (Enter only opens the detail pane, f there switches
** too). Never Ctrl-C or x (both stop an agent). Esc kills
** a viewed running agent outside the dialog, so it is sent only to a list
** with no "main" leader row (main is the view then), re-read right before
** it, and only on the Claude Code version the keys were read from. main
** (#871): 2.1.332's /tasks lists no main row, so the agents panel under
** the composer is driven instead (va_pan_main), never with Esc; so is an
** agent whose turn ended while its shells run (#889), only the panel's. */

/* bump only after tests/claude_tasks_contract.py passes on the new one */
#define VA_VERIFIED "2.1.332"
#define VA_ROWS 64

static const char *va_reason;	/* the refusal's code */
/* a whole row's text: 4 bytes a column; shortcut: rows past 256 CJK or
** 1023 ASCII columns are cut (and so never match), raise it for wider panes */
#define VA_LAB 1024

/* room for a whole quoted row plus the fixed text and every va_close suffix */
static char va_detail[VA_LAB + 512];

static void
va_say(const char *code, const char *fmt, ...)
	__attribute__((format(printf, 2, 3)));
static void
va_say(const char *code, const char *fmt, ...)
{
	va_list ap;

	va_reason = code;
	va_start(ap, fmt);
	vsnprintf(va_detail, sizeof va_detail, fmt, ap);
	va_end(ap);
}

#ifdef HAVE_LIBGHOSTTY_VT

/* #793: Prosper kills the verb at 15 s. Navigation ends at va_nav_at (the
** cap less VA_CLOSE_MS), the close rule then runs to va_close_at; va_stop
** is set when either a signal or the cap cut navigation short. */
#define VA_CLOSE_MS 3000
static long long va_cap_at, va_nav_at, va_close_at;
static int va_stop;

#define VA_PTR "\xe2\x9d\xaf "		/* "❯ ", the focused row's glyph */

/* ag[i]: row i sits under "Local agents" (the only rows matched, #724);
** top: the screen line of the last rule + "Background" title, -1 none */
struct va_scr { int mode, n, focus, top; char ag[VA_ROWS],
	lab[VA_ROWS][VA_LAB], det[VA_LAB]; };

/* XI7: the last title on screen before /tasks was typed; output only
** scrolls up, so a title at or above it is not the dialog we opened */
static int va_floor = -1;
/* #831: a busy turn; the dialog then counts only as the screen's bottom
** block (its hints row the last non-blank line), output streams above */
static int va_busy;
/* XI119: f was sent this drive (the view may have moved: no idle re-read);
** va_bot: the last parse's last text is a hints row ("Esc to close", any
** dialog's) or a mode row, so nothing unknown (a prompt) is the bottom,
** and no prompt shows (va_read, XI121) */
static int va_fsent, va_bot;

/* XI112: 2.1.332's mode row ("⏵⏵ auto mode on …", "⏸ plan mode on …",
** "? for shortcuts"), painted under the dialog again once a busy turn ends.
** shortcut: default mode with no mode row at all is not matched; such a
** turn's end reads as no dialog (refused, then closed by va_close). */
static int
va_moderow(char *l, size_t w)
{
	return (w >= 7 && !strncmp(l, "\xe2\x8f\xb5\xe2\x8f\xb5 ", 7)) ||
	       (w >= 4 && !strncmp(l, "\xe2\x8f\xb8 ", 4)) ||
	       mem_find(l, l + w, "? for shortcuts", 15);
}

/* s[0..n) into out[VA_LAB], cut on a UTF-8 character boundary */
static void
va_cpy(char *out, const char *s, size_t n)
{
	if (n > VA_LAB - 1)
		n = dch_utf8_trim(s, VA_LAB - 1);
	memcpy(out, s, n);
	out[n] = '\0';
}

/* Line *l..e less the dialog's padding and border at both ends: *l moved
** past the left ones, the width left returned. */
static size_t
va_trim(char **l, const char *e)
{
	size_t w;

	for (;;)
		if (**l == ' ' || **l == '\t')
			(*l)++;
		else if (!strncmp(*l, "\xc2\xa0", 2))
			*l += 2;
		else if (!strncmp(*l, "\xe2\x94\x82", 3))
			*l += 3;
		else
			break;
	for (w = *l < e ? (size_t)(e - *l) : 0; w; w--)
		if ((*l)[w - 1] == ' ' || (*l)[w - 1] == '\r')
			;
		else if (w >= 3 && !strncmp(*l + w - 3, "\xe2\x94\x82", 3))
			w -= 2;
		else
			break;
	return w;
}

/* #831: does a hints row end "Esc to close" on line l (w wide), 1, or,
** in a pane too narrow for it, wrapped at a word onto the next line nx
** (80 columns, captured: "… · Esc to" / "close"; or "… · Esc" / "to
** close"), 2: nx is then the row's last line. 0 neither. */
static int
va_esc(char *l, size_t w, char *nx)
{
	static const char *const cut[] = { "Esc to", "Esc" }, *const rest[] = {
		"close", "to close" };
	size_t i, n, m, r;
	char *e;

	if (mem_find(l, l + w, "Esc to close", 12))
		return 1;
	if (!nx)
		return 0;
	e = (e = strchr(nx, '\n')) ? e : nx + strlen(nx);
	m = va_trim(&nx, e);
	for (i = 0; i < 2; i++)
		if ((n = strlen(cut[i])) <= w && !memcmp(l + w - n, cut[i], n) &&
		    (n == w || l[w - n - 1] == ' ') && (r = strlen(rest[i])) <= m &&
		    !memcmp(nx, rest[i], r) && (r == m || nx[r] == ' '))
			return 2;
	return 0;
}

/* The /tasks dialog on screen txt (2.1.332's Ye frame): mode 1 its list
** (the "Background" title on the line under the overlay pane's "▔" rule
** (2.1.322: the dialog's "─"), the last such on screen and below va_floor, its subtitle down to a blank
** line, then the rows, sections apart by a blank line and led by bare
** headings like "Shells", the focused row led by VA_PTR, down to the hints
** row, which must read "Esc to close", and no composer on screen), 2 one
** task's detail pane (the same frame titled with the task's description,
** below va_floor, its hints row read "Esc to close", no composer; det = the
** title), 0 neither. Only rows under "Background agents" (2.1.322: "Local
** agents (N)") are agents' (ag); the "Earlier in this session (N)" row and
** the other unheaded sections come after a blank, so never one. Such a row
** (2.1.322's _o, 2.1.332's yn) is the icon box, a blank, the name column
** padded to its width, 3 blanks, then the facts ("running · opus/medium");
** lab keeps all of it (va_match finds where the name ends, a name may hold
** 3 blanks). shortcut: a "─" rule inside a detail pane's body would retitle
** it (va_title then fails: not_listed, closed with Space); a title wrapped
** past one line reads as cut, so it never matches either. */
static void
va_parse(char *txt, struct va_scr *s)
{
	static const char *const heads[] = { "Shells", "Monitors", "MCP tasks",
		"Cloud agents", "Background agents", "Local agents", "Completed",
		"Dynamic workflows", "Scheduled", "Goal", "Forks", "System tasks" };
	char *l, *nx, *e, *end;
	const char *p, *q;
	size_t w, k, h, hl;
	/* in: 1 the list, 2 it ended, 3 a detail pane, 4 it ended; hd: still
	** in the list's title block (title, subtitle) */
	int in = 0, hd = 0, rule = 0, sec = 0, at = -1, pv = 0, pl = 0, x;
	int hint = -1, last = -1;	/* lines of the hints row, the last text */
	int wr = 0;			/* va_bot: a wrapped hints row's 2nd line next */
	/* XI112: after the hints row, -1 not yet, 0..1 status lines seen (no
	** rule), 2 a mode row came: the idle footer, the turn has ended; XI117:
	** a later full rule (a pane or list below) undoes it, -1 again */
	int ft = -1;
	/* the last complete pane's title, while pv (a retitle) or pl (a list
	** after it) has not completed */
	char pdet[VA_LAB];

	s->mode = s->n = 0;
	s->focus = s->top = -1;
	s->det[0] = '\0';
	va_bot = 0;
	for (l = txt; l && *l; l = nx)
	{
		nx = strchr(l, '\n');
		e = nx ? nx : l + strlen(l);
		if (nx)
			nx++;
		at++;
		/* the dialog's padding and border, both ends */
		if (!(w = va_trim(&l, e)))
		{
			if (in == 1 && hd)
				hd = 0;		/* the title block is over */
			else if (in == 1)
				sec = 0;	/* a gap: the section is over */
			continue;
		}
		last = at;
		if (wr)
			wr = 0;
		else if ((va_bot = va_esc(l, w, nx)) == 2)
			wr = 1;
		else if (!va_bot)
			va_bot = va_moderow(l, w);
		if (ft == 0 || ft == 1)
			ft = va_moderow(l, w) ? 2 : (ft || !strncmp(l, "\xe2\x94\x80",
			     3) || !strncmp(l, "\xe2\x96\x94", 3)) ? -1 : 1;
		/* a reply's "Background" heading has no rule right above it */
		if (rule && w == 10 && !strncmp(l, "Background", 10))
		{
			rule = 0;
			if (in == 2)
				continue;	/* XI78: the list ended; a footer */
			if ((s->top = at) <= va_floor)
				continue;	/* there before /tasks: not ours */
			/* XI80/XI82: after a complete pane, a list counts only if
			** it reaches its own hints row (a real list below output
			** shaped like a pane); else the pane is restored below */
			if (in == 4)
				memcpy(pdet, s->det, sizeof pdet), pl = 1;
			else if (in == 3 && pv)
				pl = 1;	/* XI84: pdet already holds the pane */
			in = hd = 1, sec = 0;
			s->n = 0;
			s->focus = -1;
			continue;
		}
		/* any other title under a rule, never inside or after the list:
		** maybe one task's detail pane; a later one replaces it, and a
		** footer (a rule and text, no hints row) after a complete pane
		** is undone below */
		if (rule && (!in || in >= 3) && at > va_floor)
		{
			rule = 0;
			if (in == 4)	/* keep the complete pane until this one is */
				memcpy(pdet, s->det, sizeof pdet), pv = 1;
			in = 3;
			va_cpy(s->det, l, w);
			continue;
		}
		/* the overlay pane's "▔" rule (2.1.332), or the frame's "─" */
		for (k = 0; k + 3 <= w && (!strncmp(l + k, "\xe2\x94\x80", 3) ||
		     !strncmp(l + k, "\xe2\x96\x94", 3)); k += 3)
			;
		if ((rule = k == w && w >= 30))
		{
			if (ft == 2)
				ft = -1;	/* XI117: not the footer, a block below */
			continue;
		}
		/* the hints row; wrapped (#831), its next line is part of it */
		x = in == 3 || (in == 1 && !hd) ? va_esc(l, w, nx) : 0;
		if (x == 2)
		{
			nx = (nx = strchr(nx, '\n')) ? nx + 1 : NULL;
			last = ++at, wr = 0;
		}
		if (in == 3 && x)
			in = 4, pv = 0, hint = at, ft = 0;	/* the pane's hints row */
		if (in != 1 || hd)
			continue;
		if (x)
		{
			in = 2, hint = at, ft = 0;	/* the hints row: the list is over */
			continue;
		}
		/* a heading: bare (2.1.332) or "<head> (<n>)" (2.1.322) */
		for (h = 0; h < sizeof heads / sizeof heads[0]; h++)
			if (!strncmp(l, heads[h], hl = strlen(heads[h])) &&
			    (w == hl || (l[hl] == ' ' && l[hl + 1] == '(' &&
			                 l[w - 1] == ')')))
				break;
		if (h < sizeof heads / sizeof heads[0])
		{
			sec = !strcmp(heads[h], "Background agents") ||
			      !strcmp(heads[h], "Local agents");
			continue;
		}
		k = w >= 4 && !strncmp(l, VA_PTR, 4) ? 4 : 0;
		if (s->n == VA_ROWS)
			continue;
		if (k)
			s->focus = s->n;
		p = l + k;
		q = l + w;
		if ((s->ag[s->n] = (char)sec))
		{
			/* the icon box and its margin, then the name column */
			while (p < q && *p != ' ')
				p++;
			while (p < q && *p == ' ')
				p++;
		}
		va_cpy(s->lab[s->n++], p, (size_t)(q - p));
	}
	/* never completed: undone; a real list without its hints row still
	** has a focused row, so it is not taken for a footer (XI85) */
	if ((in == 3 && pv) || (in == 1 && pl && s->focus < 0))
		memcpy(s->det, pdet, sizeof pdet), in = 4;
	/* #831: busy (2.1.332, captured): the dialog replaces the composer at
	** the bottom, output and the spinner stream above its rule, so its
	** hints row must be the last text; a restored pane's never is.
	** XI112: or the turn ended since: only the idle footer under it (at
	** most one status line, then a mode row; the rest of the footer) */
	if (va_busy && hint != last && ft != 2)
		in = 0;
	/* idle turn: the real dialog hides the composer, a decoy streams above it */
	if (in == 2 && !composer_find(txt, &end))
		s->mode = 1;
	else if (in == 4 && !composer_find(txt, &end))
		s->mode = 2;
}

/* Does r end a name: the row's end, or 3+ blanks and then facts, which
** are joined with " · " and never hold 3 blanks. So "Fix" is not the name
** of "Fix   the bug   running". shortcut: a row painted without facts
** reads "Fix   the bug" as "Fix" + facts "the bug" too (only when the pane
** is too narrow for facts); then "Fix" and "Fix   the bug" are ambiguous. */
static int
va_gap(const char *r)
{
	if (!*r)
		return 1;
	if (strncmp(r, "   ", 3))
		return 0;
	while (*r == ' ')
		r++;
	return !strstr(r, "   ");
}

/* Is row label lab (the row's text after its icon, facts and all) the
** description d? Edge blanks are not part of either. A name cut with "…"
** is a prefix of d; d itself cut at its cap (cut) is a prefix of the row. */
static int
va_match(const char *lab, const char *d, int cut)
{
	size_t n, dn;
	const char *e;

	while (*lab == ' ')
		lab++;
	while (*d == ' ')
		d++;
	for (dn = strlen(d); dn && d[dn - 1] == ' '; dn--)
		;
	if (cut && !strncmp(lab, d, dn))
		return 1;
	if (!strncmp(lab, d, dn) && va_gap(lab + dn))
		return 1;
	for (e = lab; (e = strstr(e, "\xe2\x80\xa6")); e += 3)
	{
		if (!va_gap(e + 3))
			continue;
		for (n = (size_t)(e - lab); n && lab[n - 1] == ' '; n--)
			;
		if (n && n <= dn && !strncmp(lab, d, n))
			return 1;
	}
	return 0;
}

/* Is the one-task pane title det the description d? Whole, d cut at its
** cap (cut) as a prefix of det, or det cut at the pane edge with "…". The
** title has no facts: blanks inside it are text, unlike a row's. */
static int
va_title(const char *det, const char *d, int cut)
{
	size_t n, dn, tn;

	while (*det == ' ')
		det++;
	while (*d == ' ')
		d++;
	for (tn = strlen(det); tn && det[tn - 1] == ' '; tn--)
		;
	for (dn = strlen(d); dn && d[dn - 1] == ' '; dn--)
		;
	if (tn == dn && !strncmp(det, d, dn))
		return 1;
	if (cut && !strncmp(det, d, dn))
		return 1;
	if (tn >= 3 && !strncmp(det + tn - 3, "\xe2\x80\xa6", 3))
	{
		for (n = tn - 3; n && det[n - 1] == ' '; n--)
			;
		return n && n <= dn && !strncmp(det, d, n);
	}
	return 0;
}

/* The screen at path parsed into s; -1 when it cannot be read. */
static int
va_read(const char *path, struct va_scr *s)
{
	char *txt, *dim;
	int err;

	if (!(txt = screen_faint(path, &dim, &err)))
	{
		s->mode = s->n = 0;
		s->focus = s->top = -1;
		return -1;
	}
	va_parse(txt, s);
	/* XI121: a prompt (screen_modal, as the --say gate reads one) may paint
	** a mode row under it; the idle re-read sends nothing over a prompt */
	if (va_bot && screen_modal(txt) == CG_DIALOG)
		va_bot = 0;
	free(txt);
	free(dim);
	return 0;
}

/* Re-read until the dialog is in mode want (-1: any but 0), or, with
** want -2, until its focus or rows differ from was's; 1 when seen within
** ms. */
static int
va_until(const char *path, struct va_scr *s, int want, const struct va_scr *was,
         long ms)
{
	long long end = wall_ms() + ms, cap = ty_let ? va_close_at : va_nav_at;

	if (cap && end > cap)
		end = cap;
	for (;;)
	{
		if (va_read(path, s) == 0 &&
		    (want == -1 ? s->mode != 0
		     : want == -2 ? s->mode != 1 || s->focus != was->focus ||
		                    s->n != was->n
		     : s->mode == want))
			return 1;
		if ((ty_sig && !ty_let) || (cap && wall_ms() >= cap))
			return va_stop = 1, 0;
		if (wall_ms() >= end)
			return 0;
		poll(NULL, 0, AG_POLL_MS / 5);
	}
}

/* One key; 0 sent, else the refusal set. */
static int
va_key(const char *path, const char *k)
{
	int t = ty_push(path, k, 0);

	if (!strcmp(k, "f"))
		va_fsent = 1;

	if (t == -4)
		va_stop = 1, va_say("interrupted", "a signal came: no more keys "
		                    "sent");
	else if (t < 0)
		va_say("not_typed", "a key could not be sent");
	return t;
}

/* Focus row 0 ("main") with Up, each press verified, then f: 0 once the
** dialog closed, -1 with the refusal set. */
static int
va_main_row(const char *path, struct va_scr *s)
{
	struct va_scr was;
	int i;

	for (i = 0; s->focus != 0; i++)
	{
		was = *s;
		if (i == VA_ROWS || s->focus < 0)
			return va_say("timeout", "the focus is lost (last seen on "
			              "row %d)", s->focus), -1;
		if (va_key(path, "\x1b[A") < 0)
			return -1;
		if (!va_until(path, s, -2, &was, 3000) || s->mode != 1 ||
		    s->focus != was.focus - 1 || s->n < 1 ||
		    strcmp(s->lab[0], "main"))
			return va_say("timeout", "Up moved the focus from row %d to "
			              "%d", was.focus, s->focus), -1;
	}
	if (va_key(path, "f") < 0)
		return -1;
	if (!va_until(path, s, 0, NULL, 3000))
		return va_say("timeout", "the dialog stayed open after f on "
		              "main"), -1;
	return 0;
}

/* Rule A (Prosper): close the dialog after a late refusal or for
** already_main. The rows re-read right before the key: "main" on row 0 is
** reached with Up and taken with f (the view is main then, and the detail
** says so); else Esc, only to the list and only on VA_VERIFIED (ver);
** Space closes a detail pane (re-read: still open, "dialog_open"); no
** dialog, no key. Appends to va_detail; -1 when the dialog was left open
** for want of a verified Esc or after the Space. */
static int
va_close(const char *path, const char *ver)
{
	size_t l = strlen(va_detail);
	struct va_scr s;
	long p = env_ms("DCH_VIEW_CLOSE_PAUSE_MS", 0);	/* tests: a row may move */

	/* cut short: the verb runs the rule once, under the close deadline */
	if (!ty_let && (ty_sig || (va_nav_at && wall_ms() >= va_nav_at)))
		return va_stop = 1, 0;
	if (p > 0)
		poll(NULL, 0, (int)p);
	if (va_read(path, &s) < 0)
		return 0;
	/* XI119: a busy read that sees no dialog (two status lines over the mode
	** row as the turn ended; a list block streamed above a pane) is re-read
	** once by the idle rule, only before any f: no composer, so a dialog,
	** and the bottom text a hints row or a mode row (else maybe a prompt),
	** and no prompt on screen (XI121: one may paint a mode row under it) */
	if (!s.mode && va_busy && !va_fsent)
	{
		va_busy = 0;
		if (va_read(path, &s) < 0 || !va_bot)
			s.mode = 0;
		va_busy = 1;
	}
	if (!s.mode)
		return 0;
	if (s.mode == 2)
	{
		/* XI113: a misread list ignores Space: say it stayed open */
		if (ty_push(path, " ", 0) < 0 || !va_until(path, &s, 0, NULL, 1500))
			return snprintf(va_detail + l, sizeof va_detail - l,
			                "%sdialog_open", l ? "; " : ""), -1;
	}
	else if (s.n && !strcmp(s.lab[0], "main"))
	{
		const char *r = va_reason;
		char d[sizeof va_detail];

		memcpy(d, va_detail, sizeof d);
		if (va_main_row(path, &s) == 0)
			snprintf(d + l, sizeof d - l, "; view moved to main");
		else
			snprintf(d + l, sizeof d - l, "; closing on main failed: %s",
			         va_detail);
		memcpy(va_detail, d, sizeof d);
		va_reason = r;
	}
	else if (!ver || strcmp(ver, VA_VERIFIED))
		return snprintf(va_detail + l, sizeof va_detail - l, "%sdialog_open "
		                "(Esc not verified on %s)", l ? "; " : "",
		                ver ? ver : "unknown"), -1;
	else
		(void)ty_push(path, "\x1b", 0);
	return 0;
}

/* XI77: after f closed the dialog, does the composer rule's label (#796)
** name a listed agent other than the target, or main? A decoy pane can make
** f act on another task. 0 no, or no label to read (unconfirmed, as
** --ls-json's viewing); -1 yes, the refusal set. Re-reads up to 1.5 s for a
** composer. shortcut: a label no listed agent has (a named agent's
** "@name") is not refused. */
static int
va_confirm(const char *path, const struct sag *sa, const int *ord, int no,
           int tk)
{
	long long end = wall_ms() + 1500;
	char *txt, *dim, *p;
	int err, v, o = no;

	/* a frame drawn before the switch landed still shows the old view:
	** re-read until the view is no other agent and not main, or 1.5 s */
	for (;;)
	{
		v = -1;
		if ((txt = screen_faint(path, &dim, &err)))
		{
			/* XI83: the whole screen, folded as tail_fold does (its
			** last DET_LINES can miss the rule under a tall panel) */
			for (p = txt; *p; p++)
				if (*p >= 'A' && *p <= 'Z')
					*p += 32;
			det_view_read(txt);
			v = det_view;
			free(txt);
			free(dim);
		}
		/* XI79: a label that reads as the target too is unconfirmed */
		for (o = 0; v == 1 && o < no; o++)
			if (o != tk && sub_view_is(det_vlab, sa[ord[o]].desc) &&
			    !sub_view_is(det_vlab, sa[ord[tk]].desc))
				break;
		if ((v == 1 && o == no) || ty_sig || wall_ms() >= end)
			break;
		poll(NULL, 0, AG_POLL_MS / 5);
	}
	if (v == 1 && o < no)
		return va_say("timeout", "after f the view shows \"%s\", "
		              "not the agent asked for", det_vlab), -1;
	if (v == 0)
		return va_say("timeout", "after f the view is main, not the "
		              "agent asked for"), -1;
	return 0;
}

/* Claude Code's record reads busy while a background agent runs, its own
** turn idle (the /tasks dialog then hides the composer as on any idle
** turn), so a busy record reads idle only on proof the turn is not running:
** no spinner row (leading blanks ignored) and none of the rows 2.1.332
** draws in its place while a turn waits on the API (LOW-XI86), read in the
** status rows right above the composer's top rule: from the last unindented
** row over it (queued \u276f rows skipped) down, so the same words in output
** or prose higher up do not count (NIT-XI87), and a spinner with its todo
** list under it, all indented, still does (#843); or "esc to interrupt" in
** the mode row under the composer (#844). No composer found: the
** whole screen. An unreadable screen stays busy. */
static const char *const va_turn_marks[] = {
	"esc to interrupt", "waiting for api response", "will retry in",
	"next try in", "no response from the api", "retrying in ",
	"retrying, waiting up to",
};

static int
va_turn_runs(const char *path, const char *title)
{
	char *txt, *dim, *p, *q, *ln[512], *from, ind[512];
	int err, on, bol = 1, n = 0, r, b, k, foot = 0, vag;
	size_t i;

	if (!(txt = screen_faint(path, &dim, &err)))
		return 1;
	for (p = txt; *p; p++)
		if (*p >= 'A' && *p <= 'Z')
			*p += 32;
	/* #845: the mode row's esc may follow the viewed agent's turn, so it
	** counts only while main is the view (a bare rule or the title) */
	det_view_read(txt);
	vag = det_view == 1 && !view_is_title(det_vlab, title);
	for (p = q = txt; *p; p++)	/* each line's indent cut */
	{
		if (bol && (*p == ' ' || *p == '\t'))
		{
			if (n < 512 && (n == 0 || ln[n - 1] != q))
				ind[n] = 1, ln[n++] = q;
			continue;
		}
		if (bol && n < 512 && (n == 0 || ln[n - 1] != q))
			ind[n] = 0, ln[n++] = q;
		bol = *p == '\n';
		*q++ = *p;
	}
	*q = '\0';
	/* the composer's top rule: a \u2500 rule right above a \u276f line */
	for (r = n - 2; r >= 0 && (strncmp(ln[r], "\xe2\x94\x80", 3) ||
	     strncmp(ln[r + 1], "\xe2\x9d\xaf", 3)); r--)
		;
	from = txt;
	if (r >= 0 && n < 512)
	{
		/* #844: the mode row under the composer's bottom rule says "esc to
		** interrupt" exactly while the turn runs (2.1.332, seen live) */
		for (b = r + 2; b < n && strncmp(ln[b], "\xe2\x94\x80", 3); b++)
			;
		for (k = b + 1; !vag && !foot && k < n && k <= b + 4 &&
		     *ln[k] != '\n'; k++)	/* NIT-XI91: within row k only */
			foot = det_find(ln[k], ln[k] + strcspn(ln[k], "\n"),
			                "esc to interrupt") != NULL;
		*ln[r] = '\0';	/* the window ends at the rule */
		while (r > 0 && (ind[--r] || *ln[r] == '\n' ||
		       !strncmp(ln[r], "\xe2\x9d\xaf", 3)))	/* queued */
			;
		from = ln[r];
	}
	on = foot || det_claude_spin(from);
	for (i = 0; !on && i < sizeof va_turn_marks / sizeof *va_turn_marks; i++)
		on = strstr(from, va_turn_marks[i]) != NULL;
	free(txt);
	free(dim);
	return on;
}

/* #871: Claude Code 2.1.332's agents panel under the composer (captured):
** the footer block under the composer's bottom rule, a blank, then one row
** per view ("◯ main", "◯ general-purpose <its activity>"), the viewed one's
** glyph "⏺". foc: 2 the rows (a row led by "❯"; the hints vary with it:
** "↑/↓ to select", "… · enter to view", "enter to view · x to stop"), else
** the footer's hints: 1 the footer ("enter to view tasks", a step seen
** only with shells listed), 0 the composer ("↓ to manage"; or no panel,
** gone once main is viewed with no agent running, captured: "/tasks to
** see subagents"), -1 unread.
** view: 0 main (a bare rule or the session's title, #796/#797, and no
** "Message @…" composer), 1 an agent, -1 unread or the "⏺" row disagrees;
** cur the focused row, main the "main" row, vw the "⏺" row, -1 none;
** hit the last row va_prow takes for va_pwant, nhit how many do. */
struct va_pan { int foc, cur, main, n, view, vw, hit, nhit, dlg; };

/* #889: the description sought in the panel's rows (folded), NULL none;
** va_pcut: it was cut at its cap, so it matches as a prefix */
static const char *va_pwant;
static int va_pcut;

/* #889: does panel row text l..e (folded, edge blanks off) read "<type>
** waiting on N shell(s) · <va_pwant> · since <time>" (2.1.332, captured)?
** The row may be cut with "…" at the pane's edge: in the description, its
** visible part then a prefix of va_pwant, or after it. shortcut: a
** description followed by its own " · " text, or two agents whose cut rows
** read alike, are told apart only by the ambiguity count (nhit). */
static int
va_prow(char *l, char *e)
{
	char *r = mem_find(l, e, "waiting on ", 11);
	size_t n, dn = strlen(va_pwant);

	if (!r)
		return 0;
	for (r += 11; r < e && *r >= '0' && *r <= '9'; r++)
		;
	if (e - r < 6 || strncmp(r, " shell", 6))
		return 0;
	r += 6;
	r += r < e && *r == 's';
	if (e - r < 4 || strncmp(r, " \xc2\xb7 ", 4))
		return 0;
	r += 4;
	n = (size_t)(e - r);
	if (n >= dn && !memcmp(r, va_pwant, dn))
	{
		for (r += dn; !va_pcut && r < e && *r == ' '; r++)
			;
		return va_pcut || r == e || (e - r >= 3 && !strncmp(r,
		       "\xe2\x80\xa6", 3)) || (e - r >= 2 && !strncmp(r,
		       "\xc2\xb7", 2));
	}
	if (n < 3 || memcmp(e - 3, "\xe2\x80\xa6", 3))
		return 0;
	for (n -= 3; n && r[n - 1] == ' '; n--)
		;
	return n && n <= dn && !memcmp(r, va_pwant, n);
}

#define VA_UP "\x1b[A"
#define VA_DOWN "\x1b[B"

static int
va_pan_read(const char *path, struct va_pan *p, const char *title)
{
	char *txt, *dim, *comp, *end, *l, *e, *nx, *c;
	int err, blk = 0, k, hf = -1, vw = -1;

	p->foc = p->cur = p->main = p->view = p->vw = p->hit = -1;
	p->n = p->nhit = p->dlg = 0;
	if (!(txt = screen_faint(path, &dim, &err)))
		return -1;
	p->dlg = screen_modal(txt) == CG_DIALOG;	/* #905: a prompt mid-drive */
	for (c = txt; *c; c++)	/* folded, as det_view_read reads */
		if (*c >= 'A' && *c <= 'Z')
			*c += 32;
	det_view_read(txt);
	if (det_view >= 0 && (comp = composer_find(txt, &end)))
	{
		for (c = comp + 3; *c == ' ' || !strncmp(c, "\xc2\xa0", 2); )
			c += *c == ' ' ? 1 : 2;
		p->view = !strncmp(c, "message @", 9) ? 1 : det_view == 0 ? 0
		          : !view_is_title(det_vlab, title);
		/* blk 0: the footer block (the hints), 1: the panel's rows */
		for (l = (l = strchr(end, '\n')) ? l + 1 : NULL; l && *l; l = nx)
		{
			nx = strchr(l, '\n');
			e = nx ? nx : l + strlen(l);
			if (nx)
				nx++;
			while (l < e && (*l == ' ' || !strncmp(l, "\xc2\xa0", 2)))
				l += *l == ' ' ? 1 : 2;
			while (e > l && (e[-1] == ' ' || e[-1] == '\r'))
				e--;
			if (l == e && blk++)
				break;	/* the blank after the rows */
			if (l == e)
				continue;
			/* "enter to view" alone is the rows' hint; with no panel
			** (main viewed, no agent running) "/tasks to see
			** subagents" */
			if (!blk && hf < 0)
				hf = mem_find(l, e, "enter to view tasks", 19) ? 1
				     : mem_find(l, e, "\xe2\x86\x93 to manage", 13) ||
				       mem_find(l, e, "/tasks to see subagents", 23) ? 0
				     : -1;
			if (!blk)
				continue;
			if ((k = !strncmp(l, "\xe2\x9d\xaf", 3)))	/* "❯" */
				for (l += 3; l < e && *l == ' '; l++)
					;
			if (!strncmp(l, "\xe2\x8f\xba", 3))	/* "⏺": viewed */
				vw = p->n;
			/* the row's glyph, one character, then the name */
			for (l++; l < e && (*l & 0xC0) == 0x80; l++)
				;
			while (l < e && *l == ' ')
				l++;
			if (k)
				p->cur = p->n;
			if (e - l == 4 && !strncmp(l, "main", 4))
				p->main = p->n;
			if (va_pwant && va_prow(l, e))
				p->hit = p->n, p->nhit++;
			p->n++;
		}
		p->vw = vw;
		/* no panel rows under a composer: nothing else takes focus */
		p->foc = p->cur >= 0 ? 2 : hf >= 0 ? hf : !p->n ? 0 : -1;
		if (vw >= 0 && p->view >= 0 && p->main >= 0 &&
		    (vw == p->main) != (p->view == 0))
			p->view = -1;	/* the composer and the panel disagree */
	}
	free(txt);
	free(dim);
	return 0;
}

/* Re-read the panel until the focus is foc (-9: any, -1: off the composer,
** the footer or the rows) and the view is view (-1: any; 2: an agent's,
** its "⏺" row the one va_pwant row, #889), and with was,
** until the focus or its row moved off was's; 1 when seen within ms, never
** past cap. */
static int
va_pan_until(const char *path, struct va_pan *p, const char *title, int foc,
             int view, const struct va_pan *was, long ms, long long cap)
{
	long long end = wall_ms() + ms;

	if (cap && end > cap)
		end = cap;
	for (;;)
	{
		if (va_pan_read(path, p, title) == 0)
		{
			if (p->dlg)
				return 0;	/* #905: a prompt; the caller refuses */
			if ((foc == -9 || p->foc == foc ||
			     (foc == -1 && p->foc > 0)) &&
			    (view < 0 || (view == 2 ? p->view == 1 &&
			                  p->nhit == 1 && p->vw == p->hit :
			                  p->view == view)) &&
			    (!was || p->foc != was->foc || p->cur != was->cur))
				return 1;
		}
		if ((ty_sig && !ty_let) || wall_ms() >= end)
			return 0;
		poll(NULL, 0, AG_POLL_MS / 5);
	}
}

/* Up, each press re-read, until the focus is back on the composer: only
** from a focus read on the footer or the rows (Up in the composer recalls
** history), each press one step back: a row to the one above, the first
** row to the footer or (no footer step, captured) the composer, the footer
** to the composer. 0 back, -1 not. */
static int
va_pan_home(const char *path, struct va_pan *p, const char *title)
{
	struct va_pan was;
	int i, let = ty_let;

	ty_let = 1;	/* the way back passes a signal, as the close rule */
	for (i = 0; p->foc > 0 && i < p->n + 3; i++)
	{
		was = *p;
		if (ty_push(path, VA_UP, 0) < 0 ||
		    !va_pan_until(path, p, title, -9, -1, &was, 3000, va_cap_at) ||
		    p->foc < 0 || p->foc > was.foc || (p->foc == was.foc &&
		    (p->foc != 2 || p->cur != was.cur - 1)))
		{
			p->foc = -1;
			break;
		}
	}
	ty_let = let;
	return p->foc == 0 ? 0 : -1;
}

/* #871: back to main on 2.1.332, whose /tasks lists no main row: Down to
** the panel's rows (captured both ways: straight there, or with shells
** listed first to the footer and a second Down), Up/Down to "main", Enter
** (the focus stays on the rows), then Up back to the composer, the screen
** re-read after each key. Never Esc (in an agent's view it stops the
** agent), never x (it stops one). #889: want (a description; NULL main)
** the same way to the agent's row (va_prow), which only the panel lists
** once its turn ended while its shells run; its view verified by the "⏺"
** row and the "Message @…" composer. 0 switched, 1 already on main (no
** key), -1 refused (the focus given back to the composer when read). */
#define VA_PT(p) (want ? (p).hit : (p).main)
static int
va_pan_main(const char *path, const char *title, const char *want, int cut)
{
	struct va_pan p, was;
	const char *why = NULL;
	static char fw[sizeof ((struct sag *)0)->desc];
	char *c;
	size_t l;
	int i, r = -1;

	va_pwant = NULL;
	if (want)	/* folded, as va_pan_read folds the screen */
	{
		snprintf(fw, sizeof fw, "%s", want);
		for (c = fw; *c; c++)
			if (*c >= 'A' && *c <= 'Z')
				*c += 32;
		va_pwant = fw, va_pcut = cut;
	}
	if (va_pan_read(path, &p, title) < 0)
		return va_say(say_code[SAY_NO_SCREEN], "%s",
		              say_why[SAY_NO_SCREEN]), -1;
	if (!want && p.view == 0)
		return 1;
	if (p.view < 0)
		return va_say("timeout", "the view could not be read; no key "
		              "sent"), -1;
	if (want && !p.nhit)
		return va_say("not_listed", "no agents panel row reads \"%s\"; "
		              "no key sent", want), -1;
	if (want && p.nhit > 1)
		return va_say("ambiguous", "%d agents panel rows read \"%s\"; no "
		              "key sent", p.nhit, want), -1;
	if (want && p.view == 1 && p.vw == p.hit)
		return 0;	/* already its view: no key */
	if (p.foc != 0 || p.main < 0)
		return va_say("timeout", "no agents panel with a main row under "
		              "the composer (\"\xe2\x86\x93 to manage\"); no key "
		              "sent"), -1;
	if (va_key(path, VA_DOWN) < 0)
		goto out;
	if (!va_pan_until(path, &p, title, -1, -1, NULL, 3000, va_nav_at))
	{
		why = "Down did not move the focus off the composer";
		goto out;
	}
	if (p.foc == 1 && va_key(path, VA_DOWN) < 0)
		goto out;
	if (!va_pan_until(path, &p, title, 2, -1, NULL, 3000, va_nav_at) ||
	    p.main < 0 || (want && p.nhit != 1))
	{
		why = "Down did not focus the panel's rows";
		goto out;
	}
	for (i = 0; p.cur != VA_PT(p); i++)
	{
		was = p;
		if (i == VA_ROWS)
		{
			why = want ? "the focus never reached the agent's row"
			      : "the focus never reached main";
			goto out;
		}
		if (va_key(path, p.cur < VA_PT(p) ? VA_DOWN : VA_UP) < 0)
			goto out;
		if (!va_pan_until(path, &p, title, 2, -1, &was, 3000, va_nav_at) ||
		    abs(p.cur - was.cur) != 1 || p.main < 0 ||
		    (want && p.nhit != 1))
		{
			why = "the panel's focus did not move one row";
			goto out;
		}
	}
	if (va_key(path, "\r") < 0)
		goto out;
	if (!va_pan_until(path, &p, title, -9, want ? 2 : 0, NULL, 3000,
	                  va_nav_at))
	{
		why = want ? "after Enter on the agent's row its view is not shown"
		      : "after Enter on main the view is not main";
		goto out;
	}
	r = 0;
out:
	if (p.dlg)	/* #905: no key more, not even the way home */
		return va_say(say_code[SAY_PROMPT], "%s", say_why[SAY_PROMPT]),
		       -1;
	if (why)
		va_say("timeout", "%s (focus read as %d, row %d)", why, p.foc,
		       p.cur);
	if (va_pan_home(path, &p, title) == 0 && !r)
		return 0;
	if (p.dlg && r)	/* the switch failed, the prompt came on the way home */
		return va_say(say_code[SAY_PROMPT], "%s", say_why[SAY_PROMPT]),
		       -1;
	if (p.dlg)	/* #907: the prompt came up on the way home */
		return va_say(say_code[SAY_PROMPT], "the view moved to %s, but a "
		       "permission prompt came up on the way back to the "
		       "composer", want ? "the agent" : "main"), -1;
	if (!r)
		va_say("timeout", "the view moved to %s, but the focus did not "
		       "come back to the composer", want ? "the agent" : "main");
	else
		l = strlen(va_detail), snprintf(va_detail + l, sizeof va_detail - l,
		    "; %s", p.foc ? "the focus may not be on the composer"
		    : "focus back on the composer");
	return -1;
}

/* Drive /tasks to description want (NULL: main; pan: through the agents
** panel, #889): 0 switched, 1 already on main, -1 refused (va_reason,
** va_detail). */
static int
va_drive(const char *path, const char *want, const char *ver, int busy,
         const struct sag *sa, const int *ord, int no, int tk,
         const char *title, int pan)
{
	struct va_scr s, was;
	int i, t, m, hit, o;
	/* want cut by cut_text at the meta's cap (possibly a character short) */
	int cut = SAG_CUT(want);

	switch (claude_gate_q(path, 1))
	{
	case CG_EMPTY:
		break;
	case CG_DIALOG:
		return va_say(say_code[SAY_PROMPT], "%s", say_why[SAY_PROMPT]), -1;
	case CG_DRAFT:
		return va_say("prompt_not_empty", "the composer is not empty"), -1;
	default:
		return va_say(say_code[SAY_NO_SCREEN], "%s",
		              say_why[SAY_NO_SCREEN]), -1;
	}
	/* busy (#831): read on VA_VERIFIED only, where /tasks replaces the
	** composer and stays the bottom block (it never retires at the turn's
	** end, so it is closed here, each key after a re-read of that block) */
	if (busy && (!ver || strcmp(ver, VA_VERIFIED)))
		return va_say("busy", "Claude is mid-turn; try when idle"), -1;
	va_busy = busy;
	va_fsent = 0;
	/* #832: on another version the close rule may have no Esc, so a list
	** opened there could be left open: refused before any key */
	if (!ver || strcmp(ver, VA_VERIFIED))
		return va_say("unverified", "Claude Code %s is not %s, the version "
		              "--view-agent was verified on; no key sent",
		              ver ? ver : "(version unknown)", VA_VERIFIED), -1;
	/* #871: 2.1.332's /tasks lists no main: back through the panel */
	if (!want)
		return va_pan_main(path, title, NULL, 0);
	/* #889: only the panel lists an agent whose turn ended while its shells
	** run; #890: the same path on a busy main (captured: only the mode row
	** adds "esc to interrupt", gone while the footer is focused; no key
	** reaches the turn) */
	if (pan)
		return va_pan_main(path, title, want, cut);
	va_floor = -1;
	if (va_read(path, &s) < 0)
		return va_say(say_code[SAY_NO_SCREEN], "%s",
		              say_why[SAY_NO_SCREEN]), -1;
	va_floor = s.top;
	t = ag_type(path, "/tasks", 0);
	if (t && (ty_sig || wall_ms() >= va_nav_at))
		va_stop = 1;
	switch (t)
	{
	case 0:
		break;
	case -3:
		return va_say(say_code[SAY_NOT_SUBMITTED], "/tasks stayed in the "
		              "composer through every Enter"), -1;
	case -4:
		return va_say(say_code[SAY_INTERRUPTED], "%s",
		              say_why[SAY_INTERRUPTED]), -1;
	default:
		return va_say(say_code[SAY_NOT_TYPED], "/tasks could not be "
		              "typed"), -1;
	}
	/* XI112: every refusal from here runs the close rule */
	if (!va_until(path, &s, -1, NULL, env_ms("DCH_VIEW_MS", 5000)))
	{
		va_say("timeout", "no /tasks dialog seen");
		return (void)va_close(path, ver), -1;
	}
	if (s.mode == 2)
	{
		if (!va_title(s.det, want, cut))
		{
			va_say("not_listed", "the one task shown is \"%s\"", s.det);
			return (void)va_close(path, ver), -1;
		}
		for (o = 0; o < no; o++)
			if (o != tk && va_title(s.det, sa[ord[o]].desc,
			    SAG_CUT(sa[ord[o]].desc)))
			{
				va_say("ambiguous", "the one task shown, \"%s\", "
				       "reads as another agent too", s.det);
				return (void)va_close(path, ver), -1;
			}
		if (va_key(path, "f") < 0)
			return -1;
		if (!va_until(path, &s, 0, NULL, 3000))
		{
			va_say("timeout", "the detail pane stayed open after f");
			return (void)va_close(path, ver), -1;
		}
		return va_confirm(path, sa, ord, no, tk);
	}
	for (i = 0; ; i++)
	{
		int forced = 0;

		for (m = 0, hit = -1, t = 0; t < s.n; t++)
			if (s.ag[t] && va_match(s.lab[t], want, cut))
				m++, hit = t;
		/* a no-facts row "Fix   the bug" also reads as "Fix" + facts: when
		** it is another known agent's description too, it may be theirs */
		for (o = 0; m == 1 && o < no; o++)
			if (o != tk &&
			    va_match(s.lab[hit], sa[ord[o]].desc,
				    SAG_CUT(sa[ord[o]].desc)))
				m = 2, forced = 1;
		if (!m)
			va_say("not_listed", "no /tasks row reads \"%s\"", want);
		else if (forced)
			va_say("ambiguous", "the /tasks row \"%s\" reads as another "
			       "agent too", s.lab[hit]);
		else if (m > 1)
			va_say("ambiguous", "%d /tasks rows read \"%s\"", m, want);
		else if (s.focus < 0 || i == VA_ROWS)
			va_say("timeout", "no focused row (last seen on row %d)",
			       s.focus);
		if (!m || m > 1 || s.focus < 0 || i == VA_ROWS)
			return (void)va_close(path, ver), -1;
		if (s.focus == hit)
			break;
		was = s;
		if (va_key(path, s.focus < hit ? "\x1b[B" : "\x1b[A") < 0)
			return -1;
		if (!va_until(path, &s, -2, &was, 3000) || s.mode != 1 ||
		    abs(s.focus - was.focus) != 1)
		{
			va_say("timeout", "the focus went from row %d to %d (%s)",
			       was.focus, s.focus, s.mode == 1 ? "list" : s.mode ?
			       "detail pane" : "no dialog");
			return (void)va_close(path, ver), -1;
		}
	}
	if (va_key(path, "f") < 0)
		return -1;
	if (!va_until(path, &s, 0, NULL, 3000))
	{
		va_say("timeout", "the dialog stayed open after f");
		return (void)va_close(path, ver), -1;
	}
	return va_confirm(path, sa, ord, no, tk);
}

/* #793: navigation was cut by a signal or the cap: the close rule once, to
** va_close_at (at most VA_CLOSE_MS, never past the cap), its keys let
** through a signal; refused interrupted or timeout, the outcome in detail. */
static void
va_cut(const char *path, const char *ver, long cap)
{
	const char *why = ty_own ? "interrupted" : "timeout";
	char p[64];
	struct va_scr s;
	size_t l = strlen(va_detail), n;

	if (ty_own)
		snprintf(p, sizeof p, "a signal came, navigation stopped (");
	else if (cap % 1000)
		snprintf(p, sizeof p, "the %.1f s cap was reached (", cap / 1000.0);
	else
		snprintf(p, sizeof p, "the %ld s cap was reached (", cap / 1000);
	/* the prefix before the last state seen, cut on a UTF-8 boundary */
	n = strlen(p);
	if (l > sizeof va_detail - n - 2)
		for (l = sizeof va_detail - n - 2;
		     l && ((unsigned char)va_detail[l] & 0xC0) == 0x80; l--)
			;
	memmove(va_detail + n, va_detail, l);
	memcpy(va_detail, p, n);
	memcpy(va_detail + n + l, ")", 2);
	va_close_at = wall_ms() + VA_CLOSE_MS;
	if (va_close_at > va_cap_at)
		va_close_at = va_cap_at;
	ty_let = 1;
	l = strlen(va_detail);
	if (va_close(path, ver) == 0)
		snprintf(va_detail + l, sizeof va_detail - l, "; %s",
		         va_until(path, &s, 0, NULL, 1000) ? "the dialog is closed"
		         : "the dialog may still be open");
	ty_let = 0;
	va_reason = why;
}

/* The last "version" a line of transcript tp carries, in v; NULL none. */
static char *
va_version(const char *tp, char *v, size_t vsz)
{
	enum { TAIL = 4 << 20 };
	char *b, *x, *last = NULL;
	struct stat st;
	off_t at;
	ssize_t n;
	int fd;

	v[0] = '\0';
	if (!tp || (fd = open(tp, O_RDONLY | O_CLOEXEC | O_NONBLOCK)) < 0)
		return NULL;
	if (fstat(fd, &st) || !S_ISREG(st.st_mode) || !(b = malloc(TAIL + 1)))
	{
		close(fd);
		return NULL;
	}
	at = st.st_size > TAIL ? st.st_size - TAIL : 0;
	n = pread(fd, b, TAIL, at);
	close(fd);
	if (n < 0)
		n = 0;
	b[n] = '\0';
	/* the last line's top-level "version", never a tool input's (#724);
	** a first line cut by the tail is skipped */
	for (x = b + n; x > b && !v[0]; x = last > b ? last - 1 : b)
	{
		char c = *x;

		for (last = x; last > b && last[-1] != '\n'; last--)
			;
		if (last == b && at > 0)
			break;
		*x = '\0';
		if (mem_find(last, x, "\"version\"", 9) &&
		    dch_json_string(last, "version", v, vsz) != 0)
			v[0] = '\0';
		*x = c;
	}
	free(b);
	return *v ? v : NULL;
}

#endif

static int
va_print(const char *name, int res, int json)
{
	static const char *const rs[] = { "switched", "already_main",
	                                  "refused" };
	const char *r = rs[res < 0 ? 2 : res];

	if (json)
	{
		fputs("{\"name\":", stdout);
		put_json_str(name);
		printf(",\"result\":\"%s\",\"reason\":", r);
		put_json_str(res < 0 ? va_reason : "");
		fputs(",\"detail\":", stdout);
		put_json_str(res < 0 ? va_detail : "");
		fputs("}\n", stdout);
	}
	else if (res < 0)
		fprintf(stderr, "dch: %s: %s (%s)\n", name, va_detail, va_reason);
	else
		printf("%s: %s\n", name, res ? "already on main" : "switched");
	return res < 0;
}

static int
do_view_agent_verb(const char *name, const char *id, int json)
{
	static struct sag a[SUB_CAND];
	const char *self = getenv("DCH_SESSION");
	char selfb[256], cb[256], path[1100], tp[2000], vb[32], *ver = NULL;
	const char *want = NULL;
	struct cmd_info ci;
	struct crec r;
	long cx = 0, cap = env_ms("DCH_VIEW_TOTAL_MS", 12000);
	long long t0 = wall_ms();	/* #793: the cap counts from here */
	int st, ord[SUB_CAND], no, k, res, pan = 0;

	ty_arm();
	session_sock_path(name, path, sizeof path);
	memset(&r, 0, sizeof r);
	if (self && *self && strcmp(canon_name(self, selfb, sizeof selfb),
	                            canon_name(name, cb, sizeof cb)) == 0)
		return va_say(say_code[SAY_SELF], "%s", say_why[SAY_SELF]),
		       va_print(name, -1, json);
	if ((st = cmd_query(path, &ci)) == DCH_ST_UNSUP)
		return va_say(say_code[SAY_OLD_MASTER], "%s",
		              say_why[SAY_OLD_MASTER]), va_print(name, -1, json);
	if (st != 0)
		return va_say(say_code[SAY_NO_SESSION], "%s",
		              say_why[SAY_NO_SESSION]), va_print(name, -1, json);
	k = ci.pid <= 0 ? SAY_NOT_CLAUDE
	    : agent_front(ci.pid, &r, &cx) <= 0 ? SAY_NOT_CLAUDE
	    : proc_fg(ci.pid, r.pid) == 0 ? SAY_NOT_FG : SAY_OK;
	cmd_info_free(&ci);
	if (k != SAY_OK)
		return va_say(say_code[k], "%s", say_why[k]),
		       va_print(name, -1, json);
#ifndef HAVE_LIBGHOSTTY_VT
	(void)a, (void)ord, (void)no, (void)res, (void)want;
	(void)tp, (void)vb, (void)ver, (void)id, (void)cap, (void)t0, (void)pan;
	return va_say(say_code[SAY_NO_SCREEN], "%s", say_why[SAY_NO_SCREEN]),
	       va_print(name, -1, json);	/* dch-lite: no mirror to gate on */
#else
	if (dch_env_on("DCH_NO_DETECT"))
		return va_say(say_code[SAY_NO_SCREEN], "%s",
		              say_why[SAY_NO_SCREEN]), va_print(name, -1, json);
	if (claude_transcript(&r, tp, sizeof tp) != 0)
		tp[0] = '\0';
	no = *tp && strcmp(id, "main") ? sub_collect(tp, proc_started(r.pid),
	                                              a, ord, NULL, 0) : 0;
	for (k = 0; k < no && strcmp(a[ord[k]].id, id); k++)
		;
	ver = va_version(*tp ? tp : NULL, vb, sizeof vb);
	if (strcmp(id, "main"))
	{
		if (k == no)
			return va_say("not_listed", "no subagent %s", id),
			       va_print(name, -1, json);
		/* #841: an ended agent is gone from /tasks, even one whose shells
		** still run (--ls-json "background"); /tasks lists those shells.
		** #889: such a one (turn ended, not failed, launched in the
		** background) is driven through the agents panel instead */
		pan = a[ord[k]].state == 1 && a[ord[k]].rb &&
		      shell_agent(r.pid, r.sid, tp, id);
		if (a[ord[k]].state && !pan)
			return va_say("not_listed", "subagent %s %s; an agent whose "
			              "turn ended is not in /tasks, even while its "
			              "shells run", id, a[ord[k]].state == 2 ?
			              "failed" : "ended its turn"),
			       va_print(name, -1, json);
		if (a[ord[k]].rb == 0)	/* the row's "run_in_background":false */
			return va_say("not_listed", "subagent %s runs in the "
			              "foreground (not in /tasks)", id),
			       va_print(name, -1, json);
		want = a[ord[k]].desc;
	}
	ty_codex = 0;
	/* everything ends by the cap; navigation VA_CLOSE_MS before it */
	va_cap_at = t0 + cap;
	ag_cap = va_nav_at = va_cap_at - VA_CLOSE_MS;
	res = va_drive(path, want, ver, strcmp(r.status, "busy") == 0 &&
	               va_turn_runs(path, r.name), a, ord,
	               no, k, r.name, pan);
	ag_cap = 0;
	if (res != 0 && va_stop)
		va_cut(path, ver, cap);
	return va_print(name, res && va_stop ? -1 : res, json);
#endif
}

/* each_pid callback: pid when it is in the process group *arg. */
static int
pgrp_member(long pid, void *arg)
{
	return getpgid((pid_t)pid) == (pid_t)*(long *)arg ? (int)pid : 0;
}

/* `--run <n> <text...>` (#112): into a Claude Code session, text and Enter in
** one burst fold the Enter into the paste, so the text goes through --say's
** gate (empty composer, typed, Enter once it shows, re-Entered). A slash
** command is typed raw, as Claude's menu must see it. Anything else — a
** shell, another program, a master without a mirror, dch-lite, your own
** session — keeps the plain burst. Exit 1 with `dch: <n>: <reason> — <why>` when the gate fails. */
static int
do_run_verb(const char *name, char **words, int nwords)
{
	struct cmd_info ci;
	struct crec r;
	const char *self = getenv("DCH_SESSION");
	char selfb[256], cb[256], path[1100];
	long fg = -1, cx;
	int c = 0;
#ifdef HAVE_LIBGHOSTTY_VT
	char *text;
	size_t len = 1;
	int k;
#endif

	/* Your own session keeps the burst: the gate would wait on the composer
	** of the agent that is running this very command. */
	if (self && *self && strcmp(canon_name(self, selfb, sizeof selfb),
	    canon_name(name, cb, sizeof cb)) == 0)
		goto burst;
	session_sock_path(name, path, sizeof path);
	if (nwords == 0 || cmd_query(path, &ci) != 0)
		goto burst;
	/* a suspended Claude (#282): the burst, only when what is in front of
	** its terminal is in front up to the session's (a wrapper that does
	** not read keeps it for the shell around it, MED-CW1) */
	if (ci.pid > 0 && agent_front(ci.pid, &r, &cx) > 0 &&
	    (c = proc_fg(ci.pid, r.pid)) == 0 &&
	    (proc_stat(r.pid, &fg, NULL, NULL) < 0 || fg <= 0 ||
	     /* a live member: in `grep … | less` the leader is gone (LOW-CW5) */
	     proc_fg(ci.pid, proc_ppid(fg) < 0 ? each_pid(pgrp_member, &fg)
	                                       : fg) != 1))
	{
		cmd_info_free(&ci);
		fprintf(stderr, "dch: %s: %s — %s\n", name, say_code[SAY_NOT_FG],
		        say_why[SAY_NOT_FG]);
		return 1;
	}
	cmd_info_free(&ci);
#ifdef HAVE_LIBGHOSTTY_VT
	if (!c || claude_gate_q(path, 1) == CG_NOVT)
		goto burst;
	for (k = 0; k < nwords; k++)
		len += strlen(words[k]) + 1;
	if (!(text = malloc(len)))
		return 1;
	for (text[0] = '\0', k = 0; k < nwords; k++)
		strcat(strcat(text, k ? " " : ""), words[k]);
	ty_arm();
	c = say_type(path, text, text[0] != '/');
	free(text);
	if (c == SAY_OK)
		return 0;
	fprintf(stderr, "dch: %s: %s — %s\n", name, say_code[c], say_why[c]);
	return 1;
#else
	(void)c;	/* lite: read only in the check above */
#endif
burst:
	return do_send_verb(name, words, nwords, 1);
}

/* --stop needs a 1.24.0 master: an older one (or one without a version
** sidecar) does not know <sock>.stopped and records the end as a death,
** which --revive --all would bring back. */
static int
stop_old_master(const char *name)
{
	const char *v = session_version(name);
	int a, b;

	return !v || sscanf(v, "%d.%d", &a, &b) != 2 ||
	       a < 1 || (a == 1 && b < 24);
}

/* `--stop <name>...|--all [--json]` (names NULL = every session). Exit
** status 1 when any session failed or was interrupted. */
static int
do_stop_verb(char **names, int nnames, int json)
{
	struct slist sl = {0};
	const char *self = getenv("DCH_SESSION");
	char selfb[256], cb[256], path[1100];
	int k, bad = 0;
#ifdef HAVE_LIBGHOSTTY_VT
	const char *pmsg = getenv("DCH_PAUSE_MSG"), *rmsg = getenv("DCH_RESUME_MSG");
	struct agent *ag;
	int na = 0;
#endif

	if (self && *self)
		self = canon_name(self, selfb, sizeof selfb);
	if (!names)
	{
		list_sessions(&sl);
		names = sl.v;
		nnames = sl.n;
	}
#ifdef HAVE_LIBGHOSTTY_VT
	if (!(ag = calloc((size_t)nnames + 1, sizeof *ag)))
	{
		slist_free(&sl);
		return 1;
	}
#endif
	for (k = 0; k < nnames; k++)
	{
		struct cmd_info ci;
		struct crec r;
		const char *why;
		long mpid, cx = 0;
		int c = -1, st = -1;
#ifdef HAVE_LIBGHOSTTY_VT
		char tid[64], cxh[1200];
#endif

		session_sock_path(names[k], path, sizeof path);
		if (self && *self &&
		    strcmp(self, canon_name(names[k], cb, sizeof cb)) == 0)
			c = SAY_SELF;
		else if ((st = cmd_query(path, &ci)) == -4 && sl.v)
			continue;	/* --all: a stale socket, no session */
		else if (st == DCH_ST_UNSUP)
			c = SAY_OLD_MASTER;
		else if (st != 0)
			c = SAY_NO_SESSION;
		else if (stop_old_master(names[k]))
		{
			stop_print(names[k], "failed", "old_master", "its master "
			           "predates --stop (dch --restart it)", "", "", json);
			cmd_info_free(&ci);
			bad = 1;
			continue;
		}
		else if (!ci.state || strcmp(ci.state, "running") != 0)
		{
			/* --stop arms its own hold: someone else's owns the exit */
			stop_print(names[k], "skipped", "respawn_pending",
			           "a respawn is pending", "", "", json);
			cmd_info_free(&ci);
			continue;
		}
		else if (proc_depth((long)getpid(), ci.pid) >= 0)
			c = SAY_SELF;
		if (c == SAY_SELF && st == 0)
			cmd_info_free(&ci);
		if (c >= 0)
		{
			stop_print(names[k], c < SAY_NO_SESSION ? "skipped" : "failed",
			           say_code[c], say_why[c], "", "", json);
			bad |= c >= SAY_NO_SESSION;
			continue;
		}
		mpid = proc_ppid(ci.pid);
		/* no Claude: a Codex is paused and /quit the same way (#659) */
		if (agent_front(ci.pid, &r, &cx) == 0)
		{
			int cp = claude_proc(ci.pid) > 0;

			cmd_info_free(&ci);
			if (cp)
			{
				/* ending it would hang up a Claude unpaused, its id
				** unknown: leave it */
				stop_ag = "claude";
				stop_print(names[k], "failed", "claude_unreadable", "a "
				           "claude runs in it, but no session record of "
				           "it can be read; left running", "", "", json);
				stop_ag = NULL;
				bad = 1;
				continue;
			}
			json_phase(names[k], "ending", json);
			why = stop_end(names[k], path, mpid, NULL);
			if (!why && stop_ok_norec(names[k], "", json))
				continue;
			stop_print(names[k], why ? "failed" : "ok",
			           why ? "end_failed" : "", why ? why : "", "", "",
			           json);
			bad |= why != NULL;
			continue;
		}
		if (proc_fg(ci.pid, cx > 0 ? cx : r.pid) == 0)
		{
			/* the pause message and /exit would go to the shell in
			** front (#282) */
			cmd_info_free(&ci);
			stop_ag = cx > 0 ? "codex" : "claude";
			stop_print(names[k], "failed", say_code[SAY_NOT_FG],
			           say_why[SAY_NOT_FG], "", "", json);
			stop_ag = NULL;
			bad = 1;
			continue;
		}
#ifdef HAVE_LIBGHOSTTY_VT
		if (cx > 0 && (why = codex_daemon(cx)))
		{
			/* left running: its session stays, nothing typed */
			cmd_info_free(&ci);
			stop_ag = "codex";
			stop_print(names[k], "skipped", "codex_daemon", why, "", "",
			           json);
			stop_ag = NULL;
			continue;
		}
		if (cx > 0 && dch_codex_thread(cx, tid, sizeof tid, cxh,
		                               sizeof cxh) < 0)
		{
			cmd_info_free(&ci);
			stop_ag = "codex";
			stop_print(names[k], "skipped", "no_thread", cx_no_thread, "",
			           "", json);
			stop_ag = NULL;
			continue;
		}
		if (claude_gate(path) != CG_NOVT)
		{
			struct agent *a = &ag[na++];

			snprintf(a->sid, sizeof a->sid, "%s", cx > 0 ? tid : "");

			snprintf(a->name, sizeof a->name, "%s", names[k]);
			snprintf(a->path, sizeof a->path, "%s", path);
			a->ci = ci;
			a->argv = ci.argv;
			a->argc = ci.argc;
			a->codex = cx > 0;
			a->tok = a->codex ? codex_tok(a->argv, a->argc)
			                  : dch_claude_tok(a->argv, a->argc);
			a->cpid = a->codex ? cx : r.pid;
			if (!a->codex)
				snprintf(a->ver, sizeof a->ver, "%s", r.ver);
			a->mpid = mpid;
			a->stop = 1;
			a->json = json;
			continue;
		}
#endif
		/* nothing is typed without the mirror to gate on */
		cmd_info_free(&ci);
		stop_ag = cx > 0 ? "codex" : "claude";
		stop_print(names[k], "skipped", say_code[SAY_NO_SCREEN],
		           say_why[SAY_NO_SCREEN], "", "", json);
		stop_ag = NULL;
	}
#ifdef HAVE_LIBGHOSTTY_VT
	if (na)
		bad |= ag_run(ag, na, pmsg && *pmsg ? pmsg : stop_pause_msg,
		              rmsg && *rmsg ? rmsg : stop_resume_msg) > 0;
	for (k = 0; k < na; k++)
	{
		cmd_info_free(&ag[k].ci);
		free(ag[k].ag.launch);
	}
	free(ag);
#endif
	slist_free(&sl);
	return bad ? 1 : 0;
}

/* ---- session history: --history, --revive (#042) -------------------- */

/* One record from dch_history_dir() (written by master.c's rec_*). */
struct hrec
{
	char file[300];		/* record basename without .json */
	char *body;		/* as stored, one line */
	char name[512], alias[600], cwd[PATH_MAX], end[192];
	char sid[64], aname[256], acwd[PATH_MAX];
	char ansrc[32];		/* the agent's name_source, "" none (#823) */
	char mwarn[512];	/* --revive: memory_dir_command's warning */
	char effb[17], *eff;	/* --revive: Claude's --effort, NULL none (#922) */
	char acfg[1400];	/* agent's config_dir, "" = the default (#065) */
	char cx[40], cxhome[1200];	/* a Codex's thread and home (#655) */
	long started, updated, ended;
	char **argv, **launch;	/* malloc'd blocks */
	int argc, launchc, live;
	int pinned;		/* <file>.pin beside it (dch --pin) */
	/* --revive */
	char as[512];
	int mode;		/* RV_* */
	long long deadline;
};

enum { RV_SKIP, RV_PLAIN, RV_ARGV, RV_SHELL, RV_CODEX };

static void
hrec_free(struct hrec *r, int n)
{
	int k;

	for (k = 0; k < n; k++)
	{
		free(r[k].body);
		free(r[k].argv);
		free(r[k].launch);
	}
	free(r);
}

/* Does a master answer on `name`? The view's o asks it too (#232). 1 with
** errno EAGAIN: it is there but stuck (#265), else errno 0 (#269). */
int
name_live(const char *name)
{
	char sp[1100];
	int s;

	session_sock_path(name, sp, sizeof sp);
	if ((s = control_connect_path(sp)) < 0)
		return errno == EAGAIN;	/* stuck is live (#265) */
	close(s);
	errno = 0;
	return 1;
}

/* An older master recorded claude's one-shot prompt (#138): write v[0..n)
** over the string array `key` (in `object`, else at the top) of *body, so
** --history --json does not show what a revive would not send. Left as it
** was when anything fails: hrec_load's arrays are cut either way. */
static void
hrec_put(char **body, const char *object, const char *key, char **v, int n)
{
	struct json_parser p;
	char *a = NULL, *nb = NULL, *q;
	size_t al = 0, cap;
	FILE *f;
	int o = 0, fl, k, ok = 1;

	if (dch_json_parse(&p, *body) < 0 ||
	    (object && ((o = dch_json_field(&p, 0, object)) < 0 ||
	                p.tok[o].kind != JSON_OBJECT)) ||
	    (fl = dch_json_field(&p, o, key)) < 0 ||
	    p.tok[fl].kind != JSON_ARRAY || !(f = open_memstream(&a, &al)))
	{
		dch_json_free(&p);
		return;
	}
	fputc('[', f);
	for (k = 0; k < n && ok; k++)
	{
		cap = strlen(v[k]) * 6 + 3;
		ok = (q = malloc(cap)) &&
		     dch_json_quote(q, cap, v[k]) != (size_t)-1;
		if (ok)
			fprintf(f, "%s%s", k ? "," : "", q);
		free(q);
	}
	fputc(']', f);
	ok = fclose(f) == 0 && ok;	/* al holds the size from here */
	cap = strlen(*body) + al + 1;
	if (ok && (nb = malloc(cap)))
	{
		/* the array's token runs from its '[' to just past its ']' */
		snprintf(nb, cap, "%.*s%s%s", p.tok[fl].start, *body, a,
		         *body + p.tok[fl].end);
		free(*body);
		*body = nb;
	}
	free(a);
	dch_json_free(&p);
}

/* Drop claude's one-shot prompt from a record's argv (and body). */
static void
hrec_strip(struct hrec *r, char **v, int *argc, const char *object,
           const char *key)
{
	char **s = v ? malloc(((size_t)*argc + 1) * sizeof *s) : NULL;
	char kind[16];
	int n, ag;

	/* a Claude agent was seen: a wrapped claude's prompt goes too (#141) */
	ag = dch_json_nested_string(r->body, "agent", "kind", kind,
	                            sizeof kind) == 0 && !strcmp(kind, "claude");
	if (s && (n = dch_claude_strip(v, *argc, s, ag)) < *argc)
	{
		/* v (dch_json_strv's block) has room: n < *argc */
		memcpy(v, s, ((size_t)n + 1) * sizeof *s);
		*argc = n;
		hrec_put(&r->body, object, key, v, n);
	}
	free(s);
}

static int
hrec_load(int dfd, const char *fn, struct hrec *r)
{
	struct stat st;
	size_t n = strlen(fn);
	ssize_t got;
	char sd[sizeof sock_dir], pin[sizeof r->file + 4], *fx;
	int fd;

	memset(r, 0, sizeof *r);
	/* dfd: dirfd's, which can fail */
	if (dfd < 0 || n < 6 || n - 5 >= sizeof r->file ||
	    strcmp(fn + n - 5, ".json"))
		return -1;
	snprintf(r->file, sizeof r->file, "%.*s", (int)(n - 5), fn);
	fd = openat(dfd, fn, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
	if (fd < 0)
		return -1;
	/* ours and nobody else's: a record is a command we would run */
	if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode) ||
	    st.st_uid != getuid() || (st.st_mode & 022) ||
	    st.st_size <= 0 || st.st_size > 1024 * 1024 ||
	    !(r->body = malloc((size_t)st.st_size + 1)))
	{
		close(fd);
		return -1;
	}
	got = read(fd, r->body, (size_t)st.st_size);
	close(fd);
	r->body[got > 0 ? got : 0] = '\0';
	chomp(r->body);
	/* an older master wrote bytes that are not UTF-8 as they came */
	if ((fx = dch_utf8_fix(r->body)))
	{
		free(r->body);
		r->body = fx;
	}
	/* the slug folds '/' and '-' together: only this socket dir's own */
	if (!dch_json_is_object(r->body) ||
	    dch_json_string(r->body, "sock_dir", sd, sizeof sd) < 0 ||
	    strcmp(sd, sock_dir) != 0 ||
	    dch_json_string(r->body, "name", r->name, sizeof r->name) < 0 ||
	    /* #203's name_ok, a leading '-' apart as there: an older dch's
	    ** -x is still listed, pinned and forgotten, never revived */
	    !name_ok(r->name + strspn(r->name, "-")) ||
	    dch_json_string(r->body, "cwd", r->cwd, sizeof r->cwd) < 0 ||
	    dch_json_string(r->body, "end", r->end, sizeof r->end) < 0 ||
	    !(r->argv = dch_json_strv(r->body, NULL, "argv", &r->argc)))
	{
		free(r->body);
		r->body = NULL;
		return -1;
	}
	(void)dch_json_string(r->body, "alias", r->alias, sizeof r->alias);
	(void)dch_json_long(r->body, "started", &r->started);
	(void)dch_json_long(r->body, "updated", &r->updated);
	(void)dch_json_long(r->body, "ended", &r->ended);
	if (dch_json_nested_string(r->body, "agent", "session_id", r->sid,
	                           sizeof r->sid) == 0 && r->sid[0])
	{
		(void)dch_json_nested_string(r->body, "agent", "name", r->aname,
		                             sizeof r->aname);
		(void)dch_json_nested_string(r->body, "agent", "name_source",
		                             r->ansrc, sizeof r->ansrc);
		(void)dch_json_nested_string(r->body, "agent", "cwd", r->acwd,
		                             sizeof r->acwd);
		if (dch_json_nested_string(r->body, "agent", "config_dir",
		                           r->acfg, sizeof r->acfg) < 0)
			r->acfg[0] = '\0';
		r->launch = dch_json_strv(r->body, "agent", "launch",
		                          &r->launchc);
		hrec_strip(r, r->launch, &r->launchc, "agent", "launch");
	}
	else
		r->sid[0] = '\0';
	if (dch_json_nested_string(r->body, "codex", "thread_id", r->cx,
	                           sizeof r->cx) < 0 || !dch_codex_id_ok(r->cx) ||
	    dch_json_nested_string(r->body, "codex", "home", r->cxhome,
	                           sizeof r->cxhome) < 0)
		r->cx[0] = r->cxhome[0] = '\0';
	hrec_strip(r, r->argv, &r->argc, NULL, "argv");
	/* A record with an end is over even if a new session took its name;
	** live means its own socket answers, so a record a cold start moved
	** aside (<name>.<ended>.json) is history beside the name's live one. */
	r->live = !r->end[0] && name_live(r->file);
	if (!r->end[0] && !r->live)
		snprintf(r->end, sizeof r->end, "vanished");
	snprintf(pin, sizeof pin, "%s.pin", r->file);
	r->pinned = fstatat(dfd, pin, &st, AT_SYMLINK_NOFOLLOW) == 0 &&
	            S_ISREG(st.st_mode);
	return 0;
}

#ifdef HAVE_LIBGHOSTTY_VT
/* --stop: did the session at `path` (its socket) leave a record that ended
** "stopped", at `since` or later, with an agent id? Into sid: 0, or -1. */
static int
stop_recorded(const char *path, long since, char *sid, size_t sidsz)
{
	const char *b = strrchr(path, '/');
	char dir[1024], fn[300];
	struct hrec h;
	size_t n;
	int dfd, ok;

	b = b ? b + 1 : path;
	n = strlen(b);
	if (n < 6 || strcmp(b + n - 5, ".sock") != 0 ||
	    snprintf(fn, sizeof fn, "%.*s.json", (int)(n - 5), b)
	    >= (int)sizeof fn ||
	    dch_history_dir(dir, sizeof dir, sock_dir, 0) < 0 ||
	    (dfd = open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW)) < 0)
		return -1;
	ok = hrec_load(dfd, fn, &h) == 0 && strcmp(h.end, "stopped") == 0 &&
	     (h.sid[0] || h.cx[0]) && h.ended >= since;
	close(dfd);
	if (ok)	/* a Codex's: its thread (#659) */
		snprintf(sid, sidsz, "%s", h.sid[0] ? h.sid : h.cx);
	free(h.body);
	free(h.argv);
	free(h.launch);
	return ok ? 0 : -1;
}
#endif

static long
hrec_when(const struct hrec *r)
{
	return r->ended ? r->ended : r->updated;
}

static int
hrec_cmp(const void *a, const void *b)
{
	long x = hrec_when(a), y = hrec_when(b);

	return x < y ? 1 : x > y ? -1 : 0;
}

/* Every readable record, newest end first. */
static int
history_load(struct hrec **out)
{
	char dir[1024];
	struct dirent *de;
	struct hrec *v = NULL, *nv;
	int n = 0, cap = 0;
	DIR *d;

	*out = NULL;
	if (dch_history_dir(dir, sizeof dir, sock_dir, 0) < 0 ||
	    !(d = opendir(dir)))
		return 0;
	while ((de = readdir(d)))
	{
		if (n == cap)
		{
			cap = cap ? cap * 2 : 16;
			if (!(nv = realloc(v, (size_t)cap * sizeof *v)))
				break;
			v = nv;
		}
		if (hrec_load(dirfd(d), de->d_name, &v[n]) == 0)
			n++;
	}
	closedir(d);
	if (n)
		qsort(v, (size_t)n, sizeof *v, hrec_cmp);
	*out = v;
	return n;
}

static void
put_argv(char **v)
{
	int k;

	for (k = 0; v && v[k]; k++)
		printf("%s%s", k ? " " : "", v[k]);
}

/* --history's remote records (#115), after the local ones: every field a
** peer sent escaped in text; in JSON the record as it sent it (C1, DEL and
** bidi controls as \u escapes) with "host" and "stale" added. */
static void
history_remote(int json, int first)
{
	struct dch_rrec *v;
	int n = dch_remote_history(&v, 1), k;
	char en[1100], ea[1100], ee[300], ec[1600], eg[1600], es[300], ef[1000];

	for (k = 0; k < n; k++)
	{
		const struct dch_rrec *r = &v[k];
		char when[32] = "-";
		time_t t = (time_t)r->when;
		size_t jl = strlen(r->json);

		if (json)
		{
			printf("%s%.*s,\"host\":", first ? "" : ",", (int)(jl - 1),
			       r->json);
			put_json_str(r->host);
			printf(",\"stale\":%s}", r->stale ? "true" : "false");
			first = 0;
			continue;
		}
		dch_remote_esc(en, sizeof en, r->name);
		dch_remote_esc(ea, sizeof ea, r->alias);
		dch_remote_esc(ee, sizeof ee, r->end[0] ? r->end : "vanished");
		dch_remote_esc(ec, sizeof ec, r->cwd);
		dch_remote_esc(eg, sizeof eg, r->argv);
		if (t)
			strftime(when, sizeof when, "%Y-%m-%d %H:%M",
			         localtime(&t));
		printf("%s:%s%s%s%s  %s  %s  %s  $ %s", r->host, en,
		       ea[0] ? " (" : "", ea, ea[0] ? ")" : "", when, ee, ec, eg);
		if (r->sid[0])
		{
			dch_remote_esc(ea, sizeof ea, r->aname);
			dch_remote_esc(es, sizeof es, r->sid);
			printf("  [claude %s%s%s]", ea, ea[0] ? " " : "", es);
		}
		if (r->pinned)
			fputs("  [pinned]", stdout);
		if (strcmp(r->file, r->name))
		{
			dch_remote_esc(ef, sizeof ef, r->file);
			printf("  [record %s]", ef);
		}
		puts(r->stale ? "  [stale]" : "");
	}
	dch_remote_hfree(v, n);
}

static int
do_history_verb(int json, int remote)
{
	struct hrec *r;
	int n = history_load(&r), k, first = 1;

	if (json)
		putchar('[');
	for (k = 0; k < n; k++)
	{
		char when[32] = "-", cb[256], fq[2048];
		time_t t = (time_t)hrec_when(&r[k]);
		const char *v;
		/* moved aside by a cold start under its name: the text output
		** names its file (--json names every record's file) */
		int aside = strcmp(r[k].file, canon_name(r[k].name, cb,
		                                         sizeof cb)) != 0, hasf;

		if (r[k].live)
			continue;
		if (json)
		{
			/* As stored, one line each; a dead end "" reads vanished,
			** a pinned one gains "pinned":true before its '}', every
			** one "file". */
			size_t bl;

			v = strstr(r[k].body, "\"end\":\"\"");
			fputs(first ? "" : ",", stdout);
			if (v)
				printf("%.*s\"end\":\"vanished\"",
				       (int)(v - r[k].body), r[k].body);
			v = v ? v + 8 : r[k].body;
			bl = strlen(v);
			hasf = dch_json_quote(fq, sizeof fq, r[k].file)
			       != (size_t)-1;
			if ((r[k].pinned || hasf) && bl && v[bl - 1] == '}')
				printf("%.*s%s%s%s}", (int)(bl - 1), v, r[k].pinned
				       ? ",\"pinned\":true" : "", hasf ? ",\"file\":"
				       : "", hasf ? fq : "");
			else
				fputs(v, stdout);
			first = 0;
			continue;
		}
		if (t)
			strftime(when, sizeof when, "%Y-%m-%d %H:%M", localtime(&t));
		printf("%s%s%s%s  %s  %s  %s  $ ", r[k].name,
		       r[k].alias[0] ? " (" : "", r[k].alias,
		       r[k].alias[0] ? ")" : "", when, r[k].end, r[k].cwd);
		put_argv(r[k].argv);
		if (r[k].sid[0])
			printf("  [claude %s%s%s]", r[k].aname,
			       r[k].aname[0] ? " " : "", r[k].sid);
		else if (r[k].cx[0])
			printf("  [codex %s]", r[k].cx);
		if (r[k].pinned)
			fputs("  [pinned]", stdout);
		if (aside)
			printf("  [record %s]", r[k].file);
		putchar('\n');
	}
	if (remote)
	{
		fflush(stdout);	/* the local lines first, a stderr note after */
		history_remote(json, first);
	}
	if (json)
		puts("]");
	hrec_free(r, n);
	return 0;
}

/* What --revive --all takes: a session that died (not exit 0, not dch -k
** or --stop),
** recently, after a real run. A test session that ends on a signal on
** purpose lives seconds; one from last week is history, not work in
** flight. Both stay in --history and revive by name. */
#define RV_ALL_MAX_AGE	(3L * 86400L)
#define RV_ALL_MIN_LIFE	(5L * 60L)

static int
rv_all_takes(const struct hrec *h)
{
	long seen = hrec_when(h);

	return !h->live && strcmp(h->end, "killed") != 0 &&
	       strcmp(h->end, "stopped") != 0 &&
	       strcmp(h->end, "exit 0") != 0 &&
	       seen >= (long)time(NULL) - RV_ALL_MAX_AGE &&
	       seen - h->started >= RV_ALL_MIN_LIFE;
}

/* ---- the session picker (#075): picker.c, hosted on a tty ----------- */
/*
** picker.c draws it and moves about it; here are its rows (pk_load), its
** actions (pk_do: every key past moving about) and the tty under it.
*/

#define PK_HIST_MAX 50

static void
pk_on_winch(int sig)
{
	(void)sig;
	pk_winch = 1;
}

/* A session group (#544): its tab's name and its pattern, matched as the
** regex (mode 1) or as text, ignoring case (mode 2). */
struct pkgrp
{
	char name[33], pat[256], col[8];	/* col: "#rrggbb" or "" */
	regex_t re;
	int mode;
};

struct pkgrps
{
	struct pkgrp g[PK_GMAX];
	int n;
};

/* A group name the config can't hold: a control byte (the tab bar prints
** it raw), an edge blank (config_line trims it), or a built-in tab's name.
** pk_group and --group-rename share it. */
static int
group_name_bad(const char *v, size_t nl)
{
	size_t k;

	for (k = 0; k < nl; k++)
		if ((unsigned char)v[k] < 0x20 || v[k] == 0x7f)
			return 1;
	return nl && (v[0] == ' ' || v[nl - 1] == ' ' ||
	              (nl == 8 && !strncasecmp(v, "Sessions", nl)) ||
	              (nl == 7 && !strncasecmp(v, "History", nl)));
}

/* A `group = <name> = <regex>` line's value: split at its first '=', both
** trimmed; an empty name, or a name or regex over its cap, is skipped. An
** empty regex makes a manual-only group (#721): no pattern, only --group-set. */
static void
pk_group(void *arg, const char *v)
{
	struct pkgrps *gs = arg;
	const char *eq = v ? strchr(v, '=') : NULL, *r;
	size_t nl, k;

	if (!eq || gs->n >= PK_GMAX)
		return;
	for (nl = (size_t)(eq - v); nl && (v[nl - 1] == ' ' ||
	     v[nl - 1] == '\t'); nl--)
		;
	for (r = eq + 1; *r == ' ' || *r == '\t'; r++)
		;
	if (!nl || nl >= sizeof gs->g->name ||
	    strlen(r) >= sizeof gs->g->pat)
		return;
	/* an unusable name, and a name an earlier group has */
	if (group_name_bad(v, nl))
		return;
	for (k = 0; k < (size_t)gs->n; k++)
		if (strlen(gs->g[k].name) == nl &&
		    !strncasecmp(gs->g[k].name, v, nl))
			return;
	memcpy(gs->g[gs->n].name, v, nl);
	gs->g[gs->n].name[nl] = '\0';
	snprintf(gs->g[gs->n++].pat, sizeof gs->g->pat, "%s", r);
}

/* A `group_color = <name> = #rrggbb` line (#715): the colour of the named
** group's tab, the name matched ignoring case; anything else is ignored,
** the last line for a name wins. */
static void
pk_group_color(void *arg, const char *v)
{
	struct pkgrps *gs = arg;
	const char *eq = v ? strchr(v, '=') : NULL, *r;
	size_t nl, k;

	if (!eq)
		return;
	for (nl = (size_t)(eq - v); nl && (v[nl - 1] == ' ' ||
	     v[nl - 1] == '\t'); nl--)
		;
	for (r = eq + 1; *r == ' ' || *r == '\t'; r++)
		;
	if (strlen(r) != 7 && !(strlen(r) > 7 && strspn(r + 7, " \t") ==
	    strlen(r + 7)))
		return;
	if (r[0] != '#' || strspn(r + 1, "0123456789abcdefABCDEF") < 6)
		return;
	for (k = 0; k < (size_t)gs->n; k++)
		if (strlen(gs->g[k].name) == nl &&
		    !strncasecmp(gs->g[k].name, v, nl))
		{
			memcpy(gs->g[k].col, r, 7);
			gs->g[k].col[7] = '\0';
		}
}

/* Is regex p too big to compile? glibc's regcomp copies an atom per `+`
** and per count of `{n,m}`, so stacked or nested repeats grow
** exponentially: `a++++...` (#616) ate gigabytes. Counts the copies, the
** atoms of a (group) together; over PK_RECOPIES is too big. A `+` or a
** count of an atom that can match empty is too big too: glibc's closure
** walk over its copies is exponential, `((){,49}){8,}` ran for minutes
** (#918). */
#define PK_RECOPIES 1024
static int
pk_rebig(const char *p)
{
	size_t sum[32], last[32], f, m;	/* per open group: copies, last atom's */
	size_t nn[32];	/* per open group: atoms of its branch empty can't match */
	char lnul[32], gnul[32];	/* last atom, a done branch, can match empty */
	char *e;
	int d = 0, z;

	sum[0] = last[0] = nn[0] = 0;
	lnul[0] = gnul[0] = 0;
	for (; *p; p++)
	{
		f = z = 0;
		if (*p == '(')
		{
			if (++d == 32)
				return 1;
			sum[d] = last[d] = nn[d] = 0;
			lnul[d] = gnul[d] = 0;
			continue;
		}
		if (*p == '+')
			f = 2;
		else if (*p == '{' && (isdigit((unsigned char)p[1]) ||
		    (p[1] == ',' && isdigit((unsigned char)p[2]))))
		{	/* {n}, {n,m}: max(n, m) copies; {n,}: n + 1; glibc reads {,m}
			** as {0,m}: strtoul finds no digits, f = 0 */
			f = m = strtoul(p + 1, &e, 10);
			if (*e == ',' && isdigit((unsigned char)e[1]))
				m = strtoul(e + 1, &e, 10);
			else if (*e == ',')
			{
				m = f + 1;
				e++;
			}
			/* the loop's p++ steps over the '}', never another */
			p = *e == '}' ? e : e - 1;
			z = !f;	/* {0,m}: the atom can match empty after it */
			f = m > f ? m : f ? f : 1;
			if (f > PK_RECOPIES)
				return 1;
		}
		if (f)	/* the last atom repeated: f - 1 more copies */
		{
			if (f > 1 && lnul[d])
				return 1;
			sum[d] += last[d] * (f - 1);
			last[d] *= f;
		}
		else if (*p == '|')
		{
			gnul[d] |= !nn[d];
			last[d] = nn[d] = 0;
			lnul[d] = 0;
		}
		else if (*p == '*' || *p == '?')
			z = 1;
		else
		{
			if (*p == ')' && d)
			{
				d--;	/* glibc copies an empty () too (#710) */
				last[d] = sum[d + 1] ? sum[d + 1] : 1;
				lnul[d] = gnul[d + 1] || !nn[d + 1];
			}
			else
			{	/* ^ $ \b \< and a back reference can match empty */
				lnul[d] = *p == '^' || *p == '$' || (*p == '\\' &&
				          p[1] && strchr("bB<>`'123456789", p[1]));
				if (*p == '\\' && p[1])
					p++;
				else if (*p == '[')	/* a bracket is one atom */
				{
					p += p[1] == '^';
					p += p[1] == ']';
					while (p[1] && p[1] != ']')
						p++;
					if (!p[1])
						return 0;	/* regcomp rejects it */
					p++;
				}
				last[d] = 1;
			}
			nn[d] += !lnul[d];
			sum[d] += last[d];
		}
		if (z && !lnul[d])
		{
			lnul[d] = 1;
			nn[d] -= nn[d] > 0;
		}
		if (sum[d] > PK_RECOPIES)
			return 1;
	}
	return 0;
}

/* The groups: the config's group lines, else sidekick_pattern (default
** "-qa"; empty: none) as one named Sidekicks; each pattern compiled,
** one pk_rebig finds too big kept as text; an empty one is manual-only. */
static void
pk_groups(struct pkgrps *gs)
{
	struct pkgrp *g;
	int k;

	memset(gs, 0, sizeof *gs);
	config_each("group", pk_group, gs);
	if (!gs->n)
	{
		snprintf(gs->g->name, sizeof gs->g->name, "Sidekicks");
		snprintf(gs->g->pat, sizeof gs->g->pat, "-qa");
		(void)dch_config_get("sidekick_pattern", gs->g->pat,
		                     sizeof gs->g->pat);
		gs->n = gs->g->pat[0] != '\0';
	}
	config_each("group_color", pk_group_color, gs);
	for (k = 0; k < gs->n; k++)
	{
		g = &gs->g[k];
		if (!*g->pat)
			continue;	/* mode 0: manual only, nothing compiled */
		g->mode = !pk_rebig(g->pat) && regcomp(&g->re, g->pat,
		          REG_EXTENDED | REG_ICASE | REG_NOSUB) == 0 ? 1 : 2;
		/* a regex every name matches splits nothing: text, as an
		** invalid one is */
		if (g->mode == 1 && regexec(&g->re, "", 0, NULL, 0) == 0)
		{
			regfree(&g->re);
			g->mode = 2;
		}
	}
}

/* Does s match group g's pattern? */
static int
pk_ingroup(const struct pkgrp *g, const char *s)
{
	const char *pat = g->pat;
	size_t n = strlen(pat), k;

	if (!s || !g->mode)
		return 0;
	if (g->mode == 1)
		return regexec(&g->re, s, 0, NULL, 0) == 0;
	for (; *s; s++)
	{
		for (k = 0; k < n && s[k] && tolower((unsigned char)s[k]) ==
		     tolower((unsigned char)pat[k]); k++)
			;
		if (k == n)
			return 1;
	}
	return 0;
}

/* A session's manual group (#714): <canon name>.group beside its record,
** the config group's name --group-set stored, keyed by the name as a pin
** is; the master never touches it, so it outlives stop, revive and
** restart. Into out (sz > 1): 0, or -1 when there is none. */
static int
group_manual_get(const char *name, char *out, size_t sz)
{
	char dir[1024], cb[256], p[1400];
	ssize_t n;
	int fd;

	out[0] = '\0';
	if (dch_history_dir(dir, sizeof dir, sock_dir, 0) < 0)
		return -1;
	snprintf(p, sizeof p, "%s/%s.group", dir,
	         canon_name(name, cb, sizeof cb));
	if ((fd = open(p, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)) < 0)
		return -1;
	n = read(fd, out, sz - 1);
	close(fd);
	out[n > 0 ? n : 0] = '\0';
	chomp(out);
	return out[0] ? 0 : -1;
}

/* Store g as the session's manual group, or drop it (g NULL). 0, or -1
** with errno. */
static int
group_manual_put(const char *name, const char *g)
{
	char dir[1024], cb[256], p[1400], t[1500];
	int fd, ok;

	if (dch_history_dir(dir, sizeof dir, sock_dir, 1) < 0)
		return -1;
	snprintf(p, sizeof p, "%s/%s.group", dir,
	         canon_name(name, cb, sizeof cb));
	if (!g)
		return unlink(p) < 0 && errno != ENOENT ? -1 : 0;
	/* .tmp: what a cold start's prune drops when this dies mid-write */
	snprintf(t, sizeof t, "%s.tmp", p);
	if ((fd = open(t, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW |
	               O_CLOEXEC, 0600)) < 0)
		return -1;
	ok = dprintf(fd, "%s\n", g) > 0;
	ok = close(fd) == 0 && ok;
	if (!ok || rename(t, p) < 0)
	{
		int e = errno;

		unlink(t);
		errno = e;
		return -1;
	}
	return 0;
}

/* The config group named g, ignoring case: its index, or -1. */
static int
pk_group_named(const struct pkgrps *gs, const char *g)
{
	int k;

	for (k = 0; k < gs->n; k++)
		if (strcasecmp(gs->g[k].name, g) == 0)
			return k;
	return -1;
}

/* #723: the config group named g, ignoring case, into out as the config
** spells it: 0, or -1 for none. --spawn --group's and dch serve's lookup. */
int
dch_group_lookup(const char *g, char *out, size_t cap)
{
	struct pkgrps gs;
	int k;

	pk_groups(&gs);
	for (k = 0; k < gs.n; k++)
		if (gs.g[k].mode == 1)
			regfree(&gs.g[k].re);
	if ((k = pk_group_named(&gs, g)) < 0)
		return -1;
	snprintf(out, cap, "%s", gs.g[k].name);
	return 0;
}

/* A session's effective group (#714): its manual one while that is still
** a config group, else the first whose pattern matches its name, alias or
** harness title (a "-qa" is often only Claude's name for the session, the
** one the row shows, #086); gs->n for none. man: the stored value, or "". */
static int
pk_group_of(const struct pkgrps *gs, const char *name, const char *alias,
            const char *harness, char *man, size_t mansz)
{
	int g;

	if (group_manual_get(name, man, mansz) == 0 &&
	    (g = pk_group_named(gs, man)) >= 0)
		return g;
	for (g = 0; g < gs->n && !pk_ingroup(&gs->g[g], name) &&
	     !pk_ingroup(&gs->g[g], alias) && !pk_ingroup(&gs->g[g], harness);
	     g++)
		;
	return g;
}

/* The session named `name` on Sessions or a group's tab, this host's; NULL
** when none runs. Their rows are named as the sockets are: canon_name's. */
static const struct pkrow *
pk_running(const struct pk *p, const char *name)
{
	char cb[256];
	const char *f = canon_name(name, cb, sizeof cb);
	int t, k;

	for (t = 0; t < PK_HIST; t++)
		for (k = 0; k < p->n[t]; k++)
			if (!p->r[t][k].remote && !strcmp(p->r[t][k].name, f))
				return &p->r[t][k];
	return NULL;
}

static int xr_live_claude(const struct cmd_info *ci, struct crec *c);

/* The live background shells of a session's Claude, as --ls-json's "shells"
** lists them; 0 with no Claude. */
static int
pk_shells(const char *name)
{
	struct cmd_info ci;
	struct crec c;
	char sp[1100], tp[2000];
	int n = 0;

	session_sock_path(name, sp, sizeof sp);
	if (cmd_query_f(sp, &ci, DCH_CMD_F_STAT) != 0)
		return 0;
	if (xr_live_claude(&ci, &c))
		n = put_shells(c.pid, c.sid, claude_transcript(&c, tp, sizeof tp)
		               ? NULL : tp, 0, NULL, NULL);
	cmd_info_free(&ci);
	return n;
}

/* 1 when pid is still the process first read at start time t: a zombie
** (dead, not yet reaped by its parent) is gone. */
static int
ss_alive(long pid, time_t t)
{
	if (proc_started(pid) != t)
		return 0;
#ifdef __APPLE__
	{
		struct kinfo_proc kp;
		size_t len = sizeof kp;
		int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PID, (int)pid };

		return sysctl(mib, 4, &kp, &len, NULL, 0) == 0 && len &&
		       kp.kp_proc.p_stat != SZOMB;
	}
#else
	{
		char p[64], b[512], *rp;
		FILE *f;

		snprintf(p, sizeof p, "/proc/%ld/stat", pid);
		if (!(f = fopen(p, "r")))
			return 0;
		rp = fgets(b, sizeof b, f) ? strrchr(b, ')') : NULL;
		fclose(f);
		return rp && rp[1] == ' ' && rp[2] != 'Z';
	}
#endif
}

/* `--stop-shell <session> <id> [--json]` (#711): SIGTERM the tree of the
** shell or monitor (#725) --ls-json lists as <id> (the shell and every descendant, taken
** before any signal), then SIGKILL what of it is left after 2 s. Each pid
** is signalled only while its start time is the one first read (pid
** reuse); the Claude and the session's program never. Local only. */
static int
stop_shell_main(int argc, char **argv)
{
	static struct shl sh[64];
	struct cmd_info ci;
	struct crec c;
	char sp[1100], tp[2000];
	long tree[PROC_TREE_MAX];
	time_t ts[PROC_TREE_MAX];
	const char *a[2] = {NULL, NULL}, *why = NULL;
	long pg = 0;
	int json = 0, na = 0, ns, n = 0, i, k, w, live = 0, sig;

	for (i = 0; i < argc; i++)
		if (strcmp(argv[i], "--json") == 0)
			json = 1;
		else if (argv[i][0] == '-' || !argv[i][0] || na >= 2)
			na = 3;
		else
			a[na++] = argv[i];
	if (na != 2)
	{
		fprintf(stderr, "dch: usage: dch --stop-shell <session> <id> "
		        "[--json]\n");
		return 2;
	}
	if (name_is_remote(a[0]))
	{
		fprintf(stderr, "dch: --stop-shell is local only\n");
		return 2;
	}
	session_sock_path(a[0], sp, sizeof sp);
	if ((k = cmd_query(sp, &ci)) != 0)
		why = k == DCH_ST_UNSUP ? "old_master" : "no_session";
	else
	{
		if (!xr_live_claude(&ci, &c))
			why = "not_claude";
		else
		{
			/* a monitor by its id too (#725); one with a null id never */
			ns = claude_shells(c.pid, c.sid, claude_transcript(&c, tp,
			                   sizeof tp) ? NULL : tp, sh, 0);
			for (i = 0; i < ns && strcmp(sh[i].id, a[1]); i++)
				;
			if (i == ns)
				why = "no_shell";
			else
			{
				n = proc_tree(sh[i].pid, tree, PROC_TREE_MAX);
				for (k = 0; k < n; k++)
					ts[k] = tree[k] == c.pid || tree[k] == ci.pid ||
					        tree[k] == (long)getpid()
					        ? -1 : proc_started(tree[k]);
				pg = sh[i].pgid == sh[i].pid ? sh[i].pgid : 0;
				if (n < 1 || ts[0] != sh[i].t)
					why = "changed", n = 0;
			}
		}
		cmd_info_free(&ci);
	}
	/* SIGTERM, up to 2 s for the tree to go, then SIGKILL the rest */
	for (w = 0; n && w <= 40; w++)
	{
		sig = w == 0 ? SIGTERM : w == 40 ? SIGKILL : 0;
		for (k = live = 0; k < n; k++)
			if (ts[k] >= 0 && ss_alive(tree[k], ts[k]))
			{
				live = 1;
				if (sig)
					(void)kill((pid_t)tree[k], sig);
			}
		/* the shell leads its group: what it started since the walk is
		** in it. Not the Claude's, the program's or our own group. */
		if (sig && live && pg > 1 && pg != getpgid((pid_t)c.pid) &&
		    pg != getpgid((pid_t)ci.pid) && pg != getpgrp())
			(void)kill((pid_t)-pg, sig);
		if (!live)
			break;
		if (w < 40)
			usleep(50000);
	}
	/* SIGKILL is not instant: up to 1 s for the collected pids to go */
	for (w = 0; n && !why && w < 20; w++)
	{
		for (k = live = 0; k < n; k++)
			live |= ts[k] >= 0 && ss_alive(tree[k], ts[k]);
		if (!live)
			break;
		usleep(50000);
	}
	if (n && !why && live)
		why = "survived";
	if (json)
	{
		fputs("{\"name\":", stdout);
		put_json_str(a[0]);
		fputs(",\"id\":", stdout);
		put_json_str(a[1]);
		printf(",\"result\":\"%s\",\"reason\":\"%s\"}\n",
		       why ? "failed" : "ok", why ? why : "");
	}
	else if (why)
		printf("%s: failed — %s\n", a[0], why);
	else
		printf("%s: stopped %s\n", a[0], a[1]);
	return why != NULL;
}

/* Every tab's rows afresh: the live sessions as --ls-json reads them, the
** ended records as --history does. */
void
pk_load(struct pk *p)
{
	struct slist sl = {0};
	struct hrec *h;
	char sel[PK_TABS][600];
	const char *home = getenv("HOME");
	size_t hl = home ? strlen(home) : 0;
	struct pkgrps gs;
	struct dch_rrow *rr = NULL;
	struct dch_rrec *rh = NULL;
	int k, j, t, g, nh, pin, nr, nrh, base = 0, cnt = 0, ok;

	pk_selnames(p, sel);
	*sub_readp = 0;	/* shell_owner's budget is per reload, not per picker */
	for (t = 0; t < PK_TABS; t++)
	{
		free(p->r[t]);
		p->r[t] = NULL;
		p->n[t] = 0;
	}
	pk_groups(&gs);
	for (g = 0; g < PK_GMAX; g++)
		snprintf(p->gname[g], sizeof p->gname[g], "%s",
		         g < gs.n ? gs.g[g].name : "");
	for (g = 0; g < PK_GMAX; g++)
		snprintf(p->gcol[g], sizeof p->gcol[g], "%s",
		         g < gs.n ? gs.g[g].col : "");
	list_sessions(&sl);
	load_aliases(&sl);
	load_harness_names(&sl);
	load_codex_names(&sl);
	dch_remote_hist_tab(!p->settings && p->tab == PK_HIST);
	nr = pk_remote ? dch_remote_rows(&rr, 0) : 0;
	ok = (p->r[0] = calloc((size_t)(sl.n + nr) + 1, sizeof **p->r)) != NULL;
	for (g = 0; g < gs.n; g++)
		ok &= (p->r[g + 1] = calloc((size_t)sl.n + 1, sizeof **p->r))
		      != NULL;
	for (k = 0; ok && k < sl.n; k++)
	{
		struct pkrow *w;
		const char *meta;
		long mep;
		char man[64];
		struct dch_block b;

		g = pk_group_of(&gs, sl.v[k], sl.alias[k], sl.harness[k], man,
		                sizeof man);
		t = g < gs.n ? g + 1 : 0;
		w = &p->r[t][p->n[t]++];
		snprintf(w->name, sizeof w->name, "%s", sl.v[k]);
		snprintf(w->title, sizeof w->title, "%s", slist_label(&sl, k));
		scr_dead = 0;
		snprintf(w->state, sizeof w->state, "%s", session_state(sl.v[k]));
		w->when = activity_epoch(sl.v[k]);
		w->agents = session_block(sl.v[k], &b) ? 0
		            : detect_agents(sl.v[k]);
		/* a master that left the screen query unanswered would hold
		** the STAT query for its full timeout too (#556) */
		w->shells = scr_dead ? 0 : pk_shells(sl.v[k]);
		if ((meta = session_meta(sl.v[k], &mep)))
			(void)dch_meta_prs(meta, w->prs, sizeof w->prs, &w->merged);
	}
	for (g = 0; g < gs.n; g++)
		if (gs.g[g].mode == 1)
			regfree(&gs.g[g].re);
	slist_free(&sl);
	/* the other hosts' sessions, by their host:name, as they last
	** answered (remote.c re-probes them behind the picker) */
	for (k = 0; p->r[0] && k < nr; k++)
		pk_rrow(&p->r[0][p->n[0]++], &rr[k]);
	dch_remote_rfree(rr, nr);

	nh = history_load(&h);
	nrh = pk_remote ? dch_remote_history(&rh, 0) : 0;
	p->r[PK_HIST] = calloc((size_t)(nh + nrh) + 1, sizeof **p->r);
	p->interrupted = 0;
	for (k = 0; k < nh; k++)
		p->interrupted += rv_all_takes(&h[k]);
	/* one row per name (#144): its newest record, pinned when any of
	** the name's is, live when any of the name's is; h is newest first */
	for (k = 0; p->r[PK_HIST] && k < nh; k++)
	{
		struct pkrow *w;

		for (j = 0; j < p->n[PK_HIST] && strcmp(p->r[PK_HIST][j].sname,
		     h[k].name); j++)
			;
		if (j < p->n[PK_HIST])
		{
			p->r[PK_HIST][j].pinned |= h[k].pinned;
			p->r[PK_HIST][j].live |= h[k].live;
			continue;
		}
		w = &p->r[PK_HIST][p->n[PK_HIST]++];
		snprintf(w->name, sizeof w->name, "%s", h[k].file);
		snprintf(w->sname, sizeof w->sname, "%s", h[k].name);
		/* alias, else the agent's session name, else the dch
		 * name: slist_label's order, and Prosper's (#097) */
		snprintf(w->title, sizeof w->title, "%s", h[k].alias[0]
		         ? h[k].alias : h[k].aname[0] ? h[k].aname
		         : h[k].name);
		snprintf(w->state, sizeof w->state, "%s", h[k].end);
		if (hl && strncmp(h[k].cwd, home, hl) == 0 &&
		    (h[k].cwd[hl] == '/' || !h[k].cwd[hl]))
			snprintf(w->cwd, sizeof w->cwd, "~%s", h[k].cwd + hl);
		else
			snprintf(w->cwd, sizeof w->cwd, "%s", h[k].cwd);
		w->when = hrec_when(&h[k]);
		w->pinned = h[k].pinned;
		w->live = h[k].live;
	}
	/* a name decides (#254): one with a session running (its row on
	** Sessions or a group's tab, or a live record) says "running" and when
	** that session last had output; shown only when pinned, else it is
	** that session's tab's */
	for (k = pin = 0; k < p->n[PK_HIST]; k++)
	{
		struct pkrow *w = &p->r[PK_HIST][k];
		const struct pkrow *s = pk_running(p, w->sname);

		if (s || w->live)
		{
			w->live = 1;
			snprintf(w->state, sizeof w->state, "running");
			w->when = s ? s->when : w->when;
		}
		pin += w->pinned;
	}
	/* every pinned name, then the newest of the rest while the total is
	** under the cap */
	for (k = j = 0; k < p->n[PK_HIST]; k++)
		if (p->r[PK_HIST][k].pinned ||
		    (!p->r[PK_HIST][k].live && pin < PK_HIST_MAX))
		{
			pin += !p->r[PK_HIST][k].pinned;
			p->r[PK_HIST][j++] = p->r[PK_HIST][k];
		}
	p->n[PK_HIST] = j;
	hrec_free(h, nh);
	/* the other hosts' (#115), as their host last answered: per host the
	** first PK_HIST_MAX names, each its newest record (the host's order),
	** never pinned here; host:file the row, host:name its name */
	for (k = 0; p->r[PK_HIST] && k < nrh; k++)
	{
		const struct dch_rrec *x = &rh[k];
		char e[sizeof p->r[PK_HIST]->title - DCH_RHOST_MAX];
		struct pkrow *w = &p->r[PK_HIST][p->n[PK_HIST]];

		if (!k || strcmp(x->host, rh[k - 1].host))
		{
			base = p->n[PK_HIST];
			cnt = 0;
		}
		memset(w, 0, sizeof *w);	/* a slot the cap left over */
		snprintf(w->sname, sizeof w->sname, "%s:%s", x->host, x->name);
		for (j = base; j < p->n[PK_HIST] &&
		     strcmp(p->r[PK_HIST][j].sname, w->sname); j++)
			;
		if (j < p->n[PK_HIST] || cnt >= PK_HIST_MAX)
			continue;
		cnt++;
		p->n[PK_HIST]++;
		snprintf(w->name, sizeof w->name, "%s:%s", x->host, x->file);
		dch_remote_esc(e, sizeof e, x->alias[0] ? x->alias : x->aname[0]
		               ? x->aname : x->name);
		snprintf(w->title, sizeof w->title, "%s:%s", x->host, e);
		dch_remote_esc(w->state, sizeof w->state, x->end[0] ? x->end
		               : "vanished");
		dch_remote_esc(w->cwd, sizeof w->cwd, x->cwd);
		w->when = x->when;
		w->remote = x->stale ? 2 : 1;
	}
	dch_remote_hfree(rh, nrh);
	pk_sort(p, sel);
}

/* The session the picker opened ended (#133): the next picker opens on
** History, on the record that end wrote: this name's, ended at `since` or
** later (an older one of the name ended before the attach), the newest.
** The master writes it as it exits, so it is waited for, up to 2s; none
** by then: History as it is, or the session's own row when it still
** answers (the master dropped the client, it did not end). */
static void
pk_ended(const char *name, long since)
{
	char f[sizeof ((struct hrec *)0)->file] = "";
	struct hrec *h;
	long best = 0;
	int k, n, tries;

	for (tries = 0; !f[0] && tries < 40; tries++)
	{
		if (tries)
			usleep(50 * 1000);
		n = history_load(&h);
		for (k = 0; k < n; k++)
			if (!h[k].live && h[k].ended >= since &&
			    h[k].ended > best && !strcmp(h[k].name, name))
			{
				best = h[k].ended;
				snprintf(f, sizeof f, "%s", h[k].file);
			}
		hrec_free(h, n);
	}
	if (!f[0] && name_live(name))
		pk_focus(name);
	else
		pk_focus_history(f);
}

/* ---- actions ---- */

/* An action: the dch words after argv[0] (NULL-terminated), what the
** status line says while it runs, the row it is about. */
/* One more word on a's argv: 0, or -1 when it does not fit. */
static int
pk_arg(struct pkact *a, const char *w)
{
	size_t off = 0, l = strlen(w) + 1;
	int n = 1;

	while (a->argv[n])
		n++;
	if (n > 1)
		off = (size_t)(a->argv[n - 1] - a->buf) + strlen(a->argv[n - 1]) + 1;
	if (n >= 11 || off + l > sizeof a->buf)
		return -1;
	memcpy(a->buf + off, w, l);
	a->argv[n] = a->buf + off;
	a->argv[n + 1] = NULL;
	return 0;
}

static void
pk_act(struct pkact *a, int tab, const char *target, const char *doing, ...)
{
	va_list ap;
	const char *w;

	memset(a, 0, sizeof *a);
	a->tab = tab;
	snprintf(a->target, sizeof a->target, "%s", target);
	snprintf(a->doing, sizeof a->doing, "%s", doing);
	a->argv[0] = dch_exe;
	va_start(ap, doing);
	while ((w = va_arg(ap, const char *)) && pk_arg(a, w) == 0)
		;
	va_end(ap);
}

static void
pk_start(struct pk *p, struct pkact *a)
{
	FILE *f;
	pid_t pid;
	int t;

	/* gone since it was asked about: say so, run nothing; a live one may
	** be on Sessions or another group's tab by now */
	for (t = 0; a->target[0] && t < PK_HIST && (a->tab == PK_HIST ||
	     pk_find(p, t, a->target) < 0); t++)
		;
	if (a->target[0] && t == PK_HIST && pk_find(p, a->tab, a->target) < 0)
	{
		snprintf(p->status, sizeof p->status, "%s: no longer there",
		         a->target);
		return;
	}
	if (!(f = tmpfile()) || (pid = fork()) < 0)
	{
		snprintf(p->status, sizeof p->status, "%s: %s", a->doing,
		         strerror(errno));
		if (f)
			fclose(f);
		return;
	}
	if (pid == 0)
	{
		int nul = open("/dev/null", O_RDWR);

		if (nul >= 0)
			dup2(nul, 0);
		dup2(fileno(f), 1);
		dup2(fileno(f), 2);
		execvp(a->argv[0], a->argv);
		dprintf(2, "cannot run %s: %s\n", a->argv[0], strerror(errno));
		_exit(127);
	}
	p->run = *a;	/* its argv points into a; only exec needed it */
	p->pid = pid;
	p->out = f;
	p->status[0] = '\0';
}

/* The running action ended? Its last line is the result; --revive's, from
** its --json line, reads "Resumed as <name>". */
void
pk_reap(struct pk *p)
{
	char buf[8192], res[32] = "", as[600] = "", det[700] = "", *line, *next;
	const char *last = NULL;
	struct stat sb;
	off_t off = 0;
	ssize_t n;
	int st;

	if (p->pid <= 0 || waitpid(p->pid, &st, WNOHANG) != p->pid)
		return;
	p->pid = -1;
	if (fstat(fileno(p->out), &sb) == 0 &&
	    sb.st_size > (off_t)sizeof buf - 1)
		off = sb.st_size - (off_t)(sizeof buf - 1);
	n = pread(fileno(p->out), buf, sizeof buf - 1, off);
	fclose(p->out);
	p->out = NULL;
	buf[n > 0 ? n : 0] = '\0';
	for (line = buf; line; line = next)
	{
		if ((next = strchr(line, '\n')))
			*next++ = '\0';
		chomp(line);
		if (!*line)
			continue;
		last = line;
		if (p->run.revive && *line == '{' &&
		    dch_json_string(line, "result", res, sizeof res) == 0)
		{
			(void)dch_json_string(line, "as", as, sizeof as);
			(void)dch_json_string(line, "detail", det, sizeof det);
		}
	}
	if (res[0] && strcmp(res, "ok") == 0)
		snprintf(p->status, sizeof p->status, "Resumed as %s%s%s%s",
		         p->run.host, p->run.host[0] ? ":" : "", as,
		         p->run.nomsg ? " without the message" : "");
	else if (res[0])
		snprintf(p->status, sizeof p->status, "%s: %s", p->run.target,
		         det[0] ? det : res);
	else if (last)
		snprintf(p->status, sizeof p->status, "%.*s",
		         (int)sizeof p->status - 1, last);	/* display: cut ok */
	else
		snprintf(p->status, sizeof p->status, "%s: %s", p->run.doing,
		         WIFEXITED(st) && WEXITSTATUS(st) == 0 ? "done"
		         : "failed");
	/* o, Shift+Enter (#132): the session this revive made, by the name
	** it answered, attached by pk_run; gone already, the line stays */
	if (p->run.host[0])
	{
		/* on another host (#115): what it said, escaped; attached as
		** host:name, the way Enter on a Sessions row of it is */
		char e[sizeof p->status];

		dch_remote_esc(e, sizeof e, p->status);
		memcpy(p->status, e, sizeof e);
		if (res[0] && !strcmp(res, "ok") && p->run.go && as[0])
		{
			snprintf(p->go, sizeof p->go, "%s:%s", p->run.host, as);
			attach_route = 1;	/* a local host:name too (#248) */
		}
	}
	else if (res[0] && !strcmp(res, "ok") && p->run.go && as[0] &&
	         name_live(as))
		snprintf(p->go, sizeof p->go, "%s", as);
	p->loaded = 0;
}

static DCH_PRINTF(2, 3) void
pk_ask(struct pk *p, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(p->status, sizeof p->status, fmt, ap);
	va_end(ap);
	p->asking = 1;
}

/* Rename: one cooked line on the status row, then raw again. */
static void
pk_rename(struct pk *p, int fd, const struct pkrow *w)
{
	char q[700], in[600], pos[32], *c;
	int rc;

	snprintf(pos, sizeof pos, "\033[%d;1H", p->status_row);
	tw(fd, pos);
	snprintf(q, sizeof q, "new name for %s (empty clears): ", w->title);
	if (prompt_line(fd, q, in, sizeof in) == 0)
	{
		for (c = in; *c; c++)
			if ((unsigned char)*c < 0x20 || *c == 0x7f)
				*c = ' ';
		if ((rc = write_alias(w->name, in)) == -2)
			snprintf(p->status, sizeof p->status, "%s: name looks like "
			         "a session_id", w->name);
		else if (rc < 0)
			snprintf(p->status, sizeof p->status, "%s: rename failed",
			         w->name);
		else
			snprintf(p->status, sizeof p->status, in[0]
			         ? "%s renamed" : "%s: alias cleared", w->name);
	}
	picker_raw_on(fd);
	pk_pn = 0;	/* the prompt drew over the frame: all of it again */
	p->loaded = 0;
}

/* Write config key k (s NULL: back to its default) and apply it at once:
** the sort, and a reload for the group split. */
static void
pk_cfset(struct pk *p, int k, const char *s)
{
	const char *key = config_keys[k].key;

	if (config_set(k, s) < 0)
		snprintf(p->status, sizeof p->status, "%s: %s", key,
		         errno != EINVAL ? strerror(errno) : config_takes(k)
		         ? config_takes(k) : "one line, at most 900 bytes");
	else if (s)
		snprintf(p->status, sizeof p->status, "%s = %s", key, s);
	else
		snprintf(p->status, sizeof p->status, "%s: default", key);
	p->byname = pk_cfbyname();
	p->loaded = 0;
}

/* The settings view's keys (#082), driven by config_keys: Enter toggles a
** bool (auto_allow on asks first), cycles a choice, or prompts for a line;
** u goes back to the default. 0: go on; -1: quit. */
static int
pk_cfdo(struct pk *p, int fd, int c)
{
	int k = p->cfsel, set;
	const char *ch = config_keys[k].choices, *sv, *m;
	char v[1024], nv[1024], q[1100], pos[32];

	switch (c)
	{
	case 3: case 4:
		return -1;
	case 'q': case ',': case PK_ESC:
		p->settings = 0;
		return 0;
	case 'j': case PK_DOWN:
		p->cfsel += p->cfsel < (int)NCONF - 1;
		return 0;
	case 'k': case PK_UP:
		p->cfsel -= p->cfsel > 0;
		return 0;
	case 'g': case PK_HOME:
		p->cfsel = 0;
		return 0;
	case 'G': case PK_END:
		p->cfsel = (int)NCONF - 1;
		return 0;
	case 'u':
		pk_cfset(p, k, NULL);
		return 0;
	case '\r': case '\n':
		break;
	default:
		return 0;
	}
	sv = config_show(k, v, sizeof v, &set);
	if (config_keys[k].is_bool && !strcmp(sv, "true"))
		pk_cfset(p, k, "false");
	else if (config_keys[k].is_bool && !strcmp(config_keys[k].key,
	                                           "auto_allow"))
	{
		p->askcfg = k + 1;
		pk_ask(p, "Turn auto_allow on? The master answers Claude Code's "
		       "plain permission prompts with Yes.");
	}
	else if (config_keys[k].is_bool)
		pk_cfset(p, k, "true");
	else if (ch)
	{
		/* the next choice, round to the first */
		m = config_choice(ch, sv);
		m = m && m[strcspn(m, "|")] ? m + strcspn(m, "|") + 1 : ch;
		snprintf(nv, sizeof nv, "%.*s", (int)strcspn(m, "|"), m);
		pk_cfset(p, k, nv);
	}
	else
	{
		/* one cooked line on the status row, as rename */
		snprintf(pos, sizeof pos, "\033[%d;1H", p->status_row);
		tw(fd, pos);
		snprintf(q, sizeof q, "new %s (^D keeps it): ",
		         config_keys[k].key);
		if (prompt_line(fd, q, nv, sizeof nv) == 0)
			pk_cfset(p, k, nv);
		picker_raw_on(fd);
		pk_pn = 0;
	}
	return 0;
}

/* The first free <name>-2, -3, ... when name is live; "" when it is not. */
static void
pk_free_name(const struct pk *p, const char *name, char *as, size_t asz)
{
	int k, j;

	as[0] = '\0';
	if (!name_live(name))
		return;
	for (k = 2; k < 1000; k++)
	{
		snprintf(as, asz, "%s-%d", name, k);
		for (j = 0; j < p->n[PK_HIST] &&
		     strcmp(p->r[PK_HIST][j].sname, as); j++)
			;
		if (j == p->n[PK_HIST] && !name_live(as))
			return;
	}
}

/* What p and d act on: a History row is its name's (#144), so every record
** of the name; f, the shown record's file, when the name would read as a
** record file. */
static const char *
pk_recs(const struct pkrow *w, const char *f)
{
	size_t n = strlen(w->sname);

	return n && !(n > 5 && !strcmp(w->sname + n - 5, ".json"))
	       ? w->sname : f;
}

/* Enter, m or o on another host's History row (#115): --revive of its
** record there, by --host (a host only discovery knows has no host:name
** route) and the picker's --hosts. No --as: a live name there is that
** host's dch to refuse, and its line is the status. */
static void
pk_rrevive(struct pk *p, const struct pkrow *w, int c)
{
	const char *f = strchr(w->name, ':'), *hl = dch_remote_hosts();
	char d[800], rf[620];
	struct pkact *a = &p->ask;

	if (!f)
		return;
	snprintf(rf, sizeof rf, "%s.json", f + 1);
	snprintf(d, sizeof d, "resuming %s", w->title);
	pk_act(a, PK_HIST, w->name, d, "--revive", rf, "--json", NULL);
	snprintf(a->host, sizeof a->host, "%.*s", (int)(f - w->name), w->name);
	if (pk_arg(a, "--host") < 0 || pk_arg(a, a->host) < 0 ||
	    (hl && (pk_arg(a, "--hosts") < 0 || pk_arg(a, hl) < 0)) ||
	    (c == 'm' && pk_arg(a, "--no-message") < 0))
	{
		snprintf(p->status, sizeof p->status, "%s: too long for the "
		         "picker; dch --revive on the command line", w->title);
		return;
	}
	a->revive = 1;
	a->nomsg = c == 'm';
	a->go = c == 'o';
	pk_start(p, a);
}

static int pk_xray(struct pk *p, int fd, const char *name, int record,
                   int remote,
                   char *out, size_t outsz);

/* One key. 1: out holds the session to attach; -1: quit; 0: go on. */
int
pk_do(struct pk *p, int fd, int c, char *out, size_t outsz)
{
	int t = p->tab, *sel = &p->sel[t], k, hist = t == PK_HIST;
	const struct pkrow *w = *sel < p->n[t] ? &p->r[t][*sel] : NULL;
	char d[800], f[620], as[600];
	const char *nm;

	attach_route = 0;	/* a revive's, its name cut by pk_run (#248) */
	if (p->asking)
	{
		p->asking = 0;
		if (c != 'y' && c != 'Y')
			snprintf(p->status, sizeof p->status, "cancelled");
		else if (p->askcfg)
			pk_cfset(p, p->askcfg - 1, "true");
		else
			pk_start(p, &p->ask);
		p->askcfg = 0;
		return 0;
	}
	if (p->settings)
		return pk_cfdo(p, fd, c);
	if ((k = pk_nav(p, c)))
		return k < 0 ? -1 : 0;
	/* Shift+Enter: Enter; in History, o, only where the pick is attached:
	** -k and -d would kill or detach what it revived */
	if (c == PK_SENTER)
		c = hist ? 'o' : '\r';
	if (c == 'o' && hist && !p->opens)
	{
		snprintf(p->status, sizeof p->status, "o opens a session: from "
		         "dch -l or the switch");
		return 0;
	}
	switch (c)
	{
	case ',':
		p->settings = 1;
		p->status[0] = '\0';
		return 0;
	case 's':
		if (!hist)
		{
			char names[PK_TABS][600];

			pk_selnames(p, names);
			p->byname = !p->byname;
			pk_sort(p, names);
			if (config_set(config_key("picker_sort"), p->byname
			               ? "name" : "activity") < 0)
				snprintf(p->status, sizeof p->status, "sort: not "
				         "saved (%s)", strerror(errno));
		}
		return 0;
	}
	if (c != '\r' && c != '\n' && c != 'r' && c > 0 && c < 256 &&
	    strchr("RSXabBmIpdo", c) && p->pid > 0)
	{
		snprintf(p->status, sizeof p->status, "busy, one at a time");
		return 0;
	}
	if (!hist && (c == 'b' || c == 'B'))
	{
		pk_act(&p->ask, t, "", c == 'b' ? "restarting stale agents"
		       : "restarting all agents", "--restart", "--all",
		       "--include-agents", c == 'B' ? "-f" : NULL, NULL);
		pk_ask(p, c == 'b' ? "Restart stale agents? Each pauses for up "
		       "to minutes.%s" : "Restart all agents (force)? Each "
		       "pauses for up to minutes.%s", "");
		return 0;
	}
	if (hist && c == 'I')
	{
		if (!p->interrupted)
			snprintf(p->status, sizeof p->status, "nothing "
			         "interrupted to resume");
		else
		{
			snprintf(d, sizeof d, "%d", p->interrupted);
			pk_act(&p->ask, PK_HIST, "", "resuming interrupted",
			       "--revive", "--all", NULL);
			pk_ask(p, "Resume interrupted (%s)?", d);
		}
		return 0;
	}
	if (!w || (c > 0 && c < 256 && !strchr("\r\nrRSxXapmdo", c)))
		return 0;
	/* dch would read a name that starts with '-' as a flag: Enter, X, p
	** and d pass it after `--` or need no flag; no such name is made or
	** resumed (#162) */
	if (w->name[0] == '-' && !(hist ? c == 'p' || c == 'd' : c == 'X' ||
	                           c == '\r' || c == '\n'))
	{
		if (hist)
			snprintf(p->status, sizeof p->status, "%s: a name "
			         "starting with '-' can't be resumed; p pins, d "
			         "removes", w->name);
		else
			snprintf(p->status, sizeof p->status, "%s: a name "
			         "starting with '-'; Enter %s", w->name, p->opens
			         ? "attaches, X kills" : *pk_header == 'k' ?
			         "kills, X asks first" : "detaches, X kills");
		return 0;
	}
	if (c == 'x')
	{
		/* the X-ray view (#175): a live session by name, a History row
		** by its record, a running one's (#254) by the session; a remote
		** one's on its host (#188) */
		return pk_xray(p, fd, hist && w->live ? w->sname : w->name,
		               hist && !w->live, w->remote, out, outsz);
	}
	/* ponytail: a remote row only attaches; kill, rename, restart and
	** the rest need ops-gated frames and the same confirmation (#087).
	** A remote History row (#115) only resumes, there: Enter, m, o. */
	if (w->remote)
	{
		if (!hist && (c == '\r' || c == '\n') &&
		    (size_t)snprintf(out, outsz, "%s", w->name) < outsz)
		{
			attach_route = 1;	/* a local host:name too (#210) */
			return 1;
		}
		if (hist && (c == '\r' || c == '\n' || c == 'm' || c == 'o'))
			pk_rrevive(p, w, c);
		else
			snprintf(p->status, sizeof p->status, hist ? "%s: on "
			         "another host; Enter resumes it there, p and d "
			         "are for this host's" : "%s: a remote session; "
			         "Enter attaches and x opens its X-ray, nothing "
			         "else", w->title);
		return 0;
	}
	/* a running name's History row (#254): Enter and o attach the
	** session, as its Sessions row does; nothing resumes or removes it */
	if (hist && w->live && c > 0 && c < 256 && strchr("\r\nomd", c))
	{
		int go = c != 'm' && c != 'd' && p->opens;

		if (go && !name_live(w->sname))
		{
			snprintf(p->status, sizeof p->status, "%s: no longer "
			         "running", w->title);
			p->loaded = 0;
		}
		else if (go && errno == EAGAIN)	/* stuck: no attach (#269) */
			snprintf(p->status, sizeof p->status, STUCK_MSG,
			         w->title);
		else if (go && (size_t)snprintf(out, outsz, "%s", w->sname) <
		         outsz)
		{
			attach_route = -1;	/* this host's, as the row is */
			return 1;
		}
		else
			snprintf(p->status, sizeof p->status, "%s is running; %s",
			         w->title, c == 'd' ? "d removes it once it has "
			         "ended" : p->opens ? "Enter attaches it" : "attach "
			         "it from dch -l or the switch");
		return 0;
	}
	if (!hist)
		switch (c)
		{
		case '\r': case '\n':
			if (!name_live(w->name))
			{
				snprintf(p->status, sizeof p->status,
				         "%s: no longer there", w->title);
				p->loaded = 0;
				return 0;
			}
			/* stuck: no attach; -k and -d still act (#269) */
			if (p->opens && errno == EAGAIN)
			{
				snprintf(p->status, sizeof p->status, STUCK_MSG,
				         w->title);
				return 0;
			}
			/* a cut name is another session's */
			if ((size_t)snprintf(out, outsz, "%s", w->name) < outsz)
				return 1;
			snprintf(p->status, sizeof p->status, "name too long");
			return 0;
		case 'r':
			pk_rename(p, fd, w);
			return 0;
		case 'R':
			snprintf(d, sizeof d, "restarting %s", w->title);
			pk_act(&p->ask, t, w->name, d, "--restart", w->name,
			       "--include-agents", "-f", NULL);
			pk_ask(p, "Restart the agent in %s?", w->title);
			return 0;
		case 'S':
			snprintf(d, sizeof d, "stopping %s", w->title);
			pk_act(&p->ask, t, w->name, d, "--stop", w->name, NULL);
			pk_ask(p, "Stop %s? Claude Code exits; resume it from "
			       "History.", w->title);
			return 0;
		case 'X':
			snprintf(d, sizeof d, "killing %s", w->title);
			pk_act(&p->ask, t, w->name, d, "-k", "--", w->name, NULL);
			pk_ask(p, "Kill %s?", w->title);
			return 0;
		case 'a':
			if (strcmp(w->state, "blocked") != 0)
			{
				snprintf(p->status, sizeof p->status, "%s is not "
				         "waiting for input", w->title);
				return 0;
			}
			/* "1" only on a plain permission prompt, by the
			** auto-allow rule: on a question form it would pick
			** an answer the user never saw */
			{
				char *raw = malloc(DET_CAP + 1), *id = NULL,
				     *pt = NULL;
				int n = raw && make_sock_path(w->name) == 0 ?
				        fetch_screen(sock_path, raw, DET_CAP,
				                     DET_DEADLINE_MS, 0, 0, NULL) : -1;
				int ok = n > 0 &&
				         (raw[n] = '\0', dch_allow_prompt(raw,
				                                            &id,
				                                            &pt));

				if (ok)
					snprintf(d, sizeof d, "%s", pt);
				free(raw);
				free(id);
				free(pt);
				if (!ok)
				{
					/* -k and -d: their Enter kills or
					** detaches, it answers nothing */
					snprintf(p->status, sizeof p->status,
					         "%s: not a plain Yes/No permission "
					         "prompt; %s", w->title, p->opens ?
					         "attach (Enter) to answer" :
					         "answer it from dch -l");
					return 0;
				}
			}
			pk_ask(p, "Allow %s (presses 1, Yes)?", d);
			snprintf(d, sizeof d, "allowing %s", w->title);
			pk_act(&p->ask, t, w->name, d, "--keys", w->name, "1",
			       NULL);
			return 0;
		}
	if (!hist)
		return 0;
	snprintf(f, sizeof f, "%s.json", w->name);	/* this one record */
	switch (c)
	{
	case '\r': case '\n': case 'm': case 'o':
		pk_free_name(p, w->sname, as, sizeof as);
		nm = c == 'm' ? "--no-message" : NULL;
		snprintf(d, sizeof d, "resuming %s", w->title);
		if (as[0])
			pk_act(&p->ask, PK_HIST, w->name, d, "--revive", f, "--as", as,
			       "--json", nm, NULL);
		else
			pk_act(&p->ask, PK_HIST, w->name, d, "--revive", f, "--json", nm,
			       NULL);
		p->ask.revive = 1;
		p->ask.nomsg = c == 'm';
		p->ask.go = c == 'o';	/* and attach once it is up (#132) */
		pk_start(p, &p->ask);
		return 0;
	case 'p':
		snprintf(d, sizeof d, "%s %s", w->pinned ? "unpinning"
		         : "pinning", w->title);
		pk_act(&p->ask, PK_HIST, w->name, d, w->pinned ? "--unpin" : "--pin",
		       "--", pk_recs(w, f), NULL);
		pk_start(p, &p->ask);
		return 0;
	case 'd':
		if (w->pinned)
		{
			snprintf(p->status, sizeof p->status, "%s is pinned; "
			         "unpin it first", w->title);
			return 0;
		}
		snprintf(d, sizeof d, "removing %s", w->title);
		pk_act(&p->ask, PK_HIST, w->name, d, "--forget", "--", pk_recs(w, f),
		       NULL);
		/* a live session of the name: its record is not History's, and
		** --forget <name> would fail on it; the ended records' files */
		if (pk_recs(w, f) == w->sname && name_live(w->sname))
		{
			struct hrec *h;
			int nh = history_load(&h);

			pk_act(&p->ask, PK_HIST, w->name, d, "--forget", "--", NULL);
			/* shortcut: as many as an action's argv holds (8); the
			** rest stay a row for the next d */
			for (k = 0; k < nh; k++)
				if (!name_live(h[k].file) &&
				    !strcmp(h[k].name, w->sname) &&
				    snprintf(f, sizeof f, "%s.json", h[k].file) <
				    (int)sizeof f && pk_arg(&p->ask, f) < 0)
					break;
			hrec_free(h, nh);
		}
		pk_ask(p, "Remove %s from History?", w->title);
		return 0;
	}
	return 0;
}

/* ---- the X-ray view's host (#175; xview.c) ------------------------- */

static int xray_main(int argc, char **argv);
static int name_routes_remote(const char *n);
/* An X-ray view of a picker row or an attach: 1 remote, -1 local, as the
** row is, not as its name routes (a local name may be host:name; QA 1.57.0
** LOW-R2). The view's children inherit it. 0: by the name. */
static int xv_route;

/* xview.c's engine call: xray_main in a forked child, as `dch --xray <av>
** --json` runs it (av[0] "--read": `dch --read host:name ...` over ctl),
** stdout and stderr into pipes. No exec: the same image,
** so the view and --json share every line of the engine. The child keeps
** no handler of the view's and lets go of the terminal. */
pid_t
xv_spawn(int fd, int ac, char **av, int *out, int *err)
{
	int po[2], pe[2];
	sigset_t s, o;
	pid_t pid;

	if (pipe(po) < 0)
		return -1;
	if (pipe(pe) < 0)
	{
		close(po[0]);
		close(po[1]);
		return -1;
	}
	fflush(stdout);
	fflush(stderr);
	/* blocked over the fork: a SIGTERM from xv_stop before the resets
	** would run picker_sigint here, which restores the view's terminal
	** and xv_kills its siblings (QA 1.58.0 MED-V4); after them, one
	** pending kills the child by its default action. SIGTSTP/SIGCONT are
	** blocked too: the child inherits on_sigtstp (attach.c) for SIGTSTP
	** and xv_on_cont (xview.c) for SIGCONT; with the tty armed they
	** must not run before its resets (#416, #425) */
	sigemptyset(&s);
	sigaddset(&s, SIGINT);
	sigaddset(&s, SIGTERM);
	sigaddset(&s, SIGHUP);
	sigaddset(&s, SIGTSTP);
	sigaddset(&s, SIGCONT);
	sigprocmask(SIG_BLOCK, &s, &o);
	if ((pid = fork()) == 0)
	{
		int rc;

		signal(SIGINT, SIG_DFL);
		signal(SIGTERM, SIG_DFL);
		signal(SIGHUP, SIG_DFL);
		signal(SIGWINCH, SIG_DFL);
		signal(SIGCONT, SIG_DFL);	/* xv_run's (#255) */
		/* the view's on_sigtstp and its armed tty: a query is no
		** tty program, a plain stop has no race to lose (#416) */
		signal(SIGTSTP, SIG_DFL);
		tty_stop_arm(-1, NULL);
		sigprocmask(SIG_SETMASK, &o, NULL);
		picker_tty_fd = -1;
		close(fd);
		if (dup2(po[1], STDOUT_FILENO) < 0 || dup2(pe[1], STDERR_FILENO) < 0)
			_exit(3);
		close(po[0]);
		close(po[1]);
		close(pe[0]);
		close(pe[1]);
		/* a remote screen (#188, #294): ctl --read host:name --ansi,
		** its own connection, as the view's queries */
		xr_pf_main = xr_pf_us();	/* #894: the query's own, not the view's */
		xr_rd_bytes = 0;
		rc = !strcmp(av[0], "--read") ? dch_remote_ctl(NULL, ac, av, NULL)
		     : xray_main(ac, av);
		fflush(stdout);
		_exit(rc);
	}
	sigprocmask(SIG_SETMASK, &o, NULL);
	close(po[1]);
	close(pe[1]);
	if (pid < 0)
	{
		close(po[0]);
		close(pe[0]);
		return -1;
	}
	*out = po[0];
	*err = pe[0];
	return pid;
}

/* n names a remote session (host:name, #188): the view reads its screen
** over ctl. */
int
xv_remote(const char *n)
{
	return name_routes_remote(n);
}

/* A live session's visible screen, plain (Refs' on screen now). sock_path
** is kept: the switch's picker runs inside an attach. */
int
xv_screen(const char *name, char *buf, size_t cap)
{
	char keep[sizeof sock_path];
	int n = -1;

	if (cap < DET_CAP + 1 || !name_ok(name))
		return -1;
	memcpy(keep, sock_path, sizeof keep);
	if (make_sock_path(name) == 0)
		n = fetch_screen(sock_path, buf, DET_CAP, DET_DEADLINE_MS, 0, 0, NULL);
	memcpy(sock_path, keep, sizeof keep);
	if (n >= 0)
		buf[n] = '\0';
	return n;
}

/* The picker's x: the view on its terminal, as it is (raw, alternate
** screen); the picker drawn whole after. The view's o (#194): 1, out
** holds the session to attach, as Enter's; not in the -k and -d pickers. */
static int
pk_xray(struct pk *p, int fd, const char *name, int record, int remote,
        char *out, size_t outsz)
{
	char n[620], err[400];
	int rc;

	if (record)
		snprintf(n, sizeof n, "%s.json", name);
	else
		snprintf(n, sizeof n, "%s", name);
	xv_route = remote ? 1 : -1;
	rc = xv_run(fd, n, err, sizeof err);
	xv_route = 0;
	pk_pn = 0;
	if (rc != 0)
		snprintf(p->status, sizeof p->status, "%s", err);
	else if (xv_go[0] && !p->opens)
		snprintf(p->status, sizeof p->status, "o opens a session: from "
		         "dch -l or the switch");
	else if (xv_go[0] &&
	         (size_t)snprintf(out, outsz, "%s", xv_go) < outsz)
	{
		attach_route = remote ? 1 : -1;	/* the view's own (#210) */
		attach_only = 1;	/* ended since o: refused, never a new one */
		attach_drop_o = 1;	/* a held o's repeats (#331) */
		return 1;
	}
	return 0;
}

/* Input on fd within ms? select, not poll: macOS poll() answers POLLNVAL
** for a tty. -1 when a signal (a resize) cut it short, or after a stop
** (LOW-V24): the shell had the tty, so raw mode again and a full repaint,
** and no read now: on the shell's cooked modes it would wait for an Enter
** where select said readable. shortcut: a SIGCONT that does not end the
** select (macOS, after a SIGSTOP) is seen at the next tick, 1 s at most. */
int
pk_wait(int fd, long ms)
{
	struct timeval tv = { ms / 1000, (int)(ms % 1000) * 1000 };
	fd_set rs;
	int n;

	FD_ZERO(&rs);
	FD_SET(fd, &rs);
	n = select(fd + 1, &rs, NULL, NULL, &tv);
	if (tty_continued())
	{
		picker_raw_on(fd);
		pk_winch = 1;
		return -1;
	}
	return n;
}

int
pk_rd(int fd, unsigned char *c)
{
	ssize_t r;

	do
		r = read(fd, c, 1);
	while (r < 0 && errno == EINTR);
	return r == 1 ? 0 : -1;
}

void
pk_size(int fd, int *cols, int *rows)
{
	struct winsize ws;

	*cols = *rows = 0;
	if (ioctl(fd, TIOCGWINSZ, &ws) == 0)
	{
		*cols = ws.ws_col;
		*rows = ws.ws_row;
	}
}

void
pk_write(int fd, const void *b, size_t n)
{
	(void)!write(fd, b, n);
}

/* opens: the caller attaches what is picked, so History's o and
** Shift+Enter may revive and hand it back (#132); -k and -d must not. */
static int
pick_session(const char *header, char *out, size_t outsz, int opens)
{
	struct sigaction sa, owinch;
	struct pk p;
	int fd = open("/dev/tty", O_RDWR | O_CLOEXEC), rc = 1, k;

	if (fd < 0 || (opens && !isatty(STDIN_FILENO)))
	{
		/* Headless: list names so the caller can still see them.
		** Also when stdin is no tty: an Enter could not attach (#593). */
		struct slist sl = {0};

		if (fd >= 0)
			close(fd);

		list_sessions(&sl);
		if (!sl.n)
			fprintf(stderr, "no sessions\n");
		load_aliases(&sl);
		load_harness_names(&sl);
		load_codex_names(&sl);
		slist_sort(&sl);
		for (k = 0; k < sl.n; k++)
		{
			char row[1300];

			session_display_name(&sl, k, row, sizeof(row));
			puts(row);
		}
		slist_free(&sl);
		return 1;
	}
	if (pk_open(&p, pk_remote, 0) < 0 ||
	    tcgetattr(fd, &picker_saved_term) < 0)
	{
		close(fd);
		goto done;
	}
	p.opens = opens;
	pk_header = header;
	picker_tty_fd = fd;
	picker_term_saved = 1;
	signal(SIGINT, picker_sigint);
	signal(SIGTERM, picker_sigint);
	signal(SIGHUP, picker_sigint);
	/* no SA_RESTART: a resize wakes the poll below at once */
	memset(&sa, 0, sizeof sa);
	sa.sa_handler = pk_on_winch;
	sigemptyset(&sa.sa_mask);
	sigaction(SIGWINCH, &sa, &owinch);
	picker_raw_on(fd);
	picker_alt = 1;
	/* the kitty protocol's disambiguate flag, pushed on the alternate
	** screen and popped there (picker_restore): Shift+Enter is CSI 13;2u,
	** Enter stays \r (#132) */
	tw(fd, "\033[?1049h\033[?7l\033[H\033[2J\033[>1u");
	rc = pk_run(&p, fd, header, out, outsz);
	picker_restore();
	signal(SIGINT, SIG_DFL);
	signal(SIGTERM, SIG_DFL);
	signal(SIGHUP, SIG_DFL);
	sigaction(SIGWINCH, &owinch, NULL);
done:
	if (pk_remote)
		dch_remote_stop();	/* its background probe, reaped */
	/* an action still running carries on; only its result goes unread */
	if (p.out)
		fclose(p.out);
	for (k = 0; k < 3; k++)
		free(p.r[k]);
	return rc;
}

/* v[0..n) as one shell command line, each word quoted when it needs it. */
static char *
shell_line(const char *cd, char **v, int n)
{
	size_t cap = cd ? strlen(cd) * 4 + 16 : 1;
	char *o, *p;
	int k;

	for (k = 0; k < n; k++)
		cap += strlen(v[k]) * 4 + 3;
	if (!(o = p = malloc(cap)))
		return NULL;
	for (k = cd ? -1 : 0; k < n; k++)
	{
		const char *w = k < 0 ? cd : v[k], *c;

		if (p > o)
			*p++ = ' ';
		if (k < 0)
			p += snprintf(p, cap - (size_t)(p - o), "cd ");
		/* a leading '=' is zsh's =cmd expansion: quote it */
		if (*w && *w != '=' && strspn(w, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz"
		                 "0123456789_./:=@%+,-") == strlen(w))
			p += snprintf(p, cap - (size_t)(p - o), "%s", w);
		else
		{
			*p++ = '\'';
			for (c = w; *c; c++)
				if (*c == '\'')
					p += snprintf(p, cap - (size_t)(p - o), "'\\''");
				else
					*p++ = *c;
			*p++ = '\'';
		}
		if (k < 0)
			p += snprintf(p, cap - (size_t)(p - o), " &&");
	}
	*p = '\0';
	return o;
}

/* The calling Claude Code session's identity, never handed to a revived
** one: --revive is often run from inside another agent. */
static const char *const rv_strip[] = {
	"CLAUDECODE", "CLAUDE_CODE_ENTRYPOINT", "CLAUDE_CODE_EXECPATH",
	"CLAUDE_CODE_MESSAGING_SOCKET", "CLAUDE_CODE_MESSAGING_TOKEN",
	"CLAUDE_CODE_SESSION_ID", "CLAUDE_CODE_CHILD_SESSION",
	"CLAUDE_CODE_SESSION_ATTENDED", "CLAUDE_PID", "CLAUDE_EFFORT",
	/* the caller's IDE link and its hook files (E1, #067) */
	"CLAUDE_CODE_SSE_PORT", "CLAUDE_ENV_FILE", "CLAUDE_PROJECT_DIR",
};

/* What Claude Code sets for its own tool commands, never for a session of
** the user's (E1, #067): dropped when the caller is Claude Code
** (CLAUDECODE), and the login shell (login_env) puts back any the user's
** rc really sets. GIT_EDITOR=true would make a later `git commit` with no
** -m abort. */
static const char *const rv_harness[] = {
	"GIT_EDITOR", "AI_AGENT", "COREPACK_ENABLE_AUTO_PIN",
	"NoDefaultCurrentDirectoryInExePath",
};

/* Drop the calling Claude Code session's identity (and, when the caller is
** Claude Code, its harness vars), and default LC_TERMINAL, before a
** client starts a new master:
** --revive, --spawn and a plain `dch <new>` are often run from inside an
** agent (#067, #111). Callers apply --env after, so an explicit one wins. */
static void
strip_caller_agent(void)
{
	size_t k;

	if (getenv("CLAUDECODE"))
		for (k = 0; k < sizeof rv_harness / sizeof rv_harness[0]; k++)
			unsetenv(rv_harness[k]);
	for (k = 0; k < sizeof rv_strip / sizeof rv_strip[0]; k++)
		unsetenv(rv_strip[k]);
	/* dch's mirror keeps OSC 8 (#069), but under TERM=xterm-256color with
	** no TERM_PROGRAM, Claude Code's hyperlink check fails and it strips the
	** statusline's links. Claude Code also takes LC_TERMINAL=ghostty (its
	** check's last resort, past isTTY); supports-hyperlinks and the like
	** never read it, so Node CLIs keep OSC 8 out of pipes and files, as
	** FORCE_HYPERLINK=1 did not (#122). A caller's own value wins. */
	setenv("LC_TERMINAL", "ghostty", 0);
}

/* Take the environment the user's login shell builds (~/.zshrc and the
** rest) on top of ours: a revive run by a GUI app or a daemon would hand its
** sessions that app's PATH, without what the rc files add (gcloud, kubectl
** wrappers). DCH_* and the shell's own bookkeeping stay ours. Best effort:
** a shell that fails or hangs (DCH_LOGIN_ENV_MS) changes nothing;
** DCH_LOGIN_ENV=0 skips it. --revive's --env and --unset apply after it, in
** do_spawn_verb, so they win (#466). */
static void
login_env(void)
{
	const char *sh = getenv("SHELL"), *off = getenv("DCH_LOGIN_ENV");
	const char *td = getenv("TMPDIR");
	long long until = wall_ms() + env_ms("DCH_LOGIN_ENV_MS", 10000);
	char tmp[1024], *buf = NULL, *e;
	struct stat sb;
	int fd, st = -1;
	pid_t pid, w = 0;

	if (!sh || *sh != '/' || (off && strcmp(off, "0") == 0))
		return;
	snprintf(tmp, sizeof tmp, "%s/dch-env.XXXXXX", td && *td ? td : "/tmp");
	if ((fd = mkstemp(tmp)) < 0)
		return;
	/* The shell writes the file and exits; waiting on the exit, not on
	** EOF, so a daemon the rc files start cannot hold us. */
	if ((pid = fork()) == 0)
	{
		int nul = open("/dev/null", O_RDWR);

		/* no controlling terminal: an interactive shell must not take
		** over the caller's job control */
		setsid();
		if (nul >= 0)
		{
			dup2(nul, 0);
			dup2(nul, 1);
			dup2(nul, 2);
		}
		execl(sh, sh, "-l", "-i", "-c", "env -0 >| \"$1\"", sh, tmp,
		      (char *)NULL);
		_exit(127);
	}
	while (pid > 0 && (w = waitpid(pid, &st, WNOHANG)) == 0 &&
	       wall_ms() < until)
		poll(NULL, 0, 20);
	if (pid > 0 && w == 0)
	{
		kill(-pid, SIGKILL);
		kill(pid, SIGKILL);
		waitpid(pid, &st, 0);
		st = -1;
	}
	if (w > 0 && WIFEXITED(st) && WEXITSTATUS(st) == 0 &&
	    fstat(fd, &sb) == 0 && sb.st_size > 0 &&
	    (buf = malloc((size_t)sb.st_size + 1)) &&
	    pread(fd, buf, (size_t)sb.st_size, 0) == sb.st_size)
	{
		buf[sb.st_size] = '\0';
		for (e = buf; e < buf + sb.st_size; e += strlen(e) + 1)
		{
			char *eq = strchr(e, '=');

			if (!eq || eq == e || strncmp(e, "DCH_", 4) == 0)
				continue;
			*eq = '\0';
			if (strcmp(e, "PWD") && strcmp(e, "OLDPWD") &&
			    strcmp(e, "SHLVL") && strcmp(e, "_"))
				setenv(e, eq + 1, 1);
		}
	}
	free(buf);
	close(fd);
	unlink(tmp);
}

static int do_spawn_verb(char *exe, const char *name, int cols, int rows,
                         char **inner_argv, int inner_argc, int quiet);

/* --revive --json's "running" (#182): does session `as` run its agent
** now? Its master answers and a live Claude record sits under its child,
** as revive_message and the #064 guard probe it. A child started as the
** agent itself (argv) counts before Claude has written that record. */
static int
rv_running(const char *as, int argv)
{
	char path[1100];
	struct cmd_info ci;
	struct crec c;
	int on;

	if (!name_ok(as))
		return 0;	/* a path-like name: no socket outside the store */
	session_sock_path(as, path, sizeof path);
	if (cmd_query(path, &ci) != 0)
		return 0;
	on = ci.pid > 0 && (argv || claude_find(ci.pid, 1, &c) > 0);
	cmd_info_free(&ci);
	return on;
}

/* The record's agent for --revive's "agent" key: a Codex record has a
** thread id and no Claude id, a Claude one a session id or launch; NULL
** for a plain shell (#676). */
static const char *
rv_agent(const struct hrec *r)
{
	return r->sid[0] || r->launch ? "claude" : r->cx[0] ? "codex" : NULL;
}

/* --revive's final --json line (#182); ag the record's agent, NULL for a
** plain shell or when none was read; rec: a record was read, so
** codex_ignored is said even for a shell (#704). */
static void
rv_json_final(const char *name, const char *as, const char *res,
              const char *code, const char *detail, const char *sid,
              int argv, const char *ag, int rec)
{
	json_final_open(name, "as", as, res, code, detail, sid);
	if (rec)	/* no record read: nothing was ignored (#701) */
		cx_ignored_json(ag);
	/* "running" stays the last key (#182) */
	fputs(",\"agent\":", stdout);
	if (ag)
		printf("\"%s\"", ag);
	else
		fputs("null", stdout);
	printf(",\"running\":%s}\n", rv_running(as, argv) ? "true" : "false");
	fflush(stdout);
}

/* --revive's line for one record: `<name>: <detail>`, or under --json
** {"name","as","result","reason","detail","session_id","running"}. */
static DCH_PRINTF(5, 6) void
rv_say(const struct hrec *r, int json, const char *res, const char *code,
       const char *fmt, ...)
{
	va_list ap;
	char d[2048];

	va_start(ap, fmt);
	vsnprintf(d, sizeof d, fmt, ap);
	va_end(ap);
	json_mwarn = r->mwarn;
	if (json)
		rv_json_final(r->name, r->as, res, code, d,
		              r->sid[0] ? r->sid : r->cx, r->mode == RV_ARGV ||
		              r->mode == RV_CODEX, rv_agent(r), 1);
	else
		printf("%s: %s\n", r->name, d);
	json_mwarn = NULL;
	fflush(stdout);
}

/* What a revive would run that holds U+FFFD, NULL for none: json_quote's
** stand-in for bytes that were not UTF-8, so not what ran. */
static const char *
hrec_lossy(const struct hrec *r)
{
	static const char rep[] = "\xef\xbf\xbd";
	int k;

	if (strstr(r->cwd, rep) || strstr(r->acwd, rep) || strstr(r->acfg, rep))
		return "directory";
	for (k = 0; k < r->argc; k++)
		if (strstr(r->argv[k], rep))
			return "command";
	for (k = 0; r->launch && r->launch[k]; k++)
		if (strstr(r->launch[k], rep))
			return "claude command";
	return NULL;
}

/* The config dir a revived claude resumes under (#065): its record's,
** unless the command up to the claude token, v[0..tok), sets one itself
** (`env CLAUDE_CONFIG_DIR=… claude`). NULL = leave the env alone. */
static const char *
rv_cfg(const char *cfg, char **v, int tok)
{
	int k;

	for (k = 0; *cfg && v && k < tok; k++)
		if (strncmp(v[k], "CLAUDE_CONFIG_DIR=", 18) == 0)
			return NULL;
	return *cfg ? cfg : NULL;
}

/* Spawn one record's session in its cwd, as its argv — with --resume <id>
** when claude is its command (RV_ARGV); a shell that had claude typed into
** it comes back as the shell (RV_SHELL, the command is typed later). 0, or
** -1 with the reason printed. */
static int
revive_spawn(char *exe, struct hrec *r, int cols, int rows, int json,
             char *msg)
{
	char **nv = NULL, **v = r->argv;
	int tok = dch_claude_tok(r->argv, r->argc), nc = r->argc, rc, cxat;
	const char *lossy = hrec_lossy(r), *cfg = NULL, *o;
	char *was = NULL, *nmv = NULL, *cxwas = NULL;
	int mcp = 0, cxset = 0;

	if (lossy)
	{
		rv_say(r, json, "failed", "not_utf8", "NOT revived — its %s had "
		       "bytes that are not UTF-8, recorded as U+FFFD: it would run "
		       "something else%s%s", lossy, r->sid[0] ? "; resume by "
		       "hand: claude --resume " : r->cx[0] ? "; resume by hand: "
		       "codex resume " : "", r->sid[0] ? r->sid : r->cx);
		return -1;
	}
	if (chdir(r->cwd) < 0)
	{
		rv_say(r, json, "failed", "cwd_gone", "NOT revived — its directory "
		       "%s is gone (%s)", r->cwd, strerror(errno));
		return -1;
	}
	r->mode = RV_PLAIN;
	if (r->sid[0])
	{
		const char *h = getenv("HOME");
		char rec[1500];
		int sh = tok == r->argc;	/* its Claude was typed in */

		snprintf(rec, sizeof rec, "%s%s/sessions/-", r->acfg[0] ? r->acfg
		         : h ? h : "", r->acfg[0] ? "" : "/.claude");
		r->eff = sh && !r->launch ? NULL
		         : relaunch_effort(rec, r->sid, sh ? r->launch : r->argv,
		                           sh ? r->launchc : r->argc, r->started,
		                           r->effb);
	}
	if (r->sid[0] && tok < r->argc)
	{
		if (!(nv = resume_argv(r->argv, r->argc, tok, r->sid, r->eff, &nc)))
			return -1;
		v = nv;
		r->mode = RV_ARGV;
		/* claude is the child: its config dir goes in the env the new
		** master hands it, ours put back after (--all spawns more) */
		if ((cfg = rv_cfg(r->acfg, r->argv, tok)))
		{
			was = (o = getenv("CLAUDE_CONFIG_DIR")) ? strdup(o) : NULL;
			setenv("CLAUDE_CONFIG_DIR", cfg, 1);
		}
		/* the resume message is typed once claude is idle: have it wait
		** for its MCP servers so the first request carries their tools
		** (a user's own value stays); the master sets it in claude only */
		if (!getenv("MCP_CONNECTION_NONBLOCKING"))
			mcp = setenv("DCH_REVIVE_MCP", "1", 1) == 0;
	}
	else if (r->sid[0] && r->launch)
		r->mode = RV_SHELL;
	/* a Codex as the command: `codex resume <id> -C <cwd> [msg]` under
	** the CODEX_HOME it ran with (#655) */
	else if (!r->sid[0] && r->cx[0] &&
	         (cxat = dch_codex_tui_word(r->argv)) >= 0)
	{
		char def[1200];
		const char *hm = getenv("HOME");

		if (!(nv = calloc((size_t)r->argc + 7 + 2 * (size_t)cx_ncfg,
		                  sizeof *nv)))
			return -1;
		nc = dch_codex_resume(r->argv, r->argc, cxat, r->cx, r->cwd, msg, nv,
		                     cx_drop, cx_cfg, cx_ncfg);
		v = nv;
		r->mode = RV_CODEX;
		o = getenv("CODEX_HOME");
		snprintf(def, sizeof def, "%s/.codex", hm ? hm : "");
		if (r->cxhome[0] && strcmp(r->cxhome, o && *o ? o : def) != 0)
		{
			cxwas = o ? strdup(o) : NULL;
			cxset = setenv("CODEX_HOME", r->cxhome, 1) == 0;
		}
		setenv("DCH_REVIVE_CODEX", r->cx, 1);
		/* a parent Codex's ids, inherited by this dch, are not its (#662) */
		unsetenv("CODEX_THREAD_ID");
		unsetenv("CODEX_SESSION_ID");
	}
	/* Under another name, claude's --name follows when it was the dch name;
	** a name of the user's own stays (#398). s holds r->argv's pointers,
	** and so does v: the value's entry is found by identity. */
	if (strcmp(r->as, r->name) != 0 && tok < r->argc)
	{
		char **s = calloc((size_t)r->argc + 1, sizeof *s);
		int at = -1, k;
		size_t off = 0;

		if (s)
			dch_claude_strip_nm(r->argv, r->argc, s, 1, &at, &off);
		if (at >= 0 && strcmp(s[at] + off, r->name) == 0 &&
		    (nv || (nv = calloc((size_t)nc + 1, sizeof *nv))))
		{
			if (v != nv)
				memcpy(nv, v, (size_t)nc * sizeof *nv);
			v = nv;
			for (k = 0; k < nc; k++)
				if (v[k] == s[at] && (!off ||
				    asprintf(&nmv, "%.*s%s", (int)off, s[at], r->as) >= 0))
					v[k] = off ? nmv : r->as;
		}
		free(s);
	}
	/* The new master's record starts with this one's agent and keeps it
	** until a probe finds the resumed claude: a session that ends sooner
	** must not lose the id. Its env only — never the child's. */
	if (r->sid[0])
	{
		struct dch_agent a;
		char *aj = NULL, **lv = NULL;
		size_t al;
		FILE *f;
		int ln;

		memset(&a, 0, sizeof a);
		snprintf(a.sid, sizeof a.sid, "%s", r->sid);
		snprintf(a.name, sizeof a.name, "%s", r->aname);
		snprintf(a.cwd, sizeof a.cwd, "%s", r->acwd);
		snprintf(a.cfg, sizeof a.cfg, "%s", r->acfg);
		/* #922: a given flag is in the record before the probe sees the
		** command typed into the shell */
		if (r->mode == RV_SHELL && (cl_model || cl_effort))
			lv = resume_argv(r->launch, r->launchc,
			                 dch_claude_tok(r->launch, r->launchc), r->sid,
			                 r->eff, &ln);
		a.launch = lv ? lv : r->launch;
		if ((f = open_memstream(&aj, &al)))
		{
			dch_agent_json(f, &a);
			if (fclose(f) == 0)
				setenv("DCH_REVIVE_AGENT", aj, 1);
		}
		free(lv);
		free(aj);
	}
	{
		/* do_spawn_verb wants a NULL-terminated argv */
		char **av = calloc((size_t)nc + 1, sizeof *av);

		rc = -1;
		if (av)
		{
			memcpy(av, v, (size_t)nc * sizeof *av);
			/* #823: the recorded explicit Claude name, when its argv
			** has none */
			memdir_warn[0] = '\0';
			if (r->mode == RV_ARGV)
				spawn_mhint = memdir_hint(r->aname, r->ansrc, 1);
			/* #927: a block stays one; --all revives others after it */
			(void)dch_block_parse(r->body, "block", &spawn_block);
			rc = do_spawn_verb(exe, r->as, cols, rows, av, nc, 1);
			spawn_mhint = NULL;
			snprintf(r->mwarn, sizeof r->mwarn, "%s", memdir_warn);
			free(av);
		}
	}
	unsetenv("DCH_REVIVE_AGENT");
	unsetenv("DCH_REVIVE_CODEX");
	if (cxset && cxwas)
		setenv("CODEX_HOME", cxwas, 1);
	else if (cxset)
		unsetenv("CODEX_HOME");
	free(cxwas);
	if (mcp)
		unsetenv("DCH_REVIVE_MCP");
	if (cfg && was)
		setenv("CLAUDE_CONFIG_DIR", was, 1);
	else if (cfg)
		unsetenv("CLAUDE_CONFIG_DIR");
	free(was);
	free(nv);
	free(nmv);
	if (rc != 0)
	{
		rv_say(r, json, "failed", "not_started", "NOT revived — the "
		       "session did not start");
		return -1;
	}
	if (r->alias[0])
		write_alias(r->as, r->alias);
	return 0;
}

/* Type launch (NULL-terminated), with --resume <id>, into the shell of
** session `name`, after `cd <cd> &&` when cd is non-NULL, as `env
** CLAUDE_CONFIG_DIR=<cfg> …` when rv_cfg() says so: env, not an assignment
** word, so every shell takes it and shell_line() quotes it (#065). 0, or
** -1. */
static int
shell_type_launch(const char *name, char **launch, char *id, const char *cd,
                  const char *cfg, struct hrec *r)
{
	char **nv, *line, *cmd[1], *ev = NULL, *mh = NULL, md[PATH_MAX];
	int n, tok, nc, rc;

	for (n = 0; launch && launch[n]; n++)
		;
	tok = dch_claude_tok(launch, n);
	if (!(nv = resume_argv(launch, n, tok, id, r->eff, &nc)))
		return -1;
	/* #823: the folder goes into the typed line; the master is told, so
	** its record's launch argv is cleaned of it and --ls-json shows it */
	if (memdir_get(nv, nc, memdir_hint(r->aname, r->ansrc, 1), name,
	               r->acwd[0] ? r->acwd : r->cwd, md, sizeof md))
	{
		char **mv = calloc((size_t)nc + 3, sizeof *mv), *pv[1] = { md };
		const char *why;

		if (mv && (nc = dch_memdir_argv(nv, nc, md, mv, &mh, &why), mh) &&
		    make_sock_path(name) == 0 &&
		    respawn_req(sock_path, 'm', pv, 1) == DCH_ST_OK)
		{
			free(nv);
			nv = mv;
		}
		else
		{
			snprintf(r->mwarn, sizeof r->mwarn, "memory_dir_command: "
			         "the session did not take the folder");
			free(mv);
			free(mh);
			mh = NULL;
			for (nc = 0; nv[nc]; nc++)
				;
		}
	}
	else
		snprintf(r->mwarn, sizeof r->mwarn, "%s", memdir_warn);
	if ((cfg = rv_cfg(cfg, launch, tok)))
	{
		/* two slots ahead of the relaunch for `env <ev>` */
		size_t el = strlen(cfg) + 19;
		char **pv = calloc((size_t)nc + 2, sizeof *pv);

		if (!pv || !(ev = malloc(el)))
		{
			free(pv);
			free(nv);
			return -1;
		}
		snprintf(ev, el, "CLAUDE_CONFIG_DIR=%s", cfg);
		pv[0] = "env";
		pv[1] = ev;
		memcpy(pv + 2, nv, (size_t)nc * sizeof *nv);
		free(nv);
		nv = pv;
		nc += 2;
	}
	line = shell_line(cd, nv, nc);
	free(nv);
	free(ev);
	free(mh);
	if (!line)
		return -1;
	cmd[0] = line;
	rc = do_send_verb(name, cmd, 1, 1);
	free(line);
	return rc;
}

/* Type the agent's launch command, with --resume <id>, into the revived
** shell once it has printed something (its prompt): no mirror needed. */
static int
revive_type_launch(struct hrec *r)
{
	/* a shell already gone has nothing to type into: no step-long wait */
	while (!ty_sig && activity_epoch(r->as) == 0 && wall_ms() < r->deadline &&
	       name_live(r->as))
		poll(NULL, 0, 100);
	if (!ty_sig)
		poll(NULL, 0, 300);
	if (ty_sig)
		return -2;	/* #126: nothing typed */
	return shell_type_launch(r->as, r->launch, r->sid,
	                         r->acwd[0] && strcmp(r->acwd, r->cwd)
	                         ? r->acwd : NULL, r->acfg, r);
}

#ifdef HAVE_LIBGHOSTTY_VT
/* Wait for the resumed claude's empty composer, then type the revive
** message. Returns NULL when it was sent, else why not (*code: its
** --json reason). */
static const char *
revive_message(struct hrec *r, const char *msg, const char **code)
{
	static char why[400];
	struct ask_seen ask = {0};
	char path[1100];
	struct cmd_info ci;
	struct crec c;
	int g = CG_UNKNOWN, t;

	session_sock_path(r->as, path, sizeof path);
	for (;;)
	{
		int st, ok, up;

		if (ty_sig)
		{
			*code = say_code[SAY_INTERRUPTED];
			return say_why[SAY_INTERRUPTED];
		}
		st = cmd_query(path, &ci);
		ok = st == 0;
		/* XI131: gone, so do not hold up the others of --all */
		if (!ok && !ag_quiet(path, st))
		{
			*code = "claude_exited";
			return "it exited and the session ended";
		}

		/* #923: a startup prompt is the human's, as for a restart */
		up = ok ? ask_stands(&ask, path, r->deadline) : 0;
		if (up == 2)
		{
			cmd_info_free(&ci);
			snprintf(why, sizeof why, "%s; nothing typed", ask.ask);
			*code = cg_code[CG_DIALOG];
			return why;
		}
		if (ok && !up && ci.pid > 0 && claude_find(ci.pid, 1, &c) > 0 &&
		    strcmp(c.status, "idle") == 0 &&
		    (g = claude_gate(path)) == CG_EMPTY)
		{
			cmd_info_free(&ci);
			break;
		}
		if (ok)
			cmd_info_free(&ci);
		*code = cg_code[CG_UNKNOWN];
		if (g == CG_NOVT)
			return "the session has no terminal mirror";
		if (wall_ms() >= r->deadline)
		{
			snprintf(why, sizeof why, "no empty composer within %lds (%s)",
			         env_ms("DCH_AGENT_STEP_MS", 60000) / 1000, cg_why[g]);
			*code = g == CG_EMPTY ? "not_idle" : cg_code[g];
			return why;
		}
		poll(NULL, 0, AG_POLL_MS);
	}
	t = ag_type(path, msg, 1);
	if (t <= -4)
	{
		t = t == -4 ? SAY_INTERRUPTED : t == -5 ? SAY_WITHDRAWN
		    : SAY_DRAFT_LEFT;
		*code = say_code[t];
		return say_why[t];
	}
	*code = t == 0 ? "" : t == -3 ? "not_submitted" : "not_typed";
	return t == 0 ? NULL : t == -2 ? "it did not land in the composer"
	       : t == -3 ? "it stayed in the composer through every Enter"
	       : "it could not be typed";
}
#endif

/* --revive's guard against two Claudes on one conversation (#064): the
** Claude ids running now, and where. A live session is probed the way
** --say probes it (its child, then the live Claude records below it, each
** read through that process's own config dir, or before a Claude there
** has written one, the --resume id in its argv), not read from its history
** record: the record is up to DCH_RECORD_MS behind (it misses a Claude
** resumed by hand a moment ago) and keeps a killed Claude's id on purpose.
** Then our Claude sessions dir, for a Claude no session probe found: one
** that outlived its master, or runs in a plain terminal. A revive adds the
** id it brings back (run). */
struct sidhold
{
	char sid[64], who[700];
	int run;
};

struct sidset
{
	struct sidhold *v;
	int n, cap;
};

static const struct sidhold *
sid_held(const struct sidset *s, const char *sid)
{
	int k;

	for (k = 0; k < s->n; k++)
		if (strcmp(s->v[k].sid, sid) == 0)
			return &s->v[k];
	return NULL;
}

static DCH_PRINTF(4, 5) void
sid_add(struct sidset *s, const char *sid, int run, const char *fmt, ...)
{
	struct sidhold *nv;
	va_list ap;

	if (!*sid || sid_held(s, sid))
		return;
	if (s->n == s->cap)
	{
		if (!(nv = realloc(s->v, (size_t)(s->cap * 2 + 8) * sizeof *nv)))
			return;
		s->v = nv;
		s->cap = s->cap * 2 + 8;
	}
	snprintf(s->v[s->n].sid, sizeof s->v[s->n].sid, "%s", sid);
	va_start(ap, fmt);
	vsnprintf(s->v[s->n].who, sizeof s->v[s->n].who, fmt, ap);
	va_end(ap);
	s->v[s->n++].run = run;
}

/* dch_visit_claude_records callback: every live interactive Claude, its
** record's procStart matching the process (a recycled pid never joins). */
static int
sid_visit(const char *path, const char *body, size_t len, void *arg)
{
	struct sidset *s = arg;
	char kind[32], sid[64], start[128], sn[600];
	long pid;

	(void)path;
	(void)len;
	if (dch_json_long(body, "pid", &pid) < 0 || pid <= 0 ||
	    dch_json_string(body, "kind", kind, sizeof kind) < 0 ||
	    strcmp(kind, "interactive") ||
	    dch_json_string(body, "sessionId", sid, sizeof sid) < 0 ||
	    !*sid || sid_held(s, sid) || kill((pid_t)pid, 0) < 0 ||
	    dch_json_string(body, "procStart", start, sizeof start) < 0 ||
	    !dch_process_start_is(pid, start))
		return 0;
	if (proc_dch_session(pid, sn, sizeof sn) == 0 && *sn && name_live(sn))
		sid_add(s, sid, 0, "live session %s (claude pid %ld)", sn, pid);
	else
		sid_add(s, sid, 0, "claude pid %ld, outside any live session",
		        pid);
	return 0;
}

/* The conversation each Claude at or below `root` was started on, read
** from its live argv (`--resume <id>`, `--resume=<id>`, `-r <id>`,
** `-r<id>`, the last one; none with --fork-session, which writes a new id):
** until that Claude writes its sessions record, the only sign of its id
** (#281), so one with a record is skipped (a /resume switch moves it off
** the argv; an empty record, #274, or one older than the process, a reused
** pid's, is none). Every such Claude, not the first: a second one starting
** beside a recorded one (#314). The kernel's argv, not the master's MSG_CMD
** one, which outlives the child while held and is the shell for a claude
** typed into it: a Claude that exited is out of the tree and holds nothing.
** Each id goes to s as held by live session sn. */
static void
claude_argv_sid(long root, struct sidset *s, const char *sn)
{
	long tree[PROC_TREE_MAX];
	int n = proc_tree(root, tree, PROC_TREE_MAX), i, k, argc;
	char **v, rp[1100];
	struct stat st;
	time_t t;

	for (i = 0; i < n; i++)
	{
		const char *id = NULL;

		if (!(v = proc_argv(tree[i])))
			continue;
		for (argc = 0; v[argc]; argc++)
			;
		for (k = dch_claude_tok(v, argc) + 1; k < argc &&
		     strcmp(v[k], "--"); k++)
			if (!strcmp(v[k], "--fork-session"))
				break;
			else if ((!strcmp(v[k], "--resume") || !strcmp(v[k], "-r")) &&
			         k + 1 < argc && xr_uuid_shaped(v[k + 1]))
				id = v[++k];
			else if (!strncmp(v[k], "--resume=", 9) &&
			         xr_uuid_shaped(v[k] + 9))
				id = v[k] + 9;
			else if (!strncmp(v[k], "-r", 2) && xr_uuid_shaped(v[k] + 2))
				id = v[k] + 2;	/* commander's attached value */
		if (id && (k == argc || strcmp(v[k], "--fork-session")) &&
		    !(claude_sessions_dir(tree[i], rp, sizeof rp - 32) == 0 &&
		      snprintf(rp + strlen(rp), 32, "/%ld.json", tree[i]) > 0 &&
		      stat(rp, &st) == 0 && st.st_size > 0 &&
		      (t = proc_started(tree[i])) >= 0 && t <= st.st_mtime + 2))
			sid_add(s, id, 0, "live session %s", sn);
		free(v);
	}
}

static void
sid_live(struct sidset *s, const struct hrec *r, int n)
{
	struct slist sl;
	char sp[1100];
	int k, j;

	memset(&sl, 0, sizeof sl);
	(void)list_sessions(&sl);
	for (k = 0; k < sl.n; k++)
	{
		struct cmd_info ci;
		struct crec c;

		session_sock_path(sl.v[k], sp, sizeof sp);
		if (cmd_query(sp, &ci) != 0)
			continue;
		/* the shallowest Claude's record, and the id each Claude with
		** none yet started on */
		if (ci.pid > 0 && claude_find(ci.pid, 1, &c) > 0 && c.sid[0])
			sid_add(s, c.sid, 0, "live session %s", sl.v[k]);
		if (ci.pid > 0)
			claude_argv_sid(ci.pid, s, sl.v[k]);
		cmd_info_free(&ci);
	}
	slist_free(&sl);
	(void)dch_visit_claude_records(sid_visit, s);
	/* and each record's own config dir (#065): a Claude outside any
	** session runs a conversation only from the dir that holds it */
	for (k = 0; k < n; k++)
	{
		for (j = 0; j < k && strcmp(r[j].acfg, r[k].acfg); j++)
			;
		if (r[k].acfg[0] && j == k &&
		    snprintf(sp, sizeof sp, "%s/sessions", r[k].acfg) <
		    (int)sizeof sp)
			(void)visit_records_in(sp, NULL, sid_visit, s);
	}
}

/* Which records an argument names, for --revive and --pin/--unpin/--forget
** (#067): `<file>.json` exactly that one record file (the primary
** <name>.json or one a cold start moved aside); else every record of that
** session name, its canonical file, or the file as given (--history's
** [record <file>], which canon_name would hash again when long). Sets
** *stem and *byfile; NULL, or the reason a refusal reports: not_found for
** a stem with a '/' (it never leaves the history dir), ambiguous for a
** .json argument that is also a session's name. */
static const char *
rec_arg(const char *arg, const struct hrec *r, int n, char *cb, size_t cbsz,
        const char **stem, int *byfile)
{
	size_t al = strlen(arg);
	int k, j;

	*byfile = al > 5 && strcmp(arg + al - 5, ".json") == 0;
	if (*byfile)
	{
		snprintf(cb, cbsz, "%.*s", (int)(al - 5), arg);
		*stem = cb;
	}
	else
		*stem = canon_name(arg, cb, cbsz);
	if (strchr(*stem, '/'))
		return "not_found";
	if (*byfile)
	{
		for (k = 0; k < n; k++)
			if (strcmp(r[k].name, arg) == 0)
				return "ambiguous";
		return NULL;
	}
	/* a long argument as given that is one record's file (moved aside
	** from a long name) while it is another's name or hashes to its file:
	** which one is meant is anyone's guess */
	for (k = 0; k < n; k++)
		if (strcmp(r[k].file, arg) == 0 && strcmp(r[k].file, *stem) &&
		    strcmp(r[k].name, arg))
			break;
	for (j = 0; k < n && j < n; j++)
		if (strcmp(r[j].name, arg) == 0 || strcmp(r[j].file, *stem) == 0)
			return "ambiguous";
	return NULL;
}

static int
rec_hit(const struct hrec *h, const char *arg, const char *stem, int byfile)
{
	if (byfile)
		return strcmp(h->file, stem) == 0;
	return strcmp(h->name, arg) == 0 || strcmp(h->file, stem) == 0 ||
	       strcmp(h->file, arg) == 0;
}

#define AMBIGUOUS_FMT "ambiguous: %s matches more than one session's " \
                      "records; pass the one meant as <file>.json, its " \
                      "\"file\" in dch --history --json (session a.json: " \
                      "a.json.json)"

/* The resume message for record h, revived with `how` (DCH_REVIVE_MSG
** stands in for it when set). */
static void
rv_text(const struct hrec *h, const char *how, char *text, size_t sz)
{
	char when[32] = "an unknown time";
	time_t t = (time_t)hrec_when(h);

	if (t)
		strftime(when, sizeof when, "%Y-%m-%d %H:%M", localtime(&t));
	if (strcmp(h->end, "stopped") == 0)
		snprintf(text, sz, "resume all work. This session "
		         "was stopped by dch --stop (%s) and dch revived it "
		         "with %s. Re-arm the monitors, "
		         "background shells, subagents, loops, wakeups and "
		         "crons you stopped before the pause, then carry on "
		         "where you left off.", when, how);
	else
		snprintf(text, sz, "resume all work. This session "
		         "ended (%s, last seen %s) and dch revived it with "
		         "%s. Re-read your ledger and task list, "
		         "re-arm the monitors, background shells, loops, "
		         "wakeups and crons that died with it, re-dispatch "
		         "any unfinished workers, then carry on where you "
		         "left off.", h->end, when, how);
}

/* `--revive <name> [--as <new>]` / `--revive --all`; nomsg: --no-message,
** claude is resumed and nothing is typed into it. */
static int
do_revive_verb(char *exe, const char *name, const char *as, int all,
               int cols, int rows, int json, int nomsg)
{
	struct hrec *r;
	int n = history_load(&r), k, picked = 0, bad = 0, seenlive = 0;
	long step = env_ms("DCH_AGENT_STEP_MS", 60000);
	char dir[1024], cb[256], ab[256];
	const char *stem = NULL, *why;
	const struct sidhold *sh;
	struct sidset held;
	int byfile = 0;

	memset(&held, 0, sizeof held);
	if (!all && (why = rec_arg(name, r, n, ab, sizeof ab, &stem, &byfile)))
	{
		char d[1200];

		if (*why == 'a')
			snprintf(d, sizeof d, AMBIGUOUS_FMT, name);
		else
			snprintf(d, sizeof d, "no history for session %s", name);
		fprintf(stderr, "dch: %s\n", d);
		if (json)
			rv_json_final(name, as ? as : name, "failed", *why == 'a'
			              ? "ambiguous" : "no_history", d, "", 0, NULL, 0);
		hrec_free(r, n);
		return 1;
	}
	ty_arm();
	strip_caller_agent();
	login_env();
	(void)dch_history_dir(dir, sizeof dir, sock_dir, 0);
	if (n)
		sid_live(&held, r, n);
	for (k = 0; k < n; k++)
	{
		struct hrec *h = &r[k];
		int i;

		h->mode = RV_SKIP;
		if (all && !rv_all_takes(h))
		{
			/* the newest record of an id ended on purpose: an older
			** crash record of that id stays down too (newest first) */
			if (!h->live && (!strcmp(h->end, "stopped") ||
			                 !strcmp(h->end, "killed") ||
			                 !strcmp(h->end, "exit 0")))
				sid_add(&held, h->sid, 2, "%s", h->end);
			continue;
		}
		if (!all && !rec_hit(h, name, stem, byfile))
			continue;
		if (!all && (picked || h->live))
		{
			seenlive |= h->live;
			continue;	/* the newest ended record wins */
		}
		picked++;
		snprintf(h->as, sizeof h->as, "%s", as ? as : h->name);
		if (!all && name_live(h->as))
		{
			fprintf(stderr, "dch: session %s is live; revive it under "
			        "another name with --revive %s --as <new>\n", h->as,
			        name);
			if (json)
				rv_say(h, 1, "failed", "live", "session %s is live",
				       h->as);
			bad++;
			continue;
		}
		/* never a second Claude on a conversation: not one a live
		** session runs, not one this run already brought back from a
		** newer record of it (the newest end comes first) */
		sh = h->sid[0] ? sid_held(&held, h->sid) : NULL;
		if (sh && all)
		{
			rv_say(h, json, "skipped", sh->run ? "dup_sid" : "live_sid",
			       "skipped — claude %s %s%s (record %s)", h->sid,
			       sh->run == 2 ? "ended in a newer record: "
			       : sh->run ? "is revived from a newer record as "
			       : "already runs in ", sh->who, h->file);
			continue;
		}
		if (sh)
		{
			fprintf(stderr, "dch: claude %s already runs in %s; not "
			        "reviving %s: two claudes would write one "
			        "conversation\n", h->sid, sh->who, name);
			if (json)
				rv_say(h, 1, "failed", "live_sid", "claude %s already "
				       "runs in %s", h->sid, sh->who);
			bad++;
			continue;
		}
		/* --all: the next free <name>-N, one that no record claims
		** either — its master would overwrite that record. */
		if (all && name_live(h->as))
			for (i = 2; i <= 999; i++)
			{
				char rp[1400];

				/* a cut <name>-N is not that name: no free one */
				if ((size_t)snprintf(h->as, sizeof h->as, "%s-%d",
				                     h->name, i) >= sizeof h->as ||
				    (size_t)snprintf(rp, sizeof rp, "%s/%s.json", dir,
				                     canon_name(h->as, cb, sizeof cb)) >=
				        sizeof rp)
					continue;
				if (!name_live(h->as) && access(rp, F_OK) != 0)
					break;
			}
		if (ty_sig)	/* #126: a signal stops before the next start */
		{
			rv_say(h, json, "failed", say_code[SAY_INTERRUPTED], "NOT "
			       "revived — %s%s%s", say_why[SAY_INTERRUPTED],
			       h->sid[0] ? "; resume by hand: claude --resume " : "",
			       h->sid);
			bad++;
			continue;
		}
		json_phase(h->name, "starting", json);
		{
			/* a Codex takes its resume message as its PROMPT (#655) */
			const char *em = getenv("DCH_REVIVE_MSG");
			char cxmsg[1200];

			if (em && *em)
				snprintf(cxmsg, sizeof cxmsg, "%s", em);
			else
				rv_text(h, "codex resume", cxmsg, sizeof cxmsg);
			i = revive_spawn(exe, h, cols, rows, json,
			                 nomsg ? NULL : cxmsg);
		}
		if (i < 0)
		{
			h->mode = RV_SKIP;
			bad++;
			continue;
		}
		sid_add(&held, h->sid, 1, "%s", h->as);
		h->deadline = wall_ms() + step;
		/* revived into another file (a new name, or a record moved
		** aside): the old record is now history the new one carries;
		** left alone, --all would revive it again */
		if (strcmp(h->file, canon_name(h->as, cb, sizeof cb)) != 0 &&
		    !h->live)
		{
			char rp[1400], np[1400];

			/* not when the new master keeps no record: it has our env
			** (login_env never takes DCH_*), so master.c's own test */
			snprintf(rp, sizeof rp, "%s/%s.json", dir, h->file);
			if (!dch_env_on("DCH_NO_HISTORY") &&
			    unlink(rp) == 0)
			{
				/* and its pin moves with it */
				snprintf(rp, sizeof rp, "%s/%s.pin", dir, h->file);
				snprintf(np, sizeof np, "%s/%s.pin", dir,
				         canon_name(h->as, cb, sizeof cb));
				if (h->pinned)
					(void)rename(rp, np);
				/* and its manual group (#714) */
				snprintf(rp, sizeof rp, "%s/%s.group", dir, h->file);
				snprintf(np, sizeof np, "%s/%s.group", dir,
				         canon_name(h->as, cb, sizeof cb));
				(void)rename(rp, np);
			}
		}
		if (h->mode == RV_CODEX)
			rv_say(h, json, "ok", "", "revived as %s in %s, codex resumed "
			       "%s; resume message %s%s", h->as, h->cwd, h->cx, nomsg
			       ? "not sent (--no-message)" : "passed as its prompt",
			       cl_unused());
		else if (h->mode == RV_PLAIN && !h->sid[0] && h->cx[0])
			rv_say(h, json, "ok", "", "revived as %s in %s; codex NOT "
			       "resumed (not an interactive codex command): codex resume %s",
			       h->as, h->cwd, h->cx);
		if (h->mode == RV_PLAIN && (h->sid[0] || !h->cx[0]))
		{
			rv_say(h, json, h->sid[0] ? "failed" : "ok",
			       h->sid[0] ? "launch_unknown" : "", "revived as %s in "
			       "%s%s%s%s%s%s", h->as, h->cwd, h->sid[0] ? "; claude"
			       : "", h->sid[0] && h->aname[0] ? " " : "", h->sid[0]
			       ? h->aname : "", h->sid[0] ? " NOT resumed (its launch "
			       "command is unknown): claude --resume " : "", h->sid);
			bad += h->sid[0] != 0;
		}
	}
	if (!picked)
	{
		if (all && !json)
			puts("nothing to revive (sessions that ended over 3 days "
			     "ago or ran under 5 minutes are in dch --history; "
			     "revive one by name)");
		else if (!all && seenlive)
			fprintf(stderr, "dch: session %s is live and no ended record "
			        "of it is left to revive\n", name);
		else if (!all)
			fprintf(stderr, "dch: no history for session %s\n", name);
		if (!all && json)
			rv_json_final(name, as ? as : name, "failed",
			              seenlive ? "live" : "no_history", seenlive
			              ? "session is live"
			              : "no history for this session", "", 0, NULL,
			              0);
		hrec_free(r, n);
		free(held.v);
		return all ? 0 : 1;
	}
	/* Then the agents: every session is already starting, so waiting on
	** them one by one costs about the slowest one. Shells get their claude
	** command first; its clock starts when it is typed. */
	for (k = 0; k < n; k++)
		if (r[k].mode == RV_SHELL)
		{
			int tl = revive_type_launch(&r[k]);

			if (tl == 0)
			{
				r[k].deadline = wall_ms() + step;
				continue;
			}
			rv_say(&r[k], json, "failed", tl == -2 ? say_code[SAY_INTERRUPTED]
			       : "relaunch_failed", "revived as %s in %s, but claude%s%s "
			       "%s; resume by hand: claude --resume %s", r[k].as,
			       r[k].cwd, r[k].aname[0] ? " " : "", r[k].aname, tl == -2 ? "was not started: a "
			       "signal came first" : "could not be started", r[k].sid);
			r[k].mode = RV_PLAIN;
			bad++;
		}
	for (k = 0; k < n; k++)
	{
		struct hrec *h = &r[k];
		const char *msg = getenv("DCH_REVIVE_MSG");
		const char *code, *res;
		char text[1200];

		why = NULL;
		if (h->mode != RV_ARGV && h->mode != RV_SHELL)
			continue;
		if (nomsg)
		{
			rv_say(h, json, "ok", "", "revived as %s in %s, claude %s%s"
			       "resumed %s; resume message not sent (--no-message)",
			       h->as, h->cwd, h->aname, h->aname[0] ? " " : "",
			       h->sid);
			continue;
		}
		rv_text(h, "claude --resume", text, sizeof text);
#ifdef HAVE_LIBGHOSTTY_VT
		json_phase(h->name, "resuming", json);
		code = "";
		why = revive_message(h, msg && *msg ? msg : text, &code);
		bad += why != NULL;
		res = why ? "failed" : "ok";
#else
		(void)msg;
		why = "dch-lite has no terminal mirror to see the composer";
		code = "no_screen";	/* revived and resumed: still ok */
		res = "ok";
#endif
		rv_say(h, json, res, code,
		       "revived as %s in %s, claude %s%sresumed %s; resume "
		       "message %s%s%s", h->as, h->cwd, h->aname,
		       h->aname[0] ? " " : "", h->sid, why ? "NOT sent (" : "sent",
		       why ? why : "", why ? ")" : "");
	}
	hrec_free(r, n);
	free(held.v);
	return bad ? 1 : 0;
}

/* ---- --pin, --unpin, --forget (#052) ------------------------------- */

enum { HV_PIN, HV_UNPIN, HV_FORGET };

/* One result line; c counts ok, skipped, failed for the --json summary.
** Text: `<name>: <detail>` on ok, `<name>: failed — <detail>`; a skip
** (--forget --all) says nothing, its count goes in the closing line. */
static void
hv_say(const char *name, const char *res, const char *code,
       const char *detail, const char *sid, int json, int *c)
{
	c[*res == 'o' ? 0 : *res == 's' ? 1 : 2]++;
	if (json)
		json_final(name, NULL, NULL, res, code, detail, sid);
	else if (*res == 'o')
		printf("%s: %s\n", name, detail);
	else if (*res == 'f')
		printf("%s: failed — %s\n", name, detail);
}

/* Remove one record, its pin and its manual group. 0, or -1 with errno. */
static int
hv_forget(const char *dir, const struct hrec *r)
{
	char p[1400];

	snprintf(p, sizeof p, "%s/%s.pin", dir, r->file);
	if (unlink(p) < 0 && errno != ENOENT)
		return -1;
	snprintf(p, sizeof p, "%s/%s.group", dir, r->file);	/* #714 */
	if (unlink(p) < 0 && errno != ENOENT)
		return -1;
	snprintf(p, sizeof p, "%s/%s.json", dir, r->file);
	return unlink(p) < 0 && errno != ENOENT ? -1 : 0;
}

/* `--pin|--unpin <name>...`, `--forget <name>... [-f]`, `--forget --all`
** (names NULL). A pin is an empty <file>.pin beside the record, keyed by
** the name, never touched by the master: it outlives every rewrite, a
** record that has one is never pruned, and --forget refuses it without
** -f. A live session's record is never forgotten: its master would write
** it back. Matching is --revive's (rec_arg): an ambiguous argument
** touches nothing, one that matches nothing is never ok. */
static int
do_pin_verb(char **names, int nn, int mode, int force, int json)
{
	struct hrec *r;
	int n = history_load(&r), j, k, f, fd, perr, hit, c[3] = {0, 0, 0};
	int kp = 0, kl = 0;
	char dir[1024], cb[256], p[1400];
	const char *cn;

	if (dch_history_dir(dir, sizeof dir, sock_dir, 0) < 0)
		dir[0] = '\0';	/* no records: history_load found none */
	for (k = 0; !names && k < n; k++)
		if (name_live(r[k].file))
		{
			kl++;
			hv_say(r[k].name, "skipped", "live", "session is live",
			       r[k].sid, json, c);
		}
		else if (r[k].pinned)
		{
			kp++;
			hv_say(r[k].name, "skipped", "pinned", "pinned", r[k].sid,
			       json, c);
		}
		else if (hv_forget(dir, &r[k]) < 0)
			hv_say(r[k].name, "failed", "io_error", strerror(errno),
			       r[k].sid, json, c);
		else
			hv_say(r[k].name, "ok", "", "forgotten", r[k].sid, json, c);
	for (j = 0; names && j < nn; j++)
	{
		int byfile;
		const char *why = rec_arg(names[j], r, n, cb, sizeof cb, &cn,
		                          &byfile);

		/* ambiguous: nothing touched, not even a stray pin */
		if (why)
		{
			snprintf(p, sizeof p, AMBIGUOUS_FMT, names[j]);
			hv_say(names[j], "failed", why, *why == 'a' ? p : "no "
			       "history for this session", "", json, c);
			continue;
		}
		for (hit = perr = 0, f = -1, k = 0; k < n; k++)
		{
			if (!rec_hit(&r[k], names[j], cn, byfile))
				continue;
			hit++;
			if (f < 0)
				f = k;	/* the newest record: its sid */
			/* every record of the name, the ones a cold start moved
			** aside too: the pin goes beside each */
			snprintf(p, sizeof p, "%s/%s.pin", dir, r[k].file);
			if (mode == HV_PIN && (fd = open(p, O_WRONLY | O_CREAT |
			                                 O_NOFOLLOW, 0600)) >= 0)
				close(fd);
			else if (mode == HV_PIN)
				perr = errno;
			else if (mode == HV_UNPIN && unlink(p) < 0 && errno != ENOENT)
				perr = errno;
			if (mode != HV_FORGET)
				continue;
			if (name_live(r[k].file))
				hv_say(r[k].name, "failed", "live", "session is live",
				       r[k].sid, json, c);
			else if (r[k].pinned && !force)
				hv_say(r[k].name, "failed", "pinned", "pinned (-f "
				       "forgets it anyway)", r[k].sid, json, c);
			else if (hv_forget(dir, &r[k]) < 0)
				hv_say(r[k].name, "failed", "io_error",
				       strerror(errno), r[k].sid, json, c);
			else
				hv_say(r[k].name, "ok", "", "forgotten", r[k].sid,
				       json, c);
		}
		/* a pin left without its record: unpinning it is a hit */
		snprintf(p, sizeof p, "%s/%s.pin", dir, cn);
		if (mode == HV_UNPIN && dir[0] && unlink(p) == 0)
			hit += !hit;
		else if (mode == HV_UNPIN && dir[0] && errno != ENOENT)
			perr = errno;
		if ((mode == HV_UNPIN && (hit || perr)) || (mode == HV_PIN && hit))
		{
			if (perr)
				hv_say(names[j], "failed", "io_error", strerror(perr),
				       f >= 0 ? r[f].sid : "", json, c);
			else
				hv_say(names[j], "ok", "", mode == HV_PIN ? "pinned"
				       : "unpinned", f >= 0 ? r[f].sid : "", json, c);
		}
		else if (!hit)
			hv_say(names[j], "failed", "not_found", "no history for "
			       "this session", "", json, c);
	}
	if (json)
		printf("{\"ok\":%d,\"skipped\":%d,\"failed\":%d}\n", c[0], c[1],
		       c[2]);
	else if (!names)
		printf("forgot %d (%d pinned, %d live kept)\n", c[0], kp, kl);
	hrec_free(r, n);
	return c[2] ? 1 : 0;
}

/* `--group-set <name> <group>|--auto [--json]` (#714): store the config
** group's own spelling (matched ignoring case) as the session's manual
** group, or drop it (g NULL). A session is one running or with a record.
** --json: {"name","group","result","reason"}, group the stored one or null.
** 0, or 1 failed. */
static int
do_group_set_verb(const char *name, const char *g, int json)
{
	struct pkgrps gs;
	struct hrec *r;
	char cb[256];
	const char *why = "", *what = "";
	int n, k, gi = -1;

	pk_groups(&gs);
	for (k = 0; k < gs.n; k++)
		if (gs.g[k].mode == 1)
			regfree(&gs.g[k].re);
	n = history_load(&r);
	canon_name(name, cb, sizeof cb);
	for (k = 0; k < n && strcmp(r[k].name, name) && strcmp(r[k].file, cb);
	     k++)
		;
	hrec_free(r, n);
	if (k == n && !name_live(name))
		why = "no_session", what = "no such session";
	else if (g && (gi = pk_group_named(&gs, g)) < 0)
		why = "no_group", what = "no such group in the config";
	else if (group_manual_put(name, gi >= 0 ? gs.g[gi].name : NULL) < 0)
		why = "io_error", what = strerror(errno);
	if (json)
	{
		fputs("{\"name\":", stdout);
		put_json_str(name);
		fputs(",\"group\":", stdout);
		if (gi >= 0 && !*why)
			put_json_str(gs.g[gi].name);
		else
			fputs("null", stdout);
		printf(",\"result\":\"%s\",\"reason\":\"%s\"}\n", *why ? "failed"
		       : "ok", why);
	}
	else if (*why)
		printf("%s: failed — %s\n", name, what);
	else
		printf("%s: group %s\n", name, gi >= 0 ? gs.g[gi].name
		       : "auto (by pattern)");
	return *why ? 1 : 0;
}

/* #716: rewrite the config's `group` and `group_color` lines named old
** (ignoring case) to nw, every other byte of the file as it was; a temp
** file renamed over it, as config_set does. *gl: the `group` lines hit;
** with none nothing is replaced. 0, or -1 with errno. */
static int
group_cfg_rename(const char *old, const char *nw, int *gl)
{
	char path[1024], tmp[1100], *rp, *cut, *line = NULL;
	size_t lcap = 0, ol = strlen(old), nl;
	int fd, ok, e = 0, mode = 0644, k;
	ssize_t ll;
	struct stat st;
	FILE *in, *out;
	static const char *const keys[2] = { "group", "group_color" };

	*gl = 0;
	if (!dch_config_path(path, sizeof path))
		return errno = ENOENT, -1;
	if ((rp = realpath(path, NULL)))
		snprintf(path, sizeof path, "%s", rp);
	free(rp);
	if (!(in = fopen(path, "r")))
		return errno == ENOENT ? 0 : -1;	/* no file: no group line */
	if (stat(path, &st) == 0)
		mode = st.st_mode & 07777;
	snprintf(tmp, sizeof tmp, "%s.%ld.tmp", path, (long)getpid());
	if ((fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW,
	               0600)) < 0 || !(out = fdopen(fd, "w")))
	{
		e = errno;
		fclose(in);
		if (fd >= 0)
			close(fd), unlink(tmp);
		errno = e;
		return -1;
	}
	fchmod(fd, (mode_t)mode);
	while ((ll = getline(&line, &lcap, in)) > 0)
	{
		char *v = NULL;

		if (!(cut = strdup(line)))
			break;
		for (k = 0; k < 2 && !(v = config_line(cut, keys[k])); k++)
			;
		/* the name: up to the value's first '=', trailing blanks off */
		rp = v ? strchr(v, '=') : NULL;
		for (nl = rp ? (size_t)(rp - v) : 0; nl && (v[nl - 1] == ' ' ||
		     v[nl - 1] == '\t'); nl--)
			;
		if (rp && nl == ol && !strncasecmp(v, old, ol))
		{
			size_t off = (size_t)(v - cut);

			fwrite(line, 1, off, out);
			fputs(nw, out);
			fwrite(line + off + nl, 1, (size_t)ll - off - nl, out);
			*gl += k == 0;
		}
		else
			fwrite(line, 1, (size_t)ll, out);
		free(cut);
	}
	/* ll > 0 here: the strdup failed */
	ok = !(ll > 0 || ferror(in));
	free(line);
	fclose(in);
	if (!ok)
		e = EIO;
	else if (fflush(out) != 0 || fsync(fd) != 0)
		ok = 0, e = errno;
	if (fclose(out) != 0 && ok)
		ok = 0, e = errno;
	if (ok && *gl && rename(tmp, path) < 0)
		ok = 0, e = errno;
	if (!ok || !*gl)
		unlink(tmp);
	errno = e;
	return ok ? 0 : -1;
}

/* `--group-rename <old> <new> [--json]` (#716): the config lines first (a
** failure there leaves every assignment as it was), then each <canon>.group
** whose value is old, ignoring case. A .group that fails to move leaves
** the ones before it on the new name, which the config already has.
** --json: {"old","new","moved","result","reason"}. 0, or 1 failed. */
static int
do_group_rename_verb(const char *old, const char *nw, int json)
{
	struct pkgrps gs;
	char dir[1024], v[256], stem[1024];
	const char *why = "", *what = "";
	struct dirent *de;
	int k, o, gl = 0, moved = 0;
	size_t n = strlen(nw);
	DIR *d;

	pk_groups(&gs);
	for (k = 0; k < gs.n; k++)
		if (gs.g[k].mode == 1)
			regfree(&gs.g[k].re);
	o = pk_group_named(&gs, old);
	if (!n || n > 32 || strchr(nw, '=') || group_name_bad(nw, n))
		why = "bad_name", what = "not a usable group name";
	else if (o < 0)
		why = "no_group", what = "no such group in the config";
	else if ((k = pk_group_named(&gs, nw)) >= 0 && k != o)
		why = "exists", what = "the new name is already a group";
	else if (group_cfg_rename(gs.g[o].name, nw, &gl) < 0)
		why = "io_error", what = strerror(errno);
	else if (!gl)	/* the built-in Sidekicks: no line to rename */
		why = "no_group", what = "no such group in the config";
	if (!*why && dch_history_dir(dir, sizeof dir, sock_dir, 0) == 0 &&
	    (d = opendir(dir)))
	{
		while ((de = readdir(d)))
		{
			n = strlen(de->d_name);
			if (n < 7 || strcmp(de->d_name + n - 6, ".group"))
				continue;
			snprintf(stem, sizeof stem, "%.*s", (int)n - 6, de->d_name);
			if (group_manual_get(stem, v, sizeof v) < 0 ||
			    strcasecmp(v, gs.g[o].name))
				continue;
			if (group_manual_put(stem, nw) < 0)
				why = "io_error", what = strerror(errno);
			else
				moved++;
		}
		closedir(d);
	}
	if (json)
	{
		fputs("{\"old\":", stdout);
		put_json_str(old);
		fputs(",\"new\":", stdout);
		put_json_str(nw);
		printf(",\"moved\":%d,\"result\":\"%s\",\"reason\":\"%s\"}\n",
		       moved, *why ? "failed" : "ok", why);
	}
	else if (*why)
		printf("%s: failed — %s\n", old, what);
	else
		printf("%s: renamed to %s (%d moved)\n", old, nw, moved);
	return *why ? 1 : 0;
}

/* The master pass's word on one session: rc is do_restart_verb's, or -1
** for one --all leaves alone (already current), -2 for a master newer
** than this dch (skipped by --all, refused by a named restart; a stderr
** note in text). Text says only a restart,
** as it always has (the failures are on stderr); --json says every one,
** as {"name","phase":"master","result","reason","detail","session_id":""}.
** all: --all, where a missing sidecar is skipped, not failed. */
static void
master_print(const char *name, int rc, int all, int json)
{
	char d[160];

	if (rc == -2)
	{
		/* Text: a one-line stderr note, stdout stays silent as for a
		** current one. */
		const char *v = session_version(name);

		snprintf(d, sizeof d, "on dch %s, newer than this dch %s; -f "
		         "moves it down", v ? v : "?", DCH_VERSION);
		if (!json)
			fprintf(stderr, "dch: %s: %s\n", name, d);
		else
			json_final(name, "phase", "master", all ? "skipped"
			           : "failed", "newer", d, "");
		return;
	}
	if (!json)
	{
		if (rc == 0)
			printf("%s: restarted on dch %s\n", name, DCH_VERSION);
		return;
	}
	snprintf(d, sizeof d, "%s dch %s", rc == 0 ? "restarted on"
	         : "already on", DCH_VERSION);
	json_final(name, "phase", "master", rc == 0 ? "ok"
	           : rc < 0 || (rc == 3 && all) ? "skipped" : "failed",
	           rc == 0 ? "" : rc < 0 ? "current" : rc == 2 ? "no_session"
	           : rc == 3 ? "no_sidecar" : "restart_failed",
	           rc <= 0 ? d : rc == 2 ? "no such session" : rc == 3
	           ? "version sidecar missing, age unknown (see stderr)"
	           : "not restarted (see stderr)", "");
}

/* ---- dch --xray (#120, XR1b) ----------------------------------------- */

/* The one ring client (XR1a's MSG_RING_READ, dtach.h): every record from the
** head to the tail as it stood at the first reply, in DCH_RING_READ_MAX
** replies, handed to a callback one at a time. Only one reply is ever held
** (3.8's 16 MB, whatever xray_ring is). */
#define RING_BUSY_TRIES 50
/* Replies per walk: a real master fills each but the last to within one
** record of DCH_RING_READ_MAX, so RING_MAX (plus the last reply's overshoot)
** takes about 19; a peer that trickles a record at a time is cut off. */
#define RING_REPLIES_MAX 64

struct ring_snap
{
	unsigned status;	/* DCH_RING_S_* of every reply, or'ed */
	uint32_t epoch;
	char sid[18];
	int seqgap;		/* a later reply did not start where we asked */
	uint64_t bytes;		/* record bytes handed over, headers included */
	uint64_t head;		/* the first reply's head_seq (#136) */
	uint64_t tail;		/* and its tail_seq (#140) */
	uint64_t end;		/* past the last record read (#173) */
	int woke;		/* a MSG_RING_WAKE came in mid-read (#136) */
};

/* x and its text live until the call returns. */
typedef void (*ring_rec_fn)(void *ctx, const struct xr_rec *x);

static uint64_t
le64(const unsigned char *p)
{
	uint64_t v = 0;
	int k;

	for (k = 7; k >= 0; k--)
		v = v << 8 | p[k];
	return v;
}

/* Over an open control connection s. fn NULL: the header only
** (DCH_RING_F_HDR; a 1.43.0 master's records are dropped unread). 0, rs
** filled; -1 the master hung up (EOF or a reset at any point: the session
** is gone, as when nothing listens); -2 the master does not answer the op
** (it predates #119: silence, or DCH_ST_UNSUP); -3 a
** malformed or failed reply, one over DCH_RING_READ_MAX record bytes, or a
** later one that does not move past seq (a hostile master never holds the
** read); -4 the ring was cleared mid-read (the caller starts over).
** ring_fetch_rd: on the caller's reader, which keeps frames that came in
** behind the reply (a follower's next wake), with DCH_RING_F_* flags.
** at: NULL from the head; else on from at's end, every reply held to at's
** epoch, one that does not start there a seqgap (#173). */
static int
ring_fetch_rd(int s, struct ctl_reader *rd, int flags,
              const struct ring_snap *at, struct ring_snap *rs,
              ring_rec_fn fn, void *ctx)
{
	unsigned char req[13], payload[PKT_MAX], type, hdr[DCH_RING_HDR_LEN];
	unsigned char *buf = NULL;
	size_t bl, bcap = 0;
	unsigned int len;
	uint64_t seq = 0, first, tail0 = 0;
	uint32_t count, max = DCH_RING_READ_MAX;
	long long wl;
	int rc, k, tries = 0, replies = 0, have_hdr, ret = 0;

	memset(rs, 0, sizeof *rs);
	if (at)
	{
		seq = rs->end = at->end;
		rs->epoch = at->epoch;
	}
	for (;;)
	{
		for (k = 0; k < 8; k++)
			req[k] = (unsigned char)(seq >> (8 * k));
		for (k = 0; k < 4; k++)
			req[8 + k] = (unsigned char)(max >> (8 * k));
		req[12] = (unsigned char)((fn ? 0 : DCH_RING_F_HDR) | flags);
		send_ctl(s, MSG_RING_READ, req, sizeof req);
		have_hdr = 0;
		bl = 0;
		for (;;)
		{
			rc = ctl_next_frame(s, rd, CTL_IDLE_MS, &type, payload, &len);
			if (rc <= 0)
			{
				ret = rd->eof ? -1 : replies || rd->got_any ? -3 : -2;
				goto out;
			}
			if (type == MSG_RING_HDR && len == DCH_RING_HDR_LEN)
			{
				memcpy(hdr, payload, sizeof hdr);
				have_hdr = 1;
			}
			else if (type == MSG_READ_DATA && have_hdr && len)
			{
				if (bl + len > DCH_RING_READ_MAX)
				{
					ret = -3;	/* past S10's reply bound */
					goto out;
				}
				if (!fn)
				{
					bl += len;	/* header only: never kept */
					continue;
				}
				if (bl + len > bcap)
				{
					size_t nc = bcap ? bcap : 65536;
					unsigned char *nb;

					while (nc < bl + len)
						nc *= 2;
					if (!(nb = realloc(buf, nc)))
					{
						ret = -3;
						goto out;
					}
					buf = nb;
					bcap = nc;
				}
				memcpy(buf + bl, payload, len);
				bl += len;
			}
			else if (type == MSG_READ_END || type == MSG_ACK)
				break;
			else if (type == MSG_RING_WAKE)
				rs->woke = 1;	/* the ring moved past this read */
			else
			{
				ret = -3;
				goto out;
			}
		}
		if (type == MSG_ACK || len == DCH_ST_UNSUP)
		{
			ret = -2;
			goto out;
		}
		if (len == DCH_ST_BUSY && ++tries < RING_BUSY_TRIES)
		{
			poll(NULL, 0, 20);
			continue;
		}
		if (len != DCH_ST_OK || !have_hdr)
		{
			ret = -3;
			goto out;
		}
		if (++replies > RING_REPLIES_MAX)
		{
			ret = -3;
			goto out;
		}
		first = le64(hdr + 17);
		count = (uint32_t)hdr[25] | (uint32_t)hdr[26] << 8 |
		        (uint32_t)hdr[27] << 16 | (uint32_t)hdr[28] << 24;
		if (replies == 1)
		{
			if (!at)
				rs->epoch = le64(hdr + 29) & 0xffffffffu;
			memcpy(rs->sid, hdr + 33, 17);
			rs->sid[17] = '\0';
			rs->tail = tail0 = le64(hdr + 9);
			rs->head = le64(hdr + 1);
		}
		if (replies > 1 || at)
		{
			if ((le64(hdr + 29) & 0xffffffffu) != rs->epoch)
			{
				ret = -4;	/* cleared mid-read: none of it stands */
				goto out;
			}
			/* the first read asks from 0 and lands on the head; a
			** later one that lands elsewhere lost records */
			if ((hdr[0] & DCH_RING_S_RANGE) || first != seq)
				rs->seqgap = 1;
			if (count && first + count <= seq)
			{
				ret = -3;	/* no progress: never asked again */
				goto out;
			}
		}
		rs->status |= hdr[0] & (unsigned)~DCH_RING_S_RANGE;
		if (!fn || (hdr[0] & DCH_RING_S_OFF))
			break;
		/* this reply's records, bounds-checked, one at a time */
		if ((wl = xr_ring_walk(buf, bl, first, count, fn, ctx)) < 0)
		{
			ret = -3;	/* a torn record: never skipped */
			goto out;
		}
		rs->bytes += (uint64_t)wl;
		rs->end = first + count;
		if (rs->bytes > (uint64_t)RING_MAX + DCH_RING_READ_MAX)
		{
			ret = -3;	/* more than any ring holds, plus a reply */
			goto out;
		}
		/* up to the first reply's tail: a flooding shell is never
		** chased, so the read ends within about one ring's bytes */
		if (!count || first + count >= tail0)
			break;
		seq = first + count;
	}
out:
	free(buf);
	return ret;
}

static int
ring_fetch_fd(int s, struct ring_snap *rs, ring_rec_fn fn, void *ctx)
{
	struct ctl_reader r = {0};

	return ring_fetch_rd(s, &r, 0, NULL, rs, fn, ctx);
}

/* ring_fetch_fd on a connection of its own; -1 nothing listens, or the
** master hung up. */
static int
ring_fetch(const char *path, struct ring_snap *rs, ring_rec_fn fn,
           void *ctx)
{
	int s, rc;

	memset(rs, 0, sizeof *rs);
	if ((s = control_connect_path(path)) < 0)
		return -1;
	rc = ring_fetch_fd(s, rs, fn, ctx);
	close(s);
	return rc;
}

/* After a ring read, the current primary screen (7.3, #140): its rows, soft
** wraps joined, to fn as output records with seqs from the ring's tail on,
** past the seam xr_shell_screen draws in sh (#171). The alt screen
** (DCH_ST_ALT) and a master before #140 (DCH_ST_ERR) give nothing: the
** answer is the ring's alone, never an error. 1 when screen rows were lost:
** no answer within ms, a hang-up, busy, or a reply past the master's cap,
** whose kept tail starts inside a row (maybe inside a character): that row
** is dropped. Rows that scroll into the ring between its read and the
** screen's are on neither (QA 1.54.0 LOW-2): after each screen read the
** ring is read on from where it ended, those rows to fn, and the screen
** again, until the ring stood still across one; XR_SEAM_TRIES times, then
** a header check alone, and rows lost when it moved still (#173). */
#define XR_SCREEN_CAP (2u << 20)	/* the master's MSG_READ cap */
#define XR_SEAM_TRIES 3
static int
ring_screen(const char *path, const struct ring_snap *rs, struct xr_shell *sh,
            ring_rec_fn fn, void *ctx, int ms)
{
	struct ring_snap at = *rs, cu;
	struct ctl_reader r;
	struct xr_rec x;
	char *buf, *l, *nl;
	int n, st, s, fr, tries, seam = 0;

	if (rs->status & (DCH_RING_S_OFF | DCH_RING_S_PAUSED))
		return 0;
	if (ms <= 0 || !(buf = malloc(XR_SCREEN_CAP + 1)))
		return 1;
	for (tries = 0;; tries++)
	{
		n = fetch_screen(path, buf, XR_SCREEN_CAP, ms, 0,
		                 DCH_READ_F_PRIMARY, &st);
		if (st != DCH_ST_OK && st != DCH_ST_TRUNC)
			break;	/* no rows (alt, a master before #140) or lost */
		fr = -1;
		if ((s = control_connect_path(path)) >= 0)
		{
			memset(&r, 0, sizeof r);
			fr = ring_fetch_rd(s, &r, 0, &at, &cu,
			                   tries < XR_SEAM_TRIES ? fn : NULL, ctx);
			close(s);
		}
		if (fr == 0 && !cu.seqgap && cu.tail == at.end)
			break;
		if (fr != 0 || cu.seqgap || tries == XR_SEAM_TRIES)
		{
			seam = 1;
			break;
		}
		at.end = cu.end;
	}
	xr_shell_screen(sh);
	memset(&x, 0, sizeof x);
	x.seq = at.end;
	x.kind = RING_K_OUTPUT;
	x.t = (uint32_t)time(NULL);
	l = buf;
	if (st == DCH_ST_TRUNC && n > 0)
		l = (nl = memchr(buf, '\n', (size_t)n)) ? nl + 1 : buf + n;
	for (; n > 0 && l < buf + n; l = nl + 1)
	{
		if (!(nl = memchr(l, '\n', (size_t)(buf + n - l))))
			nl = buf + n;
		if (nl == l)
			continue;	/* blank rows never enter the ring either */
		x.text = l;
		x.len = (size_t)(nl - l);
		fn(ctx, &x);
		x.seq++;
	}
	free(buf);
	return seam || st < 0 || st == DCH_ST_BUSY || st == DCH_ST_TRUNC;
}

/* The live Claude under a session's child, as --ls-json joins it: exactly
** one record, uuid-shaped. 1 with *c, else 0. ci: the MSG_CMD answer. */
static int
xr_live_claude(const struct cmd_info *ci, struct crec *c)
{
	return ci->pid > 0 && strcmp(ci->state, "held") != 0 &&
	       claude_find(ci->pid, 1, c) == 1 && xr_uuid_shaped(c->sid);
}

/* <cfg> of a live Claude: its record's <cfg>/sessions/<pid>.json. */
static void
xr_crec_cfg(const struct crec *c, char *cfg, size_t cfgsz)
{
	char *s;
	int k;

	snprintf(cfg, cfgsz, "%s", c->rec);
	for (k = 0; k < 2 && (s = strrchr(cfg, '/')); k++)
		*s = '\0';
	if (k < 2)
		cfg[0] = '\0';
}

/* Why the last xr_cx_lookup gave no rollout or a cut one (#656):
** "corrupt" (a bad or truncated frame), "range" (the copy hit
** xr_lim.bytes); else NULL. */
static const char *xr_cx_why;

/* fd's zstd frames into tfd, streamed, at most cap bytes out: 0, 1 a bad
** or truncated frame, 2 a local failure; *n the bytes written, *cut set
** when the cap stopped it. */
static int
xr_zst_copy(int fd, int tfd, uint64_t cap, uint64_t *n, int *cut)
{
	size_t isz = ZSTD_DStreamInSize(), osz = ZSTD_DStreamOutSize(), r = 1;
	ZSTD_DStream *z = ZSTD_createDStream();
	char *ib = malloc(isz), *ob = malloc(osz);
	int bad = !z || !ib || !ob || ZSTD_isError(ZSTD_initDStream(z)) ? 2 : 0;
	ssize_t got = 0;

	while (!bad && !*cut && (got = read(fd, ib, isz)) != 0)
	{
		ZSTD_inBuffer in = {ib, 0, 0};

		if (got < 0 && errno == EINTR)
			continue;
		if (got < 0)
			bad = 1;
		else
			in.size = (size_t)got;
		while (!bad && !*cut && in.pos < in.size)
		{
			ZSTD_outBuffer out = {ob, osz, 0};
			size_t w = 0;
			ssize_t wr;

			if (ZSTD_isError(r = ZSTD_decompressStream(z, &out, &in)))
				bad = 1;
			else if (out.pos > cap - *n)
			{
				out.pos = (size_t)(cap - *n);
				*cut = 1;
			}
			while (!bad && w < out.pos)
				if ((wr = write(tfd, ob + w, out.pos - w)) > 0)
					w += (size_t)wr;
				else if (wr < 0 && errno != EINTR)
					bad = 2;
			*n += w;
		}
	}
	if (!bad && !*cut && r != 0)
		bad = 1;	/* the input ended inside a frame */
	ZSTD_freeDStream(z);
	free(ib);
	free(ob);
	return bad;
}

/* The copy cache's bound (#656): in dir, drop every copy and stray
** .dec.* of ours unused for 24 h (a copy's mtime is its last use), then
** the oldest copies past 4 or while the copies' bytes (keep's too) exceed
** cap (the decode's own cap, so 4 huge copies can't fill $TMPDIR). keep
** (the one in use) is counted, never dropped. */
static void
xr_zst_prune(const char *dir, const char *keep, uint64_t cap)
{
	time_t now = time(NULL);
	int pass;

	for (pass = 0; pass < 64; pass++)	/* one oldest dropped per pass */
	{
		DIR *d = opendir(dir);
		struct dirent *de;
		struct stat s;
		char p[1300], oldest[1300] = "";
		time_t om = 0;
		int copies = 1;	/* keep */
		uint64_t bytes = 0;
		size_t l;

		if (!d)
			return;
		if (stat(keep, &s) == 0)
			bytes = (uint64_t)s.st_size;
		while ((de = readdir(d)))
		{
			l = strlen(de->d_name);
			if ((strncmp(de->d_name, ".dec.", 5) &&
			     (l < 7 || strcmp(de->d_name + l - 6, ".jsonl") ||
			      !isxdigit((unsigned char)de->d_name[0]))) ||
			    snprintf(p, sizeof p, "%s/%s", dir, de->d_name) >=
			    (int)sizeof p || !strcmp(p, keep) || lstat(p, &s) < 0 ||
			    !S_ISREG(s.st_mode) || s.st_uid != getuid())
				continue;
			if (now - s.st_mtime > 24 * 3600)
			{
				(void)unlink(p);
				continue;
			}
			if (de->d_name[0] == '.')
				continue;	/* a decode under way elsewhere */
			copies++;
			bytes += (uint64_t)s.st_size;
			if (!oldest[0] || s.st_mtime < om)
			{
				snprintf(oldest, sizeof oldest, "%s", p);
				om = s.st_mtime;
			}
		}
		closedir(d);
		if ((copies <= 4 && bytes <= cap) || !oldest[0])
			return;
		(void)unlink(oldest);
	}
}

/* path (a .zst rollout, *st its stat) as its decoded copy: path and *st the
** copy's. The copy is cached in $TMPDIR/dch-zst-<uid> (0700) by the .zst's
** identity, so a chapter's anchor (its inode) holds from one run to the
** next; Codex never rewrites a compressed rollout. Bounded by
** xr_zst_prune after each new copy. 0, else -1. */
static int
xr_zst_decode(char *path, size_t pathsz, struct stat *st)
{
	static const char *const whys[] = {"ok", "corrupt", "range"};
	const char *td = getenv("TMPDIR");
	char dir[1100], fin[1300], tmp[1300];
	struct stat ds;
	uint64_t n = 0;
	int k, fd, tfd, bad, cut = 0;

	if (!td || td[0] != '/')
		td = "/tmp";
	if (snprintf(dir, sizeof dir, "%s/dch-zst-%lu", td,
	             (unsigned long)getuid()) >= (int)sizeof dir)
		return -1;
	(void)mkdir(dir, 0700);
	if (lstat(dir, &ds) < 0 || !S_ISDIR(ds.st_mode) ||
	    ds.st_uid != getuid() || (ds.st_mode & 077))
		return -1;
	for (k = 0; k < 3; k++)
	{
		snprintf(fin, sizeof fin, "%s/%llx-%llx-%llx-%llx.%s.jsonl", dir,
		         (unsigned long long)st->st_dev,
		         (unsigned long long)st->st_ino,
		         (unsigned long long)st->st_size,
		         (unsigned long long)st->st_mtime, whys[k]);
		/* a hit's mtime becomes its last use (the key is the .zst's) */
		if (lstat(fin, &ds) == 0 && S_ISREG(ds.st_mode) &&
		    ds.st_uid == getuid() && !(ds.st_mode & 077))
		{
			(void)utimes(fin, NULL);
			break;
		}
	}
	if (k == 3)
	{
		if ((fd = xr_seam_open(path, st)) < 0)
			return -1;
		snprintf(tmp, sizeof tmp, "%s/.dec.XXXXXX", dir);
		if ((tfd = mkstemp(tmp)) < 0)
		{
			close(fd);
			return -1;
		}
		bad = xr_zst_copy(fd, tfd, xr_lim.bytes, &n, &cut);
		close(fd);
		k = bad ? 1 : cut ? 2 : 0;
		snprintf(fin, sizeof fin, "%s/%llx-%llx-%llx-%llx.%s.jsonl", dir,
		         (unsigned long long)st->st_dev,
		         (unsigned long long)st->st_ino,
		         (unsigned long long)st->st_size,
		         (unsigned long long)st->st_mtime, whys[k]);
		if (close(tfd) < 0 || bad == 2 || n == 0 || rename(tmp, fin) < 0 ||
		    lstat(fin, &ds) < 0)
		{
			(void)unlink(tmp);
			xr_cx_why = bad == 1 ? "corrupt" : NULL;
			dch_trace("xray zst: no copy (bad %d, %llu bytes)", bad,
			          (unsigned long long)n);
			return -1;
		}
		xr_zst_prune(dir, fin, xr_lim.bytes);
	}
	if (snprintf(path, pathsz, "%s", fin) >= (int)pathsz)
		return -1;
	xr_cx_why = k ? whys[k] : NULL;
	*st = ds;
	dch_trace("xray zst: copy %s, %llu bytes", whys[k],
	          (unsigned long long)ds.st_size);
	return 0;
}

/* xr_codex_lookup, then a .zst hit as its decoded copy (#656). */
static int
xr_cx_lookup(const char *home, const char *tid, char *path, size_t pathsz,
             struct stat *st)
{
	size_t n;

	xr_cx_why = NULL;
	if (xr_codex_lookup(home, tid, path, pathsz, st) < 0)
		return -1;
	n = strlen(path);
	return n > 4 && !strcmp(path + n - 4, ".zst")
	       ? xr_zst_decode(path, pathsz, st) : 0;
}

/* The live Codex under a session's child (7.4, K9): the shallowest codex,
** its CODEX_HOME (validated before any read: mutant 36) and the one thread
** id dch_codex_snapshot_id's strict rule gives (ambiguous or absent: no
** corpus, never the newest rollout: mutant 35). 1 mapped, -1 a Codex
** with no id, 0 none. Nothing in the Codex dir is ever run. */
struct xr_cx
{
	long pid;
	char home[1400], tid[64], cwd[PATH_MAX];
};

/* An ended Codex's thread and home, from its History record (#655): 1, or
** 0 when the record names none. */
static int
xr_ended_codex(const struct hrec *h, struct xr_cx *x)
{
	memset(x, 0, sizeof *x);
	if (!h->cx[0] || !h->cxhome[0])
		return 0;
	snprintf(x->home, sizeof x->home, "%s", h->cxhome);
	snprintf(x->tid, sizeof x->tid, "%s", h->cx);
	snprintf(x->cwd, sizeof x->cwd, "%s", h->acwd[0] ? h->acwd : h->cwd);
	return 1;
}

/* xr_live_codex for the Codex at pid (#807: session_state_at's) */
static int
xr_codex_at(long pid, struct xr_cx *x)
{
	char sess[600], mk[700], h[1200], **v;
	const char *e, *keep = NULL;
	int k, r, resume = 0;

	memset(x, 0, sizeof *x);
	if ((x->pid = pid) <= 0)
		return 0;
	(void)proc_cwd(x->pid, x->cwd, sizeof x->cwd);
	/* its own CODEX_HOME, else its HOME's .codex, as codex itself reads */
	if (proc_env_value(x->pid, "CODEX_HOME", x->home, sizeof x->home) != 0 ||
	    !x->home[0])
	{
		e = proc_env_value(x->pid, "HOME", h, sizeof h) == 0 && h[0] ? h
		    : getenv("HOME");
		if (!e || snprintf(x->home, sizeof x->home, "%s/.codex", e)
		    >= (int)sizeof x->home)
			x->home[0] = '\0';
	}
	/* a `codex resume <id>` keeps that thread's older snapshot, a
	** `codex resume --last` takes the newest older one (#814) */
	v = proc_argv(x->pid);
	for (k = 1; v && v[k] && !keep; k++)
		if (resume && xr_uuid_shaped(v[k]))
			keep = v[k];
		else
			resume |= !strcmp(v[k], "resume");
	for (k = 1; resume && !keep && v && v[k]; k++)
		if (!strcmp(v[k], "--last"))
			keep = "";
	r = !xr_config_ok(x->home) ||
	    proc_dch_session(x->pid, sess, sizeof sess) != 0 ||
	    codex_snapshot_since(x->home, sess,
	                         proc_env_value(x->pid, "DCH_NATIVE_BRIDGE_ID",
	                                        mk, sizeof mk) == 0 && mk[0]
	                         ? mk : NULL, x->tid, sizeof x->tid, 1,
	                         proc_started(x->pid), keep) != 0 ||
	    !xr_uuid_shaped(x->tid);
	free(v);
	if (r)
	{
		x->tid[0] = '\0';
		return -1;
	}
	return 1;
}

static int
xr_live_codex(const struct cmd_info *ci, struct xr_cx *x)
{
	memset(x, 0, sizeof *x);
	if (ci->pid <= 0 || strcmp(ci->state, "held") == 0)
		return 0;
	return xr_codex_at(dch_codex_below(ci->pid), x);
}

/* The Codex at pid's turn state from its rollout (#807): the last turn
** event_msg in the rollout's newest CODEX_TURN_TAIL bytes, task_started
** (turn_started) "working", task_complete (turn_complete) or turn_aborted
** "idle"; NULL with no mapped thread, no plain .jsonl rollout or no turn
** event there. Approval requests are never persisted in a rollout
** (codex-rs rollout/src/policy.rs), so blocked stays the screen's. The
** rollout's path is kept per pid and its start (a reused pid misses) for
** CODEX_TURN_TTL s, CODEX_TURN_SLOTS of them, a picker's worth (#812):
** the thread lookup stats every shell snapshot. A snapshot an earlier Codex left (dead
** mid-turn, the same session name) is not this one's (#811: xr_codex_at).
** shortcut: a thread resumed (`codex resume <id>`) after its Codex died
** mid-turn has task_started last, working until its next turn event; a
** line past the tail's size hides the event before it (screen then). */
#define CODEX_TURN_TAIL (256 * 1024)
#define CODEX_TURN_TTL 5
#define CODEX_TURN_SLOTS 32
static const char *
codex_turn(long pid)
{
	static struct { long pid; time_t at, start; char path[2048]; }
	    c[CODEX_TURN_SLOTS];
	static const char *const ev[][2] = {
		{"task_started", "working"}, {"turn_started", "working"},
		{"task_complete", "idle"}, {"turn_complete", "idle"},
		{"turn_aborted", "idle"},
	};
	/* a rollout line's own event (#811), not a payload nested deeper */
	const char key[] = "\"type\":\"event_msg\",\"payload\":{\"type\":\"";
	time_t now = time(NULL), start = proc_started(pid);
	struct xr_cx x;
	struct stat st;
	char *buf, *q;
	const char *res = NULL;
	off_t off;
	ssize_t got;
	size_t n = 0, k;
	int i, slot = 0, fd;

	for (i = 0; i < CODEX_TURN_SLOTS && c[i].pid != pid; i++)
		if (c[i].at < c[slot].at)
			slot = i;
	if (i < CODEX_TURN_SLOTS && now - c[i].at <= CODEX_TURN_TTL &&
	    c[i].start == start)
		slot = i;
	else
	{
		slot = i < CODEX_TURN_SLOTS ? i : slot;
		c[slot].pid = pid;
		c[slot].at = now;
		c[slot].start = start;
		c[slot].path[0] = '\0';
		if (xr_codex_at(pid, &x) <= 0 ||
		    xr_codex_lookup(x.home, x.tid, c[slot].path,
		                    sizeof c[slot].path, &st) != 0)
			c[slot].path[0] = '\0';
		n = strlen(c[slot].path);
		if (n > 4 && !strcmp(c[slot].path + n - 4, ".zst"))
			c[slot].path[0] = '\0';	/* archived, never live */
	}
	if (!c[slot].path[0] ||
	    (fd = open(c[slot].path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC)) < 0)
		return NULL;
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
	    !(buf = malloc(CODEX_TURN_TAIL + 1)))
	{
		close(fd);
		return NULL;
	}
	off = st.st_size > CODEX_TURN_TAIL ? st.st_size - CODEX_TURN_TAIL : 0;
	n = 0;
	while (n < CODEX_TURN_TAIL &&
	       (got = pread(fd, buf + n, CODEX_TURN_TAIL - n, off + (off_t)n))
	       != 0)
	{
		if (got < 0 && errno == EINTR)
			continue;
		if (got < 0)
			break;
		n += (size_t)got;
	}
	close(fd);
	buf[n] = '\0';
	/* a JSON string escapes its quotes: the key is a real payload's;
	** the first line of a cut tail is skipped */
	q = off > 0 ? strchr(buf, '\n') : buf;
	while (q && (q = strstr(q, key)))
	{
		q += sizeof key - 1;
		for (k = 0; k < sizeof ev / sizeof ev[0]; k++)
		{
			size_t l = strlen(ev[k][0]);

			if (!strncmp(q, ev[k][0], l) && q[l] == '"')
				res = ev[k][1];
		}
	}
	free(buf);
	return res;
}

enum { XR_NONE, XR_LIVE, XR_ENDED };

struct xr_target
{
	int kind;
	char name[600];		/* the session, host-local */
	char sock[1100];
	char sid[18];		/* resolved by ring session_id: the one to clear */
	const struct hrec *rec;	/* XR_ENDED */
};

static int
xr_no_session(void)
{
	fputs("dch: no such session\n", stderr);
	return 1;
}

/* The live session whose Claude has this id; 1 with t filled. */
static int
xr_by_agent(const char *id, struct xr_target *t)
{
	struct slist sl = {0};
	int k, hit = 0;

	list_sessions(&sl);
	for (k = 0; k < sl.n && !hit; k++)
	{
		struct cmd_info ci;
		struct crec c;

		session_sock_path(sl.v[k], t->sock, sizeof t->sock);
		if (cmd_query(t->sock, &ci) != 0)
			continue;
		if (xr_live_claude(&ci, &c) && strcmp(c.sid, id) == 0)
		{
			snprintf(t->name, sizeof t->name, "%s", sl.v[k]);
			t->kind = XR_LIVE;
			hit = 1;
		}
		cmd_info_free(&ci);
	}
	slist_free(&sl);
	return hit;
}

/* The live session whose ring session_id this is (--clear only): each
** session's header, never its records (7.3: a ring is read only for its
** own <n>). */
static int
xr_by_session_id(const char *id, struct xr_target *t)
{
	struct slist sl = {0};
	int k, hit = 0;

	list_sessions(&sl);
	for (k = 0; k < sl.n && !hit; k++)
	{
		struct ring_snap rs;

		session_sock_path(sl.v[k], t->sock, sizeof t->sock);
		if (ring_fetch(t->sock, &rs, NULL, NULL) == 0 &&
		    strcmp(rs.sid, id) == 0)
		{
			snprintf(t->name, sizeof t->name, "%s", sl.v[k]);
			snprintf(t->sid, sizeof t->sid, "%s", rs.sid);
			t->kind = XR_LIVE;
			hit = 1;
		}
	}
	slist_free(&sl);
	return hit;
}

/* 3.1's resolution. 0 with t; else the exit code, its line printed.
** clear: --clear's, which takes only a live session. The history (*rp,
** *np) loaded here, only when a form needs it: a live name never reads it
** (#858, ~4 ms). The caller frees it. */
#define XR_HIST() (nr < 0 ? (nr = *np = history_load(rp), r = *rp) : r)
static int
xr_resolve(const char *n, struct hrec **rp, int *np, int clear,
           struct xr_target *t)
{
	char cb[256];
	const char *stem, *why;
	struct hrec *r = *rp;
	int byfile, k, nr = *np;

	memset(t, 0, sizeof *t);
	/* INFO-2: an exact live session_id first, then names, so a legacy
	** session named like an id never shadows a live id */
	if (clear && xr_id_shaped(n) && xr_by_session_id(n, t))
		return 0;
	if (xr_uuid_form(n))
	{
		if (xr_by_agent(n, t))
			return 0;
		(void)XR_HIST();
		for (k = 0; !clear && k < nr; k++)
			if (!r[k].live && strcmp(r[k].sid, n) == 0)
			{
				t->kind = XR_ENDED;
				t->rec = &r[k];
				snprintf(t->name, sizeof t->name, "%s", r[k].name);
				return 0;
			}
		return xr_no_session();
	}
	if (xr_record_form(n))
	{
		/* a .json value that is also a session's name: refused */
		(void)XR_HIST();
		if (name_live(n) || ((why = rec_arg(n, r, nr, cb, sizeof cb,
		                                    &stem, &byfile)) &&
		                     *why == 'a'))
		{
			fputs("dch: ambiguous session\n", stderr);
			return 1;
		}
		if (why)
			return xr_no_session();
		/* a record form is History only, so an Ended pane never reads
		** a new ring: a plain shell's <name>.json, which the reused
		** name's session rewrites, answers corpus "none", "ended"
		** (3.1, 7.5, T11); --clear takes no record */
		for (k = 0; k < nr; k++)
			if (rec_hit(&r[k], n, stem, 1))
			{
				if (clear || (r[k].live && r[k].sid[0]))
					break;
				t->kind = XR_ENDED;
				t->rec = &r[k];
				snprintf(t->name, sizeof t->name, "%s", r[k].name);
				return 0;
			}
		return xr_no_session();
	}
	/* an id-shaped name only as listed: a case variant's socket answers
	** for it on macOS (QA 1.45.1 LOW-1) */
	if (name_live(n) && (!xr_label_id_shaped(n, strlen(n)) ||
	                     name_listed(n)))
	{
		t->kind = XR_LIVE;
		snprintf(t->name, sizeof t->name, "%s", n);
		session_sock_path(n, t->sock, sizeof t->sock);
		return 0;
	}
	if (clear)
		return xr_no_session();
	stem = canon_name(n, cb, sizeof cb);
	(void)XR_HIST();
	for (k = 0; k < nr; k++)	/* newest first: the newest ended one */
		if (!r[k].live && rec_hit(&r[k], n, stem, 0))
		{
			t->kind = XR_ENDED;
			t->rec = &r[k];
			snprintf(t->name, sizeof t->name, "%s", r[k].name);
			return 0;
		}
	return xr_no_session();
}

/* #891: a live session's whole Claude read (chapters, refs, label), saved
** as <sock>.xray.state, the key below: the next one-shot of the same bytes
** loads it instead of reading the transcript again (1.3 s on 272 MB, a few
** ms from the file). The key: this build, HOME (the refs' paths), the
** read's limits, the transcript's mtime, device, inode and size, and the
** FNV-1a of its first and last 4 KiB (xr_sst_head): an append, a rewrite,
** a truncate or another file at the path is another key, read whole and
** saved over it. One file per session, at most XR_XRES_MAX, unlinked with
** the session's other sidecars. */
#define XR_XRES_MAX	(64 << 20)
/* #901: "this build" in the keys here and xd_key's is the decoder's: the
** Makefile's cksum of the sources that shape the saved bytes (XR_SRC
** there), not DCH_VERSION, so a release that leaves them alone keeps every
** saved read and decode. A compile without it (the fuzz and analyzer
** ones) keys on the release, as before #901. */
#ifndef XR_SRC_HASH
#define XR_SRC_HASH	DCH_VERSION
#endif
static int xr_sst_head(int fd, uint64_t upto, uint64_t *hl, uint64_t *hh);

static int
xr_xres_key(int fd, const struct stat *st, char *k, size_t cap)
{
	uint64_t hl, hh;
	const char *h = getenv("HOME");
#ifdef __APPLE__
	const struct timespec *mt = &st->st_mtimespec;
#else
	const struct timespec *mt = &st->st_mtim;
#endif

	if (xr_sst_head(fd, (uint64_t)st->st_size, &hl, &hh))
		return -1;
	return snprintf(k, cap, "%s|%s|%llu,%llu,%zu,%zu,%zu|%lld.%09ld|"
	                "%llu,%llu,%llu|%llu,%llu", XR_SRC_HASH, h ? h : "",
	                (unsigned long long)xr_lim.head,
	                (unsigned long long)xr_lim.tail, xr_lim.chunk,
	                xr_lim.line, xr_lim.out, (long long)mt->tv_sec,
	                (long)mt->tv_nsec, (unsigned long long)st->st_dev,
	                (unsigned long long)st->st_ino,
	                (unsigned long long)st->st_size,
	                (unsigned long long)hl,
	                (unsigned long long)hh) >= (int)cap ? -1 : 0;
}

/* file p, ours and at most XR_XRES_MAX: its first max bytes (0: all;
** malloc'd, *n), else NULL */
static char *
xr_file_slurp(const char *p, size_t max, size_t *n)
{
	char *b = NULL;
	struct stat fs;
	size_t got = 0, want;
	ssize_t r;
	int sf;

	if ((sf = open(p, O_RDONLY | O_NOFOLLOW | O_NONBLOCK)) < 0)
		return NULL;
	if (fstat(sf, &fs) == 0 && S_ISREG(fs.st_mode) &&
	    fs.st_uid == geteuid() && fs.st_size > 0 &&
	    fs.st_size <= XR_XRES_MAX &&
	    (want = max && max < (size_t)fs.st_size ? max
	            : (size_t)fs.st_size) > 0 && (b = malloc(want)))
	{
		while (got < want &&
		       ((r = read(sf, b + got, want - got)) > 0 ||
		        (r < 0 && errno == EINTR)))
			got += r > 0 ? (size_t)r : 0;
		if (got != want)
		{
			free(b);
			b = NULL;
		}
	}
	close(sf);
	*n = got;
	return b;
}

/* <sock><suffix>, as xr_file_slurp */
static char *
xr_side_slurp(const char *sock, const char *suffix, size_t *n)
{
	char p[1100];

	return snprintf(p, sizeof p, "%s%s", sock, suffix) >= (int)sizeof p
	       ? NULL : xr_file_slurp(p, 0, n);
}

/* the saved read at sp under key into ch, refs, label: 0, else -1 (ch
** empty, refs as it came) */
static int
xr_xres_load(const char *sp, const char *key, int *capped, char *label,
             size_t labelsz, struct xr_chapters *ch, struct xr_index **refs)
{
	char *b;
	struct xr_index *ix;
	size_t got;
	int rc = -1;

	if (!(b = xr_file_slurp(sp, 0, &got)))
		return -1;
	if ((ix = xr_index_new()))
	{
		if (xr_result_unpack(b, got, key, capped, label, labelsz, ch,
		                     ix) == 0)
		{
			xr_index_free(*refs);
			*refs = ix;
			rc = 0;
		}
		else
			xr_index_free(ix);
	}
	free(b);
	return rc;
}

/* file p replaced whole by what wr writes (0 done): streamed into a
** temporary file (no second copy in memory), renamed over it while sock
** is there (NULL: no socket to outlive); none past XR_XRES_MAX. 0 saved,
** else -1. */
static int
xr_file_stream(const char *p, const char *sock,
               int (*wr)(FILE *f, const void *ctx), const void *ctx)
{
	char tmp[PATH_MAX + 32];
	struct stat st;
	FILE *f;
	int fd, ok;

	if (snprintf(tmp, sizeof tmp, "%s.%ld", p, (long)getpid()) >=
	    (int)sizeof tmp)
		return -1;
	unlink(tmp);
	if ((fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600)) < 0)
		return -1;
	if (!(f = fdopen(fd, "w")))
	{
		close(fd);
		unlink(tmp);
		return -1;
	}
	ok = wr(f, ctx) == 0 && ftello(f) <= XR_XRES_MAX;
	if (fclose(f) != 0 || !ok ||
	    /* gone meanwhile: no sidecar outlives its session */
	    (sock && (stat(sock, &st) != 0 || !S_ISSOCK(st.st_mode))) ||
	    rename(tmp, p) != 0)
	{
		unlink(tmp);
		return -1;
	}
	return 0;
}

/* <sock><suffix>, as xr_file_stream while the socket is there */
static int
xr_side_stream(const char *sock, const char *suffix,
               int (*wr)(FILE *f, const void *ctx), const void *ctx)
{
	char p[1100];

	return snprintf(p, sizeof p, "%s%s", sock, suffix) >= (int)sizeof p
	       ? -1 : xr_file_stream(p, sock, wr, ctx);
}

/* ---- #899: the saved decode (#896's <sock>.xray.dec.<m>), the one-shot's
** and the follow's alike: m the blocks its sinks serve (tasks 1, memory 2,
** schedules 4). A one-shot that reads whole reads with every sink and
** saves XD_ALL, so the next follow, whatever its blocks, starts from it;
** a one-shot that misses its .xray.state resumes from it. The key: this
** build, HOME, the read's limits, m, the config dir and cwd (the memory
** sink's rows), the transcript's device and inode; the file holds the
** offset and xr_sst_head's FNV-1a of the first 4 KiB and of the 4 KiB
** before it: an append resumes, a rewrite or a truncate reads whole. */
#define XD_ALL 7

struct xd
{
	struct xr_claude *d;
	struct xr_index *ix;
	struct xr_tasks *tk;
	struct xr_scheds *sc;
	struct xm_live *xm;
};

static int
xd_key(int m, const char *cfg, const char *cwd, const struct stat *st,
       char *k, size_t cap)
{
	const char *h = getenv("HOME");

	return snprintf(k, cap, "%s|%s|%llu,%llu,%zu,%zu,%zu|%d%d%d|%llu,%llu|"
	                "%s|%s", XR_SRC_HASH, h ? h : "",
	                (unsigned long long)xr_lim.head,
	                (unsigned long long)xr_lim.tail, xr_lim.chunk,
	                xr_lim.line, xr_lim.out, m & 1, (m >> 1) & 1,
	                (m >> 2) & 1, (unsigned long long)st->st_dev,
	                (unsigned long long)st->st_ino, cfg, cwd) >= (int)cap
	       ? -1 : 0;
}

struct xd_w
{
	const char *key;
	uint64_t pre[XR_DEC_PRE];
	const struct xd *x;
};

static uint64_t
xd_mtime(const struct stat *st)
{
#ifdef __APPLE__
	const struct timespec *mt = &st->st_mtimespec;
#else
	const struct timespec *mt = &st->st_mtim;
#endif
	return (uint64_t)mt->tv_sec * 1000000000ull + (uint64_t)mt->tv_nsec;
}

static int
xd_wr(FILE *f, const void *ctx)
{
	const struct xd_w *w = ctx;
	const struct xd *x = w->x;

	if (xr_dec_write(f, w->key, w->pre, x->d, x->ix, x->tk, x->sc) ||
	    xm_live_write(f, x->xm))
		return -1;
	return fwrite("end.", 1, 4, f) == 4 ? 0 : -1;
}

/* x, fd read whole from byte 0, saved as sock's set m under key: the
** offset saved at, else 0 */
static uint64_t
xd_save(const char *sock, int m, const char *key, int fd, const struct xd *x)
{
	struct xd_w w;
	struct stat st;
	char sfx[16];

	if (fstat(fd, &st) != 0 ||
	    (w.pre[0] = xr_claude_next(x->d)) > (uint64_t)st.st_size ||
	    xr_sst_head(fd, w.pre[0], &w.pre[1], &w.pre[2]))
		return 0;
	w.pre[3] = (uint64_t)st.st_size;
	w.pre[4] = xd_mtime(&st);
	snprintf(sfx, sizeof sfx, ".xray.dec.%d", m & XD_ALL);
	w.key = key;
	w.x = x;
	return xr_side_stream(sock, sfx, xd_wr, &w) == 0 ? w.pre[0] : 0;
}

static void
xd_free(struct xd *x)
{
	xr_claude_free(x->d);
	xr_index_free(x->ix);
	xr_tasks_free(x->tk);
	xr_scheds_free(x->sc);
	xm_live_free(x->xm);
	memset(x, 0, sizeof *x);
}

/* sock's set m under key into x (empty), its sinks attached (the memory
** one's rows by q), then fd's bytes past it to size: 0 with *at the saved
** offset, else -1 (x empty). The file at the save: the same size with
** another mtime is a rewrite in place (#891's rule), so read whole;
** larger, an append. The head is checked first: a decode for other bytes
** is never read whole nor unpacked. */
static int
xd_load(const char *sock, int m, const char *key, int fd, uint64_t size,
        uint64_t ino, const struct xm_req *q, struct xd *x, uint64_t *at)
{
	char p[1100], *b;
	struct xr_sink k;
	struct stat fs;
	uint64_t pre[XR_DEC_PRE], hl, hh;
	size_t n, u = 0, w = 0;

	if (snprintf(p, sizeof p, "%s.xray.dec.%d", sock, m & XD_ALL) >=
	    (int)sizeof p || fstat(fd, &fs) != 0 ||
	    !(b = xr_file_slurp(p, 16384, &n)))
		return -1;
	u = xr_dec_pre(b, n, key, pre) == 0 && pre[0] <= size &&
	    ((uint64_t)fs.st_size == pre[3] ? xd_mtime(&fs) == pre[4]
	                                    : (uint64_t)fs.st_size > pre[3]) &&
	    xr_sst_head(fd, pre[0], &hl, &hh) == 0 && hl == pre[1] &&
	    hh == pre[2];
	free(b);
	if (!u || !(b = xr_file_slurp(p, 0, &n)))
		return -1;
	u = 0;
	if ((x->ix = xr_index_new()))
		u = xr_dec_unpack(b, n, key, pre, &x->d, x->ix, &x->tk, &x->sc);
	if (u && (m & 2) && (x->xm = xm_live_new(q)))
		w = xm_live_read(x->xm, b + u, n - u);
	else if (u && !(m & 2))	/* no memory block: none saved (the key) */
		w = 3 * sizeof(uint64_t);
	if (!u || !w || n - u - w != 4 || memcmp(b + u + w, "end.", 4) ||
	    !x->tk != !(m & 1) || !x->sc != !(m & 4) ||
	    pre[0] != xr_claude_next(x->d) || pre[0] > size ||
	    xr_sst_head(fd, pre[0], &hl, &hh) || hl != pre[1] || hh != pre[2])
	{
		free(b);
		xd_free(x);
		return -1;
	}
	free(b);
	xr_index_sink(x->ix, &k);
	xr_claude_refs(x->d, &k, ino, NULL, NULL);
	if (x->tk)
		xr_claude_tasks(x->d, x->tk, ino);
	if (x->sc)
		xr_claude_scheds(x->d, x->sc, ino);
	if (x->xm)
		xm_live_attach(x->xm, x->d, ino);
	if (xr_claude_tail(x->d, fd, pre[0], size) != 0)
	{
		xd_free(x);
		return -1;
	}
	*at = pre[0];
	return 0;
}

/* x's sinks past m's blocks dropped (a decode of more blocks serves a
** follow of fewer) */
static void
xd_keep(struct xd *x, int m, uint64_t ino)
{
	if (!(m & 1) && x->tk)
	{
		xr_claude_tasks(x->d, NULL, ino);
		xr_tasks_free(x->tk);
		x->tk = NULL;
	}
	if (!(m & 4) && x->sc)
	{
		xr_claude_scheds(x->d, NULL, ino);
		xr_scheds_free(x->sc);
		x->sc = NULL;
	}
	if (!(m & 2) && x->xm)
	{
		xr_claude_calls(x->d, NULL, NULL, ino);
		xm_live_free(x->xm);
		x->xm = NULL;
	}
}

/* #898: the memory block's bodies (xm_bodies) as <sock>.xray.mem: loaded
** into an empty c, saved when a print changed them */
static void
xr_mem_load(const char *sock, struct xm_bodies *c)
{
	size_t n;
	char *b;

	if (c && (b = xr_side_slurp(sock, ".xray.mem", &n)))
	{
		xm_bodies_read(c, b, n);
		free(b);
	}
}

struct xr_mem_w
{
	struct xm_bodies *c;
};

static int
xr_mem_wr(FILE *f, const void *ctx)
{
	return xm_bodies_write(f, ((const struct xr_mem_w *)ctx)->c);
}

static void
xr_mem_save(const char *sock, struct xm_bodies *c)
{
	struct xr_mem_w w = { c };

	if (xm_bodies_dirty(c))
		(void)xr_side_stream(sock, ".xray.mem", xr_mem_wr, &w);
}

struct xres_w
{
	const char *key, *label;
	int capped;
	const struct xr_chapters *ch;
	const struct xr_index *ix;
};

static int
xr_xres_wr(FILE *f, const void *ctx)
{
	const struct xres_w *w = ctx;

	return xr_result_write(f, w->key, w->capped, w->label, w->ch, w->ix);
}

/* the read under key as file sp (sock: a live session's, saved only
** while it is there): 0, else -1 */
static int
xr_xres_save(const char *sp, const char *sock, const char *key, int capped,
             const char *label, const struct xr_chapters *ch,
             const struct xr_index *ix)
{
	struct xres_w w = { key, label, capped, ch, ix };

	return xr_file_stream(sp, sock, xr_xres_wr, &w);
}

/* #897: an ended session's saved read, by transcript, in the store
** $XDG_STATE_HOME/dch/xray/ (else ~/.local/state/dch/xray/; 0700, ours):
** <FNV-1a of the transcript's path>.state, its key the path, a newline and
** xr_xres_key's. A hit touches it; a save sweeps the store: a state whose
** transcript is gone (or that this format cannot read) goes, then the
** least recently used until the store is within XR_XSTORE_CAP. */
#define XR_XSTORE_CAP	(256ULL << 20)

/* the store into out (create: made, 0700): 0, 1 not there or not ours
** (only its path in out), -1 no path */
static int
xr_xstore_dir(char *out, size_t cap, int create)
{
	const char *x = getenv("XDG_STATE_HOME"), *h = getenv("HOME");
	char *p;
	int n = x && *x == '/' ? snprintf(out, cap, "%s/dch/xray", x)
	        : h && *h ? snprintf(out, cap, "%s/.local/state/dch/xray", h)
	        : -1;

	if (n < 0 || (size_t)n >= cap)
		return -1;
	for (p = out; create && p; )
	{
		if ((p = strchr(p + 1, '/')))
			*p = '\0';
		(void)mkdir(out, 0700);
		if (p)
			*p = '/';
	}
	return dch_dir_private(out) == 0 ? 0 : 1;
}

/* transcript path's state file into sp: xr_xstore_dir's 0, 1 or -1 */
static int
xr_xstore_path(const char *path, char *sp, size_t cap, int create)
{
	char dir[PATH_MAX];
	unsigned long long h = 1469598103934665603ULL;
	const unsigned char *c;
	int rc = xr_xstore_dir(dir, sizeof dir, create);

	for (c = (const unsigned char *)path; *c; c++)
		h = (h ^ *c) * 1099511628211ULL;
	return rc < 0 || snprintf(sp, cap, "%s/%016llx.state", dir, h) >=
	       (int)cap ? -1 : rc;
}

struct xs_ent
{
	char name[64];
	long long mt;
	unsigned long long sz;
};

static int
xs_older(const void *a, const void *b)
{
	const struct xs_ent *x = a, *y = b;

	return x->mt < y->mt ? -1 : x->mt > y->mt;
}

/* the store swept: states of gone transcripts, then the oldest past the
** cap (DCH_XRAY_STORE_CAP lowers it, tests only) */
static void
xr_xstore_sweep(void)
{
	char dir[PATH_MAX], p[PATH_MAX + 80], key[4096], *b, *nl;
	unsigned long long cap = XR_XSTORE_CAP, tot = 0, c;
	struct xs_ent *v = NULL, *nv;
	size_t n = 0, vcap = 0, i, got, len;
	struct dirent *e;
	struct stat st;
	const char *ev = getenv("DCH_XRAY_STORE_CAP");
	DIR *d;

	if (ev && (c = strtoull(ev, NULL, 10)) > 0 && c < cap)
		cap = c;
	if (xr_xstore_dir(dir, sizeof dir, 0) != 0 || !(d = opendir(dir)))
		return;
	while ((e = readdir(d)))
	{
		len = strlen(e->d_name);
		if (len < 7 || len >= sizeof v->name ||
		    strcmp(e->d_name + len - 6, ".state") ||
		    snprintf(p, sizeof p, "%s/%s", dir, e->d_name) >= (int)sizeof p ||
		    lstat(p, &st) != 0 || !S_ISREG(st.st_mode) ||
		    st.st_uid != geteuid())
			continue;
		/* its key's path: the head is enough */
		key[0] = '\0';
		if ((b = xr_file_slurp(p, sizeof key + 128, &got)))
		{
			if (xr_result_key(b, got, key, sizeof key) < 0)
				key[0] = '\0';
			free(b);
		}
		if (!key[0] || !(nl = strchr(key, '\n')) ||
		    (*nl = '\0', lstat(key, &st) != 0 && errno == ENOENT))
		{
			unlink(p);
			continue;
		}
		if (lstat(p, &st) != 0)
			continue;
		if (n == vcap)
		{
			vcap = vcap ? vcap * 2 : 64;
			if (!(nv = realloc(v, vcap * sizeof *v)))
				break;
			v = nv;
		}
		snprintf(v[n].name, sizeof v[n].name, "%s", e->d_name);
#ifdef __APPLE__
		v[n].mt = (long long)st.st_mtimespec.tv_sec * 1000000000LL +
		          st.st_mtimespec.tv_nsec;
#else
		v[n].mt = (long long)st.st_mtim.tv_sec * 1000000000LL +
		          st.st_mtim.tv_nsec;
#endif
		v[n].sz = (unsigned long long)st.st_size;
		tot += v[n++].sz;
	}
	closedir(d);
	if (tot > cap && n)
	{
		qsort(v, n, sizeof *v, xs_older);
		for (i = 0; i < n && tot > cap; i++)
			if (snprintf(p, sizeof p, "%s/%s", dir, v[i].name) <
			    (int)sizeof p && unlink(p) == 0)
				tot -= v[i].sz;
	}
	free(v);
}

/* --prompts 1, --refs 2 (#767): xr_json's answer as xr_light_print's rows */
static int xr_light;
static void xf_others_ahead(const char *self, const char *project, int conn);
static long long xf_others(const char *self, const char *project);

/* Claude chapters for (cfg, sid) into a; 0, -1 no transcript, -2 a read
** failure (exit 3). Its read saved: sock a live session's, as its
** <sock>.xray.state (#891); NULL an ended one's, in the store (#897). */
static int
xr_claude_answer(const char *cfg, const char *sid, struct xr_answer *a,
                 struct xr_chapters *ch, char *project, size_t projectsz,
                 char *label, size_t labelsz, struct xr_index **refsp,
                 const char *sock)
{
	char path[2048], home[1400], key[4200], sp[PATH_MAX + 32];
	char dk[4400], cwd[PATH_MAX];
	struct xr_claude *d;
	struct stat st;
	struct xd x;
	struct xm_req q;
	uint64_t at;
	int fd, capped = 0, rc, kn, sr, save = 0, dec;
	struct xr_index *refs = refsp ? *refsp : NULL;

	/* #899: the session's cwd as its follow's (the memory sink's rows) */
	snprintf(cwd, sizeof cwd, "%s", label);
	memset(&x, 0, sizeof x);

	if (!cfg[0])
	{
		const char *h = getenv("HOME");

		if (!h || snprintf(home, sizeof home, "%s/.claude", h)
		    >= (int)sizeof home)
			return -1;
		cfg = home;
	}
	if (xr_claude_lookup(cfg, sid, path, sizeof path, &st, project,
	                     projectsz) < 0)
		return -1;
	if (!xr_light)	/* #895: other_projects counted alongside the read */
		xf_others_ahead(sid, project, -1);
	if ((fd = xr_seam_open(path, &st)) < 0)	/* there but unreadable: 3 */
		return errno == EACCES || errno == EPERM || errno == EIO ? -2 : -1;
	/* an ended one's key leads with its path: the sweep's way back */
	kn = sock ? 0 : snprintf(key, sizeof key, "%s\n", path);
	if (refs && kn >= 0 && (size_t)kn < sizeof key &&
	    (sr = sock ? (snprintf(sp, sizeof sp, "%s.xray.state", sock) <
	                  (int)sizeof sp ? 0 : -1)
	               : xr_xstore_path(path, sp, sizeof sp, 0)) >= 0 &&
	    xr_xres_key(fd, &st, key + kn, sizeof key - (size_t)kn) == 0)
	{
		char l2[PATH_MAX];

		save = 1;
		l2[0] = '\0';
		if (sr == 0 &&	/* the store not there yet: a miss */
		    xr_xres_load(sp, key, &capped, l2, sizeof l2, ch,
		                 refsp) == 0)
		{
			close(fd);
			if (!sock)	/* used: the last to go */
				(void)utimes(sp, NULL);
			if (l2[0])
				snprintf(label, labelsz, "%s", l2);
			goto done;
		}
	}
	/* #899: a live one's whole read (not past the range) is the saved
	** decode's: resumed from it, else read with every sink, and saved */
	memset(&q, 0, sizeof q);
	q.agent = "claude";
	q.cfg = cfg;
	q.path = path;
	q.cwd = cwd;
	dec = sock && refs && (uint64_t)st.st_size <= xr_lim.head + xr_lim.tail &&
	      xd_key(XD_ALL, cfg, cwd, &st, dk, sizeof dk) == 0;
	if (dec && xd_load(sock, XD_ALL, dk, fd, (uint64_t)st.st_size,
	                   (uint64_t)st.st_ino, &q, &x, &at) == 0)
	{
		xr_index_free(refs);	/* the decode's index is the answer's */
		*refsp = refs = x.ix;
		d = x.d;
		rc = 0;
	}
	else
	{
		if (!(d = xr_claude_new()))
		{
			close(fd);
			return -2;
		}
		if (refs)
		{
			struct xr_sink k;

			xr_index_sink(refs, &k);
			xr_claude_refs(d, &k, (uint64_t)st.st_ino, NULL, NULL);
		}
		x.d = d;
		x.ix = refs;
		if (dec && ((x.tk = xr_tasks_new()), (x.sc = xr_scheds_new()),
		            (x.xm = xm_live_new(&q))) && x.tk && x.sc)
		{
			xr_claude_tasks(d, x.tk, (uint64_t)st.st_ino);
			xr_claude_scheds(d, x.sc, (uint64_t)st.st_ino);
			xm_live_attach(x.xm, d, (uint64_t)st.st_ino);
		}
		else
			dec = 0;
		rc = xr_claude_read(d, fd, (uint64_t)st.st_size, &capped);
	}
	if (rc == 0 && dec && !capped)
		(void)xd_save(sock, XD_ALL, dk, fd, &x);
	xr_claude_end(d, (uint64_t)st.st_ino, ch);
	if (xr_claude_cwd(d)[0])
		snprintf(label, labelsz, "%s", xr_claude_cwd(d));
	/* #891: saved only when the bytes read are still the key's (a write
	** meanwhile: the next read reads) */
	if (rc == 0 && save)
	{
		char k2[sizeof key];
		struct stat s2;

		memcpy(k2, key, (size_t)kn);
		if (fstat(fd, &s2) == 0 && s2.st_size == st.st_size &&
		    xr_xres_key(fd, &s2, k2 + kn, sizeof k2 - (size_t)kn) == 0 &&
		    !strcmp(k2, key) &&
		    (sock || xr_xstore_path(path, sp, sizeof sp, 1) == 0) &&
		    xr_xres_save(sp, sock, key, capped, xr_claude_cwd(d), ch,
		                 refs) == 0 && !sock)
			xr_xstore_sweep();
	}
	close(fd);
	xr_claude_free(d);
	xr_tasks_free(x.tk);
	xr_scheds_free(x.sc);
	xm_live_free(x.xm);
	if (rc < 0)
	{
		xr_chapters_free(ch);
		return -2;
	}
done:
	a->corpus = "claude";
	a->available = 1;
	a->complete = !capped && ch->total == ch->n;
	a->why = a->complete ? NULL : "range";
	a->chapters_evicted = 0;	/* 3.2: shell prompt records only */
	a->ch = ch;
	return 0;
}

/* --ref's request (3.4): the text, light or full, the light budget. */
static long long xr_t0;		/* dch's start, CLOCK_MONOTONIC ms */

struct xr_refq
{
	const char *text;
	int full, budget, scope;	/* scope: xr_scan_scope's */
	int search;			/* text is --search's (#297) */
	int txt;			/* --search without --json (#498) */
	long long since;		/* --since's epoch (#516), else -1 */
};

static int
xr_no_corpus(void)
{
	fputs("dch: no x-ray corpus\n", stderr);
	return 1;
}

static int
xr_failed(void)
{
	fputs("dch: X-ray failed on this session\n", stderr);
	return 3;
}

/* a relative path that outgrows the key only against the session's cwd
** fails here, not in main's cwd-less check: still 3.1's "not a ref" */
static int
xr_not_ref(void)
{
	fputs("dch: not a ref\n", stderr);
	return 2;
}

/* A one-shot answer's exit: written (ok), or the reader left (EPIPE, a
** cancel: 3.4), else a failure. */
static int
xr_out_exit(int ok)
{
	if (ok)
		return 0;
	return ferror(stdout) && errno == EPIPE ? 0 : xr_failed();
}

/* --ref's exit once sc is done with (freed here): a reader that left (EPIPE)
** is a cancel (3.4), exit 0 with no done line; any other write error, or
** rc, a failure. */
static int
xr_ref_exit(struct xr_scan *sc, int rc)
{
	int c = xr_scan_cancelled(sc);

	xr_scan_free(sc);
	if (c == 1)
		return 0;
	return c || rc ? xr_failed() : 0;
}

/* One transcript (codex: a Codex rollout, 7.4) through --ref's scan (3.4),
** the per-file reader for <n>'s file and every other session's: its lines
** and its tally. 0; -1 a read failure; -2 not opened (gone, or not the file
** looked up). */
static int
xr_ref_file(struct xr_scan *sc, const char *path, const struct stat *st,
            int codex)
{
	struct xr_chapters ch = {0};
	struct xr_claude *d;
	struct xr_sink k;
	int fd, capped = 0, rc;
	uint64_t span = (uint64_t)st->st_size;

	if ((fd = xr_seam_open(path, st)) < 0)
		return -2;
	if (!(d = xr_claude_new()))
	{
		close(fd);
		return -1;
	}
	if (codex)
		xr_claude_codex(d);
	xr_scan_sink(sc, &k);
	xr_claude_refs(d, &k, (uint64_t)st->st_ino, xr_scan_tick, sc);
	/* light reads newest first: a ref of the last turns inside the budget */
	rc = xr_scan_full(sc) ? xr_claude_read(d, fd, span, &capped)
	     : xr_claude_newest(d, fd, span, &capped);
	close(fd);
	xr_claude_end(d, (uint64_t)st->st_ino, &ch);
	xr_chapters_free(&ch);
	xr_scan_file(sc, span, xr_claude_too_long(d), capped, 0);
	xr_claude_free(d);
	return rc < 0 ? -1 : 0;
}

/* A Claude session of this store other than <n> (7.6): a live row's (its
** master's MSG_CMD, never its ring) or a History record's; or a live
** Codex's (codex: sid its thread, cfg its CODEX_HOME, project its cwd's key;
** History records only Claude, 7.4). */
struct xr_cand
{
	char name[600], sid[64], cfg[1400];
	long long seen, dseen;	/* lastSeen; its project dir's newest */
	int live, same, codex;
	char path[2048], project[1200];	/* the lookup's */
	struct stat st;
};

/* This store's Claude and live Codex sessions but self (<n>'s id, or ""),
** one per id: the live rows first, then the History records, newest first.
** Names only: nothing is opened. The count, *out to free; 0 with *out
** NULL. */
static int
xr_corpus(const char *self, struct xr_cand **out)
{
	struct slist sl = {0};
	struct xr_cand *v = NULL, *nv, c;
	struct hrec *r;
	const char *h = getenv("HOME");
	int nr = history_load(&r), n = 0, cap = 0, k, j;
	struct cmd_info *ci;
	struct crec_mask cm = {0};
	char *todo;
	int again;

	list_sessions(&sl);
	ci = calloc((size_t)sl.n + 1, sizeof *ci);
	cm.v = calloc((size_t)sl.n + 1, sizeof *cm.v);
	cm.mask = calloc((size_t)sl.n + 1, sizeof *cm.mask);
	todo = calloc((size_t)sl.n + 1, 1);
	if (!ci || !cm.v || !cm.mask || !todo)
		sl.n = 0;	/* no live rows rather than none mapped right */
	cm.n = sl.n;
	/* #851: every row's Claude as xr_live_claude finds it (claude_find
	** over its own tree's sessions dirs), each dir read once for all,
	** the trees from one process snapshot */
	proc_tree_keep = 1;
	for (k = 0; k < sl.n; k++)
	{
		char sock[1100];

		session_sock_path(sl.v[k], sock, sizeof sock);
		if (cmd_query(sock, &ci[k]) != 0)
			ci[k].pid = -1;	/* no answer: skipped */
		else if (ci[k].pid > 0 && strcmp(ci[k].state, "held") != 0)
			todo[k] = 1;
	}
	/* a round per 16 dirs: a row whose dirs did not fit waits for the
	** next, whose union starts empty (each row's own are at most 8) */
	for (again = 1; again;)
	{
		again = 0;
		cm.nd = 0;
		for (k = 0; k < sl.n; k++)
			if (!todo[k])
				continue;
			else if (crec_mask_add(&cm, k, ci[k].pid))
				again = 1;
			else
				todo[k] = 2;
		proc_tree_keep = 0;
		proc_depth_keep = 1;
		for (j = 0; j < cm.nd; j++)
		{
			cm.bit = 1u << j;
			(void)visit_records_in(cm.dirs[j], NULL, crec_visit_mask, &cm);
		}
		proc_depth_keep = 0;
		for (k = 0; k < sl.n; k++)
			if (todo[k] == 2)
				todo[k] = cm.mask[k] = 0;
		proc_tree_keep = again;
	}
	(void)proc_ppid_kept(0);	/* the kept parents dropped */
	for (k = 0; k < sl.n + nr; k++)
	{
		memset(&c, 0, sizeof c);
		if (k < sl.n)
		{
			struct crec cr;
			struct xr_cx xc;
			int ok;

			if (ci[k].pid < 0)
				continue;
			cr = cm.v[k].best;
			ok = cm.v[k].root > 0 && cm.v[k].n == 1 &&
			     xr_uuid_shaped(cr.sid);
			/* else a live Codex, keyed by its cwd as for <n> (7.4) */
			c.codex = !ok && xr_live_codex(&ci[k], &xc) > 0;
			if (c.codex && !xc.cwd[0])
				(void)proc_cwd(ci[k].pid, xc.cwd, sizeof xc.cwd);
			if (!ok && !c.codex)
				continue;
			snprintf(c.name, sizeof c.name, "%s", sl.v[k]);
			if (c.codex)
			{
				snprintf(c.sid, sizeof c.sid, "%s", xc.tid);
				snprintf(c.cfg, sizeof c.cfg, "%s", xc.home);
				xr_project_key(xc.cwd, c.project, sizeof c.project);
			}
			else
			{
				snprintf(c.sid, sizeof c.sid, "%s", cr.sid);
				xr_crec_cfg(&cr, c.cfg, sizeof c.cfg);
				if (!c.cfg[0])
					continue;	/* no corpus, as for <n> */
				c.seen = cr.upd / 1000;
			}
			c.live = 1;
		}
		else
		{
			const struct hrec *x = &r[k - sl.n];

			snprintf(c.name, sizeof c.name, "%s", x->name);
			snprintf(c.sid, sizeof c.sid, "%s", x->sid);
			if (x->acfg[0])
				snprintf(c.cfg, sizeof c.cfg, "%s", x->acfg);
			else if (!h || snprintf(c.cfg, sizeof c.cfg, "%s/.claude", h)
			         >= (int)sizeof c.cfg)
				continue;
			c.seen = x->updated;
			c.live = x->live;
		}
		if (!xr_uuid_shaped(c.sid) || !strcmp(c.sid, self))
			continue;
		for (j = 0; j < n && strcmp(v[j].sid, c.sid); j++)
			;
		if (j < n)
			continue;	/* a live row's id: its record is older */
		if (n == cap)
		{
			cap = cap ? cap * 2 : 16;
			if (!(nv = realloc(v, (size_t)cap * sizeof *v)))
				break;
			v = nv;
		}
		v[n++] = c;
	}
	for (k = 0; k < sl.n; k++)
		if (ci[k].pid >= 0)
			cmd_info_free(&ci[k]);
	free(ci);
	free(cm.v);
	free(cm.mask);
	free(todo);
	slist_free(&sl);
	hrec_free(r, nr);
	*out = v;
	return n;
}

static int
xr_cand_cmp(const void *a, const void *b)
{
	const struct xr_cand *x = a, *y = b;
	int c;

	if (x->same != y->same)
		return y->same - x->same;
	if (x->dseen != y->dseen)
		return x->dseen < y->dseen ? 1 : -1;
	if ((c = strcmp(x->project, y->project)))
		return c;
	if (x->seen != y->seen)
		return x->seen < y->seen ? 1 : -1;
	return (c = strcmp(x->name, y->name)) ? c : strcmp(x->sid, y->sid);
}

/* The other sessions' Claude and Codex files (7.6), each mapped like <n>'s
** by names only (xr_claude_lookup: a uuid, a valid config_dir, one regular
** <sid>.jsonl, no symlink; xr_cx_lookup for a Codex; nothing opened but a
** .zst rollout, decoded once into its cached copy), in
** 3.4's order: <n>'s project dir newest lastSeen first, then (all) the
** other dirs, newest first. The count, *out to free. */
static int
xr_mapped(const char *self, const char *project, int all,
          struct xr_cand **out)
{
	struct xr_cand *v;
	int n = xr_corpus(self, &v), m = 0, k, j;

	xr_claude_lookup_keep(1);	/* #851: each projects dir listed once */
	for (k = 0; k < n; k++)
	{
		if (v[k].codex ? xr_cx_lookup(v[k].cfg, v[k].sid, v[k].path,
		                              sizeof v[k].path, &v[k].st) < 0
		    : xr_claude_lookup(v[k].cfg, v[k].sid, v[k].path,
		                       sizeof v[k].path, &v[k].st, v[k].project,
		                       sizeof v[k].project) < 0)
			continue;	/* unmapped: never opened */
		if (v[k].codex)	/* lastSeen: the rollout's last write */
			v[k].seen = (long long)v[k].st.st_mtime;
		v[k].same = !strcmp(v[k].project, project);
		if (!v[k].same && !all)
			continue;
		if (m != k)
			v[m] = v[k];
		m++;
	}
	xr_claude_lookup_keep(0);
	for (k = 0; k < m; k++)
		for (j = 0; j < m && !v[k].same; j++)
			if (!strcmp(v[j].project, v[k].project) &&
			    v[j].seen > v[k].dseen)
				v[k].dseen = v[j].seen;
	if (m)
		qsort(v, (size_t)m, sizeof *v, xr_cand_cmp);
	*out = v;
	return m;
}

/* 3.2's other_projects: the sessions --scope all would add, from names
** only (K4.5): nothing opened, nothing scanned. */
static long long
xr_other_projects(const char *self, const char *project)
{
	struct xr_cand *v;
	int n = xr_mapped(self, project, 1, &v), k;
	long long c = 0;

	for (k = 0; k < n; k++)
		c += !v[k].same;
	free(v);
	return c;
}

/* --scope project|all after <n>'s own file or ring (3.4, 7.6): the other
** sessions' Claude and Codex files in xr_mapped's order, never a ring. 0,
** or -1 a read failure. */
static int
xr_ref_others(struct xr_scan *sc, int scope, const char *self,
              const char *project)
{
	struct xr_cand *v;
	int m, k, rc = 0;

	if (!scope)
		return 0;
	m = xr_mapped(self, project, scope == 2, &v);
	for (k = 0; k < m && rc == 0; k++)
	{
		if (xr_scan_next(sc, v[k].name, v[k].sid, v[k].project, v[k].live,
		                 v[k].same, v[k].seen))
			break;
		if ((rc = xr_ref_file(sc, v[k].path, &v[k].st, v[k].codex)) == -2)
			rc = 0;	/* gone since the lookup: not read */
	}
	/* sc's session names point into v: only done (no names) follows */
	free(v);
	return rc;
}

/* --search's answer (#297), s freed here: <n>'s hits as one object; with
** --scope project|all (#498) one object grouping <n>'s hits and those of
** every other session xr_mapped maps (its Claude or Codex file, never a
** ring), in its order, each searched as <n>'s with its own turn and hit
** caps, all of them under xr_lim's files and the ms since dch started;
** another session with no hit is left out. Without --json: text. */
static int
xr_search_out(struct xr_search *s, const struct xr_refq *q,
              const char *session, const char *sid, const char *corpus,
              const char *why, const char *project, long long seen, int live)
{
	struct xr_cand *v = NULL;
	const char *swhy = NULL;
	int m = 0, k, rc = 0, searched = 1, fd;
	struct xr_ends ends = { 0 };
	FILE *f = stdout;

	if (!q->scope && !q->txt)
	{
		rc = xr_out_exit(xr_search_print(f, s, session, sid, corpus,
		                                 why) == 0);
		xr_search_free(s);
		return rc;
	}
	if (q->scope)
		m = xr_mapped(sid, project, q->scope == 2, &v);
	if (q->txt)
		xr_search_text(f, s, session, seen);
	else
	{
		fputs("{\"schema\":1,\"session\":", f);
		xr_put_str(f, session);
		fputs(",\"session_id\":", f);
		xr_put_str(f, sid);
		fputs(",\"text\":", f);
		xr_put_str(f, q->text);
		fprintf(f, ",\"scope\":\"%s\",\"sessions\":[", q->scope == 2
		        ? "all" : q->scope ? "project" : "session");
		xr_search_group(f, s, session, sid, corpus, live, project, seen,
		                why);
	}
	xr_ends_add(&ends, s, session, sid, 0);
	xr_search_free(s);
	for (k = 0; k < m && rc == 0; k++)
	{
		if ((unsigned long long)searched >= xr_lim.files ||
		    xr_now_ms() - xr_t0 >= xr_lim.ms)
		{
			swhy = (unsigned long long)searched >= xr_lim.files ? "files"
			       : "time";
			break;
		}
		if (!(s = xr_search_new(q->text, xr_t0)))
			rc = -1;
		else if ((fd = xr_seam_open(v[k].path, &v[k].st)) >= 0)
		{
			searched++;
			rc = xr_search_file(s, fd, (uint64_t)v[k].st.st_size,
			                    (uint64_t)v[k].st.st_ino, v[k].codex);
			close(fd);
			if (rc == 0)
				xr_pf_read(xr_pf_cap(xr_search_bytes(s),
				                     (uint64_t)v[k].st.st_size));
			if (rc == 0)
				xr_ends_add(&ends, s, v[k].name, v[k].sid, k + 1);
			if (rc == 0 && xr_search_hits(s) && q->txt)
				xr_search_text(f, s, v[k].name, v[k].seen);
			else if (rc == 0 && xr_search_hits(s))
			{
				fputc(',', f);
				xr_search_group(f, s, v[k].name, v[k].sid, v[k].codex
				                ? "codex" : "claude", v[k].live,
				                v[k].project, v[k].seen, NULL);
			}
		}	/* not opened: gone since the lookup, skipped */
		xr_search_free(s);
	}
	free(v);
	if (rc != 0)
	{
		xr_ends_free(&ends);
		return xr_failed();
	}
	if (q->txt && swhy)
		fprintf(f, "(stopped at the %s cap: %d sessions searched)\n",
		        swhy, searched);
	if (q->txt)
		xr_ends_text(f, &ends);
	else
	{
		fprintf(f, "],\"searched\":%d,\"partial\":%s,\"why\":", searched,
		        swhy ? "true" : "false");
		if (swhy)
			fprintf(f, "\"%s\"", swhy);
		else
			fputs("null", f);
		xr_ends_json(f, &ends);
		fputs("}\n", f);
	}
	xr_ends_free(&ends);
	return xr_out_exit(fflush(f) == 0 && !ferror(f));
}

/* --search over one transcript or rollout (#297); with --scope (#498) the
** other sessions' files after it (xr_search_out). */
static int
xr_search_one(const char *path, const struct stat *st, int codex,
              const char *session, const char *sid, const struct xr_refq *q,
              const char *project, int live)
{
	struct xr_search *s = xr_search_new(q->text, xr_t0);
	int fd, rc;

	if (!s)
		return xr_failed();
	if ((fd = xr_seam_open(path, st)) < 0)
	{
		xr_search_free(s);
		return xr_failed();
	}
	rc = xr_search_file(s, fd, (uint64_t)st->st_size, (uint64_t)st->st_ino,
	                    codex);
	close(fd);
	if (rc < 0)
	{
		xr_search_free(s);
		return xr_failed();
	}
	xr_pf_read(xr_pf_cap(xr_search_bytes(s), (uint64_t)st->st_size));
	return xr_search_out(s, q, session, sid, codex ? "codex" : "claude", NULL,
	                     project, (long long)st->st_mtime, live);
}

/* --since over one transcript or rollout (#516) */
static int
xr_since_one(const char *path, const struct stat *st, int codex,
             const char *session, long long since)
{
	int fd, rc;

	if ((fd = xr_seam_open(path, st)) < 0)
		return xr_failed();
	rc = xr_since_print(stdout, fd, (uint64_t)st->st_size,
	                    (uint64_t)st->st_ino, codex, session, since, xr_t0);
	close(fd);
	if (rc >= 0)
		xr_pf_read(xr_pf_cap(xr_since_bytes, (uint64_t)st->st_size));
	return rc < 0 ? xr_failed() : xr_out_exit(rc == 0);
}

/* DCH_SESSION_HARNESS and DCH_SESSION_ALIAS: what --ls-json prints as
** "harness" and "alias" for session ("" when none or not live). Called only
** when a command is about to run. */
static void
xr_names(const char *session, char *harness, char *alias, size_t cap)
{
	struct slist sl = {0};

	dch_trace("xr_names %s", session);	/* a walk of every process */
	harness[0] = alias[0] = '\0';
	slist_push(&sl, session);
	load_aliases(&sl);
	load_harness_names(&sl);
	load_codex_names(&sl);
	snprintf(harness, cap, "%s", sl.harness[0] ? sl.harness[0] : "");
	snprintf(alias, cap, "%s", sl.alias[0] ? sl.alias[0] : "");
	slist_free(&sl);
}

/* #405: a ref no file read defined: the user's define_command (their own
** dch config only), run with the ref as written (the --ref text, a peer's
** through dch serve; #411) as its last word and DCH_REF, X-ray's key text
** as DCH_REF_KEY; never for a ref starting with '-' (xcmd_rows); each
** answer a definition of <n>'s, "source":"command", after a clean exit
** only (#412: xcmd_rows holds them); no answer, done's define_warn. After the files, before done: it runs only when they found
** none (a lone D5 is none, #559), so a card's transcript definition never waits on it;
** a lone D5 goes out first as a "lead" line, so the card shows it meanwhile (#575). */
static int
xr_cmd_def(const char *line, void *arg)
{
	return xr_scan_cmd_def(arg, line) != 0;
}

static void
xr_define(struct xr_scan *sc, const struct xr_span *sp, const char *text,
          const char *session, const char *label, const char *agent,
          const char *asid, int live)
{
	struct xcmd_result res;
	struct stat st;
	char cmd[1024], warn[XCMD_WARN_MAX] = "", ref[260], hn[600] = "",
	     an[600] = "";
	/* a session cwd not known or gone (an ended session's worktree):
	** HOME */
	struct xcmd_ctx c = { cmd, session, label[0] == '/' &&
	                      stat(label, &st) == 0 && S_ISDIR(st.st_mode)
	                      ? label : getenv("HOME"), agent, asid,
	                      ref, xr_shape_name[sp->shape], xr_span_text(sp),
	                      hn, an, NULL, NULL };
	int set, d0 = xr_scan_defs(sc);

	if (xr_scan_cancelled(sc))
		return;
	/* #502: a definition the files held does not stop the built-in
	** resolver ("landed as <sha>" can be one), a define_command's does */
	if (d0)
		goto builtin;
	xr_ref_written(text, ref, sizeof ref);	/* checked: <= 256 bytes */
	if ((set = dch_config_get("define_command", cmd, sizeof cmd)) < 0)
		snprintf(warn, sizeof warn, "define_command: not a command line "
		         "(the config line is over 1023 bytes)");
	else if (set > 0 && cmd[0])
	{
		xr_scan_lead(sc);
		xr_names(session, hn, an, sizeof hn);
		if (xcmd_rows(XCMD_DEFINE, &c, xr_cmd_def, sc, &res) == 0)
			snprintf(warn, sizeof warn, "%s", res.warn[0] ? res.warn
			         : "define_command: no definition printed");
	}
	if (warn[0])
		xr_scan_define_warn(sc, warn);
builtin:
	if (xr_scan_defs(sc) == d0)
		xr_scan_light(sc, sp, text, label, live);
}

/* --ref over (cfg, sid)'s transcript (3.4): `first` once the file is
** found, before it is opened; then its lines, its tally, `done`. */
static int
xr_claude_ref(const char *cfg, const char *sid, const char *session,
              int live, const char *label, const struct xr_refq *q)
{
	char path[2048], home[1400], project[1200] = "";
	struct xr_scan *sc;
	struct xr_span sp;
	struct stat st;
	int rc;

	if (!cfg[0])
	{
		const char *h = getenv("HOME");

		if (!h || snprintf(home, sizeof home, "%s/.claude", h)
		    >= (int)sizeof home)
			return xr_no_corpus();
		cfg = home;
	}
	if (xr_claude_lookup(cfg, sid, path, sizeof path, &st, project,
	                     sizeof project) < 0)
		return xr_no_corpus();
	if (!project[0])
		xr_project_key(label, project, sizeof project);
	if (q->since >= 0)
		return xr_since_one(path, &st, 0, session, q->since);
	if (q->search)
		return xr_search_one(path, &st, 0, session, sid, q, project, live);
	if (!xr_ref_parse(q->text, label, &sp))
		return xr_not_ref();
	if (!(sc = xr_scan_new(stdout, sp.key, session, project, live, q->full,
	                       0, q->budget, xr_t0)))
		return xr_failed();
	xr_scan_scope(sc, q->scope);
	if (xr_scan_first(sc, sid, sp.shape, xr_span_text(&sp)) != 0)
		return xr_ref_exit(sc, -1);
	rc = xr_ref_file(sc, path, &st, 0);
	/* XR6, --full: right after <n>'s own file, before the others (#176):
	** it reads only the ref and <n>'s cwd, so a cap or a cut keeps it */
	if (rc == 0)
		xr_scan_resolved(sc, &sp, q->text, label, live);
	if (rc == 0)
		rc = xr_ref_others(sc, q->scope, sid, project);
	if (rc == 0)
		xr_define(sc, &sp, q->text, session, label, "claude", sid, live);
	/* a cancel stopped the read: no done */
	return xr_ref_exit(sc, rc != 0 || xr_scan_done(sc) != 0);
}

/* x's rollout, decoded (7.4): *d with refs into k, *st its stat. 0, -1 no
** rollout, -2 a read failure. One open, through the seam. */
static int
xr_codex_read(const struct xr_cx *x, struct xr_claude **d, struct stat *st,
              struct xr_sink *k, int (*tick)(void *, uint64_t), void *ctx,
              int *capped)
{
	char path[2048];
	int fd, rc;

	*d = NULL;
	if (xr_cx_lookup(x->home, x->tid, path, sizeof path, st) < 0)
		return -1;
	if ((fd = xr_seam_open(path, st)) < 0)	/* there but unreadable: 3 */
		return errno == EACCES || errno == EPERM || errno == EIO ? -2 : -1;
	if (!(*d = xr_claude_new()))
	{
		close(fd);
		return -2;
	}
	xr_claude_codex(*d);
	xr_claude_refs(*d, k, (uint64_t)st->st_ino, tick, ctx);
	rc = xr_claude_read(*d, fd, (uint64_t)st->st_size, capped);
	close(fd);
	return rc < 0 ? -2 : 0;
}

/* A live Codex's answer (7.4): corpus "codex", mentions only, chapters its
** user turns. 0, -1 no rollout, -2 a read failure (exit 3). */
static int
xr_codex_answer(const struct xr_cx *x, struct xr_answer *a,
                struct xr_chapters *ch, char *label, size_t labelsz,
                struct xr_index *refs)
{
	struct xr_claude *d;
	struct xr_sink k;
	struct stat st;
	int capped = 0, rc;

	xr_index_sink(refs, &k);
	rc = xr_codex_read(x, &d, &st, &k, NULL, NULL, &capped);
	if (d)
	{
		/* the label is the live Codex's cwd, as --ref keys it; the
		** rollout's only when that is unreadable */
		xr_claude_end(d, (uint64_t)st.st_ino, ch);
		if (!label[0] && xr_claude_cwd(d)[0])
			snprintf(label, labelsz, "%s", xr_claude_cwd(d));
		xr_claude_free(d);
	}
	if (rc < 0)
	{
		xr_chapters_free(ch);
		a->reason = xr_cx_why;	/* #656: "corrupt" or null */
		return rc;
	}
	a->corpus = "codex";
	a->available = 1;
	a->mentions_only = 0;	/* #657: a Codex rollout defines too */
	a->refs = refs;
	a->complete = !capped && ch->total == ch->n && !xr_cx_why;
	a->why = xr_cx_why ? xr_cx_why : a->complete ? NULL : "range";
	a->ch = ch;
	return 0;
}

/* --ref over a Codex's rollout (3.4, 7.4; live 0: an ended one's, #656): as
** over a transcript, then (--scope project|all) the other sessions' Claude
** and Codex files. */
static int
xr_codex_ref(const struct xr_cx *x, const char *session, const char *label,
             int live, const struct xr_refq *q)
{
	char path[2048], project[1200];
	struct xr_scan *sc;
	struct xr_span sp;
	struct stat st;
	int rc;

	if (xr_cx_lookup(x->home, x->tid, path, sizeof path, &st) < 0)
	{
		if (xr_cx_why)
			fprintf(stderr, "dch: the Codex rollout is %s\n", xr_cx_why);
		return xr_no_corpus();
	}
	xr_project_key(label, project, sizeof project);
	if (q->since >= 0)
		return xr_since_one(path, &st, 1, session, q->since);
	if (q->search)
		return xr_search_one(path, &st, 1, session, x->tid, q, project,
		                     live);
	if (!xr_ref_parse(q->text, label, &sp))
		return xr_not_ref();
	if (!(sc = xr_scan_new(stdout, sp.key, session, project, live, q->full,
	                       0, q->budget, xr_t0)))
		return xr_failed();
	xr_scan_scope(sc, q->scope);
	if (xr_scan_first(sc, x->tid, sp.shape, xr_span_text(&sp)) != 0)
		return xr_ref_exit(sc, -1);
	rc = xr_ref_file(sc, path, &st, 1);
	if (rc == 0)	/* XR6, --full: as over a transcript */
		xr_scan_resolved(sc, &sp, q->text, label, live);
	if (rc == 0)
		rc = xr_ref_others(sc, q->scope, x->tid, project);
	if (rc == 0)
		xr_define(sc, &sp, q->text, session, label, "codex", x->tid, live);
	return xr_ref_exit(sc, rc != 0 || xr_scan_done(sc) != 0);
}

/* The shell answer, built as the records stream past. */
struct xr_ring_acc
{
	struct xr_shell sh;
	long long rows;
	uint64_t bytes;		/* record text, for --ref's done */
	int gap, cont, seen;
	int lost;		/* ring_screen's: screen rows lost */
};

static void
xr_ring_rec(void *ctx, const struct xr_rec *x)
{
	struct xr_ring_acc *a = ctx;

	xr_shell_feed(&a->sh, x);
	a->bytes += x->len;
	if (x->kind == RING_K_GAP)
		a->gap = 1;
	else if (x->kind != RING_K_MARK)
	{
		/* the oldest row a soft-wrap continuation: its start is gone */
		if (!a->seen++)
			a->cont = (x->flags & RING_F_CONT) != 0;
		a->rows++;
	}
}

/* The live Claudes under a session's child, as xr_live_claude counts them;
** -1 when the session does not answer (#256). */
static int
xr_claudes(const char *sock)
{
	struct cmd_info ci;
	struct crec c;
	int n;

	if (cmd_query(sock, &ci) != 0)
		return -1;
	n = ci.pid > 0 ? claude_find(ci.pid, 1, &c) : 0;
	cmd_info_free(&ci);
	return n;
}

/* A shell's answer from one ring read and its screen rows (3.2, 7.3), as
** --json and every --follow batch give it: corpus none for a ring that is
** off or paused. Paused for an agent none joined: how many Claudes run
** there, so the answer can say why (#256). */
static void
xr_shell_fill(struct xr_answer *a, const struct ring_snap *rs,
              const struct xr_ring_acc *acc, const struct xr_chapters *ch,
              struct xr_index *refs, const char *sock)
{
	if (rs->status & DCH_RING_S_PAUSED)
		a->agent = (a->claudes = xr_claudes(sock)) >= 0;
	if (rs->status & DCH_RING_S_OFF)
	{
		int novt = 0;

		free(screen_tail(sock, &novt));
		a->reason = novt ? "lite" : "off";
	}
	else if (rs->status & DCH_RING_S_PAUSED)
		;	/* another agent's corpus (Codex: XR3c) */
	else
	{
		int gap = rs->seqgap || acc->gap || acc->lost;

		if (refs)
			xr_index_per_row(refs, !acc->sh.npaired);
		a->refs = refs;
		a->corpus = "shell";
		a->available = 1;
		a->mentions_only = !acc->sh.npaired;
		/* 3.2 (Q16): the rows read, the screen's only when it was */
		a->lines = acc->rows;
		a->chapters_evicted = (rs->status & DCH_RING_S_CHAPTERS) ||
		                      ch->total != ch->n;
		a->ch = ch;
		if (acc->sh.alt)
			a->why = "alt";
		else if (gap || acc->cont || a->chapters_evicted ||
		         (rs->status & DCH_RING_S_EVICTED))
			a->why = "range";	/* rows gone or lost: a 1.43.0
					** master never sets EVICTED, so
					** only this evidence speaks there */
		a->complete = a->why == NULL;
	}
}

/* --ref's record sink over a shell: the scan's tick before each record, as
** over a transcript (3.4: the budget, 10 s, progress, a closed reader); a
** stopped scan reads on but feeds nothing. */
struct xr_ref_ring
{
	struct xr_ring_acc *acc;
	struct xr_scan *sc;
};

static void
xr_ref_rec(void *ctx, const struct xr_rec *x)
{
	struct xr_ref_ring *f = ctx;

	if (!xr_scan_tick(f->sc, f->acc->bytes))
		xr_ring_rec(f->acc, x);
}

/* --search over a live shell's ring and screen (#297), as --ref reads them:
** the ring's newest hits, one object; partial when rows were lost. */
struct xr_search_ring
{
	struct xr_ring_acc *acc;
	struct xr_search *s;
};

static void
xr_search_ring_rec(void *ctx, const struct xr_rec *x)
{
	struct xr_search_ring *f = ctx;

	xr_ring_rec(f->acc, x);
	xr_search_rec(f->s, &f->acc->sh, x);
}

static int
xr_shell_search(const struct xr_target *t, const struct xr_refq *q,
                const char *label)
{
	char project[1200];
	struct xr_chapters ch = {0};
	struct xr_search_ring f;
	struct ring_snap rs;
	int fr = ring_fetch(t->sock, &rs, NULL, NULL), partial;

	if (fr == -3)
		return xr_failed();
	if (fr == -1)
		return xr_no_session();
	if (fr != 0 || (rs.status & (DCH_RING_S_OFF | DCH_RING_S_PAUSED)))
		return xr_no_corpus();
	f.acc = calloc(1, sizeof *f.acc);
	f.s = xr_search_new(q->text, xr_t0);
	if (!f.acc || !f.s)
	{
		free(f.acc);
		xr_search_free(f.s);
		return xr_failed();
	}
	xr_shell_begin(&f.acc->sh, &ch);
	fr = ring_fetch(t->sock, &rs, xr_search_ring_rec, &f);
	if (fr == 0)
		f.acc->lost = ring_screen(t->sock, &rs, &f.acc->sh,
		                          xr_search_ring_rec, &f, CTL_IDLE_MS);
	xr_shell_end(&f.acc->sh);
	xr_search_ring_end(f.s);
	partial = fr == -4 || rs.seqgap || f.acc->gap || f.acc->cont ||
	          f.acc->lost || (rs.status & DCH_RING_S_EVICTED);
	xr_project_key(label, project, sizeof project);
	xr_chapters_free(&ch);
	free(f.acc);
	if (fr == -1 || (fr != 0 && fr != -4))
	{
		xr_search_free(f.s);
		return fr == -1 ? xr_no_session() : xr_failed();
	}
	return xr_search_out(f.s, q, t->name, rs.sid, "shell",
	                     partial ? "range" : NULL, project, -1, 1);
}

/* --ref over a live shell's ring (3.4): the ring's header names it, so
** `first` is line 1 before a record is read; then its lines, its tally,
** `done`. A ring cleared mid-read ends it there, partial: the lines
** already out stand. */
static int
xr_shell_ref(const struct xr_target *t, const struct xr_refq *q,
             const char *label)
{
	char project[1200] = "";
	struct xr_chapters ch = {0};
	struct xr_ref_ring f;
	struct ring_snap rs;
	struct xr_span sp;
	struct xr_sink k;
	int fr, rc;

	if (q->since >= 0)	/* shortcut: a ring has no --since yet (#516) */
		return xr_no_corpus();
	if (q->search)
		return xr_shell_search(t, q, label);
	if ((fr = ring_fetch(t->sock, &rs, NULL, NULL)) == -3)
		return xr_failed();
	if (fr == -1)
		return xr_no_session();
	/* a master before #119, a ring off or paused: no corpus */
	if (fr != 0 || (rs.status & (DCH_RING_S_OFF | DCH_RING_S_PAUSED)))
		return xr_no_corpus();
	xr_project_key(label, project, sizeof project);
	if (!xr_ref_parse(q->text, label, &sp))
		return xr_not_ref();
	if (!(f.acc = calloc(1, sizeof *f.acc)))
		return xr_failed();
	if (!(f.sc = xr_scan_new(stdout, sp.key, t->name, project, 1, q->full,
	                         1, q->budget, xr_t0)))
	{
		free(f.acc);
		return xr_failed();
	}
	xr_scan_scope(f.sc, q->scope);
	rc = xr_scan_first(f.sc, rs.sid, sp.shape, xr_span_text(&sp));
	xr_shell_begin(&f.acc->sh, &ch);
	xr_scan_sink(f.sc, &k);
	if (rc == 0 && xr_shell_refs(&f.acc->sh, &k, label) == 0)
	{
		fr = ring_fetch(t->sock, &rs, xr_ref_rec, &f);
		/* light: the screen read gets what is left of the budget, +2 ms
		** so a read it cut ends past it and the tick says "budget";
		** DCH_XRAY_NOCLOCK (tests): --full's 2 s, as the clock is off */
		if (fr == 0 && (f.acc->lost = ring_screen(t->sock, &rs, &f.acc->sh,
		    xr_ref_rec, &f, q->full || xr_noclock ? CTL_IDLE_MS
		    : (int)(q->budget + 2 - (xr_now_ms() - xr_t0)))))
			(void)xr_scan_tick(f.sc, f.acc->bytes);
		xr_shell_end(&f.acc->sh);
		rc = fr != 0 && fr != -4 && fr != -1;
	}
	else
		rc = -1;
	if (rc == 0 && fr != -1)
	{
		int partial = fr == -4 || rs.seqgap || f.acc->gap || f.acc->cont ||
		              f.acc->lost ||
		              (rs.status & (DCH_RING_S_EVICTED | DCH_RING_S_OFF |
		                            DCH_RING_S_PAUSED));

		xr_scan_file(f.sc, f.acc->bytes, 0, partial, !f.acc->sh.npaired);
		xr_scan_resolved(f.sc, &sp, q->text, label, 1);	/* XR6: --full */
		/* then the project's Claude files, never another ring (S17) */
		rc = xr_ref_others(f.sc, q->scope, "", project);
		if (rc == 0)
			xr_define(f.sc, &sp, q->text, t->name, label, "", "", 1);
		if (rc == 0)
			rc = xr_scan_done(f.sc);
	}
	xr_shell_end(&f.acc->sh);
	xr_chapters_free(&ch);
	free(f.acc);
	/* hung up after `first`: the lines out stand, no done, as a cancel */
	if (fr == -1 && xr_scan_cancelled(f.sc) == 0)
	{
		xr_scan_free(f.sc);
		return xr_no_session();
	}
	return xr_ref_exit(f.sc, rc);
}

static size_t xr_light_lim = XR_LIGHT_DEF;	/* xr_light's --limit */

/* xr_print's other_projects (#895): the count xf_others_ahead started for
** xr_json_sid (a->session_id may be a record's name) */
static const char *xr_json_sid;

static long long
xr_json_others(const struct xr_answer *a)
{
	return xf_others(xr_json_sid, a->project);
}

/* snap: --follow's History form, the answer as its one snapshot line */
static int
xr_json(const struct xr_target *t, const struct xr_refq *q, int snap)
{
	struct xr_answer a;
	struct xr_chapters ch = {0};
	char project[1200] = "", label[PATH_MAX] = "", sid[64] = "", cfg[1400];
	char recname[400];
	int rc = 0;
	struct xr_index *refs = NULL;
	struct xr_sink k;

	memset(&a, 0, sizeof a);
	a.snapshot = snap;
	a.session = t->name;
	a.session_id = sid;
	a.corpus = "none";
	a.lines = -1;
	a.complete = 1;
	a.project = project;
	a.project_label = label;
	if (t->kind == XR_ENDED)
	{
		const struct hrec *h = t->rec;
		struct xr_cx xc;

		snprintf(label, sizeof label, "%s", h->acwd[0] ? h->acwd : h->cwd);
		if (q && !h->sid[0] && xr_ended_codex(h, &xc))
			return xr_codex_ref(&xc, t->name, label, 0, q);
		if (q)
			return h->sid[0] ? xr_claude_ref(h->acfg, h->sid, t->name, 0,
			                                 label, q)
			                 : xr_no_corpus();
		if (!h->sid[0] && xr_ended_codex(h, &xc))
		{
			/* #656: its rollout, through History's thread and home */
			snprintf(sid, sizeof sid, "%s", xc.tid);
			if (!(refs = xr_index_new()))
				return xr_failed();
			rc = xr_codex_answer(&xc, &a, &ch, label, sizeof label, refs);
		}
		else if (h->sid[0])
		{
			snprintf(sid, sizeof sid, "%s", h->sid);
			if (!(refs = xr_index_new()))
				return xr_failed();
			rc = xr_claude_answer(h->acfg, h->sid, &a, &ch, project,
			                      sizeof project, label, sizeof label, &refs,
			                      NULL);
		}
		else
		{
			snprintf(recname, sizeof recname, "%s.json", h->file);
			a.session_id = recname;
			a.reason = "ended";
		}
		if (!project[0])
			xr_project_key(label, project, sizeof project);
	}
	else
	{
		struct cmd_info ci;
		struct crec c;
		struct ring_snap rs;
		struct xr_ring_acc *acc = NULL;
		struct xr_cx xc;
		int qc = cmd_query(t->sock, &ci), fr = -3;
		int tries, cx;

		a.live = 1;
		if (qc == -4)
			return xr_no_session();
		if (qc == 0 && ci.pid > 0)
			(void)proc_cwd(ci.pid, label, sizeof label);
		if (qc == 0 && xr_live_claude(&ci, &c))
		{
			snprintf(sid, sizeof sid, "%s", c.sid);
			if (!label[0] || c.cwd[0])
				snprintf(label, sizeof label, "%s", c.cwd);
			xr_crec_cfg(&c, cfg, sizeof cfg);
			if (q)
			{
				cmd_info_free(&ci);
				return cfg[0] ? xr_claude_ref(cfg, c.sid, t->name, 1, label,
				                              q) : xr_no_corpus();
			}
			if (!(refs = xr_index_new()))
				rc = -2;
			else
				rc = cfg[0] ? xr_claude_answer(cfg, c.sid, &a, &ch, project,
				                               sizeof project, label,
				                               sizeof label, &refs,
				                               t->sock) : -1;
		}
		else if (qc == 0 && (cx = xr_live_codex(&ci, &xc)) != 0)
		{
			/* a Codex's corpus is its rollout, never the ring (7.4) */
			if (xc.cwd[0])
				snprintf(label, sizeof label, "%s", xc.cwd);
			snprintf(sid, sizeof sid, "%s", xc.tid);
			if (q)
			{
				cmd_info_free(&ci);
				return cx > 0 ? xr_codex_ref(&xc, t->name, label, 1, q)
				              : xr_no_corpus();
			}
			if (cx > 0 && !(refs = xr_index_new()))
				rc = -2;
			else if (cx > 0)
				rc = xr_codex_answer(&xc, &a, &ch, label, sizeof label,
				                     refs);
		}
		else if (q)
		{
			if (qc == 0)
				cmd_info_free(&ci);
			return xr_shell_ref(t, q, label);
		}
		else if (!(acc = malloc(sizeof *acc)))
			rc = -2;
		else
		{
			/* cleared mid-read: start over, the old records dropped */
			for (tries = 0; tries < 3; tries++)
			{
				xr_chapters_free(&ch);
				xr_index_free(refs);
				refs = NULL;
				memset(acc, 0, sizeof *acc);
				xr_shell_begin(&acc->sh, &ch);
				/* refs over the ring, keyed by the pane's cwd (7.3) */
				if ((refs = xr_index_new()))
					xr_index_sink(refs, &k);
				if (refs && xr_shell_refs(&acc->sh, &k, label) != 0)
					break;
				fr = ring_fetch(t->sock, &rs, xr_ring_rec, acc);
				if (fr == 0)
					acc->lost = ring_screen(t->sock, &rs, &acc->sh,
					                        xr_ring_rec, acc, CTL_IDLE_MS);
				xr_shell_end(&acc->sh);
				if (fr != -4)
					break;
			}
			xr_shell_end(&acc->sh);
		}
		if (acc && fr == 0)
		{
			snprintf(sid, sizeof sid, "%s", rs.sid);
			xr_shell_fill(&a, &rs, acc, &ch, refs, t->sock);
		}
		else if (acc && (fr == -3 || fr == -4))
			rc = -2;
		else if (acc && fr == -1)
			rc = -3;	/* gone, or hung up mid-read */
		free(acc);
		/* fr -2: a master before #119: no corpus */
		if (qc == 0)
			cmd_info_free(&ci);
		if (!project[0])
			xr_project_key(label, project, sizeof project);
	}
	if (rc == -2 || rc == -3)
	{
		xr_chapters_free(&ch);
		xr_index_free(refs);
		return rc == -3 ? xr_no_session() : xr_failed();
	}
	/* #895: counted in a child while xr_print renders the body */
	if (project[0] && !xr_light)
	{
		xr_json_sid = sid;
		xf_others_ahead(sid, project, -1);
		a.others = xr_json_others;
	}
	else
		a.other_projects = xr_other_projects(sid, project);
	a.available = strcmp(a.corpus, "none") != 0;
	if (a.available && !a.refs && refs && !strcmp(a.corpus, "claude"))
		a.refs = refs;
	dch_trace("xray json: chapters=%zu seam opened=%lu refused=%lu",
	          ch.n, xr_seam_opened, xr_seam_refused);
	rc = xr_out_exit((xr_light ? xr_light_print(stdout, &a, xr_light == 2,
	                                            xr_light_lim)
	                  : xr_print(stdout, &a)) == 0);
	xr_chapters_free(&ch);
	{
		size_t keys = refs ? xr_index_keys(refs) : 0;

		xr_index_free(refs);
		/* K3: the index lives exactly as long as its query */
		dch_trace("xray refs: keys=%zu live=%lu", keys, xr_index_live);
	}
	return rc;
}

/* ---- dch --xray <n> --chapter <anchor> --json (#156, XR3b; spec 3.5) ---- */

/* The answer once the decode is done: the wanted chapter only while the
** decode's chapters still hold its anchor, exactly, and the entries
** gathered are that chapter's (K14.2); else it went stale (K14.3). */
static int
xr_chapter_out(const char *session, const char *sid,
               const struct xr_chapters *ch, const struct xr_entries *e)
{
	size_t k;

	if (e->failed)
		return xr_failed();
	for (k = 0; k < ch->n; k++)
		if (!strcmp(xr_chapter_at(ch, k)->anchor, e->anchor) && e->hit &&
		    e->ord == ch->total - ch->n + k)
			return xr_out_exit(xr_chapter_print(stdout, session, sid,
			                                    xr_chapter_at(ch, k), e) == 0);
	fputs("dch: chapter gone\n", stderr);
	return 1;
}

/* A looked-up transcript (codex: a Codex rollout, 7.4): the anchor's
** chapter read from a little before its offset (#300: K14.2 no longer says
** "never a seek", and the newest-5000 ordinal check is gone), else, when
** the seek cannot be sure, one pass over the range: the chapters-only index,
** and the wanted chapter's entries as it goes. */
static int
xr_chapter_file(const char *path, const struct stat *st, int codex,
                const char *sid, const char *session, const char *anchor)
{
	struct xr_chapters ch = {0};
	struct xr_entries e;
	struct xr_claude *d;
	int fd, capped, rc, seek;

	if ((fd = xr_seam_open(path, st)) < 0)	/* there but unreadable: 3 */
		return errno == EACCES || errno == EPERM || errno == EIO
		       ? xr_failed() : xr_no_corpus();
	xr_entries_begin(&e, anchor, session, XR_CH_OUT);
	rc = seek = xr_chapter_seek(fd, st, codex, &e, &ch);
	if (seek > 0 && xr_seek_bytes)
		xr_pf_read(xr_seek_bytes);	/* #874: a seek that answered */
	if (rc == 0)
	{
		if (!(d = xr_claude_new()))
			rc = -1;
		else
		{
			if (codex)
				xr_claude_codex(d);
			xr_claude_entries(d, &e, (uint64_t)st->st_ino);
			rc = xr_claude_read(d, fd, (uint64_t)st->st_size, &capped);
			xr_claude_end(d, (uint64_t)st->st_ino, &ch);
			xr_claude_free(d);
		}
	}
	close(fd);
	dch_trace("xray chapter: seek=%d", seek);	/* 0: read whole */
	rc = rc < 0 ? xr_failed() : xr_chapter_out(session, sid, &ch, &e);
	xr_chapters_free(&ch);
	xr_entries_free(&e);
	return rc;
}

/* --chapter over (cfg, sid)'s transcript. */
static int
xr_chapter_claude(const char *cfg, const char *sid, const char *session,
                  const char *anchor)
{
	char path[2048], home[1400], project[1200];
	struct stat st;

	if (!cfg[0])
	{
		const char *h = getenv("HOME");

		if (!h || snprintf(home, sizeof home, "%s/.claude", h)
		    >= (int)sizeof home)
			return xr_no_corpus();
		cfg = home;
	}
	if (xr_claude_lookup(cfg, sid, path, sizeof path, &st, project,
	                     sizeof project) < 0)
		return xr_no_corpus();
	return xr_chapter_file(path, &st, 0, sid, session, anchor);
}

/* --chapter: a Claude session's transcript (live, ended or History: K8), a
** live Codex's rollout (7.4), else a live shell's ring, one read of it (the
** screen holds no marks, so no chapter). An ended shell, dch-lite, a ring
** that is off or paused: no corpus. A ring cleared mid-read took the anchor
** with it. */
static int
xr_chapter(const struct xr_target *t, const char *anchor)
{
	struct xr_chapters ch = {0};
	struct xr_entries e;
	struct xr_ring_acc *acc;
	struct ring_snap rs;
	struct cmd_info ci;
	struct crec c;
	struct xr_cx xc;
	char cfg[1400];
	int qc, fr, rc, cx;

	if (t->kind == XR_ENDED && !t->rec->sid[0] &&
	    xr_ended_codex(t->rec, &xc))
	{
		char path[2048];
		struct stat st;

		return xr_cx_lookup(xc.home, xc.tid, path, sizeof path, &st) == 0
		       ? xr_chapter_file(path, &st, 1, xc.tid, t->name, anchor)
		       : xr_no_corpus();
	}
	if (t->kind == XR_ENDED)
		return t->rec->sid[0] ? xr_chapter_claude(t->rec->acfg, t->rec->sid,
		                                          t->name, anchor)
		                      : xr_no_corpus();
	if ((qc = cmd_query(t->sock, &ci)) == -4)
		return xr_no_session();
	if (qc == 0 && xr_live_claude(&ci, &c))
	{
		cmd_info_free(&ci);
		xr_crec_cfg(&c, cfg, sizeof cfg);
		return cfg[0] ? xr_chapter_claude(cfg, c.sid, t->name, anchor)
		              : xr_no_corpus();
	}
	/* a live Codex: its rollout, never the ring under it (7.4); no
	** mapped thread or no rollout is no corpus */
	if (qc == 0 && (cx = xr_live_codex(&ci, &xc)) != 0)
	{
		char path[2048];
		struct stat st;

		cmd_info_free(&ci);
		return cx > 0 && xr_cx_lookup(xc.home, xc.tid, path, sizeof path,
		                              &st) == 0
		       ? xr_chapter_file(path, &st, 1, xc.tid, t->name, anchor)
		       : xr_no_corpus();
	}
	if (qc == 0)
		cmd_info_free(&ci);
	if (!(acc = calloc(1, sizeof *acc)))
		return xr_failed();
	xr_shell_begin(&acc->sh, &ch);
	xr_entries_begin(&e, anchor, t->name, XR_CH_OUT);
	acc->sh.want = &e;
	fr = ring_fetch(t->sock, &rs, xr_ring_rec, acc);
	xr_shell_end(&acc->sh);
	free(acc);
	if (fr == -1)
		rc = xr_no_session();
	else if (fr == -2 || (fr == 0 &&
	                      (rs.status & (DCH_RING_S_OFF | DCH_RING_S_PAUSED))))
		rc = xr_no_corpus();
	else if (fr == -4)
	{
		fputs("dch: chapter gone\n", stderr);
		rc = 1;
	}
	else
		rc = fr ? xr_failed() : xr_chapter_out(t->name, rs.sid, &ch, &e);
	xr_chapters_free(&ch);
	xr_entries_free(&e);
	return rc;
}

/* ---- dch --xray <n> --tasks --json (#319) ------------------------------ */

/* No corpus for --tasks: a configured command's failure (warn) is still
** said, as a source "none" answer; no command or a silent one, as before. */
static int
xr_tasks_none(const char *session, const char *sid, const char *warn)
{
	if (!warn || !warn[0])
		return xr_no_corpus();
	return xr_out_exit(xr_tasks_print(stdout, NULL, session, sid, 0,
	                                  warn, "tasks") == 0);
}

static int xr_sc_pass;
/* #773: the pass stored a count, or kept a fresh one */
static int xr_sc_kept;
static int xr_sc_fresh(const struct stat *st, const char *cwd, int live,
                       char *k, size_t cap);
static void xr_sc_store(size_t n, const char *k, long long until);
static void xr_side_put(const char *sock, const char *suf, const char *b,
                        int len);

/* #850: a live Claude session's socket: its schedules decode is saved in
** <sock>.schedules.state and the next read resumes it; NULL none */
static const char *xr_st_sock;
#define XR_SST_MAX	(64 << 20)	/* the state file's bytes, at most */
/* shortcut: a schedules read past 16 times the head + tail range (4.25
** GiB) keeps that range (partial); the prefiltered whole read is ~1 s per
** 1.4 GB */
#define XR_SCH_WHOLE	((uint64_t)16 * (xr_lim.head + xr_lim.tail))

/* the FNV-1a of fd's first min(upto, 4096) bytes, then (#877, XI110) of
** the 4096 before upto past those: a truncate past the head regrown past
** upto reads as another file; *hl the head's length; -1 a short read */
static int
xr_sst_head(int fd, uint64_t upto, uint64_t *hl, uint64_t *hh)
{
	char b[4096];
	size_t n = upto < sizeof b ? (size_t)upto : sizeof b, i;
	uint64_t h = 0xcbf29ce484222325ULL, at = 0;
	ssize_t got;

	*hl = n;
	for (;;)
	{
		while ((got = pread(fd, b, n, (off_t)at)) < 0 && errno == EINTR)
			;
		if (got != (ssize_t)n)
			return -1;
		for (i = 0; i < n; i++)
			h = (h ^ (unsigned char)b[i]) * 0x100000001b3ULL;
		if (at || upto <= sizeof b)
			break;
		at = upto - sizeof b < sizeof b ? sizeof b : upto - sizeof b;
		n = (size_t)(upto - at);
	}
	*hh = h;
	return 0;
}

/* the saved decode of the transcript fd (st), when <sock>.schedules.state
** holds one of this file (its inode, its head, no longer than it is) */
static struct xr_scheds *
xr_sst_load(int fd, const struct stat *st, struct xr_sch_state *ss)
{
	char p[1100], *b;
	struct xr_scheds *s = NULL;
	struct stat fs;
	uint64_t hl, hh;
	size_t got = 0;
	ssize_t r;
	int sf;

	if (!xr_st_sock ||
	    snprintf(p, sizeof p, "%s.schedules.state", xr_st_sock) >=
	    (int)sizeof p ||
	    (sf = open(p, O_RDONLY | O_NOFOLLOW | O_NONBLOCK)) < 0)
		return NULL;
	if (fstat(sf, &fs) == 0 && S_ISREG(fs.st_mode) &&
	    fs.st_uid == geteuid() && fs.st_size > 0 &&
	    fs.st_size <= XR_SST_MAX && (b = malloc((size_t)fs.st_size)))
	{
		while (got < (size_t)fs.st_size &&
		       ((r = read(sf, b + got, (size_t)fs.st_size - got)) > 0 ||
		        (r < 0 && errno == EINTR)))
			got += r > 0 ? (size_t)r : 0;
		if (got == (size_t)fs.st_size)
			s = xr_scheds_unpack(b, got, ss);
		free(b);
	}
	close(sf);
	if (s && (ss->ino != (uint64_t)st->st_ino ||
	          ss->scanned_to > (uint64_t)st->st_size ||
	          xr_sst_head(fd, ss->scanned_to, &hl, &hh) ||
	          hl != ss->hlen || hh != ss->hhash))
	{
		xr_scheds_free(s);
		s = NULL;
	}
	return s;
}

/* d's read of fd (st) from byte 0, saved for the next read */
static void
xr_sst_save(int fd, const struct stat *st, struct xr_claude *d,
            const struct xr_scheds *sc)
{
	struct xr_sch_state ss;
	size_t n;
	char *b;

	memset(&ss, 0, sizeof ss);
	xr_claude_mark(d, &ss);
	ss.ino = (uint64_t)st->st_ino;
	if (!xr_st_sock || xr_sst_head(fd, ss.scanned_to, &ss.hlen, &ss.hhash) ||
	    !(b = xr_scheds_pack(sc, &ss, &n)))
		return;
	if (n <= XR_SST_MAX)
		xr_side_put(xr_st_sock, ".schedules.state", b, (int)n);
	free(b);
}

/* A looked-up transcript (codex: a rollout), read as --json reads it, its
** task records gathered on the way; live >= 0: its schedules instead
** (#685), live the session's Claude running; cwd: the session's, for a
** durable cron's .claude/scheduled_tasks.json (#689), NULL none. */
static int
xr_tasks_file(const char *path, const struct stat *st, int codex,
              const char *sid, const char *session, const char *warn,
              int live, const char *cwd)
{
	struct xr_tasks *tk = NULL;
	struct xr_scheds *sc = NULL;
	struct xr_claude *d = NULL;
	struct xr_sch_state ss;
	int fd, capped = 0, rc = -1, hit = 0, whole, pf;
	char dw[128] = "", key[200] = "";

	if (live >= 0 && xr_sc_pass &&
	    xr_sc_fresh(st, codex ? NULL : cwd, live, key, sizeof key))
	{
		xr_sc_kept = 1;
		return 0;	/* #766: the stored count stands, nothing read */
	}
	if ((fd = xr_seam_open(path, st)) < 0)	/* there but unreadable: 3 */
		return errno == EACCES || errno == EPERM || errno == EIO
		       ? xr_failed() : xr_tasks_none(session, sid, warn);
	/* #850: a Claude transcript's schedules: the saved decode and the
	** bytes past it, else the whole file, prefiltered; saved after */
	whole = live >= 0 && !codex && (uint64_t)st->st_size <= XR_SCH_WHOLE;
	/* the tests' unfiltered decode to compare with: no prefilter, no state */
	pf = whole && !getenv("DCH_XRAY_NOPF");
	if (pf)
		hit = !!(sc = xr_sst_load(fd, st, &ss));
	if ((live < 0 ? !!(tk = xr_tasks_new())
	     : !!(sc || (sc = xr_scheds_new()))) &&
	    (d = xr_claude_new()))
	{
		if (codex)
			xr_claude_codex(d);
		if (tk)
			xr_claude_tasks(d, tk, (uint64_t)st->st_ino);
		else
			xr_claude_scheds(d, sc, (uint64_t)st->st_ino);
		if (whole)
		{
			if (pf)
				xr_claude_sched_pf(d);
			if (hit)
				xr_claude_resume(d, &ss);
			rc = xr_claude_tail(d, fd, hit ? ss.scanned_to : 0,
			                    (uint64_t)st->st_size);
			/* #877: --perf's bytes: the tail a resume read, the
			** whole file a fresh one (stamped by xr_claude_tail) */
			if (rc == 1)	/* shrank under the read */
				capped = 1, rc = 0;
			else if (rc == 0 && pf && (!hit ||
			                     xr_claude_next(d) != ss.scanned_to))
				xr_sst_save(fd, st, d, sc);
		}
		else
			rc = xr_claude_read(d, fd, (uint64_t)st->st_size, &capped);
	}
	close(fd);
	xr_claude_free(d);
	if (sc && rc >= 0 && !codex)
		xr_scheds_durable(sc, cwd, dw, sizeof dw);
	if (sc && rc >= 0 && xr_sc_pass)
	{
		long long now = (long long)time(NULL), until;
		size_t n = xr_scheds_pending(sc, live, now, &until);

		xr_sc_store(n, key, until);
	}
	rc = rc < 0 ? xr_failed()
	     : xr_out_exit((tk ? xr_tasks_print(stdout, tk, session, sid, capped,
	                                        warn, "tasks")
	                    : xr_scheds_print(stdout, sc, session, sid, capped,
	                                      warn && warn[0] ? warn : dw, live,
	                                      (long long)time(NULL))) == 0);
	xr_tasks_free(tk);
	xr_scheds_free(sc);
	return rc;
}

static int
xr_tasks_claude(const char *cfg, const char *sid, const char *session,
                const char *warn, int live, const char *cwd)
{
	char path[2048], home[1400], project[1200];
	struct stat st;

	if (!cfg[0])
	{
		const char *h = getenv("HOME");

		if (!h || snprintf(home, sizeof home, "%s/.claude", h)
		    >= (int)sizeof home)
			return xr_tasks_none(session, sid, warn);
		cfg = home;
	}
	if (xr_claude_lookup(cfg, sid, path, sizeof path, &st, project,
	                     sizeof project) < 0)
		return xr_tasks_none(session, sid, warn);
	return xr_tasks_file(path, &st, 0, sid, session, warn, live, cwd);
}

/* #321: a tasks_command's or memory_command's answer, printed as it
** arrives: the header at its first row (a title line can only come before
** it), each row as the runner hands it on. Nonzero (a write failed) ends
** the command. */
struct xr_tkc
{
	enum xcmd_kind kind;
	const char *session, *sid;
	const struct xcmd_result *res;
	unsigned long n;
	FILE *o;
	unsigned long pending;	/* XCMD_QUESTION: rows with status pending */
};

static int
xr_tkc_row(const char *line, void *arg)
{
	struct xr_tkc *k = arg;

	if (!k->n++)
	{
		fputs(k->kind == XCMD_TASK ? "{\"schema\":1,\"block\":\"tasks\""
		      : k->kind == XCMD_MEMORY ? "{\"schema\":1,\"block\":\"memory\""
		      : "{\"schema\":1", k->o);
		if (k->kind != XCMD_MEMORY)	/* --memory's header has neither */
		{
			fputs(",\"session\":", k->o);
			xr_put_str(k->o, k->session);
			fputs(",\"session_id\":", k->o);
			xr_put_str(k->o, k->sid);
		}
		fputs(",\"source\":\"command\",\"title\":", k->o);
		if (k->res->title[0])
			xr_put_str(k->o, k->res->title);
		else
			fputs("null", k->o);
		fputs(",\"partial\":false", k->o);
		if (k->kind == XCMD_QUESTION)
		{
			char ac[1024];

			if (dch_config_get("answer_command", ac, sizeof ac) > 0 &&
			    ac[0])
				fputs(",\"answer\":true", k->o);
		}
		fputs("}\n", k->o);
	}
	/* a row is canonical JSON: an unescaped quote is structure */
	if (k->kind == XCMD_QUESTION && strstr(line, "\"status\":\"pending\""))
		k->pending++;
	fputs(line, k->o);
	fputc('\n', k->o);
	return fflush(k->o) != 0 || ferror(k->o);
}

/* --answer (#692): its qid and checked text, set once by xray_main; and
** --notify's session (#693) */
static const char *xr_ans_qid, *xr_ans_text, *xr_ans_notify;

/* --notify (#693), once the ruling is recorded: "<qid> answered: <ruling>"
** (each LF and tab a space, runs of spaces one) to the session in this
** socket dir: its Claude through Claude's native inbox, its Codex by one
** --say, no retry. The "told" key into out. Best effort: nothing here
** changes the answer's exit. */
static void
xr_tell(char *out, size_t cap)
{
	struct cmd_info ci;
	struct crec r;
	char path[1100], *t, *o;
	const char *s, *via = NULL, *why = NULL;
	size_t n = strlen(xr_ans_qid) + strlen(xr_ans_text) + 12;
	long cx = 0;
	int ag = 0;

	if (!(t = malloc(n)))
		why = "failed";
	else
	{
		snprintf(t, n, "%s answered: %s", xr_ans_qid, xr_ans_text);
		for (o = t, s = t; *s; s++)
			if ((*s != ' ' && *s != '\n' && *s != '\t') || o[-1] != ' ')
				*o++ = *s == '\n' || *s == '\t' ? ' ' : *s;
		o[-(o[-1] == ' ')] = '\0';	/* the qid leads: never empty */
		session_sock_path(xr_ans_notify, path, sizeof path);
		if (cmd_query(path, &ci) != 0)
			why = "no_session";
		else
		{
			ag = ci.pid > 0 ? agent_front(ci.pid, &r, &cx) : 0;
			cmd_info_free(&ci);
		}
	}
	if (why)
		;
	else if (ag > 0)	/* Claude's own queue (OQ-214) */
	{
		via = "native";
		ag = dch_bridge_notify(r.pid, r.sid, t);
		why = ag == 0 ? NULL : ag == -1 ? "no_inbox" : "failed";
	}
	else if (ag < 0)
	{
		char *nm = (char *)(uintptr_t)xr_ans_notify;

		via = "say";
		say_quiet = 1;
		(void)do_say_verb(&nm, 1, &t, 1, 1);
		why = say_last == SAY_OK ? NULL : say_last < 0 ? "failed"
		      : say_code[say_last];
	}
	else
		why = "no_agent";
	free(t);
	snprintf(out, cap, ",\"told\":{\"session\":\"%s\"%s%s%s,\"ok\":%s%s%s%s}",
	         xr_ans_notify, via ? ",\"via\":\"" : "", via ? via : "",
	         via ? "\"" : "", why ? "false" : "true",
	         why ? ",\"why\":\"" : "", why ? why : "", why ? "\"" : "");
}

/* answer_command with the qid as its last word and the text on its stdin,
** the session as questions_command sees it: one result line, the exit
** (0 answered; 5 not open or no such question, the command's 5 or 3, 4;
** 3 refused, its 2, or failed; 1 no command). Its stdout is ignored. */
static const char *xr_qs_sock;	/* below */

/* #789: an answer changes the ledger every session's questions_command
** reads, so every kept answer in the socket dir goes (a regular file of
** ours named *.sock.questions.json), not only this session's */
static void
xr_qs_drop_all(void)
{
	static const char suf[] = ".sock.questions.json";
	char dir[1100], p[1400];
	struct dirent *e;
	struct stat st;
	size_t l, sl = sizeof suf - 1;
	char *sl_at;
	DIR *d;

	if (snprintf(dir, sizeof dir, "%s", xr_qs_sock) >= (int)sizeof dir ||
	    !(sl_at = strrchr(dir, '/')))
		return;
	*sl_at = '\0';
	if (!(d = opendir(dir)))
		return;
	while ((e = readdir(d)) != NULL)
		if ((l = strlen(e->d_name)) > sl &&
		    !strcmp(e->d_name + l - sl, suf) &&
		    snprintf(p, sizeof p, "%s/%s", dir, e->d_name) <
		    (int)sizeof p && lstat(p, &st) == 0 && S_ISREG(st.st_mode) &&
		    st.st_uid == getuid())
			unlink(p);
	closedir(d);
}

/* #795: <sock dir>/.questions.dropped, the time (us) of the last
** successful --answer: a questions run that started before it keeps
** nothing, and a kept answer from such a run reads as none */
static int
xr_qs_drop_path(char *p, size_t cap)
{
	const char *sl = xr_qs_sock ? strrchr(xr_qs_sock, '/') : NULL;

	return sl && snprintf(p, cap, "%.*s/.questions.dropped",
	                      (int)(sl - xr_qs_sock), xr_qs_sock) < (int)cap
	       ? 0 : -1;
}

static long long
xr_us_now(void)
{
	struct timeval tv;

	gettimeofday(&tv, NULL);
	return (long long)tv.tv_sec * 1000000 + tv.tv_usec;
}

/* the last drop (us), -1 none: a regular file of ours only, no symlink */
static long long
xr_qs_dropped(void)
{
	char p[1100], b[32];
	struct stat st;
	long long at = -1;
	ssize_t r = -1;
	int fd;

	if (xr_qs_drop_path(p, sizeof p) != 0 ||
	    (fd = open(p, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)) < 0)
		return -1;
	if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
	    st.st_uid == getuid())
		r = read(fd, b, sizeof b - 1);
	close(fd);
	if (r <= 0)
		return -1;
	b[r] = '\0';
	return sscanf(b, "%lld", &at) == 1 ? at : -1;
}

/* the drop time, written whole by rename (0600, O_EXCL|O_NOFOLLOW temp) */
static void
xr_qs_drop_mark(void)
{
	char p[1100], tmp[1200], b[32];
	int fd, len = snprintf(b, sizeof b, "%lld\n", xr_us_now());

	if (xr_qs_drop_path(p, sizeof p) != 0 ||
	    snprintf(tmp, sizeof tmp, "%s.%ld", p, (long)getpid()) >=
	    (int)sizeof tmp)
		return;
	unlink(tmp);
	if ((fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600)) < 0)
		return;
	if (write(fd, b, (size_t)len) != len || close(fd) != 0 ||
	    rename(tmp, p) != 0)
		unlink(tmp);
}

static int
xr_answer(struct xcmd_ctx *c, char *cmd, size_t cap)
{
	struct xcmd_result res;
	const char *why = NULL, *detail = NULL;
	char told[200] = "";
	int set = dch_config_get("answer_command", cmd, cap), rc = 3;

	if (set == 0 || (set > 0 && !cmd[0]))
	{
		fputs("{\"answered\":false,\"why\":\"no_command\"}\n", stdout);
		return fflush(stdout) == 0 && !ferror(stdout) ? 1 : xr_out_exit(0);
	}
	c->ref = xr_ans_qid;	/* define_command's last word, its - guard */
	c->input = xr_ans_text;
	memset(&res, 0, sizeof res);
	if (set < 0)
		detail = "answer_command: not a command line (the config line is "
		         "over 1023 bytes)";
	else
		(void)xcmd_rows(XCMD_ANSWER, c, NULL, NULL, &res);
	if (detail)
		why = "failed";
	else if (res.stopped)
		why = "failed", detail = "timeout";
	else if (res.ran && res.code == 0)
		rc = 0;
	else if (res.ran && (res.code == 3 || res.code == 4 || res.code == 5))
		why = res.code == 4 ? "no_question" : "not_open", rc = 5,
		detail = res.err;
	else if (res.ran && res.code == 2)	/* it rejected the qid or text */
		why = "refused", detail = res.err;
	else
		why = "failed", detail = res.err[0] ? res.err : res.warn;
	if (rc == 0 && xr_qs_sock)	/* #789: the list follows the answer */
	{
		xr_qs_drop_all();
		xr_qs_drop_mark();	/* #795: and runs in flight keep nothing */
	}
	if (rc == 0 && xr_ans_notify)	/* before the line: --say forks */
		xr_tell(told, sizeof told);
	fputs(rc ? "{\"answered\":false" : "{\"answered\":true", stdout);
	if (rc != 3)	/* failed names no id (the design's line) */
	{
		fputs(",\"id\":", stdout);
		xr_put_str(stdout, xr_ans_qid);
	}
	if (why)
	{
		fprintf(stdout, ",\"why\":\"%s\",\"detail\":", why);
		xr_put_str(stdout, detail);
	}
	fputs(told, stdout);
	fputs("}\n", stdout);
	return fflush(stdout) == 0 && !ferror(stdout) ? rc : xr_out_exit(0);
}

/* --questions on a live session (#755): its socket, so a clean run of
** questions_command leaves the pending count in <sock>.questions for
** --ls-json (the master's tick runs exactly this read); NULL otherwise */
static const char *xr_qs_sock;
static const char *xr_qs_name;
/* #766: xr_sc_pass, this run is the master's pass (DCH_LIST_PASS): after
** --questions it reads --schedules quietly, its pending count to
** <sock>.schedules */

/* b, len bytes, as <sock><suf>, replaced whole */
static void
xr_side_put(const char *sock, const char *suf, const char *b, int len)
{
	char p[1100], tmp[1200];
	struct stat st;
	int fd;

	if (!sock || len <= 0 ||
	    snprintf(p, sizeof p, "%s%s", sock, suf) >= (int)sizeof p ||
	    snprintf(tmp, sizeof tmp, "%s.%ld", p, (long)getpid()) >=
	    (int)sizeof tmp)
		return;
	unlink(tmp);
	if ((fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600)) < 0)
		return;
	if (write(fd, b, (size_t)len) != len || close(fd) != 0 ||
	    /* gone meanwhile: no sidecar outlives its session */
	    stat(sock, &st) != 0 || !S_ISSOCK(st.st_mode) ||
	    rename(tmp, p) != 0)
		unlink(tmp);
}

static void
xr_side_store(const char *suf, const char *b, int len)
{
	xr_side_put(xr_qs_sock, suf, b, len);
}

static void
xr_qs_store(unsigned long n)
{
	char b[32];
	const char *v;
	int a, b2;

	/* only a master that refreshes it (1.217.0+); an older or unknown one
	** would keep this count for ever (#760) */
	v = xr_qs_name ? session_version(xr_qs_name) : NULL;
	if (!v || sscanf(v, "%d.%d", &a, &b2) != 2 || a < 1 ||
	    (a == 1 && b2 < 217))
		return;
	xr_side_store(".questions", b, snprintf(b, sizeof b, "%lu\n", n));
}

/* #789: the last clean --questions answer of a live session, whole, in
** <sock>.questions.json: a line "K <key> <epoch>" (the key hashes the
** session id, questions_command and answer_command, so another
** conversation or command never gets it), then the lines as printed. The
** master's pass (every 60 s + 0-5 s) and any clean read rewrite it. A read
** finds it under XR_QS_FRESH_S old: the answer at once, no run; older, the
** same while questions_watch's stamp (a "W <hash>" line after the K line,
** #856) is unchanged; else the answer at once with "refreshing":true and
** one background refresh (xr_qs_refresh). Only when none can start does
** the read run the command and, failed or timed out, answer this with
** "stale":true. A regular file of ours under XR_QS_CAP only. 10 s: it
** absorbs a drawer's burst of reads, never hides a new question for long. */
#define XR_QS_FRESH_S 10L
#define XR_QS_CAP (4L << 20)
/* #902: the master's pass keeps the kept answer, no run, while its watch
** stamp is unchanged, up to this old: a file missing from questions_watch
** hides a new question no longer than this. #915: 60 min, not 10 (about
** 20 sessions ran ~95 runs an hour at 10 min, all on an unchanged stamp) */
#define XR_QS_FLOOR_S 3600L

/* #858: the live Claude's record (<cfg>/sessions/<pid>.json) the kept
** answer's sid came from, after the K line's numbers: xr_qs_fast reads the
** sid from it, no process walk. NULL: none (a Codex, a shell, the line
** an older dch wrote). */
static const char *xr_qs_rec;

/* FNV-1a of s and its NUL, on h */
static unsigned long long
xr_fnv(unsigned long long h, const char *s)
{
	const unsigned char *p = (const unsigned char *)s;

	do
		h = (h ^ *p) * 1099511628211ULL;
	while (*p++);
	return h;
}

static unsigned long long
xr_qs_key(const char *sid, const char *cmd)
{
	char ac[1024] = "";
	unsigned long long h = 1469598103934665603ULL;

	if (dch_config_get("answer_command", ac, sizeof ac) <= 0)
		ac[0] = '\0';
	h = xr_fnv(h, sid ? sid : "");
	h = xr_fnv(h, cmd);
	return xr_fnv(h, ac);
}

/* #856: the stamp of questions_watch's files (the ledger the command
** reads): a hash of that line and each file's device, inode, size and
** mtime (ns), a missing file as missing. 0: no exact key (no line, an
** empty one, or one that does not split as a command line does). */
static unsigned long long
xr_qs_watch(void)
{
	char line[1024], buf[2048], one[160], *av[65];
	unsigned long long h = 1469598103934665603ULL;
	struct stat st;
	int n, i;

	if (dch_config_get("questions_watch", line, sizeof line) <= 0 ||
	    (n = xcmd_argv(line, getenv("HOME"), buf, sizeof buf, av, 65)) < 0)
		return 0;
	h = xr_fnv(h, line);
	for (i = 0; i < n; i++)
	{
		h = xr_fnv(h, av[i]);
		if (stat(av[i], &st) != 0)
			snprintf(one, sizeof one, "-");
		else
		{
#ifdef __APPLE__
			const struct timespec *m = &st.st_mtimespec;
#else
			const struct timespec *m = &st.st_mtim;
#endif
			snprintf(one, sizeof one, "%llu %llu %lld %lld %ld",
			         (unsigned long long)st.st_dev,
			         (unsigned long long)st.st_ino, (long long)st.st_size,
			         (long long)m->tv_sec, (long)m->tv_nsec);
		}
		h = xr_fnv(h, one);
	}
	return h | 1;	/* never 0, "none" */
}

/* #856: one background refresh of this session's kept answer: `dch --xray
** <name> --questions --json` with DCH_QS_REFRESH=1 (it runs and keeps as
** the master's pass does, schedules aside), detached (two forks, setsid,
** stdio on /dev/null: nothing the one-shot waits for), niced to 10, and
** queued on <dir>/.questions.lock as every pass is, so runs stay one at a
** time machine-wide (a wait over 60 s gives up). <sock>.questions.refresh:
** the refresh holds its flock to its exit (one pending or running per
** session); it holds one line "<start> <fail> [<warn>]" (#861): the
** last start (us; a bare epoch in s from 1.269.0), at most one per
** XR_QS_FRESH_S, so a failing command is not rerun on every read; the
** start (us) of the last refresh that failed, 0 none since one landed
** clean (xr_qs_outcome), and its warn. A failure that started after the
** kept answer's run (t0, us) gives its warn in warn ("" none). 1: one is
** pending or running, or was started now; 2: none runs, the last started
** under 10 s ago; 0: none can start. */
#define XR_QS_WARN 400

/* #861: a .questions.refresh line: start and failure (us), the warn */
static void
xr_qs_rf_parse(char *b, long long *start, long long *fail, char *warn,
               size_t cap)
{
	char *e = strchr(b, '\n');
	int off = 0;

	if (e)
		*e = '\0';
	*start = *fail = 0;
	warn[0] = '\0';
	if (sscanf(b, "%lld %lld %n", start, fail, &off) < 2)
		*fail = 0;
	else if (off > 0)
		snprintf(warn, cap, "%s", b + off);
	if (*start > 0 && *start < 100000000000LL)	/* 1.269.0: seconds */
		*start *= 1000000;
}

/* #861: the line in place (the flock is on this inode): written over,
** then cut, so a reader never sees it empty */
static int
xr_qs_rf_write(int fd, long long start, long long fail, const char *warn)
{
	char b[XR_QS_WARN + 64];
	int n = snprintf(b, sizeof b, fail ? "%lld %lld %s\n" : "%lld 0\n",
	                 start, fail, warn);

	if (n <= 0 || n >= (int)sizeof b)
		return -1;
	return pwrite(fd, b, (size_t)n, 0) == n && ftruncate(fd, n) == 0 ? 0
	       : -1;
}

static int
xr_qs_refresh(long long t0, char *warn, size_t cap)
{
	char p[1100], dir[1100], lp[1200], nm[600], b[XR_QS_WARN + 64];
	const char *sl;
	long long last = 0, fail = 0, now = xr_us_now();
	struct stat st;
	ssize_t r;
	size_t nl;
	pid_t pid;
	int fd, e, ws;

	warn[0] = '\0';

	if (!xr_qs_sock || !dch_exe || !(sl = strrchr(xr_qs_sock, '/')) ||
	    (nl = strlen(sl + 1)) < 6 || nl - 5 >= sizeof nm ||
	    strcmp(sl + 1 + nl - 5, ".sock") != 0 ||
	    snprintf(p, sizeof p, "%s.questions.refresh", xr_qs_sock) >=
	        (int)sizeof p ||
	    snprintf(dir, sizeof dir, "%.*s", (int)(sl - xr_qs_sock),
	             xr_qs_sock) >= (int)sizeof dir ||
	    snprintf(lp, sizeof lp, "%s/.questions.lock", dir) >= (int)sizeof lp)
		return 0;
	memcpy(nm, sl + 1, nl - 5);
	nm[nl - 5] = '\0';
	if ((fd = open(p, O_RDWR | O_CREAT | O_NOFOLLOW | O_NONBLOCK |
	               O_CLOEXEC, 0600)) < 0)
		return 0;
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
	    st.st_uid != getuid())
	{
		close(fd);
		return 0;
	}
	e = flock(fd, LOCK_EX | LOCK_NB) != 0 ? errno : 0;
	if ((r = pread(fd, b, sizeof b - 1, 0)) > 0)
	{
		b[r] = '\0';
		xr_qs_rf_parse(b, &last, &fail, warn, cap);
		if (fail <= t0)	/* none, or the kept answer is newer */
			warn[0] = '\0';
	}
	if (e)
	{
		close(fd);
		return e == EWOULDBLOCK;	/* one is pending or running */
	}
	if (last > 0 && last <= now && now - last < XR_QS_FRESH_S * 1000000)
	{
		close(fd);
		return 2;
	}
	/* the last failure stays until one lands clean */
	if (xr_qs_rf_write(fd, now, fail, warn) != 0 || (pid = fork()) < 0)
	{
		(void)!ftruncate(fd, 0);
		close(fd);
		return 0;
	}
	if (pid == 0)
	{
		int nul = open("/dev/null", O_RDWR), lk, i;
		sigset_t none;

		if (nul < 0 || dup2(nul, 0) < 0 || dup2(nul, 1) < 0 ||
		    dup2(nul, 2) < 0 || fork() != 0)
			_exit(0);
		setsid();
		alarm(60);
		if ((lk = open(lp, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC,
		               0600)) < 0 || flock(lk, LOCK_EX) != 0)
			_exit(1);
		alarm(0);
		for (i = 3; i < 1024; i++)
			if (i != fd && i != lk)
				close(i);
		/* both locks go through exec, released when the run exits */
		fcntl(fd, F_SETFD, 0);
		fcntl(lk, F_SETFD, 0);
		setpriority(PRIO_PROCESS, 0, 10);
		sigemptyset(&none);
		sigprocmask(SIG_SETMASK, &none, NULL);
		if (setenv("DCH_SOCKET_DIR", dir, 1) != 0 ||
		    setenv("DCH_QS_REFRESH", "1", 1) != 0)
			_exit(1);
		unsetenv("DCH_LIST_PASS");
		execl(dch_exe, "dch", "--xray", nm, "--questions", "--json",
		      (char *)NULL);
		_exit(127);
	}
	close(fd);
	while (waitpid(pid, &ws, 0) < 0 && errno == EINTR)
		;
	return 1;
}

/* #861: a background refresh's outcome into <sock>.questions.refresh,
** whose flock this run holds (an fd from xr_qs_refresh, through exec):
** clean, the failure clears; failed or timed out, it is this run's start
** with its warn (control bytes as spaces, cut at a UTF-8 boundary). A file
** not locked is not the one this run holds (gone, made anew): left. */
static void
xr_qs_outcome(int clean, const char *warn)
{
	char p[1100], b[XR_QS_WARN + 64], wn[XR_QS_WARN], tmp[XR_QS_WARN];
	long long start = 0, fail = 0;
	struct stat st;
	ssize_t r;
	size_t i, n;
	int fd;

	if (!xr_qs_sock || snprintf(p, sizeof p, "%s.questions.refresh",
	                            xr_qs_sock) >= (int)sizeof p ||
	    (fd = open(p, O_RDWR | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)) < 0)
		return;
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
	    st.st_uid != getuid() || flock(fd, LOCK_EX | LOCK_NB) == 0 ||
	    errno != EWOULDBLOCK || (r = pread(fd, b, sizeof b - 1, 0)) <= 0)
	{
		close(fd);	/* closing drops a lock taken here only */
		return;
	}
	b[r] = '\0';
	xr_qs_rf_parse(b, &start, &fail, tmp, sizeof tmp);
	if (start <= 0)
		start = xr_us_now();
	n = strlen(warn);
	if (n >= sizeof wn)
		for (n = sizeof wn - 1; n > 0 && ((unsigned char)warn[n] & 0xC0) ==
		     0x80; n--)
			;
	for (i = 0; i < n; i++)
		wn[i] = (unsigned char)warn[i] < 0x20 || warn[i] == 0x7f ? ' '
		        : warn[i];
	wn[n] = '\0';
	(void)xr_qs_rf_write(fd, start, clean ? 0 : start, wn);
	close(fd);
}

/* the answer kept for key: its lines in a malloc'd *b (*n bytes, the first
** a JSON header), its questions_watch stamp in *w (0 none); its age in
** seconds, -1 with none (*b NULL) */
static long
xr_qs_cached(unsigned long long key, char **b, size_t *n,
             unsigned long long *w, long long *t0)
{
	char p[1100], *s, *e;
	struct stat st;
	unsigned long long k;
	long long at, us = -1, dr, now = (long long)time(NULL);
	size_t got = 0;
	ssize_t r;
	int fd, f;

	*b = NULL;
	*w = 0;
	if (!xr_qs_sock || snprintf(p, sizeof p, "%s.questions.json",
	                            xr_qs_sock) >= (int)sizeof p ||
	    (fd = open(p, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)) < 0)
		return -1;
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
	    st.st_uid != getuid() || st.st_size <= 0 || st.st_size > XR_QS_CAP ||
	    !(s = malloc((size_t)st.st_size + 1)))
	{
		close(fd);
		return -1;
	}
	while (got < (size_t)st.st_size &&
	       (r = read(fd, s + got, (size_t)st.st_size - got)) > 0)
		got += (size_t)r;
	close(fd);
	s[got] = '\0';
	/* "K <key> <epoch> <us>\n[W <stamp>\n]{…}\n…": the header a whole
	** JSON line; a run that started before the last --answer is none
	** (#795) */
	dr = xr_qs_dropped();
	if ((e = memchr(s, '\n', got)) && e[1] == 'W' &&
	    (sscanf(e + 1, "W %llx", w) != 1 ||
	     !(e = memchr(e + 1, '\n', got - (size_t)(e + 1 - s)))))
		e = NULL;
	if ((f = sscanf(s, "K %llx %lld %lld", &k, &at, &us)) < 2 || k != key ||
	    at > now || (dr >= 0 && dr > (f == 3 ? us : at * 1000000 + 999999)) ||
	    !e || e[1] != '{' ||
	    !(*b = memchr(e + 1, '\n', got - (size_t)(e + 1 - s))) ||
	    (*b)[-1] != '}')
	{
		free(s);
		*b = NULL;
		return -1;
	}
	*n = got - (size_t)(e + 1 - s);
	*t0 = f == 3 ? us : at * 1000000;
	memmove(s, e + 1, *n);
	*b = s;
	return (long)(now - at);
}

/* the kept answer, its header given "cached":true and "age"; stale, also
** "stale":true and the failed run's warn (unless it has one); with a
** background refresh on its way, "refreshing":true (#856) */
static int
xr_qs_print(const char *b, size_t n, long age, const char *warn,
            int refreshing)
{
	const char *nl = memchr(b, '\n', n);
	size_t h = (size_t)(nl - b), i;
	int has = 0;	/* the header's own warn (no memmem: glibc's is GNU) */

	for (i = 0; !has && i + 7 <= h; i++)
		has = !memcmp(b + i, "\"warn\":", 7);
	fwrite(b, 1, h - 1, stdout);
	printf(",\"cached\":true,\"age\":%ld", age);
	if (refreshing)
		fputs(",\"refreshing\":true", stdout);
	if (warn)
	{
		fputs(",\"stale\":true", stdout);
		if (warn[0] && !has)
		{
			fputs(",\"warn\":", stdout);
			xr_put_str(stdout, warn);
		}
	}
	fwrite(nl - 1, 1, n - h + 1, stdout);
	return xr_out_exit(fflush(stdout) == 0 && !ferror(stdout));
}

/* a clean run's lines (b, n bytes) as the kept answer for key; the epoch
** is the run's start (t0, us), so the age never understates. Started
** before the last --answer: nothing kept (#795). Too big to keep: the
** older kept answer goes too, never served as the last good list. */
static void
xr_qs_keep(unsigned long long key, const char *b, size_t n, long long t0,
           unsigned long long w)
{
	char p[1100], *s;
	int h;

	if (!xr_qs_sock || xr_qs_dropped() > t0)
		return;
	if (n == 0 || n > (size_t)XR_QS_CAP - 96 || !(s = malloc(n + 1600)))
	{
		if (snprintf(p, sizeof p, "%s.questions.json", xr_qs_sock) <
		    (int)sizeof p)
			unlink(p);
		return;
	}
	h = snprintf(s, 1500, "K %llx %lld %lld", key, t0 / 1000000, t0);
	if (xr_qs_rec && xr_qs_rec[0] == '/' && !strchr(xr_qs_rec, '\n') &&
	    strlen(xr_qs_rec) < 1400 &&
	    n + (size_t)h + strlen(xr_qs_rec) + 24 <= (size_t)XR_QS_CAP)
		h += snprintf(s + h, 1500 - (size_t)h, " %s", xr_qs_rec);
	if (w)	/* #856: the watch stamp, taken before the run */
		h += snprintf(s + h, 1600 - (size_t)h, "\nW %llx", w);
	s[h++] = '\n';
	memcpy(s + h, b, n);
	xr_side_store(".questions.json", s, h + (int)n);
	free(s);
}

/* #856: a read's kept answer (age s old, watch stamp w, its run's start
** t0 us): under XR_QS_FRESH_S, or questions_watch's stamp unchanged, as it
** is; else with "refreshing":true while a background refresh runs. #861:
** a refresh that failed after t0: "stale":true and its warn (#789's
** answer), "refreshing":true only while one runs. 1: printed, *rc its
** exit; 0: no refresh can start, the read runs the command itself. */
static int
xr_qs_serve(const char *b, size_t n, long age, unsigned long long w,
            long long t0, int *rc)
{
	char wn[XR_QS_WARN];
	int r;

	if (age < XR_QS_FRESH_S || (w && w == xr_qs_watch()))
		*rc = xr_qs_print(b, n, age, NULL, 0);
	else if ((r = xr_qs_refresh(t0, wn, sizeof wn)) == 0)
		return 0;
	else
		/* r==2: the flock was free, so none runs: stale, not refreshing */
		*rc = xr_qs_print(b, n, age, wn[0] ? wn : r == 2 ? "" : NULL,
		                  r == 1);
	return 1;
}

/* the master's pass or a background refresh (#856): the command runs */
static int
xr_qs_forced(void)
{
	return getenv("DCH_LIST_PASS") || getenv("DCH_QS_REFRESH");
}

/* #766: "<n>\n", and with a key "k <key> <until>\n" for xr_sc_fresh */
static void
xr_sc_store(size_t n, const char *k, long long until)
{
	char b[300];
	int len = k ? snprintf(b, sizeof b, "%zu\nk %s %lld\n", n, k, until)
	          : snprintf(b, sizeof b, "%zu\n", n);

	xr_sc_kept = 1;
	if (len > 0 && len < (int)sizeof b)
		xr_side_store(".schedules", b, len);
}

/* #766, the pass only: the key of what a schedules read counts (the
** transcript's inode, size and mtime, the durable file's size and mtime,
** live) into k; 1 when <sock>.schedules holds a count for that same key
** whose rows cannot expire before now, so the read is skipped. A
** transcript is append-only: same inode and size, same rows. */
static int
xr_sc_fresh(const struct stat *st, const char *cwd, int live, char *k,
            size_t cap)
{
	char p[PATH_MAX + 40], b[256];
	struct stat ds;
	long long until;
	size_t kl;
	int fd, r;

	memset(&ds, 0, sizeof ds);
	if (cwd && cwd[0] && snprintf(p, sizeof p, "%s/.claude/scheduled_tasks"
	    ".json", cwd) < (int)sizeof p && stat(p, &ds) != 0)
		memset(&ds, 0, sizeof ds);
	snprintf(k, cap, "%llu %lld %lld %lld %lld %d",
	         (unsigned long long)st->st_ino, (long long)st->st_size,
	         (long long)st->st_mtime, (long long)ds.st_size,
	         (long long)ds.st_mtime, live);
	if (!xr_qs_sock ||
	    snprintf(p, sizeof p, "%s.schedules", xr_qs_sock) >= (int)sizeof p ||
	    (fd = open(p, O_RDONLY | O_NOFOLLOW | O_NONBLOCK)) < 0)
		return 0;
	r = (int)read(fd, b, sizeof b - 1);
	close(fd);
	if (r <= 0)
		return 0;
	b[r] = '\0';
	/* "<count>\nk <key> <until>\n" */
	r = (int)strcspn(b, "\n");
	if (b[r] != '\n' || strncmp(b + r + 1, "k ", 2) != 0)
		return 0;
	kl = strlen(k);
	return !strncmp(b + r + 3, k, kl) && b[r + 3 + kl] == ' ' &&
	       sscanf(b + r + 4 + kl, "%lld", &until) == 1 &&
	       (until < 0 || (long long)time(NULL) < until);
}

/* The user's tasks_command or memory_command (their own dch config only),
** before any built-in source. 1: it gave a row and answered, *rc its exit;
** its stop or failure after rows is the done line's warn. 0: the built-in
** source answers, warn its header's ("" for no command, an empty answer).
** Never mixed. */
static int
xr_cmd(FILE *o, enum xcmd_kind kind, const char *session, const char *sid,
       const char *cwd, const char *agent, const char *asid, char *warn,
       size_t cap, int *rc)
{
	struct xcmd_result res;
	struct xr_tkc k = { kind, session, sid, &res, 0, o, 0 };
	char cmd[1024];
	const char *what = kind == XCMD_TASK ? "tasks_command" : kind ==
	                   XCMD_QUESTION ? "questions_command" : "memory_command";
	char hn[600], an[600], *mb = NULL, *cb = NULL;
	size_t ml = 0, cn = 0;
	unsigned long long key = 0, w = 0, wk = 0;
	long long t0, kt = 0;
	long age = -1;
	int set, clean, qs = kind == XCMD_QUESTION && xr_qs_sock;
	/* a session cwd not known: HOME, never the querying process's (a
	** dch serve ctl's is the peer's choice) */
	struct xcmd_ctx c = { cmd, session, cwd[0] ? cwd : getenv("HOME"),
	                      agent, asid, NULL, NULL, NULL, hn, an, NULL, NULL };

	warn[0] = '\0';
	if (kind == XCMD_ANSWER)
	{
		xr_names(session, hn, an, sizeof hn);
		*rc = xr_answer(&c, cmd, sizeof cmd);
		return 1;
	}
	if ((set = dch_config_get(what, cmd, sizeof cmd)) < 0)
		snprintf(warn, cap, "%s: not a command line (the config line is "
		         "over 1023 bytes)", what);
	if (set <= 0 || !cmd[0])
		return 0;
	if (qs)		/* #789: a live session's kept answer */
	{
		key = xr_qs_key(sid, cmd);
		age = xr_qs_cached(key, &cb, &cn, &w, &kt);
		/* kept: answered at once; the master's pass or a background
		** refresh runs the command (#856) */
		if (age >= 0 && !xr_qs_forced() &&
		    xr_qs_serve(cb, cn, age, w, kt, rc))
		{
			free(cb);
			return 1;
		}
		wk = xr_qs_watch();	/* #856: before the run */
		/* #902: the master's pass, questions_watch's stamp unchanged
		** and the answer under XR_QS_FLOOR_S: no run, <sock>.questions
		** as it is, when there is one (the schedules count still runs,
		** after) */
		if (age >= 0 && age < XR_QS_FLOOR_S && w && w == wk &&
		    getenv("DCH_LIST_PASS") &&
		    snprintf(an, sizeof an, "%s.questions", xr_qs_sock) <
		    (int)sizeof an && access(an, F_OK) == 0)
		{
			*rc = xr_qs_print(cb, cn, age, NULL, 0);
			free(cb);
			return 1;
		}
		/* the run's lines held until it is known clean */
		if ((o = open_memstream(&mb, &ml)) != NULL)
			k.o = o;
		else
			o = stdout, qs = 0;
	}
	/* the command's env only: never on a kept answer (#858, ~9 ms) */
	xr_names(session, hn, an, sizeof hn);
	t0 = xr_us_now();	/* #795: before the run, for xr_qs_keep */
	set = xcmd_rows(kind, &c, xr_tkc_row, &k, &res) != 0;
	clean = res.ran && res.code == 0 && !res.stopped;
	if (kind == XCMD_QUESTION && clean)
		xr_qs_store(k.pending);
	if (qs && getenv("DCH_QS_REFRESH"))	/* #861: for the reads after */
		xr_qs_outcome(clean, res.warn[0] ? res.warn
		              : "questions_command: failed");
	if (qs && !clean && cb)
	{
		/* failed or timed out: the last good answer, marked stale */
		fclose(o);
		free(mb);
		*rc = xr_qs_print(cb, cn, age, res.warn[0] ? res.warn
		                  : "questions_command: failed", 0);
		free(cb);
		return 1;
	}
	free(cb);
	if (!set && qs)	/* no row: xr_qs_none's answer, kept too */
		(void)xr_tasks_print(o, NULL, session, sid, 0, res.warn, NULL);
	else if (!set)
	{
		snprintf(warn, cap, "%s", res.warn);
		return 0;
	}
	if (set && !ferror(o))
	{
		fprintf(o, "{\"done\":true,\"count\":%lu,\"dropped\":%lu",
		        res.rows, res.skipped);
		if (res.warn[0])
		{
			fputs(",\"warn\":", o);
			xr_put_str(o, res.warn);
		}
		fputs("}\n", o);
	}
	if (qs)
	{
		set = fclose(o) == 0;
		if (clean)	/* not written whole: none kept (#795) */
			xr_qs_keep(key, set ? mb : NULL, set ? ml : 0, t0, wk);
		if (set && ml)
			fwrite(mb, 1, ml, stdout);
		free(mb);
		*rc = xr_out_exit(set && fflush(stdout) == 0 && !ferror(stdout));
		return 1;
	}
	*rc = xr_out_exit(fflush(o) == 0 && !ferror(o));
	return 1;
}

/* 1 when one of <dir>/<pid>.json, dir the record rec's own, ours or pid's
** (claude_sessions_dir), exists: a Claude's record may be there */
static int
xr_qs_rec_at(const char *rec, long pid)
{
	char d[1100], p[1200];
	const char *s = strrchr(rec, '/');
	struct stat st;
	int i;

	for (i = 0; i < 3; i++)
	{
		if (i == 0 && (!s || snprintf(d, sizeof d, "%.*s", (int)(s - rec),
		                              rec) >= (int)sizeof d))
			return 1;
		if (i > 0 && claude_sessions_dir(i == 1 ? 0 : pid, d, sizeof d) < 0)
			continue;
		if (snprintf(p, sizeof p, "%s/%ld.json", d, pid) >= (int)sizeof p ||
		    lstat(p, &st) == 0)
			return 1;
	}
	return 0;
}

/* #858: a live Claude session's kept answer (as xr_qs_serve answers it,
** #856) without claude_find's walk (~5 ms): the sid from the record the K line names, checked as
** crec_visit checks every record (live, interactive, procStart, below the
** session's child), and no other Claude's record for a process in the
** session's tree outside that Claude's own subtree (claude_find would
** count two then, or a shallower one). Anything else, 0: the full path.
** 1: printed, *rc its exit. Never on the master's pass. */
static int
xr_qs_fast(const struct cmd_info *ci, int *rc)
{
	char p[1100], line[1600], cmd[1024], body[8192], *cb, *nl;
	long tree[PROC_TREE_MAX], sub[PROC_TREE_MAX];
	struct crec_scan cs;
	struct stat st;
	unsigned long long k;
	long long at, us, kt = 0;
	ssize_t got;
	size_t cn;
	long age;
	int fd, off = 0, n, m, i, j;

	if (!xr_qs_sock || xr_qs_forced() || ci->pid <= 0 ||
	    !strcmp(ci->state, "held") ||
	    dch_config_get("questions_command", cmd, sizeof cmd) <= 0 ||
	    !cmd[0] ||
	    snprintf(p, sizeof p, "%s.questions.json", xr_qs_sock) >=
	        (int)sizeof p ||
	    (fd = open(p, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)) < 0)
		return 0;
	got = read(fd, line, sizeof line - 1);
	close(fd);
	if (got <= 0)
		return 0;
	line[got] = '\0';
	if (!(nl = strchr(line, '\n')) ||
	    sscanf(line, "K %llx %lld %lld %n", &k, &at, &us, &off) != 3 ||
	    off <= 0 || line[off] != '/')
		return 0;
	*nl = '\0';
	/* the record, read once whole, as visit_records_in reads one */
	if ((fd = open(line + off, O_RDONLY | O_NOFOLLOW | O_NONBLOCK |
	               O_CLOEXEC)) < 0)
		return 0;
	got = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
	      st.st_uid == getuid() && !(st.st_mode & 022) && st.st_size > 0 &&
	      st.st_size < (off_t)sizeof body ? read(fd, body, sizeof body) : -1;
	close(fd);
	if (got <= 0 || got != (ssize_t)st.st_size ||
	    memchr(body, '\0', (size_t)got))
		return 0;
	body[got] = '\0';
	memset(&cs, 0, sizeof cs);
	cs.root = ci->pid;
	cs.verify = 1;
	(void)crec_visit(line + off, body, (size_t)got, &cs);
	if (cs.n != 1 || !xr_uuid_shaped(cs.best.sid))
		return 0;
	n = proc_tree(ci->pid, tree, PROC_TREE_MAX);
	m = proc_tree(cs.best.pid, sub, PROC_TREE_MAX);
	if (n >= PROC_TREE_MAX || m >= PROC_TREE_MAX)
		return 0;
	for (i = 0; i < n; i++)
	{
		for (j = 0; j < m && sub[j] != tree[i]; j++)
			;
		if (j == m && xr_qs_rec_at(line + off, tree[i]))
			return 0;
	}
	/* its own pid's record in another config dir: two answers */
	if (claude_sessions_dir(0, p, sizeof p) == 0 &&
	    snprintf(line, sizeof line, "%s/%ld.json", p, cs.best.pid) <
	        (int)sizeof line && strcmp(line, cs.best.rec) &&
	    lstat(line, &st) == 0)
		return 0;
	age = xr_qs_cached(xr_qs_key(cs.best.sid, cmd), &cb, &cn, &k, &kt);
	/* #856: past 10 s, the same exact-by-watch or refreshing answer */
	i = age >= 0 && xr_qs_serve(cb, cn, age, k, kt, rc);
	free(cb);
	return i;
}

/* --questions (#652): questions_command's answer, else (no command, no
** row, a failure: its warn) source "none" and no row; no built-in list */
static int
xr_qs_none(const char *session, const char *sid, const char *warn)
{
	return xr_out_exit(xr_tasks_print(stdout, NULL, session, sid, 0,
	                                  warn, NULL) == 0);
}

/* a shell keeps neither list: source "none", the block's own header */
static int
xr_list_none(const char *session, const char *sid, const char *warn,
             int sch)
{
	if (sch && xr_sc_pass)
		xr_sc_store(0, NULL, -1);	/* #766: a shell's none */
	return xr_out_exit((sch ? xr_scheds_print(stdout, NULL, session, sid, 0,
	                                          warn, 0, 0)
	                    : xr_tasks_print(stdout, NULL, session, sid, 0,
	                                     warn, "tasks")) == 0);
}

/* --tasks: the user's tasks_command first (#321), whatever the session;
** else a Claude session's transcript (live or ended), a live Codex's
** rollout, as --chapter finds them (none found: no corpus); a shell, live
** or ended, keeps no task list: source "none". kind XCMD_QUESTION
** (--questions): the same session, command and header, xr_qs_none after.
** sch (--schedules, #685): the same sources' schedules block, no command;
** live is the Claude found running (an ended record's: not). */
static int
xr_list_q(const struct xr_target *t, enum xcmd_kind kind, int sch)
{
	struct ring_snap rs;
	struct cmd_info ci;
	struct crec c;
	struct xr_cx xc;
	char cfg[1400], path[2048], warn[XCMD_WARN_MAX] = "", cwd[PATH_MAX] = "";
	struct stat st;
	int qc, cx = 0, claude = 0, rc;

	if (t->kind == XR_ENDED && !t->rec->sid[0] &&
	    xr_ended_codex(t->rec, &xc))
	{
		/* #656: an ended Codex's rollout, as a live one's below */
		if (!sch && xr_cmd(stdout, kind, t->name, xc.tid, xc.cwd, "codex",
		                   xc.tid, warn, sizeof warn, &rc))
			return rc;
		if (kind == XCMD_QUESTION)
			return xr_qs_none(t->name, xc.tid, warn);
		return xr_cx_lookup(xc.home, xc.tid, path, sizeof path, &st) == 0
		       ? xr_tasks_file(path, &st, 1, xc.tid, t->name, warn,
		                       sch ? 0 : -1, NULL)
		       : xr_tasks_none(t->name, xc.tid, warn);
	}
	if (t->kind == XR_ENDED)
	{
		snprintf(cwd, sizeof cwd, "%s",
		         t->rec->acwd[0] ? t->rec->acwd : t->rec->cwd);
		if (!sch && xr_cmd(stdout, kind, t->name, t->rec->sid, cwd,
		                   t->rec->sid[0] ? "claude" : "", t->rec->sid, warn,
		                   sizeof warn, &rc))
			return rc;
		if (kind == XCMD_QUESTION)
			return xr_qs_none(t->name, t->rec->sid, warn);
		return t->rec->sid[0] ? xr_tasks_claude(t->rec->acfg, t->rec->sid,
		                                        t->name, warn, sch ? 0 : -1,
		                                        cwd)
		       : xr_list_none(t->name, "", warn, sch);
	}
	if ((qc = cmd_query(t->sock, &ci)) == -4)
		return xr_no_session();
	if (kind == XCMD_QUESTION || kind == XCMD_ANSWER || (sch && xr_sc_pass))
	{
		xr_qs_sock = t->sock;
		xr_qs_name = t->name;
	}
	if (kind == XCMD_QUESTION && qc == 0 && xr_qs_fast(&ci, &rc))
	{
		cmd_info_free(&ci);
		return rc;
	}
	if (qc == 0 && ci.pid > 0)
		(void)proc_cwd(ci.pid, cwd, sizeof cwd);
	claude = qc == 0 && xr_live_claude(&ci, &c);
	if (claude && kind == XCMD_QUESTION)
		xr_qs_rec = c.rec;
	if (!claude && qc == 0)
		cx = xr_live_codex(&ci, &xc);
	if (qc == 0)
		cmd_info_free(&ci);
	if (claude)
	{
		if (c.cwd[0])
			snprintf(cwd, sizeof cwd, "%s", c.cwd);
		if (!sch && xr_cmd(stdout, kind, t->name, c.sid, cwd, "claude",
		                   c.sid, warn, sizeof warn, &rc))
			return rc;
		if (kind == XCMD_QUESTION)
			return xr_qs_none(t->name, c.sid, warn);
		xr_crec_cfg(&c, cfg, sizeof cfg);
		if (sch)
			xr_st_sock = t->sock;	/* #850 */
		return cfg[0] ? xr_tasks_claude(cfg, c.sid, t->name, warn,
		                                sch ? 1 : -1, cwd)
		              : xr_tasks_none(t->name, c.sid, warn);
	}
	if (cx)
	{
		if (xc.cwd[0])
			snprintf(cwd, sizeof cwd, "%s", xc.cwd);
		if (!sch && xr_cmd(stdout, kind, t->name, xc.tid, cwd, "codex",
		                   xc.tid, warn, sizeof warn, &rc))
			return rc;
		if (kind == XCMD_QUESTION)
			return xr_qs_none(t->name, xc.tid, warn);
		return cx > 0 && xr_cx_lookup(xc.home, xc.tid, path, sizeof path,
		                              &st) == 0
		       ? xr_tasks_file(path, &st, 1, xc.tid, t->name, warn,
		                       sch ? 1 : -1, NULL)
		       : xr_tasks_none(t->name, xc.tid, warn);
	}
	/* the ring's header for the session_id, as the other forms give it */
	if (ring_fetch(t->sock, &rs, NULL, NULL) == -1)
		return xr_no_session();
	if (!sch && xr_cmd(stdout, kind, t->name, rs.sid, cwd, "", "", warn,
	                   sizeof warn, &rc))
		return rc;
	return kind == XCMD_QUESTION ? xr_qs_none(t->name, rs.sid, warn)
	       : xr_list_none(t->name, rs.sid, warn, sch);
}

static int
xr_tasks_q(const struct xr_target *t)
{
	return xr_list_q(t, XCMD_TASK, 0);
}

/* --memory (#322): a Claude session's memory directory (beside its
** transcript, ended or live) and instruction files, a live Codex's AGENTS.md
** files; the transcript or rollout read for the calls that touch them. A
** shell is source none. */
static int
xr_memory(const struct xr_target *t)
{
	char cfg[1400] = "", cwd[PATH_MAX] = "", sid[64] = "", path[2048];
	char project[1200], warn[XCMD_WARN_MAX];
	struct xm_req q;
	struct cmd_info ci;
	struct stat st;
	struct crec c;
	struct xr_cx xc;
	int qc, rc;

	memset(&q, 0, sizeof q);
	if (t->kind == XR_ENDED)
	{
		const struct hrec *h = t->rec;

		snprintf(cwd, sizeof cwd, "%s", h->acwd[0] ? h->acwd : h->cwd);
		if (h->sid[0])
		{
			q.agent = "claude";
			snprintf(cfg, sizeof cfg, "%s", h->acfg);
			snprintf(sid, sizeof sid, "%s", h->sid);
		}
		else if (xr_ended_codex(h, &xc))
		{
			/* #656: as a live Codex's, below */
			q.agent = "codex";
			snprintf(cfg, sizeof cfg, "%s", xc.home);
			snprintf(sid, sizeof sid, "%s", xc.tid);
			if (xr_cx_lookup(xc.home, xc.tid, path, sizeof path, &st) == 0)
			{
				q.path = path;
				q.st = &st;
			}
		}
	}
	else
	{
		if ((qc = cmd_query(t->sock, &ci)) == -4)
			return xr_no_session();
		if (qc == 0 && ci.pid > 0)
			(void)proc_cwd(ci.pid, cwd, sizeof cwd);
		if (qc == 0 && xr_live_claude(&ci, &c))
		{
			q.agent = "claude";
			if (c.cwd[0])
				snprintf(cwd, sizeof cwd, "%s", c.cwd);
			xr_crec_cfg(&c, cfg, sizeof cfg);
			snprintf(sid, sizeof sid, "%s", c.sid);
		}
		else if (qc == 0 && xr_live_codex(&ci, &xc) != 0)
		{
			q.agent = "codex";
			if (xc.cwd[0])
				snprintf(cwd, sizeof cwd, "%s", xc.cwd);
			snprintf(cfg, sizeof cfg, "%s", xc.home);
			snprintf(sid, sizeof sid, "%s", xc.tid);	/* DCH_AGENT_SESSION_ID */
			if (xc.tid[0] && xr_cx_lookup(xc.home, xc.tid, path,
			                              sizeof path, &st) == 0)
			{
				q.path = path;
				q.st = &st;
			}
		}
		if (qc == 0)
			cmd_info_free(&ci);
	}
	if (q.agent && !strcmp(q.agent, "claude"))
	{
		const char *h = getenv("HOME");

		if (!cfg[0] && h)	/* as xr_claude_ref */
			snprintf(cfg, sizeof cfg, "%s/.claude", h);
		if (xr_claude_lookup(cfg, sid, path, sizeof path, &st, project,
		                     sizeof project) == 0)
		{
			q.path = path;
			q.st = &st;
		}
	}
	q.cfg = cfg;
	q.cwd = cwd;
	/* the user's memory_command first (#321), whatever the session */
	if (xr_cmd(stdout, XCMD_MEMORY, t->name, NULL, cwd,
	           q.agent ? q.agent : "", sid, warn, sizeof warn, &rc))
		return rc;
	q.warn = warn;
	/* #898: a live session's bodies read before */
	if (t->kind != XR_ENDED && (q.bc = xm_bodies_new()))
		xr_mem_load(t->sock, q.bc);
	rc = xm_print(stdout, &q) == 0;
	if (q.bc)
		xr_mem_save(t->sock, q.bc);
	xm_bodies_free(q.bc);
	return xr_out_exit(rc);
}

/* --clear: MSG_RING_CLEAR to a live master; never the pty. The header and
** the clear go over one connection, so a session resolved by its ring
** session_id is cleared only while it still carries that id (shortcut: a
** --restart between the two still lands on the new image; upgrade with an
** XR1a clear that carries the expected id). */
static int
xr_clear(const struct xr_target *t)
{
	struct cmd_info ci;
	struct crec c;
	struct ring_snap rs;
	struct ctl_reader r = {0};
	unsigned char payload[PKT_MAX], type;
	unsigned int len;
	char sid[64] = "";
	const char *corpus = "shell";
	struct xr_cx xc;
	int qc, claude = 0, agent = 0, s, novt = 0, fr, cleared, cx;

	if ((qc = cmd_query(t->sock, &ci)) == -4)
		return xr_no_session();
	if (qc == 0 && xr_live_claude(&ci, &c))
	{
		claude = agent = 1;
		corpus = "claude";
		snprintf(sid, sizeof sid, "%s", c.sid);
	}
	/* the master ignores a clear while any Claude runs (dch_agent_probe:
	** claude_find != 0), so two Claudes or a non-UUID sid clear nothing */
	else if (qc == 0 && ci.pid > 0 && claude_find(ci.pid, 1, &c) != 0)
		agent = 1;
	/* a Codex's corpus is its rollout, never cleared; unmapped, none */
	else if (qc == 0 && (cx = xr_live_codex(&ci, &xc)) != 0)
	{
		claude = agent = 1;
		corpus = cx > 0 ? "codex" : "none";
		snprintf(sid, sizeof sid, "%s", xc.tid);
	}
	if (qc == 0)
		cmd_info_free(&ci);
	if ((s = control_connect_path(t->sock)) < 0)
		return xr_no_session();
	fr = ring_fetch_fd(s, &rs, NULL, NULL);
	if (fr == 0 && t->sid[0] && strcmp(rs.sid, t->sid) != 0)
	{
		close(s);	/* another image took the name: not ours */
		return xr_no_session();
	}
	if (fr == 0 && !claude)
		snprintf(sid, sizeof sid, "%s", rs.sid);
	if (fr == 0 && (rs.status & DCH_RING_S_OFF))
		free(screen_tail(t->sock, &novt));
	if (fr == -2 || novt)
	{
		close(s);
		fputs("dch: no x-ray corpus\n", stderr);
		return 1;
	}
	if (fr != 0)
	{
		close(s);
		return fr == -1 ? xr_no_session() : xr_failed();
	}
	cleared = !agent && !(rs.status & (DCH_RING_S_OFF | DCH_RING_S_PAUSED));
	if (!claude && (rs.status & DCH_RING_S_OFF))
		corpus = "none";
	/* no ring to clear: the mirror stays (QA 1.44 MED-1) */
	if (cleared)
		send_ctl(s, MSG_RING_CLEAR, NULL, 0);
	if (cleared &&
	    (ctl_next_frame(s, &r, CTL_IDLE_MS, &type, payload, &len) != 1 ||
	     type != MSG_ACK || len != DCH_ST_OK))
	{
		close(s);	/* a hang-up before the ack: the session is gone */
		return r.eof ? xr_no_session() : xr_failed();
	}
	close(s);
	dch_trace("xray clear: ring_cleared=%d", cleared);
	fputs("{\"schema\":1,\"session\":", stdout);
	xr_put_str(stdout, t->name);
	fputs(",\"session_id\":", stdout);
	xr_put_str(stdout, sid);
	printf(",\"corpus\":\"%s\",\"ring_cleared\":%s}\n", corpus,
	       cleared ? "true" : "false");
	return xr_out_exit(fflush(stdout) == 0 && !ferror(stdout));
}

/* ---- dch --xray <n> --follow --json (#136, XR2b; spec 3.3) -------------- */

/* One loop: the target's answer as a snapshot line, then deltas as the
** corpus moves (xr_delta: a diff against what was written, so the deltas
** applied are the --json of the same moment). A reset goes round again, so
** a snapshot always follows it. Events only, never a timer (K3): the one
** finite wait is the coalescing deadline, armed only while an event waits;
** the one exception, a paused shell follow polls the Claude count once a
** second (LOW-X16). */
#define XF_BATCH_MS 250		/* 3.3: at most one batch per 250 ms */
#define XF_CLAUDES_MS 1000L	/* paused: the Claude count's poll (LOW-X16) */
#define XF_EVICT_KEYS 256	/* proposal 11.6: past this, one reset ... */
#define XF_EVICT_MS 1000	/* ... at most once a second */
#define XF_SLICE (4u << 20)	/* the full pass: bytes between events */
#define XF_FAST (2ull << 20)	/* the first paint's window (#447, #851) */
#define XF_JOBBUF (4 << 20)	/* a block run's socket buffer (#849) */
#define XF_RESET (-1)
#define XF_TASKS_MS 5000L	/* --tasks: a tasks_command's run (#446) */
#define XF_MEM_MS 30000L	/* --memory: the rows listed, memory_command */
/* XF_MEM_MS; DCH_XRAY_MEVERY=<ms> lowers it, as for the view (tests only) */
static long
xf_mem_ms(void)
{
	const char *e = getenv("DCH_XRAY_MEVERY");
	long ms = e ? atol(e) : 0;

	return ms > 0 && ms < XF_MEM_MS ? ms : XF_MEM_MS;
}

/* XF_TASKS_MS; DCH_XRAY_TEVERY=<ms> lowers it (tests only) */
static long
xf_tasks_ms(void)
{
	const char *e = getenv("DCH_XRAY_TEVERY");
	long ms = e ? atol(e) : 0;

	return ms > 0 && ms < XF_TASKS_MS ? ms : XF_TASKS_MS;
}

#define XF_MEMRE_MS 1000L	/* --memory: the re-list after a dir event (#449) */
enum { XE_FILE = 1, XE_ROT = 2, XE_CONN = 4, XE_OUT = 8, XE_MEM = 16,
       XE_JOB = 32 };

struct xf_cl;

struct xf
{
	const struct xr_target *t;
	struct xr_sent *sent;
	int q;			/* kqueue, or inotify; -1 none */
	int conn;		/* the subscribed control connection, -1 none */
	struct ctl_reader rd;
#ifdef __linux__
	int wf, wd;		/* inotify watches: the transcript, its dir */
	int wd2;		/* a Codex's second dir (7.4) */
#else
	int dirfd, dirfd2;
#endif
	long long last;		/* the last batch (a snapshot is one) */
	long long evict_at;	/* the last "evicted" reset, -1 none */
	long gap;		/* the coalescing interval: 250 ms, or twice the
				** last build when that is longer */
	int pending, rc;
	int relost;		/* a "restarted" reset, no frame drained since */
	long long img[2];	/* that reset's master image: xf_image */
	const char *why;	/* XF_RESET's reason, for the next snapshot */
	unsigned long woke, timed;	/* 9.5's no-timer seam */
	/* --tasks, --memory (#446): blocks [0] and [1], whole after each
	** snapshot, then a row's line when it moves; --schedules (#686): block
	** [2] the same way, built in only (no command) */
	int tasks, memory, schedules;
	int cmd[2];		/* tasks_command, memory_command set */
	int ran[2];		/* the command has answered once (#783) */
	char *blk[3];		/* the block last written */
	char *cmdout[3];	/* the command's last answer, NULL: built in */
	char warn[3][XCMD_WARN_MAX];
	/* the Claude (or Codex) that left: its schedules, printed not live
	** in the shell the stream resets to (#686); NULL none */
	struct xr_scheds *sc_gone;
	char sid_gone[64];
	int capped_gone, dead;	/* dead: the session ended, its last block */
	long long sc_at;	/* xr_now_ms when a pending row expires, 0 none */
	long long at[2];	/* the command's next run; [1] the listing's */
	long tms;		/* the tasks command's cadence: doubled per same
				** answer up to 6x xf_tasks_ms (#532), 0 unset */
	pid_t job[2];		/* the command's run, a child of ours, 0 none */
	unsigned long long jkey[2];	/* #849: xf_key of the last answer's args */
	unsigned long long rkey[2];	/* #865: xf_key of the run in flight's */
	int jfd[2];		/* its answer's pipe, -1 none (#461) */
	char *jbuf[2];		/* the answer read so far */
	size_t jn[2];
	int mdirty;		/* the memory dir moved */
	long long mretry;	/* ms clock: one more listing, 0 none (#449) */
	unsigned long mtouched;	/* xm_live_touched at the last block */
	struct xf_cl *cl;	/* a Claude's or Codex's sources, else NULL */
	const char *sid, *agent;	/* the blocks' session_id, agent */
	char cwd[PATH_MAX];
#ifdef __linux__
	int wm;			/* the memory dir's watch */
#else
	int mdirfd;
#endif
	int pl;			/* its start logged (#894) */
};

static int
xf_watch_open(struct xf *f)
{
	f->conn = -1;
	memset(&f->rd, 0, sizeof f->rd);
#ifdef __linux__
	f->wf = f->wd = f->wd2 = f->wm = -1;
	f->q = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
#else
	struct kevent ev;

	f->dirfd = f->dirfd2 = f->mdirfd = -1;
	if ((f->q = kqueue()) >= 0)
	{
		/* EV_CLEAR: once per drain, and EV_EOF when the reader leaves,
		** so an idle follower ends at once (a pipe gives no POLLHUP) */
		EV_SET(&ev, 1, EVFILT_WRITE, EV_ADD | EV_CLEAR, 0, 0, NULL);
		(void)kevent(f->q, &ev, 1, NULL, 0, NULL);
		(void)fcntl(f->q, F_SETFD, FD_CLOEXEC);
		/* #865: a run kept over a reset wakes the new queue */
		for (int b = 0; b < 2; b++)
			if (f->jfd[b] >= 0)
			{
				EV_SET(&ev, f->jfd[b], EVFILT_READ, EV_ADD, 0, 0,
				       NULL);
				(void)kevent(f->q, &ev, 1, NULL, 0, NULL);
			}
	}
#endif
	return f->q < 0 ? -1 : 0;
}

/* The follow's runs, for its signal handler (#468) */
static volatile sig_atomic_t xf_jobs[2];
static const int xf_sigs[] = { SIGTERM, SIGINT, SIGHUP };

/* The follow is ending: its runs (their command groups with them, as
** xcmd's handler does) before it goes, then the signal's own end. */
static void
xf_sig(int sig)
{
	int b;

	for (b = 0; b < 2; b++)
		if (xf_jobs[b] > 0)
		{
			kill((pid_t)xf_jobs[b], SIGTERM);
			while (waitpid((pid_t)xf_jobs[b], NULL, 0) < 0 &&
			       errno == EINTR)
				;
		}
	signal(sig, SIG_DFL);
	raise(sig);
}

/* Block b's command run (#461) over: SIGTERM (xcmd's handler takes the
** command's group with it), reaped, its pipe closed. */
static void
xf_job_kill(struct xf *f, int b)
{
	if (f->job[b] > 0)
	{
		kill(f->job[b], SIGTERM);
		/* out of xf_sig's reach before the reap frees the pid */
		xf_jobs[b] = 0;
		while (waitpid(f->job[b], NULL, 0) < 0 && errno == EINTR)
			;
	}
	if (f->jfd[b] >= 0)
		close(f->jfd[b]);
	free(f->jbuf[b]);
	f->job[b] = 0;
	f->jfd[b] = -1;
	f->jbuf[b] = NULL;
	f->jn[b] = 0;
}

/* #865: a reset keeps the runs in flight (the follow's end kills them);
** xf_job_stale ends one whose args the reset changed */
static void
xf_watch_close(struct xf *f)
{
	if (f->conn >= 0)
		close(f->conn);
#ifndef __linux__
	if (f->dirfd >= 0)
		close(f->dirfd);
	if (f->dirfd2 >= 0)
		close(f->dirfd2);
	if (f->mdirfd >= 0)
		close(f->mdirfd);
	f->dirfd = f->dirfd2 = f->mdirfd = -1;
#else
	f->wm = -1;	/* its inotify fd closes below */
#endif
	if (f->q >= 0)
		close(f->q);
	f->conn = f->q = -1;
}

static void
xf_watch_conn(struct xf *f, int s)
{
	f->conn = s;
	memset(&f->rd, 0, sizeof f->rd);	/* a new connection: no old EOF */
#ifndef __linux__
	{
		struct kevent ev;

		EV_SET(&ev, s, EVFILT_READ, EV_ADD, 0, 0, NULL);
		(void)kevent(f->q, &ev, 1, NULL, 0, NULL);
	}
#endif
}

/* The transcript (its fd: the inode we read) and its project dir. */
static void
xf_watch_file(struct xf *f, int fd, const char *dir)
{
#ifdef __linux__
	char p[64];

	if (fd >= 0)
	{
		snprintf(p, sizeof p, "/proc/self/fd/%d", fd);
		f->wf = inotify_add_watch(f->q, p, IN_MODIFY | IN_DELETE_SELF |
		                          IN_MOVE_SELF);
	}
	if (dir && f->wd >= 0)
		(void)inotify_rm_watch(f->q, f->wd);	/* moved (LOW-6) */
	if (dir)
		f->wd = inotify_add_watch(f->q, dir, IN_CREATE | IN_MOVED_TO |
		                          IN_DELETE | IN_ONLYDIR);
#else
	struct kevent ev[2];
	int n = 0;

	if (dir && f->dirfd >= 0)
		close(f->dirfd);	/* moved (LOW-6): its kevent goes with it */
	if (fd >= 0)
		EV_SET(&ev[n++], fd, EVFILT_VNODE, EV_ADD | EV_CLEAR,
		       NOTE_WRITE | NOTE_EXTEND | NOTE_ATTRIB | NOTE_DELETE |
		       NOTE_RENAME, 0,
		       NULL);
#ifdef O_EVTONLY
	if (dir && (f->dirfd = open(dir, O_EVTONLY | O_DIRECTORY |
	                                 O_CLOEXEC)) >= 0)
#else
	if (dir && (f->dirfd = open(dir, O_RDONLY | O_DIRECTORY |
	                                 O_CLOEXEC)) >= 0)
#endif
		EV_SET(&ev[n++], f->dirfd, EVFILT_VNODE, EV_ADD | EV_CLEAR,
		       NOTE_WRITE, 0, NULL);
	if (n)
		(void)kevent(f->q, ev, n, NULL, 0, NULL);
#endif
	dch_trace("xray follow: watch file=%d dir=%d", fd >= 0, dir != NULL);
}

/* A second dir whose entries changing is a rotation (a Codex's snapshot
** dir beside its day dir, 7.4). */
static void
xf_watch_dir2(struct xf *f, const char *dir)
{
#ifdef __linux__
	f->wd2 = inotify_add_watch(f->q, dir, IN_CREATE | IN_MOVED_TO |
	                           IN_DELETE | IN_MOVED_FROM | IN_ONLYDIR);
#else
	struct kevent ev;

#ifdef O_EVTONLY
	if ((f->dirfd2 = open(dir, O_EVTONLY | O_DIRECTORY | O_CLOEXEC)) >= 0)
#else
	if ((f->dirfd2 = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) >= 0)
#endif
	{
		EV_SET(&ev, f->dirfd2, EVFILT_VNODE, EV_ADD | EV_CLEAR, NOTE_WRITE,
		       0, NULL);
		(void)kevent(f->q, &ev, 1, NULL, 0, NULL);
	}
#endif
	dch_trace("xray follow: watch dir2");
}

/* A Claude's session record, in dir2's place (QA 1.52.0 LOW-6): a /clear
** rewrites it in place, maybe after its new transcript appeared, which no
** other watch sees. Opened again before each question, so a record
** replaced by a rename stays watched. */
static void
xf_watch_rec(struct xf *f, const char *path)
{
#ifdef __linux__
	f->wd2 = inotify_add_watch(f->q, path, IN_MODIFY | IN_ATTRIB |
	                           IN_DELETE_SELF | IN_MOVE_SELF);
#else
	struct kevent ev;

	if (f->dirfd2 >= 0)
		close(f->dirfd2);
#ifdef O_EVTONLY
	if ((f->dirfd2 = open(path, O_EVTONLY | O_CLOEXEC)) >= 0)
#else
	if ((f->dirfd2 = open(path, O_RDONLY | O_CLOEXEC)) >= 0)
#endif
	{
		EV_SET(&ev, f->dirfd2, EVFILT_VNODE, EV_ADD | EV_CLEAR,
		       NOTE_WRITE | NOTE_EXTEND | NOTE_DELETE | NOTE_RENAME, 0,
		       NULL);
		(void)kevent(f->q, &ev, 1, NULL, 0, NULL);
	}
#endif
}

/* --memory (#446): the memory dir beside the transcript, its entries
** (inotify: its files' writes too; kqueue sees an edit in place at the
** 30 s listing); once there, so made late it is watched from the next
** XE_ROT. A dir removed and made again: shortcut, seen at the listing. */
static void
xf_watch_mem(struct xf *f, const char *transcript)
{
	const char *sl = strrchr(transcript, '/');
	char d[2048 + 8];

	if (!sl || (size_t)snprintf(d, sizeof d, "%.*s/memory",
	                            (int)(sl - transcript), transcript)
	           >= sizeof d)
		return;
#ifdef __linux__
	if (f->wm < 0)
		f->wm = inotify_add_watch(f->q, d, IN_CREATE | IN_DELETE |
		                          IN_MOVED_TO | IN_MOVED_FROM |
		                          IN_CLOSE_WRITE | IN_ONLYDIR);
#else
	struct kevent ev;

	if (f->mdirfd >= 0)
		return;
#ifdef O_EVTONLY
	if ((f->mdirfd = open(d, O_EVTONLY | O_DIRECTORY | O_CLOEXEC)) >= 0)
#else
	if ((f->mdirfd = open(d, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) >= 0)
#endif
	{
		EV_SET(&ev, f->mdirfd, EVFILT_VNODE, EV_ADD | EV_CLEAR, NOTE_WRITE,
		       0, NULL);
		(void)kevent(f->q, &ev, 1, NULL, 0, NULL);
	}
#endif
}

/* The events in, waiting at most ms (-1: until one comes). */
static int
xf_wait(struct xf *f, long ms)
{
	int ev = 0, k, n;

	if (ms > 0)
	{
		f->timed++;
		dch_trace("xray follow: deadline %ld ms", ms);
	}
#ifdef __linux__
	{
		struct pollfd p[5] = { { f->q, POLLIN, 0 }, { 1, 0, 0 },
		                       { f->conn, POLLIN, 0 },
		                       { f->jfd[0], POLLIN, 0 },
		                       { f->jfd[1], POLLIN, 0 } };
		char buf[4096] __attribute__((aligned(8)));
		ssize_t got;

		n = poll(p, 5, (int)ms);	/* a -1 fd is skipped */
		if (n > 0 && (p[1].revents & (POLLERR | POLLHUP | POLLNVAL)))
			ev |= XE_OUT;
		if (n > 0 && (p[3].revents || p[4].revents))
			ev |= XE_JOB;
		if (n > 0 && f->conn >= 0 && p[2].revents)
			ev |= XE_CONN;
		while (n > 0 && (p[0].revents & POLLIN) &&
		       (got = read(f->q, buf, sizeof buf)) > 0)
		{
			for (k = 0; k + (int)sizeof(struct inotify_event) <= got;)
			{
				const struct inotify_event *e =
				    (const struct inotify_event *)(buf + k);

				if (e->wd == f->wf)
					ev |= e->mask & IN_MODIFY ? XE_FILE : XE_ROT;
				else if (e->wd == f->wm)
					ev |= XE_MEM;
				else if (e->wd == f->wd || e->wd == f->wd2)
					ev |= XE_ROT;
				k += (int)sizeof *e + (int)e->len;
			}
		}
	}
#else
	{
		struct kevent out[8];
		struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };

		n = kevent(f->q, NULL, 0, out, 8, ms < 0 ? NULL : &ts);
		for (k = 0; k < n; k++)
			if (out[k].filter == EVFILT_WRITE)
				ev |= out[k].flags & EV_EOF ? XE_OUT : 0;
			else if (out[k].filter == EVFILT_READ)
				ev |= (int)out[k].ident == f->jfd[0] ||
				      (int)out[k].ident == f->jfd[1] ? XE_JOB
				      : XE_CONN;
			else if ((int)out[k].ident == f->mdirfd)
				ev |= XE_MEM;
			else if ((int)out[k].ident == f->dirfd ||
			         (int)out[k].ident == f->dirfd2)
				ev |= XE_ROT;
			else
				ev |= out[k].fflags & (NOTE_DELETE | NOTE_RENAME)
				      ? XE_ROT | XE_FILE : XE_FILE;
	}
#endif
	if (n < 0 && errno != EINTR)
		ev |= XE_OUT;	/* the wait itself failed: end, never spin */
	if (n > 0 || ms != 0)
	{
		f->woke++;
		dch_trace("xray follow: woke ev=%d", ev);
	}
	return ev;
}

/* Frames already in, and those the socket holds: 1 a wake, 0 none, -1 the
** connection is gone (the master exited, or --restart dropped it). */
static int
xf_drain(struct xf *f)
{
	unsigned char payload[PKT_MAX], type;
	unsigned int len;
	int rc, wake = 0;

	if (f->conn < 0)
		return 0;
	while ((rc = ctl_next_frame(f->conn, &f->rd, 0, &type, payload,
	                            &len)) == 1)
	{
		wake |= type == MSG_RING_WAKE;
		f->relost = 0;	/* the master spoke after the snapshot */
	}
	return rc < 0 ? -1 : wake;
}

/* The master image serving the session: its .ver sidecar's inode and
** mtime. Each start unlinks and creates it before it serves (master.c
** write_version_sidecar), and --restart drops us just before its execv, so
** a master that answered has stamped it; {0, 0} when missing. */
static void
xf_image(const struct xf *f, long long img[2])
{
	char p[sizeof f->t->sock + 4];
	struct stat st;

	img[0] = img[1] = 0;
	snprintf(p, sizeof p, "%s.ver", f->t->sock);
	if (lstat(p, &st) != 0)
		return;
	img[0] = (long long)st.st_ino;
#ifdef __APPLE__
	img[1] = st.st_mtimespec.tv_sec * 1000000000LL + st.st_mtimespec.tv_nsec;
#else
	img[1] = st.st_mtim.tv_sec * 1000000000LL + st.st_mtim.tv_nsec;
#endif
}

/* The master's connection dropped: a --restart when a master answers on
** the socket again (its new image), so a reset and a new snapshot (QA
** 1.65.0 LOW-V27); else the session ended, exit 0. After such a reset, with
** no frame drained since, a loss is another --restart only when the image
** changed (QA 1.67.0 LOW-A3: however fast they come; an idle session sends
** no frame, QA 1.66.0 MED-A1); the same image hanging up again (an old one,
** a refused subscription, a broken master) ends it, at any delay (LOW-A4). */
static int
xf_lost(struct xf *f)
{
	struct cmd_info ci;
	long long img[2];

	if (cmd_query(f->t->sock, &ci) != 0)
		return 0;
	cmd_info_free(&ci);
	xf_image(f, img);
	if (f->relost && img[0] == f->img[0] && img[1] == f->img[1])
		return 0;
	f->img[0] = img[0];
	f->img[1] = img[1];
	f->relost = 1;
	f->why = "restarted";
	return XF_RESET;
}

/* A write failed: the reader left (EPIPE, exit 0), else 3. */
static int
xf_out(struct xf *f)
{
	if (fflush(stdout) == 0 && !ferror(stdout))
		return 0;
	f->rc = xr_out_exit(0);
	return 1;
}

static int
xf_line(struct xf *f, const char *what, const char *v)
{
	printf("{\"schema\":1,\"%s\":{%s}}\n", what, v);
	return xf_out(f);
}

static int xf_blocks(struct xf *f, int all);

/* --perf (#853): block b's first whole answer (a command's, when one is
** set) stamped; the line once the snapshot and every block asked for
** have one, between blocks (each is written whole) */
static int
xf_pf(struct xf *f, int b)
{
	if (!xr_pf.on || xr_pf.sent)
		return 0;
	if (b >= 0 && (b == 2 || !f->cmd[b] || f->ran[b] || f->cmdout[b]))
		xr_pf_at(&xr_pf.blk[b]);
	if (xr_pf.snap < 0 || (f->tasks && xr_pf.blk[0] < 0) ||
	    (f->memory && xr_pf.blk[1] < 0) || (f->schedules && xr_pf.blk[2] < 0))
		return 0;
	xr_pf_print();
	return xf_out(f);
}

/* The reset (when set) and a's snapshot; what was written is all of a.
** --tasks and --memory: their blocks again, whole, after it. */
static int
xf_snapshot(struct xf *f, struct xr_answer *a, const char *reset)
{
	char b[64];

	if (reset)
	{
		snprintf(b, sizeof b, "\"why\":\"%s\"", reset);
		if (xf_line(f, "reset", b))
			return 1;
	}
	a->snapshot = 1;
	a->sent = f->sent;	/* the refs its 4 MiB cap leaves out (LOW-9) */
	if (xr_print(stdout, a) != 0)
	{
		f->rc = ferror(stdout) ? xr_out_exit(0) : xr_failed();
		return 1;
	}
	if (xf_out(f))
		return 1;
	xr_pf_at(&xr_pf.snap);
	if (!f->pl)	/* #894: the follow's start, exec to its first snapshot */
		pl_end(xr_pf_main, f->t->kind == XR_LIVE ? f->t->sock : pl_dir(),
		       "xray_follow", (long long)xr_rd_bytes);
	f->pl = 1;
	if (xr_sent_take(f->sent, a) != 0)
	{
		f->rc = xr_failed();
		return 1;
	}
	f->last = xr_now_ms();
	dch_trace("xray follow: snapshot%s%s keys=%zu", reset ? " after " : "",
	          reset ? reset : "", a->refs ? xr_index_keys(a->refs) : 0);
	if ((f->tasks || f->memory || f->schedules) && xf_blocks(f, 1))
		return 1;
	return xf_pf(f, -1);
}

static int
xf_deltas(struct xf *f, const struct xr_answer *a)
{
	long long soon = xr_now_ms() + xf_tasks_ms();

	if (f->tms > xf_tasks_ms())	/* a batch: the tasks cadence back (#532) */
	{
		f->tms = xf_tasks_ms();
		if (!f->job[0] && f->at[0] > soon)
			f->at[0] = soon;
	}
	if (xr_delta_write(stdout, f->sent, a) != 0)
	{
		f->rc = ferror(stdout) ? xr_out_exit(0) : xr_failed();
		return 1;
	}
	return xf_out(f);
}

/* A batch is due now, or in the ms returned (-1: none waits). */
static long
xf_due(const struct xf *f)
{
	long long left;

	if (!f->pending)
		return -1;
	left = f->last + f->gap - xr_now_ms();
	return left > 0 ? (long)left : 0;
}

/* The follow's CPU time, ms: a build's cost for xf_built (#883: wall time
** counts the waits a loaded machine adds, off the CPU, and the doubling
** below made one 0.6 s wait hold the next deltas 1.2 s) */
static long long
xf_cpu_ms(void)
{
	struct rusage ru;

	if (getrusage(RUSAGE_SELF, &ru) != 0)
		return 0;
	return ((long long)ru.ru_utime.tv_sec + ru.ru_stime.tv_sec) * 1000 +
	       (ru.ru_utime.tv_usec + ru.ru_stime.tv_usec) / 1000;
}

/* took: the build alone, in CPU ms (xf_cpu_ms), measured before its lines
** were written (time blocked on a slow reader is no build time: QA 1.52.0
** LOW-8) */
static void
xf_built(struct xf *f, long long took)
{
	f->last = xr_now_ms();
	/* a rebuild that takes long spaces the next out: at most a third of
	** a core however big the ring */
	f->gap = took * 2 > XF_BATCH_MS ? (long)(took * 2) : XF_BATCH_MS;
}

/* ---- Claude: the transcript's tail (3.3 Tail) ---- */

struct xf_cl
{
	struct xr_claude *d, *d2;	/* live; the full pass (3.3 item 1) */
	struct xr_index *ix, *ix2;
	int fd, capped;
	uint64_t ino;
	char cfg[1400], sid[64], path[2048], project[1200], label[PATH_MAX];
	const struct xr_cx *cx;		/* a Codex rollout (7.4), else NULL */
	char watch[2048];		/* Codex, no rollout yet: the dir watched */
	const char *rec;		/* a Claude's session record, else NULL */
	int claudes;			/* the live Claudes it runs among (#314) */
	struct xr_tasks *tk, *tk2;	/* --tasks: d's, d2's (#446) */
	struct xm_live *xm, *xm2;	/* --memory: d's, d2's */
	struct xr_scheds *sc, *sc2;	/* --schedules: d's, d2's (#686) */
	/* #854: the saved schedules decode (#850) and its tail, a decoder
	** of its own: the block complete before d2 catches up; NULL none */
	struct xr_claude *ds;
	struct xr_scheds *ssc;
	/* #849: d2 is the full load, read in slices between events (1 its
	** head range, 2 its tail's first slice, 3 the tail on), not the
	** whole pass; ldcap: the load's capped. hit, base: xf_slice's */
	int ld, ldcap, hit;
	uint64_t base;
	uint64_t decat;		/* #896: the offset d was saved at, 0 none */
};

/* ---- --tasks, --memory (#446): blocks [0] and [1] ---- */

/* The user's command for block b, run as the one-shot runs it: its answer
** whole in *t (malloc'd, 1) or none (0, *t NULL) and its warn for the
** built-in source. */
static int
xf_cmd_run(struct xf *f, int b, char **t)
{
	size_t n = 0;
	FILE *m;
	int rc = 1, got;

	*t = NULL;
	f->warn[b][0] = '\0';
	if (!(m = open_memstream(t, &n)))
		return 0;
	got = xr_cmd(m, b ? XCMD_MEMORY : XCMD_TASK, f->t->name,
	             b ? NULL : f->sid, f->cwd, f->agent,
	             f->cl ? f->sid : "", f->warn[b], sizeof f->warn[b], &rc);
	if (fclose(m) == 0 && got && rc == 0)
		return 1;
	free(*t);
	*t = NULL;
	return 0;
}

/* Block b's next run, its answer just in (old: the one before it): the
** tasks command backs off while its answer stays the same (#532) */
static void
xf_cadence(struct xf *f, int b, const char *old)
{
	long base = xf_tasks_ms();

	if (b)
	{
		f->at[1] = xr_now_ms() + xf_mem_ms();
		return;
	}
	if (f->tms && old && f->cmdout[0] && !strcmp(old, f->cmdout[0]))
		f->tms = f->tms * 2 < base * 6 ? f->tms * 2 : base * 6;
	else
		f->tms = base;
	f->at[0] = xr_now_ms() + f->tms;
}

/* #849: block b's command's args (xf_cmd_run's), FNV-1a: an answer for
** other args (a new session, a shell after the Claude) is no answer */
static unsigned long long
xf_key(const struct xf *f, int b)
{
	const char *v[5] = { f->t->name, b ? "" : f->sid, f->cwd, f->agent,
	                     f->cl ? f->sid : "" };
	unsigned long long h = 1469598103934665603ULL;
	const char *c;
	int k;

	for (k = 0; k < 5; k++)
		for (c = v[k] ? v[k] : "";; c++)
		{
			h = (h ^ (unsigned char)*c) * 1099511628211ULL;
			if (!*c)
				break;
		}
	return h;
}

/* A run that could not start as a job: the command now, in the loop; the
** next run its cadence after this one's end (#461). */
static void
xf_cmd(struct xf *f, int b)
{
	char *old = f->cmdout[b];

	xf_job_kill(f, b);
	(void)xf_cmd_run(f, b, &f->cmdout[b]);
	f->ran[b] = 1;
	f->jkey[b] = xf_key(f, b);
	xf_cadence(f, b, old);
	free(old);
}

/* #865: block b's run in flight was for other args (a reset to a new
** session, a shell after the Claude): killed, its answer never comes. A
** reset with the args unchanged keeps it: its answer serves the new
** snapshot. */
static void
xf_job_stale(struct xf *f, int b)
{
	if (f->job[b] && f->rkey[b] != xf_key(f, b))
		xf_job_kill(f, b);
}

/* #849: block b's command runs now: none in flight, and no answer yet,
** its timer due, or the last answer was for other args (xf_job_stale).
** A snapshot alone is no reason: its block is the last answer again (one
** run an open, as when the load kept the first run's answer unread until
** the full snapshot). */
static int
xf_want(struct xf *f, int b)
{
	xf_job_stale(f, b);
	return (b ? f->memory : f->tasks) && f->cmd[b] && !f->job[b] &&
	       (!f->ran[b] || xr_now_ms() >= f->at[b] ||
	        f->jkey[b] != xf_key(f, b));
}

/* A timed run (#461): in a child of ours, its answer back on a pipe the
** wait watches ("1" and the block, or "0" and the warn), so refs never
** wait on it. Nonzero: it could not start, xf_cmd ran it here instead
** and the block is due now. */
static int
xf_job(struct xf *f, int b)
{
	int p[2], k;
	pid_t pid;
	sigset_t set, omask;

	/* a socket, not a pipe: the child sees our end close when we die,
	** even by SIGKILL (#468) */
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, p) != 0)
	{
		xf_cmd(f, b);
		return 1;
	}
	/* #849: room for an answer whole, so it lands in one wake, not 8 KB
	** a loop turn (best effort: a smaller cap still works; Linux caps
	** the request at wmem_max/rmem_max, about 416 KB by default, so
	** there a larger answer takes several wakes) */
	for (k = 0; k < 2; k++)
	{
		int sz = XF_JOBBUF;

		(void)setsockopt(p[k], SOL_SOCKET, k ? SO_SNDBUF : SO_RCVBUF,
		                 &sz, sizeof sz);
	}
	sigemptyset(&set);
	for (k = 0; k < 3; k++)
		sigaddset(&set, xf_sigs[k]);
	sigprocmask(SIG_BLOCK, &set, &omask);	/* no run xf_sig misses */
	if ((pid = fork()) == 0)
	{
		char *t;
		const char *w;
		size_t n;
		ssize_t wr;
		int ok;

		setpgid(0, 0);	/* a terminal's ^C is the follow's to pass on */
		close(p[0]);
		if (f->conn >= 0)
			close(f->conn);	/* the master sees our end, not this */
		if (f->jfd[!b] >= 0)
			close(f->jfd[!b]);	/* the other run's EOF is its own */
		/* xcmd's handler (its group killed) only replaces a default */
		for (k = 0; k < 3; k++)
			signal(xf_sigs[k], SIG_DFL);
		xf_jobs[0] = xf_jobs[1] = 0;
		sigprocmask(SIG_SETMASK, &omask, NULL);
		/* shortcut: the follow's death is seen while the command runs
		** (xcmd's poll), not in its few ms of setup or reap */
		xcmd_watch(p[1]);
		ok = xf_cmd_run(f, b, &t);
		w = ok ? t : f->warn[b];
		if (write(p[1], ok ? "1" : "0", 1) == 1)
			for (n = strlen(w); n; w += wr, n -= (size_t)wr)
				if ((wr = write(p[1], w, n)) <= 0)
					break;
		_exit(0);
	}
	if (pid > 0)
	{
		setpgid(pid, pid);	/* both sides: no race with the child's */
		xf_jobs[b] = pid;
		dch_trace("xray follow: job %d started", b);
	}
	sigprocmask(SIG_SETMASK, &omask, NULL);
	close(p[1]);
	if (pid < 0)
	{
		close(p[0]);
		xf_cmd(f, b);
		return 1;
	}
	fcntl(p[0], F_SETFD, FD_CLOEXEC);
	fcntl(p[0], F_SETFL, O_NONBLOCK);
	f->job[b] = pid;
	f->jfd[b] = p[0];
	f->rkey[b] = xf_key(f, b);
#ifndef __linux__
	{
		struct kevent ev;

		EV_SET(&ev, p[0], EVFILT_READ, EV_ADD, 0, 0, NULL);
		(void)kevent(f->q, &ev, 1, NULL, 0, NULL);
	}
#endif
	return 0;
}

/* Block b's run's answer, as much as is in; 1 when it ended (its EOF):
** the answer kept as xf_cmd keeps it, the child reaped, the next run
** its cadence after this end. */
static int
xf_job_read(struct xf *f, int b)
{
	char buf[16384], *nb, *old;
	ssize_t n;

	xf_job_stale(f, b);	/* #865: no answer for other args */
	if (f->jfd[b] < 0)
		return 0;
	while ((n = read(f->jfd[b], buf, sizeof buf)) > 0)
	{
		if (!(nb = realloc(f->jbuf[b], f->jn[b] + (size_t)n + 1)))
		{
			free(f->jbuf[b]);	/* no memory: no answer */
			f->jbuf[b] = NULL;
			f->jn[b] = 0;
			break;
		}
		memcpy(nb + f->jn[b], buf, (size_t)n);
		f->jn[b] += (size_t)n;
		nb[f->jn[b]] = '\0';
		f->jbuf[b] = nb;
	}
	if (n < 0 && (errno == EAGAIN || errno == EINTR))
		return 0;
	old = f->cmdout[b];
	f->cmdout[b] = NULL;
	f->warn[b][0] = '\0';
	if (f->jn[b] && f->jbuf[b][0] == '1')
		f->cmdout[b] = strdup(f->jbuf[b] + 1);
	else if (f->jn[b])
		snprintf(f->warn[b], sizeof f->warn[b], "%s", f->jbuf[b] + 1);
	xf_job_kill(f, b);	/* exited already: reaped */
	f->ran[b] = 1;
	f->jkey[b] = f->rkey[b];	/* the args it ran for (#865) */
	xf_cadence(f, b, old);
	free(old);
	return 1;
}

/* Block b as the one-shot prints it now (no transcript read: the sinks
** the follow's decoder fed); NULL out of memory. */
static char *
xf_blk_text(struct xf *f, int b)
{
	char *t = NULL;
	size_t n = 0;
	FILE *m;
	int capped = f->cl && f->cl->capped;

	if (f->cmdout[b])
		return strdup(f->cmdout[b]);
	if (!(m = open_memstream(&t, &n)))
		return NULL;
	/* live: the Claude followed now; one that left, or the session's end,
	** prints its pending rows ended (#686) */
	if (b == 2)
	{
		long long now = (long long)time(NULL), until;

		(void)xr_scheds_print_durable(m, !f->cl ? f->sc_gone
		                      : f->cl->ssc ? f->cl->ssc : f->cl->sc,
		                      f->cwd, f->t->name, f->cl || !f->sc_gone
		                      ? f->sid : f->sid_gone, !f->cl
		                      ? f->capped_gone : f->cl->ssc ? 0 : capped, f->cl && !f->dead, now,
		                      &until);
		/* #782: an expiry with nothing written moves the block too */
		f->sc_at = until < 0 ? 0 : xr_now_ms() + (until - now) * 1000;
	}
	else if (b)
	{
		(void)xm_live_print(m, f->cl ? f->cl->xm : NULL, capped,
		                    f->warn[1]);
		if (f->cl)
			xr_mem_save(f->t->sock, xm_live_bodies(f->cl->xm));	/* #898 */
		f->mtouched = xm_live_touched(f->cl ? f->cl->xm : NULL);
	}
	else
		(void)xr_tasks_print(m, f->cl ? f->cl->tk : NULL, f->t->name,
		                     f->sid, capped, f->warn[0], "tasks");
	if (fclose(m) != 0)
	{
		free(t);
		return NULL;
	}
	return t;
}

/* A row line's key: its id's JSON string, after {"task":{"id": or
** {"memory":{"id": (our own lines); 0 when it has none. */
struct xf_row
{
	const char *line, *key;
	size_t len, klen;
};

static size_t
xf_row_key(const char *l, size_t len, size_t pre)
{
	size_t k = pre;

	if (len <= pre || l[k] != '"')
		return 0;
	for (k++; k < len && l[k] != '"'; k++)
		if (l[k] == '\\')
			k++;
	return k < len ? k + 1 - pre : 0;
}

static int
xf_row_cmp(const void *a, const void *b)
{
	const struct xf_row *x = a, *y = b;
	int c = memcmp(x->key, y->key, x->klen < y->klen ? x->klen : y->klen);

	return c ? c : x->klen < y->klen ? -1 : x->klen > y->klen;
}

/* text's row lines (the header and the done line left out), in order and
** sorted by key; *n of them. NULL out of memory. */
static struct xf_row *
xf_rows(const char *text, size_t pre, struct xf_row **sorted, size_t *n)
{
	const char *p = strchr(text, '\n'), *e;
	struct xf_row *v = malloc(64 * sizeof *v), *w;	/* never NULL: */
	size_t cap = 64;				/* no rows is no error */

	*n = 0;
	*sorted = NULL;
	if (!v)
		return NULL;
	for (p = p ? p + 1 : text + strlen(text); *p && (e = strchr(p, '\n'));
	     p = e + 1)
	{
		size_t len = (size_t)(e - p);

		if (!strncmp(p, "{\"done\":", 8))
			continue;
		if (*n == cap)
		{
			cap *= 2;
			if (!(w = realloc(v, cap * sizeof *v)))
			{
				free(v);
				return NULL;
			}
			v = w;
		}
		v[*n].line = p;
		v[*n].len = len;
		v[*n].klen = xf_row_key(p, len, pre);
		v[*n].key = p + pre;
		(*n)++;
	}
	if (!(*sorted = malloc((*n ? *n : 1) * sizeof *v)))
	{
		free(v);
		return NULL;
	}
	if (*n)
	{
		memcpy(*sorted, v, *n * sizeof *v);
		qsort(*sorted, *n, sizeof *v, xf_row_cmp);
	}
	return v;
}

/* Block b's rows that moved from old to now: a new or changed row's line
** in now's order, then {"<kind>":{"id":…,"gone":true}} for each row left
** out, then now's done line when it moved (#552). 1, nothing written,
** when deltas applied by id cannot give now's rows: the rows both hold
** moved, a new row is not last (#551), an id is there twice (#553). -1
** out of memory. */
static int
xf_row_deltas(const char *old, const char *now, int b)
{
	const char *kind = b == 2 ? "schedule" : b ? "memory" : "task", *at = NULL,
	           *od, *dn;
	size_t pre = strlen(kind) + 10, no, nn, k;	/* {"kind":{"id": */
	struct xf_row *ov, *os, *nv, *ns, *h;
	int rc = -1, added = 0;

	if (!(ov = xf_rows(old, pre, &os, &no)))
		return -1;
	if (!(nv = xf_rows(now, pre, &ns, &nn)))
		goto out;
	rc = 1;
	for (k = 1; k < nn || k < no; k++)	/* an id twice: one row by id */
		if ((k < nn && ns[k].klen && !xf_row_cmp(&ns[k - 1], &ns[k])) ||
		    (k < no && os[k].klen && !xf_row_cmp(&os[k - 1], &os[k])))
			goto whole;
	for (k = 0; k < nn; k++)	/* a kept row's line in old: in order */
		if (!nv[k].klen ||
		    !(h = bsearch(&nv[k], os, no, sizeof *os, xf_row_cmp)))
			added = 1;
		else if (added || (at && h->line < at))
			goto whole;
		else
			at = h->line;
	rc = 0;
	for (k = 0; k < nn; k++)
		if (!nv[k].klen ||
		    !(h = bsearch(&nv[k], os, no, sizeof *os, xf_row_cmp)) ||
		    h->len != nv[k].len || memcmp(h->line, nv[k].line, h->len))
			printf("%.*s\n", (int)nv[k].len, nv[k].line);
	for (k = 0; k < no; k++)
		if (os[k].klen && !bsearch(&os[k], ns, nn, sizeof *ns, xf_row_cmp))
			printf("{\"%s\":{\"id\":%.*s,\"gone\":true}}\n", kind,
			       (int)os[k].klen, os[k].key);
	if ((dn = strstr(now, "\n{\"done\":")) &&	/* the last line */
	    (!(od = strstr(old, "\n{\"done\":")) || strcmp(od, dn)))
		fputs(dn + 1, stdout);	/* its count, dropped and warn */
whole:
	free(nv);
	free(ns);
out:
	free(ov);
	free(os);
	return rc;
}

/* Block b now, against the one last written: whole after a snapshot
** (all) or for a header that moved; else its rows' deltas, a command's
** answer's too (#532). Nonzero: f->rc says why to end. */
static int
xf_blk(struct xf *f, int b, int all)
{
	char *now, *old = f->blk[b];
	size_t h;
	int d = 0;

	/* #900: a command set and not yet answered: no block (no built-in
	** stand-in, #783 dropped); its first answer, or the built-in list
	** with its warn when it failed (#2268), comes whole */
	if (b < 2 && f->cmd[b] && !f->ran[b])
		return 0;
	if (!(now = xf_blk_text(f, b)))
	{
		f->rc = xr_failed();
		return 1;
	}
	if (!all && old && !strcmp(old, now))
	{
		free(now);
		return xf_pf(f, b);	/* already out whole */
	}
	h = strcspn(now, "\n");
	if (all || !old || strncmp(old, now, h + 1) ||
	    (d = xf_row_deltas(old, now, b)) > 0)
		fputs(now, stdout);
	else if (d < 0)
	{
		free(now);
		f->rc = xr_failed();
		return 1;
	}
	free(old);
	f->blk[b] = now;
	return xf_out(f) || xf_pf(f, b);
}

/* After a snapshot (all): the blocks whole now, cheapest first (#849:
** schedules, tasks, memory), a command's last answer (a run's that has
** ended read first) or the built-in one (none yet), then its run as a
** job whose answer comes whole when it lands (#468), when xf_want. After
** a batch: a built-in block's moved rows (the tasks and schedules every
** batch;
** shortcut: the whole list printed to diff it, upgrade with a change
** count in xr_tasks if lists of thousands show in the CPU). */
static int
xf_blocks(struct xf *f, int all)
{
	static const int order[3] = { 2, 0, 1 };
	int i, b;

	for (b = 0; all && b < 2; b++)
		if (f->jfd[b] >= 0)
			(void)xf_job_read(f, b);
	for (i = 0; i < 3; i++)
	{
		b = order[i];
		if (b == 2)	/* --schedules: no command, no timer (#686) */
		{
			if (f->schedules && xf_blk(f, b, all))
				return 1;
			continue;
		}
		if (!(b ? f->memory : f->tasks) || (!all && f->cmdout[b]))
			continue;
		if (all && !f->cmd[b])
			f->at[b] = xr_now_ms() + (b ? xf_mem_ms() : xf_tasks_ms());
		if (!all && b && f->mtouched == xm_live_touched(f->cl ? f->cl->xm
		                                             : NULL))
			continue;
		if (xf_blk(f, b, all))
			return 1;
	}
	for (b = 0; all && b < 2; b++)	/* both blocks out first: their order */
		if (xf_want(f, b) && xf_job(f, b) && xf_blk(f, b, 0))
			return 1;
	return 0;
}

/* ms to the next timed block job (-1 none): a configured command's
** cadence, --memory's 30 s listing, a memory dir event's batch */
static long
xf_side_ms(const struct xf *f)
{
	long long now = xr_now_ms(), at = -1, m;

	if (f->tasks && f->cmd[0] && !f->job[0])	/* a run: its fd wakes */
		at = f->at[0];
	if (f->memory && (f->cl || f->cmd[1]))
	{
		m = f->mdirty ? f->last + f->gap : f->job[1] ? -1 : f->at[1];
		if (f->mretry && (m < 0 || f->mretry < m))
			m = f->mretry;
		if (m >= 0)
			at = at < 0 || m < at ? m : at;
	}
	if (f->schedules && f->sc_at && (at < 0 || f->sc_at < at))
		at = f->sc_at;
	return at < 0 ? -1 : at > now ? (long)(at - now) : 0;
}

static long
xf_min(long a, long b)
{
	return a < 0 ? b : b < 0 || a < b ? a : b;
}

/* The timed jobs due now, and the command runs that ended; nonzero:
** f->rc says why to end. Never moves f->last: the batch keeps its own
** clock (MED-TZ1, #461). */
static int
xf_side(struct xf *f)
{
	long long now = xr_now_ms();
	int b, due;

	/* cheapest first (#849): schedules, then each run's whole answer */
	if (f->schedules && f->sc_at && now >= f->sc_at && xf_blk(f, 2, 0))
		return 1;
	for (b = 0; b < 2; b++)
		if (f->jfd[b] >= 0 && xf_job_read(f, b) && xf_blk(f, b, 0))
			return 1;
	if (f->tasks && f->cmd[0] && !f->job[0] && now >= f->at[0] &&
	    xf_job(f, 0) && xf_blk(f, 0, 0))
		return 1;
	if (f->mretry && now >= f->mretry)
		f->mretry = 0, f->mdirty = 1;
	due = !f->job[1] && now >= f->at[1];
	if (f->memory && (f->cl || f->cmd[1]) &&
	    (due || (f->mdirty && now >= f->last + f->gap)))
	{
		f->mdirty = 0;
		if (due && f->cmd[1] && !xf_job(f, 1))
			return 0;	/* the block when the run ends */
		if (due)
			f->at[1] = now + xf_mem_ms();
		return xf_blk(f, 1, 0);
	}
	return 0;
}

/* --tasks, --memory: d's sinks beside its refs, set before it reads (d
** NULL: no transcript yet, the memory block's instruction files only) */
static int
xf_cl_sinks(const struct xf *f, const struct xf_cl *s, struct xr_claude *d,
            struct xr_tasks **tk, struct xm_live **xm,
            struct xr_scheds **sc)
{
	struct xm_req q;

	if (f->tasks && d)
	{
		if (!(*tk = xr_tasks_new()))
			return -1;
		xr_claude_tasks(d, *tk, s->ino);
	}
	if (f->schedules && d)
	{
		if (!(*sc = xr_scheds_new()))
			return -1;
		xr_claude_scheds(d, *sc, s->ino);
	}
	if (!f->memory)
		return 0;
	memset(&q, 0, sizeof q);
	q.agent = s->cx ? "codex" : "claude";
	q.cfg = s->cx ? s->cx->home : s->cfg;
	q.path = d ? s->path : NULL;
	q.cwd = f->cwd;
	if (!(*xm = xm_live_new(&q)))
		return -1;
	xr_mem_load(f->t->sock, xm_live_bodies(*xm));	/* #898 */
	if (d)
		xm_live_attach(*xm, d, s->ino);
	return 0;
}

/* s's decoder, index and sinks, new; then its read of fd's first size
** bytes: the newest win only, else (win 0) the range xr_claude_read reads */
static int
xf_cl_load(const struct xf *f, struct xf_cl *s, uint64_t size, uint64_t win)
{
	struct xr_sink k;

	xr_claude_free(s->d);
	xr_index_free(s->ix);
	xr_tasks_free(s->tk);
	xm_live_free(s->xm);
	xr_scheds_free(s->sc);
	s->ix = NULL;
	s->tk = NULL;
	s->xm = NULL;
	s->sc = NULL;
	if (!(s->d = xr_claude_new()) || !(s->ix = xr_index_new()))
		return -1;
	if (s->cx)
		xr_claude_codex(s->d);
	xr_index_sink(s->ix, &k);
	xr_claude_refs(s->d, &k, s->ino, NULL, NULL);
	if (xf_cl_sinks(f, s, s->d, &s->tk, &s->xm, &s->sc) < 0)
		return -1;
	if (!win)
		return xr_claude_read(s->d, s->fd, size, &s->capped);
	s->capped = 1;
	if (xr_claude_window(s->d, s->fd, size, win) < 0)
		return -1;
	xr_pf_read(win < size ? win : size);
	return 0;
}

/* #854: s's schedules state applies: a Claude transcript of size, read
** whole by the one-shot (#850); the tests' unfiltered decode: never */
static int
xf_sst_ok(const struct xf *f, const struct xf_cl *s, uint64_t size)
{
	if (!f->schedules || s->cx || s->fd < 0 || size > XR_SCH_WHOLE ||
	    getenv("DCH_XRAY_NOPF"))
		return 0;
	xr_st_sock = f->t->sock;
	return 1;
}

/* #854: s's schedules from the saved decode and the bytes past it to st's
** size (prefiltered, as the one-shot), saved again when it moved; a miss
** leaves s->ds NULL: the block is the load's (partial until d2) */
static void
xf_cl_sst(const struct xf *f, struct xf_cl *s, const struct stat *st)
{
	struct xr_sch_state ss;

	if (!xf_sst_ok(f, s, (uint64_t)st->st_size) ||
	    !(s->ssc = xr_sst_load(s->fd, st, &ss)))
		return;
	if ((s->ds = xr_claude_new()))
	{
		xr_claude_scheds(s->ds, s->ssc, s->ino);
		xr_claude_sched_pf(s->ds);
		xr_claude_resume(s->ds, &ss);
		/* the unwrapped read: --perf's load is the snapshot's (#874, #885) */
		if (xr_claude_tail_raw(s->ds, s->fd, ss.scanned_to,
		                     (uint64_t)st->st_size) == 0)
		{
			if (xr_claude_next(s->ds) != ss.scanned_to)
				xr_sst_save(s->fd, st, s->ds, s->ssc);
			return;
		}
	}
	xr_claude_free(s->ds);
	xr_scheds_free(s->ssc);
	s->ds = NULL;
	s->ssc = NULL;
}

/* #854: s's decoder d read fd from byte 0 to its end: saved for the next
** read (the one-shot's, the next follow's) */
static void
xf_cl_sst_save(const struct xf *f, struct xf_cl *s)
{
	struct stat st;

	if (s->sc && s->fd >= 0 && fstat(s->fd, &st) == 0 &&
	    xf_sst_ok(f, s, (uint64_t)st.st_size))
		xr_sst_save(s->fd, &st, s->d, s->sc);
}

/* ---- #896: the follow's whole decode as <sock>.xray.dec ----
** d (whole from byte 0, not capped), its index and sinks, saved when a
** load reads whole and again each XF_DEC_EVERY bytes after; a follow
** start loads it and decodes only the bytes past it. The key: this build,
** HOME, the read's limits, the blocks asked for, the transcript's device
** and inode; then the offset, and the FNV-1a of the file's first 4 KiB and
** of the 4 KiB before the offset (xr_sst_head): an append resumes, a
** rewrite or a truncate reads whole. A Claude's only (not a Codex). One
** file per set of blocks (.xray.dec.<tasks|memory<<1|schedules<<2>), so
** follows that ask for other blocks do not replace each other's. */
#define XF_DEC_EVERY (8ull << 20)

static int
xf_dec_set(const struct xf *f)
{
	return (f->tasks ? 1 : 0) | (f->memory ? 2 : 0) | (f->schedules ? 4 : 0);
}

/* s's memory sink's request: its rows (#899: the decode key holds cfg and
** cwd, so a one-shot's read serves only the same rows) */
static void
xf_dec_q(const struct xf *f, const struct xf_cl *s, struct xm_req *q)
{
	memset(q, 0, sizeof *q);
	q->agent = "claude";
	q->cfg = s->cfg;
	q->path = s->path;
	q->cwd = f->cwd;
}

/* s's d, read whole from byte 0 (no load running), saved */
static void
xf_dec_save(const struct xf *f, struct xf_cl *s)
{
	struct xd x = { s->d, s->ix, s->tk, s->sc, s->xm };
	struct stat st;
	char key[4400];
	uint64_t at;
	int m = xf_dec_set(f);

	if (s->cx || s->fd < 0 || !s->d || s->capped || s->ld || s->d2 ||
	    fstat(s->fd, &st) != 0 ||
	    xd_key(m, s->cfg, f->cwd, &st, key, sizeof key))
		return;
	if ((at = xd_save(f->t->sock, m, key, s->fd, &x)))
		s->decat = at;
}

/* s's d, index and sinks from <sock>.xray.dec.<its blocks>, else (#899)
** from the every-block one (a one-shot's) with the blocks it does not ask
** for dropped; then the bytes past it to size: 0, else -1 (s as it came) */
static int
xf_dec_load(const struct xf *f, struct xf_cl *s, const struct stat *st,
            uint64_t size)
{
	struct xd x;
	struct xm_req q;
	char key[4400];
	uint64_t at;
	int m = xf_dec_set(f);

	memset(&x, 0, sizeof x);
	if (s->cx || s->fd < 0 || s->d)
		return -1;
	xf_dec_q(f, s, &q);
	if ((xd_key(m, s->cfg, f->cwd, st, key, sizeof key) ||
	     xd_load(f->t->sock, m, key, s->fd, size, s->ino, &q, &x, &at)) &&
	    (m == XD_ALL ||
	     xd_key(XD_ALL, s->cfg, f->cwd, st, key, sizeof key) ||
	     xd_load(f->t->sock, XD_ALL, key, s->fd, size, s->ino, &q, &x,
	             &at)))
		return -1;
	xd_keep(&x, m, s->ino);
	if (x.xm)
		xr_mem_load(f->t->sock, xm_live_bodies(x.xm));	/* #898 */
	s->d = x.d;
	s->ix = x.ix;
	s->tk = x.tk;
	s->sc = x.sc;
	s->xm = x.xm;
	s->capped = 0;
	s->decat = at;
	return 0;
}

/* d2's tick (ctx its xf_cl): a slice is XF_SLICE bytes past base */
static int
xf_slice(void *ctx, uint64_t bytes)
{
	struct xf_cl *s = ctx;

	return s->hit = bytes - s->base >= XF_SLICE;
}

/* s's second decoder d2, its index and sinks, read a slice at a time */
static int
xf_cl_new2(const struct xf *f, struct xf_cl *s)
{
	struct xr_sink k;

	if (!(s->d2 = xr_claude_new()) || !(s->ix2 = xr_index_new()))
		return -1;
	if (s->cx)
		xr_claude_codex(s->d2);
	xr_index_sink(s->ix2, &k);
	xr_claude_refs(s->d2, &k, s->ino, xf_slice, s);
	return xf_cl_sinks(f, s, s->d2, &s->tk2, &s->xm2, &s->sc2);
}

/* #849: the full load's next slice, the range xr_claude_read reads of
** fd's first size bytes: its head (the whole file when it fits), then
** its tail from the tail's first line; *done at its end. The read's rc
** (1: shrunk under us). */
static int
xf_cl_step(struct xf_cl *s, uint64_t size, int *done)
{
	int whole = size <= xr_lim.head + xr_lim.tail, r;

	*done = 0;
	s->hit = 0;
	s->base = 0;
	if (s->ld == 1)
	{
		r = xr_claude_tail(s->d2, s->fd, xr_claude_next(s->d2),
		                   whole ? size : xr_lim.head);
		if (r || s->hit)
			return r;
		s->ldcap = !whole;
		*done = whole;
		s->ld = 2;
		return 0;
	}
	if (s->ld == 2)
	{
		s->base = xr_lim.head;	/* the window's tick counts the head */
		r = xr_claude_window(s->d2, s->fd, size, xr_lim.tail);
		s->base = 0;	/* the whole pass's tick after it counts from 0 */
		s->ld = 3;
	}
	else
		r = xr_claude_tail(s->d2, s->fd, xr_claude_next(s->d2), size);
	*done = !r && !s->hit;
	return r;
}

/* d2, read: s's live decoder, refs and sinks, with no tick */
static void
xf_cl_swap(struct xf_cl *s)
{
	struct xr_sink k;

	xr_claude_free(s->d);
	xr_index_free(s->ix);
	xr_tasks_free(s->tk);
	xm_live_free(s->xm);
	xr_scheds_free(s->sc);
	s->d = s->d2;
	s->ix = s->ix2;
	s->tk = s->tk2;
	s->xm = s->xm2;
	s->sc = s->sc2;
	s->d2 = NULL;
	s->ix2 = NULL;
	s->tk2 = NULL;
	s->xm2 = NULL;
	s->sc2 = NULL;
	xr_index_sink(s->ix, &k);
	xr_claude_refs(s->d, &k, s->ino, NULL, NULL);
}

static void
xf_cl_free(struct xf_cl *s)
{
	xr_claude_free(s->d);
	xr_claude_free(s->d2);
	xr_index_free(s->ix);
	xr_index_free(s->ix2);
	xr_tasks_free(s->tk);
	xr_tasks_free(s->tk2);
	xm_live_free(s->xm);
	xm_live_free(s->xm2);
	xr_scheds_free(s->sc);
	xr_scheds_free(s->sc2);
	xr_claude_free(s->ds);
	xr_scheds_free(s->ssc);
	if (s->fd >= 0)
		close(s->fd);
	s->ds = NULL;
	s->ssc = NULL;
	s->d = s->d2 = NULL;
	s->ix = s->ix2 = NULL;
	s->tk = s->tk2 = NULL;
	s->xm = s->xm2 = NULL;
	s->sc = s->sc2 = NULL;
	s->fd = -1;
}

/* xf_others' count, once per stream (-1 not yet), and the child counting
** it ahead (#851): its pipe and pid, -1 none */
static long long xf_oth_n = -1;
static int xf_oth_fd = -1;
static pid_t xf_oth_pid = -1;

/* Start counting the stream's other_projects in a child, while the first
** window is read (#851): the count the first snapshot prints is the same
** one, from the same instant, just not on its path. No child: counted
** when asked, as before. */
static void
xf_others_ahead(const char *self, const char *project, int conn)
{
	int p[2];

	/* counted, or being counted: a rotation's read: again forks none */
	if (!project[0] || xf_oth_n >= 0 || xf_oth_fd >= 0 || pipe(p) < 0)
		return;
	(void)fcntl(p[0], F_SETFD, FD_CLOEXEC);
	(void)fcntl(p[1], F_SETFD, FD_CLOEXEC);
	if ((xf_oth_pid = fork()) == 0)
	{
		long long n;

		close(p[0]);
		if (conn >= 0)
			close(conn);	/* the master sees our end, not this */
		n = xr_other_projects(self, project);
		_exit(write(p[1], &n, sizeof n) == (ssize_t)sizeof n ? 0 : 1);
	}
	close(p[1]);
	if (xf_oth_pid < 0)
		close(p[0]);
	else
		xf_oth_fd = p[0];
}

/* --follow's other_projects (3.2), counted once per stream: every batch
** builds an answer, only a snapshot prints it */
static long long
xf_others(const char *self, const char *project)
{
	long long v;
	ssize_t r = 0;
	size_t got = 0;

	if (xf_oth_n < 0 && xf_oth_fd >= 0)
	{
		while (got < sizeof v &&
		       ((r = read(xf_oth_fd, (char *)&v + got, sizeof v - got)) > 0
		        || (r < 0 && errno == EINTR)))
			got += r > 0 ? (size_t)r : 0;
		close(xf_oth_fd);
		xf_oth_fd = -1;
		while (waitpid(xf_oth_pid, NULL, 0) < 0 && errno == EINTR)
			;
		xf_oth_pid = -1;
		if (got == sizeof v && v >= 0)
			xf_oth_n = v;	/* else (the child failed) counted here */
	}
	if (xf_oth_n < 0 && project[0])
		xf_oth_n = xr_other_projects(self, project);
	return xf_oth_n < 0 ? 0 : xf_oth_n;
}

static void
xf_cl_answer(const struct xr_target *t, struct xf_cl *s, struct xr_answer *a)
{
	memset(a, 0, sizeof *a);
	a->session = t->name;
	a->session_id = s->sid;
	a->live = 1;
	a->corpus = "none";
	a->lines = -1;
	a->complete = 1;
	a->project = s->project;
	a->project_label = s->label;
	a->other_projects = xf_others(s->sid, s->project);
	/* one of several followed on: the count, as a paused ring says it */
	a->agent = s->claudes > 1;
	a->claudes = s->claudes;
	if (!s->d)
		return;
	if ((!s->cx || !s->label[0]) && xr_claude_cwd(s->d)[0])
		snprintf(s->label, sizeof s->label, "%s", xr_claude_cwd(s->d));
	a->corpus = s->cx ? "codex" : "claude";
	a->mentions_only = 0;	/* #657: a Codex rollout defines too */
	a->available = 1;
	a->ch = xr_claude_chapters(s->d);
	a->refs = s->ix;
	a->complete = !s->capped && a->ch->total == a->ch->n;
	a->why = a->complete ? NULL : "range";
}

/* Still the stream's transcript? Asked of the master, as --ls-json does:
** 0 yes, 1 no (rotated: another id, inode or none at all), -1 the session
** is gone. */
/* A Codex with no rollout yet: the deepest of today's sessions/YYYY/MM/DD
** there (Codex names it by local time), so its first rollout is seen.
** shortcut: a rollout made under a day dir newer than the one watched (past
** midnight) is seen at the next event; upgrade to a watch per level if
** that shows. */
static void
xf_cx_dir(const struct xr_cx *x, char *dir, size_t dirsz)
{
	time_t now = time(NULL);
	struct tm tm;
	int k;

	localtime_r(&now, &tm);
	if (snprintf(dir, dirsz, "%s/sessions/%04d/%02d/%02d", x->home,
	             tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday) >= (int)dirsz)
		snprintf(dir, dirsz, "%s", x->home);
	else
		for (k = 0; k < 4 && access(dir, X_OK) != 0; k++)
			*strrchr(dir, '/') = '\0';
}

/* A Claude with no transcript yet: the deepest of <cfg>/projects/<key>,
** <cfg>/projects and <cfg> there, so its first file is seen (LOW-6); never
** above <cfg> */
static void
xf_cl_dir(const struct xf_cl *s, char *dir, size_t dirsz)
{
	if (snprintf(dir, dirsz, "%s/projects/%s", s->cfg, s->project) >=
	    (int)dirsz)
		snprintf(dir, dirsz, "%s/projects", s->cfg);
	while (strlen(dir) > strlen(s->cfg) && access(dir, X_OK) != 0)
		*strrchr(dir, '/') = '\0';
}

static int
xf_cl_same(const struct xr_target *t, struct xf_cl *s)
{
	struct cmd_info ci;
	struct crec c;
	struct stat st;
	char path[2048], project[1200];
	int qc = cmd_query(t->sock, &ci), same, held = 0;

	struct xr_cx x;

	if (qc == -4)
		return -1;
	/* a Codex: the same mapping (unmapped stays unmapped: the id "") */
	if (s->cx)
		same = qc == 0 && !xr_live_claude(&ci, &c) &&
		       xr_live_codex(&ci, &x) != 0 && !strcmp(x.tid, s->sid) &&
		       !strcmp(x.home, s->cx->home);
	else
	{
		/* ours still among several: followed on, s->claudes says how
		** many (#314); one: the one xr_live_claude takes */
		s->claudes = qc == 0 && ci.pid > 0 && strcmp(ci.state, "held")
		             ? claude_find_sid(ci.pid, 1, s->sid, &c, &held) : 0;
		same = s->claudes == 1 ? !strcmp(c.sid, s->sid)
		       : s->claudes > 1 && held;
	}
	if (qc == 0)
		cmd_info_free(&ci);
	/* our record truncated and not yet written (Claude Code rewrites it in
	** place; xf_watch_rec wakes us then): its write wakes us again */
	if (!same && s->rec && stat(s->rec, &st) == 0 && st.st_size == 0)
		return 0;
	if (!same)
		return 1;
	if (s->cx && !s->sid[0])
		return 0;
	if (s->cx ? xr_cx_lookup(s->cx->home, s->sid, path, sizeof path, &st)
	            < 0
	          : xr_claude_lookup(s->cfg, s->sid, path, sizeof path, &st,
	                             project, sizeof project) < 0)
	{
		/* not there yet: a Codex day dir made since moves the watch */
		if (s->fd < 0 && s->cx)
		{
			xf_cx_dir(s->cx, path, sizeof path);
			return strcmp(path, s->watch) != 0;
		}
		return s->fd >= 0;	/* gone, or still not there */
	}
	return s->fd < 0 || (uint64_t)st.st_ino != s->ino;
}

/* c: a Claude's transcript; else x: a Codex's rollout (7.4) */
static int
xf_claude(struct xf *f, const struct crec *c, const struct xr_cx *x,
          const char *label)
{
	const struct xr_target *t = f->t;
	struct xf_cl s;
	struct xr_answer a;
	struct ring_snap rs;
	struct stat st;
	char dir[2048] = "", kd[2048];
	const char *h;
	int rc = 0, ev, r, rot, ended = 0;
	long ms;
	uint64_t size = 0;	/* the transcript's at its open */

	memset(&s, 0, sizeof s);
	s.fd = -1;
	xr_scheds_free(f->sc_gone);	/* a Claude again: its block is live */
	f->sc_gone = NULL;
	f->cl = &s;
	f->sid = s.sid;
	f->agent = x ? "codex" : "claude";
	snprintf(f->cwd, sizeof f->cwd, "%s",
	         x ? (x->cwd[0] ? x->cwd : label) : (c->cwd[0] ? c->cwd : label));
	if (x)
	{
		/* its rollout, else (none yet, or no id) today's day dir; its
		** snapshot dir besides: a mapping that moves is a rotation */
		s.cx = x;
		snprintf(s.sid, sizeof s.sid, "%s", x->tid);
		snprintf(s.label, sizeof s.label, "%s", x->cwd[0] ? x->cwd : label);
		if (!s.sid[0] || xr_cx_lookup(x->home, s.sid, s.path,
		                              sizeof s.path, &st) < 0)
		{
			xf_cx_dir(x, dir, sizeof dir);
			snprintf(s.watch, sizeof s.watch, "%s", dir);
			goto read;
		}
		if ((s.fd = xr_seam_open(s.path, &st)) < 0)
			return xr_failed();
		s.ino = (uint64_t)st.st_ino;
		size = (uint64_t)st.st_size;
		goto read;
	}
	snprintf(s.sid, sizeof s.sid, "%s", c->sid);
	snprintf(s.label, sizeof s.label, "%s", c->cwd[0] ? c->cwd : label);
	s.rec = c->rec;
	s.claudes = 1;
	xr_crec_cfg(c, s.cfg, sizeof s.cfg);
	if (!s.cfg[0] && (h = getenv("HOME")))
		snprintf(s.cfg, sizeof s.cfg, "%s/.claude", h);
	if (xr_claude_lookup(s.cfg, s.sid, s.path, sizeof s.path, &st,
	                     s.project, sizeof s.project) == 0)
	{
		if ((size_t)snprintf(dir, sizeof dir, "%s/projects/%s", s.cfg,
		                     s.project) >= sizeof dir ||
		    (s.fd = xr_seam_open(s.path, &st)) < 0)
		{
			xf_cl_free(&s);
			return xr_failed();
		}
		s.ino = (uint64_t)st.st_ino;
		size = (uint64_t)st.st_size;
		if (xf_dec_load(f, &s, &st, size) != 0)	/* #896 */
			xf_cl_sst(f, &s, &st);	/* #854 */
	}
	else
	{
		/* no transcript yet: its project dir, or the projects dir, so
		** the first file is seen (a reset then gives its snapshot) */
		xr_project_key(s.label, s.project, sizeof s.project);
		xf_cl_dir(&s, dir, sizeof dir);
	}
read:
	if (!s.project[0])
		xr_project_key(s.label, s.project, sizeof s.project);
	xf_others_ahead(s.sid, s.project, f->conn);	/* #851 */
	/* #849: the commands need no transcript: their runs start now and
	** run while it is read; an answer is read and written after the
	** first snapshot (a run that could not start: its answer in that
	** snapshot's blocks) */
	for (r = 0; r < 2; r++)
		if (xf_want(f, r))
			(void)xf_job(f, r);
	/* a fast first paint (#447): past XF_FAST, its newest XF_FAST alone
	** and its blocks, then (#849) the full load in slices between events,
	** so block runs and wakes are served meanwhile; at its end reset full
	** and its snapshot, read to the same size (what comes meanwhile is
	** pending after it) */
	if (s.d)
	{
		/* #896: the saved decode and the bytes past it: one snapshot */
		if (xr_claude_next(s.d) - s.decat >= XF_DEC_EVERY)
			xf_dec_save(f, &s);
		xf_cl_answer(t, &s, &a);
		if (xf_snapshot(f, &a, f->why))
		{
			xf_cl_free(&s);
			return f->rc;
		}
	}
	else if (s.fd >= 0 && size > XF_FAST && XF_FAST < xr_lim.tail)
	{
		if (xf_cl_load(f, &s, size, XF_FAST) < 0)
		{
			xf_cl_free(&s);
			return xr_failed();
		}
		xf_cl_answer(t, &s, &a);
		if (xf_snapshot(f, &a, f->why))
		{
			xf_cl_free(&s);
			return f->rc;
		}
		f->why = "full";
		s.ld = 1;
	}
	else if (s.fd >= 0 ? xf_cl_load(f, &s, size, 0) < 0
	                   : xf_cl_sinks(f, &s, NULL, &s.tk, &s.xm, &s.sc) < 0)
	{
		xf_cl_free(&s);
		return xr_failed();
	}
	else
	{
		if (s.fd >= 0 && !s.capped && !s.ds)
			xf_cl_sst_save(f, &s);	/* #854: read whole, no state */
		if (s.fd >= 0 && !s.capped)
			xf_dec_save(f, &s);	/* #896 */
		xf_cl_answer(t, &s, &a);
		if (xf_snapshot(f, &a, f->why))
		{
			xf_cl_free(&s);
			return f->rc;
		}
	}
	if ((s.ld || s.capped) && xf_cl_new2(f, &s) < 0)
	{
		xf_cl_free(&s);
		return xr_failed();
	}
	/* the master's connection: its EOF is the session's end, its wake the
	** ring resuming after the agent left (no slot is no failure here) */
	if ((r = control_connect_path(t->sock)) < 0 ||
	    (xf_watch_conn(f, r),
	     ring_fetch_rd(r, &f->rd, DCH_RING_F_SUB, NULL, &rs, NULL,
	                   NULL)) == -3 ||
	    xf_drain(f) < 0)
	{
		xf_cl_free(&s);
		return 0;	/* gone already */
	}
	xf_watch_file(f, s.fd, dir[0] ? dir : NULL);
	if (c)
		xf_watch_rec(f, c->rec);
	if (f->memory && c && s.fd >= 0)
		xf_watch_mem(f, s.path);
	if (x && (size_t)snprintf(dir, sizeof dir, "%s/shell_snapshots",
	                          x->home) < sizeof dir)
		xf_watch_dir2(f, dir);
	/* lines written between the read and the watch, or the file cut
	** then (#935); a record rewritten or a dir made then is asked about
	** once (LOW-6) */
	f->pending = s.fd >= 0 && fstat(s.fd, &st) == 0 &&
	             (uint64_t)st.st_size != xr_claude_next(s.d);
	rot = XE_ROT;
	for (;;)
	{
		ms = xf_min(xf_due(f), xf_side_ms(f));
		/* the full pass runs between events; rot: the first question */
		ev = xf_wait(f, s.d2 || rot ? 0 : ms) | rot;
		rot = 0;
		if (ev & XE_OUT)
			break;
		if (ev & XE_MEM)
		{
			/* a file's content may land after its create, and the
			** dir sees no write: list once more, 1 s after the last */
			f->mdirty = 1;
			f->mretry = xr_now_ms() + XF_MEMRE_MS;
		}
		if (ev & XE_CONN)
		{
			/* a wake: re-armed by a header read, then the question;
			** a hang-up is the master exiting, or a --restart */
			if ((r = xf_drain(f)) < 0 ||
			    (r && (ring_fetch_rd(f->conn, &f->rd, DCH_RING_F_SUB,
			                         NULL, &rs, NULL, NULL) == -3 ||
			           xf_drain(f) < 0)))
			{
				rc = xf_lost(f);
				ended = !rc;
				break;
			}
			if (r)
				ev |= XE_ROT;
		}
		if ((ev & XE_ROT) && c)
		{
			/* before the question, so a write after it wakes us */
			xf_watch_rec(f, c->rec);
			/* no transcript yet: a dir made below the one watched
			** takes the watch (LOW-6); asked again once watched, as
			** the next level may have come before the watch did */
			while (s.fd < 0 && (xf_cl_dir(&s, kd, sizeof kd),
			                    strcmp(kd, dir) != 0))
			{
				snprintf(dir, sizeof dir, "%s", kd);
				xf_watch_file(f, -1, dir);
			}
			/* a memory dir made since: watched, and listed */
			if (f->memory && s.fd >= 0)
			{
				f->mdirty = 1;
				xf_watch_mem(f, s.path);
			}
		}
		if (ev & XE_ROT)
		{
			int was = s.claudes;

			if ((r = xf_cl_same(t, &s)) < 0)
			{
				ended = 1;
				break;
			}
			if (r)
			{
				f->why = "rotated";
				rc = XF_RESET;
				break;
			}
			/* a second Claude came or one of several left (the master
			** wakes us on its count, #314): said, the transcript kept */
			if (s.claudes != was)
			{
				xf_cl_answer(t, &s, &a);
				if (xf_snapshot(f, &a, "rotated"))
				{
					rc = f->rc;
					break;
				}
			}
		}
		if ((ev & XE_FILE) && s.fd >= 0)
			f->pending = 1;
		/* #849: no batch while the full load reads: its snapshot
		** comes first, the lines meanwhile after it */
		if (f->pending && s.fd >= 0 && !s.ld && xf_due(f) == 0)
		{
			long long t0 = xf_cpu_ms(), took;
			uint64_t from = xr_claude_next(s.d);
			size_t nref;
			int lost;

			f->pending = 0;
			if (fstat(s.fd, &st) != 0)
			{
				rc = xr_failed();
				break;
			}
			if ((uint64_t)st.st_size < from ||
			    (r = xr_claude_tail(s.d, s.fd, from,
			                        (uint64_t)st.st_size)) == 1)
			{
				f->why = "shrunk";	/* cut under us */
				rc = XF_RESET;
				break;
			}
			if (r < 0)
			{
				rc = xr_failed();
				break;
			}
			/* #854: the saved decode's tail, the same bytes; a
			** failure falls back to d's sink */
			if (s.ds && xr_claude_tail(s.ds, s.fd, xr_claude_next(s.ds),
			                           (uint64_t)st.st_size) != 0)
			{
				xr_claude_free(s.ds);
				xr_scheds_free(s.ssc);
				s.ds = NULL;
				s.ssc = NULL;
			}
			xf_cl_answer(t, &s, &a);
			/* lost ignored: past XR_CHAPTERS the oldest chapter drops
			** from --json with no line here; a reset per new chapter
			** would be worse (open decision 17) */
			if (xr_delta(f->sent, &a, 0, &nref, &lost) != 0)
			{
				rc = xr_failed();
				break;
			}
			took = xf_cpu_ms() - t0;	/* before the write */
			if (xf_deltas(f, &a) || xf_blocks(f, 0))
			{
				rc = f->rc;
				break;
			}
			xf_built(f, took);
			if (xr_claude_next(s.d) - s.decat >= XF_DEC_EVERY)
				xf_dec_save(f, &s);	/* #896 */
			dch_trace("xray follow: batch keys=%zu changed=%zu",
			          xr_index_keys(s.ix), nref);
		}
		if (s.d2 && s.ld)
		{
			int done;

			if ((r = xf_cl_step(&s, size, &done)) != 0)
			{
				f->why = "shrunk";
				rc = r < 0 ? xr_failed() : XF_RESET;
				break;
			}
			if (done)
			{
				xf_cl_swap(&s);
				s.ld = 0;
				s.capped = s.ldcap;
				if (!s.capped && !s.ds)
					xf_cl_sst_save(f, &s);	/* #854 */
				xf_dec_save(f, &s);	/* #896: when whole */
				xf_cl_answer(t, &s, &a);
				if (xf_snapshot(f, &a, f->why))
				{
					rc = f->rc;
					break;
				}
				if (s.capped && xf_cl_new2(f, &s) < 0)
				{
					rc = xr_failed();
					break;
				}
			}
		}
		else if (s.d2)
		{
			uint64_t to = xr_claude_next(s.d);

			if ((r = xr_claude_tail(s.d2, s.fd, xr_claude_next(s.d2),
			                        to)) != 0)
			{
				f->why = "shrunk";
				rc = r < 0 ? xr_failed() : XF_RESET;
				break;
			}
			if (xr_claude_next(s.d2) >= to)
			{
				/* caught up: the whole file's index replaces the
				** capped one in one step (3.3 item 1) */
				xf_cl_swap(&s);
				s.capped = 0;
				/* #854: the whole file's decode: its schedules
				** replace the saved one's, and are saved */
				xr_claude_free(s.ds);
				xr_scheds_free(s.ssc);
				s.ds = NULL;
				s.ssc = NULL;
				xf_cl_sst_save(f, &s);
				xf_dec_save(f, &s);	/* #896 */
				xf_cl_answer(t, &s, &a);
				f->why = "full";
				/* a line the pass did not reach stays pending: it
				** waits for its batch, not for another write (#937) */
				if (xf_snapshot(f, &a, f->why))
				{
					rc = f->rc;
					break;
				}
			}
		}
		if ((xf_side_ms(f) == 0 || (ev & XE_JOB)) && xf_side(f))
		{
			rc = f->rc;
			break;
		}
	}
	/* --schedules (#686): the Claude left (the master's wake, then
	** xf_cl_same: a reset) or the session ended; its block not live, so
	** pending rows read ended, in the shell's snapshot or as the last line */
	if (rc == XF_RESET && (s.ssc || s.sc))
	{
		f->sc_gone = s.ssc ? s.ssc : s.sc;
		f->capped_gone = s.ssc ? 0 : s.capped;
		if (s.ssc)
			s.ssc = NULL;
		else
			s.sc = NULL;
		snprintf(f->sid_gone, sizeof f->sid_gone, "%s", s.sid);
	}
	else if (ended && f->schedules)
	{
		f->dead = 1;
		if (xf_blk(f, 2, 1))
			rc = f->rc;
	}
	xf_cl_free(&s);
	f->cl = NULL;
	return rc;
}

/* ---- shell: the ring, over a subscribed connection (3.3 Shell) ---- */

struct xf_sb
{
	struct xr_ring_acc acc;
	struct xr_chapters ch;
	struct xr_index *refs;
	struct ring_snap rs;
	int none;		/* a master before #119: no ring op */
};

static void
xf_sb_free(struct xf_sb *b)
{
	xr_chapters_free(&b->ch);
	xr_index_free(b->refs);
	memset(&b->ch, 0, sizeof b->ch);
	b->refs = NULL;
}

/* The whole ring again, built as the one-shot builds it (so a batch's diff
** is exact): ring_fetch_rd's code, or -5 out of memory. */
static int
xf_sb_build(struct xf *f, struct xf_sb *b, const char *label)
{
	struct xr_sink k;
	int tries, fr = -4, r = 0;

	for (tries = 0; tries < 3 && fr == -4; tries++)
	{
		xf_sb_free(b);
		memset(&b->acc, 0, sizeof b->acc);
		xr_shell_begin(&b->acc.sh, &b->ch);
		if (!(b->refs = xr_index_new()))
			return -5;
		xr_index_sink(b->refs, &k);
		if (xr_shell_refs(&b->acc.sh, &k, label) != 0)
			return -5;
		fr = ring_fetch_rd(f->conn, &f->rd, DCH_RING_F_SUB |
		                   DCH_RING_F_SCREEN, NULL, &b->rs, xr_ring_rec,
		                   &b->acc);
		if (fr == 0)
			b->acc.lost = ring_screen(f->t->sock, &b->rs, &b->acc.sh,
			                          xr_ring_rec, &b->acc, CTL_IDLE_MS);
		xr_shell_end(&b->acc.sh);
	}
	/* moved while we read, or a wake behind the reply (kqueue says
	** nothing of bytes already read): once more */
	if (fr == 0 && (r = xf_drain(f)) < 0)
		return -3;
	if (fr == 0 && (b->rs.woke || r))
		f->pending = 1;
	return fr;
}

static void
xf_sb_answer(const struct xr_target *t, struct xf_sb *b, const char *project,
             const char *label, struct xr_answer *a)
{
	memset(a, 0, sizeof *a);
	a->session = t->name;
	a->session_id = b->rs.sid;
	a->live = 1;
	a->corpus = "none";
	a->lines = -1;
	a->complete = 1;
	a->project = project;
	a->project_label = label;
	a->other_projects = xf_others(b->rs.sid, project);
	if (!b->none)
		xr_shell_fill(a, &b->rs, &b->acc, &b->ch, b->refs, t->sock);
	a->available = strcmp(a->corpus, "none") != 0;
}

#define XF_MODE (DCH_RING_S_OFF | DCH_RING_S_PAUSED)

/* first: nothing written yet, so a fifth subscriber can still say busy. */
/* 1 when the session is gone (cmd_query -4); a live answer is freed */
static int
xf_gone(const struct xr_target *t)
{
	struct cmd_info ci;
	int qc = cmd_query(t->sock, &ci);

	if (qc == 0)
		cmd_info_free(&ci);
	return qc == -4;
}

static int
xf_shell(struct xf *f, const char *label, int first)
{
	const struct xr_target *t = f->t;
	struct xf_sb *b = calloc(1, sizeof *b);
	struct xr_answer a;
	struct ring_snap was;
	char project[1200];
	int rc = 0, ev, fr, r, wc;

	xr_project_key(label, project, sizeof project);
	if (!b)
		return xr_failed();
	f->sid = b->rs.sid;	/* --tasks' header; no agent, no memory */
	f->agent = "";
	snprintf(f->cwd, sizeof f->cwd, "%s", label);
	if ((r = control_connect_path(t->sock)) < 0)
	{
		free(b);
		return first ? xr_no_session() : 0;
	}
	xf_watch_conn(f, r);
	fr = xf_sb_build(f, b, label);
	if (fr == -1 || fr == -3 || fr == -5)
	{
		rc = fr == -5 ? xr_failed() : fr == -1 || xf_gone(t)
		     ? (first ? xr_no_session() : 0) : xr_failed();
		goto out;
	}
	if (fr == 0 && !(b->rs.status & DCH_RING_S_SUB) &&
	    !(b->rs.status & DCH_RING_S_OFF))
	{
		if (first)
		{
			fputs("dch: busy\n", stderr);	/* 3.3: a fifth */
			rc = 1;
		}
		goto out;
	}
	/* fr -2: a master before #119, no corpus; its EOF still ends us */
	if (fr != 0)
	{
		b->none = 1;
		b->rs.status = DCH_RING_S_OFF;
	}
	xf_sb_answer(t, b, project, label, &a);
	if (xf_snapshot(f, &a, f->why))
	{
		rc = f->rc;
		goto out;
	}
	was = b->rs;
	wc = a.agent ? a.claudes : -1;
	for (;;)
	{
		long long t0, c0, took;
		size_t nref = 0;
		int lost = 0, evict = 0;
		long due = xf_min(xf_due(f), xf_side_ms(f));

		/* paused: the master wakes us only when its agent pid changes,
		** so the Claude count is polled; a change is a reset (LOW-X16) */
		if ((was.status & DCH_RING_S_PAUSED) &&
		    (due < 0 || due > XF_CLAUDES_MS))
			due = XF_CLAUDES_MS;
		ev = xf_wait(f, due);
		if (ev & XE_OUT)
			break;
		if ((xf_side_ms(f) == 0 || (ev & XE_JOB)) && xf_side(f))
		{
			rc = f->rc;
			break;
		}
		if ((ev & XE_CONN) && (r = xf_drain(f)) != 0)
		{
			if (r < 0)
			{
				rc = xf_lost(f);	/* it ended, or --restart */
				break;
			}
			f->pending = 1;
		}
		if ((was.status & DCH_RING_S_PAUSED) && !f->pending &&
		    (r = xr_claudes(t->sock)) >= 0 && r != wc)
			f->pending = 1;
		if (!f->pending || xf_due(f) != 0)
			continue;
		t0 = xr_now_ms();
		c0 = xf_cpu_ms();
		f->pending = 0;
		if ((fr = xf_sb_build(f, b, label)) != 0)
		{
			/* hung up mid-batch: the session ended (3.3: exit 0),
			** or a --restart */
			rc = fr == -1 || (fr == -3 && xf_gone(t)) ? xf_lost(f)
			     : xr_failed();
			break;
		}
		if (!(b->rs.status & DCH_RING_S_SUB))
		{
			/* our slot went to a fifth while we left a wake unanswered
			** 3 s, and none is free: busy, as a fifth at the start
			** (QA 1.52.0 LOW-7, Prosper's ruling A) */
			fputs("dch: busy\n", stderr);
			rc = 1;
			break;
		}
		xf_sb_answer(t, b, project, label, &a);
		if (strcmp(b->rs.sid, was.sid) ||
		    (b->rs.status & XF_MODE) != (was.status & XF_MODE) ||
		    (a.agent && a.claudes != wc))
		{
			/* a new image (a failed handover), the ring paused for an
			** agent or resumed, or a Claude more or fewer under the
			** pause: what the session is now */
			f->why = "rotated";
			rc = XF_RESET;
			break;
		}
		if (b->rs.status & XF_MODE)
		{
			xf_built(f, xf_cpu_ms() - c0);
			continue;	/* no ring: nothing to diff */
		}
		took = xf_cpu_ms() - c0;	/* before the write (LOW-8) */
		if (b->rs.epoch != was.epoch)
		{
			/* ED 3, RIS or --clear: always, never evict (T9g) */
			if (xf_snapshot(f, &a, "cleared"))
			{
				rc = f->rc;
				break;
			}
		}
		else
		{
			evict = b->rs.head > was.head;
			if (xr_delta(f->sent, &a, b->rs.head, &nref, &lost) != 0)
			{
				rc = xr_failed();
				break;
			}
			took = xf_cpu_ms() - c0;
			if (evict)
			{
				/* 3.3: the step's first line, before its counts */
				printf("{\"schema\":1,\"evict\":{\"seq\":%llu}}\n",
				       (unsigned long long)b->rs.head);
				if (xf_out(f))
				{
					rc = f->rc;
					break;
				}
			}
			if (lost || (evict && nref > XF_EVICT_KEYS &&
			             (f->evict_at < 0 ||
			              t0 - f->evict_at >= XF_EVICT_MS)))
			{
				f->evict_at = t0;
				if (xf_snapshot(f, &a, "evicted"))
				{
					rc = f->rc;
					break;
				}
			}
			else if (xf_deltas(f, &a))
			{
				rc = f->rc;
				break;
			}
		}
		xf_built(f, took);
		dch_trace("xray follow: batch keys=%zu changed=%zu evict=%d",
		          xr_index_keys(b->refs), nref, evict);
		was = b->rs;
	}
out:
	xf_sb_free(b);
	free(b);
	return rc;
}

/* --follow (3.3): a History session's snapshot and exit 0; a live one's,
** then its deltas until it ends or the reader leaves. */
static int
xr_follow(const struct xr_target *t, int tasks, int memory, int schedules)
{
	struct xf f;
	char cmd[1024];
	int rc, first = 1;

	/* an ended session: --tasks', --memory's and --schedules' one-shot
	** blocks after it */
	if (t->kind == XR_ENDED)
		return (rc = xr_json(t, NULL, 1)) != 0 ? rc
		       : tasks && (rc = xr_tasks_q(t)) != 0 ? rc
		       : memory && (rc = xr_memory(t)) != 0 ? rc
		       : schedules ? xr_list_q(t, XCMD_TASK, 1) : 0;
	memset(&f, 0, sizeof f);
	f.t = t;
	f.tasks = tasks;
	f.memory = memory;
	f.schedules = schedules;
	f.cmd[0] = tasks && dch_config_get("tasks_command", cmd, sizeof cmd) > 0
	           && cmd[0];
	f.cmd[1] = memory &&
	           dch_config_get("memory_command", cmd, sizeof cmd) > 0 &&
	           cmd[0];
	f.evict_at = -1;
	f.gap = XF_BATCH_MS;
	f.q = f.conn = f.jfd[0] = f.jfd[1] = -1;
	if (!(f.sent = xr_sent_new()))
		return xr_failed();
	if (f.cmd[0] || f.cmd[1])
	{
		struct sigaction sa, old;
		int k;

		memset(&sa, 0, sizeof sa);
		sa.sa_handler = xf_sig;
		for (k = 0; k < 3; k++)	/* an ignored one stays ignored */
			if (sigaction(xf_sigs[k], NULL, &old) == 0 &&
			    old.sa_handler != SIG_IGN)
				sigaction(xf_sigs[k], &sa, NULL);
	}
	for (;;)
	{
		struct cmd_info ci;
		struct crec c;
		struct xr_cx x;
		char label[PATH_MAX] = "";
		int qc = cmd_query(t->sock, &ci), claude, codex = 0;

		if (qc == -4)
		{
			rc = first ? xr_no_session() : 0;
			break;
		}
		if (qc == 0 && ci.pid > 0)
			(void)proc_cwd(ci.pid, label, sizeof label);
		claude = qc == 0 && xr_live_claude(&ci, &c);
		if (!claude && qc == 0)
			codex = xr_live_codex(&ci, &x);	/* 7.4 */
		if (qc == 0)
			cmd_info_free(&ci);
		if (xf_watch_open(&f) < 0)
		{
			rc = xr_failed();
			break;
		}
		f.pending = 0;
		f.cl = NULL;
		rc = claude ? xf_claude(&f, &c, NULL, label)
		     : codex ? xf_claude(&f, NULL, &x, label)
		     : xf_shell(&f, label, first);
		xf_watch_close(&f);
		first = 0;
		if (rc != XF_RESET)
			break;
		dch_trace("xray follow: reset %s", f.why);
	}
	xf_job_kill(&f, 0);	/* the follow's end: no run left behind */
	xf_job_kill(&f, 1);
	dch_trace("xray follow: end rc=%d woke=%lu deadlines=%lu", rc, f.woke,
	          f.timed);
	xr_sent_free(f.sent);
	for (first = 0; first < 3; first++)
	{
		free(f.blk[first]);
		free(f.cmdout[first]);
	}
	xr_scheds_free(f.sc_gone);
	return rc;
}

/* n names a History record (by name, file or <file>.json): a local name
** with ':' is resolved here before it is read as host:name. */
static int
xr_local(const char *n, const struct hrec *r, int nr)
{
	char cb[256];
	int byfile = xr_record_form(n), k;
	const char *stem = byfile ? cb : canon_name(n, cb, sizeof cb);

	if (byfile)
		snprintf(cb, sizeof cb, "%.*s", (int)(strlen(n) - 5), n);
	for (k = 0; k < nr; k++)
		if (rec_hit(&r[k], n, stem, byfile))
			return 1;
	return 0;
}

/* host:name is a remote session's (#087, #122): no local session or History
** record of that exact name, and the part before the ':' a known host
** (--hosts, remote_hosts or a cached remote row; none while remote hosts
** are off). --xray and the control verbs both route by it. Under xv_route
** the view's row or attach decides instead. */
static int
name_routes_remote(const char *n)
{
	char host[DCH_RHOST_MAX];
	struct hrec *r;
	size_t hl = strcspn(n, ":");
	int nr, hit, known;

	if (xv_route)
		return xv_route > 0 && hl < sizeof host && n[hl] == ':';
	if (!name_is_remote(n) || hl >= sizeof host)
		return 0;
	snprintf(host, sizeof host, "%.*s", (int)hl, n);
	known = dch_remote_known(host);
	if (!known && !dch_remote_on())
		return 0;
	nr = history_load(&r);
	hit = !xr_local(n, r, nr);
	hrec_free(r, nr);
	if (hit && !known && !g_rhint[0])
		snprintf(g_rhint, sizeof g_rhint, "%s", host);
	return hit && known;
}

/* The X-ray view (#175): `dch --xray <n>`, no --json, on this terminal as
** the picker runs (the alternate screen, raw), restored on every way out,
** a signal's too (picker_sigint). stdout not a terminal: refused, exit 2. */
static int
xray_view(const char *n)
{
	struct sigaction sa, owinch;
	char err[400];
	int fd = isatty(STDOUT_FILENO) ? open("/dev/tty", O_RDWR | O_CLOEXEC)
	         : -1, rc;

	if (fd < 0 || tcgetattr(fd, &picker_saved_term) < 0)
	{
		if (fd >= 0)
			close(fd);
		fputs("dch: the --xray view needs a terminal (--json prints the "
		      "object)\n", stderr);
		return 2;
	}
	picker_tty_fd = fd;
	picker_term_saved = 1;
	signal(SIGINT, picker_sigint);
	signal(SIGTERM, picker_sigint);
	signal(SIGHUP, picker_sigint);
	/* no SA_RESTART: a resize wakes the view's wait at once */
	memset(&sa, 0, sizeof sa);
	sa.sa_handler = pk_on_winch;
	sigemptyset(&sa.sa_mask);
	sigaction(SIGWINCH, &sa, &owinch);
	picker_raw_on(fd);
	picker_alt = 1;
	tw(fd, "\033[?1049h\033[?7l\033[H\033[2J\033[>1u");
	rc = xv_run(fd, n, err, sizeof err);
	picker_restore();
	signal(SIGINT, SIG_DFL);
	signal(SIGTERM, SIG_DFL);
	signal(SIGHUP, SIG_DFL);
	sigaction(SIGWINCH, &owinch, NULL);
	if (rc)
		fprintf(stderr, "%s\n", err);
	return rc;
}

/* The in-attach X-ray chord's view (#187), in attach.c's child: this
** session's, opened on Refs (#294); a remote attach's is host:name's (#189),
** --host's host put in front. A failure is said and waits for a key: the
** attach's repaint on return would wipe it at once. */
static int
attach_xray_view(void)
{
	char n[DCH_RHOST_MAX + sizeof session_name];
	int rc;

	xv_tab = 1;
	snprintf(n, sizeof n, "%s%s%s", remote_host ? remote_host : "",
	         remote_host ? ":" : "", session_name);
	xv_route = attach_remote ? 1 : -1;
	rc = xray_view(n);
	xv_route = 0;
	if (rc != 0)
	{
		tw(STDERR_FILENO, "\r(any key: back to the session)");
		/* the any key and what follows it, none of it for the session
		** (LOW-R8, #230) */
		xv_drop_keys(STDIN_FILENO, 1);
	}
	/* left with o: the attach drops a held o's repeats (#331) */
	return rc == 0 && xv_go[0] ? ATTACH_XRAY_OPENED : rc;
}

/* `dch --xray --requests --json` on this host (#852): one long-lived reader
** per client. Each stdin line {"req":N,"argv":[...]} is one ask, argv what
** follows `dch --xray` in its one-shot (the session among the flags); its
** answer is that one-shot's stdout lines, each as {"req":N,"line":<line>},
** its stderr lines as {"req":N,"stderr":"..."}, then one
** {"req":N,"exit":E,"why":W}, W null or "refused". An ask runs in a fork of
** this process (no exec, no dyld), many at once, so a command block's run
** never holds another ask back; answers come as each ends. Warm state, per
** session (an LRU of XQ_LRU): the last clean snapshot, --tasks and
** --memory answer of a live Claude session, kept while its key (the
** Claude's pid and session id, the transcript's device, inode, size and
** ns mtime) is unchanged, for XQ_TTL_MS at most (commands, a memory dir,
** other sessions' other_projects change without the transcript). A hit is
** a master query and two stats, no fork. --schedules is printed again on
** every ask from its kept decode (below): the durable file and the clock
** are read as the one-shot reads them. Everything else (--questions with
** its own kept answer, #789, --ref, --search, an ended session, a shell,
** a Codex) forks every time. #869: a live Claude's --schedules after its
** transcript grew resumes the schedules decode kept here (else the one
** #850 saved beside the socket, which a fork's one-shot writes) and reads
** the appended bytes only, in this process: at most XQ_STEP of them (a few
** ms prefiltered), so no ask waits long on it; more, a truncation or
** another file (or the whole read's size): the fork, and the next ask
** resumes its saved decode. The
** snapshot keeps the fork (its head + tail window and xr_claude_end's
** chapters are not incremental). */
#define XQ_KIDS 8
#define XQ_STEP XF_SLICE
#define XQ_LRU 4
#define XQ_TTL_MS 10000LL	/* XR_QS_FRESH_S's 10 s */
#define XQ_LINE_MAX (64 << 10)

static int xray_main(int argc, char **argv);

struct xq_buf
{
	char *p;
	size_t n, cap;
	int bad;
};

static void
xq_add(struct xq_buf *b, const void *s, size_t n)
{
	char *q;
	size_t c;

	if (b->bad || !n)
		return;
	if (b->n + n + 1 > b->cap)
	{
		for (c = b->cap ? b->cap : 4096; c < b->n + n + 1; c *= 2)
			;
		if (!(q = realloc(b->p, c)))
		{
			b->bad = 1;
			return;
		}
		b->p = q;
		b->cap = c;
	}
	memcpy(b->p + b->n, s, n);
	b->n += n;
	b->p[b->n] = '\0';
}

static void
xq_s(struct xq_buf *b, const char *s)
{
	xq_add(b, s, strlen(s));
}

struct xq_ent
{
	char *b;	/* the one-shot's stdout, its perf line left out */
	size_t n;
	unsigned long long key;
	long long at;
};

struct xq_sess
{
	char name[600];
	long pid;
	struct crec c;
	struct stat rst;	/* c.rec's, to know when to look again */
	char path[2048];	/* the transcript */
	struct stat tst;	/* its stat at the last xq_key */
	long long used;
	struct xq_ent e[4];	/* snapshot, tasks, memory, schedules */
	/* #869: the schedules decode of path's first xr_claude_next(sd)
	** bytes (inode sino, head hash shl/shh), ssc its sink; NULL none */
	struct xr_claude *sd;
	struct xr_scheds *ssc;
	uint64_t sino, shl, shh;
	uint64_t ssv;	/* where the saved decode (#850) is at, at least */
};

struct xq_kid
{
	pid_t pid;
	int fd[2], kind;
	long long req;
	unsigned long long key;
	char name[600];
	struct xq_buf out[2];
};

static struct xq_sess xq_ss[XQ_LRU];
static struct xq_kid xq_kids[XQ_KIDS];
static long long xq_tick;

static void
xq_put(struct xq_buf *b)
{
	size_t w = 0;
	ssize_t k;

	while (!b->bad && w < b->n)
		if ((k = write(STDOUT_FILENO, b->p + w, b->n - w)) > 0)
			w += (size_t)k;
		else if (k < 0 && errno != EINTR)
			exit(0);	/* the reader left: --follow's exit 0 */
	b->n = 0;
}

static void
xq_req(struct xq_buf *o, long long req)
{
	char v[32];

	if (req > 0)
		snprintf(v, sizeof v, "{\"req\":%lld,", req);
	else
		snprintf(v, sizeof v, "{\"req\":null,");
	xq_s(o, v);
}

/* s[0..n) as a JSON string */
static void
xq_str(struct xq_buf *o, const char *s, size_t n)
{
	char *t = malloc(n + 1), *q = malloc(6 * n + 3);

	if (t && q)
	{
		memcpy(t, s, n);
		t[n] = '\0';
		xq_add(o, q, dch_json_quote(q, 6 * n + 3, t));
	}
	else
		o->bad = 1;
	free(t);
	free(q);
}

/* b's lines (n bytes) as {"req":N,"<k>":...}: a JSON object line as is,
** anything else (stderr's) as a string */
static void
xq_lines(struct xq_buf *o, long long req, const char *k, const char *b,
         size_t n)
{
	const char *s = b, *e = b + n, *nl;

	while (s < e)
	{
		if (!(nl = memchr(s, '\n', (size_t)(e - s))))
			nl = e;
		xq_req(o, req);
		xq_s(o, "\"");
		xq_s(o, k);
		xq_s(o, "\":");
		if (*k == 'l' && *s == '{' && nl > s && nl[-1] == '}')
			xq_add(o, s, (size_t)(nl - s));
		else
			xq_str(o, s, (size_t)(nl - s));
		xq_s(o, "}\n");
		s = nl + 1;
	}
}

static void
xq_exit(struct xq_buf *o, long long req, int code, const char *why,
        long long kept)
{
	char v[96], k[40] = "";

	/* #886: a kept answer's end frame says how old it is */
	if (kept >= 0)
		snprintf(k, sizeof k, ",\"kept_ms\":%lld", kept);
	xq_req(o, req);
	snprintf(v, sizeof v, "\"exit\":%d,\"why\":%s%s%s%s}\n", code,
	         why ? "\"" : "", why ? why : "null", why ? "\"" : "", k);
	xq_s(o, v);
}

static void
xq_refuse(struct xq_buf *o, long long req, const char *msg)
{
	xq_lines(o, req, "stderr", msg, strlen(msg));
	xq_exit(o, req, 2, "refused", -1);
}

/* the session's slot, an old one reused (LRU) */
static struct xq_sess *
xq_sess(const char *n)
{
	struct xq_sess *s = &xq_ss[0];
	int k;

	for (k = 0; k < XQ_LRU; k++)
		if (!strcmp(xq_ss[k].name, n))
		{
			s = &xq_ss[k];
			s->used = ++xq_tick;
			return s;
		}
	for (k = 1; k < XQ_LRU; k++)
		if (xq_ss[k].used < s->used)
			s = &xq_ss[k];
	for (k = 0; k < 4; k++)
		free(s->e[k].b);
	xr_claude_free(s->sd);
	xr_scheds_free(s->ssc);
	memset(s, 0, sizeof *s);
	snprintf(s->name, sizeof s->name, "%s", n);
	s->used = ++xq_tick;
	return s;
}

static unsigned long long
xq_mix(unsigned long long h, const void *p, size_t n)
{
	const unsigned char *b = p;

	while (n--)
		h = (h ^ *b++) * 1099511628211ULL;
	return h;
}

/* A live Claude session's key, 0 when it has none (not one, or gone): its
** Claude found again only when the pid or its record changed. */
static unsigned long long
xq_key(struct xq_sess *s)
{
	char sock[1100], cfg[1400], project[1200];
	struct cmd_info ci;
	struct stat st;
	unsigned long long h = 14695981039346656037ULL;
	long pid;
	int held;

	if (xr_uuid_form(s->name) || xr_record_form(s->name) ||
	    xr_label_id_shaped(s->name, strlen(s->name)))
		return 0;
	session_sock_path(s->name, sock, sizeof sock);
	if (cmd_query(sock, &ci) != 0)
		return s->pid = 0;
	pid = ci.pid;
	held = !strcmp(ci.state, "held");
	cmd_info_free(&ci);
	if (pid <= 0 || held)
		return s->pid = 0;
	if (pid != s->pid || stat(s->c.rec, &st) < 0 ||
	    st.st_ino != s->rst.st_ino || st.st_size != s->rst.st_size ||
	    SD_MT(st).tv_sec != SD_MT(s->rst).tv_sec ||
	    SD_MT(st).tv_nsec != SD_MT(s->rst).tv_nsec)
	{
		s->pid = 0;
		if (claude_find(pid, 1, &s->c) != 1 || !xr_uuid_shaped(s->c.sid) ||
		    stat(s->c.rec, &s->rst) < 0)
			return 0;
		xr_crec_cfg(&s->c, cfg, sizeof cfg);
		if (!cfg[0] || xr_claude_lookup(cfg, s->c.sid, s->path,
		                                sizeof s->path, &st, project,
		                                sizeof project) < 0)
			return 0;
		s->pid = pid;
	}
	if (stat(s->path, &st) < 0)
		return s->pid = 0;
	s->tst = st;
	h = xq_mix(h, &pid, sizeof pid);
	h = xq_mix(h, s->c.sid, strlen(s->c.sid));
	h = xq_mix(h, s->c.cwd, strlen(s->c.cwd) + 1);
	h = xq_mix(h, &st.st_dev, sizeof st.st_dev);
	h = xq_mix(h, &st.st_ino, sizeof st.st_ino);
	h = xq_mix(h, &st.st_size, sizeof st.st_size);
	/* XI108: in ns, a same-size rewrite in the same second is a change */
	h = xq_mix(h, &SD_MT(st), sizeof SD_MT(st));
	return h | 1;
}

/* the ms since t0 (us), as the perf line writes it */
static void
xq_ms(struct xq_buf *o, long long us)
{
	char v[48];

	snprintf(v, sizeof v, "%lld.%lld", us / 1000, us % 1000 / 100);
	xq_s(o, v);
}

/* An ask's argv checked: only the one-shot read forms, --json in, one
** session word. *kind: 0 snapshot, 1 tasks, 2 memory, 3 schedules, the
** kept ones, else -1. NULL, or the refusal. */
static const char *
xq_argv(char **av, int ac, const char **n, int *kind, int *perf)
{
	static const char *val[] = { "--ref", "--scope", "--budget-ms",
	                             "--chapter", "--search", "--since",
	                             "--limit", NULL };
	static const char *one[] = { "--json", "--perf", "--tasks", "--memory",
	                             "--schedules", "--full", "--no-github",
	                             "--prompts", "--refs", "--questions",
	                             NULL };
	int k, j, json = 0, other = 0, blk = 0, seen = 0;

	*n = NULL;
	*kind = -1;
	*perf = 0;
	for (k = 0; k < ac; k++)
	{
		for (j = 0; val[j] && strcmp(av[k], val[j]); j++)
			;
		if (val[j])
		{
			k++;
			other = 1;
			continue;
		}
		for (j = 0; one[j] && strcmp(av[k], one[j]); j++)
			;
		if (one[j])
		{
			/* XI109: a repeated flag is the one-shot's "twice" error:
			** the fork answers it */
			if (seen & 1 << j)
				other = 1;
			seen |= 1 << j;
			json |= j == 0;
			*perf |= j == 1;
			if (j >= 2 && j <= 4 && !blk)
				blk = j - 1;
			else if (j >= 2)
				other = 1;
			continue;
		}
		if (av[k][0] == '-')
			return "dch: bad request: --requests takes the one-shot "
			       "read forms only";
		if (*n)
			return "dch: bad request: one session per request";
		*n = av[k];
	}
	if (!json)
		return "dch: bad request: --json is required";
	if (!*n)
		return "dch: bad session";
	/* XI109: a word the one-shot's name_ok refuses is its "bad session":
	** the fork answers it */
	if (!other && name_ok(*n))
		*kind = blk;
	return NULL;
}

static void
xq_kid_close(struct xq_kid *q, int i)
{
	if (q->fd[i] >= 0)
		close(q->fd[i]);
	q->fd[i] = -1;
}

/* the ask in a fork: xray_main's one-shot, stdout and stderr to pipes */
static int
xq_spawn(struct xq_buf *o, long long req, char **av, int ac, int kind,
         unsigned long long key, const char *n)
{
	struct xq_kid *q = NULL;
	int po[2], pe[2], k, dn;

	for (k = 0; k < XQ_KIDS && !q; k++)
		if (!xq_kids[k].pid)
			q = &xq_kids[k];
	if (!q || pipe(po) < 0)
		return -1;
	if (pipe(pe) < 0)
	{
		close(po[0]);
		close(po[1]);
		return -1;
	}
	(void)fflush(NULL);
	if ((q->pid = fork()) < 0)
	{
		q->pid = 0;
		close(po[0]);
		close(po[1]);
		close(pe[0]);
		close(pe[1]);
		return -1;
	}
	if (q->pid == 0)
	{
		for (k = 0; k < XQ_KIDS; k++)
			if (xq_kids[k].pid && &xq_kids[k] != q)
			{
				xq_kid_close(&xq_kids[k], 0);
				xq_kid_close(&xq_kids[k], 1);
			}
		if ((dn = open("/dev/null", O_RDONLY)) >= 0)
		{
			(void)dup2(dn, STDIN_FILENO);
			close(dn);
		}
		(void)dup2(po[1], STDOUT_FILENO);
		(void)dup2(pe[1], STDERR_FILENO);
		close(po[0]);
		close(po[1]);
		close(pe[0]);
		close(pe[1]);
		signal(SIGPIPE, SIG_DFL);
		xr_pf_main = xr_pf_us();	/* exec_ms: the fork's */
		xr_rd_bytes = 0;
		k = xray_main(ac, av);
		(void)fflush(NULL);
		_exit(k);
	}
	close(po[1]);
	close(pe[1]);
	q->fd[0] = po[0];
	q->fd[1] = pe[0];
	q->req = req;
	q->kind = kind;
	q->key = key;
	snprintf(q->name, sizeof q->name, "%s", n);
	(void)o;
	return 0;
}

/* a kid's pipes both shut: its answer, kept when clean */
static void
xq_done(struct xq_buf *o, struct xq_kid *q)
{
	struct xq_sess *s;
	struct xq_ent *e;
	int st = 0, code;
	char *p;
	size_t l;

	while (waitpid(q->pid, &st, 0) < 0 && errno == EINTR)
		;
	code = WIFEXITED(st) ? WEXITSTATUS(st) : 3;
	xq_lines(o, q->req, "line", q->out[0].p, q->out[0].n);
	xq_lines(o, q->req, "stderr", q->out[1].p, q->out[1].n);
	xq_exit(o, q->req, code, NULL, -1);
	if (q->kind >= 0 && q->key && !code && !q->out[0].bad &&
	    !q->out[1].n)
	{
		s = xq_sess(q->name);
		e = &s->e[q->kind];
		free(e->b);
		e->b = q->out[0].p;
		e->n = q->out[0].n;
		/* the perf line is the ask's, never kept */
		for (l = 0; l < e->n;)
		{
			p = memchr(e->b + l, '\n', e->n - l);
			if (!strncmp(e->b + l, "{\"schema\":1,\"perf\":", 19))
			{
				size_t m = p ? (size_t)(p - e->b) + 1 - l
				             : e->n - l;

				memmove(e->b + l, e->b + l + m, e->n - l - m);
				e->n -= m;
				continue;
			}
			l = p ? (size_t)(p - e->b) + 1 : e->n;
		}
		e->key = q->key;
		e->at = now_ms();
		q->out[0].p = NULL;
	}
	free(q->out[0].p);
	free(q->out[1].p);
	memset(q, 0, sizeof *q);
}

/* an answer in process: --perf's line (no fork: exec_ms 0.0), the exit */
static void
xq_perf(struct xq_buf *o, long long req, int kind, int perf, long long t0,
        long long kept)
{
	if (perf)
	{
		xq_req(o, req);
		xq_s(o, "\"line\":{\"schema\":1,\"perf\":{\"exec_ms\":0.0,");
		xq_s(o, kind ? "\"blocks\":{\"" : "\"snapshot_ms\":");
		if (kind)
		{
			xq_s(o, kind == 1 ? "tasks" : kind == 2 ? "memory"
			     : "schedules");
			xq_s(o, "\":");
		}
		xq_ms(o, xr_pf_us() - t0);
		xq_s(o, kind ? "}}}}\n" : "}}}\n");
	}
	xq_exit(o, req, 0, NULL, kept);
}

static void
xq_sd_free(struct xq_sess *s)
{
	xr_claude_free(s->sd);
	xr_scheds_free(s->ssc);
	s->sd = NULL;
	s->ssc = NULL;
}

/* #869: s's --schedules (a live Claude's, its transcript s->tst) as the
** one-shot's xr_tasks_file answers it, into e (key): the decode kept in s,
** else #850's saved one, and the bytes past it, at most XQ_STEP. -1: none
** usable (none saved, too far behind, truncated, another file, a read
** failed): the fork answers. */
static int
xq_sched(struct xq_sess *s, struct xq_ent *e, unsigned long long key)
{
	const struct stat *st = &s->tst;
	struct xr_sch_state ss;
	char sock[1100], cwd[PATH_MAX] = "", *b = NULL;
	uint64_t size = (uint64_t)st->st_size, ino = (uint64_t)st->st_ino;
	uint64_t at, hl, hh;
	long long until;
	size_t n = 0;
	FILE *f;
	int fd, r;

	if (size > XR_SCH_WHOLE || getenv("DCH_XRAY_NOPF") ||
	    (fd = xr_seam_open(s->path, st)) < 0)
		return -1;
	session_sock_path(s->name, sock, sizeof sock);
	xr_st_sock = sock;
	/* the kept decode: this file still (its inode, the head it read),
	** not past its end, not far behind */
	if (s->sd && (ino != s->sino || (at = xr_claude_next(s->sd)) > size ||
	              size - at > XQ_STEP || xr_sst_head(fd, at, &hl, &hh) ||
	              hl != s->shl || hh != s->shh))
		xq_sd_free(s);
	if (!s->sd && (s->ssc = xr_sst_load(fd, st, &ss)))
	{
		if (size - ss.scanned_to <= XQ_STEP && (s->sd = xr_claude_new()))
		{
			xr_claude_scheds(s->sd, s->ssc, ino);
			xr_claude_sched_pf(s->sd);
			xr_claude_resume(s->sd, &ss);
			s->sino = ino;
			s->ssv = ss.scanned_to;
		}
		else
			xq_sd_free(s);
	}
	at = s->sd ? xr_claude_next(s->sd) : 0;
	if (!s->sd || xr_claude_tail(s->sd, fd, at, size) != 0 ||
	    xr_sst_head(fd, xr_claude_next(s->sd), &s->shl, &s->shh))
	{
		xq_sd_free(s);	/* shrunk under the read: the one-shot's */
		close(fd);
		xr_st_sock = NULL;
		return -1;
	}
	/* saved for a fork's one-shot and the follow as the one-shot saves
	** it, but only once it is XQ_STEP behind: a save costs more than a
	** small tail's decode */
	if (xr_claude_next(s->sd) - s->ssv > XQ_STEP)
	{
		xr_sst_save(fd, st, s->sd, s->ssc);
		s->ssv = xr_claude_next(s->sd);
	}
	close(fd);
	xr_st_sock = NULL;
	if (s->c.cwd[0])
		snprintf(cwd, sizeof cwd, "%s", s->c.cwd);
	else
		(void)proc_cwd(s->pid, cwd, sizeof cwd);
	if (!(f = open_memstream(&b, &n)))
		return -1;
	r = xr_scheds_print_durable(f, s->ssc, cwd, s->name, s->c.sid, 0, 1,
	                            (long long)time(NULL), &until);
	if (fclose(f) != 0 || r != 0)
	{
		free(b);
		return -1;
	}
	free(e->b);
	e->b = b;
	e->n = n;
	e->key = key;
	e->at = now_ms();
	return 0;
}

/* one stdin line */
static void
xq_ask(struct xq_buf *o, char *line, size_t len)
{
	struct json_parser p;
	char *av[32], num[24], *store = NULL;
	const char *n, *why;
	long long req = -1, t0 = xr_pf_us();
	int t, a, i, ac = 0, kind, perf;
	size_t used = 0;
	unsigned long long key = 0;

	memset(&p, 0, sizeof p);
	if (len > XQ_LINE_MAX || dch_json_parse(&p, line) != 0 ||
	    p.tok[0].kind != JSON_OBJECT)
	{
		dch_json_free(&p);
		xq_refuse(o, -1, "dch: bad request");
		return;
	}
	if ((t = dch_json_field(&p, 0, "req")) > 0 &&
	    p.tok[t].kind == JSON_PRIMITIVE &&
	    p.tok[t].end - p.tok[t].start < (int)sizeof num)
	{
		char *end;

		snprintf(num, sizeof num, "%.*s", p.tok[t].end - p.tok[t].start,
		         line + p.tok[t].start);
		req = strtoll(num, &end, 10);
		if (*end || !isdigit((unsigned char)num[0]) || req < 1 ||
		    req > 2147483647)
			req = -1;
	}
	a = dch_json_field(&p, 0, "argv");
	if (req > 0 && a > 0 && p.tok[a].kind == JSON_ARRAY &&
	    (store = malloc(len + 1)))
	{
		for (i = a + 1; i < p.tok[a].next && ac >= 0; i = p.tok[i].next)
		{
			if (ac == 31 || p.tok[i].kind != JSON_STRING ||
			    dch_json_decode(&p, i, store + used, len + 1 - used) != 0)
				ac = -1;
			else
			{
				av[ac++] = store + used;
				used += strlen(store + used) + 1;
			}
		}
	}
	dch_json_free(&p);
	if (req < 0 || a <= 0 || ac < 0 || !store)
	{
		free(store);
		xq_refuse(o, req, "dch: bad request");
		return;
	}
	av[ac] = NULL;
	if ((why = xq_argv(av, ac, &n, &kind, &perf)))
	{
		xq_refuse(o, req, why);
		free(store);
		return;
	}
	if (kind >= 0)
	{
		struct xq_sess *s = xq_sess(n);
		struct xq_ent *e = &s->e[kind];

		key = xq_key(s);
		/* XI107: a snapshot's other_projects counts other sessions, so
		** it is kept 10 s too; XI106: a --schedules answer is never
		** reused as printed, xq_sched prints it again (the durable file
		** and the clock as of now) from the kept decode */
		if (key && e->b && e->key == key && kind != 3 &&
		    now_ms() - e->at < XQ_TTL_MS)
		{
			xq_lines(o, req, "line", e->b, e->n);
			xq_perf(o, req, kind, perf, t0,
			        now_ms() - e->at);
			free(store);
			return;
		}
		if (kind == 3 && key && xq_sched(s, e, key) == 0)
		{
			xq_lines(o, req, "line", e->b, e->n);
			xq_perf(o, req, kind, perf, t0, -1);
			free(store);
			return;
		}
	}
	if (xq_spawn(o, req, av, ac, kind, key, n) < 0)
	{
		xq_lines(o, req, "stderr", "dch: X-ray failed on this session",
		         33);
		xq_exit(o, req, 3, NULL, -1);
	}
	free(store);
}

static int
xq_nkids(void)
{
	int k, nk = 0;

	for (k = 0; k < XQ_KIDS; k++)
		nk += xq_kids[k].pid != 0;
	return nk;
}

/* in's whole lines, while a kid is free for one */
static void
xq_drain(struct xq_buf *in, struct xq_buf *o)
{
	char *nl;
	size_t l;

	while (xq_nkids() < XQ_KIDS && (nl = memchr(in->p, '\n', in->n)))
	{
		*nl = '\0';
		l = (size_t)(nl - in->p);
		if (l && strspn(in->p, " \t\r") != l)
			xq_ask(o, in->p, l);
		memmove(in->p, nl + 1, in->n - l - 1);
		in->n -= l + 1;
		xq_put(o);
	}
	if (in->n > XQ_LINE_MAX && !memchr(in->p, '\n', in->n))
	{
		/* shortcut: its tail reads as one more bad ask */
		xq_refuse(o, -1, "dch: bad request");
		in->n = 0;
	}
}

static int
xr_requests_local(void)
{
	struct xq_buf in = {0}, o = {0};
	char buf[65536];
	int eof = 0, k, i;
	ssize_t r;

	signal(SIGPIPE, SIG_IGN);
	xq_s(&o, "{\"schema\":1,\"ready\":{\"local\":true}}\n");
	for (;;)
	{
		struct pollfd pf[1 + 2 * XQ_KIDS];
		int np = 0;

		if (in.n)
			xq_drain(&in, &o);
		xq_put(&o);
		if (eof && !xq_nkids())
			break;
		pf[np].fd = eof || xq_nkids() == XQ_KIDS ? -1 : STDIN_FILENO;
		pf[np].events = POLLIN;
		pf[np++].revents = 0;
		for (k = 0; k < XQ_KIDS; k++)
			for (i = 0; i < 2; i++)
			{
				pf[np].fd = xq_kids[k].pid ? xq_kids[k].fd[i] : -1;
				pf[np].events = POLLIN;
				pf[np++].revents = 0;
			}
		if (poll(pf, (nfds_t)np, -1) < 0)
		{
			if (errno == EINTR)
				continue;
			return 3;
		}
		for (k = 0; k < XQ_KIDS; k++)
		{
			struct xq_kid *q = &xq_kids[k];

			for (i = 0; i < 2; i++)
				if (q->pid && q->fd[i] >= 0 && pf[1 + 2 * k + i].revents)
				{
					if ((r = read(q->fd[i], buf, sizeof buf)) > 0)
						xq_add(&q->out[i], buf, (size_t)r);
					else if (r == 0 || (errno != EINTR && errno != EAGAIN))
						xq_kid_close(q, i);
				}
			if (q->pid && q->fd[0] < 0 && q->fd[1] < 0)
				xq_done(&o, q);
		}
		if (!pf[0].revents)
			continue;
		if ((r = read(STDIN_FILENO, buf, sizeof buf)) > 0)
			xq_add(&in, buf, (size_t)r);
		else if (r == 0 || (errno != EINTR && errno != EAGAIN))
		{
			eof = 1;
			/* XI111: an unterminated last line is one more ask */
			if (in.n && in.p[in.n - 1] != '\n')
				xq_add(&in, "\n", 1);
		}
		if (in.bad)
			return 3;
	}
	free(in.p);
	free(o.p);
	return 0;
}

/* `dch --xray <n> [--json] [--clear|--follow]`, `--ref <text> [--scope
** session|project|all] [--full] [--budget-ms <ms>] --json`, `--search <text>
** --json` (#297), `--memory --json` (#322) and `--chapter <anchor> --json`
** (spec 3.1, 3.3-3.5): flags
** in any order, each once;
** `dch --xray <n>` alone is the view (#175, xray_view; a host:name's too,
** #188, each query over its own ctl connection). A
** host:name with --json (#157, spec 4.1) runs on the host over ctl once
** 3.1's rules pass here, whatever this dch runs locally: the host answers.
** --requests (#158, spec 4.3) holds a warm connection for requests read off
** stdin. */
static int
xray_main(int argc, char **argv)
{
	const char *n = NULL, *ref = NULL, *scope = NULL, *budget = NULL, *e;
	const char *chapter = NULL, *search = NULL, *since = NULL, *qid = NULL;
	const char *notify = NULL, *limit = NULL;
	int json = 0, clear = 0, full = 0, follow = 0, k, rc, nr, ni = 0, qi = 0;
	int requests = 0, tasks = 0, memory = 0, nogh = 0, questions = 0, live;
	int schedules = 0, prompts = 0, refs = 0;
	struct hrec *r = NULL;
	struct xr_target t;
	struct xr_refq q;
	struct xr_span sp;

	xr_t0 = xr_now_ms();
	xr_noclock = getenv("DCH_XRAY_NOCLOCK") != NULL;	/* tests only */
	{
		char v[16];

		/* DCH_NO_GITHUB=1: the suite's guard, as DCH_NO_REMOTE */
		xr_res_github = !dch_env_on("DCH_NO_GITHUB") &&
		                (!dch_config_get("xray_github", v, sizeof v) ||
		                 dch_config_bool("xray_github"));
	}
	/* tests only: 3.8's --ref caps lowered, never raised (files, bytes,
	** ms, the per-file head and tail, light's cwd walk) */
	if ((e = getenv("DCH_XRAY_CAPS")))
	{
		unsigned long long c[6] = {0};

		(void)sscanf(e, "%llu:%llu:%llu:%llu:%llu:%llu", &c[0], &c[1],
		             &c[2], &c[3], &c[4], &c[5]);
		if (c[0] && c[0] < xr_lim.files)
			xr_lim.files = c[0];
		if (c[1] && c[1] < xr_lim.bytes)
			xr_lim.bytes = c[1];
		if (c[2] && c[2] < (unsigned long long)xr_lim.ms)
			xr_lim.ms = (long long)c[2];
		if (c[3] && c[3] < xr_lim.head)
			xr_lim.head = c[3];
		if (c[4] && c[4] < xr_lim.tail)
			xr_lim.tail = c[4];
		if (c[5] && c[5] < xr_lim.cwd)
			xr_lim.cwd = c[5];
	}
	for (k = 0; k < argc; k++)
	{
		const char **v = !strcmp(argv[k], "--ref") ? &ref
		                 : !strcmp(argv[k], "--scope") ? &scope
		                 : !strcmp(argv[k], "--budget-ms") ? &budget
		                 : !strcmp(argv[k], "--chapter") ? &chapter
		                 : !strcmp(argv[k], "--search") ? &search
		                 : !strcmp(argv[k], "--since") ? &since
		                 : !strcmp(argv[k], "--notify") ? &notify
		                 : !strcmp(argv[k], "--limit") ? &limit : NULL;

		if (v && !*v && k + 1 < argc)
			*v = argv[++k];	/* the next element, even "-x" (3.1) */
		else if (!strcmp(argv[k], "--json") && !json)
			json = 1;
		else if (!strcmp(argv[k], "--clear") && !clear)
			clear = 1;
		else if (!strcmp(argv[k], "--full") && !full)
			full = 1;
		else if (!strcmp(argv[k], "--follow") && !follow)
			follow = 1;
		else if (!strcmp(argv[k], "--requests") && !requests)
			requests = 1;
		else if (!strcmp(argv[k], "--no-github") && !nogh)
			nogh = 1;
		else if (!strcmp(argv[k], "--tasks") && !tasks)
			tasks = 1;
		else if (!strcmp(argv[k], "--memory") && !memory)
			memory = 1;
		else if (!strcmp(argv[k], "--questions") && !questions)
			questions = 1;
		else if (!strcmp(argv[k], "--schedules") && !schedules)
			schedules = 1;
		else if (!strcmp(argv[k], "--prompts") && !prompts)
			prompts = 1;
		else if (!strcmp(argv[k], "--refs") && !refs)
			refs = 1;
		else if (!strcmp(argv[k], "--perf") && !xr_pf.on)
			xr_pf_init();
		else if (!strcmp(argv[k], "--answer") && !qid)
		{
			/* the qid, then "-": the text only ever on stdin, never in
			** ps (#692) */
			if (k + 2 >= argc || strcmp(argv[k + 2], "-"))
			{
				fputs("dch: bad usage: --answer <qid> - (the answer on "
				      "stdin)\n", stderr);
				return 2;
			}
			qid = argv[++k];
			qi = ++k;
		}
		else if (argv[k][0] == '-' && argv[k][1])
		{
			fprintf(stderr, "dch: bad usage: %s%s\n", argv[k],
			        v && *v ? " twice" : v ? " needs a value"
			        : (!strcmp(argv[k], "--json") ||
			           !strcmp(argv[k], "--clear") ||
			           !strcmp(argv[k], "--full") ||
			           !strcmp(argv[k], "--follow") ||
			           !strcmp(argv[k], "--requests") ||
			           !strcmp(argv[k], "--no-github") ||
			           !strcmp(argv[k], "--tasks") ||
			           !strcmp(argv[k], "--memory") ||
			           !strcmp(argv[k], "--questions") ||
			           !strcmp(argv[k], "--schedules") ||
			           !strcmp(argv[k], "--prompts") ||
			           !strcmp(argv[k], "--refs") ||
			           !strcmp(argv[k], "--perf") ||
			           !strcmp(argv[k], "--answer")) ? " twice"
			        : " is not an --xray flag of this dch");
			return 2;
		}
		else if (!n)
			n = argv[ni = k];
		else
		{
			fputs("dch: bad usage: one session per --xray\n", stderr);
			return 2;
		}
	}
	/* every form is one name-shaped word (3.1: a record name validated
	** like a name); xr_resolve tells the forms apart */
	if ((scope && !ref && !search) || ((full || budget) && !ref))
	{
		fputs("dch: bad usage: --scope, --full and --budget-ms come with "
		      "--ref\n", stderr);
		return 2;
	}
	if (nogh && !ref)
	{
		fputs("dch: bad usage: --no-github comes with --ref\n", stderr);
		return 2;
	}
	if (ref && clear)
	{
		fputs("dch: bad usage: --ref and --clear\n", stderr);
		return 2;
	}
	/* --since (#516): a recap of its own, --json only */
	if (since && (ref || search || chapter || clear || follow || tasks ||
	              memory || questions || schedules || scope || full ||
	              budget))
	{
		fputs("dch: bad usage: --since takes --json only\n", stderr);
		return 2;
	}
	if (search && (ref || chapter || clear || follow))
	{
		fprintf(stderr, "dch: bad usage: --search and %s\n",
		        ref ? "--ref" : chapter ? "--chapter" : clear ? "--clear"
		        : "--follow");
		return 2;
	}
	/* --follow carries --tasks and --memory, either or both (#446) */
	if (tasks && (ref || search || chapter || clear))
	{
		fprintf(stderr, "dch: bad usage: --tasks and %s\n",
		        ref ? "--ref" : search ? "--search" : chapter ? "--chapter"
		        : "--clear");
		return 2;
	}
	if (memory && (ref || chapter || clear || search || (tasks && !follow)))
	{
		fprintf(stderr, "dch: bad usage: --memory and %s\n",
		        ref ? "--ref" : chapter ? "--chapter" : clear ? "--clear"
		        : search ? "--search" : "--tasks");
		return 2;
	}
	/* --questions (#652): one-shot only; --follow carries no questions
	** block (shortcut: a client polls; upgrade with a block [2] in xr_follow
	** when one needs the stream) */
	/* --schedules (#685): one-shot, or --follow's block [2] beside --tasks
	** and --memory (#686: a dch before it refuses --follow, the probe) */
	if (schedules && (ref || search || chapter || clear ||
	                  (!follow && (tasks || memory))))
	{
		fprintf(stderr, "dch: bad usage: --schedules and %s\n",
		        ref ? "--ref" : search ? "--search" : chapter ? "--chapter"
		        : clear ? "--clear" : tasks ? "--tasks" : "--memory");
		return 2;
	}
	if (questions && (ref || search || chapter || clear || tasks || memory ||
	                  follow || schedules))
	{
		fprintf(stderr, "dch: bad usage: --questions and %s\n",
		        ref ? "--ref" : search ? "--search" : chapter ? "--chapter"
		        : clear ? "--clear" : tasks ? "--tasks" : memory ? "--memory"
		        : schedules ? "--schedules"
		        : "--follow (it carries --tasks, --memory and --schedules "
		          "only)");
		return 2;
	}
	/* --prompts and --refs (#767): one-shot light reads, one at a time;
	** --limit theirs */
	if ((prompts || refs) && (prompts + refs > 1 || ref || search ||
	                          chapter || clear || follow || tasks || memory ||
	                          questions || schedules || since || qid))
	{
		fprintf(stderr, "dch: bad usage: %s and %s\n",
		        prompts ? "--prompts" : "--refs",
		        prompts && refs ? "--refs" : ref ? "--ref"
		        : search ? "--search"
		        : chapter ? "--chapter" : clear ? "--clear"
		        : follow ? "--follow" : tasks ? "--tasks"
		        : memory ? "--memory" : questions ? "--questions"
		        : schedules ? "--schedules" : since ? "--since"
		        : "--answer");
		return 2;
	}
	if (limit && !prompts && !refs)
	{
		fputs("dch: bad usage: --limit comes with --prompts or --refs\n",
		      stderr);
		return 2;
	}
	if (limit)
	{
		char *end;
		long lv;

		errno = 0;
		lv = strtol(limit, &end, 10);
		if (errno || end == limit || *end ||
		    !isdigit((unsigned char)limit[0]) || lv < 1 || lv > XR_LIGHT_MAX)
		{
			fprintf(stderr, "dch: bad usage: --limit takes 1 to %d\n",
			        XR_LIGHT_MAX);
			return 2;
		}
		xr_light_lim = (size_t)lv;
	}
	xr_light = prompts ? 1 : refs ? 2 : 0;
	/* --notify (#693): --answer's, a plain session name */
	if (notify && !qid)
	{
		fputs("dch: bad usage: --notify comes with --answer\n", stderr);
		return 2;
	}
	if (notify && !xray_notify_ok(notify))
	{
		fputs("dch: " XRAY_NOTIFY_BAD "\n", stderr);
		return 2;
	}
	xr_ans_notify = notify;
	/* --answer (#692): one write, --json only */
	if (qid && (follow || tasks || memory || questions || schedules || ref ||
	            search || chapter || clear || since || scope || full ||
	            budget || nogh))
	{
		fprintf(stderr, "dch: bad usage: --answer and %s\n",
		        follow ? "--follow" : tasks ? "--tasks" : memory ? "--memory"
		        : questions ? "--questions" : schedules ? "--schedules"
		        : ref ? "--ref" : search ? "--search" : chapter ? "--chapter"
		        : clear ? "--clear" : since ? "--since" : scope ? "--scope"
		        : full ? "--full" : budget ? "--budget-ms" : "--no-github");
		return 2;
	}
	if (follow && (ref || clear))
	{
		fprintf(stderr, "dch: bad usage: --follow and %s\n",
		        ref ? "--ref" : "--clear");
		return 2;
	}
	if (chapter && (ref || clear || follow))
	{
		fprintf(stderr, "dch: bad usage: --chapter and %s\n",
		        ref ? "--ref" : clear ? "--clear" : "--follow");
		return 2;
	}
	/* #852: no session, this host's sessions, each ask naming its own */
	if (requests && !n)
	{
		if (!json || argc != 2 || xr_pf.on)
		{
			fputs("dch: bad usage: --requests takes host:name and --json, "
			      "or --json alone\n", stderr);
			return 2;
		}
		return xr_requests_local();
	}
	if (!n || !name_ok(n))
	{
		fputs("dch: bad session\n", stderr);
		return 2;
	}
	if (requests)
	{
		/* #158, spec 4.3: each request's flags come on stdin; a local
		** session takes one dch --xray per request (K4.1) */
		if (!json || ref || chapter || clear || follow || scope || full ||
		    budget || search || tasks || memory || since ||
		    nogh || questions || schedules || qid || prompts || refs ||
		    limit)
		{
			fputs("dch: bad usage: --requests takes host:name and --json, "
			      "nothing else\n", stderr);
			return 2;
		}
		if (!name_routes_remote(n))
		{
			fputs("dch: bad usage: --requests takes a remote host:name\n",
			      stderr);
			return 2;
		}
		return dch_remote_requests(argv[ni]);
	}
	/* "-": the text on stdin, never in dch's ps line (LOW-XN1; dch serve's
	** ctl child does the same). A terminal's "-" or a remote-routed
	** host:name's stays 3.1's error; a bad read, more than 256 bytes or no
	** end of input within 5 s is "" (so "bad search"/"bad ref"). The gate
	** is the query's own routing (LOW-SI3). A user who pipes into dch chose
	** to be read. DCH_XRAY_STDIN_MS=<ms> lowers the 5 s (tests only). */
	{
		static char tb[257];
		const char **v = search && !strcmp(search, "-") ? &search
		                 : ref && !strcmp(ref, "-") ? &ref : NULL;
		int ms = (e = getenv("DCH_XRAY_STDIN_MS")) && atoi(e) > 0 &&
		         atoi(e) < 5000 ? atoi(e) : 5000;

		unsetenv("DCH_XRAY_STDIN");
		unsetenv("DCH_XRAY_STDIN_MS");
		/* --answer (#692): the operator's, from a UI; a speed bump for an
		** agent's shell (env -u gets past it), not a wall. Its text is
		** read here for a host:name too, and sent in the request. */
		if (qid && !json)
		{
			fputs("dch: bad usage: --json is required (the --xray view "
			      "takes no flag)\n", stderr);
			return 2;
		}
		if (qid && getenv("DCH_SESSION"))
		{
			fputs("dch: --answer is the operator's: not from inside a "
			      "session\n", stderr);
			return 2;
		}
		if (qid && !xray_qid_ok(qid))
		{
			fputs("dch: " XRAY_QID_BAD "\n", stderr);
			return 2;
		}
		if (qid)
		{
			static char ab[4096 + 1];
			size_t l;

			if (isatty(STDIN_FILENO) ||
			    !ctl_text_readn(STDIN_FILENO, ab, sizeof ab - 1, ms))
				ab[0] = '\0';
			/* one trailing "\n" (echo's, a heredoc's) */
			if ((l = strlen(ab)) && ab[l - 1] == '\n')
				ab[--l] = '\0';
			if (!xray_answer_ok(ab))
			{
				fputs("dch: " XRAY_ANSWER_BAD "\n", stderr);
				return 2;
			}
			xr_ans_qid = qid;
			xr_ans_text = argv[qi] = ab;	/* the request's text */
		}
		if (v && !isatty(STDIN_FILENO) && !name_routes_remote(n) &&
		    !(*v = ctl_text_read(STDIN_FILENO, tb, ms)))
			*v = "";
		else if (v && *v == tb)
		{
			/* one trailing "\n" or "\r\n" (echo's): no valid text has one */
			size_t l = strlen(tb);

			if (l && tb[l - 1] == '\n')
			{
				tb[--l] = '\0';
				if (l && tb[l - 1] == '\r')
					tb[l - 1] = '\0';
			}
		}
	}
	/* the value rules (3.1), in the table's order */
	if (ref && !xr_ref_ok(ref))
	{
		fputs("dch: bad ref\n", stderr);
		return 2;
	}
	if (ref && !xr_ref_parse(ref, NULL, &sp))
	{
		fputs("dch: not a ref\n", stderr);
		return 2;
	}
	if (chapter && !xray_anchor_ok(chapter))
	{
		fputs("dch: bad anchor\n", stderr);
		return 2;
	}
	if (scope && !xray_scope_ok(scope))
	{
		fputs("dch: bad scope\n", stderr);
		return 2;
	}
	if (search && !xray_search_ok(search))
	{
		fputs("dch: bad search: 2 to 200 bytes, no control character\n",
		      stderr);
		return 2;
	}
	q.since = -1;
	if (since && (q.since = xray_since(since, (long long)time(NULL))) < 0)
	{
		fputs("dch: " XRAY_SINCE_BAD "\n", stderr);
		return 2;
	}
	if (nogh)	/* this call only: the config is never written (#518) */
		xr_res_github = 0;
	q.text = search ? search : ref;
	q.search = search != NULL;
	q.full = full;
	q.budget = 300;
	if (budget && (q.budget = xray_budget(budget)) < 0)
	{
		fputs("dch: bad budget\n", stderr);
		return 2;
	}
	if (json && name_routes_remote(n))
	{
		/* `--xray <name>` first, the rest as typed (4.1); the host
		** checks it all again (4.4) */
		char **av = calloc((size_t)argc + 2, sizeof *av);
		int ac = 2;

		if (!av)
			return 3;
		av[0] = "--xray";
		av[1] = argv[ni];
		for (k = 0; k < argc; k++)
			if (k != ni)
				av[ac++] = argv[k];
		rc = dch_remote_ctl(NULL, ac, av, NULL);
		free(av);
		return rc;
	}
	/* 3.4: project unless asked; a remote caller too (XR4) */
	q.scope = !scope ? !search
	          : !strcmp(scope, "project") ? 1 : !strcmp(scope, "all") ? 2 : 0;
	/* #498: --search's text answer, here only (a host:name's stays --json) */
	q.txt = search && !json && !name_routes_remote(n);
	/* the view (#175): `--xray <n>` alone */
	if (!json && (ref || chapter || clear || follow || (search && !q.txt) ||
	              tasks || memory || questions || schedules || since ||
	              prompts || refs || xr_pf.on))
	{
		fputs("dch: bad usage: --json is required (the --xray view takes "
		      "no flag)\n", stderr);
		return 2;
	}
	/* a host:name's view too (#188): its queries run on the host; its o
	** (#194) attaches to the session as `dch -a` does */
	if (!json && !q.txt)
	{
		/* routed once, as it opens: the view, its queries and its o
		** stay on that session when a same-named one comes (#210) */
		int route = name_routes_remote(n) ? 1 : -1;

		xv_route = route;
		rc = xray_view(argv[ni]);
		xv_route = 0;
		if (rc != 0 || !xv_go[0])
			return rc;
		attach_route = route;
		snprintf(session_name, sizeof session_name, "%s", xv_go);
		attach_only = remote_ok = attach_drop_o = 1;	/* #331 */
		return attach_with_switch(dch_exe, 1, 1, NULL, 0, 0);
	}
	/* SIGPIPE ignored: a failed socket write to the master exits 1 with
	** write_fail_line; stdout writes are checked apart (EPIPE is a
	** cancel, 3.4: exit 0, no done) */
	signal(SIGPIPE, SIG_IGN);
	write_fail_line = "dch: no such session\n";
	nr = -1;	/* loaded by xr_resolve when it needs it */
	rc = xr_resolve(n, &r, &nr, clear, &t);
	xr_pf_at(&xr_pf.res);
	live = rc == 0;
	if (rc == 0)
		rc = clear ? xr_clear(&t) : follow ? xr_follow(&t, tasks, memory, schedules)
		     : chapter ? xr_chapter(&t, chapter)
		     : tasks ? xr_tasks_q(&t)
		     : questions ? xr_list_q(&t, XCMD_QUESTION, 0)
		     : schedules ? xr_list_q(&t, XCMD_TASK, 1)
		     : qid ? xr_list_q(&t, XCMD_ANSWER, 0)
		     : memory ? xr_memory(&t)
		     : xr_json(&t, ref || search || since ? &q : NULL, 0);
	/* #894: a one-shot's whole run, into a live session's ring */
	if (!follow)
		pl_end(xr_pf_main, live && t.kind == XR_LIVE ? t.sock : pl_dir(),
		       clear ? "xray_clear" : chapter ? "xray_chapter"
		       : tasks ? "xray_tasks" : questions ? "xray_questions"
		       : schedules ? "xray_schedules" : qid ? "xray_answer"
		       : memory ? "xray_memory"
		       : ref || search || since ? "xray_query" : "xray",
		       (long long)xr_rd_bytes);
	/* --perf (#853): a one-shot's line after its answer; the follow's
	** came after its first round */
	if (rc == 0 && !follow)
	{
		if (tasks || memory || schedules)
			xr_pf_at(&xr_pf.blk[tasks ? 0 : memory ? 1 : 2]);
		else if (!(questions || qid || clear || chapter || ref || search ||
		           since || prompts || refs))
			xr_pf_at(&xr_pf.snap);
		xr_pf_print();
	}
	/* #766: the master's pass counts its schedules in the same run; their
	** lines go nowhere, the exit stays --questions' */
	if (questions && live && t.kind == XR_LIVE && getenv("DCH_LIST_PASS") &&
	    freopen("/dev/null", "w", stdout))
	{
		xr_sc_pass = 1;
		(void)xr_list_q(&t, XCMD_TASK, 1);
		/* #773: no corpus or a failed read: the old count goes, missing
		** is unknown */
		if (!xr_sc_kept && xr_qs_sock)
		{
			char p[1100];

			if (snprintf(p, sizeof p, "%s.schedules", xr_qs_sock) <
			    (int)sizeof p)
				unlink(p);
		}
	}
	hrec_free(r, nr);
	return rc;
}

/* ---- main ----------------------------------------------------------- */

/* "program_status": null, or what the program reported over OSC 7501 (#938),
** from ls_prep's MSG_CMD: ls_row runs right after it, in the same process. */
static void
ls_put_status(void)
{
	char *f[PS_NF];

	fputs(",\"program_status\":", stdout);
	if (ps_fields(f) < PS_LIVE)
	{
		fputs("null", stdout);
		return;
	}
	fputs("{\"state\":", stdout);
	put_json_str(f[PS_STATE]);
	fputs(",\"kind\":", stdout);
	if (*f[PS_KIND])
		put_json_str(f[PS_KIND]);
	else
		fputs("null", stdout);
	fputs(",\"app\":", stdout);
	if (*f[PS_APP])
		put_json_str(f[PS_APP]);
	else
		fputs("null", stdout);
	fputs(",\"msg\":", stdout);
	if (*f[PS_MSG])
		put_json_str(f[PS_MSG]);
	else
		fputs("null", stdout);
	fputs(",\"progress\":", stdout);
	if (atoi(f[PS_PROGRESS]) >= 0)
		printf("%d", atoi(f[PS_PROGRESS]));
	else
		fputs("null", stdout);
	printf(",\"since\":%lld,\"children\":%d}", atoll(f[PS_SINCE]),
	       atoi(f[PS_CHILDREN]));
}

/* Row k's inputs (#892), read in the child that builds it: its master's
** pid, pty size and clients (#099) by one MSG_CMD, rows/cols/clients or -1;
** the Claude under its child (the root --stop joins from), procStart
** verified (#079), from its tree's sessions dirs, ours as lsr holds it;
** the shallowest Codex from claude_dirs' walk. */
static void
ls_prep(const struct slist *sl, int k, const struct crec_rows *cr,
        long (*sz)[4], long *cxs)
{
	struct crec_rows one = { cr->v + k, 1 };
	struct cmd_info ci;
	struct stat st;
	char d[16][1100], sp[1100];
	int nd, i, j;

	ps_got.len = 0;
	if (!cr->v)
		return;
	cr->v[k].verify = 1;
	if (sz)
		sz[k][0] = -1;
	session_sock_path(sl->v[k], sp, sizeof sp);
	if (cmd_query_f(sp, &ci, DCH_CMD_F_STAT | DCH_CMD_F_PASSIVE |
	                DCH_CMD_F_STATUS) != 0)
		return;
	ps_take(&ci);
	if (sz && ci.stat)
	{
		sz[k][0] = ci.rows;
		sz[k][1] = ci.cols;
		sz[k][2] = ci.clients;
		sz[k][3] = ci.passive;
	}
	if (ci.pid > 0 && strcmp(ci.state, "held") != 0)
	{
		cr->v[k].root = ci.pid;
		nd = claude_dirs(ci.pid, d, 0, 16, cxs ? &cxs[k] : NULL);
		for (i = 0; i < nd; i++)
			if (lsr_st.st_ino && stat(d[i], &st) == 0 &&
			    st.st_dev == lsr_st.st_dev && st.st_ino == lsr_st.st_ino)
				for (j = 0; j < nlsr; j++)
					crec_rows_join(&one, &lsr[j].c, lsr[j].body,
					               lsr[j].len);
			else
				(void)visit_records_in(d[i], NULL, crec_visit_rows, &one);
	}
	cmd_info_free(&ci);
}

/* One --ls-json row (k: a comma before all but the first) to stdout. */
static void
ls_row(const struct slist *sl, int k, const struct crec_rows *cr,
       long (*sz)[4], const long *cxs, int hfd, const struct pkgrps *gs)
{
	scr_keep = 1;	/* one screen fetch for the row */
	printf("%s{\"name\":", k ? "," : "");
	put_json_str(sl->v[k]);
	fputs(",\"alias\":", stdout);
	put_json_str(sl->alias[k] ? sl->alias[k] : "");
	fputs(",\"harness\":", stdout);
	put_json_str(sl->harness[k] ? sl->harness[k] : "");
	{
		/* #823: the folder its Claude was given */
		char mp[1300], md[PATH_MAX], cb[256];
		int mfd = snprintf(mp, sizeof mp, "%s/%s.sock.memdir",
		                   sock_dirf(), canon_name(sl->v[k], cb,
		                   sizeof cb)) < (int)sizeof mp
		          ? open(mp, O_RDONLY | O_NOFOLLOW | O_CLOEXEC)
		          : -1;
		ssize_t ml = mfd < 0 ? -1 : read(mfd, md, sizeof md - 1);

		if (mfd >= 0)
			close(mfd);
		if (ml > 0)
		{
			md[ml] = '\0';
			fputs(",\"memory_dir\":", stdout);
			put_json_str(md);
		}
	}
	/* version is "" when the master predates the sidecar —
	** i.e. definitely older than us, which is exactly what
	** a caller deciding whether to --restart needs. */
	long mep;
	const char *meta = session_meta(sl->v[k], &mep);
	/* Exactly one Claude (others below it count as it,
	** #253), or no answer: a wrong transcript is worse
	** than none. */
	const struct crec *c = cr->v && cr->v[k].n == 1 &&
	                       uuid_shaped(cr->v[k].best.sid)
	                       ? &cr->v[k].best : NULL;
	char tp[2000];
	int tp_ok = c && claude_transcript(c, tp, sizeof tp) == 0;
	/* #927: a block's screen is not read */
	struct dch_block bl;
	int isbl = session_block(sl->v[k], &bl);
	/* the screen pass first: subagents' "row" reads it */
	int nagt = isbl ? 0 : detect_agents(sl->v[k]), live;
	/* "agents" (#768): the live subagents below it, so
	** "shells" and "subagents" go to a buffer first; the
	** screen count without a transcript */
	char *sj = NULL;
	size_t sjl = 0;
	FILE *so = stdout, *mf = c ? open_memstream(&sj, &sjl)
	                           : NULL;

	ls_viewing[0] = '\0';	/* #796: Claude rows alone */

	/* shortcut: stdout assigned (glibc, macOS; not musl,
	** whose stdout is const), upgrade by passing a FILE *
	** through put_shells/put_subagents for such a target */
	if (mf)
	{
		stdout = mf;
		live = ls_subs(c, tp_ok ? tp : NULL);
		stdout = so;
		if (fclose(mf) != 0)
			free(sj), sj = NULL;	/* printed below */
		else if (tp_ok && !isbl)
			nagt = live;
	}
	/* "state" from the session's Claude, if it is the
	** agent (not a Codex nearer the program): its
	** foreground record, else its screen (#806) */
	const char *ssrc, *swhy, *sst;
	long scx = cxs ? cxs[k] : 0;
	int scl = cr->v && cr->v[k].root > 0 ? cr->v[k].n : 0;
	int sfg = 0;	/* a Claude in front (#813) */

	if (codex_wins(scx > 0 && cr->v ? proc_depth(scx, cr->v[k].root)
	                       : -1, scl, cr->v ? cr->v[k].best.depth
	                                        : 0))
		scl = 0;	/* the Codex: its rollout (#807) */
	else
	{
		scx = 0;
		/* state_agent's rule: none in front, the shell's
		** program (#809); no record or several, its screen */
		sfg = cr->v && cr->v[k].root > 0 &&
		      claude_any_fg(cr->v[k].root, scl > 0 ?
		                    cr->v[k].best.pid : 0) != 0;
	}
	if (isbl)
		sst = block_state(sl->v[k]), ssrc = "report", swhy = NULL;
	else
		sst = session_state_at(sl->v[k], sfg,
		                       sfg && scl == 1 &&
		                       proc_fg(cr->v[k].root,
		                               cr->v[k].best.pid)
		                       == 1 ? &cr->v[k].best : NULL,
		                       scx, &ssrc, &swhy);
	scr_keep = 0;
	free(scr_kraw);
	scr_kraw = NULL;
	printf(",\"activity_epoch\":%ld,\"state\":\"%s\""
	       ",\"state_source\":\"%s\",\"state_reason\":",
	       activity_epoch(sl->v[k]), sst, ssrc);
	if (swhy)
		put_json_str(swhy);
	else
		fputs("null", stdout);
	{
		/* #919: "relaunching" until a relaunched or revived agent draws,
		** "never_drew" once its restart gave up or is gone (state blocked) */
		char rsp[1100];
		long long at;
		int rl;

		session_sock_path(sl->v[k], rsp, sizeof rsp);
		rl = isbl ? RL_NONE : relaunch_read(rsp, NULL, 0, &at);
		if (rl != RL_NONE)
			printf(",\"relaunch\":\"%s\"", rl_word[rl]);
		else
			fputs(",\"relaunch\":null", stdout);
	}
	/* #920: a startup prompt dch knows; state_reason its question, if any */
	if (scr_ask_kind && !strcmp(ssrc, "screen"))
		printf(",\"prompt\":\"%s\"", ask_kind[scr_ask_kind]);
	printf(",\"version\":\"%s\",\"agents\":%d"
	       ",\"meta\":%s,\"meta_epoch\":%ld",
	       version_or_empty(sl->v[k]),
	       nagt, meta ? meta : "null", mep);
	if (*ls_viewing)	/* #796 */
	{
		fputs(",\"viewing\":", stdout);
		put_json_str(ls_viewing);
	}
	long qn = session_count(sl->v[k], ".questions");

	if (qn >= 0)	/* left out: no questions_command (#755) */
		printf(",\"questions\":%ld", qn);
	if ((qn = session_count(sl->v[k], ".schedules")) >= 0)
		printf(",\"schedules\":%ld", qn);	/* #766 */
	const char *aa = session_allowed(sl->v[k], &mep);
	fputs(",\"auto_allowed\":", stdout);
	if (aa)
	{
		printf("{\"at\":%ld,\"title\":", mep);
		put_json_str(aa);
		putchar('}');
	}
	else
		fputs("null", stdout);
	fputs(",\"claude_session_id\":", stdout);
	if (c)
		put_json_str(c->sid);
	else
		fputs("null", stdout);
	fputs(",\"transcript_path\":", stdout);
	if (tp_ok)
		put_json_str(tp);
	else
		fputs("null", stdout);
	/* left out with no Claude, or when it cannot be read */
	int fg = c ? proc_fg(cr->v[k].root, c->pid) : -1;

	if (fg >= 0)
		printf(",\"claude_foreground\":%s",
		       fg ? "true" : "false");
	if (sj)
		fputs(sj, stdout);
	else if (c)	/* no buffer: printed in place */
		(void)ls_subs(c, tp_ok ? tp : NULL);
	free(sj);
	/* omitted, not 0, when the master can't answer */
	if (sz && sz[k][0] >= 0)
		printf(",\"cols\":%ld,\"rows\":%ld,\"clients\":%ld,"
		       "\"passive_clients\":%ld",
		       sz[k][1], sz[k][0], sz[k][2], sz[k][3]);
	/* "agent": any live Claude (kind, not id: two, or a
	** non-UUID sid, still say claude) or Codex under the
	** child; both nested, the shallowest (nearest the
	** session's program) wins */
	long cx = cxs ? cxs[k] : 0;
	int cxd = cx > 0 && cr->v ? proc_depth(cx, cr->v[k].root) : -1;
	const char *ag = cr->v && cr->v[k].n > 0 ? "claude" : NULL;

	if (codex_wins(cxd, ag ? cr->v[k].n : 0,
	               ag ? cr->v[k].best.depth : 0))
		ag = "codex";
	/* the effective group (the picker's tab), and the one
	** --group-set stored, even when no config group has it;
	** before agent, so agent and cwd stay last (#714) */
	char man[64];
	int g = pk_group_of(gs, sl->v[k], sl->alias[k], sl->harness[k],
	                    man, sizeof man);

	fputs(",\"group\":", stdout);
	if (g < gs->n)
		put_json_str(gs->g[g].name);
	else
		fputs("null", stdout);
	fputs(",\"group_manual\":", stdout);
	if (man[0])
		put_json_str(man);
	else
		fputs("null", stdout);
	printf(",\"block\":%s", isbl ? dch_block_json(&bl) : "null");
	ls_put_status();
	printf(",\"agent\":%s%s%s", ag ? "\"" : "", ag ? ag : "null",
	       ag ? "\"" : "");
	/* after the others, so every key before keeps its place;
	** null with no record (DCH_NO_HISTORY) or an ended one */
	struct hrec h = {0};
	char hf[300];

	fputs(",\"cwd\":", stdout);
	if (snprintf(hf, sizeof hf, "%s.json", canon_name(sl->v[k],
	             tp, sizeof tp)) < (int)sizeof hf &&
	    hrec_load(hfd, hf, &h) == 0 && !h.end[0] && h.cwd[0])
		put_json_str(h.cwd);
	else
		fputs("null", stdout);
	free(h.body);
	free(h.argv);
	free(h.launch);
	putchar('}');
}

/* #892: the rows built by up to LS_W forked children at once, each taking
** the next row from a shared counter, so a slow row does not hold the
** others; a child sends each row as its index and text up to a NUL (JSON
** output has none), then the .subdirs dirs it used (sd_send), then index
** -1. The parent prints them in order and builds any row a child did not
** send itself. shell_owner's subagent budget stays one for all (shared). */
enum { LS_W = 8 };
struct ls_share { size_t sub_read; int next; };

static void
sd_send(void)
{
	int i, j;

	for (i = 0; i < sdn; i++)
		if (sdv[i].used && !sd_odd(&sdv[i]))
		{
			struct sdir *d = &sdv[i];

			printf("%d %lld %lld %lld %lld %lld %lld %d %d %s\n", d->rs,
			       d->key[0], d->key[1], d->key[2], d->key[3], d->key[4],
			       d->key[5], d->keep, d->rs ? d->n : 0, d->path);
			for (j = 0; d->rs && j < d->n; j++)
				sd_fput(stdout, &d->f[j]);
		}
}

/* a child's sd_send lines in [s, e): each dir marked used, a rescanned one
** taken as sd_scan takes it; 0, or -1 on a malformed line */
static int
sd_merge(char *s, char *e)
{
	while (s < e)
	{
		struct sdir n = { 0 }, *nv;
		char *q = s, *nl = memchr(s, '\n', (size_t)(e - s));
		int rs, i, k;

		rs = (int)strtol(q, &q, 10);
		for (k = 0; k < 6; k++)
			n.key[k] = strtoll(q, &q, 10);
		n.keep = (int)strtol(q, &q, 10);
		n.n = (int)strtol(q, &q, 10);
		if (!nl || *q++ != ' ' || q >= nl || n.n < 0 || n.n > SD_NAMES)
			return -1;
		*nl = '\0';
		for (i = 0; i < sdn && strcmp(sdv[i].path, q); i++)
			;
		s = nl + 1;
		if (!rs)
		{
			if (i < sdn)
				sdv[i].used = 1;
			continue;
		}
		if (!(n.path = strdup(q)) ||
		    !(n.f = calloc((size_t)n.n + 1, sizeof *n.f)))
		{
			free(n.path);
			return -1;
		}
		for (k = 0; k < n.n; k++, s = nl + 1)
			if (!(nl = memchr(s, '\n', (size_t)(e - s))) ||
			    sd_fget(s, nl, &n.f[k]))
			{
				free(n.path), free(n.f);
				return -1;
			}
		n.used = 1;
		if (i < sdn)
			n.ld = sdv[i].ld ? 2 : 0,
			free(sdv[i].path), free(sdv[i].f), sdv[i] = n;
		else if ((nv = realloc(sdv, (size_t)(sdn + 1) * sizeof *sdv)))
			(sdv = nv)[sdn++] = n;
		else
			free(n.path), free(n.f);
	}
	return 0;
}

/* one row, its build timed into its session's ring (#894) */
static void
ls_row1(const struct slist *sl, int k, const struct crec_rows *cr,
        long (*sz)[4], long *cxs, int hfd, const struct pkgrps *gs)
{
	long long t0 = pl_now();
	char sp[1100];

	ls_prep(sl, k, cr, sz, cxs);
	ls_row(sl, k, cr, sz, cxs, hfd, gs);
	if (pl_slow(t0))
	{
		session_sock_path(sl->v[k], sp, sizeof sp);
		pl_end(t0, sp, "ls_row", 0);
	}
}

static void
ls_rows(const struct slist *sl, const struct crec_rows *cr, long (*sz)[4],
        long *cxs, int hfd, const struct pkgrps *gs)
{
	struct ls_share *sh;
	char **row = sl->n > 0 ? calloc((size_t)sl->n, sizeof *row) : NULL;
	char *b[LS_W] = { NULL };
	size_t bl[LS_W] = { 0 }, cap, *sr0 = sub_readp;
	pid_t pid[LS_W];
	int fd[LS_W], nw, w, k, p[2];
	long nc = sysconf(_SC_NPROCESSORS_ONLN);

	nw = sl->n < LS_W ? sl->n : LS_W;
	if (nc > 0 && nw > nc)
		nw = (int)nc;
	sh = row && nw > 1 ? mmap(NULL, sizeof *sh, PROT_READ | PROT_WRITE,
	                          MAP_SHARED | MAP_ANON, -1, 0) : MAP_FAILED;
	if (sh == MAP_FAILED)
		nw = 0;
	else
	{
		sh->sub_read = *sub_readp;
		sh->next = 0;
		sub_readp = &sh->sub_read;
		if (!sd_state)
			sd_load();	/* before the fork: every child starts from it */
		if (!shc_state)
			shc_load();
		fflush(stdout);
	}
	for (w = 0; w < nw; w++)
	{
		fd[w] = -1;
		if (pipe(p) != 0)
			break;
		if ((pid[w] = fork()) == 0)
		{
			close(p[0]);
			for (k = 0; k < w; k++)
				close(fd[k]);
			if (dup2(p[1], 1) < 0)
				_exit(1);
			close(p[1]);
			while ((k = __atomic_fetch_add(&sh->next, 1, __ATOMIC_RELAXED))
			       < sl->n)
			{
				fwrite(&k, sizeof k, 1, stdout);
				ls_row1(sl, k, cr, sz, cxs, hfd, gs);
				putchar('\0');
			}
			k = -1;
			fwrite(&k, sizeof k, 1, stdout);
			sd_send();
			_exit(fflush(stdout) != 0);
		}
		close(p[1]);
		if (pid[w] < 0)
		{
			close(p[0]);
			break;
		}
		fd[w] = p[0];
	}
	nw = w;
	/* drained in turn: a child waits on its full pipe, never deadlocks */
	for (w = 0; w < nw; w++)
	{
		ssize_t r;
		char *s, *e, *nb;

		for (cap = 0; ; bl[w] += (size_t)r)
		{
			if (bl[w] + 65536 > cap)
			{
				if (!(nb = realloc(b[w], cap * 2 + 65536)))
					break;
				b[w] = nb, cap = cap * 2 + 65536;
			}
			if ((r = read(fd[w], b[w] + bl[w], 65536)) < 0 && errno == EINTR)
				r = 0;
			else if (r <= 0)
				break;
		}
		close(fd[w]);
		while (waitpid(pid[w], NULL, 0) < 0 && errno == EINTR)
			;
		/* rows only while whole; the dirs only after index -1 */
		for (s = b[w], e = s ? s + bl[w] : s; s && e - s >= (int)sizeof k; )
		{
			memcpy(&k, s, sizeof k);
			s += sizeof k;
			if (k < 0)
			{
				(void)sd_merge(s, e);
				break;
			}
			if (k >= sl->n || !(nb = memchr(s, '\0', (size_t)(e - s))))
				break;
			row[k] = s;
			s = nb + 1;
		}
	}
	if (sh != MAP_FAILED)
	{
		*(sub_readp = sr0) = sh->sub_read;
		munmap(sh, sizeof *sh);
	}
	for (k = 0; k < sl->n; k++)
		if (row && row[k])
			fputs(row[k], stdout);
		else
			ls_row1(sl, k, cr, sz, cxs, hfd, gs);
	for (w = 0; w < nw; w++)
		free(b[w]);
	free(row);
}

/* ---- --path-use: which sessions still use a folder (#944) ------------ */
/*
** Read only: no file written (shc_ro; no saved decode, no .subdirs, no
** slow-operation ring), no process started. A thread does the reading, so
** the time limit, a signal (default action) and a closed stdout end the
** verb whatever read or lock it is in; main prints what is known by then.
*/
#define PATH_USE_MS 60000
#define PATH_USE_GRACE 150	/* ms past the limit, of the 500 allowed */

enum { PU_CWD, PU_SHELL, PU_PROCESS, PU_NAMED, PU_LISTED };

struct pu_ent
{
	int f, s, how, live;	/* folder; session: pu_s's index */
	char agent[64];
	long last;		/* PU_NAMED, PU_LISTED: -1 its line has no time */
};

/* A conversation: a Claude's (home its config dir) or a Codex's */
struct pu_conv { char home[1400], id[64]; int codex, need; };

struct pu_sess
{
	char name[600], id[64];
	struct pu_conv *c;
	int nc, live;
	long ended;		/* an ended one's end, 0 none known */
};

/* A transcript; agent: its subagent. In pu.roll: a Codex rollout, agent its
** thread, up the one that started it, base the one it was forked from (""
** none), loose: whose is not known, taken: a session's, doubt: no session's,
** and where it worked is not known */
struct pu_tr
{
	char *path, agent[64], up[64], base[64];
	time_t mt;
	dev_t dev;
	ino_t ino;
	int zst, loose, taken, doubt;
};
struct pu_trs { struct pu_tr *v; int n, cap; };

/* A conversation that worked in folder f (#946): cwd is where, last when; s:
** the session that has it, -1 none */
struct pu_out { int f, codex, s; char id[64], *cwd; long last; };
enum { PU_OUT = 20 };	/* the most said of a folder: the newest */

struct pu_dir		/* a folder asked for */
{
	const char *arg;
	char abs[8][PATH_MAX];	/* its forms but the ~/ ones */
	int nabs;
	long born;		/* -1 unknown, or it is not there */
};

static struct
{
	pthread_mutex_t mu;	/* e, ne, o, no, inc, s: main prints them any time */
	struct pu_ent *e;
	int ne;
	struct pu_out *o;
	int no;
	uint64_t inc;		/* the folders something could not be read for */
	struct pu_sess *s;
	int ns;
	/* the reader's own */
	struct pu_dir *d;
	int nd, done[2];
	uint64_t all;
	struct pu *m;
	struct pu_trs roll;	/* the rollouts of every Codex home met */
	struct pu_trs claude;	/* the main transcripts of every Claude home */
	struct pu_conv *h;	/* the homes: home, codex alone */
	int nh;
	struct pu_seen { char *path; struct stat st; } *l;	/* folders listed */
	int nl;
} pu;

static void
pu_inc(uint64_t f)
{
	pthread_mutex_lock(&pu.mu);
	pu.inc |= f;
	pthread_mutex_unlock(&pu.mu);
}

/* A trace, once per folder, session and how; a transcript's is kept up to
** date, and a "named" one takes the place of the "listed" one, for good */
static void
pu_put(int f, int s, int how, const char *agent, long last)
{
	struct pu_ent *e;
	int i;

	pthread_mutex_lock(&pu.mu);
	for (i = 0; i < pu.ne && (pu.e[i].f != f || pu.e[i].s != s ||
	     (pu.e[i].how != how && (pu.e[i].how < PU_NAMED ||
	     how < PU_NAMED))); i++)
		;
	if (i < pu.ne && (how < PU_NAMED || how > pu.e[i].how))
		goto out;
	if (i == pu.ne)
	{
		if (!(e = realloc(pu.e, (size_t)(i + 1) * sizeof *e)))
		{
			pu.inc |= 1ull << f;
			goto out;
		}
		pu.e = e;
		pu.ne++;
	}
	pu.e[i] = (struct pu_ent){ f, s, how, pu.s[s].live, "", last };
	snprintf(pu.e[i].agent, sizeof pu.e[i].agent, "%s", agent);
out:
	pthread_mutex_unlock(&pu.mu);
}

/* A new row of pu.s, -1 out of memory */
static int
pu_sess_add(const char *name, const char *id, int live, long ended)
{
	struct pu_sess *v;
	int k = -1;

	pthread_mutex_lock(&pu.mu);
	if ((v = realloc(pu.s, (size_t)(pu.ns + 1) * sizeof *v)))
	{
		pu.s = v;
		memset(&v[k = pu.ns++], 0, sizeof *v);
		snprintf(v[k].name, sizeof v[k].name, "%s", name);
		snprintf(v[k].id, sizeof v[k].id, "%s", id);
		v[k].live = live;
		v[k].ended = ended;
	}
	else
		pu.inc = pu.all;
	pthread_mutex_unlock(&pu.mu);
	return k;
}

/* The agent of live session s: its id */
static void
pu_sid(int s, const char *id)
{
	pthread_mutex_lock(&pu.mu);
	snprintf(pu.s[s].id, sizeof pu.s[s].id, "%s", id);
	pthread_mutex_unlock(&pu.mu);
}

/* Session s has the conversation id under home, unless an earlier session
** does (a live one, a newer record: its text is read there). The same id in
** another home is another text. need: one that is not found leaves the answer
** incomplete. */
static void
pu_conv_add(int s, const char *home, const char *id, int codex, int need)
{
	struct pu_conv *c;
	char rp[PATH_MAX];
	int i, k;

	if (realpath(home, rp) && strlen(rp) < sizeof c->home)
		home = rp;
	for (i = 0; i <= s; i++)
		for (k = 0; k < pu.s[i].nc; k++)
			if (!strcmp(pu.s[i].c[k].id, id) &&
			    !strcmp(pu.s[i].c[k].home, home))
			{
				pu.s[i].c[k].need |= need;
				return;
			}
	if (!(c = realloc(pu.s[s].c, (size_t)(pu.s[s].nc + 1) * sizeof *c)))
	{
		pu_inc(pu.all);
		return;
	}
	pu.s[s].c = c;
	c += pu.s[s].nc++;
	snprintf(c->home, sizeof c->home, "%s", home);
	snprintf(c->id, sizeof c->id, "%s", id);
	c->codex = codex;
	c->need = need;
}

/* p as it resolves, one that is not there by its nearest parent that is, into
** r: 1, 0 not known */
static int
pu_real(const char *p, char r[PATH_MAX])
{
	char q[PATH_MAX], b[PATH_MAX], *sl;

	if (realpath(p, r))
		return 1;
	if (snprintf(q, sizeof q, "%s", p) >= (int)sizeof q)
		return 0;
	while ((sl = strrchr(q, '/')) && sl > q)
	{
		*sl = '\0';
		if (realpath(q, b))
			return snprintf(r, PATH_MAX, "%s%s", b[1] ? b : "",
			                p + (sl - q)) < PATH_MAX;
	}
	return 0;
}

/* The folders `path` is or lies in, as given and as it resolves */
static uint64_t
pu_in(const char *path)
{
	char rp[PATH_MAX];
	const char *r = pu_real(path, rp) ? rp : NULL;
	uint64_t got = 0;
	int f, k;

	for (f = 0; f < pu.nd; f++)
		for (k = 0; k < pu.d[f].nabs; k++)
			if (pu_inside(path, pu.d[f].abs[k]) ||
			    (r && pu_inside(r, pu.d[f].abs[k])))
				got |= 1ull << f;
	return got;
}

static void
pu_put_in(const char *path, int s, int how, const char *agent)
{
	uint64_t got = pu_in(path);
	int f;

	for (f = 0; f < pu.nd; f++)
		if (got >> f & 1)
			pu_put(f, s, how, agent, -1);
}

/* A process's current folder into out; -1 none (gone, or not readable: then
** the answer is incomplete) */
static int
pu_cwd(long pid, char *out, size_t sz)
{
	char *x;

	if (proc_cwd(pid, out, sz) == 0 && out[0] == '/')
	{
		/* Linux: a removed one */
		if ((x = strstr(out, " (deleted)")) && !x[10])
			*x = '\0';
		return 0;
	}
	if (ss_alive(pid, proc_started(pid)))
		pu_inc(pu.all);
	return -1;
}

static void pu_home(const char *home, int codex);

/* Every live Claude below root, once per conversation */
struct pu_claudes { long root; struct crec *v; int n; };

static int
pu_claude_visit(const char *path, const char *body, size_t len, void *arg)
{
	struct pu_claudes *a = arg;
	struct crec c, *v;
	int i;

	if (crec_parse(path, body, len, &c) < 0 ||
	    (c.depth = proc_depth(c.pid, a->root)) < 0 ||
	    !crec_started(&c, body, len))
		return 0;
	for (i = 0; i < a->n; i++)
		if (!strcmp(a->v[i].sid, c.sid) && a->v[i].pid == c.pid)
			return 0;
	if (!(v = realloc(a->v, (size_t)(a->n + 1) * sizeof *v)))
	{
		pu_inc(pu.all);
		return 0;
	}
	a->v = v;
	/* the shallowest first: the session's own */
	for (i = a->n++; i && v[i - 1].depth > c.depth; i--)
		v[i] = v[i - 1];
	v[i] = c;
	return 0;
}

/* Claude c's background shells (#481, #725) that run in a folder asked for */
static void
pu_shells(const struct crec *c, int s)
{
	static struct shl sh[64];
	char tp[2000], cw[PATH_MAX], agent[64], adesc[201], desc[201];
	struct sub sv[256];
	int tpok = claude_transcript(c, tp, sizeof tp) == 0, nsv = -1, i,
	    n = claude_shells(c->pid, c->sid, tpok ? tp : NULL, sh, 1);
	time_t tmin = 0;

	if (n == 64)
		pu_inc(pu.all);
	for (i = 0; i < n; i++)
		if (!sh[i].mon)
			tmin = sh[i].t;
	for (i = 0; i < n; i++)
	{
		if (pu_cwd(sh[i].pid, cw, sizeof cw) < 0 || !pu_in(cw))
			continue;
		if (sh[i].mon)
			snprintf(agent, sizeof agent, "%s", sh[i].agent);
		/* no owner: a foreground call, a process of the session */
		else if (!tpok || !shell_owner(tp, sh[i].id, sh[i].t, tmin,
		         sv, &nsv, agent, adesc, sizeof adesc, desc, sizeof desc))
			continue;
		pu_put_in(cw, s, PU_SHELL, agent);
	}
}

/* Live session `name`, its record r (NULL none): its folders, processes and
** shells into the answer, its conversations into pu.s. */
static void
pu_live(const char *name, const struct hrec *r)
{
	char sp[1100], d[16][1100], cw[PATH_MAX], cfg[1400];
	long tree[PROC_TREE_MAX], cx = 0;
	struct pu_claudes a = {0};
	struct cmd_info ci;
	struct xr_cx x;
	int rc, s, k, n;

	session_sock_path(name, sp, sizeof sp);
	if ((rc = cmd_query(sp, &ci)) == -4 && errno != EAGAIN)
		return;		/* no master there: a record says what it was */
	if ((s = pu_sess_add(name, "", 1, 0)) < 0)
		return;
	if (r)
		pu_put_in(r->cwd, s, PU_CWD, "");
	if (rc != 0)
		pu_inc(pu.all);	/* it is there and does not say its program */
	else if (ci.pid > 0 && strcmp(ci.state, "held") != 0)
	{
		if (pu_cwd(ci.pid, cw, sizeof cw) == 0)
			pu_put_in(cw, s, PU_CWD, "");
		n = proc_tree(ci.pid, tree, PROC_TREE_MAX);
		if (n == PROC_TREE_MAX)
			pu_inc(pu.all);
		for (k = 0; k < n; k++)
			if (pu_cwd(tree[k], cw, sizeof cw) == 0)
				pu_put_in(cw, s, PU_PROCESS, "");
		a.root = ci.pid;
		n = claude_dirs(ci.pid, d, 0, 16, &cx);
		for (k = 0; k < n; k++)
		{
			(void)visit_records_in(d[k], NULL, pu_claude_visit, &a);
			*strrchr(d[k], '/') = '\0';	/* <home>/sessions */
			pu_home(d[k], 0);
		}
		if (!a.n && claude_proc(ci.pid))
			pu_inc(pu.all);	/* a Claude with no record */
		if (cx > 0 && xr_codex_at(cx, &x) > 0)
		{
			pu_put_in(x.cwd, s, PU_CWD, "");
			pu_conv_add(s, x.home, x.tid, 1, 1);
			pu_sid(s, x.tid);
		}
		else if (cx > 0 && codex_wins(proc_depth(cx, ci.pid), a.n, a.n
		         ? a.v[0].depth : 0))
			pu_inc(pu.all);	/* its thread is not known */
		for (k = a.n; k-- > 0;)
		{
			pu_put_in(a.v[k].cwd, s, PU_CWD, "");
			xr_crec_cfg(&a.v[k], cfg, sizeof cfg);
			if (!cfg[0] || !uuid_shaped(a.v[k].sid))
			{
				pu_inc(pu.all);
				continue;
			}
			pu_conv_add(s, cfg, a.v[k].sid, 0, 1);
			pu_sid(s, a.v[k].sid);
			pu_shells(&a.v[k], s);
		}
	}
	if (rc == 0)
		cmd_info_free(&ci);
	free(a.v);
}

/* The conversation of record r into session s */
static void
pu_rec_conv(const struct hrec *r, int s, int need)
{
	char cfg[1400];
	const char *h = getenv("HOME");

	if (r->sid[0] && r->acfg[0])
		pu_conv_add(s, r->acfg, r->sid, 0, need);
	else if (r->sid[0] && snprintf(cfg, sizeof cfg, "%s/.claude", h ? h : "")
	         < (int)sizeof cfg)
		pu_conv_add(s, cfg, r->sid, 0, need);
	if (r->cx[0])
		pu_conv_add(s, r->cxhome, r->cx, 1, need);
}

/* Could --revive still start record r (revive_spawn's refusals)? live 2: it
** answered as a live session */
static int
pu_revivable(const struct hrec *r)
{
	struct stat st;

	return r->live != 2 && r->name[0] != '-' && !hrec_lossy(r) &&
	       (stat(r->cwd, &st) == 0 ? S_ISDIR(st.st_mode)
	        : errno != ENOENT && errno != ENOTDIR);
}

/* A transcript last written at mt, zst a compressed one, into t: 1, 0 none
** (no memory) */
static int
pu_tr_add(struct pu_trs *t, const char *path, time_t mt, int zst,
          const char *agent, size_t al)
{
	struct pu_tr *v;

	if (t->n == t->cap)
	{
		if (!(v = realloc(t->v, (size_t)(t->cap * 2 + 64) * sizeof *v)))
			goto bad;
		t->v = v;
		t->cap = t->cap * 2 + 64;
	}
	v = &t->v[t->n];
	memset(v, 0, sizeof *v);
	if (!(v->path = strdup(path)))
		goto bad;
	snprintf(v->agent, sizeof v->agent, "%.*s", (int)al, agent);
	v->mt = mt;
	v->zst = zst;
	t->n++;
	return 1;
bad:
	pu_inc(pu.all);
	return 0;
}

/* added: t's last one is the file of st */
static void
pu_tr_at(struct pu_trs *t, const struct stat *st, int added)
{
	if (added)
	{
		t->v[t->n - 1].dev = st->st_dev;
		t->v[t->n - 1].ino = st->st_ino;
	}
}

/* Folder p as it is now; all 0 none */
static void
pu_stat(const char *p, struct stat *st)
{
	if (stat(p, st) < 0 || !S_ISDIR(st->st_mode))
		memset(st, 0, sizeof *st);
}

/* Folder p is listed next: as it was before, for pu_list */
static void
pu_listing(const char *p)
{
	struct pu_seen *l = realloc(pu.l, (size_t)(pu.nl + 1) * sizeof *l);

	if (l)
		pu.l = l;
	if (!l || !(l[pu.nl].path = strdup(p)))
		pu_inc(pu.all);
	else
		pu_stat(p, &l[pu.nl++].st);
}

/* Every file below dir (to `deep` more levels) that ends .jsonl, or for a
** Codex .jsonl.zst, into t */
static void
pu_walk(struct pu_trs *t, const char *dir, int deep, int codex)
{
	char p[PATH_MAX];
	const char *b;
	struct dirent *de;
	struct stat st;
	size_t l;
	DIR *d;

	if (codex)
		pu_listing(dir);
	if (!(d = opendir(dir)))
	{
		if (errno != ENOENT && errno != ENOTDIR)
			pu_inc(pu.all);
		return;
	}
	while ((de = readdir(d)))
	{
		int z;

		if (de->d_name[0] == '.')
			continue;
		l = strlen(b = de->d_name);
		z = codex && l > 10 && !strcmp(b + l - 4, ".zst");
		l -= z ? 4 : 0;
		/* a meta file, thousands of them: no stat */
		if (l > 5 && !strncmp(b + l - 5, ".json", 5))
			continue;
		errno = 0;
		if (snprintf(p, sizeof p, "%s/%s", dir, b) >= (int)sizeof p ||
		    stat(p, &st) < 0)
		{
			if (errno != ENOENT)
				pu_inc(pu.all);
			continue;
		}
		if (S_ISDIR(st.st_mode) && deep)
			pu_walk(t, p, deep - 1, codex);
		if (!S_ISREG(st.st_mode) || l < 7 ||
		    strncmp(b + l - 6, ".jsonl", 6))
			continue;
		l -= 6;
		if (!codex && !strncmp(b, "agent-", 6))
			b += 6, l -= 6;
		pu_tr_at(t, &st, pu_tr_add(t, p, st.st_mtime, z, b, codex ? 0 : l));
	}
	closedir(d);
}

/* Claude conversation c's files: <home>/projects/<any>/<id>.jsonl, each one
** there is, and all below <id>/subagents. How many main ones. */
static int
pu_claude_files(const struct pu_conv *c, struct pu_trs *t)
{
	char p[PATH_MAX + 1500];	/* a too long one fails, is not cut */
	struct dirent *de;
	struct stat st;
	int l, hits = 0;
	DIR *d;

	snprintf(p, sizeof p, "%s/projects", c->home);
	if (!(d = opendir(p)))
	{
		if (errno != ENOENT)
			pu_inc(pu.all);
		return 0;
	}
	while ((de = readdir(d)))
	{
		if (de->d_name[0] == '.' ||
		    (l = snprintf(p, sizeof p, "%s/projects/%s/%s", c->home,
		                  de->d_name, c->id)) + 11 >= (int)sizeof p)
			continue;
		strcpy(p + l, ".jsonl");
		if (stat(p, &st) == 0 && S_ISREG(st.st_mode))
			hits += pu_tr_add(t, p, st.st_mtime, 0, "", 0);
		/* it also says when the project folder cannot be searched */
		strcpy(p + l, "/subagents");
		pu_walk(t, p, 4, 0);
	}
	closedir(d);
	return hits;
}

/* The first bytes of rollout v into b, decoded by way of ib (cap bytes
** each): how many */
static size_t
pu_head(const struct pu_tr *v, char *b, char *ib, size_t cap)
{
	int fd = open(v->path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
	ssize_t r = fd < 0 ? 0 : read(fd, v->zst ? ib : b, cap);
	ZSTD_outBuffer out = { b, cap, 0 };
	ZSTD_inBuffer in = { ib, r > 0 ? (size_t)r : 0, 0 };
	ZSTD_DStream *z;

	if (fd >= 0)
		close(fd);
	if (!v->zst)
		return in.size;
	z = ZSTD_createDStream();
	while (z && in.pos < in.size && out.pos < cap &&
	       !ZSTD_isError(ZSTD_decompressStream(z, &out, &in)))
		;
	ZSTD_freeDStream(z);
	return out.pos;
}

/* The thread id after key ("\"name\":\"") in b[0, e), "" none */
static void
pu_thread(char *b, char *e, const char *key, char out[64])
{
	size_t l = strlen(key);
	const char *x = mem_find(b, e, key, l);

	if (x && e - (x += l) > 36)
		snprintf(out, 64, "%.36s", x);
	if (!uuid_shaped(out))
		out[0] = '\0';
}

/* Rollout v's thread, from its name rollout-<time>-<thread>[_<id>].jsonl, and
** the threads that started it and that it was forked from, from its
** session_meta line. loose: they do not say whose it is, a subagent with no
** parent named or a line not read. */
static void
pu_rollout(struct pu_tr *v, char *b, char *ib, size_t cap)
{
	static const char sm[] = "\"session_meta\"", sub[] = "\"subagent\"";
	const char *n = strrchr(v->path, '/') + 1;
	size_t l = pu_head(v, b, ib, cap);
	char *e = memchr(b, '\n', l);

	if (strlen(n) > 28 + 36)
		snprintf(v->agent, sizeof v->agent, "%.36s", n + 28);
	if (!uuid_shaped(v->agent))
		v->agent[0] = 0;
	else if (e)
	{
		pu_thread(b, e, "\"parent_thread_id\":\"", v->up);
		pu_thread(b, e, "\"forked_from_id\":\"", v->base);
	}
	v->loose = !v->agent[0] || !e ||
	           !mem_find(b, e, sm, sizeof sm - 1) ||
	           (!v->up[0] && mem_find(b, e, sub, sizeof sub - 1));
}

/* Is it known whose rollout v is, by its chain of parents: up to a thread
** that nothing started? Not when one of them has no rollout or a loose one. */
static int
pu_rooted(const struct pu_tr *v)
{
	int k, i;

	for (i = 0; i < 64 && !v->loose; i++)
	{
		if (!v->up[0] || !strcmp(v->up, v->agent))
			return 1;
		for (k = 0; k < pu.roll.n && strcmp(pu.roll.v[k].agent, v->up); k++)
			;
		if (k == pu.roll.n)
			return 0;
		v = &pu.roll.v[k];
	}
	return 0;
}

/* The rollouts of Codex home h into pu.roll */
static void
pu_codex_home(const char *h)
{
	enum { HEAD = 256 << 10 };
	struct pu_trs *a = &pu.roll;
	char p[PATH_MAX + 32], *b = malloc(2 * HEAD);
	int k = a->n;

	snprintf(p, sizeof p, "%s/sessions", h);
	pu_walk(a, p, 3, 1);
	snprintf(p, sizeof p, "%s/archived_sessions", h);
	pu_walk(a, p, 3, 1);
	if (!b)
		pu_inc(pu.all);
	for (; b && k < a->n; k++)
		pu_rollout(&a->v[k], b, b + HEAD, HEAD);
	free(b);
}

/* Codex thread c's rollouts under its home: its own, a reverted one's too,
** those of the threads it started or was forked from, and so on. How many of
** its own. inc: the folders a missing base leaves incomplete. */
static int
pu_codex_files(const struct pu_conv *c, struct pu_trs *t, uint64_t inc)
{
	struct pu_trs *a = &pu.roll;
	char ids[64][64];
	uint64_t base = 1, seen = 0;	/* of ids: no subagent; has a rollout */
	int k, i, j, w, nid = 1, hits = 0;

	snprintf(ids[0], sizeof ids[0], "%s", c->id);
	for (i = 0; i < nid; i++)
		for (k = 0; k < a->n; k++)
		{
			struct pu_tr *v = &a->v[k];

			if ((w = !strcmp(v->agent, ids[i])))
			{
				v->taken = 1;
				seen |= 1ull << i;
				j = pu_tr_add(t, v->path, v->mt, v->zst,
				              base >> i & 1 ? "" : ids[i], 63);
				hits += !i && j;
			}
			/* the thread it was forked from, or one it started */
			if (w ? !v->base[0] : strcmp(v->up, ids[i]) != 0)
				continue;
			for (j = 0; j < nid && strcmp(ids[j], w ? v->base
			     : v->agent); j++)
				;
			if (j == 64)
				pu_inc(pu.all);
			else if (j == nid)
			{
				base |= (uint64_t)w << nid;
				strcpy(ids[nid++], w ? v->base : v->agent);
			}
		}
	if (base & ~seen & ~1ull)
		pu_inc(inc);
	return hits;
}

static int
pu_tr_cmp(const void *a, const void *b)
{
	const struct pu_tr *x = a, *y = b;

	return x->mt < y->mt ? 1 : x->mt > y->mt ? -1 : strcmp(x->path, y->path);
}

/* The folders transcript v is to be read for: at[f] the time of the newest
** line known to name f (not one that only lists it: older text may name it).
** old: skip those made after it was last written (an ended session's; a live
** one may be about to use what it named before it was made). */
static uint64_t
pu_want(const struct pu_tr *v, const long *at, int old)
{
	uint64_t w = 0;
	int f;

	for (f = 0; f < pu.nd; f++)
		if ((long)v->mt >= at[f] && (!old || pu.d[f].born < 0 ||
		    (long)v->mt + 60 >= pu.d[f].born))
			w |= 1ull << f;
	return w;
}

/* Session s's transcripts, newest first: which folders they name or list. The
** newest line of each way wins; one with no timestamp counts as old as its
** file's last write. s pu.ns: the rollouts no session is known for; one that
** holds a folder leaves its answer incomplete. */
static void
pu_read(int s)
{
	struct pu_trs t = {0};
	struct pu_found hit;
	uint64_t want, late = 0;
	long at[2][PU_MAX];	/* of the newest line naming, listing it */
	int k, f, w, fd, rc, n, na = 1, old = s < pu.ns && !pu.s[s].live;
	struct stat st;

	for (f = 0; f < PU_MAX; f++)
		at[0][f] = at[1][f] = -1;
	/* a session that ended before a folder was made cannot name it */
	for (f = 0; s < pu.ns && f < pu.nd; f++)
		if (pu.s[s].ended && pu.d[f].born >= 0 &&
		    pu.s[s].ended + 60 < pu.d[f].born)
			late |= 1ull << f;
	for (k = 0; s == pu.ns && k < pu.roll.n; k++)
		if (pu.roll.v[k].doubt ||
		    (!pu.roll.v[k].taken && !pu_rooted(&pu.roll.v[k])))
			(void)pu_tr_add(&t, pu.roll.v[k].path, pu.roll.v[k].mt,
			                pu.roll.v[k].zst, "", 0);
	for (k = 0; s < pu.ns && k < pu.s[s].nc; k++)
	{
		const struct pu_conv *c = &pu.s[s].c[k];

		n = c->codex ? pu_codex_files(c, &t, pu.all & ~late)
		    : pu_claude_files(c, &t);
		if (!n && c->need)
			pu_inc(pu.all & ~late);
	}
	if (t.n)
		qsort(t.v, (size_t)t.n, sizeof *t.v, pu_tr_cmp);
	for (k = 0; k < t.n; k++)
	{
		struct pu_tr *v = &t.v[k];

		/* the disk brings the next files while this one is searched */
		for (na = na > k ? na : k + 1; na < t.n && na <= k + 8; na++)
			if (pu_want(&t.v[na], at[0], old) &&
			    (fd = open(t.v[na].path, O_RDONLY | O_CLOEXEC |
			               O_NONBLOCK)) >= 0)
			{
				if (fstat(fd, &st) == 0)
					pu_ahead(fd, (uint64_t)st.st_size, t.v[na].zst);
				close(fd);
			}
		want = pu_want(v, at[0], old);
		hit.named = hit.listed = 0;
		rc = 0;
		fd = want ? open(v->path, O_RDONLY | O_CLOEXEC | O_NONBLOCK) : -1;
		if (fd >= 0 && fstat(fd, &st) == 0)
			rc = v->zst ? pu_zst(pu.m, fd, want, &hit)
			     : pu_file(pu.m, fd, (uint64_t)st.st_size, want, &hit);
		else if (want)
			rc = -1;
		if (fd >= 0)
			close(fd);
		/* a compressed one is read forward: a cut one's newest line, too,
		** is not known */
		if (rc < 0)
			pu_inc(v->zst ? want : want & ~hit.named);
		for (w = 0; w < 2; w++)		/* named, listed */
			for (f = 0; f < pu.nd; f++)
			{
				const char *when = (w ? hit.l : hit.n)[f].ts;
				long ts, by;

				if (!((w ? hit.listed : hit.named) >> f & 1))
					continue;
				ts = when[0] ? iso_epoch(when) : -1;
				by = ts < 0 ? (long)v->mt : ts;
				if (by <= at[w][f])
					continue;
				at[w][f] = by;
				if (s < pu.ns)
					pu_put(f, s, w ? PU_LISTED : PU_NAMED, v->agent, ts);
				else
					pu_inc(1ull << f);
			}
		free(v->path);
	}
	free(t.v);
}

/* The session of this answer whose transcript v is, -1 none */
static int
pu_held(const struct pu_tr *v)
{
	int s, k;

	for (s = 0; s < pu.ns; s++)
		for (k = 0; k < pu.s[s].nc; k++)
			if (!strcmp(pu.s[s].c[k].id, v->agent) &&
			    pu_inside(v->path, pu.s[s].c[k].home))
				return s;
	return -1;
}

/* Conversation v, last written to at `last`, worked in cwd, in the folders of
** f: once in each, its newest file's word */
static void
pu_out_add(uint64_t in, const struct pu_tr *v, int codex, int s,
           const char *cwd, long last)
{
	struct pu_out *o;
	char *w;
	int f, i;

	pthread_mutex_lock(&pu.mu);
	for (f = 0; f < pu.nd; f++)
	{
		if (!(in >> f & 1))
			continue;
		for (i = 0; i < pu.no && (pu.o[i].f != f || pu.o[i].codex != codex ||
		     strcmp(pu.o[i].id, v->agent)); i++)
			;
		if (i < pu.no && pu.o[i].last >= last)
			continue;
		if (i == pu.no && (o = realloc(pu.o, (size_t)(i + 1) * sizeof *o)))
		{
			pu.o = o;
			memset(&o[i], 0, sizeof *o);
		}
		else if (i == pu.no)
		{
			pu.inc |= 1ull << f;
			continue;
		}
		if (!(w = strdup(cwd)))
		{
			pu.inc |= 1ull << f;
			continue;
		}
		o = &pu.o[i];
		free(o->cwd);
		*o = (struct pu_out){ f, codex, s, "", w, last };
		snprintf(o->id, sizeof o->id, "%s", v->agent);
		pu.no += i == pu.no;
	}
	pthread_mutex_unlock(&pu.mu);
}

/* The same file one after another, a session's first */
static int
pu_file_cmp(const void *a, const void *b)
{
	const struct pu_tr *x = a, *y = b;

	return x->dev != y->dev ? (x->dev < y->dev ? -1 : 1) :
	       x->ino != y->ino ? (x->ino < y->ino ? -1 : 1) :
	       y->taken - x->taken;
}

/* The conversations in t (#946), by the first and the last folder they worked
** in. One a session has is said where `by` does not say that session: pu_read
** passes over an ended one's transcript older than the folder. A file two names lead to
** counts once. Of a Codex's rollouts, not one that another thread started, nor one
** that does not say whose it is: pu_read asks that one's text, and so it does
** of one whose folder is not known. */
static void
pu_outside(struct pu_trs *t, int codex)
{
	struct pu_where w;
	struct stat st;
	uint64_t a, b;
	int k, s, fd, rc;
	long last, any[PU_MAX] = {0};

	for (k = 0; k < t->n; k++)
		t->v[k].taken = pu_held(&t->v[k]) >= 0;
	if (t->n)
		qsort(t->v, (size_t)t->n, sizeof *t->v, pu_file_cmp);
	for (k = 0; k < t->n; k++)
	{
		struct pu_tr *v = &t->v[k];

		if (k && v->dev == v[-1].dev && v->ino == v[-1].ino)
		{
			v->taken = 1;
			continue;
		}
		if (v->up[0] && strcmp(v->up, v->agent))
			continue;
		s = pu_held(v);
		rc = -1;
		w.odd = 0;
		if ((fd = open(v->path, O_RDONLY | O_CLOEXEC | O_NONBLOCK)) >= 0)
		{
			if (v->zst)
				rc = pu_where_zst(pu.m, fd, &w);
			else if (fstat(fd, &st) == 0)
				rc = pu_where(pu.m, fd, (uint64_t)st.st_size, codex, &w);
			close(fd);
		}
		else if (errno == ENOENT)
		{
			/* moved since it was listed, maybe into a folder listed before */
			pu_inc(pu.all);
			continue;
		}
		if (w.odd)
			pu_inc(pu.all);
		/* its text is read for the folders */
		if (v->loose)
			continue;
		if (rc < 0 || (rc && (w.part || w.odd)))
		{
			/* a session's is read, but not for a folder made since */
			if (s >= 0)
				pu_inc(pu.all & ~pu_want(v, any, 1));
			else if (codex)
				v->doubt = 1;
			else
				pu_inc(pu.all);
		}
		if (rc <= 0)
			continue;
		if ((last = w.ts[0] ? iso_epoch(w.ts) : -1) < 0)
			last = (long)v->mt;
		b = pu_in(w.last);
		a = strcmp(w.first, w.last) ? pu_in(w.first) : 0;
		if (w.moved[0])
			pu_out_add(pu_in(w.moved), v, codex, s, w.moved, last);
		pu_out_add(b, v, codex, s, w.last, last);
		pu_out_add(a, v, codex, s, w.first, last);
	}
}

/* The main transcripts of Claude home h, <h>/projects/<any>/<id>.jsonl, into
** pu.claude. (A subagent's stand deeper, an old one's as agent-<id>.) */
static void
pu_claude_home(const char *h)
{
	char p[PATH_MAX + 1500];
	struct dirent *de, *fe;
	struct stat st;
	DIR *d, *e;
	int l;

	snprintf(p, sizeof p, "%s/projects", h);
	pu_listing(p);
	if (!(d = opendir(p)))
	{
		if (errno != ENOENT)
			pu_inc(pu.all);
		return;
	}
	while ((errno = 0, de = readdir(d)))
	{
		if (de->d_name[0] == '.')
			continue;
		l = snprintf(p, sizeof p, "%s/projects/%s", h, de->d_name);
		pu_listing(p);
		if (!(e = opendir(p)))
		{
			if (errno != ENOENT && errno != ENOTDIR)
				pu_inc(pu.all);
			continue;
		}
		while ((errno = 0, fe = readdir(e)))
		{
			char id[64] = "";

			if (strlen(fe->d_name) != 36 + 6 ||
			    strcmp(fe->d_name + 36, ".jsonl") != 0)
				continue;
			memcpy(id, fe->d_name, 36);
			if (!uuid_shaped(id))
				continue;
			snprintf(p + l, sizeof p - (size_t)l, "/%s", fe->d_name);
			if (stat(p, &st) < 0)
			{
				if (errno != ENOENT)
					pu_inc(pu.all);
			}
			else if (S_ISREG(st.st_mode))
				pu_tr_at(&pu.claude, &st, pu_tr_add(&pu.claude, p,
				         st.st_mtime, 0, id, 36));
		}
		if (errno)
			pu_inc(pu.all);
		closedir(e);
	}
	if (errno)
		pu_inc(pu.all);
	closedir(d);
}

static void
pu_trs_free(struct pu_trs *t)
{
	while (t->n)
		free(t->v[--t->n].path);
}

/* The transcripts of every home. One that moves from a folder not listed yet
** to one that was is in neither: a folder that is not as it was before it was
** listed has them all listed once more, and then it is not known. */
static void
pu_list(void)
{
	struct stat st;
	int i, t;

	for (t = 0; t < 2; t++)
	{
		pu_trs_free(&pu.claude);
		pu_trs_free(&pu.roll);
		while (pu.nl)
			free(pu.l[--pu.nl].path);
		for (i = 0; i < pu.nh; i++)
			(pu.h[i].codex ? pu_codex_home : pu_claude_home)(pu.h[i].home);
		for (i = 0; i < pu.nl; i++)
		{
			pu_stat(pu.l[i].path, &st);
			if (!snap_same(&st, &pu.l[i].st))
				break;
		}
		if (i == pu.nl)
			return;
	}
	pu_inc(pu.all);
}

/* An agent's home folder, "" or NULL none: its transcripts are to be listed,
** once by whatever name */
static void
pu_home(const char *home, int codex)
{
	struct pu_conv *v;
	char rp[PATH_MAX], *r;
	int i;

	if (!home || !home[0])
		return;
	if ((r = realpath(home, rp)) && strlen(r) >= sizeof v->home)
		r = NULL, errno = ENAMETOOLONG;
	if (!r)
	{
		if (errno != ENOENT && errno != ENOTDIR)
			pu_inc(pu.all);
		return;
	}
	for (i = 0; i < pu.nh; i++)
		if (pu.h[i].codex == codex && !strcmp(pu.h[i].home, rp))
			return;
	if (!(v = realloc(pu.h, (size_t)(i + 1) * sizeof *v)))
	{
		pu_inc(pu.all);
		return;
	}
	pu.h = v;
	pu.nh++;
	strcpy(v[i].home, rp);	/* its length: checked above */
	v[i].codex = codex;
}

/* pu_outside for every home there is: the usual ones, this shell's, and those
** the n records r and the sessions name (pu_live adds its programs') */
static void
pu_homes(const struct hrec *r, int n)
{
	const char *h = getenv("HOME");
	char p[PATH_MAX];
	int k, s;

	if (!h || !h[0])
		pu_inc(pu.all);	/* the usual ones are not known */
	if (h && h[0] && snprintf(p, sizeof p, "%s/.claude", h) < (int)sizeof p)
		pu_home(p, 0);
	if (h && h[0] && snprintf(p, sizeof p, "%s/.codex", h) < (int)sizeof p)
		pu_home(p, 1);
	pu_home(getenv("CLAUDE_CONFIG_DIR"), 0);
	pu_home(getenv("CODEX_HOME"), 1);
	for (k = 0; k < n; k++)
	{
		pu_home(r[k].acfg, 0);
		pu_home(r[k].cxhome, 1);
	}
	for (s = 0; s < pu.ns; s++)
		for (k = 0; k < pu.s[s].nc; k++)
			pu_home(pu.s[s].c[k].home, pu.s[s].c[k].codex);
	pu_list();
	pu_outside(&pu.claude, 0);
	pu_outside(&pu.roll, 1);
}

/* A record of ours that cannot be opened is a session not known of */
static void
pu_records_readable(void)
{
	char dir[1024];
	struct dirent *de;
	size_t l;
	int dfd;
	DIR *d;

	if (dch_history_dir(dir, sizeof dir, sock_dir, 0) < 0)
		return;
	if (!(d = opendir(dir)))
	{
		if (errno != ENOENT)
			pu_inc(pu.all);
		return;
	}
	dfd = dirfd(d);
	while (dfd != -1 && (de = readdir(d)))
		if ((l = strlen(de->d_name)) > 5 &&
		    !strcmp(de->d_name + l - 5, ".json") &&
		    faccessat(dfd, de->d_name, R_OK, 0) < 0 && errno != ENOENT)
			pu_inc(pu.all);
	closedir(d);
}

static void *
pu_reader(void *arg)
{
	struct slist sl = {0};
	struct pid_list pl = {0};
	struct hrec *r = NULL;
	char lp[1200], cb[256];
	int n, k, j, s, lk;

	(void)arg;
	n = history_load(&r);
	pu_records_readable();
	if (list_sessions(&sl) < 0)
		pu_inc(pu.all);
	/* one process list for all sessions; none, or on Linux one longer than
	** proc_tree keeps, is not the whole of it */
	if (each_pid(pid_list_add, &pl) || !pl.n)
		pu_inc(pu.all);
#ifndef __APPLE__
	if (pl.n >= 4096)
		pu_inc(pu.all);
#endif
	free(pl.pid);
	proc_tree_keep = 1;
	proc_depth_keep = 1;
	for (k = 0; k < sl.n; k++)
	{
		const char *cn = canon_name(sl.v[k], cb, sizeof cb);

		for (j = 0; j < n && (!r[j].live || strcmp(r[j].file, cn)); j++)
			;
		s = pu.ns;
		pu_live(sl.v[k], j < n ? &r[j] : NULL);
		if (pu.ns == s || j == n)
			continue;
		/* its record's agent too, one that quit back to the shell */
		pu_rec_conv(&r[j], s, 0);
		r[j].live = 2;
	}
	proc_depth_keep = 0;
	(void)proc_ppid_kept(0);
	proc_tree_keep = 0;
	for (k = 0; k < n; k++)
	{
		const char *id = r[k].sid[0] ? r[k].sid : r[k].cx;

		if (!pu_revivable(&r[k]))
			continue;
		/* two records of one session: one row. One with no end written
		** (0) may have run on: none of its files is too old */
		for (s = 0; s < pu.ns && (pu.s[s].live ||
		     strcmp(pu.s[s].name, r[k].name) || strcmp(pu.s[s].id, id)); s++)
			;
		if (s == pu.ns && (s = pu_sess_add(r[k].name, id, 0, r[k].ended)) < 0)
			continue;
		pu_put_in(r[k].cwd, s, PU_CWD, "");
		if (r[k].acwd[0])
			pu_put_in(r[k].acwd, s, PU_CWD, "");
		pu_rec_conv(&r[k], s, 1);
	}
	/* before that lock and the long reads: a cut answer has it */
	pu_homes(r, n);
	/* one whole-transcript read at a time on this Mac: the questions
	** refresh's lock (xr_qs_refresh), or with none made yet the socket
	** folder itself; neither is written. The exit lets it go. */
	snprintf(lp, sizeof lp, "%s/.questions.lock", sock_dir);
	if ((lk = open(lp, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)) < 0)
		lk = open(sock_dir, O_RDONLY | O_CLOEXEC);
	while (lk >= 0 && flock(lk, LOCK_EX) != 0 && errno == EINTR)
		;
	for (s = 0; s <= pu.ns; s++)
		pu_read(s);
	hrec_free(r, n);
	slist_free(&sl);
	(void)!write(pu.done[1], "", 1);
	return NULL;
}

/* p less "//", "/./", "a/.." and a trailing '/', in place */
static void
pu_norm(char *p)
{
	char *o = p, *s = p;
	size_t l;

	while (*s)
	{
		while (*s == '/')
			s++;
		l = strcspn(s, "/");
		if (l == 2 && s[0] == '.' && s[1] == '.')
		{
			while (o > p && *--o != '/')
				;
		}
		else if (l && !(l == 1 && s[0] == '.'))
		{
			*o++ = '/';
			memmove(o, s, l);
			o += l;
		}
		s += l;
	}
	if (o == p)
		*o++ = '/';
	*o = '\0';
}

/* The time folder p was made: -1 unknown or none there. A link's is the
** older of its own and its folder's. */
static long
pu_born(const char *p)
{
#ifdef __APPLE__
	struct stat a, b;

	if (stat(p, &a) < 0 || lstat(p, &b) < 0)
		return -1;
	return (long)(a.st_birthtime < b.st_birthtime ? a.st_birthtime
	              : b.st_birthtime);
#elif defined(STATX_BTIME)
	/* by number: glibc declares it only under _GNU_SOURCE */
	struct statx a, b;

	if (syscall(SYS_statx, AT_FDCWD, p, 0, STATX_BTIME, &a) < 0 ||
	    syscall(SYS_statx, AT_FDCWD, p, AT_SYMLINK_NOFOLLOW, STATX_BTIME,
	            &b) < 0 ||
	    !(a.stx_mask & b.stx_mask & STATX_BTIME))
		return -1;
	return (long)(a.stx_btime.tv_sec < b.stx_btime.tv_sec
	              ? a.stx_btime.tv_sec : b.stx_btime.tv_sec);
#else
	(void)p;
	return -1;
#endif
}

/* Form p of folder f, its /private twin, and under the home folder the ~/,
** $HOME/ and ${HOME}/ ones */
static int
pu_form(int f, const char *p)
{
	static const char *const top[] = { "/tmp", "/var" };
	static const char *const hs[] = { "~", "$HOME", "${HOME}" };
	struct pu_dir *d = &pu.d[f];
	char b[PATH_MAX + 16], rh[PATH_MAX];
	const char *h[2] = { getenv("HOME"), NULL };
	int k, i;

	for (k = 0; k < d->nabs; k++)
		if (!strcmp(d->abs[k], p))
			return 0;
	if (d->nabs == (int)(sizeof d->abs / sizeof d->abs[0]) ||
	    strlen(p) >= sizeof d->abs[0] || pu_add(pu.m, f, p) < 0)
		return -1;
	strcpy(d->abs[d->nabs++], p);
	for (k = 0; k < 2; k++)
	{
		if (pu_inside(p, top[k]))
			snprintf(b, sizeof b, "/private%s", p);
		else if (!strncmp(p, "/private", 8) && pu_inside(p + 8, top[k]))
			snprintf(b, sizeof b, "%s", p + 8);
		else
			continue;
		if (pu_form(f, b) < 0)
			return -1;
	}
	if (h[0] && h[0][0] == '/' && h[0][1])
		h[1] = realpath(h[0], rh);
	else
		h[0] = NULL;
	for (k = 0; k < 2 && h[k]; k++)
	{
		size_t l = strlen(h[k]);

		while (l > 1 && h[k][l - 1] == '/')
			l--;
		if (!strncmp(p, h[k], l) && p[l] == '/')
			for (i = 0; i < 3; i++)
			{
				snprintf(b, sizeof b, "%s%s", hs[i], p + l);
				if (pu_add(pu.m, f, b) < 0)
					return -1;
			}
		/* shortcut: the home folder or one above it: any "~/..." is
		** inside it, not looked for, so none is never said for sure */
		else if (pu_inside(h[k], p))
			pu.inc |= 1ull << f;
	}
	return 0;
}

/* Folder argument f: 0, -1 not one to ask about, -2 out of memory */
static int
pu_folder(int f, const char *arg)
{
	struct pu_dir *d = &pu.d[f];
	char p[PATH_MAX], r[PATH_MAX];

	d->arg = arg;
	d->born = -1;
	if (arg[0] != '/' || strlen(arg) >= sizeof p)
		return -1;
	strcpy(p, arg);
	pu_norm(p);
	if (!p[1])
		return -1;
	if (pu_form(f, p) < 0)
		return -2;
	d->born = pu_born(p);
	/* as the kernel resolves it as given ("link/.." is not lexical) */
	if (realpath(arg, r) && r[1] && pu_form(f, r) < 0)
		return -2;
	/* not there: its nearest parent that is, and the rest */
	if (pu_real(p, r) && r[1] && pu_form(f, r) < 0)
		return -2;
	return 0;
}

/* Does `by` say the session that has conversation o, as using its folder? */
static int
pu_said(const struct pu_out *o)
{
	int k;

	for (k = 0; k < pu.ne; k++)
		if (pu.e[k].f == o->f && pu.e[k].s == o->s &&
		    pu.e[k].how != PU_LISTED)
			return 1;
	return 0;
}

/* By folder, the newest first */
static int
pu_out_cmp(const void *a, const void *b)
{
	const struct pu_out *x = a, *y = b;

	return x->f != y->f ? x->f - y->f :
	       x->last != y->last ? (x->last < y->last ? 1 : -1) :
	       strcmp(x->id, y->id);
}

/* The answer as it stands, cut: the time ran out */
static void
pu_print(int cut)
{
	static const char *const how[] = { "cwd", "shell", "process",
	                                   "named", "listed" };
	int f, k, n, live, seen, o = 0, out;

	for (k = n = 0; k < pu.no; k++)
		if (!pu_said(&pu.o[k]))
			pu.o[n++] = pu.o[k];
	pu.no = n;
	if (pu.no)
		qsort(pu.o, (size_t)pu.no, sizeof *pu.o, pu_out_cmp);
	putchar('[');
	for (f = 0; f < pu.nd; f++)
	{
		int part = cut || (pu.inc >> f & 1);

		/* one that only lists it does not use it */
		for (k = n = live = seen = 0; k < pu.ne; k++)
			if (pu.e[k].f == f && pu.e[k].how == PU_LISTED)
				seen = 1;
			else if (pu.e[k].f == f)
				n++, live |= pu.e[k].live;
		for (out = 0; o + out < pu.no && pu.o[o + out].f == f; out++)
			;
		printf("%s{\"path\":", f ? "," : "");
		put_json_str(pu.d[f].arg);
		printf(",\"use\":\"%s\",\"by\":[", live ? "live" : n ? "revivable"
		       : out ? "resumable" : part ? "unknown" : seen ? "listed"
		       : "none_seen");
		for (k = n = 0; k < pu.ne; k++)
		{
			const struct pu_ent *e = &pu.e[k];

			if (e->f != f)
				continue;
			printf("%s{\"name\":", n++ ? "," : "");
			put_json_str(pu.s[e->s].name);
			if (pu.s[e->s].id[0])
				fputs(",\"id\":", stdout), put_json_str(pu.s[e->s].id);
			printf(",\"session\":\"%s\",\"how\":\"%s\"", e->live ? "live"
			       : "revivable", how[e->how]);
			if (e->agent[0])
				fputs(",\"agent\":", stdout), put_json_str(e->agent);
			if (e->how >= PU_NAMED && e->last >= 0)
				printf(",\"last\":%ld", e->last);
			putchar('}');
		}
		fputs("],\"conversations\":[", stdout);
		for (k = 0; k < out && k < PU_OUT; k++)
		{
			printf("%s{\"agent\":\"%s\",\"id\":", k ? "," : "",
			       pu.o[o + k].codex ? "codex" : "claude");
			put_json_str(pu.o[o + k].id);
			fputs(",\"cwd\":", stdout);
			put_json_str(pu.o[o + k].cwd);
			printf(",\"last\":%ld}", pu.o[o + k].last);
		}
		o += out;
		printf("],\"conversations_total\":%d,\"complete\":%s}", out,
		       part ? "false" : "true");
	}
	puts("]");
}

/* dch --path-use --json [--timeout <ms>] <folder>... */
static int
path_use_main(int argc, char **argv)
{
	long long end = xr_now_ms(), left;
	long ms = PATH_USE_MS;
	int k, json = 0, bad = 0, cut = 0;
	pthread_attr_t at;
	pthread_t th;
	char *e;

	for (k = 0; k < argc && argv[k][0] == '-'; k++)
		if (!strcmp(argv[k], "--json"))
			json = 1;
		else if (!strcmp(argv[k], "--timeout"))
		{
			ms = ++k < argc ? strtol(argv[k], &e, 10) : 0;
			if (k >= argc || *e || ms < 1 || ms > INT_MAX)
			{
				fputs("dch: --timeout needs milliseconds\n", stderr);
				return 2;
			}
		}
		else
			bad = 1;
	argv += k;
	argc -= k;
	if (bad || !json || argc < 1 || argc > PU_MAX)
	{
		fputs("dch: usage: dch --path-use --json [--timeout <ms>] "
		      "<folder>... (1 to 64)\n", stderr);
		return 2;
	}
	end += ms;
	if (!(pu.d = calloc((size_t)argc, sizeof *pu.d)) || !(pu.m = pu_new()))
		return 1;
	for (k = 0; k < argc; k++, pu.nd++)
		if ((bad = pu_folder(k, argv[k])) == -1)
		{
			fprintf(stderr, "dch: --path-use takes absolute folders, "
			        "not \"/\": %s\n", argv[k]);
			return 2;
		}
		else if (bad)
			return 1;
	pu.all = argc == PU_MAX ? ~0ull : (1ull << argc) - 1;
	/* a stop ends it at once, also under a parent that ignores these */
	signal(SIGINT, SIG_DFL);
	signal(SIGTERM, SIG_DFL);
	signal(SIGHUP, SIG_DFL);
	signal(SIGPIPE, SIG_DFL);
	setpriority(PRIO_PROCESS, 0, 10);
	shc_ro = 1;
	/* the reader's frames hold whole snapshots: not the 512 KB default */
	if (pthread_mutex_init(&pu.mu, NULL) || pipe(pu.done) < 0 ||
	    pthread_attr_init(&at) || pthread_attr_setstacksize(&at, 16 << 20) ||
	    pthread_create(&th, &at, pu_reader, NULL))
	{
		fputs("dch: --path-use could not start its reader\n", stderr);
		return 1;
	}
	for (;;)
	{
		struct pollfd p = { pu.done[0], POLLIN, 0 }, o = { 1, POLLOUT, 0 };

		if ((left = end - xr_now_ms()) <= 0)
		{
			cut = 1;
			break;
		}
		/* macOS says POLLHUP only to a POLLOUT poll: asked each tick */
		if (poll(&p, 1, left < 100 ? (int)left : 100) > 0)
			break;
		if (poll(&o, 1, 0) > 0 && (o.revents & (POLLERR | POLLHUP)))
			_exit(1);
	}
	pu_stop(pu.m);
	/* what the file it is in has named so far: a moment to say it */
	if (cut)
	{
		struct pollfd p = { pu.done[0], POLLIN, 0 };

		(void)poll(&p, 1, PATH_USE_GRACE);
	}
	pthread_mutex_lock(&pu.mu);	/* never unlocked: the reader is done */
	pu_print(cut);
	/* _exit: no one waits for the read the reader may be in */
	_exit(fflush(stdout) == 0 && !ferror(stdout) ? 0 : 1);
}

/* --perf-log [--json] (#894): every slow-operation ring in the socket
** dir, newest first; a machine-wide record's session is null */
struct plv
{
	struct pl_rec r;
	int seq;
	char s[600];
};

static int
plv_cmp(const void *a, const void *b)
{
	const struct plv *x = a, *y = b;

	if (x->r.ts != y->r.ts)
		return x->r.ts < y->r.ts ? 1 : -1;
	return y->seq - x->seq;
}

static int
perf_log_verb(int json)
{
	DIR *d = opendir(sock_dir);
	struct dirent *de;
	struct plv *v = NULL, *nv;
	struct pl_rec buf[PL_N];
	char path[2200];
	int n = 0, c, k;

	while (d && (de = readdir(d)))
	{
		size_t l = strlen(de->d_name);

		/* "<name>.sock.perf", or a machine-wide ".<op>.perf" */
		int ses = l > 10 && !strcmp(de->d_name + l - 10, ".sock.perf");

		if (!ses && (l < 7 || de->d_name[0] != '.' ||
		             strcmp(de->d_name + l - 5, ".perf") != 0))
			continue;
		snprintf(path, sizeof path, "%s/%s", sock_dir, de->d_name);
		if ((c = pl_read(path, buf)) <= 0 ||
		    !(nv = realloc(v, (size_t)(n + c) * sizeof *v)))
			continue;
		v = nv;
		for (k = 0; k < c; k++, n++)
		{
			v[n].r = buf[k];
			v[n].seq = n;
			snprintf(v[n].s, sizeof v[n].s, "%.*s",
			         ses ? (int)(l - 10) : 0, de->d_name);
		}
	}
	if (d)
		closedir(d);
	if (n)
		qsort(v, (size_t)n, sizeof *v, plv_cmp);
	if (json)
		putchar('[');
	for (k = 0; k < n; k++)
	{
		const struct plv *e = &v[k];

		if (json)
		{
			fputs(k ? ",{\"session\":" : "{\"session\":", stdout);
			if (e->s[0])
				put_json_str(e->s);
			else
				fputs("null", stdout);
			printf(",\"ts\":%lld,\"op\":", (long long)e->r.ts);
			put_json_str(e->r.op);
			printf(",\"ms\":%u.%u,\"bytes\":%lld}", e->r.us / 1000,
			       e->r.us % 1000 / 100, (long long)e->r.bytes);
		}
		else
		{
			time_t t = (time_t)(e->r.ts / 1000);
			struct tm tm;
			char tb[32];

			strftime(tb, sizeof tb, "%Y-%m-%d %H:%M:%S",
			         localtime_r(&t, &tm));
			printf("%s.%03d  %-16s %8u.%u ms  %10lld B  %s\n", tb,
			       (int)(e->r.ts % 1000), e->r.op, e->r.us / 1000,
			       e->r.us % 1000 / 100, (long long)e->r.bytes,
			       e->s[0] ? e->s : "-");
		}
	}
	if (json)
		puts("]");
	free(v);
	return fflush(stdout) != 0;
}

static int main_run(int argc, char **argv);

int
main(int argc, char **argv)
{
	int rc;

	xr_pf_main = xr_pf_us();	/* --xray --perf's exec_ms (#853) */
	ts_ms();	/* DCH_TS_MS read once, then gone from every child (tests only) */
	unsetenv("DCH_TS_MS");
	focus_hold_ms();	/* DCH_FOCUS_HOLD_MS cached; master_main unsets it (tests only) */
	rc = main_run(argc, argv);
	if (rc != 0 && g_rhint[0])
		fprintf(stderr, "(%s is not a known host; --host %s to reach it)\n",
		        g_rhint, g_rhint);
	return rc;
}

static int
main_run(int argc, char **argv)
{
	int forced_name = 0;
	int force = 0;
	int kill_explicit = 0;
	enum { A_ATTACH, A_LIST, A_KILL, A_KILLALL, A_DETACH, A_LISTRAW,
	       A_RENAME, A_LISTJSON, A_LISTJSON2, A_SETALIAS,
	       A_SPAWN, A_SEND, A_RUN, A_KEYS, A_READ, A_WAIT, A_STATUS,
	       A_REPORT, A_META, A_RESTART, A_AGENT_LIST, A_AGENT_SEND,
	       A_RESPAWN, A_CMD, A_HISTORY, A_REVIVE, A_SAY, A_VIEW, A_STOP,
	       A_PIN, A_UNPIN, A_FORGET, A_FOLLOW, A_PASSIVE, A_GROUPSET, A_GROUPRENAME,
	       A_PERFLOG, A_PUTIMAGE }
	    action = argc == 1 ? A_LIST : A_ATTACH;	/* bare dch is dch -l (#590) */
	char alias_arg[600] = "";
	int opt_ansi = 0, opt_recent = -1, opt_timeout = 10000, opt_cursor = 0;
	int opt_all = 0, opt_cancel = 0, opt_agents = 0, opt_nomsg = 0;
	int opt_agent_json = 0, opt_hist_json = 0, opt_json = 0;
	int opt_remote = 0;
	int opt_lsfollow = 0;	/* --ls-json --follow (#103) */
	int opt_withhosts = 0;	/* --ls-json --remote --with-hosts (#954) */
	long opt_pid = 0;	/* --passive/--active's --pid (#566) */
	int opt_passive = 0;	/* --passive 1, --active 0 */
	int say_at = 0, say_n = 0;
	char opt_as[512] = "";
	int opt_cols = 0, opt_rows = 0;
	char opt_match[DCH_WAIT_MAX + 1] = "";
	char opt_state[40] = "";

	progname = argv[0];

	/* Start with nothing blocked. A signal mask survives fork AND exec, so a
	** parent that blocks a signal hands us one we can never receive: the
	** handler installs fine and simply never runs. Prosper spawns the attach
	** client with forkpty()+execve() from a Swift runtime thread that has
	** SIGWINCH blocked, which silently disabled every window-size change —
	** rotating the phone into landscape left the session at the portrait
	** width, and the resize was pending, undeliverable, forever. Runs before
	** the --master-of dispatch so the session daemon is covered too. */
	{
		sigset_t none;
		sigemptyset(&none);
		sigprocmask(SIG_SETMASK, &none, NULL);
	}

	/* Resolve exe for the master re-exec. It must end up absolute: --restart
	** sends it to the master as the binary to land on, the master accepts
	** only an absolute path, and its own fallback re-execs with execv(),
	** which does no PATH search — a bare "dch" there resolves against the
	** master's cwd and fails (or runs whatever ./dch sits there).
	** An absolute path is kept as is, so a PATH symlink like
	** /opt/homebrew/bin/dch keeps following upgrades instead of pinning the
	** versioned keg the next `brew cleanup` deletes (#788); a relative path
	** with a '/' is realpath()ed. A bare name like "dch" came from a
	** PATH lookup by the shell, so repeat that lookup the way execvp() does.
	** Never realpath() the bare name itself: that resolves RELATIVE TO CWD
	** and silently picks up an unrelated "./dch" (e.g. a `dch/` source dir),
	** making the master exec a directory ("failed to spawn"). An absolute
	** PATH hit is kept as is, so /opt/homebrew/bin/dch stays the symlink and
	** follows upgrades; a relative hit (empty or relative PATH entry) is
	** realpath()ed. No hit keeps the bare name for execvp() to search,
	** unless the running image's own path is found below. */
	char *exe = argv[0];
	if (argv[0][0] != '/' && strchr(argv[0], '/'))
	{
		char *rp = realpath(argv[0], NULL);
		if (rp)
			exe = rp;
	}
	else if (argv[0][0] != '/')
	{
		char hit[PATH_MAX];
		const char *path = getenv("PATH");

		if (path && path_lookup(argv[0], path, ".", hit, sizeof hit) == 0)
			exe = hit[0] == '/' ? strdup(hit) : realpath(hit, NULL);
		if (!exe)
			exe = argv[0];
	}
	/* argv[0] can name the wrong binary (#788): a master re-execed by an
	** older --restart keeps the old argv[0], not the binary it landed on,
	** and brew cleanup deletes that keg. Every side job execs dch_exe, so
	** take the path of the image actually running when argv[0] is not an
	** executable file or, on a restart, does not resolve to this image (a
	** symlink that followed the upgrade does, and is kept). Linux: a
	** deleted image reads "… (deleted)" and fails the X_OK check. */
	{
		struct stat est;
		char self[PATH_MAX], *rp;
		int bad = !strchr(exe, '/') || stat(exe, &est) != 0 ||
		          !S_ISREG(est.st_mode) || access(exe, X_OK) != 0;

		if (proc_exe((long)getpid(), self, sizeof self) == 0 &&
		    self[0] == '/' && access(self, X_OK) == 0)
		{
			if (!bad && getenv("DCH_RESUME") && argc >= 2 &&
			    strcmp(argv[1], "--master-of") == 0 &&
			    (rp = realpath(exe, NULL)) != NULL)
			{
				bad = strcmp(rp, self) != 0;
				free(rp);
			}
			if (bad && (rp = strdup(self)) != NULL)
				exe = rp;
		}
	}

	/* Publish them for the master: MSG_RESTART re-execs this same image in
	** place, and after execvp() there is no second chance to look them up. */
	dch_exe = exe;
	dch_argv = argv;

	/* Internal sentinel: master-of <sock> -- <cmd...> */
	if (argc >= 3 && strcmp(argv[1], "--master-of") == 0)
		return run_master_of(argc - 2, argv + 2);

	/* The user config (#074): no session dir needed. */
	if (argc >= 2 && strcmp(argv[1], "--config") == 0)
		return config_main(argc - 2, argv + 2);
	if (argc >= 2 && strcmp(argv[1], "--shell-init") == 0)
		return shell_init_main(argc - 2, argv + 2);

	if (compute_sock_dir() < 0)
		return 1;

	/* The Prosper remote-frames server (#073), serve.c. */
	if (argc >= 2 && strcmp(argv[1], "serve") == 0)
		return serve_main(argc - 2, argv + 2);
	/* X-ray (#120): its own flag rules (spec 3.1), so first or never. */
	if (argc >= 2 && strcmp(argv[1], "--xray") == 0)
		return xray_main(argc - 2, argv + 2);
	if (argc >= 2 && strcmp(argv[1], "--stop-shell") == 0)
		return stop_shell_main(argc - 2, argv + 2);
	if (argc >= 2 && strcmp(argv[1], "--path-use") == 0)
		return path_use_main(argc - 2, argv + 2);

	/* A remote control verb (#114) is sent as typed, less --host, --hosts
	** and --cwd (cskip): argv as it was, since --say and its kin pack it. */
	/* static: main's every return would leak them otherwise */
	static char **oargv;
	static unsigned char *cskip;

	oargv = calloc((size_t)argc + 1, sizeof *oargv);
	cskip = calloc((size_t)argc + 1, 1);
	int opt_block = 0;	/* --spawn --block... (#927) */
	const char *opt_cwd = NULL;
	const char *put_host = NULL;	/* --put-image's (#951) */
	const char *opt_group = NULL;	/* --spawn --group, --group-set's (#714) */
	int opt_gauto = 0;

	if (!oargv || !cskip)
		return 1;
	memcpy(oargv, argv, (size_t)argc * sizeof *oargv);

	int i = 1;
	while (i < argc)
	{
		const char *a = argv[i];
		if (strcmp(a, "--") == 0)
		{
			i++;
			break;
		}
		else if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0)
		{
			usage();
			return 0;
		}
		else if (strcmp(a, "-V") == 0 || strcmp(a, "--version") == 0)
		{
			printf("dch %s\n", DCH_VERSION);
			return 0;
		}
		else if (strcmp(a, "--build") == 0)
		{
			/* --version stays exactly "dch X.Y.Z" (Prosper parses it);
			** lite = no terminal mirror: no --read, detection or
			** auto-allow */
#ifdef HAVE_LIBGHOSTTY_VT
			puts("full");
#else
			puts("lite");
#endif
			return 0;
		}
		else if (strcmp(a, "-l") == 0)
		{
			action = A_LIST;
			i++;
		}
		else if (strcmp(a, "-ls") == 0 || strcmp(a, "--ls") == 0)
		{
			action = A_LISTRAW;
			i++;
		}
		else if (strcmp(a, "-a") == 0)
		{
			/* attach, never create; host:name may be remote */
			if (++i >= argc || !argv[i][0])
			{
				fprintf(stderr, "dch: -a needs a name\n");
				return 1;
			}
			if (strlen(argv[i]) >= sizeof session_name)
			{
				fprintf(stderr, "dch: name is too long\n");
				return 1;
			}
			snprintf(session_name, sizeof(session_name), "%s",
			         argv[i++]);
			action = A_ATTACH;
			forced_name = force = attach_only = remote_ok = 1;
		}
		else if (strcmp(a, "--host") == 0 || strcmp(a, "--hosts") == 0)
		{
			if (++i >= argc || !argv[i][0])
			{
				fprintf(stderr, "dch: %s needs a value\n", a);
				return 1;
			}
			if (a[6] == 's' ? dch_remote_set_hosts(argv[i]) < 0
			    : strchr(argv[i], ':') != NULL)
			{
				if (a[6] != 's')
					fprintf(stderr, "dch: --host takes a "
					        "host's label, no ':'\n");
				return 1;
			}
			if (a[6] != 's')
				remote_host = argv[i];
			cskip[i - 1] = cskip[i] = 1;
			i++;
		}
		else if (strcmp(a, "--put-image") == 0)
		{
			if (++i >= argc || !argv[i][0] || argv[i][0] == '-')
			{
				fprintf(stderr, "dch: --put-image needs a host\n");
				return 1;
			}
			put_host = argv[i++];
			action = A_PUTIMAGE;
		}
		else if (strcmp(a, "--group") == 0)
		{
			/* #714: --spawn's manual group */
			if (++i >= argc || !argv[i][0])
			{
				fprintf(stderr, "dch: --group needs a group name\n");
				return 2;
			}
			opt_group = argv[i++];
		}
		else if (strcmp(a, "--block") == 0 ||
		         strcmp(a, "--block-title") == 0 ||
		         strcmp(a, "--block-beside") == 0)
		{
			/* #927: --spawn's, after its name; dch --block ... alone
			** stays free */
			char *to = !a[7] ? spawn_block.type : a[8] == 't'
			           ? spawn_block.title : spawn_block.beside;
			size_t cap = !a[7] ? sizeof spawn_block.type : a[8] == 't'
			             ? sizeof spawn_block.title
			             : sizeof spawn_block.beside;

			if (action != A_SPAWN)
			{
				fprintf(stderr, "dch: %s only works after --spawn "
				        "<name>\n", a);
				return 2;
			}
			if (++i >= argc || !argv[i][0])
			{
				fprintf(stderr, "dch: %s needs a value\n", a);
				return 2;
			}
			/* too long for its buffer is too long for its rule */
			if (strlen(argv[i]) >= cap)
			{
				fprintf(stderr, "dch: %s: too long\n", a);
				return 2;
			}
			snprintf(to, cap, "%s", argv[i++]);
			opt_block = 1;
		}
		else if (strcmp(a, "--group-set") == 0)
		{
			/* <name> <group>|--auto [--json] (#714): the rest of
			** the line */
			const char *w[2] = { NULL, NULL };
			int nw = 0;

			action = A_GROUPSET;
			for (i++; i < argc; i++)
				if (strcmp(argv[i], "--json") == 0)
					opt_json = 1;
				else if (strcmp(argv[i], "--auto") == 0)
					opt_gauto = 1;
				else if (argv[i][0] == '-' || !argv[i][0] || nw == 2)
					nw = 3;
				else
					w[nw++] = argv[i];
			if (nw != 2 - opt_gauto)
			{
				fprintf(stderr, "dch: usage: dch --group-set <name> "
				        "<group>|--auto [--json]\n");
				return 2;
			}
			snprintf(session_name, sizeof session_name, "%s", w[0]);
			opt_group = w[1];
			break;
		}
		else if (strcmp(a, "--group-rename") == 0)
		{
			/* <old> <new> [--json] (#716): the rest of the line */
			const char *w[2] = { NULL, NULL };
			int nw = 0;

			action = A_GROUPRENAME;
			for (i++; i < argc; i++)
				if (strcmp(argv[i], "--json") == 0)
					opt_json = 1;
				else if (nw == 2)
					nw = 3;
				else
					w[nw++] = argv[i];
			if (nw != 2 || !w[0][0])
			{
				fprintf(stderr, "dch: usage: dch --group-rename <old> "
				        "<new> [--json]\n");
				return 2;
			}
			snprintf(session_name, sizeof session_name, "%s", w[0]);
			opt_group = w[1];
			break;
		}
		else if (strcmp(a, "--cwd") == 0)
		{
			/* #114: --spawn's start dir, here or on the host */
			if (++i >= argc || !argv[i][0])
			{
				fprintf(stderr, "dch: --cwd needs a directory\n");
				return 1;
			}
			opt_cwd = argv[i];
			cskip[i - 1] = cskip[i] = 1;
			i++;
		}
		else if ((strcmp(a, "--passive") == 0 && !attach_only &&
		          i + 1 < argc && argv[i + 1][0] &&
		          argv[i + 1][0] != '-') ||
		         strcmp(a, "--active") == 0)
		{
			/* #566: the verb; a bare --passive is the attach flag */
			action = A_PASSIVE;
			opt_passive = a[2] == 'p';
			if (++i >= argc || !argv[i][0] ||
			    strlen(argv[i]) >= sizeof session_name)
			{
				fprintf(stderr, "dch: %s needs a session name\n", a);
				return 1;
			}
			snprintf(session_name, sizeof session_name, "%s",
			         argv[i++]);
		}
		else if (strcmp(a, "--passive") == 0)
		{
			dch_attach_passive = 1;
			i++;
		}
		else if (strcmp(a, "--pid") == 0)
		{
			char *e = NULL;

			if (++i < argc)
				opt_pid = strtol(argv[i], &e, 10);
			if (i >= argc || e == argv[i] || *e || opt_pid <= 0 ||
			    opt_pid > 0x7fffffffL)
			{
				fprintf(stderr, "dch: --pid wants a process id\n");
				return 1;
			}
			i++;
		}
		else if (strcmp(a, "--scrollback") == 0)
		{
			/* #101: rows of history the attach replay sends first */
			if (++i >= argc ||
			    (dch_replay_sb = dch_scrollback_num(argv[i])) < 0)
			{
				fprintf(stderr, "dch: --scrollback wants a line "
				        "count, 0..%d\n", DCH_SCROLLBACK_MAX);
				return 1;
			}
			i++;
		}
		else if (strcmp(a, "--remote") == 0)
		{
			opt_remote = 1;
			i++;
		}
		else if (strcmp(a, "--with-hosts") == 0)
		{
			opt_withhosts = 1;
			i++;
		}
		else if (strcmp(a, "-lj") == 0)
		{
			action = A_LISTJSON;
			i++;
		}
		else if (strcmp(a, "-rl") == 0)
		{
			action = A_RENAME;
			i++;
		}
		else if (strcmp(a, "-m") == 0)
		{
			/* Non-interactive set/clear alias: -m <name> [alias]. */
			action = A_SETALIAS;
			i++;
			if (i < argc)
			{
				snprintf(session_name, sizeof(session_name),
				         "%s", argv[i]);
				i++;
			}
			if (i < argc)
			{
				snprintf(alias_arg, sizeof(alias_arg), "%s",
				         argv[i]);
				i++;
			}
		}
		else if (strcmp(a, "-kl") == 0 || strcmp(a, "-lk") == 0)
		{
			action = A_KILLALL;
			i++;
		}
		else if (strcmp(a, "-k") == 0)
		{
			/* `-k -- <name>`: a name starting with '-' (#162) */
			int dd = i + 2 < argc && strcmp(argv[i + 1], "--") == 0 &&
			         argv[i + 2][0];

			action = A_KILL;
			i += 1 + dd;
			if (i < argc && (dd || argv[i][0] != '-'))
			{
				snprintf(session_name, sizeof(session_name),
				         "%s", argv[i]);
				kill_explicit = 1;
				i++;
			}
		}
		else if (strcmp(a, "-d") == 0)
		{
			action = A_DETACH;
			i++;
			if (i < argc && argv[i][0] != '-')
			{
				snprintf(session_name, sizeof(session_name),
				         "%s", argv[i]);
				kill_explicit = 1;
				i++;
			}
		}
		else if (strcmp(a, "-n") == 0)
		{
			i++;
			if (i >= argc)
			{
				fprintf(stderr, "dch: -n needs a name\n");
				return 1;
			}
			snprintf(session_name, sizeof(session_name),
			         "%s", argv[i]);
			forced_name = 1;
			i++;
		}
		else if (strcmp(a, "-f") == 0)
		{
			force = 1;
			i++;
		}
		else if (strcmp(a, "-E") == 0)
		{
			detach_char = -1;
			i++;
		}
		else if (strcmp(a, "-e") == 0)
		{
			i++;
			if (i >= argc)
			{
				fprintf(stderr, "dch: -e needs a char\n");
				return 1;
			}
			const char *c = argv[i];
			if (c[0] == '^' && c[1])
				detach_char = (c[1] == '?') ? 0177
				                            : (c[1] & 037);
			else
				detach_char = c[0];
			i++;
		}
		else if (strcmp(a, "--ls-json") == 0)
		{
			action = A_LISTJSON2;
			i++;
		}
		else if (strcmp(a, "--perf-log") == 0)
		{
			action = A_PERFLOG;
			i++;
			if (i < argc && strcmp(argv[i], "--json") == 0)
			{
				opt_json = 1;
				i++;
			}
		}
		else if (strcmp(a, "--agent-list") == 0)
		{
			action = A_AGENT_LIST;
			i++;
			if (i < argc && strcmp(argv[i], "--json") == 0)
			{
				opt_agent_json = 1;
				i++;
			}
		}
		else if (strcmp(a, "--agent-send") == 0)
		{
			action = A_AGENT_SEND;
			i++;
			if (i >= argc || !argv[i][0])
			{
				fprintf(stderr, "dch: --agent-send needs a peer name and message\n");
				return 1;
			}
			if (strlen(argv[i]) >= sizeof session_name)
			{
				fprintf(stderr, "dch: peer name is too long\n");
				return 1;
			}
			snprintf(session_name, sizeof session_name, "%s", argv[i++]);
			break;
		}
		else if (strcmp(a, "--follow") == 0 && action == A_LISTJSON2 &&
		         !opt_lsfollow)
		{
			/* #103: the list as a stream; --follow <name> (below)
			** streams a screen */
			opt_lsfollow = 1;
			i++;
		}
		else if (strcmp(a, "--spawn") == 0 ||
		         strcmp(a, "--send") == 0 ||
		         strcmp(a, "--run") == 0 ||
		         strcmp(a, "--keys") == 0 ||
		         strcmp(a, "--read") == 0 ||
		         strcmp(a, "--follow") == 0 ||
		         strcmp(a, "--wait") == 0 ||
		         strcmp(a, "--status") == 0 ||
		         strcmp(a, "--report") == 0 ||
		         strcmp(a, "--meta") == 0 ||
		         strcmp(a, "--respawn") == 0 ||
		         strcmp(a, "--cmd") == 0)
		{
			/* Control verbs: all take a session name next. */
			action = strcmp(a, "--spawn") == 0 ? A_SPAWN
			       : strcmp(a, "--send") == 0  ? A_SEND
			       : strcmp(a, "--run") == 0   ? A_RUN
			       : strcmp(a, "--keys") == 0  ? A_KEYS
			       : strcmp(a, "--read") == 0  ? A_READ
			       : strcmp(a, "--follow") == 0 ? A_FOLLOW
			       : strcmp(a, "--wait") == 0  ? A_WAIT
			       : strcmp(a, "--status") == 0 ? A_STATUS
			       : strcmp(a, "--respawn") == 0 ? A_RESPAWN
			       : strcmp(a, "--cmd") == 0   ? A_CMD
			       : strcmp(a, "--meta") == 0  ? A_META
			                                    : A_REPORT;
			i++;
			if (i >= argc || argv[i][0] == '\0')
			{
				fprintf(stderr,
				        "dch: %s needs a session name\n", a);
				return 1;
			}
			if (action == A_SPAWN && (refuse_id_name(argv[i]) ||
			                          refuse_path_name(argv[i])))
				return 2;
			snprintf(session_name, sizeof(session_name),
			         "%s", argv[i]);
			i++;
		}
		else if (strcmp(a, "--restart") == 0)
		{
			/* Not folded into the control-verb block above: that
			** block always eats the next arg as a session name, and
			** `--restart --all` has none. */
			action = A_RESTART;
			i++;
			if (i < argc && strcmp(argv[i], "--all") == 0)
			{
				opt_all = 1;
				i++;
			}
			else if (i < argc && argv[i][0] != '\0' &&
			         argv[i][0] != '-')
			{
				snprintf(session_name, sizeof(session_name),
				         "%s", argv[i]);
				i++;
			}
			else
			{
				fprintf(stderr, "dch: --restart needs a session "
				        "name or --all\n");
				return 1;
			}
		}
		else if (strcmp(a, "--say") == 0)
		{
			/* <name>... or --all, maybe --json, then a required
			** `--` and the text; the names are packed into
			** argv[say_at...] in place. */
			action = A_SAY;
			for (say_at = ++i; i < argc && strcmp(argv[i], "--") != 0; i++)
				if (strcmp(argv[i], "--all") == 0)
					opt_all = 1;
				else if (strcmp(argv[i], "--json") == 0)
					opt_json = 1;
				else if (cx_word_refused(argv[i]))
					return 2;
				else if (argv[i][0] == '-' || argv[i][0] == '\0')
				{
					fprintf(stderr, "dch: --say: unexpected "
					        "%s\n", argv[i][0] ? argv[i] : "''");
					return 1;
				}
				else
					argv[say_at + say_n++] = argv[i];
			if (i == argc || opt_all == !!say_n)
			{
				fprintf(stderr, "dch: usage: dch --say <name>... "
				        "| --all [--json] -- <text...>\n");
				return 1;
			}
			i++;
			break;
		}
		else if (strcmp(a, "--view-agent") == 0)
		{
			/* <name> <id|main> [--json]: the rest of the line */
			action = A_VIEW;
			for (say_at = ++i; i < argc; i++)
				if (strcmp(argv[i], "--json") == 0)
					opt_json = 1;
				else
					argv[say_at + say_n++] = argv[i];
			if (say_n != 2 || !*argv[say_at] || !*argv[say_at + 1])
			{
				fprintf(stderr, "dch: usage: dch --view-agent <name> "
				        "<id|main> [--json]\n");
				return 1;
			}
		}
		else if (strcmp(a, "--stop") == 0)
		{
			/* <name>... or --all, maybe --json: the rest of the
			** line, names packed as --say packs them */
			int dd = 0;	/* after `--`, every word is a name (#162) */

			action = A_STOP;
			for (say_at = ++i; i < argc; i++)
				if (dd && argv[i][0])
					argv[say_at + say_n++] = argv[i];
				else if (!dd && strcmp(argv[i], "--") == 0)
					dd = 1;
				else if (strcmp(argv[i], "--all") == 0)
					opt_all = 1;
				else if (strcmp(argv[i], "--json") == 0)
					opt_json = 1;
				else if (cx_word_refused(argv[i]))
					return 2;
				else if (argv[i][0] == '-' || argv[i][0] == '\0')
				{
					fprintf(stderr, "dch: --stop: unexpected "
					        "%s%s\n", argv[i][0] ? argv[i] : "''",
					        argv[i][0] ? " (a name starting with - "
					        "goes after --)" : "");
					return 1;
				}
				else
					argv[say_at + say_n++] = argv[i];
			if (opt_all == !!say_n)
			{
				fprintf(stderr, "dch: usage: dch --stop <name>... "
				        "| --all [--json]\n");
				return 1;
			}
			break;
		}
		else if (strcmp(a, "--pin") == 0 || strcmp(a, "--unpin") == 0 ||
		         strcmp(a, "--forget") == 0)
		{
			/* <name>... (--forget: or --all), maybe --json, -f:
			** the rest of the line, names packed as --stop packs
			** them; -f is gated below */
			int dd = 0;	/* after `--`, every word is a name (#162) */

			action = a[2] == 'p' ? A_PIN : a[2] == 'u' ? A_UNPIN
			         : A_FORGET;
			for (say_at = ++i; i < argc; i++)
				if (dd && argv[i][0])
					argv[say_at + say_n++] = argv[i];
				else if (!dd && strcmp(argv[i], "--") == 0)
					dd = 1;
				else if (strcmp(argv[i], "--all") == 0 &&
				    action == A_FORGET)
					opt_all = 1;
				else if (strcmp(argv[i], "--json") == 0)
					opt_json = 1;
				else if (strcmp(argv[i], "-f") == 0)
					force = 1;
				else if (cx_word_refused(argv[i]))
					return 2;
				else if (argv[i][0] == '-' || argv[i][0] == '\0')
				{
					fprintf(stderr, "dch: %s: unexpected %s%s\n", a,
					        argv[i][0] ? argv[i] : "''",
					        argv[i][0] ? " (a name starting with - "
					        "goes after --)" : "");
					return 1;
				}
				else
					argv[say_at + say_n++] = argv[i];
			if (opt_all == !!say_n)
			{
				fprintf(stderr, "dch: usage: dch %s\n",
				        action == A_FORGET ? "--forget <name>... [-f] "
				        "[--json] | --forget --all [--json]"
				        : "--pin|--unpin <name>... [--json]");
				return 1;
			}
			break;
		}
		else if (strcmp(a, "--history") == 0)
		{
			action = A_HISTORY;
			i++;
			if (i < argc && strcmp(argv[i], "--json") == 0)
			{
				opt_hist_json = 1;
				i++;
			}
		}
		else if (strcmp(a, "--revive") == 0)
		{
			/* <name> or --all, like --restart */
			action = A_REVIVE;
			i++;
			if (i < argc && strcmp(argv[i], "--all") == 0)
			{
				opt_all = 1;
				i++;
			}
			else if (i < argc && argv[i][0] != '\0' &&
			         argv[i][0] != '-')
			{
				snprintf(session_name, sizeof(session_name),
				         "%s", argv[i]);
				i++;
			}
			else
			{
				fprintf(stderr, "dch: --revive needs a session "
				        "name or --all\n");
				return 1;
			}
		}
		else if (strcmp(a, "--as") == 0)
		{
			i++;
			if (i >= argc || argv[i][0] == '\0' || argv[i][0] == '-')
			{
				fprintf(stderr, "dch: --as needs a session name\n");
				return 1;
			}
			if (refuse_id_name(argv[i]) || refuse_path_name(argv[i]))
				return 2;
			snprintf(opt_as, sizeof(opt_as), "%s", argv[i]);
			i++;
		}
		else if (strcmp(a, "--cancel") == 0)
		{
			opt_cancel = 1;
			i++;
		}
		else if (strcmp(a, "--no-message") == 0)
		{
			opt_nomsg = 1;
			i++;
		}
		else if (strcmp(a, "--include-agents") == 0)
		{
			opt_agents = 1;
			i++;
		}
		else if (strcmp(a, "--codex-drop-provider") == 0)
		{
			cx_drop = 1;
			i++;
		}
		else if (strcmp(a, "--codex-config") == 0)
		{
			i++;
			if (i >= argc || !ctl_codex_cfg_ok(argv[i]) || cx_ncfg >= 16)
			{
				fprintf(stderr, "dch: --codex-config wants at most 16 "
				        "K=V, K of [A-Za-z0-9_.-], at most 1024 bytes, "
				        "no control characters\n");
				return 2;
			}
			cx_cfg[cx_ncfg++] = argv[i++];
		}
		else if (strcmp(a, "--model") == 0 || strcmp(a, "--effort") == 0)
		{
			/* Claude's own lists change: only the shape is checked */
			const char *c = ++i < argc ? argv[i] : "";

			while (*c > ' ' && *c < 0x7f)
				c++;
			if (i >= argc || !argv[i][0] || argv[i][0] == '-' || *c ||
			    c - argv[i] > 128)
			{
				fprintf(stderr, "dch: %s wants one word of at most 128 "
				        "printable characters, not starting with -\n", a);
				return 2;
			}
			*(a[2] == 'm' ? &cl_model : &cl_effort) = argv[i++];
		}
		else if (strcmp(a, "--json") == 0)
		{
			/* --restart, --revive (#047); --say/--stop take it inline */
			opt_json = 1;
			i++;
		}
		else if (strcmp(a, "--ansi") == 0)
		{
			opt_ansi = 1;
			i++;
		}
		else if (strcmp(a, "--cursor") == 0)
		{
			opt_cursor = 1;
			i++;
		}
		else if (strcmp(a, "--recent") == 0)
		{
			/* Optional line count; bare --recent = master default. */
			opt_recent = 0;
			i++;
			if (i < argc && argv[i][0] >= '0' && argv[i][0] <= '9')
			{
				opt_recent = atoi(argv[i]);
				if (opt_recent < 1 || opt_recent > 65535)
				{
					fprintf(stderr, "dch: --recent wants "
					        "1..65535 lines\n");
					return 1;
				}
				i++;
			}
		}
		else if (strcmp(a, "--match") == 0)
		{
			i++;
			if (i >= argc)
			{
				fprintf(stderr,
				        "dch: --match needs a string\n");
				return 1;
			}
			snprintf(opt_match, sizeof(opt_match), "%s", argv[i]);
			i++;
		}
		else if (strcmp(a, "--state") == 0)
		{
			i++;
			if (i >= argc || argv[i][0] == '\0')
			{
				fprintf(stderr,
				        "dch: --state needs a state name\n");
				return 1;
			}
			snprintf(opt_state, sizeof(opt_state), "%s", argv[i]);
			i++;
		}
		else if (strcmp(a, "--timeout") == 0)
		{
			i++;
			if (i >= argc || atoi(argv[i]) < 1)
			{
				fprintf(stderr,
				        "dch: --timeout needs milliseconds\n");
				return 1;
			}
			opt_timeout = atoi(argv[i]);
			i++;
		}
		else if (strcmp(a, "--size") == 0)
		{
			i++;
			if (i >= argc || sscanf(argv[i], "%dx%d",
			    &opt_cols, &opt_rows) != 2 ||
			    opt_cols < 1 || opt_cols > 4096 ||
			    opt_rows < 1 || opt_rows > 4096)
			{
				fprintf(stderr,
				        "dch: --size wants COLSxROWS\n");
				return 1;
			}
			i++;
		}
		else if (strcmp(a, "--env") == 0)
		{
			const char *eq;

			i++;
			if (i >= argc || !(eq = strchr(argv[i], '=')) ||
			    eq == argv[i])
			{
				fprintf(stderr,
				        "dch: --env wants KEY=VAL\n");
				return 1;
			}
			if (spawn_env_n >= SPAWN_ENV_MAX)
			{
				fprintf(stderr,
				        "dch: --env: too many (max %d)\n",
				        SPAWN_ENV_MAX);
				return 1;
			}
			spawn_env[spawn_env_n++] = argv[i];
			i++;
		}
		else if (strcmp(a, "--unset") == 0)
		{
			i++;
			if (i >= argc || !argv[i][0] || strchr(argv[i], '='))
			{
				fprintf(stderr, "dch: --unset wants KEY\n");
				return 1;
			}
			if (spawn_unset_n >= SPAWN_ENV_MAX)
			{
				fprintf(stderr,
				        "dch: --unset: too many (max %d)\n",
				        SPAWN_ENV_MAX);
				return 1;
			}
			spawn_unset[spawn_unset_n++] = argv[i];
			i++;
		}
		else if (strcmp(a, "--") == 0)
		{
			i++;
			break;
		}
		else if (strcmp(a, "--xray") == 0)
		{
			/* xray_main takes it as argv[1] only (spec 3.1) */
			fputs("dch: bad usage: --xray comes first: dch --xray <n> "
			      "--json\n", stderr);
			return 2;
		}
		else if (a[0] == '-' && a[1] != '\0')
		{
			fprintf(stderr, "dch: unknown flag %s\n", a);
			return 1;
		}
		else
			break;
	}

	/* Inner command after flags. argv is already NULL-terminated by libc. */
	int inner_argc = argc - i;
	char **inner_argv = argv + i;

	if (opt_group && action != A_SPAWN && action != A_GROUPSET &&
	    action != A_GROUPRENAME && action != A_ATTACH)
	{
		fprintf(stderr, "dch: --group only works with --spawn or -n\n");
		return 2;
	}
	if (opt_block && dch_block_bad(&spawn_block))
	{
		fprintf(stderr, "dch: %s\n", dch_block_bad(&spawn_block));
		return 2;
	}
	if (opt_cwd && action != A_SPAWN)
	{
		fprintf(stderr, "dch: --cwd only works with --spawn\n");
		return 1;
	}
	if ((cx_drop || cx_ncfg) && action != A_REVIVE &&
	    !(action == A_RESTART && opt_agents))
	{
		fprintf(stderr, "dch: --codex-drop-provider and --codex-config only "
		        "work with --revive and --restart --include-agents\n");
		return 2;
	}
	if ((cl_model || cl_effort) && action != A_REVIVE &&
	    !(action == A_RESTART && opt_agents))
	{
		fprintf(stderr, "dch: --model and --effort only work with --revive "
		        "and --restart --include-agents\n");
		return 2;
	}
	/* Remote control verbs (#114): --host names the host; else a name that
	** is host:name for a known host and no local session's or History
	** record's (#122: a local a:b name stays local, remote hosts off
	** included). */
	if (!attach_only &&
	    (action == A_READ || action == A_SEND || action == A_RUN ||
	     action == A_KEYS || action == A_FOLLOW || action == A_STATUS ||
	     action == A_KILL || action == A_SETALIAS || action == A_DETACH ||
	     action == A_SPAWN || action == A_HISTORY || action == A_REVIVE ||
	     action == A_PIN || action == A_UNPIN || action == A_FORGET ||
	     action == A_STOP || action == A_SAY))
	{
		int remote = remote_host != NULL, k, cn = 0;

		if (!remote && session_name[0])
			remote = name_routes_remote(session_name);
		for (k = 0; !remote && k < say_n; k++)
			remote = name_routes_remote(argv[say_at + k]);
		/* --revive's --env/--unset never leave this host (#466) */
		if (remote && action == A_REVIVE && (spawn_env_n || spawn_unset_n))
		{
			fprintf(stderr, "dch: --env and --unset with --revive are "
			        "local only\n");
			return 2;
		}
		/* --spawn's goes over ctl: remote.c checks create_group (#723) */
		if (remote && opt_group && action != A_SPAWN)
		{
			fprintf(stderr, "dch: --group is local only\n");
			return 2;
		}
		if (remote && opt_block)
		{
			fprintf(stderr, "dch: --block is local only\n");
			return 2;
		}
		if (remote)
		{
			for (k = 1; k < argc; k++)
				if (!cskip[k])
					oargv[cn++] = oargv[k];
			oargv[cn] = NULL;
			return dch_remote_ctl(remote_host, cn, oargv, opt_cwd);
		}
	}
	if (action == A_PUTIMAGE)
	{
		if (remote_host || attach_only || inner_argc > 0)
		{
			fputs("dch: usage: dch --put-image <host> [--json] < file\n",
			      stderr);
			return 1;
		}
		return dch_remote_put_image(put_host, opt_json);
	}
	if (remote_host && !attach_only)
	{
		fprintf(stderr, "dch: --host only works with -a <name> and the "
		        "control verbs\n");
		return 1;
	}
	if (opt_cwd)
	{
		struct stat cst;

		if (stat(opt_cwd, &cst) < 0 || !S_ISDIR(cst.st_mode) ||
		    chdir(opt_cwd) < 0)
		{
			fprintf(stderr, "dch: --cwd: no such directory: %s\n",
			        opt_cwd);
			return 1;
		}
	}
	if (attach_only && inner_argc > 0)
	{
		fprintf(stderr, "dch: -a attaches; it runs no command\n");
		return 1;
	}
	if (opt_withhosts && (action != A_LISTJSON2 || !opt_remote ||
	                      inner_argc > 0))
	{
		fputs("dch: bad usage: dch --ls-json --remote [--follow] "
		      "--with-hosts\n", stderr);
		return 2;
	}
	if (opt_lsfollow && (action != A_LISTJSON2 || inner_argc > 0))
	{
		fputs("dch: bad usage: dch --ls-json [--remote] --follow\n",
		      stderr);
		return 2;
	}
	if (opt_remote && action != A_LISTJSON && action != A_LISTJSON2 &&
	    action != A_LISTRAW && action != A_HISTORY)
	{
		fprintf(stderr, "dch: --remote only works with -ls, -lj, "
		        "--ls-json, --history\n");
		return 1;
	}
	/* --cancel only means something to --respawn; elsewhere it would be
	** silently ignored, so refuse it. */
	if (opt_cancel && action != A_RESPAWN)
	{
		fprintf(stderr, "dch: --cancel only works with --respawn\n");
		return 1;
	}
	if (opt_as[0] && (action != A_REVIVE || opt_all))
	{
		fprintf(stderr, "dch: --as only works with --revive <name>\n");
		return 1;
	}
	if (spawn_unset_n && action != A_REVIVE)
	{
		fprintf(stderr, "dch: --unset only works with --revive\n");
		return 1;
	}
	if (opt_nomsg && action != A_REVIVE)
	{
		fprintf(stderr, "dch: --no-message only works with --revive\n");
		return 1;
	}
	if (opt_agents && action != A_RESTART)
	{
		fprintf(stderr, "dch: --include-agents only works with "
		        "--restart\n");
		return 1;
	}
	if (opt_json && action != A_RESTART && action != A_REVIVE &&
	    action != A_SAY && action != A_VIEW && action != A_STOP &&
	    action != A_PIN && action != A_UNPIN && action != A_FORGET && action != A_GROUPSET &&
	    action != A_GROUPRENAME && action != A_PERFLOG)
	{
		fprintf(stderr, "dch: --json only works with --restart, --revive, "
		        "--say, --view-agent, --stop, --pin, --unpin, --forget, --group-set, --group-rename, --perf-log\n");
		return 1;
	}
	/* clean (--forget --all) never removes a pin; a pin has no force */
	if (force && (action == A_PIN || action == A_UNPIN ||
	              (action == A_FORGET && opt_all)))
	{
		fprintf(stderr, "dch: -f does not work with --pin, --unpin or "
		        "--forget --all\n");
		return 1;
	}

	/* Auto-name only where the action needs a specific session and the
	** caller didn't already supply one. */
	if (session_name[0] == '\0')
	{
		if (action == A_ATTACH ||
		    (action == A_KILL && kill_explicit) ||
		    (action == A_DETACH && kill_explicit))
		{
			auto_name(session_name, sizeof(session_name));
		}
	}

	switch (action)
	{
	case A_AGENT_LIST:
		if (inner_argc)
		{
			fprintf(stderr, "dch: --agent-list takes only optional --json\n");
			return 1;
		}
		return dch_bridge_agent_list(opt_agent_json);
	case A_AGENT_SEND:
		if (!inner_argc)
		{
			fprintf(stderr, "dch: --agent-send needs a non-empty message\n");
			return 1;
		}
		return dch_bridge_agent_send(session_name, inner_argc, inner_argv);
	case A_RESTART:
	{
		struct slist sl = {0};
		int k, rc, bad = 0, did = 0, old = 0, newer = 0;

		if (!opt_all)
		{
			if (!force && master_newer(session_version(session_name)))
			{
				master_print(session_name, -2, 0, opt_json);
				return 1;
			}
			rc = do_restart_verb(session_name,
			                     session_version(session_name)
			                         == NULL, 0);
			master_print(session_name, rc, 0, opt_json);
			if (rc != 0)
				return 1;
			fflush(stdout);
			return opt_agents && restart_agents(force, session_name,
			                                    opt_json) ? 1 : 0;
		}

		/* --all restarts only what is actually stale: a restart is
		** cheap but not free (the app repaints, scrollback in the
		** mirror is dropped), so don't spend it on sessions already
		** serving this binary. -f overrides. */
		list_sessions(&sl);
		for (k = 0; k < sl.n; k++)
		{
			const char *v = session_version(sl.v[k]);

			if (!force && master_newer(v))
			{
				master_print(sl.v[k], -2, 1, opt_json);
				newer++;
				continue;
			}
			if (!force && v && strcmp(v, DCH_VERSION) == 0)
			{
				master_print(sl.v[k], -1, 1, opt_json);
				continue;
			}
			/* No sidecar at all: age unknown — a master that predates
			** live restart looks identical to a current one whose
			** sidecar tmp_cleaner removed. Either way MSG_RESTART risks
			** the full idle timeout before saying nothing, so skip the
			** wait — but only once we know something is actually there;
			** a stale socket file has no sidecar either. */
			rc = do_restart_verb(sl.v[k], v == NULL, 1);
			if (rc == 2)
				continue;	/* dead socket; nothing to do */
			master_print(sl.v[k], rc, 1, opt_json);
			if (rc == 3)
			{
				old++;	/* already explained on stderr */
				continue;
			}
			did++;
			if (rc != 0)
				bad++;
		}
		slist_free(&sl);
		if (!did && !old && !newer && !opt_json)
			printf("all sessions already on dch %s\n", DCH_VERSION);
		else if (!did && !old && !opt_json)
			printf("nothing to restart: %d session%s on a newer dch\n",
			       newer, newer == 1 ? " is" : "s are");
		else if (!did && !opt_json)
			printf("nothing to restart: %d session%s too old\n",
			       old, old == 1 ? " is" : "s are");
		else if (did && newer && !opt_json)
			printf("skipped: %d session%s on a newer dch; -f moves them down\n",
			       newer, newer == 1 ? "" : "s");
		fflush(stdout);
		/* Then the agents, on masters that now speak --respawn. */
		if (opt_agents && restart_agents(force, NULL, opt_json))
			bad++;
		return bad ? 1 : 0;
	}
	case A_LISTRAW:
	{
		struct slist sl = {0};
		list_sessions(&sl);
		load_aliases(&sl);
		load_harness_names(&sl);
		load_codex_names(&sl);
		slist_sort(&sl);
		int k;
		for (k = 0; k < sl.n; k++)
		{
			char row[1300];
			session_display_name(&sl, k, row, sizeof(row));
			puts(row);
		}
		slist_free(&sl);
		/* with --remote, then the other hosts' (#087), escaped: a
		** peer wrote them. Never without: -ls is a local check that
		** scripts (openlid's keep-awake) run often, no network. */
		if (opt_remote)
		{
			struct dch_rrow *rr;
			int n = dch_remote_rows(&rr, 1);
			char en[1100], ea[1100];

			for (k = 0; k < n; k++)
			{
				dch_remote_esc(en, sizeof en, rr[k].name);
				dch_remote_esc(ea, sizeof ea, rr[k].alias);
				if (ea[0])
					printf("%s (%s:%s)%s\n", ea, rr[k].host, en,
					       rr[k].stale ? " [stale]" : "");
				else
					printf("%s:%s%s\n", rr[k].host, en,
					       rr[k].stale ? " [stale]" : "");
			}
			dch_remote_rfree(rr, n);
		}
		return 0;
	}
	case A_LISTJSON2:
	{
		/* Real JSON for agents: names, aliases and harness names
		** quoted by json_quote, so bytes that are not UTF-8 read as
		** U+FFFD instead of breaking the parse. */
		struct slist sl = {0};
		struct dch_rrow *frr = NULL;
		int fn = -1;

		/* --follow (#103): each array is printed here, in a child of
		** the stream's, frr its remote rows */
		if (opt_withhosts)
			dch_remote_with_hosts();
		if (opt_lsfollow &&
		    (fn = dch_remote_follow(opt_remote, &frr)) < 0)
			return fn == -1 ? 0 : 1;
		list_sessions(&sl);
		load_aliases(&sl);
		/* load_harness_names' pass, the records kept for the rows */
		char od[1100];
		long one;

		if (sl.n && claude_sessions_dir(0, od, sizeof od) == 0)
		{
			if (stat(od, &lsr_st) < 0)
				memset(&lsr_st, 0, sizeof lsr_st);
			(void)visit_records_in(od, NULL, lsr_visit, &sl);
		}
		load_codex_names(&sl);
		int k;
		/* Each row's inputs, read in parallel with the rows (ls_prep).
		** The rows share one process scan (proc_tree_keep), taken
		** here before they fork, "shells" too. */
		struct crec_rows cr = { calloc((size_t)sl.n + 1, sizeof *cr.v),
		                        sl.n };
		long (*sz)[4] = cr.v ? calloc((size_t)sl.n + 1, sizeof *sz)
		                     : NULL;
		long *cxs = cr.v ? calloc((size_t)sl.n + 1, sizeof *cxs) : NULL;

		proc_tree_keep = 1;
		sd_pass = 1;
		(void)proc_tree(1, &one, 1);
		/* "cwd" (#115): the session's directory, from its own live
		** history record */
		char hdir[1024];
		int hfd = dch_history_dir(hdir, sizeof hdir, sock_dir, 0) < 0 ? -1
		          : open(hdir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
		                 O_CLOEXEC);
		struct pkgrps gs;	/* "group", "group_manual" (#714) */

		pk_groups(&gs);
		if (opt_withhosts)	/* #954 */
			fputs("{\"sessions\":", stdout);
		putchar('[');
		ls_rows(&sl, &cr, sz, cxs, hfd, &gs);
		k = sl.n;
		for (int gk = 0; gk < gs.n; gk++)	/* k: the remote rows' comma */
			if (gs.g[gk].mode == 1)
				regfree(&gs.g[gk].re);
		proc_tree_keep = 0;
		sd_save();	/* #771 */
		if (hfd >= 0)
			close(hfd);
		if (opt_remote)
		{
			/* the other hosts' (#087): name and alias as the peer
			** sent them, JSON-quoted; "host" tells them apart */
			struct dch_rrow *rr = frr;
			int n = fn >= 0 ? fn : dch_remote_rows(&rr, 1), r;

			for (r = 0; r < n; r++)
			{
				printf("%s{\"name\":", k + r ? "," : "");
				put_json_str(rr[r].name);
				fputs(",\"alias\":", stdout);
				put_json_str(rr[r].alias);
				fputs(",\"host\":", stdout);
				put_json_str(rr[r].host);
				printf(",\"state\":\"%s\",\"stale\":%s",
				       rr[r].state, rr[r].stale ? "true" : "false");
				if (rr[r].more)	/* #952 */
					fputs(rr[r].more, stdout);
				/* only when the host's list says (#677) */
				if (rr[r].agent[0])
					printf(",\"agent\":\"%s\"", rr[r].agent);
				fputs(",\"cwd\":", stdout);
				if (rr[r].cwd[0])
					put_json_str(rr[r].cwd);
				else
					fputs("null", stdout);
				putchar('}');
			}
			dch_remote_rfree(rr, n);
		}
		if (opt_withhosts)
			printf("],\"hosts\":%s}\n", dch_remote_hosts_json());
		else
			puts("]");
		free(cr.v);
		free(sz);
		free(cxs);
		while (nlsr > 0)
			free(lsr[--nlsr].body);
		free(lsr);
		/* #894: the whole call, exec to done; a --follow's arrays not */
		if (!opt_lsfollow)
			pl_end(xr_pf_main, pl_dir(), "ls_json", 0);
		slist_free(&sl);
		return 0;
	}
	case A_LISTJSON:
	{
		/* Machine list: one "name\talias\tactivity_epoch" per line (alias
		** empty when none, epoch 0 when no output yet). Tab-separated, not
		** JSON — no escaping needed since names can't contain tabs and
		** set-alias strips them. */
		struct slist sl = {0};
		list_sessions(&sl);
		load_aliases(&sl);
		int k;
		for (k = 0; k < sl.n; k++)
			printf("%s\t%s\t%ld\n", sl.v[k],
			       sl.alias[k] ? sl.alias[k] : "",
			       activity_epoch(sl.v[k]));
		slist_free(&sl);
		if (opt_remote)
		{
			/* host:name, escaped: no tab or newline gets through */
			struct dch_rrow *rr;
			int n = dch_remote_rows(&rr, 1);
			char en[1100], ea[1100];

			for (k = 0; k < n; k++)
			{
				dch_remote_esc(en, sizeof en, rr[k].name);
				dch_remote_esc(ea, sizeof ea, rr[k].alias);
				printf("%s:%s\t%s\t0\n", rr[k].host, en, ea);
			}
			dch_remote_rfree(rr, n);
		}
		return 0;
	}
	case A_SETALIAS:
	{
		if (session_name[0] == '\0')
		{
			fprintf(stderr, "dch: -m needs a session name\n");
			return 1;
		}
		/* Only a live session: an alias written for a missing one
		** would be inherited by a later session of that name. Same
		** test and wording as -k. */
		char sp[1100];
		struct stat st;
		session_sock_path(session_name, sp, sizeof(sp));
		if (stat(sp, &st) < 0 || !S_ISSOCK(st.st_mode))
		{
			fprintf(stderr, "no session: %s\n", session_name);
			return 1;
		}
		/* Keep aliases single-line and tab-free so -lj stays parseable. */
		for (char *p = alias_arg; *p; p++)
			if (*p == '\t' || *p == '\n' || *p == '\r')
				*p = ' ';
		switch (write_alias(session_name, alias_arg))
		{
		case 0:
			return 0;
		case -2:	/* the shape trimmed, as the listing shows it */
			fputs("dch: name looks like a session_id\n", stderr);
			return 2;
		default:
			return 1;
		}
	}
	case A_LIST:
	{
		char chosen[sizeof session_name];
		int rc;

		pk_remote = 1;
		rc = pick_session("", chosen,
		                  sizeof(chosen), 1);
		if (rc == 0)
		{
			remote_ok = 1;
			snprintf(session_name, sizeof(session_name),
			         "%s", chosen);
			return attach_with_switch(exe, 1, 1, inner_argv,
			                          inner_argc, 1);
		}
		return 0;
	}
	case A_KILL:
	{
		if (!kill_explicit && !forced_name)
		{
			char chosen[sizeof session_name];
			int rc = pick_session("kill session:", chosen,
			                      sizeof(chosen), 0);
			if (rc != 0)
				return 0;
			snprintf(session_name, sizeof(session_name),
			         "%s", chosen);
		}
		return kill_session(session_name);
	}
	case A_RENAME:
		return rename_sessions_interactive();
	case A_KILLALL:
		return kill_all();
	case A_DETACH:
	{
		if (!kill_explicit && !forced_name)
		{
			char chosen[sizeof session_name];
			int rc = pick_session("detach session:", chosen,
			                      sizeof(chosen), 0);
			if (rc != 0)
				return 0;
			snprintf(session_name, sizeof(session_name),
			         "%s", chosen);
		}
		char sp[1100];
		session_sock_path(session_name, sp, sizeof(sp));
		struct stat st;
		if (stat(sp, &st) < 0 || !S_ISSOCK(st.st_mode))
		{
			fprintf(stderr, "no session: %s\n", session_name);
			return 1;
		}
		int n = detach_all_clients_on(sp);
		printf("detached %d client%s of: %s\n",
		       n, n == 1 ? "" : "s", session_name);
		return 0;
	}
	case A_READ:
		if (opt_cursor && opt_recent >= 0)
		{
			fprintf(stderr, "dch: --cursor needs the visible screen; "
			        "not valid with --recent\n");
			return 1;
		}
		return do_read_verb(session_name, opt_ansi, opt_recent,
		                    opt_cursor);
	case A_FOLLOW:
		return do_follow_verb(session_name);
	case A_STATUS:
	{
		char sp[1100];
		struct stat st;
		session_sock_path(session_name, sp, sizeof(sp));
		if (stat(sp, &st) < 0 || !S_ISSOCK(st.st_mode))
		{
			fprintf(stderr, "no session: %s\n", session_name);
			return 1;
		}
		puts(session_state(session_name));
		return 0;
	}
	case A_REPORT:
	{
		char sp[1100], pp[1300];
		struct stat st;
		const char *tok = inner_argc == 1 ? inner_argv[0] : "";
		/* Closed set, rejected at the boundary (herdr-style): an
		** unknown token writes nothing and fails loudly here, so
		** consumers of --status never see a surprise state. */
		if (!valid_state_token(tok) && strcmp(tok, "clear") != 0)
		{
			fprintf(stderr, "dch: --report needs one state: "
			        "working|idle|blocked|done, or `clear`\n");
			return 1;
		}
		session_sock_path(session_name, sp, sizeof(sp));
		if (stat(sp, &st) < 0 || !S_ISSOCK(st.st_mode))
		{
			fprintf(stderr, "no session: %s\n", session_name);
			return 1;
		}
		if (state_file_path(session_name, pp, sizeof(pp)) != 0)
		{
			fprintf(stderr, "no session: %s\n", session_name);
			return 1;
		}
		if (strcmp(tok, "clear") == 0)
		{
			unlink(pp); /* back to the output heuristic */
			return 0;
		}
		/* Atomic replace (write temp + rename): a concurrent --status
		** never reads a torn file; last writer wins, which is the
		** right semantic for ordered harness hooks. */
		char tp[1320];
		size_t tl = strlen(tok);
		snprintf(tp, sizeof(tp), "%s.%d.tmp", pp, (int)getpid());
		int fd = open(tp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
		int wrote = fd >= 0 && write(fd, tok, tl) == (ssize_t)tl;
		if (fd >= 0 && close(fd) != 0)
			wrote = 0;
		if (!wrote || rename(tp, pp) != 0)
		{
			if (fd >= 0)
				unlink(tp);
			fprintf(stderr, "dch: cannot write state for %s\n",
			        session_name);
			return 1;
		}
		return 0;
	}
	case A_META:
	{
		/* Free-form JSON object a program in the session publishes about
		** itself (open PRs, ...); --ls-json passes it through. */
		char sp[1100], mp[1300], tp[1320];
		struct stat st;
		const char *js = inner_argc == 1 ? inner_argv[0] : "";
		size_t n;
		while (*js == ' ')
			js++;
		n = strlen(js);
		while (n && js[n - 1] == ' ')
			n--;
		if (strcmp(js, "clear") != 0 &&
		    (!meta_bytes_ok(js, n) || !dch_json_is_object(js)))
		{
			fprintf(stderr, "dch: --meta needs one single-line JSON "
			        "object (at most %d bytes), or "
			        "`clear`\n", DCH_META_MAX);
			return 1;
		}
		session_sock_path(session_name, sp, sizeof(sp));
		if (stat(sp, &st) < 0 || !S_ISSOCK(st.st_mode) ||
		    meta_file_path(session_name, mp, sizeof(mp)) != 0)
		{
			fprintf(stderr, "no session: %s\n", session_name);
			return 1;
		}
		if (strcmp(js, "clear") == 0)
		{
			unlink(mp);
			return 0;
		}
		/* Unchanged content is a no-op, so meta_epoch (the mtime) stays
		** the time the content last changed and writers may re-push
		** freely. */
		{
			long ep;
			const char *cur = session_meta(session_name, &ep);
			if (cur && strlen(cur) == n && memcmp(cur, js, n) == 0)
				return 0;
		}
		/* Atomic replace, as for --report: readers never see a torn
		** object; last writer wins. */
		snprintf(tp, sizeof(tp), "%s.%d.tmp", mp, (int)getpid());
		int fd = open(tp, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600);
		int wrote = fd >= 0 && write(fd, js, n) == (ssize_t)n;
		if (fd >= 0 && close(fd) != 0)
			wrote = 0;
		if (!wrote || rename(tp, mp) != 0)
		{
			if (fd >= 0)
				unlink(tp);
			fprintf(stderr, "dch: cannot write meta for %s\n",
			        session_name);
			return 1;
		}
		return 0;
	}
	case A_WAIT:
		if (opt_state[0] != '\0')
		{
			/* State wait: poll the sidecar-backed state every 100ms
			** (herdr's cadence). --state takes a comma list and
			** matches any of it, e.g. --state idle,blocked,done =
			** "the turn is over". Works in both variants (no mirror
			** needed). The session must exist on every poll — a
			** killed session ends the wait with "no session"
			** instead of burning the timeout. */
			char sp[1100];
			struct stat st;
			struct timeval w0, wn;
			int ntok = 0, t;
			char *want[8], *tok, *rest;
			for (tok = strtok_r(opt_state, ",", &rest);
			     tok && ntok < 8;
			     tok = strtok_r(NULL, ",", &rest))
			{
				/* "active" is the v1.3 name for the busy
				** state; map it in the compare, not just the
				** validator, or waiters on it never fire. */
				if (strcmp(tok, "active") == 0)
					tok = (char *)"working";
				else if (!valid_state_token(tok))
				{
					fprintf(stderr, "dch: --state wants "
					        "active|working|idle|blocked|"
					        "done (comma list ok)\n");
					return 1;
				}
				want[ntok++] = tok;
			}
			if (ntok == 0)
			{
				fprintf(stderr,
				        "dch: --state needs a state name\n");
				return 1;
			}
			gettimeofday(&w0, NULL);
			for (;;)
			{
				session_sock_path(session_name, sp,
				                  sizeof(sp));
				if (stat(sp, &st) < 0 || !S_ISSOCK(st.st_mode))
				{
					fprintf(stderr, "no session: %s\n",
					        session_name);
					return 1;
				}
				const char *cur =
				    session_state(session_name);
				for (t = 0; t < ntok; t++)
					if (strcmp(cur, want[t]) == 0)
					{
						puts(cur);
						return 0;
					}
				/* wall-clock, not loop-count: detection
				** adds up to DET_DEADLINE_MS per poll and a
				** fixed increment would blow the budget */
				gettimeofday(&wn, NULL);
				if ((wn.tv_sec - w0.tv_sec) * 1000 +
				    (wn.tv_usec - w0.tv_usec) / 1000 >=
				    opt_timeout)
					return 2;
				poll(NULL, 0, 100);
			}
		}
		if (opt_match[0] == '\0')
		{
			fprintf(stderr,
			        "dch: --wait needs --match or --state\n");
			return 1;
		}
		return do_wait_verb(session_name, opt_match, opt_timeout);
	case A_KEYS:
		return do_keys_verb(session_name, inner_argv, inner_argc);
	case A_RESPAWN:
		if (opt_cancel && inner_argc)
		{
			fprintf(stderr, "dch: --respawn --cancel takes no "
			        "command\n");
			return 1;
		}
		return do_respawn_verb(session_name, inner_argv, inner_argc,
		                       opt_cancel);
	case A_CMD:
		return do_cmd_verb(session_name);
	case A_PASSIVE:
		return do_passive_verb(session_name, opt_pid, opt_passive);
	case A_SEND:
		return do_send_verb(session_name, inner_argv, inner_argc, 0);
	case A_RUN:
		return do_run_verb(session_name, inner_argv, inner_argc);
	case A_HISTORY:
		return do_history_verb(opt_hist_json, opt_remote);
	case A_PUTIMAGE:
		return 1;	/* ran above */
	case A_PERFLOG:
		return perf_log_verb(opt_json);
	case A_SAY:
	{
		int rc = do_say_verb(opt_all ? NULL : argv + say_at, say_n,
		                     inner_argv, inner_argc, opt_json);
		char sp[1100];
		struct stat st;

		/* #894: one live local session's ring, else the machine's */
		if (pl_slow(xr_pf_main))
		{
			if (!opt_all && say_n == 1)
				session_sock_path(argv[say_at], sp, sizeof sp);
			pl_end(xr_pf_main, !opt_all && say_n == 1 &&
			       stat(sp, &st) == 0 && S_ISSOCK(st.st_mode) ? sp
			       : pl_dir(), "say", 0);
		}
		return rc;
	}
	case A_VIEW:
		return do_view_agent_verb(argv[say_at], argv[say_at + 1],
		                          opt_json);
	case A_STOP:
		return do_stop_verb(opt_all ? NULL : argv + say_at, say_n,
		                    opt_json);
	case A_PIN:
	case A_UNPIN:
	case A_FORGET:
		return do_pin_verb(opt_all ? NULL : argv + say_at, say_n,
		                   action == A_PIN ? HV_PIN : action == A_UNPIN
		                   ? HV_UNPIN : HV_FORGET, force, opt_json);
	case A_GROUPSET:
		return do_group_set_verb(session_name, opt_gauto ? NULL : opt_group,
		                         opt_json);
	case A_GROUPRENAME:
		return do_group_rename_verb(session_name, opt_group, opt_json);
	case A_REVIVE:
	case A_SPAWN:
	{
		if (opt_cols == 0)
		{
			/* Headless spawn: caller's env is the best size hint. */
			const char *c = getenv("COLUMNS"), *l = getenv("LINES");

			opt_cols = c ? atoi(c) : 0;
			opt_rows = l ? atoi(l) : 0;
			if (opt_cols < 1 || opt_cols > 4096 ||
			    opt_rows < 1 || opt_rows > 4096)
			{
				opt_cols = 80;
				opt_rows = 24;
			}
		}
		if (action == A_REVIVE)
			return do_revive_verb(exe, session_name,
			                      opt_as[0] ? opt_as : NULL, opt_all,
			                      opt_cols, opt_rows, opt_json, opt_nomsg);
		if (opt_group)
		{
			/* #714: an unknown group spawns nothing */
			char gn[sizeof ((struct pkgrp *)0)->name];
			int k;

			if (dch_group_lookup(opt_group, gn, sizeof gn) < 0)
			{
				fprintf(stderr, "dch: --group: no group %s in the config "
				        "(no_group)\n", opt_group);
				return 1;
			}
			if ((k = do_spawn_verb(exe, session_name, opt_cols, opt_rows,
			                       inner_argv, inner_argc, 0)) != 0)
				return k;
			if (group_manual_put(session_name, gn) < 0)
			{
				fprintf(stderr, "dch: --group: %s\n", strerror(errno));
				return 1;
			}
			return 0;
		}
		return do_spawn_verb(exe, session_name, opt_cols, opt_rows,
		                     inner_argv, inner_argc, 0);
	}
	case A_ATTACH:
		/* #723: dch serve's create; ignored when the name attaches */
		if (opt_group && (remote_host || name_is_remote(session_name)))
		{
			fprintf(stderr, "dch: --group is local only\n");
			return 2;
		}
		if (opt_group && dch_group_lookup(opt_group, attach_group,
		                                  sizeof attach_group) < 0)
		{
			fprintf(stderr, "dch: --group: no group %s in the config "
			        "(no_group)\n", opt_group);
			return 1;
		}
		return attach_with_switch(exe, forced_name, force,
		                          inner_argv, inner_argc, 0);
	}
	return 0;
}
