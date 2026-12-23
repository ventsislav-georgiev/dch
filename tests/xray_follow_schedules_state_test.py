#!/usr/bin/env python3
"""`dch --xray <n> --follow --schedules --json` (#854): the schedules block
from the saved state <sock>.schedules.state (#850), over a fake Claude and
fake transcripts only. The read caps are lowered (DCH_XRAY_CAPS) so a small
transcript is capped: the follow's load is partial and its d2 pass catches
up, as on a 1.4 GB transcript.

  - a state written by the one-shot: the first snapshot's schedules block
    is partial false, its rows the unfiltered whole decode's
    (DCH_XRAY_NOPF=1); every later block too (the d2 catch-up's reset
    full re-sends it whole)
  - a CronCreate appended while following: its row comes as a delta; the
    stream's rows are the unfiltered one-shot's after it
  - no state: the first block is partial (today's), the d2 catch-up's
    block whole, and the follow writes the state then; the next follow's
    first block is whole
  - never a block, then a reset before its snapshot

Run:  python3 tests/xray_follow_schedules_state_test.py   (uses ./dch)
"""
import isolate  # noqa: F401  first (#930)
import json, os, shutil, sys

from xray_cli_lib import *  # noqa: E402,F401,F403
from xray_follow_test import Follow  # noqa: E402
import xray_schedules_test as xs  # noqa: E402
import xray_schedules_state_test as ss  # noqa: E402
from xray_follow_schedules_test import sched_blocks, rows  # noqa: E402

CAPS = dict(ENV, DCH_XRAY_CAPS="0:0:0:20000:20000")
NOPF = dict(CAPS, DCH_XRAY_NOPF="1")


def oneshot(n, env):
    a = xs.scheds(n, env=env)
    return {r["id"]: r for r in a[2] if r}


def order_ok(objs):
    """no block held before its snapshot (the stream's first, or a
    reset's) and then a reset, which would clear it unseen"""
    snap = held = False
    for o in objs:
        if "snapshot" in o:
            snap, held = True, False
        elif "reset" in o:
            if held:
                return False
            snap = False
        elif o.get("block") and "source" in o and not snap:
            held = True
    return True


def follow(n, what):
    """a follow to its d2 catch-up (reset full, then its block): objs;
    from no saved decode (#896: that one starts whole, no catch-up)"""
    if os.path.lexists(sock(n) + ".xray.dec.4"):
        os.unlink(sock(n) + ".xray.dec.4")
    fl = Follow(n, env=CAPS, extra=["--schedules"])
    try:
        ok = fl.wait(lambda o: o.get("reset") == {"why": "full"}, 15)
        ok = ok and wait_for(lambda: len(sched_blocks(fl.objs())) >= 2 and
                             all(sched_blocks(fl.objs())), 10)
        check("%s: the follow's d2 pass caught up" % what, ok, fl.objs())
        return fl
    except Exception:
        fl.stop()
        raise


def main_test():
    n = "xfss-live"
    path, proj = ss.spawn(n)
    if not path:
        check("the fake's session record", False)
        dch("-k", n)
        return
    sp = sock(n) + ".schedules.state"
    fl = None
    try:
        L = ss.lines(proj)
        k = 100
        while sum(len(s) + 1 for s in L) < 150000:
            L += ss.noise(xs.B + 1700 + k, k)
            k += 1
        ss.put(path, L)
        ref = oneshot(n, NOPF)
        check("the transcript has rows", len(ref) >= 5, ref)

        # no state: today's first block, the state written at catch-up
        if os.path.lexists(sp):
            os.unlink(sp)
        fl = follow(n, "no state")
        bl = sched_blocks(fl.objs())
        check("no state: the first block is partial (the capped load)",
              bl[0][0].get("partial") is True, bl[0][0])
        check("no state: the d2 catch-up's block is whole, the unfiltered "
              "rows", bl[-1][0].get("partial") is False and
              rows(bl[-1]) == ref, (bl[-1], ref))
        check("no state: the follow wrote the state at its catch-up",
              wait_for(lambda: os.path.exists(sp), 5), sp)
        check("no state: no block then a reset before its snapshot",
              order_ok(fl.objs()), fl.objs())
        fl.stop()
        fl = None
        check("no state: a one-shot from the follow's state is the "
              "unfiltered rows", oneshot(n, CAPS) == ref, ref)

        # the state: whole from the first block
        if os.path.lexists(sp):
            os.unlink(sp)
        xs.scheds(n, env=CAPS)		# the one-shot writes it
        check("the one-shot wrote the state", os.path.exists(sp), sp)
        fl = follow(n, "state")
        objs = fl.objs()
        bl = sched_blocks(objs)
        check("state: the first snapshot's block is whole, the unfiltered "
              "rows", "snapshot" in objs[0] and
              objs[1].get("block") == "schedules" and
              bl[0][0].get("partial") is False and rows(bl[0]) == ref,
              (bl[0], ref))
        check("state: every block is whole, the same rows",
              all(b[0].get("partial") is False and rows(b) == ref
                  for b in bl), bl)
        check("state: no block then a reset before its snapshot",
              order_ok(objs), objs)

        # an append while following: its row, and the one-shot's rows
        k0 = len(fl.got)
        more = ss.noise(xs.B + 1900, 900)
        more += [json.dumps(o) for o in xs.cron(
            xs.B + 1910, "tu20", "fefe0020", "appended while following",
            True, cr="*/7 * * * *", human="every 7 minutes",
            nxt=xs.NOW + 420)]
        ss.put(path, more, "a")
        new = fl.wait(lambda o: "schedule" in o and
                      o["schedule"]["id"] == "fefe0020", frm=k0)
        check("state: a CronCreate appended comes as its row", new,
              fl.objs(k0))
        cur = {}
        for b in sched_blocks(fl.objs()):
            cur = rows(b)
        for o in fl.objs():
            if "schedule" in o:
                cur[o["schedule"]["id"]] = o["schedule"]
        now = oneshot(n, NOPF)
        check("state: the stream's rows are the unfiltered one-shot's",
              cur == now and "fefe0020" in now, (cur, now))
        check("state: still no block then a reset before its snapshot",
              order_ok(fl.objs()), fl.objs())
        fl.stop()
        fl = None
    finally:
        if fl:
            fl.stop()
        dch("-k", n)


def main():
    print("xray_follow_schedules_state_test: %s" % DCH)
    try:
        main_test()
    finally:
        kill_all()
        shutil.rmtree(T, ignore_errors=True)
    if fails[0]:
        print("%d failed" % fails[0])
        sys.exit(1)


if __name__ == "__main__":
    main()
