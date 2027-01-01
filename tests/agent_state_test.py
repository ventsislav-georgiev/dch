"""--status and --ls-json "state" for a Claude Code (#806, Prosper #2260).

An idle Claude Code redraws on its own (a client's focus-in repaint and caret
shape, its status line, the "N shells still running" notice, a subagent
panel tick): fresh pty output that the 5 s output heuristic read as
"working". Each such source, with output in the last 5 s, must read idle:
from the session record's status (state_source "claude") and, with no
record, from the screen's prompt box ("screen"). Positives: record busy is
working, waiting is blocked with its waitingFor as state_reason, "shell" is
idle with reason "shell"; a busy footer or spinner row with no record is
working from the screen, a compaction its reason; a dead pid's record and a
record with no status fall through to the screen; a program no rule knows
still reads working from its output. With no record, the window title's
signs (#808): a spinner glyph working, "✳ " idle, state_source "title",
only while that Claude holds the foreground; the record and a screen
blocker win over it.

The fake Claude (tests/fake_claude.py as `claude`) only; no real Claude runs.
HOME and the runtime dir are temporary.

Run:  python3 tests/agent_state_test.py        (uses ./dch)
"""
import isolate  # noqa: F401  first (#930)
import json, os, shutil, signal, stat, subprocess, sys, tempfile, time

HERE = os.path.dirname(os.path.abspath(__file__))
DCH = os.path.abspath(os.environ.get("DCH", os.path.join(HERE, "..", "dch")))
TAG = str(os.getpid())
fails = 0
# A loop typed at an interactive bash. In a sh that traps INT: bash running
# the loop itself now and then loses a ^C that lands as it starts the next
# sleep, with no dch around too, and the loop goes on (#931).
LOOP = "sh -c 'trap exit INT; while :; do echo tick; sleep 1; done'\r"


def check(msg, cond, extra=""):
    global fails
    print("  %s %s%s" % ("ok  " if cond else "FAIL", msg,
                         "" if cond else " (%s)" % (extra,)))
    if not cond:
        fails += 1


def dch_start(pid):
    """dch's reading of pid's procStart (bridge.c process_start): on Linux
    btime + starttime/HZ truncated, else ps. For failure details (#868)."""
    import time as _t
    try:
        with open("/proc/%s/stat" % pid) as f:
            tk = int(f.read().rsplit(")", 1)[1].split()[19])
        with open("/proc/stat") as f:
            bt = int([l for l in f if l.startswith("btime")][0].split()[1])
        return _t.strftime("%a %b %e %H:%M:%S %Y", _t.gmtime(
            bt + tk // os.sysconf("SC_CLK_TCK")))
    except (OSError, ValueError, IndexError):
        return subprocess.run(
            ["/bin/ps", "-o", "lstart=", "-p", str(pid)],
            capture_output=True, text=True,
            env={"LC_ALL": "C", "TZ": "UTC"}).stdout.strip()


def until(fn, timeout=15.0):
    end = time.time() + timeout
    while time.time() < end:
        v = fn()
        if v:
            return v
        time.sleep(0.1)
    return fn()


def main():
    tmp = os.path.realpath(tempfile.mkdtemp(prefix="dchst"))
    home, bindir, fc = (os.path.join(tmp, d) for d in ("home", "bin", "fc"))
    for d in (home, bindir, fc):
        os.makedirs(d)
    sdir = os.path.join(home, ".claude", "sessions")
    os.makedirs(sdir, mode=0o700)
    fake = os.path.join(bindir, "claude")
    shutil.copy(os.path.join(HERE, "fake_claude.py"), fake)
    os.chmod(fake, os.stat(fake).st_mode | stat.S_IXUSR)
    env = {k: v for k, v in os.environ.items()
           if not k.startswith(("DCH_", "CLAUDE", "CODEX", "Malloc",
                                "FAKE_"))}
    env.update(HOME=home, XDG_RUNTIME_DIR=tmp,
               XDG_STATE_HOME=os.path.join(tmp, "state"),
               DCH_CONFIG=os.path.join(tmp, "config"), DCH_LOGIN_ENV="0",
               DCH_NO_REMOTE="1", DCH_NO_GITHUB="1", FAKE_CLAUDE_DIR=fc,
               PATH=bindir + os.pathsep + env.get("PATH", "/usr/bin:/bin"))
    names = []
    extra = []      # fake Claude pids to kill at the end (#813)

    def run(*args):
        return subprocess.run([DCH] + list(args), capture_output=True,
                              text=True, timeout=60, cwd=tmp, env=env)

    def ctl(n, c):
        with open(os.path.join(fc, n + ".ctl.tmp"), "w") as f:
            json.dump(c, f)
        os.rename(os.path.join(fc, n + ".ctl.tmp"),
                  os.path.join(fc, n + ".ctl"))

    def row(n):
        r = run("--ls-json")
        try:
            return [x for x in json.loads(r.stdout) if x["name"] == n][0]
        except (ValueError, IndexError):
            return {}

    def status(n):
        return run("--status", n).stdout.strip()

    def spawn(base, *cmd, c=None):
        n = base + TAG
        names.append(n)
        if c is not None:
            ctl(n, c)
        r = run("--spawn", n, "--size", "100x30", *cmd)
        check("%s: spawned" % base, r.returncode == 0, r.stderr)
        return n

    def screen(n):
        return run("--read", n).stdout

    def fresh(n, c):
        """Flip the knobs, wait for the repaint's activity stamp."""
        ep0 = row(n).get("activity_epoch", 0)
        time.sleep(1.1)             # the master stamps at most 1/s
        ctl(n, c)
        ok = until(lambda: row(n).get("activity_epoch", 0) > ep0, 8)
        return ok and time.time() - row(n)["activity_epoch"] <= 3

    lite = run("--build").stdout.strip() == "lite"   # no screen mirror

    def expect(label, n, state, src, why=None, diag=None):
        if lite and src == "screen":
            print("  skip %s: no screen on a lite build" % label)
            return
        s, r = status(n), row(n)
        got = (s, r.get("state"), r.get("state_source"),
               r.get("state_reason"))
        check("%s: %s/%s/%s" % (label, state, src, why),
              got == (state, state, src, why),
              got if diag is None else "%s; %s" % (got, diag))

    try:
        rec = spawn("strec", "claude", c={})
        norec = spawn("stnorec", "claude", c={"norec": True})
        for n in (rec, norec):
            until(lambda n=n: "Try" in screen(n))
        check("a record for the one, none for the other",
              len(os.listdir(sdir)) == 1, os.listdir(sdir))

        # every redraw of an idle Claude: output fresh, state idle
        sources = [
            ("caret/focus", [{"emit": "\033[2 q\033[?25l\033[?25h"},
                             {"emit": "\033[I\033[5 q\033[?12h\033[?25h"}]),
            ("status line", [{"footer": ["  Opus · ctx 41% · 08:01:03"]},
                             {"footer": ["  Opus · ctx 41% · 08:01:04"]}]),
            ("shells notice", [{"footer": ["  2 shells still running"]},
                               {"footer": ["  3 shells still running"]}]),
            ("subagent tick", [{"subagents": 1, "footer": ["  4s"]},
                               {"subagents": 2, "footer": ["  5s"]}]),
        ]
        for n, base, src in ((rec, {}, "claude"),
                             (norec, {"norec": True}, "screen")):
            for label, steps in sources:
                for i, c in enumerate(steps):
                    ok = fresh(n, dict(base, **c))
                    check("%s %s %d: output in the last 5 s" %
                          (label, src, i), ok)
                    expect("%s %s %d" % (label, src, i), n, "idle", src)

        # the record says so
        fresh(rec, {"shell": True})
        until(lambda: row(rec).get("state_reason") == "shell", 5)
        expect("record shell", rec, "idle", "claude", "shell")
        fresh(rec, {"peer": {"status": "waiting",
                             "waitingFor": "dialog open"}})
        until(lambda: row(rec).get("state") == "blocked", 5)
        expect("record waiting", rec, "blocked", "claude", "dialog open")
        # its own report over OSC 7501 goes first (#939), the record still
        # says what an idle one runs
        if not lite:
            osc = "\033]7501;state=%s\033\\"
            for what, c, want in (
                    ("report over busy", {"busy": True, "emit": osc % "done"},
                     ("idle", "program")),
                    ("report over shell", {"shell": True,
                                           "emit": osc % "idle"},
                     ("idle", "program", "shell")),
                    ("report of an error over shell", {
                        "shell": True, "emit": osc % "error"},
                     ("idle", "program", "error"))):
                fresh(rec, c)
                until(lambda: row(rec).get("state_source") == "program", 5)
                expect(what, rec, *want)
            # a dialog the report does not know (/model): the record's wait
            for st in "idle", "working":
                fresh(rec, {"emit": osc % st, "peer": {
                    "status": "waiting", "waitingFor": "dialog open"}})
                until(lambda: (row(rec).get("program_status") or {}).get(
                    "state") == st, 5)
                expect("record waiting under a report of " + st, rec,
                       "blocked", "claude", "dialog open")
            fresh(rec, {"emit": osc % "blocked:kind=permission"})
            until(lambda: row(rec).get("state_source") == "program", 5)
            expect("record waiting, report blocked", rec, "blocked",
                   "program", "permission")
            fresh(rec, {"emit": osc % "clear"})
            until(lambda: row(rec).get("state_source") == "claude", 5)
            # #995: each word of the program against each of the record. At
            # a turn's end Claude Code may say "working" on while a shell
            # runs; the record knows better, and only then
            def recorded():
                for f in os.listdir(sdir):
                    with open(os.path.join(sdir, f)) as fd:
                        return json.load(fd).get("status")

            def says(n, st, prog, **c):
                """The record's status and the program's word, both in."""
                if st:
                    c["peer"] = dict(status=st, **(
                        {"waitingFor": "dialog open"} if st == "waiting"
                        else {}))
                else:
                    c["norec"] = True
                ctl(n, dict(c, emit=osc % (prog or "clear")))
                word = prog and prog.split(":")[0]
                check("#995 %s/%s: both in" % (prog, st), until(
                    lambda: (not st or recorded() == st) and
                    ((row(n).get("program_status") or {}).get("state")
                     == word), 8))

            ask = "blocked:kind=permission"
            for st in "shell", "monitor", "agent", "busy", "waiting", \
                    "idle", None:
                bg = st if st in ("shell", "monitor", "agent") else None
                own = {"busy": ("working", "claude"), None: (
                    "idle", "screen"), "waiting": (
                    "blocked", "claude", "dialog open")}.get(
                        st, ("idle", "claude", bg))
                for prog, want in (
                        ("working", own if bg or st == "waiting"
                         else ("working", "program")),
                        ("done", own if st == "waiting"
                         else ("idle", "program", bg)),
                        (ask, ("blocked", "program", "permission")),
                        (None, own)):
                    n = rec if st else norec
                    says(n, st, prog)
                    expect("#995 program %s, record %s" % (prog, st), n,
                           *want)
            ctl(norec, {"norec": True, "emit": osc % "clear"})
            # a compaction on the screen is work whatever the record says
            says(rec, "shell", "working",
                 above=["✻ Compacting conversation… (5s)"])
            expect("#995 record shell, compacting", rec, "working",
                   "program", "compacting")

            # two turns as a follower sees them: one change to idle each, at
            # the turn's end, none when the shell ends. --wait sees the same
            def wait(ms):
                r = run("--wait", rec, "--state", "idle", "--timeout", ms)
                return r.returncode, r.stdout.strip()
            says(rec, "busy", "working")
            fo = os.path.join(tmp, "follow")
            with open(fo, "w") as f:
                fp = subprocess.Popen([DCH, "--ls-json", "--follow"],
                                      stdout=f, cwd=tmp, env=env)

            def seen():
                with open(fo) as f:
                    got = [[r["state"] for r in json.loads(l)
                            if r["name"] == rec][0]
                           for l in f if l.endswith("\n")]
                return [s for i, s in enumerate(got)
                        if not i or got[i - 1] != s]
            try:
                want = ["working"]
                for turn in 1, 2:
                    until(lambda: seen() == want, 10)
                    check("#995 turn %d: --wait idle goes on waiting" % turn,
                          wait("500") == (2, ""))
                    says(rec, "shell", "working")
                    check("#995 turn %d over, a shell runs: --wait returns" %
                          turn, wait("5000") == (0, "idle"))
                    want.append("idle")
                    until(lambda: seen() == want, 10)
                    if turn == 1:
                        says(rec, "busy", "working")
                        want.append("working")
                says(rec, "idle", "done")
                time.sleep(4.5)         # two looks of the follower
                check("#995 followed: idle once per turn", seen() == want,
                      (seen(), want))
            finally:
                fp.terminate()
                fp.wait()
            ctl(rec, {"emit": osc % "clear"})
            until(lambda: row(rec).get("program_status") is None, 5)
        ctl(rec, {"busy": True})
        until(lambda: row(rec).get("state") == "working", 5)
        expect("record busy", rec, "working", "claude")
        ctl(rec, {})
        until(lambda: row(rec).get("state") == "idle", 8)
        # no status in the record: it does not count, the screen does
        fresh(rec, {"peer": {"status": None}})
        expect("record without status", rec, "idle", "screen")
        # an unknown status word does not count either (#809)
        for w in ("frobnicate", "BUSY"):
            fresh(rec, {"peer": {"status": w}})
            until(lambda: row(rec).get("state_source") != "claude", 5)
            expect("record status %s" % w, rec, "idle", "screen")
        ctl(rec, {})

        # no record: the screen's busy rows
        nr = {"norec": True}
        fresh(norec, dict(nr, above=["✻ Pondering… (3s · "
                                     "esc to interrupt)"]))
        expect("screen busy footer", norec, "working", "screen")
        fresh(norec, dict(nr, above=["✻ Pondering… (4s · "
                                     "↓ 1.2k tokens)"]))
        expect("screen spinner row", norec, "working", "screen")
        fresh(norec, dict(nr, above=["✻ Compacting conversation"
                                     "… (5s)"]))
        expect("screen compacting", norec, "working", "screen",
               "compacting")
        # reply lines that only look like a spinner row (#809): no timer
        # after the ellipsis, or the glyph not at column 0
        for line in ("* Reading files… (3 of 5 done)", "· Step 2… (1/3)",
                     "✳ Note… (2 items)", "   * Loading… (12 MB)"):
            fresh(norec, dict(nr, above=[line]))
            expect("reply line %r" % line, norec, "idle", "screen")
        fresh(norec, dict(nr, above=["✻ Pondering… (1m 2s · "
                                     "↑ 1.2k tokens · esc to interrupt)"]))
        expect("screen spinner row 1m", norec, "working", "screen")
        # past an hour (#813): "(1h", with no "esc to interrupt" on the row
        fresh(norec, dict(nr, above=["✻ Pondering… (1h 2m 3s · "
                                     "↑ 3k tokens)"]))
        expect("screen spinner row 1h", norec, "working", "screen")
        # a dead pid's busy record does not join
        p = subprocess.Popen(["/usr/bin/true"])
        p.wait()
        with open(os.path.join(sdir, "%d.json" % p.pid), "w") as f:
            json.dump({"pid": p.pid, "sessionId": "x", "kind": "interactive",
                       "version": "2.1.332", "status": "busy"}, f)
        fresh(norec, dict(nr, footer=["  dead"]))
        expect("dead pid record", norec, "idle", "screen")

        # #808: the window title's signs (herdr's claude.toml), for a
        # Claude with no record: a spinner glyph working, "✳ " idle
        spin = "\033]0;⠂ Fix the bug\007"

        def title(n):
            for d, _, fs in os.walk(tmp):
                if n + ".sock.title" in fs:
                    with open(os.path.join(d, n + ".sock.title"), "rb") as f:
                        return f.read()
            return None
        fresh(norec, dict(nr, emit=spin))
        expect("title braille spinner, no record", norec, "working",
               "title")
        fresh(norec, dict(nr, emit="\033]2;◐ Fix the bug\033\\"))
        expect("title half-circle spinner (ESC \\)", norec, "working",
               "title")
        fresh(norec, dict(nr, emit="\033]0;✳ Claude Code\007"))
        expect("title ✳, no record", norec, "idle", "title")
        # split across two pty reads
        fresh(norec, dict(nr, emit=spin))
        fresh(norec, dict(nr, emit_split=["\033]0;✳ Cl", "aude Code\007"]))
        until(lambda: title(norec) == "✳ Claude Code".encode(), 5)
        check("title split across reads: stitched",
              title(norec) == "✳ Claude Code".encode(), title(norec))
        expect("title split across reads", norec, "idle", "title")
        # over-long: capped at 256 bytes; control bytes (C0, DEL, C1) out
        fresh(norec, dict(nr, emit="\033]0;✳ " + "é" * 400 + "\007"))
        t = until(lambda: (title(norec) or b"").startswith("✳ é".encode())
                  and title(norec), 5) or b""
        check("over-long title capped at 256 bytes, whole UTF-8",
              len(t) <= 256 and len(t) >= 250 and
              t.decode("utf-8", "strict") == "✳ " + "é" * ((len(t) - 4) // 2),
              (len(t), t[-4:]))
        expect("over-long title", norec, "idle", "title")
        fresh(norec, dict(nr, emit="\033]0;✳ a\001b\177c\x9d\033\\"))
        until(lambda: title(norec) == "✳ abc".encode(), 5)
        check("control bytes dropped from the title",
              title(norec) == "✳ abc".encode(), title(norec))
        # #818: several titles in one pty read: the last is in the file
        fresh(norec, dict(nr, emit="\033]0;first\007\033]0;second\007"
                          "\033]2;✳ last\033\\"))
        until(lambda: title(norec) == "✳ last".encode(), 5)
        check("several titles in one chunk: the final one",
              title(norec) == "✳ last".encode(), title(norec))

        def tfile():
            for d, _, fs in os.walk(tmp):
                if norec + ".sock.title" in fs:
                    return os.path.join(d, norec + ".sock.title")

        # trailing spinner frames (Codex) leave the file alone
        fresh(norec, dict(nr, emit="\033]0;proj ⠋\007"))
        until(lambda: title(norec) == "proj ⠋".encode(), 5)
        check("trailing spinner title written", title(norec) ==
              "proj ⠋".encode(), title(norec))
        m0 = os.stat(tfile()).st_mtime_ns
        for g in ("⠙", "⠹", "◐"):
            fresh(norec, dict(nr, emit="\033]0;proj %s\007" % g))
        check("trailing spinner frames: file not rewritten",
              os.stat(tfile()).st_mtime_ns == m0 and
              title(norec) == "proj ⠋".encode(),
              (os.stat(tfile()).st_mtime_ns - m0, title(norec)))
        # a spinner title to one without (and back) is a change
        fresh(norec, dict(nr, emit="\033]0;proj\007"))
        until(lambda: title(norec) == b"proj", 5)
        check("spinner to no spinner: written", title(norec) == b"proj",
              title(norec))
        fresh(norec, dict(nr, emit="\033]0;proj ⠙\007"))
        until(lambda: title(norec) == "proj ⠙".encode(), 5)
        check("no spinner to spinner: written",
              title(norec) == "proj ⠙".encode(), title(norec))
        # strict UTF-8: overlong, surrogate, above U+10FFFF dropped
        fresh(norec, dict(nr, emit="\033]0;a\udce0\udc80\udc80b\udced"
                          "\udca0\udc80c\udcf4\udc90\udc80\udc80d"
                          "\udcf0\udc80\udc80\udc80e\udce2\udc82"
                          "\udcacf\007"))
        until(lambda: title(norec) == "abcde€f".encode(), 5)
        check("overlong, surrogate and >U+10FFFF dropped from the title",
              title(norec) == "abcde€f".encode(), title(norec))

        # #818: -k after a SIGKILLed master leaves no .title/.ver/.allowed
        kn = spawn("stkl", "claude", c={"norec": True,
                                        "emit": "\033]0;✳ x\007"})
        until(lambda: title(kn), 10)
        mp = [int(l.split(None, 1)[0]) for l in subprocess.run(
            ["ps", "-axo", "pid=,args="], capture_output=True, text=True,
            errors="replace").stdout.splitlines()
            if " --master-of " in l and "/" + kn + ".sock " in l]
        check("kill row: one master found", len(mp) == 1, mp)
        kd = None
        for d, _, fs in os.walk(tmp):
            if kn + ".sock.title" in fs:
                kd = d
        if kd and mp:
            with open(os.path.join(kd, kn + ".sock.allowed"), "w") as f:
                f.write("x")
            check("kill row: .ver written",
                  os.path.exists(os.path.join(kd, kn + ".sock.ver")))
            os.kill(mp[0], signal.SIGKILL)
            time.sleep(0.5)
            run("-k", kn)
            left = [x for x in os.listdir(kd)
                    if x.startswith(kn + ".sock.") and
                    x.split(".sock.")[1] in ("title", "ver", "allowed")]
            check("-k after kill -9: no .title/.ver/.allowed left",
                  not left, left)
        # a screen blocker still wins over a working title
        fresh(norec, dict(nr, emit=spin, dialog=True))
        expect("dialog on screen beats a spinner title", norec, "blocked",
               "screen")
        # the record wins over the title
        fresh(rec, {"emit": spin})
        expect("record beats a spinner title", rec, "idle", "claude")
        ctl(rec, {})
        fresh(norec, dict(nr, emit="\033]0;plain\007"))
        expect("a title with no sign: the screen", norec, "idle", "screen")

        # a program no rule knows: its output
        sh = spawn("stsh", "sh", "-c", "while :; do echo tick; sleep 1; done")
        until(lambda: row(sh).get("activity_epoch"), 5)
        time.sleep(1.5)
        expect("plain program output", sh, "working", "output")

        # Q8 (#809): a Claude suspended with Ctrl-Z leaves its prompt box
        # on screen; a loop in front of the shell is what runs now
        q8 = spawn("stq8", "bash", "--norc", "--noprofile", "-i")
        until(lambda: "$" in screen(q8), 10)
        run("--send", q8, "claude\r")
        ev = os.path.join(fc, q8 + ".log")

        def fstart(key="pid"):
            try:
                with open(ev) as f:
                    return [json.loads(l)[key] for l in f
                            if '"start"' in l][0]
            except (OSError, ValueError, IndexError, KeyError):
                return None

        def fpid():
            return fstart()
        pid = until(fpid, 15)
        until(lambda: row(q8).get("state_source") == "claude", 10)
        expect("q8 Claude in front", q8, "idle", "claude")
        os.killpg(os.getpgid(pid), signal.SIGTSTP)
        until(lambda: row(q8).get("claude_foreground") is False, 10)
        run("--send", q8, LOOP)
        time.sleep(3)
        expect("q8 suspended, a loop in front", q8, "working", "output")
        run("--send", q8, "\x03")
        time.sleep(0.5)
        run("--send", q8, "fg\r")
        until(lambda: row(q8).get("claude_foreground") is True, 10)
        until(lambda: row(q8).get("state_source") == "claude", 10)
        expect("q8 fg: the record again", q8, "idle", "claude",
               diag="procStart record %r, dch reads %r (pid %s)" % (
                   fstart("procStart"), dch_start(pid), pid))

        # #808: an exited or suspended Claude's last title stays; it
        # counts only while the Claude holds the foreground
        tl = spawn("sttl", "bash", "--norc", "--noprofile", "-i",
                   c={"norec": True, "emit": "\033]0;✳ Claude Code\007"})
        until(lambda: "$" in screen(tl), 10)
        run("--send", tl, "claude\r")
        tev = os.path.join(fc, tl + ".log")

        def tpid():
            try:
                with open(tev) as f:
                    return [json.loads(l)["pid"] for l in f
                            if '"start"' in l][0]
            except (OSError, ValueError, IndexError, KeyError):
                return None
        tp = until(tpid, 15)
        extra.append(tp)
        until(lambda: row(tl).get("state_source") == "title", 10)
        expect("title: Claude in front", tl, "idle", "title")
        os.killpg(os.getpgid(tp), signal.SIGTSTP)
        until(lambda: row(tl).get("claude_foreground") is False, 10)
        run("--send", tl, LOOP)
        time.sleep(3)
        expect("title: Claude suspended, a loop in front", tl, "working",
               "output")
        run("--send", tl, "\x03")

        # #813: several Claudes under one shell. Any of them in front reads
        # by the Claude rules (no single record: its screen), not only the
        # shallowest, which ties and can be a suspended one; none in front,
        # the shell's program. --status and --ls-json agree.
        mc = spawn("stmc", "bash", "--norc", "--noprofile", "-i")
        until(lambda: "$" in screen(mc), 10)
        mev = os.path.join(fc, mc + ".log")

        def fpids():
            try:
                with open(mev) as f:
                    return [json.loads(l)["pid"] for l in f
                            if '"start"' in l]
            except (OSError, ValueError, KeyError):
                return []

        def start_claude(k):
            run("--send", mc, "claude\r")
            ps = until(lambda: len(fpids()) >= k and fpids(), 15)
            time.sleep(1.5)
            return ps[k - 1]

        def tstp(pid):
            os.killpg(os.getpgid(pid), signal.SIGTSTP)
            time.sleep(1.5)

        a = start_claude(1)
        extra.append(a)
        tstp(a)
        b = start_claude(2)
        extra.append(b)
        for i in (1, 2):
            check("2 Claudes, B in front: redraw %d" % i,
                  fresh(mc, {"footer": ["  Opus · ctx 4%d%%" % i]}))
            expect("2 Claudes, A suspended, B in front %d" % i, mc,
                   "idle", "screen")
        if not lite:    # #995: two records, neither counts
            check("2 Claudes: the program says working", fresh(mc, {
                "peer": {"status": "shell"},
                "emit": "\033]7501;state=working\033\\"}))
            until(lambda: row(mc).get("state_source") == "program", 5)
            expect("2 Claudes with a shell, the program working", mc,
                   "working", "program")
            fresh(mc, {"emit": "\033]7501;state=clear\033\\"})
        tstp(b)
        run("--send", mc, "fg %1\r")
        time.sleep(1.5)
        check("2 Claudes, A in front: redraw",
              fresh(mc, {"footer": ["  Opus · ctx 43%"]}))
        expect("2 Claudes, B suspended, A in front", mc, "idle", "screen")
        tstp(a)
        run("--send", mc, LOOP)
        time.sleep(3)
        expect("2 Claudes suspended, a loop in front", mc, "working",
               "output")
        run("--send", mc, "\x03")
        time.sleep(0.5)
        c3 = start_claude(3)
        extra.append(c3)
        check("3 Claudes, C in front: redraw",
              fresh(mc, {"footer": ["  Opus · ctx 44%"]}))
        expect("3 Claudes, A and B suspended, C in front", mc, "idle",
               "screen")
    finally:
        for p in extra:     # the fakes this test stopped
            try:
                os.kill(p, signal.SIGKILL)
            except OSError:
                pass
        for n in names:
            run("-k", n)
        shutil.rmtree(tmp, ignore_errors=True)
    print("FAIL" if fails else "OK", "agent_state_test: %d failure(s)" % fails)
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
