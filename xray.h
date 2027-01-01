/*
 * xray.h - the X-ray engine's one-shot half (#120, XR1b): `dch --xray <n>
 * --json` chapters for Claude transcripts and shell rings.
 *
 * Pure engine: no sockets, no master, no dch.c state. It runs only in the
 * querying process (K3); master.o links none of it. dch.c resolves the
 * session and fetches the ring; this file decodes, builds chapters and
 * prints the schema-1 object (spec #832 v3.2.1 sections 3.2, 5.3, 7.1-7.3,
 * 8.1).
 */
#ifndef DCH_XRAY_H
#define DCH_XRAY_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/stat.h>

#define XR_TITLE_MAX   120		/* scalars (3.2, ruling R3) */
#define XR_CHAPTERS    5000		/* 13.2 item 6: the newest kept */
#define XR_SUMMARIES   (256u << 10)	/* #192: summary bytes held (3.8) */
#define XR_RESPONSE    2048		/* #296: a response's bytes; a longer one
					** keeps its first and last half (#451) */
#define XR_RESPONSES   (2u << 20)	/* #296: response bytes held */
#define XR_HEAD_RANGE  (16ull << 20)	/* 3.8 per-file range: head ... */
#define XR_TAIL_RANGE  (256ull << 20)	/* ... plus the newest 256 MB */
#define XR_CHUNK       (1u << 20)	/* read size (QA 1.44 LOW-8: 4 MiB
				** put a near-cap query over 16 MB) */
#define XR_LINE_MAX    (1u << 20)	/* longer lines are one failed step */
#define XR_LINE_TOKENS 100000		/* so are lines of more JSON tokens
					** (about 20 B each: 3.8's 16 MB) */
#define XR_OUT_MAX     (4u << 20)	/* the --json object cap */
#define XR_PENDING     256		/* open tool calls, Prosper's bound */
#define XR_PATH_MAX    1024		/* config_dir and cwd bound (8.1) */
#define XR_FILES       64		/* 3.8: files per --ref */
#define XR_BYTES       (1ull << 30)	/* 3.8: bytes read per --ref */
#define XR_WALL_MS     10000		/* 3.8: --ref --full's wall time */
#define XR_CWD_BACK    (16ull << 20)	/* #333: light's walk back to a cwd */

/* The limits above as the code reads them. Only fuzz_xray and dch's
** DCH_XRAY_CAPS (tests) lower them, so a small input reaches every cap;
** never above the defaults (the buffers are sized by the macros). */
struct xr_limits
{
	uint64_t head, tail;		/* XR_HEAD_RANGE, XR_TAIL_RANGE */
	size_t chunk, line, out;	/* XR_CHUNK, XR_LINE_MAX, XR_OUT_MAX */
	uint64_t files, bytes;		/* XR_FILES, XR_BYTES */
	long long ms;			/* XR_WALL_MS */
	uint64_t cwd;			/* XR_CWD_BACK */
};
extern struct xr_limits xr_lim;
extern int xr_noclock;	/* tests only: DCH_XRAY_NOCLOCK, light --ref past its budget, held to --full's XR_WALL_MS, its git and gh to XR_GIT_MS (#953) */
extern int xr_noskip;	/* tests only: light --ref decodes every window (#293) */
extern unsigned long xr_skipped;	/* light --ref windows not decoded (a test seam) */

/* One chapter (3.2). at < 0 prints null. */
struct xr_chapter
{
	uint64_t offset;
	long long at;
	char anchor[40];
	char title[XR_TITLE_MAX * 4 + 1];
	const char *kind;		/* "prompt", "command", "compact" */
	int partial, error;
	int harness;			/* "auto": the prompt is harness text (#192) */
	int guess;			/* #326: opened by a prompt after steps
					** only a decoder that starts mid-file
					** may take (a thread's first block, a
					** result whose call is older): the full
					** decode may have merged it */
	char *summary;			/* its <summary>, else <event>: "" for none
					** (never NULL from the engine); held out of
					** line so the ring costs no more (3.8) */
	/* #296, Claude Code's Focus view: the turn's last assistant text
	** after its last tool result: whole up to XR_RESPONSE bytes, else its
	** first and last XR_RESPONSE / 2 (cut on a character) with a "\n…\n"
	** between (#451), response_cut the scalars left out; from the record
	** at response_offset; NULL while the turn runs, or given up past
	** XR_RESPONSES held (responded stays) */
	char *response;
	uint64_t response_offset;
	size_t response_cut;
	int responded;
	int cont;			/* #615: the next chapter is a prompt
					** delivered into this one's running turn
					** (queued_command): with no response of
					** its own it shows the turn's */
	char *tools;			/* the turn's tool line, or NULL */
	char *peer;			/* #359: another agent sent the prompt:
					** its name as a title ("" for none),
					** else NULL */
	/* #978: the prompt is the operator's, told with dch --tell: "<id>
	** <kind>", else NULL; and the first main-thread assistant text after
	** it, cut as response is (reply_cut: the scalars left out), from the
	** record at reply_offset (0: none); reply is NULL too once given up
	** past XR_RESPONSES held */
	char *tell, *reply;
	uint64_t reply_offset;
	size_t reply_cut;
	/* #994: the summarized thinking a tool call or the turn's end followed
	** while the message still waited for a text: an answer only the
	** terminal shows. Cut, held and given up as reply is */
	char *reply_summary;
	uint64_t reply_summary_offset;
	size_t reply_summary_cut;
};

/* The newest XR_CHAPTERS, oldest first from `start` (a ring). `total`
** counts every chapter started, so total - n were dropped. */
struct xr_chapters
{
	struct xr_chapter *v;
	size_t start, n;
	uint64_t total;
	size_t sumheld;			/* summary bytes held, <= XR_SUMMARIES:
					** past it the oldest give theirs up */
	uint64_t sumord;		/* no chapter before this ord has one */
	size_t resheld;			/* response and reply bytes held, <=
					** XR_RESPONSES */
	uint64_t resord;		/* no chapter before this ord holds one */
};
void xr_chapters_free(struct xr_chapters *c);
const struct xr_chapter *xr_chapter_at(const struct xr_chapters *c,
                                       size_t i);

/* Bytes of a continuation scalar at s: combining mark (0300, 1AB0, 1DC0,
** 20D0 incl. keycap, FE20 blocks), ZWJ, variation selector, skin tone;
** else 0 (#488, #495). */
size_t xr_u8_cont(const char *s, size_t n);
/* 4 when the regional indicator at l+lo is the second of a flag pair, so a
** cut steps past it; else 0 (#495). */
size_t xr_ri2(const char *l, size_t lo, size_t s);

/* ---- identity (3.1) ---------------------------------------------------- */
/* A live shell's session_id: "m" + 16 lowercase hex, nothing else. Also the
** name rule (INFO-2): no create path takes a name of this shape. */
int xr_id_shaped(const char *s);
/* The first n bytes of a label, ASCII whitespace trimmed as the listing
** shows it, are id-shaped in any case (INFO-2: the name rule, aliases). */
int xr_label_id_shaped(const char *s, size_t n);
/* 3.1's Claude UUID form: 36 chars of [0-9a-f-]. */
int xr_uuid_form(const char *s);
/* 8-4-4-4-12 lowercase-or-upper hex: the shape a path join may take. */
int xr_uuid_shaped(const char *s);
/* A History record name: "<file>.json", one segment, no '/', no "..". */
int xr_record_form(const char *s);

/* ---- the open seam (8.1) ----------------------------------------------- */
/* O_RDONLY|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC, fstat S_ISREG and the lookup's
** (st_dev, st_ino), else closed unread; then F_NOCACHE / FADV_DONTNEED.
** The fd, or -1. Every call is counted (and traced, with no path). */
int xr_seam_open(const char *path, const struct stat *want);
extern unsigned long xr_seam_opened, xr_seam_refused;

/* <cfg>/projects/<one dir>/<sid>.jsonl, 7.2's checks: cfg absolute, no
** "..", <= 1024 bytes; sid uuid-shaped; one names-only readdir; an lstat per
** entry; exactly one regular hit. 0 with path, st and project (the dir
** name) filled, else -1. */
int xr_config_ok(const char *cfg);
int xr_claude_lookup(const char *cfg, const char *sid, char *path,
                     size_t pathsz, struct stat *st, char *project,
                     size_t projectsz);
/* 1: the lookups that follow (one batch, #851) list <cfg>/projects' dirs
** once and lstat only <dir>/<sid>.jsonl per lookup; 0 ends the batch. */
void xr_claude_lookup_keep(int on);

/* ---- refs (XR2a, #135): grammar, normalization, definitions ------------ */
#define XR_KEY_MAX     1024		/* bytes of normalized text; a longer
					** candidate is no ref */
#define XR_KEYS        2700		/* index keys (3.2), the rest counted */
/* ... in a room per kind, XR_TICKET..XR_TERM, XR_KEYS in all (#262), then
** one for #460's name and bold terms: their one-off candidates never push
** a backticked or identifier term out */
#define XR_ROOMS       { 300, 400, 500, 250, 350, 200, 400, 300 }
#define XR_SPANS       128		/* mentions per entry (3.8) */
#define XR_DEFS        8		/* definitions per entry (3.8) */
#define XR_TEXT_CAP    6000		/* scalars: prose clips (v2.1 3.1) */
#define XR_ENT_TAIL    3000		/* scalars: a prose entry over XR_TEXT_CAP +
					** XR_ENT_TAIL keeps its first XR_TEXT_CAP
					** and last XR_ENT_TAIL (#451) */
#define XR_REFS_CAP    XR_LINE_MAX	/* scalars: a prose block's ref scan,
					** the whole block (#451), bounded */
#define XR_OUTPUT_CAP  3000		/* scalars: tool output clips */
#define XR_FIELD_CAP   240		/* scalars: card fields, search rows */
#define XR_CALLS       512		/* the tool_use ring (3.8) */
#define XR_BASH_MAX    4096		/* a Bash command kept in the ring */
#define XR_PASSAGE     600		/* scalars */
#define XR_D2_MAX      (256u << 10)	/* D2's JSON bound */
#define XR_SH_LINE     (64u << 10)	/* a WRAP-joined shell line (3.8) */

/* XR_TERM (#458): a backticked span or a 2+ part CONST_CASE / snake_case
** identifier, in prose only (XR_TERMS); #460: also a capitalised word not
** at a sentence start (rule 'N') and a short **bold** phrase (rule 'B'),
** listed once they recur in 2+ turns */
enum { XR_TICKET, XR_ISSUE, XR_PULL, XR_COMMIT, XR_FILE, XR_URL, XR_TERM,
       XR_SHAPES };
extern const char *const xr_shape_name[];

/* Grammar contexts (v2.1 2.4): plain prose (user text: fences and inline
** code spans found by the small scanner), Markdown prose (assistant text:
** the same, plus already-linked labels), a tool field (code: U, R, S and
** F-with-a-line anywhere), and prose with no code scan (the D3 command). */
enum { XR_PROSE, XR_MD, XR_CODE, XR_PLAIN };
#define XR_TERMS       0x10	/* | XR_PROSE or XR_MD: terms too (#458) */

/* One ref span: bytes [s, e) of the text, its rule letter, shape, and key
** "<shape>:<normalized text>" (text = key + its shape name + 1). full: a
** commit's hex as written, lowercase; "" otherwise. */
struct xr_span
{
	size_t s, e;
	int shape;
	char rule;
	char key[XR_KEY_MAX + 16];
	char full[41];
};
const char *xr_span_text(const struct xr_span *sp);
/* Every span of s[0..n) in context `mode`, in order, to fn (nonzero stops);
** cwd absolute or NULL, for file keys (2.5). The span count. */
typedef int (*xr_span_fn)(void *ctx, const struct xr_span *sp);
size_t xr_grammar(const char *s, size_t n, int mode, const char *cwd,
                  xr_span_fn fn, void *ctx);
/* --ref's parse (3.1): the grammar in prose context finds exactly one span
** covering the whole trimmed text. 1 with *out, else 0. */
int xr_ref_parse(const char *text, const char *cwd, struct xr_span *out);
/* text trimmed as xr_ref_parse reads it, into out[cap] (cut to fit): the ref
** as written (define_command's argv and DCH_REF, #411). */
void xr_ref_written(const char *text, char *out, size_t cap);
/* s[n] (n > 0) starts with a control (C0, DEL, C1) or a bidi control
** (U+061C, U+200E, U+200F, U+2028-U+202E, U+2066-U+2069): its byte length,
** else 0. */
size_t xr_ctl_at(const char *s, size_t n);
/* #515: a fetch's output's page title (its HTML head's <title>, else, when
** md, its first "# " heading outside fences), clean, within XR_FETCH_TITLE
** bytes; "" for none. outsz must exceed XR_FETCH_TITLE. */
#define XR_FETCH_TITLE 120
void xr_fetch_title(const char *s, size_t n, int md, char *out, size_t outsz);
/* --ref's value rule (3.1): 1..256 bytes of UTF-8, no C0, DEL, C1 or bidi
** control. */
int xr_ref_ok(const char *text);

/* What the decoders hand a refs consumer: one mention, or one definition
** (title set). line/ll: the text the span is in, its span at sp->s..sp->e;
** off: the JSONL line's byte offset, or the shell record's seq; unit: the
** counting unit (a shell block, or a row without marks; a Claude mention is
** its own unit); chapter: the anchor, or NULL. */
struct xr_hit
{
	const struct xr_span *sp;
	const char *line;
	size_t ll;
	uint64_t off, unit, row;
	long long at;
	const char *chapter;
	uint64_t turn;		/* the chapter's prompt number (#478), 0 unknown */
	const char *ttitle;	/* #479: that chapter's title, NULL unknown */
	const char *who, *tool;	/* a Claude mention's speaker, else NULL */
	const char *read;	/* #517: the read-type call whose output it is in */
	const char *cwd;	/* #624: the session's cwd then, NULL unknown */
	const char *title, *passage, *rule;	/* a definition */
};
struct xr_sink
{
	void (*hit)(void *ctx, const struct xr_hit *h);
	void *ctx;
};

/* The index (3.2's refs): every key, counted, defined, titled. It lives in
** the querying process exactly as long as its query (K3); xr_index_live
** counts the ones not yet freed (a test seam). */
struct xr_index;
struct xr_index *xr_index_new(void);
void xr_index_free(struct xr_index *x);
extern unsigned long xr_index_live;
void xr_index_sink(struct xr_index *x, struct xr_sink *k);
/* per_row: a shell without marks counts rows, not blocks (7.3) */
void xr_index_per_row(struct xr_index *x, int per_row);
size_t xr_index_keys(const struct xr_index *x);

/* --ref (3.4): one key's NDJSON lines (first, definition, mention, tally,
** progress, done), all under xr_lim.out with room kept for the tally and
** done. */
long long xr_now_ms(void);	/* CLOCK_MONOTONIC */
struct xr_scan;
struct xr_scan *xr_scan_new(FILE *f, const char *key, const char *session,
                            const char *project, int live, int full,
                            int shell, int budget, long long t0);
void xr_scan_free(struct xr_scan *x);
void xr_scan_sink(struct xr_scan *x, struct xr_sink *k);
/* line 1, before any record is read */
int xr_scan_first(struct xr_scan *x, const char *session_id, int shape,
                  const char *text);
/* --scope (3.4), before xr_scan_first: 0 session (the default here), 1
** project, 2 all */
void xr_scan_scope(struct xr_scan *x, int scope);
/* The next file after <n>'s (3.4's order): another session's, same: in
** <n>'s project dir; sid its id, seen its last activity (epoch s, -1 none).
** 0 read it; nonzero the scan stopped (a cap, the budget, a result in light
** mode), so no more files. */
int xr_scan_next(struct xr_scan *x, const char *session, const char *sid,
                 const char *project, int live, int same, long long seen);
/* the --ref tick: bytes so far; nonzero once the scan should stop */
int xr_scan_tick(void *ctx, uint64_t bytes);
/* one file read: its held mentions and its tally (partial: range-capped) */
void xr_scan_file(struct xr_scan *x, uint64_t bytes, uint64_t too_long,
                  int partial, int per_row);
int xr_scan_done(struct xr_scan *x);
/* #405: the definitions the files done held (0: the define_command asks);
** one define_command answer, row its {"title",...} object, as a definition
** of <n>'s with "source":"command" (0, -1 not written); its failure, the
** done line's define_warn */
int xr_scan_defs(const struct xr_scan *x);
int xr_scan_cmd_def(struct xr_scan *x, const char *row);
void xr_scan_define_warn(struct xr_scan *x, const char *warn);
/* #575: a held lone D5 at once, as a "lead" line (its definition line
** still comes before done when no other one does) */
void xr_scan_lead(struct xr_scan *x);
/* 1 for --full (a file read oldest first), 0 light (newest first, #262) */
int xr_scan_full(const struct xr_scan *x);
/* a write failed (3.4's cancel: no more lines, no done): 1 EPIPE, the
** reader left; 2 any other error; 0 none */
int xr_scan_cancelled(const struct xr_scan *x);

/* ---- Claude (7.2, 5.3) ------------------------------------------------- */
struct xr_claude;
struct xr_claude *xr_claude_new(void);
void xr_claude_free(struct xr_claude *d);
/* One JSONL line (no '\n', and line[len] == '\0'), its byte offset; a line
** over XR_LINE_MAX is passed as len 0 with oversized 1. */
void xr_claude_line(struct xr_claude *d, const char *line, size_t len,
                    uint64_t off, int oversized);
/* Close the open turn and hand the chapters over (d keeps none). */
void xr_claude_end(struct xr_claude *d, uint64_t ino,
                   struct xr_chapters *out);
/* The newest absolute cwd an entry carried, "" for none. */
const char *xr_claude_cwd(const struct xr_claude *d);
/* Read fd under 3.8's range (head 16 MB + newest 256 MB, 1 MB chunks,
** 1 MB lines): 0, *capped set when bytes were skipped or the file shrank
** mid-read; -1 on a read error. --ref's (tick xr_scan_tick) reads the
** middle too, by a decoder of its own, a hit there with no chapter (#301);
** so does xr_claude_newest's. */
int xr_claude_read(struct xr_claude *d, int fd, uint64_t size, int *capped);
/* Light --ref's read (#262): the same range, newest first, in windows of
** xr_lim.chunk bytes cut at line starts, each read oldest first by a fresh
** decoder that starts with the cwd the full read has there (#303: the last
** line before it that names one). No other state crosses a window: a
** mention in the turn its window starts in has no chapter unless the
** window starts at offset 0, #299; a tool result before its call's no
** definition.
** The tick sees the bytes of every window read so far. As xr_claude_read. */
int xr_claude_newest(struct xr_claude *d, int fd, uint64_t size, int *capped);
/* Refs too: every entry's mentions and definitions go to k (copied), with
** chapter anchors on inode ino. tick, when set, runs after each line with
** the bytes read so far; nonzero stops the read (a --ref budget or cap). */
void xr_claude_refs(struct xr_claude *d, const struct xr_sink *k,
                    uint64_t ino, int (*tick)(void *ctx, uint64_t bytes),
                    void *tctx);
/* --memory (#322): each main-thread tool call to fn, set before the read:
** Claude's tool_use (name its name, json its input object) or a Codex
** *_call item (name its type, json the payload object), as raw JSON text
** (not NUL-ended), with the open chapter's anchor ("" for none) and the
** decoder's cwd. A sidechain's calls are not passed. ino: for anchors. */
typedef void (*xr_call_fn)(void *ctx, const char *name, const char *json,
                           size_t n, const char *chapter, const char *cwd);
void xr_claude_calls(struct xr_claude *d, xr_call_fn fn, void *ctx,
                     uint64_t ino);
/* Lines over xr_lim.line seen so far (--ref's lines_too_long). */
uint64_t xr_claude_too_long(const struct xr_claude *d);
/* --follow (#136): the tail. Lines of fd in [from, to), from a line start;
** a line still open at `to` is left for the next call, which starts at
** xr_claude_next(d) (also set by xr_claude_read). The refs' tick may stop it
** early at a line end (the full pass's slices). 0, 1 the file shrank under
** the read, -1 a read error. The decoder (its tool_use ring, its open turn)
** carries on across calls (QA A2). */
int xr_claude_tail(struct xr_claude *d, int fd, uint64_t from, uint64_t to);
/* --follow's first paint (#447): the newest win bytes of fd's size only,
** from the first line start in them. As xr_claude_tail. */
int xr_claude_window(struct xr_claude *d, int fd, uint64_t size, uint64_t win);
uint64_t xr_claude_next(const struct xr_claude *d);
/* The chapters so far, anchored, the open turn included; d keeps them. */
const struct xr_chapters *xr_claude_chapters(struct xr_claude *d);

/* ---- Codex (7.4, K9) --------------------------------------------------- */
#define XR_CODEX_DAYS  400		/* day dirs a lookup reads, newest first */
/* <home>/sessions/YYYY/MM/DD/<any>-<tid>[_<rollout-id>].jsonl, or that
** name plus .zst when no plain one is beside it (#656): home checked as
** xr_config_ok and tid uuid-shaped before any readdir; names only, digits
** only, newest first, at most XR_CODEX_DAYS day dirs and XR_CODEX_DAYS
** year and month dirs; no symlinked dir followed; regular hits only, the
** caller's and not group- or world-writable: one original at most, and
** of it and its reverts' _<rid> files the newest by mtime (a _<rid> one
** on a tie). 0 with path and st, else -1. */
int xr_codex_lookup(const char *home, const char *tid, char *path,
                    size_t pathsz, struct stat *st);
/* The decoder reads a Codex rollout instead (set before the first line):
** the same reads, tail, anchors and caps; user turns, compactions and
** mentions only, never a definition. */
void xr_claude_codex(struct xr_claude *d);

/* ---- shell ring (7.3) -------------------------------------------------- */
struct xr_rec
{
	uint64_t seq;
	int kind, flags;		/* RING_K_*, RING_F_* (ring.h) */
	uint32_t t;
	const char *text;
	size_t len;
};
/* Chapters from the ring's marks: one per primary A followed by B, then C
** with the client-input flag (else forged: 7.3) and non-blank command text, anchored on the block's first prompt-kind
** record (the A mark when it has none). *paired: some block was paired (else
** the corpus is mentions only); *alt: the newest A came on the alt screen. */
void xr_shell_chapters(const struct xr_rec *r, size_t n,
                       struct xr_chapters *out, int *paired, int *alt);
/* The same, one record at a time, so a ring is never held whole (3.8):
** xr_shell_begin, xr_shell_feed per record oldest first (x is not kept),
** then paired = npaired != 0 and alt. */
#define XR_CMD_MAX 4096	/* command text kept per block; the title is 120 */
struct xr_shref;
struct xr_entries;
struct xr_shell
{
	struct xr_chapters *out;
	int st, havep, alt;
	uint64_t aseq, npaired;	/* npaired: chapters still standing */
	uint32_t at;
	long long ord;		/* the open block's chapter, -1 for none */
	size_t cl;
	char cmd[XR_CMD_MAX + 1];
	struct xr_shref *refs;	/* xr_shell_refs, else NULL */
	struct xr_entries *want;	/* --chapter: set after xr_shell_begin */
};
void xr_shell_begin(struct xr_shell *s, struct xr_chapters *out);
void xr_shell_feed(struct xr_shell *s, const struct xr_rec *x);
/* Refs over the ring too (7.3): rows WRAP-joined into logical lines of at
** most XR_SH_LINE bytes, tool-field rules, D1-D4 over paired blocks only.
** cwd: the pane's, for exclusion #1 and file keys. 0, or -1 out of memory.
** xr_shell_end flushes the last line and frees what refs held. */
int xr_shell_refs(struct xr_shell *s, const struct xr_sink *k,
                  const char *cwd);
/* The seam between the ring and the primary screen's rows (#140, #171):
** the open line goes out, the open block closes, so a screen row has no
** chapter. For the count, the rows stay in the block's unit until one starts
** with the block's prompt, which starts the next unit. */
void xr_shell_screen(struct xr_shell *s);
void xr_shell_end(struct xr_shell *s);
/* One MSG_RING_READ reply's records ({u16 len, u8 kind, u8 flags, u32 time,
** text}, seqs from first), bounds-checked, to fn one at a time (x and its
** text live until fn returns). The record bytes walked, or -1 when the
** reply is torn: a record past bl, bytes left over, or not `count` records.
** Records before the tear were handed over. */
long long xr_ring_walk(const unsigned char *buf, size_t bl, uint64_t first,
                       uint32_t count,
                       void (*fn)(void *ctx, const struct xr_rec *x),
                       void *ctx);

/* ---- helpers ----------------------------------------------------------- */
/* Claude Code's project-dir rule over cwd (7.1): each UTF-16 unit outside
** [A-Za-z0-9] becomes '-'; past 200, the first 200 + "-" + base36 hash. */
void xr_project_key(const char *cwd, char *out, size_t outsz);
/* s[0..n) as a title: invalid UTF-8 as U+FFFD, the first non-blank line,
** whitespace runs collapsed to one space, trimmed, <= 120 scalars. */
void xr_title(const char *s, size_t n, char *out, size_t outsz);

/* ---- the answer (3.2) -------------------------------------------------- */
struct xr_answer
{
	const char *session, *session_id, *corpus, *reason, *why;
	const char *project, *project_label;
	int live, available, mentions_only, complete, chapters_evicted;
	int snapshot;			/* --follow: {"schema":1,"snapshot":{…}} */
	int agent, claudes;		/* the ring paused for an agent: "claudes",
					** the live Claudes found under it (#256) */
	struct xr_sent *sent;		/* --follow: xr_print notes there the refs
					** its cap left out, for xr_sent_take */
	long long lines;		/* < 0 prints null */
	long long other_projects;	/* 3.2: counted from names only */
	/* set: other_projects is this, asked once the body is rendered
	** (#895: a count started ahead runs alongside the render) */
	long long (*others)(const struct xr_answer *);
	const struct xr_chapters *ch;
	struct xr_index *refs;		/* NULL prints [] */
	long long recent;		/* --recent (#982): now, epoch seconds:
					** only ch_shown's chapters; 0 all */
};
#define XR_RECENT      10		/* --recent: the newest chapters, */
#define XR_RECENT_TELL 600		/* and those told these last seconds */
/* Write the object and a newline; past XR_OUT_MAX the oldest chapters go,
** with complete:false, why:"output". 0, or -1 when the write failed. */
int xr_print(FILE *f, const struct xr_answer *a);
/* --prompts / --refs (#767): JSON lines, a header, newest first, limit rows
** at most, then done. 0, or -1 when the write failed. */
#define XR_LIGHT_DEF   50		/* --limit's default */
#define XR_LIGHT_MAX   1000		/* --limit's most */
int xr_light_print(FILE *f, const struct xr_answer *a, int refs,
                   size_t limit);
/* A JSON string as --ls-json writes it (dch_json_quote). */
void xr_put_str(FILE *f, const char *s);

/* ---- --follow's deltas (3.3; #136) ------------------------------------- */
/* What a follower last wrote: per ref key and chapter anchor, the hash of the
** object's bytes (a chapter's i, display only, is left out). */
struct xr_sent;
struct xr_sent *xr_sent_new(void);
void xr_sent_free(struct xr_sent *s);
/* After a snapshot of a: all of it counts as written, but for the refs its
** cap left out (a->sent): those stay out of the deltas until the next
** snapshot (QA 1.52.0 LOW-9). 0, -1 out of memory. */
int xr_sent_take(struct xr_sent *s, const struct xr_answer *a);
/* The diff of a against what was written, held for xr_delta_write: *nref,
** the ref keys new, changed or gone; *lost, a written chapter gone whose
** offset is at or past head (a shell's ring head: below it, the evict line
** drops it; pass 0 for a transcript). Nothing written. 0, -1 no memory. */
int xr_delta(struct xr_sent *s, const struct xr_answer *a, uint64_t head,
             size_t *nref, int *lost);
/* Write the held diff for the same a: a chapter line per new or changed
** chapter (oldest first), a ref line per new or changed key, a count-0 ref
** per gone key; then that is what was written. 0, -1 a write failed. */
int xr_delta_write(FILE *f, struct xr_sent *s, const struct xr_answer *a);

/* ---- --chapter (3.5; #156, XR3b) --------------------------------------- */
#define XR_CH_OUT      (1u << 20)	/* the --chapter object cap (3.8) */

/* --chapter's value rule (3.1): 1..128 bytes of [A-Za-z0-9:_.-]. */
int xr_anchor_ok(const char *s);

/* One chapter's entries (3.5), gathered while a decoder builds the
** chapters-only index: those of the chapter whose anchor equals `anchor`
** byte for byte, and nothing else (K14.2; #300: the anchor's offset only
** says where xr_chapter_seek starts reading, the chapter counts once a
** decode makes one with exactly that anchor). Each entry is a JSON object,
** comma-joined in buf, cut at an entry once the whole object would pass its
** cap (truncated). */
struct xr_ent_call;
struct xr_entries
{
	const char *anchor;
	size_t cap;			/* buf's bound: the object's less its head */
	char *buf;
	size_t len;
	uint64_t ord;			/* the chapter's, once hit */
	int hit, truncated, done, failed;	/* failed: out of memory */
	int guess;			/* #300: a seek's bounds or an entry rest on
					** what came before its first line */
	long long off;			/* the line being read (a transcript's), its
					** entries' "offset"; -1 a shell's: none */
	struct xr_ent_call *calls;	/* Claude: the chapter's calls */
	int ncalls;
	char *out;			/* shell: the block's C..D rows */
	size_t ol;
};
/* Zeroed, for anchor, under out bytes of output for this session (its
** session_id at most 64 bytes: a UUID or a ring's id). */
void xr_entries_begin(struct xr_entries *e, const char *anchor,
                      const char *session, size_t out);
void xr_entries_free(struct xr_entries *e);
/* Claude: before the read; ino is the transcript's. A shell sets s->want
** after xr_shell_begin: its block's output entry is written when the block
** closes, or at xr_shell_end. */
void xr_claude_entries(struct xr_claude *d, struct xr_entries *e,
                       uint64_t ino);
/* --chapter on a transcript (#300): fd, its stat, the anchor's chapter read
** from a little before its offset (the anchor's own, after checks the whole
** read would also fail: gone) on to the next chapter, then only the lines
** that may hold its open calls' results. 1 the answer is in e and out (no
** chapter with the anchor: gone), 0 not sure: read it whole, e as begun;
** -1 a read error or out of memory. No ordinal check: a chapter past the
** newest XR_CHAPTERS opens. */
extern uint64_t xr_seek_bytes;	/* #874: the bytes the last seek asked of the file */
int xr_chapter_seek(int fd, const struct stat *st, int codex,
                    struct xr_entries *e, struct xr_chapters *out);
/* {"schema":1,"session","session_id","anchor","title","at","kind",
** "entries":[…],"truncated"} and a newline. 0, or -1 the write failed. */
int xr_chapter_print(FILE *f, const char *session, const char *session_id,
                     const struct xr_chapter *c, const struct xr_entries *e);

/* ---- resolvers (XR6, K13; spec 3.7, 8.3) ------------------------------- */
/* The one place the engine runs a program: git, for a commit ref, in the
** querying process (never a master), with 8.3's probe, argv and env. */
#define XR_RES_LINES   14		/* lines per block (3.7) */
#define XR_RES_LINE    200		/* scalars per line and subtitle */
#define XR_RES_FILE    (2u << 20)	/* the file cap (v2.1 7.1: 2 MB) */
#define XR_GIT_MS      3000		/* 8.3: "git timed out after 3 s" */
#define XR_GH_LIGHT_MS 1200		/* #522: light's wait for a gh fill */
struct xr_resolved
{
	const char *kind, *state;	/* 3.7's enums */
	char title[XR_TITLE_MAX * 4 + 1];
	char subtitle[XR_RES_LINE * 4 + 1];
	char line[XR_RES_LINES][XR_RES_LINE * 4 + 1];
	int nlines;
	long first;	/* a file's: line[0]'s 1-based number (Prosper's ruling) */
};
/* Resolve sp (a commit or file span of --ref's text, against the session's
** cwd; live 0: an ended session, which never runs git). 1 with *r filled,
** 0 for no resolved line (another shape, a missing or non-regular file). */
int xr_res_ref(const struct xr_span *sp, const char *text, const char *cwd,
               int live, struct xr_resolved *r);
/* --full only: the resolved line, under the output cap; the one call site
** per session kind, before done. */
void xr_scan_resolved(struct xr_scan *x, const struct xr_span *sp,
                      const char *text, const char *cwd, int live);
/* #502/#500/#507, light only: a live session's commit ref (or file ref:
** stat alone, ok or missing; or issue/pull ref, by gh), after define_command
** answered nothing, gets the resolved line too when it is ok; any other
** state (not a repo, not a commit, a timeout) gives none. */
void xr_scan_light(struct xr_scan *x, const struct xr_span *sp,
                   const char *text, const char *cwd, int live);
/* The parsers, for the units and fuzz_xref: git show's output as a commit
** block (1, else 0); a file's 14-line window around line (0: the first);
** --ref's line suffix (:line, :line:col, #L<line>; 0 for none); the
** deny list over every part of a path (1: never read); a .git file's
** first n bytes as git takes a git file ("gitdir: " and a path: 1). */
int xr_git_parse(const char *s, size_t n, long long now,
                 struct xr_resolved *r);
void xr_file_lines(const char *s, size_t n, long line,
                   struct xr_resolved *r);
long xr_ref_line(const char *text);
int xr_secret_name(const char *path);
/* --read-file (#963): the JSON answer for path, as a person names it, on f,
** relative to cwd, the folder of the session; X-ray's deny rules hold. 0 for
** a text, 1 for a refusal; xr_read_no writes one. At most XR_READ_MAX bytes
** are read; as JSON they are under 6 times that, below a ctl's output cap. */
#define XR_READ_MAX    (1u << 20)
int xr_read_file(FILE *f, const char *path, const char *cwd);
int xr_read_no(FILE *f, const char *code, const char *msg);
/* The path of what is open at fd into op[PATH_MAX]: 0 or -1. */
int xr_fd_path(int fd, char *op);
/* --tail (#969): the same answer for the last XR_TAIL_MAX bytes at most of
** the file dch itself found at path, from the start of a line; each byte
** that is no UTF-8, and NUL, as U+FFFD. The opened file must be the one of
** id (st_dev, st_ino), or with a NULL id path must be its real path. */
#define XR_TAIL_MAX    (64u << 10)
int xr_tail_file(FILE *f, const char *path, const struct stat *id);
int xr_tail_none(FILE *f);
int xr_gitfile(const char *s, size_t n);
/* git config -z --get-regexp's "remote.<name>.url\n<url>\0" entries: 1 when
** a URL's host is github.com and its path want ("<owner>/<repo>"), ASCII
** case-insensitive, as https://, ssh:// or git@host:, a trailing .git or /
** allowed; an entry cut before its NUL never matches. */
int xr_git_remote(const char *s, size_t n, const char *want);
/* #507: a remote URL (no newline) as github.com's "<owner>/<repo>" into
** out[cap], each name 1-100 of [A-Za-z0-9._-] not starting '-' or '.':
** 1, else 0. gh's --jq answer s (NUL-terminated) for repo#num:
** {number,title,state,kind}, state open/closed/merged (any case), kind
** issue/pull; 1 with *r an ok issue or pull block, else 0. */
int xr_gh_repo(const char *s, size_t n, char *out, size_t cap);
int xr_gh_parse(const char *s, const char *repo, const char *num,
                struct xr_resolved *r);
/* #507: 0 turns the gh issue/pull resolver off (xray_github) */
extern int xr_res_github;
/* Test seams: the probe list (NULL: 8.3's for this OS), the probe's pick
** (NULL: none), and the git spawns so far. */
extern const char *const *xr_git_probe;
const char *xr_git_bin(char *buf, size_t bufsz);
extern unsigned long xr_res_spawned;

/* ---- --search (#297): where a word or phrase was said ------------------- */
#define XR_SEARCH_MIN  2		/* bytes of the text */
#define XR_SEARCH_MAX  200
#define XR_SEARCH_TURNS 50		/* the newest turns' hits; a 51st says
					** more:true (#457) */
#define XR_SEARCH_HITS 500		/* at most, the newest; one more says
					** more:true */
#define XR_SNIPPET     160		/* bytes of decoded text around a hit */
#define XR_LOOKBACK_MS 300		/* past the last hit, to find the prompt
					** the oldest hits are under */

/* needle[0..nl) in hay[0..n), ASCII letters folded, every other byte as is:
** the first match's offset, SIZE_MAX for none (0 for an empty needle). */
size_t xr_find(const char *hay, size_t n, const char *needle, size_t nl);

/* One query's hits, newest first. NULL for a text outside 2..200 bytes or
** out of memory. t0: the query's start (CLOCK_MONOTONIC ms), for the caps. */
struct xr_search;
struct xr_search *xr_search_new(const char *text, long long t0);
void xr_search_free(struct xr_search *s);
/* The search's matcher over t[0..n) (#499): the phrase as typed (exact 1),
** else, unquoted, every word in any order, stem-folded (sr_stem): the
** first match's offset (*ml its length, the snippet's centre), SIZE_MAX
** for none. */
size_t xr_search_match(const struct xr_search *s, const char *t, size_t n,
                       size_t *ml, int *exact);
/* A transcript (codex: a Codex rollout) read from its end in windows cut at
** line starts, under xr_lim's bytes and ms; lines that hold the text's raw
** run are decoded, and a hit is a match in a typed prompt, assistant text, a
** tool call's input values or a tool result's text (never thinking, a
** sidechain record, metadata, toolUseResult or a compaction summary), one
** per record and kind. ino: the file's, for the chapter anchors. 0, or -1 a
** read error. */
int xr_search_file(struct xr_search *s, int fd, uint64_t size, uint64_t ino,
                   int codex);
/* A shell ring's record, oldest first, right after xr_shell_feed(sh, x):
** command rows (who "user") and output rows ("tool"), soft wraps joined;
** xr_search_ring_end after the last. */
void xr_search_rec(struct xr_search *s, const struct xr_shell *sh,
                   const struct xr_rec *x);
void xr_search_ring_end(struct xr_search *s);
/* First and latest hit over every session searched (#505): the oldest and
** newest *kept* hit (each session keeps its newest turns). Oldest = smallest
** at; when either at is null, or on a tie, the session searched later (ord
** larger) is older, then the smaller offset. */
struct xr_end
{
	char *session, *sid, *title, *chapter, *snip;
	long long at;
	uint64_t off;
	int ord, who, set;
};
struct xr_ends
{
	struct xr_end first, latest;
};
void xr_ends_add(struct xr_ends *e, const struct xr_search *s,
                 const char *session, const char *sid, int ord);
void xr_ends_json(FILE *f, const struct xr_ends *e);	/* ,"first":…,"latest":… */
void xr_ends_text(FILE *f, const struct xr_ends *e);	/* one line */
void xr_ends_free(struct xr_ends *e);
/* {"schema":1,"session","session_id","corpus","text","hits":[{"chapter",
** "offset","at","who","tool","snippet"}…],"more","partial","why","bytes","first","latest"}
** and a newline; why (a shell's "range") when the caller knows the read was
** not whole. 0, -1 the write failed. */
int xr_search_print(FILE *f, const struct xr_search *s, const char *session,
                    const char *session_id, const char *corpus,
                    const char *why);
/* --scope project|all (#498): the hits kept; one session's group, no newline:
** {"session","session_id","corpus","live","project","last_active",
** "turn_title" (the first hit's),"hits":[{"chapter","offset","at","who",
** "tool","turn_title","snippet"}…],"more","partial","why","bytes"};
** session_id and project null for "", last_active null for < 0. */
/* #874: the bytes the search read (--perf) */
uint64_t xr_search_bytes(const struct xr_search *s);
extern uint64_t xr_since_bytes;	/* #874: the bytes the last xr_since_print read */
size_t xr_search_hits(const struct xr_search *s);
/* --since (#516): fd's turns begun and refs mentioned at or after since
** (epoch s), read from the end back only as far as since:
** {"schema":1,"session","since","chapters":[{"chapter","turn_title","at"}…]
** newest first, the newest 20,"refs":[{"key","shape","text","count",
** "last_at"}…] by last_at newest first, the newest 30,"more","partial"} and
** a newline; partial: xr_lim.bytes or xr_lim.ms since t0 stopped the read
** before it reached since.
** 0, 1 the write failed, -1 a read or memory failure (nothing written). */
int xr_since_print(FILE *f, int fd, uint64_t size, uint64_t ino, int codex,
                   const char *session, long long since, long long t0);
void xr_search_group(FILE *f, const struct xr_search *s, const char *session,
                     const char *session_id, const char *corpus, int live,
                     const char *project, long long last_active,
                     const char *why);
/* --search without --json (#498): the session's line (name, last activity
** in local time, the hit count), then per turn its title and its hits. */
void xr_search_text(FILE *f, const struct xr_search *s, const char *session,
                    long long last_active);

/* ---- --tasks (#319): the session's task list ---------------------------- */
#define XR_TASKS       50000		/* tasks kept: the newest */
/* shortcut: no total budget across rows, so XR_TASKS rows of XR_DESC each
** bound memory at ~800 MB; real lists are tens of short tasks. Add a total
** byte budget if a transcript ever carries thousands of long ones. */
#define XR_DESC        (16u << 10)	/* a description, then "cut":true (XM_BODY) */
#define XR_LINE        (64u << 10)	/* one row line (XM_LINE) */
#define XR_TASK_DEPS   64		/* blocked_by ids a task keeps */

/* Claude Code's TaskCreate/TaskUpdate and TodoWrite, a Codex rollout's
** update_plan calls (main thread only), gathered while the decoder reads.
** Set before the read; ino is the file's, for the chapter anchors. */
struct xr_tasks;
struct xr_tasks *xr_tasks_new(void);
void xr_tasks_free(struct xr_tasks *t);
void xr_claude_tasks(struct xr_claude *d, struct xr_tasks *t, uint64_t ino);
/* JSON lines: {"schema":1[,"block"],"session","session_id","source","title",
** "partial"[,"warn"]}, one {"task":{"id","title","status","label","active",
** "note","created","updated","chapter","created_chapter","blocked_by","url",
** "group"}} per task in the source's order, {"done":true,"count","dropped"}.
** t NULL or empty: source "none", no task line. warn (#321: a command
** source that failed) is one line, the field left out when NULL or "".
** block ("tasks"; NULL for --questions, which has none) tells a --follow
** stream's blocks apart (#685).
** 0, -1 a write failed (the lines after it, done too, are not written). */
int xr_tasks_print(FILE *f, const struct xr_tasks *t, const char *session,
                   const char *session_id, int partial, const char *warn,
                   const char *block);

/* ---- --schedules (#684): the session's crons, /loop wake-up, heartbeats -- */
#define XR_SCHEDS      5000		/* rows kept: the newest */

/* Claude Code's CronCreate/CronDelete/ScheduleWakeup calls and results,
** scheduled_task_fire lines and session_cron_carry snapshots, a Codex
** rollout's <heartbeat> inputs (main thread only), gathered while the decoder
** reads. Set before the read; ino is the file's, for the chapter anchors. */
struct xr_scheds;
struct xr_scheds *xr_scheds_new(void);
void xr_scheds_free(struct xr_scheds *s);
void xr_claude_scheds(struct xr_claude *d, struct xr_scheds *s, uint64_t ino);
/* #689, after the read: when a durable:true cron was seen, its state from
** <cwd>/.claude/scheduled_tasks.json (Claude Code's {"tasks":[{"id",
** "lastFiredAt","permanent",...}]}): listed, a pending one stays pending
** with its lastFiredAt (permanent: no 7-day expiry); not listed, ended. Opened O_NOFOLLOW, a regular file of at
** most 1 MiB, else (or absent, unreadable) nothing changes; not parsable: a
** warn in warn[cap], nothing changes. */
void xr_scheds_durable(struct xr_scheds *s, const char *cwd, char *warn,
                       size_t cap);
/* JSON lines: {"schema":1,"block":"schedules","session","session_id",
** "source","live","title",
** "partial"[,"warn"]}, one {"schedule":{"id","kind","status","recurring",
** "cron","human","durable","prompt","reason","created","next","last_fired",
** "expires","fires","noop_streak","chapter","created_chapter",
** "previous_id"}} per row (#801: a pending cron re-created with a deleted
** one's cron and prompt adds that chain's fires and last fire)
** (pending crons by next, the wake-up, the rest newest first),
** {"done":true,"count","dropped"}. s NULL: source "none". live: the
** session's Claude is running (else a pending session row is ended); now:
** epoch seconds, for the 7-day expiry. A Codex source with no row gets a
** warn when warn is NULL or "". 0, -1 a write failed. */
int xr_scheds_print(FILE *f, const struct xr_scheds *s, const char *session,
                    const char *session_id, int partial, const char *warn,
                    int live, long long now);
/* #766: how many rows xr_scheds_print(.., live, now) lists as "pending";
** *until: the earliest time one of them expires, -1 none. */
size_t xr_scheds_pending(const struct xr_scheds *s, int live, long long now,
                         long long *until);
/* #695: xr_scheds_print after xr_scheds_durable, on s unchanged after (the
** follow's block); the durable warn is the header's warn; *until: when
** its first pending row expires, -1 none (#782). */
int xr_scheds_print_durable(FILE *f, struct xr_scheds *s, const char *cwd,
                            const char *session, const char *session_id,
                            int partial, int live, long long now,
                            long long *until);

/* #850: a schedules-only decode (sc its only sink, set before the read)
** skips, unparsed, a line that cannot change its rows or the open chapter
** (the decode's answer is the same, faster). */
void xr_claude_sched_pf(struct xr_claude *d);
/* #850: a schedules decode saved and resumed: the file (inode, the first
** hlen <= 4096 bytes' FNV-1a, then the 4096 before scanned_to's, #877),
** the line start the decode reached and the
** open chapter, the sidechain threads seen (#859), the open tool calls
** (#866). xr_claude_mark after a read (fills all but ino, hlen, hhash;
** threads and calls borrowed from d, for xr_scheds_pack); xr_claude_resume
** on a fresh decoder, its xr_claude_scheds the unpacked one (which holds
** the threads and calls), before the tail's read. */
struct xr_sch_state
{
	uint64_t ino, scanned_to, hlen, hhash, choff;
	int turn, lead;
	char *const *threads;
	int nthreads, threads_full;
	const struct xr_claude *calls;	/* #866: mark's d, its open calls */
};
void xr_claude_mark(struct xr_claude *d, struct xr_sch_state *st);
void xr_claude_resume(struct xr_claude *d, const struct xr_sch_state *st);
/* s and st as bytes (malloc'd, *len), NULL out of memory; back: NULL when
** b is not one (another version, short, corrupt, out of bounds). */
char *xr_scheds_pack(const struct xr_scheds *s, const struct xr_sch_state *st,
                     size_t *len);
struct xr_scheds *xr_scheds_unpack(const char *b, size_t len,
                                   struct xr_sch_state *st);

/* #891: a Claude read's result (capped, the label, the chapters, the
** index) written to f under key: 0, or -1 a write error or past what it
** can name (a chapter kind it does not know); back into ch (zeroed first)
** and ix (a fresh xr_index_new): 0, or -1 when b is not one for key
** (another build, key, short or corrupt; ch freed, ix to be freed). */
int xr_result_write(FILE *f, const char *key, int capped, const char *label,
                    const struct xr_chapters *ch, const struct xr_index *ix);
int xr_result_unpack(const char *b, size_t len, const char *key, int *capped,
                     char *label, size_t labelsz, struct xr_chapters *ch,
                     struct xr_index *ix);
/* #897: the key b (a xr_result_write's, its head is enough) was written
** under, into k: 0, else -1 */
int xr_result_key(const char *b, size_t len, char *k, size_t cap);
/* pre: the offset, xr_sst_head's two hashes of it, then (#899) the
** file's size and mtime (ns) at the save */
#define XR_DEC_PRE 5
int xr_dec_pre(const char *b, size_t len, const char *key,
               uint64_t pre[XR_DEC_PRE]);

/* #896: a follow's whole decode (d, its index, its tasks and schedules
** sinks, each NULL for none) written to f under key, with pre (the
** caller's: the offset decoded to and its file's hashes); no end mark, the
** caller's part follows: 0, -1. Back: the bytes it took (0: not one for
** key), *dp a decoder with no sinks attached (xr_claude_refs, _tasks,
** _scheds, _calls again), ix filled (a fresh xr_index_new), *tkp, *scp. */
int xr_dec_write(FILE *f, const char *key, const uint64_t pre[XR_DEC_PRE],
                 const struct xr_claude *d, const struct xr_index *ix,
                 const struct xr_tasks *tk, const struct xr_scheds *sc);
size_t xr_dec_unpack(const char *b, size_t len, const char *key,
                     uint64_t pre[XR_DEC_PRE], struct xr_claude **dp,
                     struct xr_index *ix, struct xr_tasks **tkp,
                     struct xr_scheds **scp);

#endif /* DCH_XRAY_H */
