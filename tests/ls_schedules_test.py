#!/usr/bin/env python3
"""--ls-json "schedules" (#766): the session master's questions pass
(the same run, lock and tick as #755's "questions") also reads the live
session's schedules and caches the pending count in <sock>.schedules;
--ls-json reads it, never spawns.

Covered: a live (fake) Claude whose transcript has 1 pending cron (another
deleted) -> "schedules":1, what `--xray <n> --schedules --json` lists as
pending, with no questions_command set; a new cron -> 2 at the next tick;
an unchanged transcript (same inode, size, mtime) is not read again; the
transcript renamed away -> no key (#773); a shell -> 0; before the first run (long tick) and after a manual
--schedules read: no key.
DCH_QUESTIONS_TICK_MS (test-only) shortens the tick. Temp HOME, DCH_CONFIG,
runtime dir.

Run:  python3 tests/ls_schedules_test.py        (uses ./dch; run.sh isolates)
"""
import isolate  # noqa: F401  first (#930)
import json, os, shutil, sys, time

from xray_cli_lib import *  # noqa: E402,F401,F403

NOW = int(time.time())


def ts(t):
    return time.strftime("%Y-%m-%dT%H:%M:%S.000Z", time.gmtime(t))


def use(t, tuid, name, inp):
    return {"type": "assistant", "timestamp": ts(t), "message": {"content": [
        {"type": "tool_use", "id": tuid, "name": name, "input": inp}]}}


def res(t, tuid, r):
    return {"type": "user", "timestamp": ts(t), "toolUseResult": r,
            "message": {"content": [{"type": "tool_result",
                                     "tool_use_id": tuid, "content": "ok"}]}}


def cron(tuid, cid):
    return [use(NOW - 60, tuid, "CronCreate",
                {"cron": "*/10 * * * *", "prompt": "p " + cid,
                 "recurring": True}),
            res(NOW - 60, tuid, {"id": cid, "humanSchedule": "every 10",
                                 "recurring": True, "durable": False,
                                 "nextFireAt": (NOW + 600) * 1000})]


def lines(recs):
    return "".join(json.dumps(o) + "\n" for o in recs)


def row(name):
    r = dch("--ls-json")
    try:
        return {x["name"]: x for x in json.loads(r.stdout)}.get(name, {})
    except ValueError:
        return {"bad": r.stdout}


def until(name, pred, secs=10.0):
    return wait_for(lambda: (lambda x: x if pred(x) else None)(row(name)),
                    secs) or row(name)


def pending(n):
    r = dch("--xray", n, "--schedules", "--json")
    return sum(1 for l in r.stdout.splitlines()
               if json.loads(l).get("schedule", {}).get("status")
               == "pending")


def live_claude():
    n = "lsc"
    bindir, fdir, proj = (os.path.join(T, d) for d in ("bin", "fake", "proj"))
    for d in (bindir, fdir, proj):
        os.makedirs(d, exist_ok=True)
    shutil.copy(os.path.join(HERE, "fake_claude.py"),
                os.path.join(bindir, "claude"))
    os.chmod(os.path.join(bindir, "claude"), 0o755)
    env = dict(ENV, PATH=bindir + ":" + ENV.get("PATH", "/usr/bin:/bin"),
               FAKE_CLAUDE_DIR=fdir, DCH_QUESTIONS_TICK_MS="300")
    r = dch("--spawn", n, "--size", "80x24", "--cwd", proj, "claude",
            env=env)
    check("fake claude spawned", r.returncode == 0, r.stderr)
    sdir = os.path.join(HOME, ".claude", "sessions")
    rec = wait_for(lambda: [f for f in os.listdir(sdir)
                            if f.endswith(".json")]
                   if os.path.isdir(sdir) else None, 10)
    if not rec:
        check("the fake's session record", False)
        return
    sid = json.load(open(os.path.join(sdir, rec[0])))["sessionId"]
    pdir = os.path.join(HOME, ".claude", "projects", key(proj))
    os.makedirs(pdir, exist_ok=True)
    path = os.path.join(pdir, sid + ".jsonl")
    base = ([{"type": "user", "cwd": proj, "timestamp": ts(NOW - 120),
              "message": {"content": "jobs"}}] + cron("t1", "aaaa0001") +
            cron("t2", "bbbb0002") +
            [use(NOW - 30, "t3", "CronDelete", {"id": "bbbb0002"}),
             res(NOW - 30, "t3", {"id": "bbbb0002"})])
    with open(path, "w") as f:
        f.write(lines(base))
    got = until(n, lambda x: x.get("schedules") == 1)
    check("1 pending + 1 deleted -> \"schedules\":1, no questions_command",
          got.get("schedules") == 1 and "questions" not in got, got)
    check("the count is what --schedules lists as pending",
          pending(n) == got.get("schedules"), pending(n))
    with open(path, "a") as f:
        f.write(lines(cron("t4", "cccc0003")))
    got = until(n, lambda x: x.get("schedules") == 2)
    check("a new cron -> 2 at the next tick", got.get("schedules") == 2, got)
    # same inode, size and mtime, the delete no longer matching: not read
    st = os.stat(path)
    with open(path, "r+") as f:
        body = f.read().replace('"id": "bbbb0002"}', '"id": "zzzz0002"}')
        f.seek(0)
        f.write(body)
    os.utime(path, ns=(st.st_atime_ns, st.st_mtime_ns))
    time.sleep(1.5)
    check("an unchanged transcript is not read again (stays 2)",
          row(n).get("schedules") == 2 and pending(n) == 3, row(n))
    os.utime(path, (NOW + 5, NOW + 5))
    got = until(n, lambda x: x.get("schedules") == 3)
    check("its mtime moved: read again -> 3", got.get("schedules") == 3, got)
    # #773: no corpus any more: the stale count goes, missing is unknown
    os.rename(path, path + ".away")
    got = until(n, lambda x: "schedules" not in x)
    check("transcript renamed away -> no key (#773)",
          got.get("name") == n and "schedules" not in got, got)


def shells():
    fast = dict(ENV, DCH_QUESTIONS_TICK_MS="300")
    r = dch("--spawn", "lss", "sh", "-c", "sleep 120", env=fast)
    check("shell spawned", r.returncode == 0, r.stderr)
    got = until("lss", lambda x: "schedules" in x)
    check("a shell -> \"schedules\":0", got.get("schedules") == 0, got)
    slow = dict(ENV, DCH_QUESTIONS_TICK_MS="600000")
    r = dch("--spawn", "lss2", "sh", "-c", "sleep 120", env=slow)
    check("second shell spawned", r.returncode == 0, r.stderr)
    got = row("lss2")
    check("before the first run: no key", got.get("name") == "lss2" and
          "schedules" not in got, got)
    q = dch("--xray", "lss2", "--schedules", "--json")
    got = row("lss2")
    check("a manual --schedules read stores nothing",
          q.returncode == 0 and "schedules" not in got, (q.returncode, got))


def main():
    live_claude()
    shells()
    kill_all()
    print("%s: %d failure(s)" % (os.path.basename(__file__), fails[0]))
    return 1 if fails[0] else 0


if __name__ == "__main__":
    try:
        rc = main()
    finally:
        shutil.rmtree(T, ignore_errors=True)
    sys.exit(rc)
