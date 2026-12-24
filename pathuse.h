/* pathuse.c: where a file of JSON lines names one of up to 64 folders, all
** folders and their written forms in one pass (dch --path-use, #944). */
#ifndef pathuse_h
#define pathuse_h

#include <stddef.h>
#include <stdint.h>

enum { PU_MAX = 64 };	/* folders: a bit each */

struct pu;

/* the newest line of a file that names a folder: its top-level "timestamp"
** as written, "" none */
struct pu_hit
{
	char ts[40];
};

struct pu *pu_new(void);
void pu_free(struct pu *p);
/* Folder f (0..PU_MAX-1) is also written as form: normalized, no trailing
** slash, with at least one '/' ("/tmp/x", "~/x", "$HOME/x"). 0, -1 memory. */
int pu_add(struct pu *p, int f, const char *form);
/* Set to nonzero: a pu_file or pu_zst under way returns -1 soon. */
void pu_stop(struct pu *p);

/* Is path (absolute, normalized) dir or inside it? */
int pu_inside(const char *path, const char *dir);

/* The folders of want named in b[0, n), PU_PAD readable bytes past it: a
** bit each, off[f] where the last one starts. Only names whose text is near
** [lo, hi) are looked for; the rest of b is what is around them. */
enum { PU_PAD = 8 };
uint64_t pu_match(struct pu *p, const char *b, size_t n, size_t lo,
                  size_t hi, uint64_t want, size_t *off);

/* The folders of want that fd's first size bytes name, hit[f] set for
** each: read from the end backward, a folder found is not looked for in
** older text. pu_zst: a zstd stream, read whole. 0 with *found, -1 when it
** could not be read whole (*found holds what was seen). */
int pu_file(struct pu *p, int fd, uint64_t size, uint64_t want,
            uint64_t *found, struct pu_hit *hit);
int pu_zst(struct pu *p, int fd, uint64_t want, uint64_t *found,
           struct pu_hit *hit);
/* fd, of size bytes, is read soon: asks the system for the part that is read
** first, its end or, head set (a pu_zst one), its start. Waits for nothing. */
void pu_ahead(int fd, uint64_t size, int head);

#endif
