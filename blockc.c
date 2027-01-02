/* The callers of `dch --block` (block.h). */
#include "dtach.h"
#include "block.h"

#include <sys/stat.h>

#define NAMECH "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._-"

int
block_id_ok(const char *id)
{
	size_t n = strspn(id, "abcdefghijklmnopqrstuvwxyz0123456789_-");

	return n && n <= BLOCK_ID_MAX && !id[n] && id[0] != '_' && id[0] != '-';
}

int
block_name_ok(const char *s, int at)
{
	size_t n = strspn(s, at ? NAMECH "@" : NAMECH);

	return n && n <= BLOCK_NAME_MAX && !s[n];
}

int
block_dir(char *out, size_t cap, int create)
{
	struct stat st;
	int n = snprintf(out, cap, "%s.blocks", dch_sock_dir());

	if (n < 0 || (size_t)n >= cap)
		return -1;
	if (create && mkdir(out, 0700) < 0 && errno != EEXIST)
		return -1;
	return lstat(out, &st) == 0 && S_ISDIR(st.st_mode) &&
	       st.st_uid == geteuid() && !(st.st_mode & 077) ? 0 : -1;
}

int
block_main(int argc, char **argv)
{
	if (argc >= 1 && !strcmp(argv[0], "provide"))
		return block_provide_main(argc, argv);
	if (argc >= 1 && !strcmp(argv[0], "nudge"))
		return block_nudge_main(argc, argv);
	puts("{\"error\":{\"code\":\"bad_request\",\"message\":\"not built yet\"}}");
	return 2;
}
