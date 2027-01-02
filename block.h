#ifndef DCH_BLOCK_H
#define DCH_BLOCK_H
#include <stddef.h>

/* `dch --block` (README "Blocks"): blocks a provider program serves through
** its helper, `dch --block provide` (blockd.c); every other verb is a caller
** (blockc.c). One unix socket per block, <sock dir>.blocks/<id>, one JSON
** line each way per connection. */
#define BLOCK_V 1
#define BLOCK_ID_MAX 48
#define BLOCK_PARAMS_MAX (256 * 1024)	/* a call's params, as JSON */
#define BLOCK_REQ_MAX (BLOCK_PARAMS_MAX + 4096)
#define BLOCK_RESULT_MAX (4 * 1024 * 1024)
#define BLOCK_REPLY_MAX (BLOCK_RESULT_MAX + 4096)
#define BLOCK_NAME_MAX 64	/* method, reader, request id, instance */

/* `dch --block <verb>...`; argv[0] is the verb. */
int block_main(int argc, char **argv);
/* argv[0] is "provide" (blockd.c) or "nudge" (blockn.c). */
int block_provide_main(int argc, char **argv);
int block_nudge_main(int argc, char **argv);

/* The blocks' folder into out; create: made 0700 when it is not there. 0, or
** -1 when it does not fit or is not a folder of this user alone. */
int block_dir(char *out, size_t cap, int create);
/* The lock of folder dir (blockd.c), held until its fd is closed; waits at
** most ms, then -1. Whoever removes a socket there holds it: without it a new
** helper's socket can take the place of the dead one just looked at. */
int block_lock(const char *dir, int ms);
/* The ids given out in the last hour onto b, "<epoch> <id>\n" each, from the
** lock's own file, and whether id is one of them. */
struct sb;
void block_ids(int lock, struct sb *b);
int block_ids_has(const struct sb *b, const char *id);
/* Whether no process has the socket at path any more (blockc.c). */
int sock_dead(const char *path);
/* The name checks, one copy, in rframe.c: the Windows client has them too.
** [a-z0-9][a-z0-9_-]{0,47} */
int block_id_ok(const char *id);
/* 1 to 32 of a-z 0-9 -, the first no -: an id starts with it */
int block_type_ok(const char *s);
/* [a-z][a-z0-9_.-]{0,63} */
int block_method_ok(const char *s);
/* 1 to BLOCK_NAME_MAX of A-Z a-z 0-9 . _ - and, when at, @. */
int block_name_ok(const char *s, int at);
/* The link of a wait over a host, <32 hex of its chain>.<n>: n from 1, or 0. */
long long block_link(const char *s);

#endif
