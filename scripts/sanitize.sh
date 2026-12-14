#!/bin/sh
# Build dch with AddressSanitizer + UndefinedBehaviorSanitizer and run the
# full suite under it. Extra arguments go to ./configure (e.g.
# --without-libghostty for the lite build). Rebuilds the tree in place.
#
# Reports go to files, not stderr: masters are detached with stderr on
# /dev/null, so a report on stderr would be lost, and the suite compares
# stderr text. Any report file fails the run, as does a failing test.
#
# detect_leaks=0: dch's verbs are short-lived processes that exit without
# freeing (by design), and LeakSanitizer does not run on macOS at all, so
# leak reports would differ per platform and say nothing about memory safety.
set -eu
cd "$(dirname "$0")/.."
SAN="-fsanitize=address,undefined -fno-omit-frame-pointer"
# clang where there is one (#911): gcc's ASan+UBSan runtime (13, Ubuntu)
# writes UBSan reports to stderr whatever log_path says, so a report from a
# verb a test spawned with stderr captured never reached $logs. A dead
# --follow child showed only as failed rows, every night, for a week.
[ -z "${CC:-}" ] && command -v clang >/dev/null 2>&1 && CC=clang && export CC
# Fill uninitialized stack with a pattern so an unset read fails instead of
# finding a leftover 0 (#147). gcc < 12 lacks the flag: add it only if accepted.
echo 'int x;' | ${CC:-cc} -ftrivial-auto-var-init=pattern -x c -c -o /dev/null - 2>/dev/null &&
	SAN="$SAN -ftrivial-auto-var-init=pattern"
./configure --disable-hardening "$@" CFLAGS="$SAN -g -O1" LDFLAGS="$SAN" >/dev/null
make clean >/dev/null

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
logs=$tmp/logs
mkdir "$logs"
# libghostty-vt.a carries Zig's own UBSan handlers (__ubsan_handle_*, #776).
# Linked in, they beat the sanitizer runtime's, and UB in dch prints a Zig
# "panic" line on stderr instead of a report in log_path. Link a copy with
# them made local, so dch's checks call the real runtime.
vt=$(sed -n 's/^VT_LIBS = //p' Makefile)
if [ -n "$vt" ]; then
	cp "$vt" "$tmp/libghostty-vt.a"
	if [ "$(uname)" = Darwin ]; then
		nm -g "$vt" | awk '$3 ~ /^___ubsan_/ { print $3 }' | sort -u >"$tmp/syms"
		nmedit -R "$tmp/syms" "$tmp/libghostty-vt.a"
	else
		objcopy --wildcard --localize-symbol='__ubsan_*' "$tmp/libghostty-vt.a"
	fi
	vt=$tmp/libghostty-vt.a
fi
make ${vt:+VT_LIBS="$vt"}

export ASAN_OPTIONS="halt_on_error=1:detect_leaks=0:log_path=$logs/asan"
# Linux (gcc links libasan dynamically): a test LD_PRELOADs a link() shim,
# and ASan refuses to start unless its runtime comes first in the library
# list. The shim interposes nothing ASan intercepts, so the check is moot.
[ "$(uname)" = Linux ] && ASAN_OPTIONS="$ASAN_OPTIONS:verify_asan_link_order=0"
export UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1:log_path=$logs/ubsan"
# macOS: MallocStackLogging makes every forked child print a malloc warning
# under ASan's allocator (and breaks gh); it carries no signal here.
unset MallocStackLogging MallocStackLoggingNoCompact

# ASan slows every verb several times over; skip the wall-clock budgets.
export DCH_TEST_NO_BUDGET=1

rc=0
sh tests/run.sh || rc=1
if [ -n "$(ls "$logs")" ]; then
	cat "$logs"/*
	echo "sanitizer reports above" >&2
	rc=1
fi
exit $rc
