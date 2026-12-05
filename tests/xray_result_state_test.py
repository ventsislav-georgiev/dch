#!/usr/bin/env python3
"""`dch --xray <n> --json` (#891): a live session's whole Claude read saved
as <sock>.xray.state, over fake transcripts only.

  - the saved answer is byte for byte the cold read's (the state removed
    first), and a hit reads no transcript (--perf has no load_ms)
  - the state is a 0600 regular file
  - invalidation, each answer the cold read's: an appended transcript, one
    truncated in place, one rewritten in place at the same size (a middle
    byte changed), another file renamed over the path, a garbage state
  - the state goes with its session (dch -k)

Run:  python3 tests/xray_result_state_test.py    (uses ./dch)
"""
import json, os, shutil, stat, sys

from xray_cli_lib import *  # noqa: E402,F401,F403
import xray_schedules_test as xs  # noqa: E402
import xray_schedules_state_test as ss  # noqa: E402


def refs_lines(t, k):
    """lines that make refs: files, a pull, an issue, a URL, a command"""
    txt = ("see src/main%d.c and docs/guide.md, https://github.com/o/r/pull/"
           "%d and issue #%d, https://example.com/p/%d" % (k, 10 + k, 40 + k,
                                                          k))
    return [json.dumps({"type": "user", "timestamp": xs.ts(t),
                        "message": {"content": "prompt %d: %s" % (k, txt)}}),
            json.dumps({"type": "assistant", "timestamp": xs.ts(t + 1),
                        "message": {"content": [{"type": "text",
                                                 "text": "done " + txt}]}})]


def body(cwd, n0, n1):
    L = ss.lines(cwd)
    for k in range(n0, n1):
        L += refs_lines(xs.B + 2000 + 10 * k, k)
    return L


def run(n):
    """the answer without its perf line, the perf object"""
    r = dch("--xray", n, "--json", "--perf")
    out = r.stdout.rstrip("\n").split("\n")
    try:
        pf = json.loads(out[-1]).get("perf", {})
    except ValueError:
        pf = {}
    return r.returncode, "\n".join(out[:-1]), pf


def cold(n, sp):
    if os.path.exists(sp):
        os.unlink(sp)
    return run(n)


def same(what, n, sp, hit):
    """a warm answer (a hit or not) against the cold read's"""
    rc, a, pa = run(n)
    rc2, b, pb = cold(n, sp)
    check("%s: the answer is the cold read's" % what,
          rc == 0 and rc2 == 0 and a == b and len(a) > 1000,
          (rc, rc2, len(a), len(b)))
    check("%s: %s" % (what, "a hit, no transcript read" if hit
                      else "not a hit: the transcript read"),
          ("load_ms" not in pa) == hit and "load_ms" in pb, (pa, pb))
    return b


def test_state():
    n = "xr-res"
    path, proj = ss.spawn(n)
    if not path:
        check("state: the fake's session record", False)
        return
    sp = sock(n) + ".xray.state"
    ss.put(path, body(proj, 0, 40))
    rc, a, pa = cold(n, sp)
    check("state: written after a cold read", rc == 0 and
          os.path.exists(sp) and "load_ms" in pa, (rc, pa))
    if os.path.exists(sp):
        m = os.lstat(sp)
        check("state: a 0600 regular file", stat.S_ISREG(m.st_mode) and
              stat.S_IMODE(m.st_mode) == 0o600, oct(m.st_mode))
    one = json.loads(a) if a else {}
    check("state: the answer has chapters and refs",
          len(one.get("chapters", [])) > 5 and len(one.get("refs", [])) > 5,
          a[:300])
    same("hit", n, sp, True)
    # an append: read again, then saved again
    ss.put(path, refs_lines(xs.B + 9000, 99), "a")
    same("append", n, sp, False)
    same("append, then", n, sp, True)
    # truncated in place (the same inode, shorter)
    L = body(proj, 0, 20)
    with open(path, "r+") as f:
        f.truncate(0)
        f.write("".join(s + "\n" for s in L))
    same("truncate", n, sp, False)
    # rewritten in place at the same size, a middle byte changed, the
    # mtime set past the old one
    st0 = os.stat(path)
    with open(path, "r+b") as f:
        data = f.read()
        i = data.index(b"src/main7.c")
        f.seek(i + 8)
        f.write(b"8")
    os.utime(path, ns=(st0.st_atime_ns, st0.st_mtime_ns + 1000000))
    check("rewrite: the same size and inode", os.stat(path).st_size ==
          st0.st_size and os.stat(path).st_ino == st0.st_ino)
    same("rewrite", n, sp, False)
    # another file renamed over the path
    ss.put_new(path, body(proj, 5, 30))
    same("another file", n, sp, False)
    same("another file, then", n, sp, True)
    # a garbage state: ignored
    with open(sp, "wb") as f:
        f.write(b"dch-xres" + os.urandom(4096))
    same("garbage state", n, sp, False)
    dch("-k", n)
    wait_for(lambda: not os.path.exists(sock(n)), 10)
    check("gone: no .xray.state left", not os.path.exists(sp))


def main():
    print("xray_result_state_test: %s" % DCH)
    try:
        test_state()
    finally:
        kill_all()
        shutil.rmtree(T, ignore_errors=True)
    if fails[0]:
        print("%d failed" % fails[0])
        sys.exit(1)


if __name__ == "__main__":
    main()
