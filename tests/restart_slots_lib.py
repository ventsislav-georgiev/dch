"""At most restart_agents_max agents restart at the same time (#928).

17 sessions relaunched at once after an upgrade loaded the machine so much
that relaunches timed out. `dch --restart --include-agents` now takes one of
N slots (flock on <state>/dch/restart-slot.<k>) for each agent, from its
pause to the relaunched one's first draw, over all dch processes.

  A  8 sessions, limit 3, one process: never more than 3 between the pause and
     the first draw (the fakes' logs), all ok, phase "queued" once each.
  B  the same with 8 processes.
  C  the setting: not a number is 3, over 64 is 64, 4 is 4, 0 is no limit; 1 is
     one after the other. ctrl+c while waiting: nothing typed.
  D  waiting: the old claude takes messages and gets nothing typed by the
     restart; replaced meanwhile: agent_changed, the next one goes on.
  E  a holder killed with SIGKILL frees its slot.
  F  a restart that fails, or never draws, frees its slot in its own process;
     one that drew frees it before it is done.
  G  waiting for a new claude binary holds no slot.
  H  a Codex waits for a slot and holds one.
  I  no usable slot file or folder: no limit. --stop does not wait.

A and B are restart_slots_test.py, the rest restart_slots_more_test.py.
"""
import fcntl, json, os, shutil, signal, subprocess, sys, tempfile, time
import traceback

HERE = os.path.dirname(os.path.abspath(__file__))
DCH = os.path.abspath(os.environ.get("DCH", os.path.join(HERE, "..", "dch")))
PAUSE, RESUME = "pause now please", "carry on now"
DRAW_MS = 400
WAITS = "waiting for other agent restarts to finish"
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
    home, fc, bindir, bin2, proj, state = (os.path.join(tmp, d) for d in (
        "home", "fc", "bin", "other", "proj", "state"))
    for d in (fc, bindir, bin2, proj, os.path.join(home, ".claude",
                                                   "sessions")):
        os.makedirs(d, mode=0o700)
    for d in (bindir, bin2):
        shutil.copy(os.path.join(HERE, "fake_claude.py"),
                    os.path.join(d, "claude"))
        os.chmod(os.path.join(d, "claude"), 0o755)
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
    fails, names, held, ver, rs = [0], [], [], [1], []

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

    def upgrade():
        ver[0] += 1
        put("version", "%d.0.0" % ver[0])

    def limit(v):
        with open(config, "w") as f:
            f.write("restart_agents_max = %s\n" % v if v is not None else "")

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

    def spawn(n, cmd="claude", **k):
        names.append(n)
        ctl(n, **k)
        r = run("--spawn", n, "--size", "100x30", cmd)
        if r.returncode:
            check("%s spawned: %s" % (n, r.stderr), False)

    def up(n):
        return until(lambda: "auto mode on" in run("--read", n).stdout)

    def slot(k):
        return os.path.join(state, "dch", "restart-slot.%d" % k)

    def hold(n):
        """take slots 0..n-1 as another dch would; False: one is taken"""
        os.makedirs(os.path.join(state, "dch"), mode=0o700, exist_ok=True)
        for k in range(n):
            f = open(slot(k), "a")
            held.append(f)
            try:
                fcntl.flock(f, fcntl.LOCK_EX | fcntl.LOCK_NB)
            except OSError:
                drop()
                return False
        return True

    def drop():
        while held:
            held.pop().close()

    def free(n):
        ok = hold(n)
        drop()
        return ok

    def most(ns):
        """the most of ns at once between the pause message and the last
        restart's first draw (its start and the draw_ms the fake waits)"""
        ev = []
        for n in ns:
            p = [e["t"] for e in events(n, "line") if e["text"] == PAUSE]
            s = events(n, "start")
            if not p or len(s) < 2 or s[-1]["t"] < p[-1]:
                return "%s was not restarted" % n
            ev += [(p[-1], 1), (s[-1]["t"] + DRAW_MS / 1000.0, -1)]
        c = top = 0
        for _, d in sorted(ev):
            c += d
            top = max(top, c)
        return top

    def many(row, ns, ps):
        """ps, one restart or one per session, of ns under a limit of 3"""
        rc = [p.end() for p in ps]
        res = [next((p.result(n) for p in ps if p.result(n)), None)
               for n in ns]
        ph = [next((p.phases(n) for p in ps if p.phases(n)), []) for n in ns]
        check("%s: every restart ok (%r, %r)" % (row, rc, res),
              not any(rc) and res == [("ok", "")] * len(ns))
        top = most(ns)
        check("%s: 3 at once, never more (%s)" % (row, top), top == 3)
        q = [p.count("queued") for p in ph]
        check("%s: phase queued once, before pausing, for each that waited "
              "(%r)" % (row, q), max(q) == 1 and sum(q) >= 5 and
              all(p[0] == "queued" for p in ph if "queued" in p))
        check("%s: afterwards every slot is free, the masters and the new "
              "claudes run on" % row, free(3))

    try:
        ss = ["s%d" % i for i in range(3 if more else 8)]
        put("version", "1.0.0")
        for n in ss:
            spawn(n)
        check("the fakes are up", all([up(n) for n in ss]))

        # --- A, B: the default limit ---
        if not more:
            upgrade()
            many("A one process", ss, [restart("--all", "--json")])
            upgrade()
            many("B 8 processes", ss, [restart(n, "--json") for n in ss])
            return 1 if fails[0] else 0
        s0, s1, s2 = ss
        s3 = "s3"

        # --- C: the setting ---
        upgrade()
        n0 = {n: len(typed(n)) for n in ss}
        for v, k in (("many", 3), ("-1", 3), ("100", 64)):
            limit(v)
            check("C: %d slots held" % k, hold(k))
            r = restart(s0, "--json")
            seen = r.phase("queued")
            r.p.send_signal(signal.SIGINT)
            rc = r.end(10)
            drop()
            check("C: restart_agents_max = %s waits with %d held; ctrl+c ends "
                  "it (rc %s, %r)" % (v, k, rc, r.result(s0)), seen and
                  rc == 1 and r.result(s0) == ("interrupted", "signal") and
                  r.phases(s0) == ["queued"])
        check("C: nothing was typed", len(typed(s0)) == n0[s0])
        hold(3)
        limit("4")
        a = restart(s0, "--json")
        limit_ok = a.phase("pausing")
        limit("0")
        b = restart(s1, "--json")
        rc = [a.end(), b.end()]
        check("C: 3 held: = 4 has one left, = 0 has no limit (%r)" % rc,
              limit_ok and rc == [0, 0] and
              "queued" not in a.phases(s0) + b.phases(s1))
        drop()
        limit("1")
        upgrade()
        ps = [restart(n) for n in (s0, s1, s2)]
        rc = [p.end() for p in ps]
        top = most((s0, s1, s2))
        said = [p.out().count(WAITS) for p in ps]
        check("C: = 1, 3 processes: one at a time, all ok, the others say "
              "once that they wait (%r, %s, %r)" % (rc, top, said),
              rc == [0, 0, 0] and top == 1 and sorted(said) == [0, 1, 1])

        # --- D: usable while it waits; replaced while it waits ---
        upgrade()
        limit(None)
        hold(3)
        n0 = {n: len(typed(n)) for n in ss}
        r = restart("--all", "--json")
        until(lambda: r.out().count('"queued"') == 3)
        said = run("--say", s0, "--", "hello there").returncode
        until(lambda: len(typed(s0)) > n0[s0])
        old = events(s1, "start")[-1]["pid"]
        run("--respawn", s1, "--", "claude")
        os.kill(old, signal.SIGTERM)
        new = until(lambda: events(s1, "start")[-1]["pid"] != old and
                    events(s1, "start")[-1]["pid"])
        up(s1)
        check("D: all wait, the old claude takes a message, nothing else is "
              "typed (%r)" % typed(s0)[n0[s0]:], said == 0 and new and
              r.running() and typed(s0)[n0[s0]:] == ["hello there"] and
              all(len(typed(n)) == n0[n] for n in (s1, s2)) and
              r.out().count('"phase":"pausing"') == 0)
        drop()
        rc = r.end()
        res = [r.result(n) for n in ss]
        check("D: then restarted, the replaced one skipped, agent_changed, "
              "nothing typed (rc %s, %r)" % (rc, res), rc == 0 and res ==
              [("ok", ""), ("skipped", "agent_changed"), ("ok", "")] and
              len(typed(s1)) == n0[s1])

        # --- E: SIGKILL ---
        limit("1")
        upgrade()
        ctl(s0, turn_ms=600000)     # it never gets past its pause
        a = restart(s0, "--json")
        until(lambda: PAUSE in typed(s0)[-1:])
        b = restart(s1, "--json")
        waits = b.phase("queued") and b.running()
        a.p.kill()
        t = time.time()
        rc = b.end()
        check("E: a holder killed with SIGKILL: the waiting one goes on (rc "
              "%s, %r, %.1f s)" % (rc, b.result(s1), time.time() - t),
              waits and rc == 0 and b.result(s1) == ("ok", ""))
        run("-k", s0)
        os.unlink(os.path.join(fc, s0 + ".log"))
        spawn(s0)
        up(s0)

        # --- F: failed, hung, drawn ---
        upgrade()
        ctl(s0, noexit=True)
        ctl(s1, nodraw=99)
        r = restart("--all", "--json", DCH_AGENT_STEP_MS="4000",
                    DCH_AGENT_DRAW_MS="1200")
        rc = r.end(50)
        res = [r.result(n) for n in ss]
        check("F: one does not exit, one never draws: the next gets the slot "
              "(rc %s, %r)" % (rc, res), rc == 1 and res ==
              [("failed", "exit_failed"), ("failed", "never_drew"),
               ("ok", "")])
        for n in (s0, s1):
            run("-k", n)
        spawn(s3)
        up(s3)
        upgrade()
        ctl(s2, exit_ms=1000)
        a = restart(s2, "--json")
        until(lambda: "/exit" in typed(s2)[-1:])
        ctl(s2, busy=True)          # the new one draws, but is not idle
        b = restart(s3, "--json")
        rc = b.end()
        check("F: drawn, not done yet: the slot is free (rc %s, %r, %r)" % (
            rc, b.phases(s3), a.phases(s2)), rc == 0 and a.running() and
              b.phases(s3)[:1] == ["queued"] and
              a.phases(s2)[-1:] == ["relaunching"])
        ctl(s2)
        check("F: ... and it ends ok", a.end() == 0)

        # --- G: a new binary's first launch ---
        upgrade()
        put("version_hold", "/other/")
        x = "x0"
        spawn(x, os.path.join(bin2, "claude"))
        up(x)
        a = restart(x, "-f", "--json")
        waits = a.phase("preparing")
        b = restart(s3, "--json")
        rc = b.end()
        check("G: waiting for a new binary holds no slot (rc %s, %r)" % (
            rc, b.phases(s3)), waits and a.running() and rc == 0 and
              "queued" not in b.phases(s3))
        a.p.kill()
        os.unlink(os.path.join(fc, "version_hold"))

        # --- H: Codex ---
        cx, cd = "c0", os.path.join(tmp, "c0")
        os.mkdir(cd)
        b = subprocess.run(["cc", "-o", os.path.join(bindir, "codex"),
                            os.path.join(HERE, "fake_codex.c")],
                           capture_output=True, text=True, timeout=60)

        def mode(m):
            with open(os.path.join(cd, "mode.tmp"), "w") as f:
                f.write(m)
            os.rename(os.path.join(cd, "mode.tmp"), os.path.join(cd, "mode"))

        def keys():
            try:
                with open(os.path.join(cd, "keys.log")) as f:
                    return f.read()
            except OSError:
                return ""

        mode("idle")
        names.append(cx)
        run("--spawn", cx, "--size", "100x30", "codex", "--no-daemon",
            FAKE_CODEX_DIR=cd, FAKE_CODEX_TID=TID, FAKE_CODEX_SNAP_TID=TID)
        check("H: the fake codex is up", b.returncode == 0 and until(
            lambda: "Ask Codex" in run("--read", cx).stdout))
        upgrade()
        hold(1)
        a = restart(cx, "-f", "--json")
        waits = a.phase("queued")
        quiet = keys() == ""
        mode("busy")
        drop()
        # paused, its turn runs on: it keeps its slot
        until(lambda: PAUSE in keys())
        b = restart(s3, "--json")
        waits2 = b.phase("queued") and a.running()
        mode("idle")
        rc = [a.end(), b.end()]
        check("H: a codex waits for a slot, nothing typed, and holds one (%r, "
              "%r)" % (rc, a.result(cx)), waits and quiet and waits2 and
              rc == [0, 0] and a.result(cx) == ("ok", ""))

        # --- I: no slot file, no folder; --stop ---
        upgrade()
        os.unlink(slot(0))
        os.mkdir(slot(0))
        a = restart(s2, "--json")
        b = restart(s3, "--json", XDG_STATE_HOME=config)
        rc = [a.end(), b.end()]
        check("I: a slot file, or a state folder, that cannot be made: no "
              "limit (%r)" % rc, rc == [0, 0] and
              "queued" not in a.phases(s2) + b.phases(s3))
        os.rmdir(slot(0))
        hold(1)
        with open(os.path.join(tmp, "stop"), "w+") as f:
            p = subprocess.Popen([DCH, "--stop", s3, "--json"], stdout=f)
            until(lambda: p.poll() is not None or
                  '"queued"' in open(f.name).read(), 40)
            out, rc = open(f.name).read(), p.poll()
        drop()
        p.wait(60)
        check("I: --stop does not wait for a slot (rc %s, %s)" % (rc, out),
              rc == 0 and '"queued"' not in out)
    except Exception:
        traceback.print_exc()
        fails[0] += 1
    finally:
        drop()
        for r in rs:
            if r.running():
                r.p.kill()
            r.p.wait()
            r.f.close()
        for n in names:
            subprocess.run([DCH, "-k", n], capture_output=True, timeout=30)
        shutil.rmtree(tmp, ignore_errors=True)
        print("FAIL: %d restart slot check(s) failed" % fails[0] if fails[0]
              else "PASS: restart slots")
    return 1 if fails[0] else 0
