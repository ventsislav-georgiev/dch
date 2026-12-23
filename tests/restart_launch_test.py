#!/usr/bin/env python3
"""The first launch of a new claude binary (#921, fleet restart case 1).

macOS endpoint security held the first exec of an upgraded claude for 263 s.
`dch --restart --include-agents` now makes that launch itself, with
`claude --version`, before it types anything. Drives tests/fake_claude.py's
version_ctl knobs; claude is a symlink into versions/2.0.0, as installed.

  A  a slow first launch: phase "preparing", the old claude alive and nothing
     typed; then a normal restart, no draw kill.
  B  three restarts at once for one new binary: --version ran once.
  C  known binary: not run again; replaced: run again; one whose path does
     not name its version (a wrapper): run each time.
  D  --version fails, hangs, or another dch hangs in it: binary_not_ready,
     session untouched, no child left, --all waits the limit out once.
  E  a killed dch leaves no lock; its child ends by itself.
  F  the session ended, or got a respawn, during the wait: seen before typing.
  H  the same, or its claude was replaced, for the sessions --all had checked
     before it waited for another one's binary.
  I  one lock per binary: a hung one does not hold a healthy one back; the
     shared record is written under its own lock.
  G  <sock>.relaunch "relaunching" reads working/restart, --wait --state idle
     does not return; with an old start time it reads never_drew; without a
     time it stays relaunching.

Run:  python3 tests/restart_launch_test.py        (uses ./dch)
"""
import isolate  # noqa: F401  first (#930)
import fcntl, glob, json, os, shutil, signal, stat, subprocess, sys, tempfile, time

HERE = os.path.dirname(os.path.abspath(__file__))
DCH = os.path.abspath(os.environ.get("DCH", os.path.join(HERE, "..", "dch")))
TAG = str(os.getpid())
RESUME = "resume all work"


def run(*args, timeout=90, **env):
    return subprocess.run([DCH] + list(args), capture_output=True, text=True,
                          timeout=timeout, env=dict(os.environ, **env))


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
    if run("--build").stdout.strip() == "lite":
        print("skip: dch-lite has no terminal mirror")
        return 0
    tmp = os.path.realpath(tempfile.mkdtemp())
    home, fc, bindir, proj, vers, state = (os.path.join(tmp, d) for d in (
        "home", "fc", "bin", "proj", "versions", "state"))
    for d in (home, fc, bindir, proj, vers):
        os.mkdir(d)
    os.makedirs(os.path.join(home, ".claude", "sessions"), mode=0o700)
    exe = os.path.join(vers, "2.0.0")
    link = os.path.join(bindir, "claude")
    known = os.path.join(state, "dch", "claude-launched")
    os.environ.update(HOME=home, XDG_RUNTIME_DIR=tmp, XDG_STATE_HOME=state,
                      FAKE_CLAUDE_DIR=fc,
                      PATH=bindir + os.pathsep + os.environ["PATH"],
                      DCH_AGENT_SETTLE_MS="500", DCH_AGENT_STEP_MS="8000",
                      DCH_AGENT_TIMEOUT_MS="40000", DCH_AGENT_DRAW_MS="3000")
    for k in ("DCH_SESSION", "DCH_SOCKET_DIR", "CLAUDE_CONFIG_DIR",
              "DCH_PAUSE_MSG", "DCH_RESUME_MSG", "DCH_NO_DETECT",
              "DCH_AGENT_LAUNCH_MS"):
        os.environ.pop(k, None)
    os.chdir(proj)
    names, pids, procs = [], set(), []
    fails = 0

    def check(msg, cond):
        nonlocal fails
        print("  %s %s" % ("ok  " if cond else "FAIL", msg))
        if not cond:
            fails += 1

    def put(name, text):
        with open(os.path.join(fc, name + ".tmp"), "w") as f:
            f.write(text)
        os.rename(os.path.join(fc, name + ".tmp"), os.path.join(fc, name))

    def install(path=exe):
        """a new file each time: another inode and mtime"""
        shutil.copy(os.path.join(HERE, "fake_claude.py"), path + ".new")
        os.chmod(path + ".new", 0o755)
        os.rename(path + ".new", path)

    def version_ctl(**k):
        put("version_ctl", json.dumps(k))

    def runs():
        try:
            with open(os.path.join(fc, "version_runs")) as f:
                r = [int(x) for x in f.read().split()]
        except OSError:
            r = []
        pids.update(r)
        return r

    def events(n, ev):
        try:
            with open(os.path.join(fc, n + ".log")) as f:
                got = [json.loads(l) for l in f if l.strip()]
        except OSError:
            got = []
        pids.update(e["pid"] for e in got)
        return [e for e in got if e["ev"] == ev]

    def starts(n):
        return events(n, "start")

    def typed(n):
        return [e["text"] for e in events(n, "line")]

    def row(n, **env):
        try:
            rows = json.loads(run("--ls-json", **env).stdout)
        except ValueError:
            return {}
        return next((x for x in rows if x.get("name") == n), {})

    def sess(base, cmd="claude", **ctl):
        n = base + TAG
        names.append(n)
        put(n + ".ctl", json.dumps(ctl))
        put("version", "1.0.0")
        subprocess.run([DCH, "--spawn", n, "--size", "100x30", cmd],
                       capture_output=True, check=True)
        ok = until(lambda: "auto mode on" in run("--read", n).stdout)
        put("version", "2.0.0")
        check("%s: the fake is up" % base, ok and len(starts(n)) == 1)
        return n

    def restart(n, *more, **env):
        p = subprocess.Popen([DCH, "--restart", n, "--include-agents"] +
                             list(more), stdout=subprocess.PIPE,
                             stderr=subprocess.STDOUT, text=True,
                             env=dict(os.environ, **env))
        procs.append(p)
        return p

    def finish(p):
        try:
            out, _ = p.communicate(timeout=90)
        except subprocess.TimeoutExpired:
            p.kill()
            out, _ = p.communicate()
        objs = []
        for l in out.splitlines():
            try:
                objs.append(json.loads(l))
            except ValueError:
                pass
        return p.returncode, out, objs

    def result(objs, n):
        r = [o for o in objs if o.get("name") == n and "result" in o and
             "phase" not in o]
        return (r[0]["result"], r[0]["reason"]) if len(r) == 1 else r

    def untouched(n):
        s = starts(n)
        return len(s) == 1 and alive(s[0]["pid"]) and not typed(n)

    def grab(paths):
        """flock every path; the open files, or None when one is held"""
        fs = [open(p, "a") for p in paths]
        try:
            for f in fs:
                fcntl.flock(f, fcntl.LOCK_EX | fcntl.LOCK_NB)
            return fs
        except OSError:
            let_go(fs)
            return None

    def let_go(fs):
        for f in fs or ():
            f.close()

    def bin_locks():         # one per binary, named by a hash of its path
        return glob.glob(known + ".*.lock")

    def lock_free():
        fs = grab(bin_locks())
        let_go(fs)
        return bool(fs)

    try:
        install()
        os.symlink(exe, link)

        # --- A: the first launch takes 5 s, over the 3 s draw limit ---
        a = sess("nla")
        version_ctl(sleep=5)
        n0 = len(runs())
        p = restart(a, "--json")
        seen = []
        while True:
            l = p.stdout.readline()
            if not l or '"phase":"preparing"' in l:
                break
            seen.append(l)
        check("A: phase preparing, before any other agent phase (%r)" % (
            l or seen), l and not any('"pausing"' in x for x in seen))
        r = row(a)
        check("A: meanwhile the old claude is alive, nothing typed, relaunch "
              "null", l and untouched(a) and "relaunch" in r and
              r["relaunch"] is None and p.poll() is None)
        rc, out, objs = finish(p)
        st = starts(a)
        check("A: then restarted: rc 0, ok, two launches, no draw kill "
              "(rc %s: %s)" % (rc, out.strip()[-200:]),
              rc == 0 and result(objs, a) == ("ok", "") and len(st) == 2 and
              "killed" not in out and
              sum(t.startswith(RESUME) for t in typed(a)) == 1)
        check("A: --version ran once (%d)" % (len(runs()) - n0),
              len(runs()) - n0 == 1)
        check("A: the record is a 0600 file, no temp file left",
              os.path.exists(known) and
              stat.S_IMODE(os.stat(known).st_mode) == 0o600 and
              not [x for x in os.listdir(os.path.dirname(known))
                   if x.startswith("claude-launched.") and
                   not x.endswith(".lock")])

        # --- C: known, replaced, and a path that does not name the version
        version_ctl()
        n0 = len(runs())
        rc, out, objs = finish(restart(a, "-f", "--json"))
        check("C: known binary: restarted, --version not run (rc %s, %d)" % (
            rc, len(runs()) - n0), rc == 0 and len(runs()) == n0 and
              len(starts(a)) == 3)
        install()
        rc, out, objs = finish(restart(a, "-f", "--json"))
        check("C: replaced binary: --version run once more (rc %s, %d)" % (
            rc, len(runs()) - n0), rc == 0 and len(runs()) == n0 + 1)
        os.utime(exe, (1000000000, 1000000000))
        rc, out, objs = finish(restart(a, "--json"))
        check("C: another mtime: run once more, then current (rc %s, %d, %r)"
              % (rc, len(runs()) - n0, result(objs, a)),
              rc == 0 and len(runs()) == n0 + 2 and
              result(objs, a) == ("skipped", "current"))
        os.unlink(link)
        install(link)
        slow = 0             # over 2 s: looked at again, so asked again
        for _ in range(2):
            slow += finish(restart(a, "--json"))[1].count('"preparing"')
        put("version", "3.0.0")
        rc, out, objs = finish(restart(a, "--json"))
        slow += out.count('"preparing"')
        check("C: a wrapper's path: asked each time, so a new version behind "
              "it is seen (%d, %r)" % (len(runs()) - n0, result(objs, a)),
              len(runs()) == n0 + 5 + slow and result(objs, a) == ("ok", ""))
        version_ctl(sleep=3)
        n0 = len(runs())
        rc, out, objs = finish(restart(a))
        version_ctl()
        check("C: a slow wrapper: looked at again, asked twice, said once "
              "(%d, %r)" % (len(runs()) - n0, out[-200:]),
              len(runs()) == n0 + 2 and
              out.count("waiting for the first launch") == 1 and
              "already on claude 3.0.0" in out)
        os.unlink(link)
        os.symlink(exe, link)

        # --- B: three at once ---
        bs = [sess("nlb%d" % i) for i in range(3)]
        install()
        version_ctl(sleep=3)
        n0 = len(runs())
        res = [finish(p) for p in [restart(b) for b in bs]]
        check("B: three restarts at once: rc 0 each (%r)" % [
            r[0] for r in res], all(r[0] == 0 for r in res))
        check("B: --version ran once (%d)" % (len(runs()) - n0),
              len(runs()) - n0 == 1)
        w = "waiting for the first launch of a new claude binary"
        check("B: each says so once (%r)" % [r[1].count(w) for r in res],
              [r[1].count(w) for r in res] == [1, 1, 1])

        # --- D: it fails; it hangs; another dch hangs in it ---
        d = sess("nld")
        d2 = sess("nle")
        install()
        version_ctl(rc=3)
        rc, out, objs = finish(restart(d, "--json"))
        check("D: fails: rc 1, failed binary_not_ready (rc %s, %s)" % (
            rc, out.strip()[-250:]), rc == 1 and result(objs, d) ==
              ("failed", "binary_not_ready") and "status 3" in out)
        check("D: fails: the session is untouched", untouched(d))
        version_ctl(sleep=60)
        n0 = len(runs())
        rc, out, objs = finish(restart(d, "--json",
                                       DCH_AGENT_LAUNCH_MS="2500"))
        check("D: hangs: rc 1, failed binary_not_ready (rc %s, %r)" % (
            rc, result(objs, d)), rc == 1 and result(objs, d) ==
              ("failed", "binary_not_ready") and "within 2s" in out)
        check("D: hangs: the session is untouched", untouched(d))
        r = runs()[n0:]
        check("D: hangs: run once, the child is gone, the lock free",
              len(r) == 1 and not alive(r[0]) and lock_free())
        n0 = len(runs())
        p = subprocess.Popen([DCH, "--restart", "--all", "--include-agents",
                              "--json"], stdout=subprocess.PIPE,
                             stderr=subprocess.STDOUT, text=True,
                             env=dict(os.environ, DCH_AGENT_LAUNCH_MS="2500"))
        procs.append(p)
        rc, out, objs = finish(p)
        check("D: --all: both reported, one launch (%r, %r, %d)" % (
            result(objs, d), result(objs, d2), len(runs()) - n0),
              result(objs, d) == result(objs, d2) ==
              ("failed", "binary_not_ready") and len(runs()) - n0 == 1)
        version_ctl()
        n0 = len(runs())
        fs = grab(bin_locks())
        rc, out, objs = finish(restart(d, "--json",
                                       DCH_AGENT_LAUNCH_MS="1500"))
        let_go(fs)
        check("D: the lock held elsewhere past the limit: binary_not_ready, "
              "not run (%r)" % (result(objs, d),), len(runs()) == n0 and
              result(objs, d) == ("failed", "binary_not_ready") and
              untouched(d))

        # --- E: dch dies in the wait ---
        version_ctl(sleep=60)
        n0 = len(runs())
        p = restart(d, "--json", DCH_AGENT_LAUNCH_MS="4000")
        r = until(lambda: runs()[n0:])
        held = r and not lock_free()
        p.send_signal(signal.SIGTERM)   # SIGINT: ignored under `&`
        p.communicate()
        check("E: a killed dch leaves the lock free while its child runs",
              held and alive(r[0]) and lock_free())
        check("E: the child ends by itself",
              r and until(lambda: not alive(r[0]), 12))
        check("E: the session is untouched", untouched(d))
        version_ctl(linger=30)
        t = time.time()
        rc, out, objs = finish(restart(d, "--json"))
        check("E: the next restart goes through, a child left holding "
              "--version's stdout does not hold it up (rc %s, %.0fs)" % (
                  rc, time.time() - t),
              result(objs, d) == ("ok", "") and time.time() - t < 25)

        # --- F: the session changes during the wait ---
        install()
        version_ctl(sleep=5)
        p = restart(d2, "--json")
        until(lambda: '"preparing"' in p.stdout.readline(), 8)
        run("--respawn", d2)
        rc, out, objs = finish(p)
        check("F: a respawn armed meanwhile: skipped, untouched (%r)" % (
            result(objs, d2),), result(objs, d2) == (
                "skipped", "respawn_pending") and untouched(d2))
        run("--respawn", d2, "--cancel")
        install()
        p = restart(d2, "--json")
        until(lambda: '"preparing"' in p.stdout.readline(), 8)
        subprocess.run([DCH, "-k", d2], capture_output=True)
        rc, out, objs = finish(p)
        check("F: the session ended meanwhile: reported, rc 1 (rc %s, %r)" % (
            rc, result(objs, d2)), rc == 1 and
              result(objs, d2) == ("failed", "claude_exited"))
        version_ctl()

        # --- H, I: a second binary, held in its --version ---
        for n in names:
            subprocess.run([DCH, "-k", n], capture_output=True)
        other = os.path.join(tmp, "other", "2.0.0")
        os.mkdir(os.path.dirname(other))
        install(other)
        # each session its own claude link, so that the one --all takes last
        # (in directory order) gets the held binary
        links, hs = {}, []
        for i in range(4):
            l = os.path.join(tmp, "h%d" % i, "claude")
            os.mkdir(os.path.dirname(l))
            os.symlink(exe, l)
            n = sess("nlh%d" % i, l)
            links[n] = l
            hs.append(n)
        finish(restart(hs[0], "-f"))           # exe: launched and recorded
        sdir = [b for b, _, fs in os.walk(tmp) if hs[0] + ".sock.ver" in fs][0]
        order = [x[:-5] for x in os.listdir(sdir) if x[:-5] in hs and
                 x.endswith(".sock")]
        gone, armed, moved, last = order
        os.unlink(links[last])
        os.symlink(other, links[last])
        n0 = {n: len(starts(n)) for n in hs}
        t0 = {n: len(typed(n)) for n in hs}
        put("version_hold", "/other/")
        p = subprocess.Popen([DCH, "--restart", "--all", "-f",
                              "--include-agents", "--json"],
                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                             text=True)
        procs.append(p)
        while True:
            l = p.stdout.readline()
            if not l or '"phase":"preparing"' in l:
                break
        check("H: --all waits for the second binary, on the last session "
              "(%r)" % l, last in l)
        subprocess.run([DCH, "-k", gone], capture_output=True)
        run("--respawn", armed)
        rc, out, objs = finish(restart(moved, "-f", "--json"))
        check("I: a healthy binary is restarted while another one hangs (rc "
              "%s, %r)" % (rc, result(objs, moved)), rc == 0 and
              result(objs, moved) == ("ok", "") and p.poll() is None)
        n1, t1 = len(starts(moved)), len(typed(moved))
        os.unlink(os.path.join(fc, "version_hold"))
        rc, out, objs = finish(p)
        check("H: a claude replaced meanwhile: agent_changed, nothing typed "
              "into the new one (%r, %r)" % (
                  result(objs, moved), typed(moved)[t1:]),
              result(objs, moved) == ("skipped", "agent_changed") and
              (len(starts(moved)), len(typed(moved))) == (n1, t1))
        check("H: a respawn armed meanwhile: respawn_pending, nothing typed "
              "(%r)" % (result(objs, armed),), result(objs, armed) == (
                  "skipped", "respawn_pending") and
              len(typed(armed)) == t0[armed])
        check("H: a session ended meanwhile: claude_exited, rc 1 (%r, rc %s)"
              % (result(objs, gone), rc), rc == 1 and
              result(objs, gone) == ("failed", "claude_exited"))
        check("H: the last one is restarted (%r)" % (result(objs, last),),
              result(objs, last) == ("ok", "") and
              len(starts(last)) == n0[last] + 1)
        run("--respawn", armed, "--cancel")

        # a hung first launch and a healthy new binary, both unknown
        install(other)
        install()
        put("version_hold", "/other/")
        v0 = len(runs())
        p = restart(last, "-f", "--json", DCH_AGENT_LAUNCH_MS="25000")
        until(lambda: len(runs()) > v0)
        rc, out, objs = finish(restart(moved, "-f", "--json",
                                       DCH_AGENT_LAUNCH_MS="4000"))
        check("I: a hung binary does not hold a healthy new one back (rc %s, "
              "%r)" % (rc, result(objs, moved)), rc == 0 and
              result(objs, moved) == ("ok", "") and p.poll() is None and
              len(runs()) == v0 + 2)

        # the record is written under its own lock, both entries kept
        def recorded():
            with open(known) as f:
                return [l.split()[-1] for l in f]

        with open(other) as f:       # this inode, not a line of an older one
            ino = " %d " % os.fstat(f.fileno()).st_ino
        fs = grab([known + ".lock"])
        os.unlink(os.path.join(fc, "version_hold"))
        until(lambda: not alive(runs()[v0]))
        time.sleep(0.5)
        with open(known) as f:
            early = ino in f.read()
        let_go(fs)
        rc, out, objs = finish(p)
        with open(known) as f:
            late = ino in f.read()
        check("I: the record waits for its lock and keeps the other's line "
              "(%s, %s, %r)" % (early, late, recorded()),
              fs and not early and late and exe in recorded() and
              result(objs, last) == ("ok", ""))
        install(other)
        fs = grab([known + ".lock"])
        rc, out, objs = finish(restart(last, "-f", "--json"))
        let_go(fs)
        with open(other) as f:
            ino = " %d " % os.fstat(f.fileno()).st_ino
        with open(known) as f:
            late = ino in f.read()
        check("I: the record's lock never had: restarted, not recorded (rc "
              "%s, %r)" % (rc, result(objs, last)), fs and not late and
              result(objs, last) == ("ok", ""))

        # --- G: the marker of a relaunch nobody watches any more ---
        g = sess("nlg", nodraw=99)
        t0 = time.time() * 1000
        p = restart(g, DCH_AGENT_DRAW_MS="60000", DCH_AGENT_STEP_MS="60000")
        until(lambda: len(starts(g)) == 2, 30)
        p.kill()
        p.communicate()
        far = dict(DCH_AGENT_DRAW_MS="60000", DCH_AGENT_STEP_MS="60000")
        near = dict(DCH_AGENT_DRAW_MS="100", DCH_AGENT_STEP_MS="100")

        def three(r):
            return (r.get("state"), r.get("state_source"), r.get("relaunch"))

        r = row(g, **far)
        check("G: relaunching reads working, source restart (%r)" % (
            three(r),), three(r) == ("working", "restart", "relaunching"))
        r = run("--wait", g, "--state", "idle", "--timeout", "1500", **far)
        check("G: --wait --state idle does not return on it (rc %d)" %
              r.returncode, r.returncode != 0)
        mark = os.path.join(tmp, "x")
        for base, _, fs in os.walk(tmp):
            if g + ".sock.relaunch" in fs:
                mark = os.path.join(base, g + ".sock.relaunch")
        try:
            with open(mark) as f:
                txt = f.read().split("\n")
        except OSError:
            txt = []
        check("G: the marker's first line is as before, the start time on "
              "the second (%r)" % txt, len(txt) == 3 and
              txt[0] == "relaunching" and txt[1].endswith(" claude") and
              t0 <= int(txt[1].split()[0]) <= time.time() * 1000)
        os.utime(mark)      # as touch_sidecars: the mtime is no age
        r = row(g, **near)
        check("G: older than draw + step + draw: never_drew, blocked (%r)" % (
            three(r),), three(r) == ("blocked", "restart", "never_drew") and
              "the relaunched claude drew nothing" in
              (r.get("state_reason") or ""))
        with open(mark, "w") as f:
            f.write("relaunching\n")
        r = row(g, **near)
        check("G: a marker without a time (1.291.0) stays relaunching (%r)" % (
            three(r),), three(r) == ("working", "restart", "relaunching"))
        with open(mark, "w") as f:
            f.write("never_drew it hung\n")
        r = row(g, **far)
        check("G: a written never_drew is as before (%r)" % (three(r),),
              three(r) == ("blocked", "restart", "never_drew") and
              r.get("state_reason") == "it hung")
    finally:
        for p in procs:
            if p.poll() is None:
                p.kill()
        for n in names:
            subprocess.run([DCH, "-k", n], capture_output=True)
        time.sleep(0.3)
        for n in names:
            starts(n)
        runs()
        for pid in pids:      # safety net: only the fakes this test started
            if alive(pid):
                try:
                    os.kill(pid, 9)
                except OSError:
                    pass
        shutil.rmtree(tmp, ignore_errors=True)
    if fails:
        print("FAIL: %d first launch check(s) failed" % fails)
        return 1
    print("PASS: restart first launch")
    return 0


if __name__ == "__main__":
    sys.exit(main())
