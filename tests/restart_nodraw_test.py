"""A relaunch that never draws (#919, fleet restart cases 2 and 2b).

`dch --restart <name> --include-agents` types /exit into Claude and relaunches
it with --resume. A relaunched Claude that hangs before its first frame left
the old frame (with the typed /exit) on the mirror, and the session read idle.
Drives tests/fake_claude.py's nodraw knob (the first N --resume launches hide
the cursor and hang):

  A  nodraw 99 (never draws): the old frame is cleared at the relaunch, the
     --ls-json row says relaunch "relaunching" while it waits; the first hung
     pid is killed and relaunched once; the retry hangs too, so the restart
     fails with reason never_drew, the row reads state blocked (source
     restart, relaunch never_drew) and the resume message is never typed.
  B  nodraw 1 (draws after the retry): the hung pid is killed, the retry
     draws, the resume message is typed exactly once, relaunch back to null.
  C  the hung pid lingers 1.5 s after SIGTERM: still retried once.
  D  SIGTERM never takes: never_drew naming SIGTERM, a relaunch left armed.
  G  SIGTERM takes only after the give-up (a launch the OS held): one
     never_drew, then that exit starts claude --resume in the same session.
  E  a relaunch that draws after 0.7 s is left alone.
  F  the relaunch draws a trust prompt from the top without clearing below:
     no old row shows under it, it is not killed and nothing is typed on it.

Run:  python3 tests/restart_nodraw_test.py        (uses ./dch)
"""
import isolate  # noqa: F401  first (#930)
import json, os, shutil, stat, subprocess, sys, tempfile, time

HERE = os.path.dirname(os.path.abspath(__file__))
DCH = os.path.abspath(os.environ.get("DCH", os.path.join(HERE, "..", "dch")))
TAG = str(os.getpid())
RESUME = "resume all work"


def run(*args, timeout=60):
    return subprocess.run([DCH] + list(args), capture_output=True, text=True,
                          timeout=timeout)


def until(fn, timeout=10.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        v = fn()
        if v:
            return v
        time.sleep(0.05)
    return fn()


def alive(pid):
    try:
        os.kill(pid, 0)
        return True
    except OSError:
        return False


def main():
    if not os.access(DCH, os.X_OK):
        print("FAIL: dch not executable at", DCH)
        return 1
    tmp = tempfile.mkdtemp()
    home = os.path.join(tmp, "home")
    fc = os.path.join(tmp, "fc")
    bindir = os.path.join(tmp, "bin")
    proj = os.path.join(tmp, "proj")
    for d in (home, fc, bindir, proj):
        os.mkdir(d)
    os.makedirs(os.path.join(home, ".claude", "sessions"), mode=0o700)
    fake = os.path.join(bindir, "claude")
    shutil.copy(os.path.join(HERE, "fake_claude.py"), fake)
    os.chmod(fake, os.stat(fake).st_mode | stat.S_IXUSR)
    os.environ.update(HOME=home, XDG_RUNTIME_DIR=tmp, FAKE_CLAUDE_DIR=fc,
                      PATH=bindir + os.pathsep + os.environ["PATH"],
                      DCH_AGENT_SETTLE_MS="500", DCH_AGENT_STEP_MS="8000",
                      DCH_AGENT_TIMEOUT_MS="40000", DCH_AGENT_DRAW_MS="2000")
    for k in ("DCH_SESSION", "DCH_SOCKET_DIR", "CLAUDE_CONFIG_DIR",
              "DCH_PAUSE_MSG", "DCH_RESUME_MSG", "DCH_NO_DETECT"):
        os.environ.pop(k, None)
    os.chdir(proj)
    names, pids = [], set()
    fails = 0

    def check(msg, cond):
        nonlocal fails
        print("  %s %s" % ("ok  " if cond else "FAIL", msg))
        if not cond:
            fails += 1

    def setctl(n, **ctl):
        with open(os.path.join(fc, n + ".ctl.tmp"), "w") as f:
            json.dump(ctl, f)
        os.rename(os.path.join(fc, n + ".ctl.tmp"),
                  os.path.join(fc, n + ".ctl"))

    def events(n):
        try:
            with open(os.path.join(fc, n + ".log")) as f:
                return [json.loads(l) for l in f if l.strip()]
        except OSError:
            return []

    def starts(n):
        s = [e for e in events(n) if e["ev"] == "start"]
        pids.update(e["pid"] for e in s)
        return s

    def typed(n):
        return [(e["pid"], e["text"]) for e in events(n) if e["ev"] == "line"]

    def row(n):
        r = run("--ls-json")
        try:
            rows = json.loads(r.stdout)
        except ValueError:
            return {}
        if isinstance(rows, dict):
            rows = rows.get("sessions") or []
        return next((x for x in rows if isinstance(x, dict) and
                     x.get("name") == n), {})

    def screen(n):
        return run("--read", n).stdout

    def finish_restart(p):
        """(rc, stdout) of a Popen'd --restart; killed after 90 s, so a
        restart that never ends fails its rows instead of a Traceback."""
        try:
            out, _ = p.communicate(timeout=90)
        except subprocess.TimeoutExpired:
            p.kill()
            out, _ = p.communicate()
        return p.returncode, out or ""

    def cmd_state(n):
        r = run("--cmd", n)
        try:
            return json.loads(r.stdout).get("state") if r.returncode == 0 else None
        except ValueError:
            return None

    def sess(base, **ctl):
        n = "%s%s" % (base, TAG)
        names.append(n)
        setctl(n, **ctl)
        with open(os.path.join(fc, "version"), "w") as f:
            f.write("1.0.0")
        subprocess.run([DCH, "--spawn", n, "--size", "100x30", "claude"],
                       capture_output=True, check=True)
        until(lambda: starts(n))
        ok = until(lambda: "auto mode on" in screen(n))
        with open(os.path.join(fc, "version"), "w") as f:
            f.write("2.0.0")
        return n, ok

    try:
        if run("--build").stdout.strip() == "lite":
            print("skip: dch-lite has no terminal mirror")
            return 0

        # --- A: the relaunch never draws, not even after its one retry ---
        a, ok = sess("nda", nodraw=99)
        check("A: the fake drew its first frame before the restart", ok)
        p = subprocess.Popen([DCH, "--restart", a, "--include-agents",
                              "--json"], stdout=subprocess.PIPE,
                             stderr=subprocess.PIPE, text=True)
        try:
            got2 = until(lambda: len(starts(a)) >= 2, 30)
            check("A: relaunched with --resume (start #2)",
                  got2 and "--resume" in starts(a)[1]["argv"])
            # the hung child hid its cursor; the master's clear came first
            seen = {"relaunch": until(lambda: row(a).get("relaunch") ==
                                      "relaunching" and "relaunching", 3)}
            scr = screen(a)
            check("A: --ls-json relaunch \"relaunching\" while it waits "
                  "(got %r)" % seen["relaunch"],
                  seen["relaunch"] == "relaunching")
            # the old child's last output (the fake clears for its resume
            # line; Claude Code leaves its frame with the typed /exit above
            # it): nothing of it is served as the new child's screen
            check("A: the old frame is cleared: no /exit, no old composer, "
                  "no old exit output (screen %r)" % scr.strip()[:200],
                  "/exit" not in scr and "auto mode on" not in scr and
                  "Resume this session" not in scr and not scr.strip())
        finally:
            rc, out = finish_restart(p)
        st = starts(a)
        objs = []
        for l in out.splitlines():
            try:
                objs.append(json.loads(l))
            except ValueError:
                pass
        fin = [o for o in objs if o.get("name") == a and "result" in o and
               "phase" not in o]
        check("A: --restart exits 1 (rc %d)" % p.returncode,
              p.returncode == 1)
        check("A: --json reason never_drew (%r)" % fin,
              fin and fin[-1].get("reason") == "never_drew")
        check("A: three launches: the first, the hung relaunch, one retry "
              "(%d)" % len(st), len(st) == 3)
        check("A: the first hung pid was killed",
              len(st) >= 2 and until(lambda: not alive(st[1]["pid"]), 3))
        r = row(a)
        check("A: --ls-json state blocked, source restart, relaunch "
              "never_drew (%r)" % {k: r.get(k) for k in (
                  "state", "state_source", "relaunch", "state_reason")},
              r.get("state") == "blocked" and
              r.get("state_source") == "restart" and
              r.get("relaunch") == "never_drew" and
              "drew nothing" in (r.get("state_reason") or ""))
        check("A: the resume message was never typed (%r)" % typed(a),
              not any(t.startswith(RESUME) for _, t in typed(a)))

        # the hung retry draws a trust prompt after all: the question takes
        # over from the never_drew reason (#920)
        setctl(a, nodraw=99, trust_raw=1)
        until(lambda: row(a).get("prompt"), 8)
        r = row(a)
        check("A: a prompt drawn after never_drew: blocked with its question, "
              "relaunch null, its pid alive (%r)" % {k: r.get(k) for k in (
                  "state", "state_source", "state_reason", "prompt",
                  "relaunch")},
              r.get("state") == "blocked" and
              r.get("state_source") == "screen" and
              r.get("state_reason") == "Trust this folder?" and
              r.get("prompt") == "trust" and "relaunch" in r and
              r["relaunch"] is None and len(st) == 3 and
              alive(st[2]["pid"]))

        # --- B: the retry draws: recovered, resume typed once ---
        b, ok = sess("ndb", nodraw=1)
        check("B: the fake drew its first frame before the restart", ok)
        r = run("--restart", b, "--include-agents", timeout=120)
        st = starts(b)
        check("B: --restart exits 0 (rc %d: %s)" % (
            r.returncode, (r.stdout + r.stderr).strip()[-300:]),
              r.returncode == 0)
        check("B: three launches (%d)" % len(st), len(st) == 3)
        check("B: the hung relaunch was killed",
              len(st) >= 2 and until(lambda: not alive(st[1]["pid"]), 3))
        res = [pid for pid, t in typed(b) if t.startswith(RESUME)]
        check("B: resume typed exactly once, by the retry (%r)" % typed(b),
              len(st) == 3 and res == [st[2]["pid"]])
        check("B: the report says it killed and relaunched once",
              "killed it and relaunched once" in r.stdout)
        check("B: --ls-json relaunch back to null",
              until(lambda: "relaunch" in row(b) and
                    row(b)["relaunch"] is None, 3))

        # --- C: the killed relaunch lingers after SIGTERM (die_ms): its
        # hold is ours, not a late duplicate; the retry still comes ---
        c, ok = sess("ndc", nodraw=1, die_ms=1500)
        check("C: the fake drew its first frame before the restart", ok)
        r = run("--restart", c, "--include-agents", timeout=120)
        st = starts(c)
        check("C: a slow-dying hung relaunch is still retried: rc 0, three "
              "launches (rc %d, %d: %s)" % (r.returncode, len(st), (
                  r.stdout + r.stderr).strip()[-200:]),
              r.returncode == 0 and len(st) == 3)
        res = [pid for pid, t in typed(c) if t.startswith(RESUME)]
        check("C: resume typed exactly once, by the retry",
              len(st) == 3 and res == [st[2]["pid"]])

        # --- D: SIGTERM does not take (a launch held before main): no
        # retry, a relaunch is left armed, needs you with the reason ---
        d, ok = sess("ndd", nodraw=99)
        check("D: the fake drew its first frame before the restart", ok)
        p = subprocess.Popen([DCH, "--restart", d, "--include-agents",
                              "--json"], stdout=subprocess.PIPE,
                             stderr=subprocess.PIPE, text=True)
        until(lambda: len(starts(d)) >= 2, 30)
        setctl(d, nodraw=99, die_ms=60000)
        rc, out = finish_restart(p)
        st = starts(d)
        r = row(d)
        check("D: rc 1, reason never_drew, two launches (rc %s, %d: %s)" % (
            rc, len(st), out.strip()[-200:]),
              rc == 1 and '"reason":"never_drew"' in out.replace(" ", "")
              and len(st) == 2)
        check("D: needs you: state blocked, reason says SIGTERM (%r)" % (
            r.get("state_reason"),),
              r.get("state") == "blocked" and
              "did not exit on SIGTERM" in (r.get("state_reason") or ""))
        check("D: a relaunch is left armed (--cmd state %r)" % (cmd_state(d),),
              cmd_state(d) == "armed")

        # --- G: as D, but the pid dies of the SIGTERM 2.5 s after the
        # give-up: the session must outlive it ---
        g, ok = sess("ndg", nodraw=1)
        check("G: the fake drew its first frame before the restart", ok)
        p = subprocess.Popen([DCH, "--restart", g, "--include-agents",
                              "--json"], stdout=subprocess.PIPE,
                             stderr=subprocess.PIPE, text=True,
                             env=dict(os.environ, DCH_AGENT_STEP_MS="5000"))
        until(lambda: len(starts(g)) >= 2, 30)
        setctl(g, nodraw=1, die_ms=7500)
        rc, out = finish_restart(p)
        st = starts(g)
        late = len(st) == 2 and alive(st[1]["pid"])
        setctl(g, nodraw=1)
        res = [l for l in out.splitlines() if '"result"' in l and
               '"phase"' not in l]
        check("G: gave up while the pid still ran: rc 1, one result, "
              "never_drew (rc %s, alive %s: %r)" % (rc, late, res),
              rc == 1 and late and len(res) == 1 and
              '"reason":"never_drew"' in res[0].replace(" ", ""))
        until(lambda: len(st) == 2 and not alive(st[1]["pid"]), 8)
        until(lambda: len(starts(g)) >= 3, 3)
        st = starts(g)
        check("G: the late exit starts one new claude, --resume with the same "
              "id (%r)" % [s["argv"] for s in st[1:]],
              len(st) == 3 and not alive(st[1]["pid"]) and
              alive(st[2]["pid"]) and "--resume" in st[2]["argv"] and
              st[2]["argv"] == st[1]["argv"])
        check("G: the session exists and it draws",
              until(lambda: "auto mode on" in screen(g), 5))
        until(lambda: row(g).get("relaunch", 1) is None, 3)
        r = row(g)
        check("G: relaunch back to null, no longer blocked (%r)" % {
            k: r.get(k) for k in ("state", "relaunch")},
              "relaunch" in r and r["relaunch"] is None and
              r.get("state") != "blocked")
        check("G: the resume message typed at most once (%r)" % typed(g),
              sum(t.startswith(RESUME) for _, t in typed(g)) <= 1)
        check("G: the arm is used up (--cmd state %r)" % (cmd_state(g),),
              cmd_state(g) == "running")

        # --- E: a slow relaunch that draws within the draw time is not
        # taken for hung ---
        e, ok = sess("nde", draw_ms=700)
        check("E: the fake drew its first frame before the restart", ok)
        r = run("--restart", e, "--include-agents", timeout=120)
        st = starts(e)
        res = [pid for pid, t in typed(e) if t.startswith(RESUME)]
        check("E: a relaunch drawing after 0.7s is not killed: rc 0, two "
              "launches, resume typed once (rc %d, %d)" % (r.returncode,
                                                            len(st)),
              r.returncode == 0 and len(st) == 2 and res == [st[1]["pid"]])

        # --- F: the relaunch draws a trust prompt over whatever the screen
        # held: the old frame must not show under it, and a drawn prompt is
        # neither killed nor typed onto ---
        f, ok = sess("ndf", trust_raw=1, exit_keep=1,
                     above=["  old row %d" % i for i in range(14)])
        check("F: the fake drew its first frame before the restart", ok)
        r = run("--restart", f, "--include-agents", timeout=120)
        st = starts(f)
        scr = screen(f)
        check("F: the whole trust prompt is on screen",
              "Trust this folder?" in scr and "No, exit" in scr and
              "enter to confirm" in scr)
        old = [t for t in ("/exit", "auto mode on", "old row", "Try \"fix",
                           "Resume this session") if t in scr]
        check("F: no row of the old frame under the prompt (left: %r)" % old,
              not old and scr.rstrip().endswith("esc to cancel"))
        check("F: a drawn prompt is not a hang: one relaunch, its pid alive "
              "(%d launches, rc %d: %s)" % (len(st), r.returncode, (
                  r.stdout + r.stderr).strip()[-200:]),
              r.returncode == 1 and len(st) == 2 and alive(st[1]["pid"]) and
              "killed" not in r.stdout + r.stderr)
        keys = [x.get("text") for x in events(f) if x["ev"] == "trust_key"]
        check("F: nothing was typed onto it (%r)" % keys, not keys and
              not any(t.startswith(RESUME) for _, t in typed(f)))
        check("F: --ls-json relaunch null: it drew",
              "relaunch" in row(f) and row(f)["relaunch"] is None)
        r = row(f)
        check("F: it needs you: state blocked, reason \"Trust this folder?\", "
              "prompt trust (%r)" % {k: r.get(k) for k in (
                  "state", "state_source", "state_reason", "prompt")},
              r.get("state") == "blocked" and r.get("prompt") == "trust" and
              r.get("state_reason") == "Trust this folder?")
    finally:
        for n in names:
            subprocess.run([DCH, "-k", n], capture_output=True)
        time.sleep(0.3)
        for pid in pids:      # safety net: only the fakes this test started
            if alive(pid):
                try:
                    os.kill(pid, 9)
                except OSError:
                    pass
        shutil.rmtree(tmp, ignore_errors=True)
    if fails:
        print("FAIL: %d restart no-draw check(s) failed" % fails)
        return 1
    print("PASS: restart no-draw")
    return 0


if __name__ == "__main__":
    sys.exit(main())
