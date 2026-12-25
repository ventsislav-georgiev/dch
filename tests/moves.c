/* Test-only interposer for tests/path_use_test.py (#946): file $MOVE_F stands
** in folder $MOVE_A or $MOVE_B and is moved to the other one as the folder it
** is in is opened after the other. Once; MOVE_ON not empty: at every opening
** of the folder it is in.
**   macOS, Linux: cc -shared -fPIC -o moves.so moves.c [-ldl] */
#ifndef __APPLE__
#define _GNU_SOURCE	/* RTLD_NEXT */
#include <dlfcn.h>
#endif
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void
moves(const char *p)
{
	static int seen, done;
	const char *a = getenv("MOVE_A"), *b = getenv("MOVE_B"),
	    *f = getenv("MOVE_F"), *on = getenv("MOVE_ON");
	char x[2048], y[2048];
	int k = !a || !b || !f || !on ? 0 : !strcmp(p, a) ? 1 : !strcmp(p, b) * 2;

	if (!k)
		return;
	if (*on || (!done && seen && seen != k))
	{
		snprintf(x, sizeof x, "%s/%s", k == 1 ? a : b, f);
		snprintf(y, sizeof y, "%s/%s", k == 1 ? b : a, f);
		done |= rename(x, y) == 0;
	}
	seen = k;
}

#ifdef __APPLE__
static DIR *
moves_opendir(const char *p)
{
	moves(p);
	return opendir(p);
}
__attribute__((used, section("__DATA,__interpose"))) static struct {
	const void *n, *o;
} both[] = { { (const void *)moves_opendir, (const void *)opendir } };
#else
DIR *
opendir(const char *p)
{
	static DIR *(*o)(const char *);

	if (!o)
		*(void **)&o = dlsym(RTLD_NEXT, "opendir");
	moves(p);
	return o ? o(p) : NULL;
}
#endif
