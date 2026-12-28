#!/usr/bin/env python3
"""`dch --xray <n> --follow --tasks --memory --schedules --json` (#896): the
follow's whole decode saved as <sock>.xray.dec.<blocks>, over a fake Claude and fake
transcripts only. The read caps are lowered (DCH_XRAY_CAPS) so the cold
follow is capped and its d2 pass catches up (reset full), as on a big
transcript.

  - a cold follow writes the state (0600) at its catch-up
  - a warm follow start: one snapshot, no reset, each block once; its
    snapshot and blocks are the cold follow's after its catch-up
  - the deltas after an append are the same in a warm and a cold follow
  - an appended transcript resumes: the warm snapshot is a cold follow's
  - a transcript truncated in place, or a garbage state: read cold
  - the state goes with its session (dch -k)
  - #898: the memory bodies kept as <sock>.xray.mem: a hit, a file edited
    (same size and mtime), added and removed, a garbage file, a follow
    start: the block the same bytes as with none kept

Run:  python3 tests/xray_follow_dec_test.py   (uses ./dch)
"""
import isolate  # noqa: F401  first (#930)
import json, os, shutil, stat, sys, time

from xray_cli_lib import *  # noqa: E402,F401,F403
from xray_follow_test import Follow  # noqa: E402
import xray_schedules_test as xs  # noqa: E402
import xray_schedules_state_test as ss  # noqa: E402
from xray_result_state_test import refs_lines  # noqa: E402

CAPS = dict(ENV, DCH_XRAY_CAPS="0:0:0:20000:20000")
FLAGS = ["--tasks", "--memory", "--schedules"]
BLOCKS = ("tasks", "memory", "schedules")


def todo(t, k):
    return json.dumps({"type": "assistant", "timestamp": xs.ts(t),
                       "message": {"content": [{
                           "type": "tool_use", "id": "toolu_td%d" % k,
                           "name": "TodoWrite", "input": {"todos": [
                               {"content": "step %d.%d" % (k, j),
                                "status": "completed" if j < k % 3
                                else "pending",
                                "activeForm": "doing %d.%d" % (k, j)}
                               for j in range(3)]}}]}})


def mem_write(t, k, p):
    return json.dumps({"type": "assistant", "timestamp": xs.ts(t),
                       "message": {"content": [{
                           "type": "tool_use", "id": "toolu_mw%d" % k,
                           "name": "Write", "input": {
                               "file_path": p, "content": "note"}}]}})


def body(proj, path, n0, n1):
    L = ss.lines(proj)
    md = os.path.join(os.path.dirname(path), "memory")
    for k in range(n0, n1):
        L += refs_lines(xs.B + 2000 + 10 * k, k)
        if k % 5 == 0:
            L.append(todo(xs.B + 2005 + 10 * k, k))
            L.append(mem_write(xs.B + 2006 + 10 * k, k,
                               os.path.join(md, "n%d.md" % k)))
    while sum(len(s) + 1 for s in L) < 150000:
        k = n1
        L += ss.noise(xs.B + 2000 + 10 * k, k)
        n1 += 1
    return L


def blocks_done(fl, frm=0):
    """each block's header and its done line seen after frm"""
    o = fl.objs(frm)
    return all(any(x.get("block") == b and "source" in x for x in o)
               for b in BLOCKS) and sum(1 for x in o if "done" in x) >= 3


def unit(objs, k):
    """the snapshot at objs[k] and what follows up to the next snapshot or
    reset: its lines, then each block (header to done) by name"""
    snap, blk, cur = [], {}, None
    for o in objs[k:]:
        if o is not objs[k] and ("snapshot" in o or "reset" in o):
            break
        if o.get("block") in BLOCKS and "source" in o:
            cur = o["block"]
            blk[cur] = []
        if cur:
            blk[cur].append(o)
            if "done" in o:
                cur = None
        else:
            snap.append(o)
    return snap, blk


def last_snap(objs):
    return max(k for k, o in enumerate(objs) if "snapshot" in o)


def caught_up(fl, blocks=BLOCKS):
    """the catch-up's reset full, its snapshot and each block after that:
    the reset alone is seen before them on a slow machine (#950)"""
    def ok():
        o = fl.objs()
        rs = [k for k, x in enumerate(o) if x.get("reset") == {"why": "full"}]
        if not rs or last_snap(o) < rs[-1]:
            return False
        blk = unit(o, last_snap(o))[1]
        return all("done" in blk.get(b, [{}])[-1] for b in blocks)
    return wait_for(ok, 30)


def strip(o):
    """a line, comparable"""
    return json.dumps(o, sort_keys=True)


def cold(n, dp, what):
    """a follow from no state, to its catch-up and its blocks"""
    if os.path.lexists(dp):
        os.unlink(dp)
    fl = Follow(n, env=CAPS, extra=FLAGS)
    ok = caught_up(fl)
    check("%s: the cold follow caught up (reset full, its blocks)" % what,
          ok, fl.kinds())
    return fl


def warm(n, what):
    fl = Follow(n, env=CAPS, extra=FLAGS)
    ok = wait_for(lambda: fl.objs() and blocks_done(fl), 15)
    time.sleep(1.5)		# no second snapshot, no reset after it
    kinds = fl.kinds()
    check("%s: one snapshot, no reset" % what, ok and
          kinds.count("snapshot") == 1 and "reset" not in kinds, kinds)
    o = fl.objs()
    # #899: Prosper's readiness is the snapshot's complete flag: a warm
    # start (no reset full after it) must say complete, never "range"
    sn = [x["snapshot"] for x in o if "snapshot" in x]
    check("%s: the snapshot is complete, no why range" % what,
          sn and all(x.get("complete") is True and x.get("why") != "range"
                     for x in sn), [(x.get("complete"), x.get("why"))
                                    for x in sn])
    check("%s: each block sent once" % what,
          all(sum(1 for x in o if x.get("block") == b and "source" in x) == 1
              for b in BLOCKS), kinds)
    return fl


def test_dec():
    n = "xr-dec"
    path, proj = ss.spawn(n)
    if not path:
        check("the fake's session record", False)
        return
    dp = sock(n) + ".xray.dec.7"
    os.makedirs(os.path.join(os.path.dirname(path), "memory"), exist_ok=True)
    for k in range(0, 40, 5):
        with open(os.path.join(os.path.dirname(path), "memory",
                               "n%d.md" % k), "w") as f:
            f.write("---\nname: n%d\ndescription: note %d\n---\nx\n" % (k, k))
    ss.put(path, body(proj, path, 0, 40))
    fl = w = c = None
    try:
        fl = cold(n, dp, "first")
        check("state: written at the catch-up",
              wait_for(lambda: os.path.exists(dp), 5), dp)
        if os.path.exists(dp):
            m = os.lstat(dp)
            check("state: a 0600 regular file", stat.S_ISREG(m.st_mode) and
                  stat.S_IMODE(m.st_mode) == 0o600, oct(m.st_mode))
        co = fl.objs()
        csnap, cblk = unit(co, last_snap(co))
        fl.stop()
        fl = None
        check("cold: the snapshot has chapters and refs, the blocks rows",
              len(csnap) >= 1 and len(csnap[0]["snapshot"].get(
                  "chapters", [])) > 5 and
              all(len(cblk.get(b, [])) > 2 for b in BLOCKS),
              (len(csnap), {b: len(v) for b, v in cblk.items()}))

        w = warm(n, "warm")
        wo = w.objs()
        wsnap, wblk = unit(wo, 0)
        check("warm: the snapshot is the cold follow's after its catch-up",
              [strip(o) for o in wsnap] == [strip(o) for o in csnap],
              (len(wsnap), len(csnap)))
        check("warm: the blocks are the cold follow's",
              wblk == cblk, (wblk, cblk))

        # #899: a follow asking for fewer blocks, no state of its own,
        # starts from the every-block one (its extra sinks dropped): one
        # snapshot, no reset; the same as its cold follow
        def sched_blocks(f):
            return any(x.get("block") == "schedules" and "source" in x
                       for x in f.objs()) and \
                any("done" in x for x in f.objs())
        o = Follow(n, env=CAPS, extra=["--schedules"])
        wait_for(lambda: o.objs() and sched_blocks(o), 15)
        time.sleep(1.5)
        ok, osnap = o.kinds(), unit(o.objs(), 0)
        o.stop()
        check("fewer blocks: the snapshot is complete, no why range",
              osnap[0] and osnap[0][0].get("snapshot", {}).get("complete")
              is True and osnap[0][0]["snapshot"].get("why") != "range",
              osnap[0][:1] and {k: osnap[0][0]["snapshot"].get(k)
                                for k in ("complete", "why")})
        check("fewer blocks: from the every-block state, one snapshot, "
              "no reset", ok.count("snapshot") == 1 and "reset" not in ok and
              not os.path.exists(sock(n) + ".xray.dec.4"), ok)
        os.rename(dp, dp + ".keep")
        o = Follow(n, env=CAPS, extra=["--schedules"])
        caught_up(o, ("schedules",))
        oo = o.objs()
        csnap4 = unit(oo, last_snap(oo))
        o.stop()
        os.rename(dp + ".keep", dp)
        check("fewer blocks: the snapshot and block are its cold follow's",
              [strip(x) for x in osnap[0]] == [strip(x) for x in csnap4[0]]
              and osnap[1] == csnap4[1] and "schedules" in osnap[1],
              (len(osnap[0]), len(csnap4[0]), list(osnap[1])))
        check("other blocks: their own state, this one kept",
              os.path.exists(sock(n) + ".xray.dec.4") and os.path.exists(dp),
              os.listdir(os.path.dirname(dp)))

        # the deltas: a warm and a cold follow over the same append
        c = cold(n, dp, "deltas")
        time.sleep(0.5)
        kw, kc = len(w.got), len(c.got)
        more = []
        for k in range(40, 44):
            more += refs_lines(xs.B + 5000 + 10 * k, k)
        more.append(todo(xs.B + 5100, 45))
        more += [json.dumps(o) for o in xs.cron(
            xs.B + 5110, "tu96", "fefe0096", "appended while following",
            True, cr="*/7 * * * *", human="every 7 minutes",
            nxt=xs.NOW + 420)]
        ss.put(path, more, "a")
        got = lambda f, k: [o for o in f.objs(k)]  # noqa: E731
        wait_for(lambda: any("schedule" in o for o in got(w, kw)) and
                 any("schedule" in o for o in got(c, kc)), 10)
        time.sleep(1.5)
        dw = sorted(json.dumps(o, sort_keys=True) for o in got(w, kw))
        dc = sorted(json.dumps(o, sort_keys=True) for o in got(c, kc))
        check("deltas: the warm follow's are the cold follow's",
              dw == dc and len(dw) > 3, (dw, dc))
        check("deltas: refs among them",
              any('"ref"' in s for s in dw), dw)
        w.stop()
        c.stop()
        w = c = None

        # an appended transcript: the warm start resumes, its snapshot a
        # cold follow's
        ss.put(path, refs_lines(xs.B + 7000, 77), "a")
        w = warm(n, "resume")
        wsnap, wblk = unit(w.objs(), 0)
        w.stop()
        w = None
        fl = cold(n, dp, "resume")
        co = fl.objs()
        csnap, cblk = unit(co, last_snap(co))
        fl.stop()
        fl = None
        check("resume: the snapshot is a cold follow's",
              [strip(o) for o in wsnap] == [strip(o) for o in csnap] and
              "src/main77.c" in json.dumps(wsnap), (len(wsnap), len(csnap)))
        check("resume: the blocks are a cold follow's", wblk == cblk,
              (wblk, cblk))

        # truncated in place: read cold (a reset full again)
        check("truncate: a state to miss", os.path.exists(dp), dp)
        L = body(proj, path, 0, 30)
        with open(path, "r+") as f:
            f.truncate(0)
            f.write("".join(s + "\n" for s in L))
        fl = Follow(n, env=CAPS, extra=FLAGS)
        check("truncate: read cold (reset full)",
              fl.wait(lambda o: o.get("reset") == {"why": "full"}, 15),
              fl.kinds())
        fl.stop()
        fl = None
        # a garbage state: read cold
        with open(dp, "wb") as f:
            f.write(b"dch-xdec" + os.urandom(4096))
        fl = Follow(n, env=CAPS, extra=FLAGS)
        check("garbage: read cold (reset full)",
              fl.wait(lambda o: o.get("reset") == {"why": "full"}, 15),
              fl.kinds())
        fl.stop()
        fl = None
    finally:
        for f in (fl, w, c):
            if f:
                f.stop()
    dch("-k", n)
    wait_for(lambda: not os.path.exists(sock(n)), 10)
    check("gone: no .xray.dec.* left", not os.path.exists(dp) and
          not os.path.exists(sock(n) + ".xray.dec.4"))


def oneshot(n):
    return dch("--xray", n, "--memory", "--json").stdout


def mem_block(n):
    """a follow start's memory block, its lines as sent"""
    fl = Follow(n, env=CAPS, extra=FLAGS)
    try:
        wait_for(lambda: fl.objs() and blocks_done(fl), 15)
        return [strip(o) for o in unit(fl.objs(), 0)[1].get("memory", [])]
    finally:
        fl.stop()


def test_bodies():
    """#898: the memory files' bodies kept as <sock>.xray.mem: a one-shot
    or a follow start reads only files whose lstat moved, its block the
    same bytes as with no file kept"""
    n = "xr-mb"
    path, proj = ss.spawn(n, "projmb")
    if not path:
        check("bodies: the fake's session record", False)
        return
    md = os.path.join(os.path.dirname(path), "memory")
    mp = sock(n) + ".xray.mem"
    os.makedirs(md, exist_ok=True)
    with open(os.path.join(md, "MEMORY.md"), "w") as f:
        f.write("- [Note 0](n0.md) \u2014 hook 0\n")
    for k in range(8):
        with open(os.path.join(md, "n%d.md" % k), "w") as f:
            f.write("---\nname: n%d\ndescription: note %d\n---\nbody %d\n"
                    % (k, k, k))
    ss.put(path, body(proj, path, 0, 10))

    def same(what, marker=None):
        """the block with the kept bodies, then with none kept"""
        a = oneshot(n)
        if os.path.lexists(mp):
            os.unlink(mp)
        b = oneshot(n)
        check("bodies: %s: the same bytes as with none kept" % what,
              a == b and a.count('{"memory":') >= 8 and
              (marker is None or marker in a),
              (len(a), len(b)))

    a0 = oneshot(n)
    check("bodies: a one-shot keeps them (0600)",
          os.path.exists(mp) and
          stat.S_IMODE(os.lstat(mp).st_mode) == 0o600, os.listdir(
              os.path.dirname(mp)))
    m0 = os.stat(mp).st_mtime_ns if os.path.exists(mp) else 0
    time.sleep(0.05)
    a1 = oneshot(n)
    check("bodies: a hit: the same bytes, the file not written again",
          a1 == a0 and os.path.exists(mp) and os.stat(mp).st_mtime_ns == m0,
          (len(a0), len(a1)))
    # edited in place, same size, its mtime put back: the ctime moves
    p3 = os.path.join(md, "n3.md")
    st = os.stat(p3)
    with open(p3, "r+") as f:
        f.write("---\nname: E3")
    os.utime(p3, ns=(st.st_atime_ns, st.st_mtime_ns))
    same("a file edited (same size and mtime)", "E3")
    oneshot(n)
    with open(os.path.join(md, "n9.md"), "w") as f:
        f.write("---\nname: added9\n---\nnew\n")
    same("a file added", "added9")
    oneshot(n)
    os.unlink(os.path.join(md, "n5.md"))
    same("a file removed")
    check("bodies: a removed file is gone from the block",
          "n5.md" not in oneshot(n))
    with open(mp, "wb") as f:
        f.write(b"xmb1" + os.urandom(4096))
    same("a garbage file")
    # a follow start: kept (the one-shot's) and none kept, each from the
    # saved decode (a cold follow's first snapshot is capped: partial)
    dp = sock(n) + ".xray.dec.7"
    cold(n, dp, "bodies").stop()
    wait_for(lambda: os.path.exists(dp), 5)
    oneshot(n)
    warm = mem_block(n)
    if os.path.lexists(mp):
        os.unlink(mp)
    cold_ = mem_block(n)
    check("bodies: a follow start's block is the same with and without",
          warm == cold_ and len(warm) >= 9, (len(warm), len(cold_)))
    with open(os.path.join(md, "n2.md"), "a") as f:
        f.write("more\n")
    warm = mem_block(n)
    if os.path.lexists(mp):
        os.unlink(mp)
    check("bodies: a follow start after an edit: the same as none kept",
          warm == mem_block(n) and "more" in "".join(warm), len(warm))
    dch("-k", n)
    wait_for(lambda: not os.path.exists(sock(n)), 10)
    check("bodies: gone with the session", not os.path.exists(mp))


def main():
    print("xray_follow_dec_test: %s" % DCH)
    try:
        test_dec()
        test_bodies()
    finally:
        kill_all()
        shutil.rmtree(T, ignore_errors=True)
    if fails[0]:
        print("%d failed" % fails[0])
        sys.exit(1)


if __name__ == "__main__":
    main()
