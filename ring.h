/*
 * ring.h - X-ray shell output ring (#119, XR1a).
 *
 * The master copies each primary-screen row into this ring as it scrolls
 * into history (vt.c does the capture), plus OSC 133 marks and gap records.
 * The querying side reads it over the control socket (MSG_RING_READ).
 *
 * Storage: a logical byte ring of `cap` bytes over 64 KiB chunks, allocated
 * as the tail first reaches them. Records are whole and may straddle chunks:
 *
 *   u16 len LE | u8 kind | u8 flags | u32 time LE (epoch seconds) | len bytes
 *
 * Every record has a seq (head_seq .. tail_seq-1, consecutive, never on the
 * wire per record). Eviction drops whole records, oldest first. Plain C, no
 * libghostty: the lite build compiles it, and nothing ever appends there.
 */
#ifndef DCH_RING_H
#define DCH_RING_H

#include <stddef.h>
#include <stdint.h>

#define RING_CHUNK    65536u
#define RING_MAX      (16u << 20)	/* xray_ring ceiling */
#define RING_DEFAULT  (2u << 20)
#define RING_HDR      8u		/* record header bytes */
#define RING_TEXT_MAX 65535u

/* kinds */
enum
{
	RING_K_PROMPT = 1,
	RING_K_INPUT = 2,
	RING_K_OUTPUT = 3,
	RING_K_MARK = 4,	/* text: "A" "A;k" "B" "C" "C;<cmd>" "D" "D;<exit>" */
	RING_K_GAP = 5,		/* text: the reason ("agent", "latch", ...) */
};
/* flags */
#define RING_F_CONT  0x01	/* continues the previous record (soft wrap) */
#define RING_F_EXIT  0x02	/* a D mark that carries an exit code */
#define RING_F_TRUNC 0x04	/* text cut at the last UTF-8 boundary <= 64K */
#define RING_F_INPUT 0x08	/* a C mark: client input reached the pty
				** after this block's B, or its B..C is a line
				** typed ahead (#302) */
#define RING_F_ALT   0x10	/* a mark seen on the alternate screen */

/* ring_read status bits */
#define RING_R_RANGE 0x01	/* `from` was stale (or a bad record ended the
				** read): data starts at the head instead */

struct dch_ring
{
	unsigned char **chunk;	/* cap / RING_CHUNK slots, NULL until used */
	size_t cap;		/* bytes; 0 = off */
	uint64_t head, tail;	/* logical byte offsets, tail - head <= cap */
	uint64_t head_seq, tail_seq;
	uint64_t cache_seq, cache_off;	/* last read position, a hint */
	struct ring_mark { uint64_t seq, off; } *mark;	/* per chunk slot: the
				** first record starting in it, so a read
				** walks at most one chunk of records */
	unsigned long gen;	/* moves on every append and clear */
	uint32_t epoch;		/* clears so far; a reader's reset trigger */
	int chapters_evicted;	/* a prompt (or A mark) was evicted */
	int rows_evicted;	/* any record was evicted since the last clear */
};

/* Size from the xray_ring config value ("2M", "512K", "0", bytes); -1 when
** the value is malformed (callers keep the default). Clamped to RING_MAX and
** rounded up to whole chunks. */
long ring_parse_size(const char *v);
/* A fresh random 48-bit seq base, and a session id "m" + 16 hex. */
uint64_t ring_seq_base(void);
void ring_session_id(char out[18]);
/* 32 hex of 128 random bits, a secret (#591's switch key): 0, or -1 when
** the system has no randomness to give (out is then unset). */
int ring_secret_hex(char out[33]);

/* 0, or -1 (no memory: the ring stays off). cap 0 = off. */
int ring_init(struct dch_ring *r, size_t cap, uint64_t seq_base);
void ring_free(struct dch_ring *r);
/* Empty it (ED 3, RIS, a lost tracked ref). seqs continue; epoch moves. */
void ring_clear(struct dch_ring *r);
/* Move gen with no record: subscribers behind get their wake (a resume). */
void ring_touch(struct dch_ring *r);
/* Append one record, evicting the oldest as needed. Text past 65535 bytes
** (or past what the ring holds) is cut on a UTF-8 boundary and flagged.
** Returns the record's seq, or UINT64_MAX when the ring is off. */
uint64_t ring_append(struct dch_ring *r, int kind, int flags, uint32_t t,
                     const char *text, size_t len);
/* Copy whole records from seq `from` into out (at most max bytes). *first is
** the seq of the first record copied, *n the record count; returns the byte
** count. *status gets RING_R_* bits. */
size_t ring_read(struct dch_ring *r, uint64_t from, unsigned char *out,
                 size_t max, uint64_t *first, uint64_t *n, int *status);

/* Handover across --restart (§13.2): a self-describing linear copy. */
size_t ring_export_size(const struct dch_ring *r);
void ring_export(const struct dch_ring *r, unsigned char *out);
/* Validate buf and load it into r (already ring_init'ed with its own cap).
** 0, or -1 (r is left empty). */
int ring_import(struct dch_ring *r, const unsigned char *buf, size_t len);

/* Invariant check for the fuzz target and the unit test: 0 when sound. */
int ring_check(const struct dch_ring *r);

/* ---- The slow-operation log (#894) -------------------------------------
** Masters and clients time a few hot paths; one over the threshold (20 ms,
** DCH_PERF_MS=<ms> for tests) appends a record to `<sock>.perf`, the
** machine-wide ones `<sock dir>/.<op>.perf`, one per op (pass "<dir>/"),
** so a frequent op never evicts a rare one. The file is a
** fixed ring: a 16-byte header (magic, u32 next = records ever written)
** and PL_N 48-byte slots, each written in place by pwrite under a
** non-blocking flock (a writer that meets another skips its record). No
** fsync; every failure is silent. Under the threshold pl_end is a clock
** read and a compare. */
#define PL_N 256
struct pl_rec
{
	int64_t ts;		/* wall clock, ms since the epoch */
	int64_t bytes;		/* the op's own byte count, 0 when none */
	uint32_t us;		/* the op's duration */
	char op[28];		/* NUL-padded */
};
long long pl_now(void);	/* CLOCK_MONOTONIC us */
/* t0 from pl_now(); sock as above, NULL logs nothing */
void pl_end(long long t0, const char *sock, const char *op, long long bytes);
/* over the threshold since t0: for a caller whose sock costs to build */
int pl_slow(long long t0);
/* path's records, oldest first, into out[PL_N]: the count (0 on any error) */
int pl_read(const char *path, struct pl_rec *out);

#endif /* DCH_RING_H */
