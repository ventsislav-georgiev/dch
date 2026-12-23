#!/usr/bin/env python3
"""`dch --xray <n> --json` (#897): an ended session's whole Claude read
saved in the store $XDG_STATE_HOME/dch/xray/, over fake transcripts only.

  - a cold read writes <hash>.state (0600) in a 0700 store; the warm answer
    is byte for byte the cold read's and reads no transcript (--perf has no
    load_ms); a hit touches the state (the last to be evicted)
  - an append is read again, then saved again
  - a save sweeps the store: a state whose transcript is gone goes, then
    the least recently used past the cap (DCH_XRAY_STORE_CAP, tests only)

Run:  python3 tests/xray_ended_state_test.py    (uses ./dch)
"""
import isolate  # noqa: F401  first (#930)
import json, os, shutil, stat, sys

from xray_cli_lib import *  # noqa: E402,F401,F403
import xray_schedules_test as xs  # noqa: E402
import xray_result_state_test as rs  # noqa: E402

CFG = os.path.join(HOME, ".claude")
STORE = os.path.join(T, "state", "dch", "xray")


def ended(n, k):
    """an ended session n over a fake transcript: its path"""
    cwd = "/home/demo/ended%d" % k
    sid = "11111111-2222-4333-8444-5555555556%02d" % k
    pdir = os.path.join(CFG, "projects", key(cwd))
    os.makedirs(pdir, exist_ok=True)
    path = os.path.join(pdir, sid + ".jsonl")
    rs.ss.put(path, rs.body(cwd, 0, 40))
    xs.history(n, sid, CFG, cwd)
    return path


def run(n, env=None):
    """rc, the answer without its perf line, the perf object"""
    r = dch("--xray", n, "--json", "--perf", env=env)
    out = r.stdout.rstrip("\n").split("\n")
    try:
        pf = json.loads(out[-1]).get("perf", {})
    except ValueError:
        pf = {}
    return r.returncode, "\n".join(out[:-1]), pf


def states():
    return sorted(os.listdir(STORE)) if os.path.isdir(STORE) else []


def cold(n):
    """the answer with no store at all (the cold read's), the store back"""
    keep = STORE + ".keep"
    if os.path.isdir(STORE):
        os.rename(STORE, keep)
    r = run(n)
    shutil.rmtree(STORE, ignore_errors=True)
    if os.path.isdir(keep):
        os.rename(keep, STORE)
    return r


def same(what, n, hit):
    rc, a, pa = run(n)
    rc2, b, pb = cold(n)
    check("%s: the answer is the cold read's" % what,
          rc == 0 and rc2 == 0 and a == b and len(a) > 1000,
          (rc, rc2, len(a), len(b)))
    check("%s: %s" % (what, "a hit, no transcript read" if hit
                      else "not a hit: the transcript read"),
          ("load_ms" not in pa and "bytes" not in pa) == hit and
          "load_ms" in pb, (pa, pb))


def test_store():
    a = ended("xe-a", 1)
    rc, out, pf = run("xe-a")
    st = states()
    check("store: one state after a cold read",
          rc == 0 and len(st) == 1 and st[0].endswith(".state") and
          "load_ms" in pf, (rc, st, pf))
    if not st:
        return
    sa = os.path.join(STORE, st[0])
    m, d = os.lstat(sa), os.lstat(STORE)
    check("store: a 0600 file in a 0700 dir",
          stat.S_ISREG(m.st_mode) and stat.S_IMODE(m.st_mode) == 0o600 and
          stat.S_IMODE(d.st_mode) == 0o700,
          (oct(m.st_mode), oct(d.st_mode)))
    one = json.loads(out) if out else {}
    check("store: the answer has chapters and refs",
          len(one.get("chapters", [])) > 5 and len(one.get("refs", [])) > 5,
          out[:300])
    os.utime(sa, (1000000000, 1000000000))
    same("hit", "xe-a", True)
    check("hit: the state touched", os.stat(sa).st_mtime > 1000000000,
          os.stat(sa).st_mtime)
    rs.ss.put(a, rs.refs_lines(xs.B + 9000, 99), "a")
    same("append", "xe-a", False)
    same("append, then", "xe-a", True)
    check("append: still one state", states() == st, states())

    # a gone transcript's state goes with the next save
    b = ended("xe-b", 2)
    run("xe-b")
    check("sweep: two states", len(states()) == 2, states())
    os.unlink(a)
    ended("xe-c", 3)
    run("xe-c")
    check("sweep: the gone transcript's state removed",
          len(states()) == 2 and st[0] not in states(), (st, states()))

    # the cap: b oldest, c touched by a hit; d's save drops b only
    sb = [s for s in states()]
    run("xe-c")
    newest = max(states(), key=lambda x: os.stat(
        os.path.join(STORE, x)).st_mtime_ns)
    for s in states():
        if s != newest:
            os.utime(os.path.join(STORE, s), (1000000000, 1000000000))
    old = [s for s in states()
           if os.stat(os.path.join(STORE, s)).st_mtime == 1000000000]
    size = max(os.stat(os.path.join(STORE, s)).st_size for s in states())
    ended("xe-d", 4)
    env = dict(ENV, DCH_XRAY_STORE_CAP=str(int(size * 2.5)))
    rc, _, _ = run("xe-d", env=env)
    now = states()
    check("cap: the oldest evicted, the store within the cap",
          rc == 0 and len(old) == 1 and len(now) == 2 and old[0] not in now
          and sum(os.stat(os.path.join(STORE, s)).st_size for s in now)
          <= size * 2.5, (sb, old, now))
    check("cap: b's transcript is still there", os.path.exists(b))
    same("evicted, read again", "xe-b", False)


def main():
    print("xray_ended_state_test: %s" % DCH)
    try:
        test_store()
    finally:
        kill_all()
        shutil.rmtree(T, ignore_errors=True)
    if fails[0]:
        print("%d failed" % fails[0])
        sys.exit(1)


if __name__ == "__main__":
    main()
