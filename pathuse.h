/* pathuse.c: where a file of JSON lines names one of up to 64 folders, all
** folders and their written forms in one pass (dch --path-use, #944). */
#ifndef pathuse_h
#define pathuse_h

#include <limits.h>
#include <stddef.h>
#include <stdint.h>

enum { PU_MAX = 64 };	/* folders: a bit each */

struct pu;

/* a line's top-level "timestamp" as written, "" none */
struct pu_hit
{
	char ts[40];
};

/* The folders a file names, a bit each, and when last. named: a string of
** what somebody did or said holds the folder, or it is not known what the
** string is. listed: other text holds it (a tool's output), see pathuse.c's
** closed list; said also of a named one, for the text newer than its name. */
struct pu_found
{
	uint64_t named, listed;
	struct pu_hit n[PU_MAX], l[PU_MAX];
};

struct pu *pu_new(void);
void pu_free(struct pu *p);
/* Folder f (0..PU_MAX-1) is also written as form: normalized, no trailing
** slash, with at least one '/' ("/tmp/x", "~/x", "$HOME/x"). 0, -1 memory. */
int pu_add(struct pu *p, int f, const char *form);
/* Set to nonzero: a read under way (pu_file, pu_where and theirs) ends soon,
** as one that failed. */
void pu_stop(struct pu *p);

/* Is path (absolute, normalized) dir or inside it? */
int pu_inside(const char *path, const char *dir);

/* The folders of want named in b[0, n), PU_PAD readable bytes past it: a
** bit each, off[f] where the last one starts. Only names whose text is near
** [lo, hi) are looked for; the rest of b is what is around them. ok, unless
** NULL, is asked for each place [s, e): 0, look on for an older one. */
enum { PU_PAD = 8 };
typedef int pu_place(void *arg, int f, size_t s, size_t e);
uint64_t pu_match(struct pu *p, const char *b, size_t n, size_t lo,
                  size_t hi, uint64_t want, size_t *off, pu_place *ok,
                  void *arg);

/* The folders of want that fd's first size bytes hold: read from the end
** backward, a folder found named is not looked for in older text. pu_zst: a
** zstd stream, read whole. -1 when it could not be read whole (*r holds what
** was seen). */
int pu_file(struct pu *p, int fd, uint64_t size, uint64_t want,
            struct pu_found *r);
int pu_zst(struct pu *p, int fd, uint64_t want, struct pu_found *r);
/* fd, of size bytes, is read soon: asks the system for the part that is read
** first, its end or, head set (a pu_zst one), its start. Waits for nothing. */
void pu_ahead(int fd, uint64_t size, int head);

/* Where the conversation in a transcript worked (#946): the first and the
** last folder its lines give as their own (a Claude's "cwd", a Codex's
** session_meta and turn_context), and its newest line's "timestamp" ("" none
** near the end). part: a later folder may have been missed; odd: a line before
** the first or after the last is broken, it may have said another one. moved:
** where a Claude's /cd went after them, "" none (by the strings in its
** program, "relocatedCwd": none was seen yet). */
struct pu_where
{
	char first[PATH_MAX], last[PATH_MAX], moved[PATH_MAX], ts[40];
	int part, odd;
};
/* 1; 0 fd's file is no conversation: it holds no message; -1 it could not be
** read, or does not say. pu_where_zst: a Codex's, compressed. */
int pu_where(struct pu *p, int fd, uint64_t size, int codex,
             struct pu_where *w);
int pu_where_zst(struct pu *p, int fd, struct pu_where *w);

#endif
