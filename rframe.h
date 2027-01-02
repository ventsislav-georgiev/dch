/*
** Remote frames (Prosper's protocol 1.0): what dch serve (serve.c) and the
** dch client for remote hosts (remote.c) share. rframe.c. Spec:
** ventsislav-georgiev/prosper docs/protocol/remote-frames.md.
*/
#ifndef DCH_RFRAME_H
#define DCH_RFRAME_H

#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include "bridge.h"

#define RF_HDR 5		/* type, then a u32 big-endian length */
#define RF_GUARD (256u << 20)	/* spec receive guard: a longer length closes */
#define RF_SEND_MAX (8u << 20)	/* spec send limit, the phone's maxFrame */
/* Our guard for the frames we buffer whole: the JSON control requests of
** the core subset, none of which needs more than a few hundred bytes. 0x10
** streams into the pty and every other type streams to nowhere, so no frame
** is ever held whole past this, whatever its length (up to RF_GUARD). */
#define RF_CTRL_MAX 65536
/* The client's guard for a server reply held whole (0x11 list, 0x18 hello,
** 0x12, 0x13, 0x14): a list of thousands of sessions. A server may send up
** to RF_SEND_MAX; past this one the client drops the host.
** ponytail: 1 MiB, raise toward RF_SEND_MAX if a real list ever nears it. */
#define RF_LIST_MAX (1u << 20)
#define SB_LIMIT (16u << 20)	/* any one growable buffer */
#define NODE_ID_MAX 64		/* a tailcfg.StableNodeID; longer is junk */
#define NAME_CAP 255		/* a session name a peer may send */
/* 0x35 (#339), a client's: the user looks at a view over this attach, so
** the master answers queries as with no client, the stream stays up. Empty;
** the next 0x07 ends it. A serve before it streams it to nowhere. */
#define RF_VIEW 0x35
/* Kept for Prosper, between its Mac app and its iPhone app only: 0x36, 0x37
** and, for web pages on the phone, 0x39 to 0x3b. dch never sends one and
** drops one it gets, as any type it does not know; give no frame of ours
** these numbers. */
/* 0x38 (#962, "ctl-stdin" in ops), a client's: bytes for the verb the last
** 0x30 runs, at most RF_CTRL_MAX a frame. That 0x30 has "stdin":N, and
** exactly N bytes follow it; only a 0x34 may come in between. With no verb
** running, or after its cut, one is dropped (serve.c). */
#define RF_STDIN 0x38
#define DASH_MSG "a session name starting with - can't be passed to dch"

enum { RF_NEED, RF_FRAME, RF_CHUNK, RF_CLOSE };

struct rf_state
{
	uint32_t left;		/* payload bytes still to come, streamed frame */
	unsigned char type;	/* its type */
	unsigned char from_server;	/* set: parse a server's frames */
};

struct rf_frame
{
	unsigned char type;
	const unsigned char *data;
	size_t len;
	int end;		/* the frame is complete with this piece */
};

int rf_parse(struct rf_state *st, const unsigned char *b, size_t n,
             size_t room, struct rf_frame *f, size_t *used);

struct sb
{
	char *p;
	size_t n, cap;
	int bad;		/* out of memory or past its limit */
	size_t lim;		/* set before the first byte; 0: SB_LIMIT */
};

int sb_room(struct sb *b, size_t k);
void sb_add(struct sb *b, const void *d, size_t k);
void sb_s(struct sb *b, const char *s);
void sb_q(struct sb *b, const char *s);
void sb_ll(struct sb *b, long long v);

int tok_int(const struct json_parser *jp, int t, long long *v);
int jstr(const struct json_parser *jp, int obj, const char *key, char *out,
         size_t cap);
int jint(const struct json_parser *jp, int obj, const char *key,
         long long *v);
int jcont(const struct json_parser *jp, int obj, const char *key,
          enum json_kind kind);
int jnull(const struct json_parser *jp, int obj, const char *key);
int jbool(const struct json_parser *jp, int obj, const char *key);
void cut_scalars(char *s, size_t max);
void sb_block(struct sb *b, const char *key, const struct json_parser *jp,
              int obj);
void sb_reason(struct sb *b, const char *key, const struct json_parser *jp,
               int obj);
void sb_usage(struct sb *b, const char *key, const struct json_parser *jp,
              int obj);
int jnode(const struct json_parser *jp, int obj, const char *key, char *out);
int has_tags(const struct json_parser *jp, int obj);
int status_self(const char *js, long long *uid, char *node, int *tagged);
int whois_user(const char *js, long long *uid, char *node, char *login,
               size_t lcap, int *tagged);

extern volatile sig_atomic_t g_stop;	/* set: subprocesses are cut short */
long long now_ms(void);
int utf8_at(const unsigned char *s, unsigned *cp);
int cp_ctl(unsigned cp);
void logsafe(char *out, size_t cap, const char *s);
void copy_str(char *dst, size_t cap, const char *src);

int cloexec(int fd);
int nonblock(int fd);
int pipe_ce(int p[2]);
void exec_prep(void);
char *ctl_text_read(int fd, char b[257], int ms);
char *ctl_text_readn(int fd, char *b, size_t max, int ms);
int rf_run(char *const argv[], char **out, size_t *outn, size_t cap,
           char *err, size_t errcap, int timeout_ms);

/* ctl (remote frames 1.1, #114): the dch verbs dch serve runs for a 0x30,
** one allowlist (rframe.c) that the server refuses by and the clients check
** before they send. ctl_check: the CTL_* flags of argv[0..argc) (dch's argv
** without the program, host-local names), each element's CK_* in kind[argc];
** or -1 with why in why[cap]. Pure. */
#define CTL_CREATE 1		/* needs "create" in ops (--allow-create) */
#define CTL_LONG 2		/* the 660 s timeout, not 60 s */
#define CTL_MS 60000		/* a ctl's timeout (#114); a client waits on a
				** silent host this long and RM_ATTACH_MS */
#define CTL_FOREVER 4		/* no timeout (--follow) */
#define CTL_NOCAP 32		/* no output cap (--xray --follow, 4.4) */
#define CTL_GROUP 64		/* --spawn --group: needs "create_group" (#723) */
#define CTL_MANAGE 128		/* needs "ctl-manage" in ops (#960) */
#define CTL_FINISH 256		/* cut, it still ends at its own safe point: no
				** SIGKILL 2 s after a timeout, none when serve
				** stops (#960) */
#define CTL_STDIN 1024		/* takes "stdin":N and 0x38 frames (#962) */
#define CTL_FILES 2048		/* needs "ctl-files" in ops (#963) */
#define CTL_TAIL 4096		/* needs "ctl-tail" in ops (#969) */
#define CTL_PUT 8192		/* needs "ctl-put" in ops (#967) */
#define CTL_GROUPS 16384	/* needs "ctl-groups" in ops, a Prosper's; dch
				** serve has it never (#975) */
#define CTL_TELL 32768		/* needs "ctl-tell" in ops (#979) */
#define CTL_RECENT 65536	/* needs "xray-recent" in ops (#982) */
#define CTL_INTERRUPT 131072	/* needs "ctl-interrupt" in ops (#981) */
#define CTL_DIRS 262144		/* needs "ctl-dirs" in ops, there only with
				** --allow-create (#987) */
#define CTL_SAYIN 524288	/* needs "ctl-say-stdin" in ops (#997) */
#define CTL_MODEL 1048576	/* needs "ctl-revive-model" in ops (#997) */
#define CTL_BLOCK 2097152	/* needs "ctl-block" in ops (#1000) */
#define CTL_BLOCK_ACT 4194304	/* ...and "ctl-block-act" in its place */
#define BLOCK_LINK_S 45		/* one --block wait over a host, at most */
#define CTL_ARGV_MAX 1024
enum { CK_VERB = 1, CK_FLAG, CK_VALUE, CK_NAME, CK_TEXT };
/* nin: the request's "stdin" N, CTL_IN_NONE without one, CTL_IN_LATER for a
** client that has not read its stdin yet (never for a peer's request). */
#define CTL_IN_NONE (-1)
#define CTL_IN_LATER (-2)
int ctl_check(int argc, char *const argv[], long long nin,
              unsigned char *kind, char *why, size_t cap);
int ctl_known(const char *verb);
/* s is 1 to 18 digits and nothing else, lo to hi: 1 and *v, or 0. */
int ctl_num(const char *s, long long lo, long long hi, long long *v);
/* --say-stdin's text (#962), at most SAY_IN_MAX bytes of stdin;
** say_clean: any text dch types, cleaned in place (#970) */
#define SAY_IN_MAX 262144
size_t say_clean(char *t);
char *say_in_read(size_t *n, size_t *raw, const char **why);
size_t say_in_cut(const char *b, size_t n);
const char *say_lead(const char *t);
int say_empty(const char *t);
#define PUT_MAX (32u << 20)	/* --put-image's and --put-file's bytes, at most */
ssize_t put_stdin(unsigned char *b, size_t cap);
/* --put-file (#967), the client's part and the host's. put_words: the
** command line's words as the ctl's argv (no host in it) in av, the host in
** *host, NULL without one: 0, or -1 for bad usage. put_no: the JSON answer
** of a failure on stdout; 1. put_in_read: stdin whole, malloc'd, 1 to
** PUT_MAX bytes and as many as len says when set, or NULL after put_no. */
int put_name_ok(const char *s);
int put_words(int argc, char **argv, char *av[4], const char **host);
int put_no(const char *code, const char *msg);
unsigned char *put_in_read(size_t *n, const char *len);
/* #696: s is a --codex-config K=V: K of [A-Za-z0-9_.-]+, '=', at most
** 1024 bytes, no control character. 1 or 0. */
int ctl_codex_cfg_ok(const char *s);
/* --model's or --effort's value (#922): one word of 1 to 128 printable
** ASCII characters, no leading '-'. 1 or 0. */
int ctl_model_ok(const char *s);
/* X-ray's value rules (spec #832 3.1), one copy for dch --xray and the ctl
** allowlist: --scope's enum; a --chapter anchor, [A-Za-z0-9:_.-]{1,128};
** --budget-ms as ASCII digits only (no sign, no 0x, no wrap), its value
** 50..300, else -1. */
int xray_scope_ok(const char *s);
int xray_anchor_ok(const char *s);
int xray_budget(const char *s);
int xray_search_ok(const char *s);
#define XRAY_ANSWER_MAX 4000	/* --answer's text, bytes (#692) */
int xray_qid_ok(const char *s);
int xray_answer_ok(const char *s);
int xray_notify_ok(const char *s);
/* --tell (#979): its text, a --answer text with another limit; its id and
** kind are xray_qid_ok. tell_read: stdin to its end within ms, less one LF
** at its end, into b: b, or NULL for a text it does not take; *raw: the
** bytes that came in. */
#define TELL_MAX 12000
#define TELL_IN_MS 5000
int tell_text_ok(const char *s);
char *tell_read(char b[TELL_MAX + 2], size_t *raw, int ms);
#define TELL_BAD "bad text: 1 to 12000 bytes of UTF-8, no control character " \
                 "but LF and tab"
#define XRAY_NOTIFY_BAD "bad notify: 1 to 64 of A-Z a-z 0-9 . _ -, not " \
                        "starting with -"
#define XRAY_QID_BAD "bad qid: 1 to 32 of A-Z a-z 0-9 . _ -, not starting " \
                     "with -"
#define XRAY_ANSWER_BAD "bad answer: 1 to 4000 bytes of UTF-8, no control " \
                        "character but LF and tab"

long long xray_since(const char *s, long long now);
#define XRAY_SINCE_BAD "bad since: epoch seconds, 2026-11-19T10:00:00Z " \
                       "(UTC) or <N>m, <N>h, <N>d"
int name_ok(const char *s);
/* s is UTF-8, at most max characters, none a control as name_ok has them. */
int text_ok(const char *s, int max);

extern char g_ts[];	/* the tailscale CLI, after ts_find; "" none */
void ts_find(void);
int ts_ms(void);
int ts_run(char *a1, char *a2, char *a3, char *a4, char **out, size_t cap);

#endif
