#!/usr/bin/env python3
"""`dch --xray <n> --json` and `--follow` (#899): one saved decode per
transcript (<sock>.xray.dec.7) serves both, over a fake Claude and fake
transcripts only.

  - a one-shot that reads whole saves the every-block decode; the follow
    right after starts from it: no transcript read (--perf has no
    load_ms), one snapshot, no reset, its snapshot and blocks a cold
    follow's
  - a one-shot on an appended transcript (its .xray.state a miss) decodes
    only the appended bytes (--perf bytes), its answer the cold one-shot's
  - a follow's saved decode serves the next one-shot: no transcript read,
    the cold one-shot's answer

Run:  python3 tests/xray_shared_dec_test.py    (uses ./dch)
"""
import isolate  # noqa: F401  first (#930)
import json, os, shutil, sys, time

from xray_cli_lib import *  # noqa: E402,F401,F403
from xray_follow_test import Follow  # noqa: E402
import xray_schedules_test as xs  # noqa: E402
import xray_schedules_state_test as ss  # noqa: E402
from xray_result_state_test import refs_lines  # noqa: E402
from xray_follow_dec_test import body, blocks_done, unit, strip, last_snap  # noqa: E402

FLAGS = ["--tasks", "--memory", "--schedules"]


def states(n):
    return [sock(n) + s for s in [".xray.state"] +
            [".xray.dec.%d" % m for m in range(8)]]


def rm_states(n):
    for p in states(n):
        if os.path.lexists(p):
            os.unlink(p)


def perf(objs):
    return next((o["perf"] for o in objs if "perf" in o), {})


def oneshot(n):
    """the answer without its perf line, the perf object"""
    r = dch("--xray", n, "--json", "--perf")
    out = r.stdout.rstrip("\n").split("\n")
    try:
        pf = json.loads(out[-1]).get("perf", {})
    except ValueError:
        pf = {}
    return r.returncode, "\n".join(out[:-1]), pf


def cold_oneshot(n):
    rm_states(n)
    return oneshot(n)


def follow(n):
    """a follow start to its blocks: its objects"""
    fl = Follow(n, extra=FLAGS + ["--perf"])
    try:
        wait_for(lambda: fl.objs() and blocks_done(fl), 15)
        time.sleep(1.0)		# no second snapshot, no reset after it
        return fl.objs()
    finally:
        fl.stop()


def complete(what, objs):
    """#899: Prosper's readiness is the snapshot's complete flag: a warm
    start (no reset full after it) must say complete, never "range" """
    sn = [o["snapshot"] for o in objs if "snapshot" in o]
    check("%s: the snapshot is complete, no why range" % what,
          sn and all(x.get("complete") is True and x.get("why") != "range"
                     for x in sn),
          [(x.get("complete"), x.get("why")) for x in sn])


def test_shared():
    n = "xr-shd"
    path, proj = ss.spawn(n, "projshd")
    if not path:
        check("the fake's session record", False)
        return
    md = os.path.join(os.path.dirname(path), "memory")
    os.makedirs(md, exist_ok=True)
    for k in range(0, 40, 5):
        with open(os.path.join(md, "n%d.md" % k), "w") as f:
            f.write("---\nname: n%d\ndescription: note %d\n---\nx\n" % (k, k))
    ss.put(path, body(proj, path, 0, 40))
    size = os.path.getsize(path)

    # (a) a one-shot, then the follow: from its decode
    rm_states(n)
    rc, a, pa = oneshot(n)
    dp = sock(n) + ".xray.dec.7"
    check("one-shot: read whole, saved the every-block decode",
          rc == 0 and pa.get("bytes") == size and os.path.exists(dp),
          (rc, pa, os.listdir(os.path.dirname(dp))))
    w = follow(n)
    kinds = [next((k for k in o if k != "schema"), "?") for o in w]
    check("follow after a one-shot: no transcript read (no load_ms)",
          "load_ms" not in perf(w) and "snapshot_ms" in perf(w), perf(w))
    check("follow after a one-shot: one snapshot, no reset",
          kinds.count("snapshot") == 1 and "reset" not in kinds, kinds)
    complete("follow after a one-shot", w)
    rm_states(n)
    c = follow(n)
    check("cold follow: read whole (load_ms, bytes)",
          perf(c).get("bytes") == size, perf(c))
    wsnap, wblk = unit([o for o in w if "perf" not in o], 0)
    co = [o for o in c if "perf" not in o]
    csnap, cblk = unit(co, last_snap(co))
    check("follow after a one-shot: the snapshot is the cold follow's",
          [strip(o) for o in wsnap] == [strip(o) for o in csnap] and
          len(csnap) >= 1, (len(wsnap), len(csnap)))
    check("follow after a one-shot: the blocks are the cold follow's",
          wblk == cblk and all(cblk.get(b) for b in
                               ("tasks", "memory", "schedules")),
          (list(wblk), list(cblk)))

    # (c) the cold follow's decode serves the next one-shot
    sp = sock(n) + ".xray.state"
    check("follow: saved its decode, no .xray.state",
          os.path.exists(dp) and not os.path.exists(sp))
    rc, b, pb = oneshot(n)
    check("one-shot after a follow: no transcript read (no load_ms)",
          rc == 0 and "load_ms" not in pb, pb)
    rc2, b2, _ = cold_oneshot(n)
    check("one-shot after a follow: the cold one-shot's answer",
          b == b2 == a and len(b) > 1000, (len(b), len(b2), len(a)))

    # (b) an append: the one-shot decodes the new bytes only
    more = refs_lines(xs.B + 9000, 99)
    add = sum(len(s) + 1 for s in more)
    ss.put(path, more, "a")
    rc, d, pd = oneshot(n)
    check("append: the one-shot decodes only the appended bytes",
          rc == 0 and pd.get("bytes") == add, (pd, add))
    rc2, d2, pd2 = cold_oneshot(n)
    check("append: the answer is the cold one-shot's",
          d == d2 and "src/main99.c" in d and
          pd2.get("bytes") == size + add, (len(d), len(d2), pd2))
    # and the follow after it: still warm, the cold follow's
    w = follow(n)
    complete("append, follow", w)
    rm_states(n)
    c = follow(n)
    wsnap, wblk = unit([o for o in w if "perf" not in o], 0)
    co = [o for o in c if "perf" not in o]
    csnap, cblk = unit(co, last_snap(co))
    check("append, follow: warm, the cold follow's snapshot and blocks",
          "load_ms" not in perf(w) and
          [strip(o) for o in wsnap] == [strip(o) for o in csnap] and
          wblk == cblk, (perf(w), len(wsnap), len(csnap)))
    # under lowered caps (a transcript past the range): the one-shot's read
    # is the range cut, never saved as a decode, so no follow can start
    # from a cut; the follow reads cold and ends complete (reset full)
    rm_states(n)
    caps = dict(ENV, DCH_XRAY_CAPS="0:0:0:20000:20000")
    r = dch("--xray", n, "--json", env=caps)
    check("capped one-shot: answered, no decode saved", r.returncode == 0 and
          not any(os.path.exists(p) for p in states(n)[1:]),
          os.listdir(os.path.dirname(dp)))
    fl = Follow(n, env=caps, extra=FLAGS)
    try:
        ok = fl.wait(lambda o: o.get("reset") == {"why": "full"}, 15)
        ok = ok and wait_for(lambda: blocks_done(fl, last_snap(fl.objs())),
                             15)
        o = fl.objs()
        check("capped: the follow ends complete after its reset full",
              ok and o[last_snap(o)]["snapshot"].get("complete") is True,
              fl.kinds())
    finally:
        fl.stop()
    dch("-k", n)
    wait_for(lambda: not os.path.exists(sock(n)), 10)
    check("gone: no saved state left",
          not any(os.path.exists(p) for p in states(n)))


def main():
    print("xray_shared_dec_test: %s" % DCH)
    try:
        test_shared()
    finally:
        kill_all()
        shutil.rmtree(T, ignore_errors=True)
    if fails[0]:
        print("%d failed" % fails[0])
        sys.exit(1)


if __name__ == "__main__":
    main()
