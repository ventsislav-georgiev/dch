"""--status and --ls-json "state" for a Codex from its rollout (#807).

Codex hides its busy row while an answer streams, and an idle Codex
repaints on its own (focus, caret, resize): fresh pty output either way, so
the screen and the 5 s output heuristic cannot tell. The rollout can: its
last turn event_msg, task_started (turn_started) working, task_complete
(turn_complete) or turn_aborted idle, state_source "codex". An approval is
never in a rollout: the screen's blocked still wins. No rollout (or no
turn event in it): the old screen rules and output heuristic, unchanged,
but for the window title's signs (#808, state_source "title"): "Action
Required" blocked, a spinner glyph standing alone working.

A native `codex` (tests/fake_codex.c) runs tests/fake_codex_tui.py; the
rollout is written here. No real Codex runs; HOME is temporary.

Run:  python3 tests/codex_state_test.py        (uses ./dch)
"""
import isolate  # noqa: F401  first (#930)
import json, os, shutil, subprocess, sys, tempfile, time

HERE = os.path.dirname(os.path.abspath(__file__))
DCH = os.path.abspath(os.environ.get("DCH", os.path.join(HERE, "..", "dch")))
TAG = str(os.getpid())
TID = "019a2222-3333-7444-8555-6666777780a1"
TID2 = "019a2222-3333-7444-8555-6666777780a2"
TID3 = "019a2222-3333-7444-8555-6666777780a3"   # a dead Codex's (#811)
TID4 = "019a2222-3333-7444-8555-6666777780a4"
TID5 = "019a2222-3333-7444-8555-6666777780a5"
TID6 = "019a2222-3333-7444-8555-6666777780a6"   # #814 rows
TID7 = "019a2222-3333-7444-8555-6666777780a7"
TID8 = "019a2222-3333-7444-8555-6666777780a8"
TID9 = "019a2222-3333-7444-8555-6666777780a9"
fails = 0


def check(msg, cond, extra=""):
    global fails
    print("  %s %s%s" % ("ok  " if cond else "FAIL", msg,
                         "" if cond else " (%s)" % (extra,)))
    if not cond:
        fails += 1


def until(fn, timeout=15.0):
    end = time.time() + timeout
    while time.time() < end:
        v = fn()
        if v:
            return v
        time.sleep(0.1)
    return fn()


def line(typ, payload):
    return json.dumps({"timestamp": "2026-12-01T08:00:00.000Z", "type": typ,
                       "payload": payload}, separators=(",", ":")) + "\n"


def ev(t):
    return line("event_msg", {"type": t, "turn_id": "t1"})


def main():
    tmp = os.path.realpath(tempfile.mkdtemp(prefix="dchcxs"))
    home, bindir = os.path.join(tmp, "home"), os.path.join(tmp, "bin")
    codex = os.path.join(home, ".codex")
    day = os.path.join(codex, "sessions", "2026", "12", "01")
    os.makedirs(bindir)
    os.makedirs(day, mode=0o700)
    for d in (home, codex, os.path.join(codex, "sessions")):
        os.chmod(d, 0o700)
    b = subprocess.run(["cc", "-o", os.path.join(bindir, "codex"),
                        os.path.join(HERE, "fake_codex.c")],
                       capture_output=True, text=True, timeout=60)
    if b.returncode:
        print("FAIL: the fake codex does not build:", b.stderr)
        return 1
    env = {k: v for k, v in os.environ.items()
           if not k.startswith(("DCH_", "CLAUDE", "CODEX", "Malloc",
                                "FAKE_"))}
    env.update(HOME=home, XDG_RUNTIME_DIR=tmp,
               XDG_STATE_HOME=os.path.join(tmp, "state"),
               DCH_CONFIG=os.path.join(tmp, "config"), DCH_LOGIN_ENV="0",
               DCH_NO_REMOTE="1", DCH_NO_GITHUB="1", CODEX_HOME=codex,
               FAKE_CODEX_TUI=os.path.join(HERE, "fake_codex_tui.py"),
               PATH=bindir + os.pathsep + env.get("PATH", "/usr/bin:/bin"))
    names = []
    rpath = os.path.join(day, "rollout-2026-12-01T08-00-00-%s.jsonl" % TID)

    def run(*args, extra=None):
        return subprocess.run([DCH] + list(args), capture_output=True,
                              text=True, timeout=60, cwd=tmp,
                              env=dict(env, **(extra or {})))

    def setmode(d, m):
        with open(os.path.join(d, "mode.tmp"), "w") as f:
            f.write(m)
        os.rename(os.path.join(d, "mode.tmp"), os.path.join(d, "mode"))

    def sess(base, mode, tid, cmd=("codex", "--no-daemon")):
        n = base + TAG
        d = os.path.join(tmp, n)
        os.mkdir(d)
        setmode(d, mode)
        names.append(n)
        extra = {"FAKE_CODEX_DIR": d}
        if tid:
            extra["FAKE_CODEX_SNAP_TID"] = tid
        r = run("--spawn", n, "--size", "100x30", *cmd, extra=extra)
        check("%s: spawned" % base, r.returncode == 0, r.stderr)
        until(lambda: "Ask Codex" in run("--read", n).stdout)
        return n, d

    def rollout(*events, tid=TID):
        rpath = os.path.join(day, "rollout-2026-12-01T08-00-00-%s.jsonl"
                             % tid)
        with open(rpath + ".tmp", "w") as f:
            f.write(line("session_meta", {"id": tid, "cwd": tmp,
                                          "cli_version": "0.167.0"}))
            f.write(line("response_item", {
                "type": "message", "role": "user", "content": [
                    {"type": "input_text", "text":
                     'quoted \\"payload\\":{\\"type\\":\\"task_started\\"'}]}))
            for e in events:
                f.write(ev(e))
        os.chmod(rpath + ".tmp", 0o600)
        os.rename(rpath + ".tmp", rpath)

    def row(n):
        r = run("--ls-json")
        try:
            return [x for x in json.loads(r.stdout) if x["name"] == n][0]
        except (ValueError, IndexError):
            return {}

    lite = run("--build").stdout.strip() == "lite"   # no screen mirror

    def expect(label, n, state, src, why=None):
        if lite and src == "screen":
            print("  skip %s: no screen on a lite build" % label)
            return
        want = (state, state, src, why)

        def get():
            s, r = run("--status", n).stdout.strip(), row(n)
            return (s, r.get("state"), r.get("state_source"),
                    r.get("state_reason"))
        got = get()
        # the output rule needs a repaint in the last 5 s: under load the
        # fake's cadence can slip past it, so that source gets 10 s
        if src == "output" and got != want:
            until(lambda: get() == want, 10)
            got = get()
        check("%s: %s/%s/%s" % (label, state, src, why), got == want, got)

    def fresh(n):
        r = row(n)
        return r.get("activity_epoch", 0) and \
            time.time() - r["activity_epoch"] <= 3

    try:
        # an idle Codex repainting (stream mode: fresh output, no busy row)
        rollout("task_started", "task_complete")
        n, d = sess("cxidle", "stream", TID)
        until(lambda: row(n).get("agent") == "codex", 10)
        check("idle redraw: output in the last 5 s", until(lambda: fresh(n),
                                                            5))
        expect("idle (task_complete) through redraws", n, "idle", "codex")
        # streaming an answer: no busy row, the rollout's open turn
        rollout("task_started", "task_complete", "task_started")
        expect("streaming (task_started, no busy row)", n, "working",
               "codex")
        setmode(d, "idle")
        until(lambda: "esc to interrupt" not in run("--read", n).stdout)
        expect("open turn, quiet idle-looking screen", n, "working",
               "codex")
        rollout("task_started", "turn_aborted")
        setmode(d, "stream")
        expect("interrupted (turn_aborted)", n, "idle", "codex")
        rollout("task_complete", "turn_started")
        expect("v2 alias turn_started", n, "working", "codex")
        rollout("turn_started", "turn_complete")
        expect("v2 alias turn_complete", n, "idle", "codex")
        # #921: a relaunched Codex that drew nothing yet; its marker has no
        # start time. Written by hand: this master watches no relaunch
        mark = [os.path.join(b, n + ".sock.relaunch")
                for b, _, fs in os.walk(tmp) if n + ".sock.ver" in fs][0]
        with open(mark, "w") as f:
            f.write("relaunching\n")
        expect("idle, but relaunching", n, "working", "restart")
        os.unlink(mark)
        # #921: relaunched for real, a Codex that never draws (no TUI): its
        # start time ends the wait, as a claude's does
        h, _ = "cxhung" + TAG, names.append("cxhung" + TAG)
        go = os.path.join(tmp, "hung.go")
        run("--spawn", h, "sh", "-c", "while [ ! -e '%s' ]; do sleep 0.05; "
            "done" % go, extra={"FAKE_CODEX_TUI": ""})
        run("--respawn", h, "--", "codex", "--no-daemon")
        open(go, "w").close()
        until(lambda: row(h).get("relaunch") == "relaunching" and
              row(h).get("agent") == "codex", 10)
        expect("a codex relaunched just now", h, "working", "restart")
        near = {"DCH_AGENT_DRAW_MS": "100", "DCH_AGENT_STEP_MS": "100"}
        time.sleep(0.4)
        r = [x for x in json.loads(run("--ls-json", extra=near).stdout)
             if x["name"] == h][0]
        check("a codex that never drew: blocked/restart/never_drew, named",
              (r["state"], r["state_source"], r["relaunch"]) ==
              ("blocked", "restart", "never_drew") and
              "the relaunched codex drew nothing" in
              (r["state_reason"] or ""), r)
        r = run("--wait", h, "--state", "idle,blocked", "--timeout", "3000",
                extra=near)
        check("--wait --state idle,blocked returns on it", r.returncode == 0,
              (r.returncode, r.stdout))
        # an approval is never persisted: the screen's blocked wins
        rollout("task_started")
        setmode(d, "dialog")
        until(lambda: "Press enter" in run("--read", n).stdout)
        expect("approval dialog on screen", n, "blocked", "screen")
        # a long tail: the event before 256 KB of output is out of reach
        setmode(d, "stream")
        until(lambda: "Press enter" not in run("--read", n).stdout)
        rollout("task_complete")
        with open(rpath, "a") as f:
            f.write(line("response_item", {"type": "message",
                                           "role": "assistant",
                                           "content": "x" * 300000}))
        expect("turn event past the tail: the old path", n, "working",
               "output")
        # no turn event yet: the old path
        rollout()
        expect("rollout with no turn event: output", n, "working", "output")

        # no rollout for the thread: the old screen rules and heuristic
        m, e = sess("cxnone", "busy", TID2)
        until(lambda: "to interrupt)" in run("--read", m).stdout)
        expect("no rollout, busy row", m, "working", "screen")
        setmode(e, "stream")
        time.sleep(0.5)
        expect("no rollout, streaming: output", m, "working", "output")
        setmode(e, "dialog")
        until(lambda: "Press enter" in run("--read", m).stdout)
        expect("no rollout, dialog", m, "blocked", "screen")

        # #808: the title's signs (herdr's codex.toml), with no rollout:
        # "Action Required" blocked, a spinner glyph alone working; its
        # idle (any other title) is not taken
        def ctitle(d, t):
            with open(os.path.join(d, "title.tmp"), "w") as f:
                f.write(t)
            os.rename(os.path.join(d, "title.tmp"), os.path.join(d, "title"))
        ctitle(e, "⠋ my-project")
        setmode(e, "stream")
        until(lambda: row(m).get("state_source") == "title", 5)
        expect("no rollout, spinner title", m, "working", "title")
        ctitle(e, "Action Required - my-project")
        until(lambda: row(m).get("state") == "blocked", 5)
        expect("no rollout, Action Required title", m, "blocked", "title")
        ctitle(e, "my-project ⠋x")
        until(lambda: row(m).get("state_source") != "title", 5)
        expect("no rollout, a title with no sign: output", m, "working",
               "output")
        ctitle(e, "my-project ⠋")
        setmode(e, "dialog")
        until(lambda: "Press enter" in run("--read", m).stdout)
        expect("dialog on screen beats a spinner title", m, "blocked",
               "screen")

        # NIT-XI60 (#811): a turn event nested in a payload (an MCP
        # tool's structured result) is no turn event of the rollout's
        rollout("task_started")
        with open(rpath, "a") as f:
            f.write(line("event_msg", {
                "type": "mcp_tool_call_end", "call_id": "m1",
                "result": {"structuredContent": {
                    "payload": {"type": "task_complete"}}}}))
        expect("nested payload task_complete mid-turn", n, "working",
               "codex")
        # the rollout wins over the title (#808)
        ctitle(d, "Action Required")
        time.sleep(1)
        expect("rollout beats an Action Required title", n, "working",
               "codex")

        # LOW-XI58 (#811): a Codex typed into a shell (no bridge marker)
        # after an earlier Codex of the session died mid-turn: that one's
        # snapshot, written before this Codex started, is not this one's
        s3 = os.path.join(codex, "shell_snapshots", TID3 + ".1.sh")
        rollout("task_started", tid=TID3)
        o, od = sess("cxdead", "stream", None, ("sh", "-c", "codex; :"))
        with open(s3, "w") as f:
            f.write("# Snapshot file\nexport DCH_SESSION=%s\n" % o)
        old = time.time() - 60
        os.utime(s3, (old, old))
        until(lambda: row(o).get("agent") == "codex", 10)
        r = row(o)
        check("dead Codex's snapshot: not its thread (not working/codex)",
              r.get("state_source") != "codex" and
              run("--status", o).stdout.strip() in ("idle", "working"),
              (r.get("state"), r.get("state_source")))
        # its first turn: its own snapshot beside the dead one, not
        # ambiguous
        rollout("task_started", "task_complete", tid=TID4)
        with open(os.path.join(codex, "shell_snapshots", TID4 + ".1.sh"),
                  "w") as f:
            f.write("# Snapshot file\nexport DCH_SESSION=%s\n" % o)
        expect("its own snapshot beside the dead one", o, "idle", "codex")
        # `codex resume <id>`: the thread's older snapshot is still its
        rollout("task_started", "task_complete", tid=TID5)
        p, pd = sess("cxres", "stream", None,
                     ("sh", "-c", "codex resume %s; :" % TID5))
        s5 = os.path.join(codex, "shell_snapshots", TID5 + ".1.sh")
        with open(s5, "w") as f:
            f.write("# Snapshot file\nexport DCH_SESSION=%s\n" % p)
        os.utime(s5, (old, old))
        until(lambda: row(p).get("agent") == "codex", 10)
        expect("codex resume <id>: its older snapshot kept", p, "idle",
               "codex")

        # #814: `codex resume --last` names no id: before its first turn
        # the newest snapshot of the session older than its start is its
        # thread; two ids at the same newest mtime are ambiguous; the
        # picker (`codex resume`) gets no guess
        def snap(n, tid, ns):
            sp = os.path.join(codex, "shell_snapshots", tid + ".1.sh")
            with open(sp, "w") as f:
                f.write("# Snapshot file\nexport DCH_SESSION=%s\n" % n)
            os.utime(sp, ns=(ns, ns))

        def not_codex(label, n):
            until(lambda: row(n).get("agent") == "codex", 10)
            r = row(n)
            check(label, r.get("state_source") != "codex" and
                  run("--status", n).stdout.strip() in ("idle", "working"),
                  (r.get("state"), r.get("state_source")))
        ons = int(old * 1e9)
        rollout("task_started", tid=TID6)
        rollout("task_started", "task_complete", tid=TID7)
        q, qd = sess("cxlast", "stream", None,
                     ("sh", "-c", "codex resume --last; :"))
        snap(q, TID6, ons - 60 * 10**9)
        snap(q, TID7, ons)
        until(lambda: row(q).get("agent") == "codex", 10)
        expect("codex resume --last: the newest older snapshot", q, "idle",
               "codex")
        rollout("task_started", tid=TID9)
        snap(q, TID9, time.time_ns())
        expect("codex resume --last: its own snapshot wins", q, "working",
               "codex")
        t, td = sess("cxlasttie", "stream", None,
                     ("sh", "-c", "codex resume --last; :"))
        snap(t, TID6, ons)
        snap(t, TID7, ons)
        not_codex("codex resume --last: two ids at the newest mtime are "
                  "ambiguous", t)
        rollout("task_started", "task_complete", tid=TID8)
        u, ud = sess("cxpick", "stream", None,
                     ("sh", "-c", "codex resume; :"))
        snap(u, TID8, ons)
        not_codex("codex resume (the picker): no guess", u)

        # LOW-XI59 (#812): 1000 other snapshots (~23 KB each, newer than
        # every Codex, so none is skipped by its start) and 10 Codex rows:
        # one --ls-json read each snapshot once per row (1.240.0, macOS:
        # 0.83-1.2 s); the per-process memo reads each once (0.18-0.22 s
        # here). Best of 3 under 0.6 s; each row still its own thread.
        snaps = os.path.join(codex, "shell_snapshots")
        pad = "# a shell snapshot's functions and aliases, padding\n" * 450
        for i in range(1000):
            with open(os.path.join(snaps, "019b0000-0000-7000-8000-%012d.1.sh"
                                   % i), "w") as f:
                f.write("# Snapshot file\n" + pad +
                        "export DCH_SESSION=other%d\n" % i)
        many = {}
        for i in range(10):
            tid = "019a2222-3333-7444-8555-%012d" % (900 + i)
            rollout("task_started", *(("task_complete",) if i % 2 else ()),
                    tid=tid)
            n = "cxmany%d_%s" % (i, TAG)
            names.append(n)
            r = run("--spawn", n, "codex", "--no-daemon",
                    extra={"FAKE_CODEX_SNAP_TID": tid, "FAKE_CODEX_TUI": ""})
            check("cxmany%d: spawned" % i, r.returncode == 0, r.stderr)
            many[n] = "idle" if i % 2 else "working"
        for x in os.listdir(snaps):
            os.utime(os.path.join(snaps, x))

        def states():
            r = run("--ls-json")
            try:
                return {x["name"]: (x.get("state"), x.get("state_source"))
                        for x in json.loads(r.stdout) if x["name"] in many}
            except ValueError:
                return {}
        want = {n: (s, "codex") for n, s in many.items()}
        got = until(lambda: states() == want and want, 20) and states()
        check("1000 snapshots, 10 Codex rows: each its own thread",
              got == want, got)
        took = []
        for _ in range(3):
            t0 = time.time()
            run("--ls-json")
            took.append(time.time() - t0)
        if os.environ.get("DCH_TEST_NO_BUDGET"):  # sanitizer build (0.97 s)
            print("  skip 1000-snapshot --ls-json budget (sanitizer build)")
        else:
            check("1000 snapshots, 10 Codex rows: --ls-json best %.3f s < 0.6"
                  % min(took), min(took) < 0.6, took)
    finally:
        for n in names:
            run("-k", n)
        shutil.rmtree(tmp, ignore_errors=True)
    print("FAIL" if fails else "OK", "codex_state_test: %d failure(s)" % fails)
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
