#!/usr/bin/env python3
"""`dch --xray <n> ... --json --perf` (#853): the opt-in perf line and the
budget rows that hold #849-#851's gains, on a small fake transcript and a
fake Claude only.

  - no --perf: no perf line (the reader contract unchanged)
  - one-shots: the answer, then one {"schema":1,"perf":{...}} line with the
    fields of that verb only (ms from the exec)
  - the follow: the line once, after the first round's done lines, never
    inside a block
  - budgets, ms from main (exec_ms off: the spawn is the caller's):
    schedules on a state hit <= 10, the follow's first snapshot <= 30,
    blocks cheapest first. Each is the best of a few runs times a slack:
    DCH_PERF_SLACK, else 4 under CI, else 1; and never under this host's
    `dch --version` spawn over 7.8 ms (the dev floor, #848). A miss is a
    regression of several times, not noise.

Run:  python3 tests/xray_perf_test.py   (uses ./dch; run.sh isolates)
"""
import isolate  # noqa: F401  first (#930)
import json, os, shutil, subprocess, sys, time

from xray_cli_lib import *  # noqa: E402,F401,F403
from xray_follow_test import Follow, no_dec  # noqa: E402

NOW = int(time.time())


def ts(t):
    return time.strftime("%Y-%m-%dT%H:%M:%S.000Z", time.gmtime(t))


def slack():
    best = min(_spawn_ms() for _ in range(5))
    s = float(os.environ.get("DCH_PERF_SLACK") or
              (4 if os.environ.get("CI") else 1))
    return max(s, best / 7.8), best


def _spawn_ms():
    t0 = time.perf_counter()
    subprocess.run([DCH, "--version"], capture_output=True, env=ENV)
    return (time.perf_counter() - t0) * 1000


def lines(r):
    return [json.loads(l) for l in r.stdout.splitlines()]


def perf_of(objs):
    return [o["perf"] for o in objs if "perf" in o]


def test_perf():
    n = "xpf"
    bindir, fdir = os.path.join(T, "bin"), os.path.join(T, "fake")
    proj = os.path.realpath(os.path.join(T, "proj"))
    for d in (bindir, fdir, proj):
        os.makedirs(d, exist_ok=True)
    shutil.copy(os.path.join(HERE, "fake_claude.py"),
                os.path.join(bindir, "claude"))
    os.chmod(os.path.join(bindir, "claude"), 0o755)
    env = dict(ENV, PATH=bindir + ":" + ENV.get("PATH", "/usr/bin:/bin"),
               FAKE_CLAUDE_DIR=fdir)
    sdir = os.path.join(HOME, ".claude", "sessions")
    had = set(os.listdir(sdir)) if os.path.isdir(sdir) else set()
    r = subprocess.run([DCH, "--spawn", n, "--size", "80x24", "--cwd", proj,
                        "claude"], capture_output=True, text=True, timeout=30,
                       env=env)
    check("claude spawned", r.returncode == 0, r.stderr)
    fl = None
    try:
        rec = wait_for(lambda: [f for f in os.listdir(sdir)
                                if f.endswith(".json") and f not in had]
                       if os.path.isdir(sdir) else None, 10)
        sid = json.load(open(os.path.join(sdir, rec[0])))["sessionId"]
        pdir = os.path.join(HOME, ".claude", "projects", key(proj))
        os.makedirs(pdir, exist_ok=True)
        tp = os.path.join(pdir, sid + ".jsonl")
        objs = [{"type": "user", "cwd": proj, "timestamp": ts(NOW),
                 "message": {"content": "jobs, see #831"}},
                {"type": "assistant", "timestamp": ts(NOW), "message": {
                    "content": [{"type": "tool_use", "id": "tu1",
                                 "name": "CronCreate",
                                 "input": {"cron": "*/10 * * * *",
                                           "prompt": "nightly",
                                           "recurring": True}}]}},
                {"type": "user", "timestamp": ts(NOW),
                 "toolUseResult": {"id": "eeee0001",
                                   "humanSchedule": "every 10 minutes",
                                   "recurring": True, "durable": False,
                                   "nextFireAt": (NOW + 600) * 1000},
                 "message": {"content": [{"type": "tool_result",
                                          "tool_use_id": "tu1",
                                          "content": "ok"}]}}]
        objs += [{"type": "user", "cwd": proj, "timestamp": ts(NOW),
                  "message": {"content": "line %d of the fixture" % i}}
                 for i in range(200)]
        with open(tp, "w") as f:
            f.write("".join(json.dumps(o) + "\n" for o in objs))
        size = os.path.getsize(tp)
        wait_for(lambda: (xray(n, "--json")[1] or {}).get("corpus") ==
                 "claude", 10)
        M, floor = slack()
        print("  slack %.2f (dch --version spawn %.1f ms)" % (M, floor))

        # the contract: no --perf, no line
        plain = dch("--xray", n, "--schedules", "--json")
        r = dch("--xray", n, "--schedules", "--json", "--perf")
        got = lines(r)
        p = perf_of(got)
        check("--schedules --json --perf: the answer as without it, then one "
              "perf line last; none without --perf",
              r.returncode == 0 and len(p) == 1 and "perf" in got[-1] and
              got[-1]["schema"] == 1 and
              not perf_of(lines(plain)) and
              [o for o in got if "perf" not in o] == lines(plain),
              (r.returncode, got, plain.stdout))
        p = p[0] if p else {}
        check("schedules' fields: exec, resolve, query, blocks.schedules; no "
              "snapshot; ordered in time",
              set(p) >= {"exec_ms", "resolve_ms", "query_ms", "blocks"} and
              list(p.get("blocks", {})) == ["schedules"] and
              "snapshot_ms" not in p and
              0 <= p["exec_ms"] <= p["resolve_ms"] <= p["query_ms"] <=
              p["blocks"]["schedules"], p)

        # budget: schedules on a state hit (the runs above wrote the state)
        runs = [perf_of(lines(dch("--xray", n, "--schedules", "--json",
                                  "--perf")))[0] for _ in range(5)]
        hit = [q for q in runs if "load_ms" not in q]
        best = min(q["blocks"]["schedules"] - q["exec_ms"] for q in runs)
        check("schedules state hit: no transcript read (no load_ms), the "
              "block %.1f ms from main <= %.1f" % (best, 10 * M),
              len(hit) == len(runs) and best <= 10 * M, runs)

        # one-shot snapshot: load and bytes of the fixture (#891: its saved
        # read removed, so this one reads)
        xs_state = sock(n) + ".xray.state"
        for xp in [xs_state, sock(n) + ".xray.dec.7"]:  # #899: its decode
            if os.path.exists(xp):
                os.unlink(xp)
        r = dch("--xray", n, "--json", "--perf")
        got = lines(r)
        p = perf_of(got)
        p = p[0] if p else {}
        check("--json --perf: snapshot_ms, load_ms and the fixture's bytes, "
              "after the snapshot line",
              r.returncode == 0 and "perf" in got[-1] and
              "snapshot" not in got[-1] and p.get("bytes") == size and
              p["exec_ms"] <= p["resolve_ms"] <= p["load_ms"] <=
              p["snapshot_ms"] and "blocks" not in p, (got[-1:], p))
        # #891: the next one loads the saved read: no load_ms, the same
        # answer, its snapshot within budget
        runs = [dch("--xray", n, "--json", "--perf") for _ in range(3)]
        pr = [(perf_of(lines(x)) or [{}])[0] for x in runs]
        best = min(q.get("snapshot_ms", 1e9) - q.get("exec_ms", 0)
                   for q in pr)
        check("--json saved read: no load_ms, the same answer, the snapshot "
              "%.1f ms from main <= %.1f" % (best, 30 * M),
              all("load_ms" not in q for q in pr) and
              all(x.stdout.split("\n")[:-2] == r.stdout.split("\n")[:-2]
                  for x in runs) and best <= 30 * M, pr)

        # #874 (XI105): every form that reads the transcript stamps load_ms
        # and bytes; --schedules without its state reads the whole file
        nopf = dict(ENV, DCH_XRAY_NOPF="1")
        anchor = (xray(n, "--json")[1]["chapters"][-1])["anchor"]
        for form, fenv in ((["--tasks"], None), (["--search", "fixture"], None),
                           (["--chapter", anchor], None),
                           (["--since", "1d"], None),
                           (["--ref", "#831", "--scope", "session"], None),
                           (["--schedules"], nopf)):
            r = dch("--xray", n, *form, "--json", "--perf", env=fenv)
            p = (perf_of(lines(r)) or [{}])[0]
            check("%s --perf: load_ms and bytes %s" % (form[0], p.get("bytes")),
                  "load_ms" in p and 0 < p.get("bytes", 0) <= size,
                  (r.returncode, r.stdout[-300:], r.stderr))
            if form[0] in ("--tasks", "--schedules"):
                check("%s bytes is the whole fixture" % form[0],
                      p.get("bytes") == size, (p, size))

        r = dch("--xray", n, "--perf")
        check("--perf without --json: bad usage", r.returncode == 2 and
              "--json is required" in r.stderr, r.stderr)

        # the follow: one line after the first round, never in a block
        best_snap, firsts = None, []
        no_dec(n)  # #899: the one-shots' saved decode: the first reads cold
        for k in range(3):
            fl = Follow(n, extra=["--tasks", "--memory", "--schedules",
                                  "--perf"])
            fl.wait(lambda o: "perf" in o)
            time.sleep(0.3 if k == 0 else 0)
            got = fl.objs()
            fl.stop()
            fl = None
            i = next((j for j, o in enumerate(got) if "perf" in o), None)
            if k == 0:
                heads = [o.get("block") for o in got if "block" in o]
                check("follow --perf: snapshot, schedules, tasks, memory, "
                      "then the perf line once, right after the third done",
                      i is not None and "snapshot" in got[0] and
                      heads == ["schedules", "tasks", "memory"] and
                      len(perf_of(got)) == 1 and
                      sum("done" in o for o in got[:i]) == 3 and
                      "done" in got[i - 1], got)
            if i is None:
                break
            q = got[i]["perf"]
            firsts.append(q)
            s = q["snapshot_ms"] - q["exec_ms"]
            best_snap = s if best_snap is None else min(best_snap, s)
        q = firsts[0] if firsts else {}
        b = q.get("blocks", {})
        check("follow perf: every field; blocks cheapest first "
              "(schedules <= tasks <= memory), after the snapshot",
              set(q) == {"exec_ms", "resolve_ms", "query_ms", "load_ms",
                         "bytes", "blocks", "snapshot_ms"} and
              list(b) == ["schedules", "tasks", "memory"] and
              q["load_ms"] <= q["snapshot_ms"] <= b["schedules"] <=
              b["tasks"] <= b["memory"], q)
        check("follow: first snapshot %s ms from main <= %.1f" %
              (best_snap, 30 * M),
              best_snap is not None and best_snap <= 30 * M, firsts)

        # #885 (XI118): a follow over a transcript with a saved schedules
        # state that then grew: the first read's bytes are the snapshot's
        # load, not the state's small resume tail (the growth)
        dch("--xray", n, "--schedules", "--json")	# saves the state
        grow = "".join(json.dumps({"type": "user", "cwd": proj,
                                   "timestamp": ts(NOW), "message": {
                                       "content": "grown line %d" % i}}) + "\n"
                       for i in range(10))
        with open(tp, "a") as f:
            f.write(grow)
        size2 = os.path.getsize(tp)
        no_dec(n)  # #899: else it resumes from the one-shot's decode
        fl = Follow(n, extra=["--schedules", "--perf"])
        fl.wait(lambda o: "perf" in o)
        got = fl.objs()
        fl.stop()
        fl = None
        q = (perf_of(got) or [{}])[0]
        check("follow --schedules --perf on a grown transcript with a saved "
              "state: bytes %s is the snapshot load (%d), not the growth "
              "(%d)" % (q.get("bytes"), size2, len(grow)),
              q.get("bytes") == size2, (q, size2, len(grow)))

        # #885 (XI120): --search and --since on a file over one window:
        # bytes is the range covered, never past the file
        with open(tp, "a") as f:
            for i in range(9000):
                f.write(json.dumps({"type": "user", "cwd": proj,
                                    "timestamp": ts(NOW), "message": {
                                        "content": "pad %d " % i + "z" * 300}})
                        + "\n")
        size3 = os.path.getsize(tp)
        for form in (["--search", "fixture"], ["--since", "1d"]):
            r = dch("--xray", n, *form, "--json", "--perf")
            p = (perf_of(lines(r)) or [{}])[0]
            check("%s --perf on a %d-byte file: bytes %s <= size" %
                  (form[0], size3, p.get("bytes")),
                  0 < p.get("bytes", 0) <= size3, (r.returncode, p, size3))
    finally:
        dch("-k", n)
        if fl:
            fl.stop()


def main():
    print("xray_perf_test: %s" % DCH)
    try:
        test_perf()
    finally:
        kill_all()
        shutil.rmtree(T, ignore_errors=True)
    if fails[0]:
        print("%d failed" % fails[0])
        sys.exit(1)


if __name__ == "__main__":
    main()
