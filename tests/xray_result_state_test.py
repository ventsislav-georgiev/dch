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
  - #901: the .xray.state and .xray.dec.* keys hold the decoder sources'
    cksum (the Makefile's XR_SRC), not the release: a state whose decoder
    hash differs is not a hit
  - #895: past 4 MiB (the cap's cuts made in xr_print's one render) and
    with a live session in another project (other_projects counted in a
    child alongside the render), the saved answer is still the cold one

Run:  python3 tests/xray_result_state_test.py    (uses ./dch)
"""
import isolate  # noqa: F401  first (#930)
import json, os, shutil, stat, subprocess, sys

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
    # #899: the saved decode too, else the read resumes from it
    for p in [sp] + [sock(n) + ".xray.dec.%d" % m for m in range(8)]:
        if os.path.exists(p):
            os.unlink(p)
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
    test_decoder_key(n, sp)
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
    # a garbage state: ignored (#899: its decode gone too, else that serves)
    for m in range(8):
        if os.path.exists(sock(n) + ".xray.dec.%d" % m):
            os.unlink(sock(n) + ".xray.dec.%d" % m)
    with open(sp, "wb") as f:
        f.write(b"dch-xres" + os.urandom(4096))
    same("garbage state", n, sp, False)
    test_cap_others(n, path, proj, sp)
    dch("-k", n)
    wait_for(lambda: not os.path.exists(sock(n)), 10)
    check("gone: no .xray.state left", not os.path.exists(sp))


def test_decoder_key(n, sp):
    """#901: keyed on the decoder's sources, not DCH_VERSION"""
    src = os.path.dirname(os.path.abspath(DCH))
    ck = subprocess.run("cat xray.c xray.h xray_uni.h xmem.c xmem.h | cksum",
                        shell=True, cwd=src, capture_output=True,
                        text=True).stdout.split()
    hx = ("xr%s.%s|" % (ck[0], ck[1])).encode() if len(ck) > 1 else b"?"
    ver = dch("--version").stdout.split()[-1].encode()
    files = [sp] + [p for p in (sock(n) + ".xray.dec.%d" % m
                                for m in range(8)) if os.path.exists(p)]
    for p in files:
        with open(p, "rb") as f:
            b = f.read()
        check("decoder key: %s holds the sources' hash, not %s" %
              (os.path.basename(p), ver.decode()),
              hx in b and ver not in b, (hx, ver, b[:120]))
    # another decoder's hash (the same length): every saved file a miss
    alt = hx[:-2] + (b"1" if hx[-2:-1] != b"1" else b"2") + b"|"
    for p in files:
        with open(p, "rb") as f:
            b = f.read()
        with open(p, "wb") as f:
            f.write(b.replace(hx, alt))
    same("another decoder", n, sp, False)
    same("another decoder, then", n, sp, True)


def test_cap_others(n, path, proj, sp):
    """#895: a capped answer, other_projects 1, warm == cold"""
    o2, _ = ss.spawn("xr-res-other", "projother")
    if not o2:
        check("cap: the other project's fake", False)
        return
    ss.put(o2, ss.lines(os.path.join(T, "projother")))
    # 600 responses of 2000 bytes JSON writes 6 bytes each: past 4 MiB
    L = []
    for i in range(600):
        t = xs.B + 20000 + 10 * i
        L += [json.dumps({"type": "user", "timestamp": xs.ts(t), "cwd": proj,
                          "message": {"content": "turn %d #4242" % i}}),
              json.dumps({"type": "assistant", "timestamp": xs.ts(t + 1),
                          "message": {"content": [
                              {"type": "text", "text": "\x01" * 2000}]}})]
    ss.put_new(path, L)
    rc, a, pa = cold(n, sp)
    one = json.loads(a) if rc == 0 and a else {}
    check("cap: past 4 MiB, cut, other_projects 1",
          one.get("why") == "output" and one.get("complete") is False and
          one.get("other_projects") == 1 and len(a) <= 4 << 20,
          (rc, one.get("why"), one.get("other_projects"), len(a)))
    same("cap", n, sp, True)
    dch("-k", "xr-res-other")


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
