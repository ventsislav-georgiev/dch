"""At most restart_agents_max agents are relaunched at the same time (#928).

17 sessions relaunched at once after an upgrade loaded the machine so much
that relaunches timed out. `dch --restart --include-agents` pauses all of its
agents at once, then takes one of N slots (flock on
<state>/dch/restart-slot.<k>) for each that is ready, from right before its
/exit to the relaunched one's first draw, over all dch processes.

  A  8 sessions, limit 3, one process: all paused before the first /exit,
     never more than 3 between /exit and the first draw (the fakes' logs),
     all ok, phase "queued" at most once each, after "pausing". Three of them
     stay busy after the pause: the others restart meanwhile.
  B  the same with 8 processes; with every slot held all 8 are paused.
  C  ctrl+c while waiting types the resume message.
  D  the setting: not a number is 3, over 64 is 64, 4 is 4, 0 is no limit.
     Waiting longer than the time limit is no failure; replaced meanwhile:
     claude_exited; a draft that came as the slot got free: no /exit, the
     slot is free again, and it goes on once the draft is gone.
  E  a restart that fails, or never draws, frees its slot in its own process.
  F  limit 1: a holder killed with SIGKILL frees its slot, and so does one
     that drew, before it is done; never two at once.
  G  a Codex waits for a slot, paused; --stop does not wait; no usable slot
     file or folder: no limit.
  H  #934: who waits names the holders its slot files tell of (C: none, F: a
     real dch, suspended); of bad files none; one suspended later is said
     once more. Its slots and sessions are its own, beside C to E.

A and B are restart_slots_test.py, the rest restart_slots_more_test.py. A and
E run beside the other rows, in a runtime and a state folder of their own.
"""
import isolate  # noqa: F401  first (#930)
import fcntl, json, os, shutil, signal, subprocess, sys, tempfile, time
import traceback

HERE = os.path.dirname(os.path.abspath(__file__))
DCH = os.path.abspath(os.environ.get("DCH", os.path.join(HERE, "..", "dch")))
PAUSE, RESUME = "pause now please", "carry on now"
DRAW_MS = 400
WAITS = "paused, waiting for other agent restarts to finish"
TID = "019a5555-1111-7222-8333-444455556601"


def run(*args, timeout=90, **env):
    return subprocess.run([DCH] + list(args), capture_output=True, text=True,
                          timeout=timeout, env=dict(os.environ, **env))


def until(fn, timeout=15.0):
    end = time.time() + timeout
    while time.time() < end:
        v = fn()
        if v:
            return v
        time.sleep(0.03)
    return fn()


class Restart:
    """dch --restart <what> --include-agents, its output read as it comes"""
    def __init__(self, tmp, what, *more, **env):
        self.f = tempfile.NamedTemporaryFile("r", dir=tmp, delete=False)
        with open(self.f.name, "w") as out:
            self.p = subprocess.Popen(
                [DCH, "--restart", what, "--include-agents"] + list(more),
                stdout=out, stderr=out, env=dict(os.environ, **env))

    def out(self):
        with open(self.f.name) as f:
            return f.read()

    def sees(self, text, timeout=15.0):
        return until(lambda: text in self.out(), timeout)

    def phase(self, word):
        return self.sees('"phase":"%s"' % word)

    def running(self):
        return self.p.poll() is None

    def end(self, timeout=60):
        try:
            self.p.wait(timeout)
        except subprocess.TimeoutExpired:
            self.p.kill()
            self.p.wait()
        return self.p.returncode

    def objs(self):
        got = []
        for l in self.out().splitlines():
            try:
                got.append(json.loads(l))
            except ValueError:
                pass
        return got

    def phases(self, n):
        return [o["phase"] for o in self.objs() if o.get("name") == n and
                o.get("phase", "master") != "master"]

    def result(self, n):
        r = [(o["result"], o["reason"]) for o in self.objs()
             if o.get("name") == n and "result" in o and "phase" not in o]
        return r[0] if len(r) == 1 else r


def main(more=False):
    if not os.access(DCH, os.X_OK):
        print("FAIL: dch not executable at", DCH)
        return 1
    if run("--build").stdout.strip() == "lite":
        print("skip: dch-lite has no terminal mirror")
        return 0
    tmp = os.path.realpath(tempfile.mkdtemp(prefix="dchsl", dir=os.environ.get(
        "DCH_TEST_TMP", "/tmp")))
    home, fc, bindir, proj, state = (os.path.join(tmp, d) for d in (
        "home", "fc", "bin", "proj", "state"))
    for d in (fc, bindir, proj, os.path.join(home, ".claude", "sessions")):
        os.makedirs(d, mode=0o700)
    shutil.copy(os.path.join(HERE, "fake_claude.py"),
                os.path.join(bindir, "claude"))
    os.chmod(os.path.join(bindir, "claude"), 0o755)
    for k in list(os.environ):
        if k.startswith(("CLAUDE", "CODEX", "DCH_", "Malloc")):
            del os.environ[k]
    config = os.path.join(tmp, "config")
    os.environ.update(HOME=home, XDG_RUNTIME_DIR=tmp, XDG_STATE_HOME=state,
                      XDG_CONFIG_HOME=os.path.join(tmp, "cfg"),
                      DCH_CONFIG=config, FAKE_CLAUDE_DIR=fc,
                      CODEX_HOME=os.path.join(home, ".codex"),
                      FAKE_CODEX_TUI=os.path.join(HERE, "fake_codex_tui.py"),
                      PATH=bindir + os.pathsep + os.environ["PATH"],
                      DCH_NO_REMOTE="1", DCH_NO_GITHUB="1", DCH_LOGIN_ENV="0",
                      DCH_PAUSE_MSG=PAUSE, DCH_RESUME_MSG=RESUME,
                      DCH_AGENT_SETTLE_MS="300", DCH_AGENT_STEP_MS="20000",
                      DCH_AGENT_TIMEOUT_MS="60000")
    os.chdir(proj)
    fails, names, held, rs = [0], [], [], []

    def check(msg, cond):
        print("  %s %s" % ("ok  " if cond else "FAIL", msg))
        sys.stdout.flush()
        if not cond:
            fails[0] += 1

    def put(name, text):
        p = os.path.join(fc, name)
        with open(p + ".tmp", "w") as f:
            f.write(text)
        os.rename(p + ".tmp", p)

    def ctl(n, **k):
        put(n + ".ctl", json.dumps(dict(dict(turn_ms=200, draw_ms=DRAW_MS),
                                        **k)))

    def limit(v, to=config):
        with open(to + ".tmp", "w") as f:
            f.write("restart_agents_max = %s\n" % v)
        os.rename(to + ".tmp", to)

    # a second machine, as far as dch can tell: other sessions, other slots
    side = dict(XDG_RUNTIME_DIR=os.path.join(tmp, "r"),
                XDG_STATE_HOME=os.path.join(tmp, "r", "state"),
                DCH_CONFIG=os.path.join(tmp, "r", "config"))
    os.mkdir(side["XDG_RUNTIME_DIR"], 0o700)

    side3 = dict(XDG_RUNTIME_DIR=os.path.join(tmp, "h"),
                 XDG_STATE_HOME=os.path.join(tmp, "h", "state"),
                 DCH_CONFIG=os.path.join(tmp, "h", "config"))
    os.mkdir(side3["XDG_RUNTIME_DIR"], 0o700)
    taken, sleeps = [], []

    def restart(what, *more, **env):
        rs.append(Restart(tmp, what, *more, **env))
        return rs[-1]

    def events(n, *evs):
        try:
            with open(os.path.join(fc, n + ".log")) as f:
                got = [json.loads(l) for l in f if l.endswith("\n")]
        except OSError:
            got = []
        return [e for e in got if e["ev"] in evs]

    def typed(n):
        return [e["text"] for e in events(n, "line")]

    def spawn(ns, **env):
        for n in ns:
            names.append((n, env))
            ctl(n)
            r = run("--spawn", n, "--size", "100x30", "claude", **env)
            if r.returncode:
                check("%s spawned: %s" % (n, r.stderr), False)
        return all([until(lambda: "auto mode on" in
                          run("--read", n, **env).stdout) for n in ns])

    def slot(k, st=state):
        return os.path.join(st, "dch", "restart-slot.%d" % k)

    def hold(n, st=state):
        """take slots 0..n-1 as another dch would; False: one is taken"""
        os.makedirs(os.path.join(st, "dch"), mode=0o700, exist_ok=True)
        for k in range(n):
            f = open(slot(k, st), "a")
            held.append(f)
            try:
                fcntl.flock(f, fcntl.LOCK_EX | fcntl.LOCK_NB)
            except OSError:
                drop()
                return False
        return True

    def drop(keep=0):
        while len(held) > keep:
            held.pop().close()

    def most(ns):
        """the most of ns at once between /exit and the last restart's first
        draw (its start and the draw_ms the fake waits)"""
        ev = []
        for n in ns:
            p = [e["t"] for e in events(n, "line") if e["text"] == "/exit"]
            s = events(n, "start")
            if not p or len(s) < 2 or s[-1]["t"] < p[-1]:
                return "%s was not restarted" % n
            ev += [(p[-1], 1), (s[-1]["t"] + DRAW_MS / 1000.0, -1)]
        c = top = 0
        for _, d in sorted(ev):
            c += d
            top = max(top, c)
        return top

    def many(row, ns, ps, st):
        """ps, one restart or one per session, of ns under a limit of 3"""
        rc = [p.end() for p in ps]
        res = [next((p.result(n) for p in ps if p.result(n)), None)
               for n in ns]
        ph = [next((p.phases(n) for p in ps if p.phases(n)), []) for n in ns]
        check("%s: every restart ok (%r, %r)" % (row, rc, res),
              not any(rc) and res == [("ok", "")] * len(ns))
        top = most(ns)
        check("%s: several at once, never more than 3 (%s)" % (row, top),
              top in (2, 3))
        pt, xt = ([e["t"] for n in ns for e in events(n, "line")
                   if e["text"] == what] for what in (PAUSE, "/exit"))
        check("%s: all 8 paused before the first /exit" % row,
              len(pt) == len(xt) == 8 and max(pt) < min(xt))
        q = [p.count("queued") for p in ph]
        check("%s: phase queued once, after pausing, for each that waited "
              "(%r)" % (row, q), max(q) == 1 and sum(q) >= 2 and
              all(p[:2] == ["pausing", "queued"] for p in ph
                  if "queued" in p))
        check("%s: afterwards every slot is free" % row, hold(3, st))
        drop()

    def first():
        aa, bb = (["%s%d" % (c, i) for i in range(8)] for c in "ab")
        check("the fakes are up", spawn(aa, **side) and spawn(bb))
        put("version", "2.0.0")
        a = restart("--all", "--json", **side)
        # the first three paused: dch looks at them first in each poll too
        slow = []
        while len(slow) < 3 and a.running():
            n = until(lambda: next((n for n in aa if n not in slow and
                                    PAUSE in typed(n)), None))
            ctl(n, busy=True)
            slow.append(n)
        quick = [n for n in aa if n not in slow]
        hold(3)
        ps = [restart(n, "--json") for n in bb]
        check("B: every slot held: all 8 are paused and wait",
              all([p.phase("queued") for p in ps]) and
              all(typed(n) == [PAUSE] for n in bb))
        drop()
        many("B 8 processes", bb, ps, state)
        until(lambda: all(a.result(n) for n in quick), 60)
        res = [a.result(n) for n in quick]
        busy = [a.phases(n) for n in slow]
        check("A: three stay busy after the pause: the others restart "
              "meanwhile (%r, %r)" % (res, busy), res == [("ok", "")] * 5 and
              busy == [["pausing"]] * 3)
        for n in slow:
            ctl(n)
        many("A one process", aa, [a], side["XDG_STATE_HOME"])

    def second():
        ss, ff = (["%s%d" % (c, i) for i in range(3)] for c in "sf")
        s0, s1, s2 = ss
        h0, h1, h2 = hh = ["h%d" % i for i in range(3)]
        check("the fakes are up", spawn(ff, **side) and spawn(ss) and
              spawn(hh, **side3))
        put("version", "2.0.0")

        # --- H, its end is looked at after E ---
        for _ in range(3):
            sleeps.append(subprocess.Popen(["sleep", "300"]))
        p, q, dead = (x.pid for x in sleeps)
        sleeps[2].kill()
        sleeps[2].wait()
        st3 = side3["XDG_STATE_HOME"]
        os.makedirs(os.path.join(st3, "dch"), 0o700, exist_ok=True)
        for k, text in enumerate([
                b"%d %s\n" % (p, b"x" * (1 << 20)), b"", b"garbage\n", b"\n",
                b"%d torn" % p, b"%d\n" % p, b"%d \n" % p, b"+%d plus\n" % p,
                b"0 zero\n",
                b"-1 minus\n", b"4294967297 wraps\n", b"9" * 25 + b" big\n",
                b"%d \x1b[31mred\n" % p, b"%d two\nlines\n" % p,
                b"%d nul\0x\n" % p, b"%d a/b\n" % p, b"%d \xff\n" % p,
                b"%d dead\n" % dead] + [b"%d g%d\n" % (q if i == 3 else p, i)
                                        for i in range(5)]):
            f = open(slot(k, st3), "wb")
            taken.append(f)
            f.write(text)
            f.flush()
            fcntl.flock(f, fcntl.LOCK_EX | fcntl.LOCK_NB)
        limit(str(len(taken)), side3["DCH_CONFIG"])
        hj = restart(h0, "--json", **side3)
        ht = restart(h1, **side3)

        def held_by(r):
            return ["holders" in o and [(h["name"], h["pid"], h["suspended"])
                                        for h in o["holders"]]
                    for o in r.objs() if o.get("phase") == "queued"]

        def says(r):
            return [l.split(WAITS)[1] for l in r.out().splitlines()
                    if WAITS in l]

        by = [("g%d" % i, q if i == 3 else p, False) for i in (4, 3, 2, 1, 0)]
        line = [": g4 (dch pid %d), g3 (dch pid %d), g2 (dch pid %d) and 2 "
                "more" % (p, q, p)]
        until(lambda: held_by(hj) and says(ht))
        check("H: --json names the holders, of a bad slot file none (%r)" %
              held_by(hj), held_by(hj) == [by])
        check("H: the line names three and counts the rest (%r)" % says(ht),
              says(ht) == line)
        seen_at = time.time()
        os.kill(q, signal.SIGSTOP)
        hl = restart(h2, **side3)

        # --- E, its end is looked at below ---
        ctl(ff[0], noexit=True)
        ctl(ff[1], nodraw=99)
        ctl(ff[2], turn_ms=5000)
        limit("1", side["DCH_CONFIG"])
        e = restart("--all", "--json", DCH_AGENT_STEP_MS="2500",
                    DCH_AGENT_DRAW_MS="1000", **side)

        # --- C: ctrl+c ---
        hold(64)
        r = restart(s0, "--json")
        seen = r.phase("queued")
        r.p.send_signal(signal.SIGINT)
        rc = r.end(10)
        check("C: ctrl+c while it waits: interrupted, the resume message "
              "typed (rc %s, %r, %r)" % (rc, r.result(s0), typed(s0)), seen and
              rc == 1 and r.result(s0) == ("interrupted", "signal") and
              r.phases(s0) == ["pausing", "queued"] and
              typed(s0) == [PAUSE, RESUME])
        check("C: the slot files of an older dch, empty, name none (%r)" %
              held_by(r), held_by(r) == [[]])
        check("H: a holder suspended is not looked for at every poll",
              len(held_by(hj)) == 1 or time.time() - seen_at > 4)
        until(lambda: PAUSE in typed(ff[2]))
        ctl(ff[2], busy=True)

        # --- D: one restart waits through all of it ---
        limit("100")
        r = restart("--all", "--json", DCH_AGENT_TIMEOUT_MS="2500")

        def waiting(ns):
            time.sleep(0.7)         # some polls, each reads the setting
            return (r.running() and r.out().count('"queued"') == 3 and
                    not any(r.result(n) for n in ns) and
                    all(typed(n)[-1] == PAUSE for n in ns))

        until(lambda: r.out().count('"queued"') == 3)
        check("D: = 100 is 64: waits with 64 held", waiting(ss))
        limit("many")
        time.sleep(0.6)
        drop(3)
        check("D: = many is not over 3: waits with 3 held", waiting(ss))

        # --- H, 5 s after its first line ---
        by = [("g3", q, True), by[0]] + by[2:]
        line.append(": g3 (dch pid %d, suspended), g4 (dch pid %d), g2 (dch "
                    "pid %d) and 2 more" % (q, p, p))
        until(lambda: len(held_by(hj)) > 1 and len(says(ht)) > 1 and says(hl))
        check("H: a holder suspended later is said again, first (%r, %r)" % (
            held_by(hj)[1:], says(ht)[1:]),
            held_by(hj)[1:] == [by] and says(ht) == line)
        os.kill(p, signal.SIGSTOP)
        said = time.time()

        limit("-1")
        check("D: = -1 neither", waiting(ss))
        old = events(s2, "start")[-1]["pid"]
        run("--respawn", s2, "--", "claude")
        os.kill(old, signal.SIGTERM)
        gone = until(lambda: r.result(s2))
        check("D: replaced while it waits: claude_exited; the others wait on, "
              "past the time limit (%r)" % (gone,),
              gone == ("failed", "claude_exited") and waiting((s0, s1)))
        # stopped between two polls: the draft and the free slot come at once
        r.p.send_signal(signal.SIGSTOP)
        for n in (s0, s1):
            ctl(n, draft="mine")
        seen = [until(lambda: "mine" in run("--read", n).stdout)
                for n in (s0, s1)]
        drop()
        r.p.send_signal(signal.SIGCONT)
        check("D: a draft came with the slot: no /exit, the slot is free",
              waiting((s0, s1)) and all(seen) and hold(3))
        for n in (s0, s1):
            ctl(n)
        check("D: the drafts gone, they wait for a slot", waiting((s0, s1)))
        limit("4")
        four = until(lambda: r.out().count('"exiting"'))
        limit("0")
        # E: the two that fail have had the slot, one after the other
        until(lambda: e.out().count('"exiting"') == 2)
        ctl(ff[2])
        time.sleep(max(0, said + 5.6 - time.time()))
        check("H: ... once; one suspended before the first line is said in "
              "it (%r)" % says(hl), len(held_by(hj)) == len(says(ht)) == 2 and
              says(hl) == line[1:])
        for x in (ht, hl):
            x.p.send_signal(signal.SIGINT)
        rc = r.end()
        res = [r.result(n) for n in (s0, s1)]
        check("D: 3 held: = 4 has one left, = 0 has no limit (rc %s, %r)" % (
            rc, res), four == 1 and rc == 1 and res == [("ok", "")] * 2)
        drop()

        rc = e.end()
        res = [e.result(n) for n in ff]
        check("E: one does not exit, one never draws: each time the next gets "
              "the slot (rc %s, %r)" % (rc, res), rc == 1 and res ==
              [("failed", "exit_failed"), ("failed", "never_drew"),
               ("ok", "")])

        # --- H, its end ---
        rcs = [ht.end(10), hl.end(10)]
        check("H: ctrl+c while it waits: the resume message typed (rc %r)" %
              rcs, rcs == [1, 1] and
              typed(h1) == typed(h2) == [PAUSE, RESUME])
        ctl(h0, exit_ms=600)
        taken[0].close()        # the 1 MB one
        until(lambda: "/exit" in typed(h0))
        with open(slot(0, st3)) as f:
            text = f.read()
        rc = hj.end()
        check("H: a slot file is the next holder's, whole, and empty once "
              "free (%r, rc %s)" % (text[:80], rc), rc == 0 and
              text == "%d h0\n" % hj.p.pid and
              os.path.getsize(slot(0, st3)) == 0)

        # --- F: limit 1 ---
        limit("1")
        put("version", "3.0.0")
        ctl(s0, noexit=True)
        ctl(s1, exit_ms=600)
        a = restart(s0, "--json")
        holds = until(lambda: "/exit" in typed(s0)[-1:])
        a.p.send_signal(signal.SIGSTOP)
        b = restart(s1, "--json")
        waits = b.phase("queued") and a.running()
        check("F: a suspended dch is named as the holder (%r)" % held_by(b),
              held_by(b) == [[(s0, a.p.pid, True)]])
        a.p.kill()
        until(lambda: "/exit" in typed(s1)[-1:])
        ctl(s1, busy=True)          # the new one draws, but is not idle
        c = restart(s2)
        rc = c.end()
        top = most((s1, s2))
        check("F: the holder killed with SIGKILL, the next one goes on; drawn, "
              "not done yet, it frees the slot; never two at once (rc %s, %r, "
              "%s)" % (rc, b.phases(s1), top), holds and waits and rc == 0 and
              b.running() and top == 1 and b.phases(s1) ==
              ["pausing", "queued", "exiting", "relaunching"])
        check("F: who waits says it once, and for whom (%r)" % says(c),
              says(c) == [": %s (dch pid %d)" % (s1, b.p.pid)])
        ctl(s1)
        check("F: ... and it ends ok", b.end() == 0)
        run("--respawn", s0, "--cancel")    # the killed one left its hold
        ctl(s0)

        # --- G: Codex, --stop, no slot file, no folder ---
        cx, cd = "c0", os.path.join(tmp, "c0")
        os.mkdir(cd)
        p = subprocess.run(["cc", "-o", os.path.join(bindir, "codex"),
                            os.path.join(HERE, "fake_codex.c")],
                           capture_output=True, text=True, timeout=60)
        with open(os.path.join(cd, "mode"), "w") as f:
            f.write("idle")

        def keys():
            try:
                with open(os.path.join(cd, "keys.log")) as f:
                    return f.read()
            except OSError:
                return ""

        names.append((cx, {}))
        run("--spawn", cx, "--size", "100x30", "codex", "--no-daemon",
            FAKE_CODEX_DIR=cd, FAKE_CODEX_TID=TID, FAKE_CODEX_SNAP_TID=TID)
        check("G: the fake codex is up", p.returncode == 0 and until(
            lambda: "Ask Codex" in run("--read", cx).stdout))
        put("version", "4.0.0")
        st2 = os.path.join(tmp, "state2")
        os.makedirs(slot(0, st2), 0o700)
        hold(1)
        x = restart(cx, "-f", "--json")
        a = restart(s1, "--json", XDG_STATE_HOME=st2)
        b = restart(s2, "--json", XDG_STATE_HOME=config)
        with open(os.path.join(tmp, "stop"), "w+") as f:
            p = subprocess.Popen([DCH, "--stop", s0, "--json"], stdout=f)
            until(lambda: p.poll() is not None, 30)
            out, rc = open(f.name).read(), p.poll()
        waits = x.phase("queued") and PAUSE in keys() and "/quit" not in keys()
        drop()
        p.wait(60)
        rcs = [a.end(), b.end()]
        check("G: --stop does not wait for a slot (rc %s, %s)" % (rc, out),
              rc == 0 and '"queued"' not in out)
        check("G: a slot file, or a state folder, that cannot be made: no "
              "limit (%r)" % rcs, rcs == [0, 0] and
              "queued" not in a.phases(s1) + b.phases(s2))
        rc = x.end()
        check("G: a codex waits for a slot, paused, then restarts (%r, %r)" % (
            rc, x.result(cx)), waits and rc == 0 and
              x.result(cx) == ("ok", ""))

    try:
        put("version", "1.0.0")
        second() if more else first()
    except Exception:
        traceback.print_exc()
        fails[0] += 1
    finally:
        drop()
        for f in taken:
            f.close()
        for x in [r.p for r in rs] + sleeps:
            if x.poll() is None:
                x.send_signal(signal.SIGCONT)
                x.kill()
            x.wait()
        for r in rs:
            r.f.close()
        for n, env in names:
            subprocess.run([DCH, "-k", n], capture_output=True, timeout=30,
                           env=dict(os.environ, **env))
        shutil.rmtree(tmp, ignore_errors=True)
        print("FAIL: %d restart slot check(s) failed" % fails[0] if fails[0]
              else "PASS: restart slots")
    return 1 if fails[0] else 0
