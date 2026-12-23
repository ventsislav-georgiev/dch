"""tests/sweep.sh stops the masters of a killed test run, and only those (#917).

The runner exports DCHTEST_OWNER=<its pid>; a master inherits it. A master
whose owner pid is dead is stopped by the next sweep. One whose owner lives
(a concurrent run) stays. One with no mark stays unless its socket is under
a dchv* dir and it is older than DCH_SWEEP_AGE. Every sweep here is scoped
to this test's own temp dirs with DCH_SWEEP_UNDER, so it never sees another
run's masters or the user's sessions.

Run:  python3 tests/sweep_test.py        (uses ./dch)
"""
import isolate  # noqa: F401  first (#930)
import os, subprocess, sys, tempfile, time

HERE = os.path.dirname(os.path.abspath(__file__))
DCH = os.path.abspath(os.environ.get("DCH", os.path.join(HERE, "..", "dch")))
SWEEP = os.path.join(HERE, "sweep.sh")
fails = []


def check(msg, cond):
    print("  %s %s" % ("ok  " if cond else "FAIL", msg))
    if not cond:
        fails.append(msg)


def main():
    # set by the runner: the suite's own masters carry it (#917)
    if os.environ.get("DCH_TEST_TMP"):
        own = os.environ.get("DCHTEST_OWNER", "")
        check("runner exports DCHTEST_OWNER, a live pid",
              own.isdigit() and subprocess.run(["ps", "-p", own],
                                               capture_output=True).returncode == 0)
    base = os.environ.get("DCH_TEST_TMP", "/tmp")
    tv = os.path.realpath(tempfile.mkdtemp(prefix="dchv", dir=base))
    to = os.path.realpath(tempfile.mkdtemp(prefix="dchs", dir=base))
    env0 = {k: v for k, v in os.environ.items()
            if not k.startswith("DCH_") and k != "DCHTEST_OWNER"}
    env0.update(DCH_LOGIN_ENV="0")
    spawned = []

    def sockdir(tmp):
        return os.path.join(tmp, "dch-%d" % os.getuid())

    def masters(tmp, n):
        sp = os.path.join(sockdir(tmp), n + ".sock -- ")
        out = subprocess.run(["ps", "-axww", "-o", "pid=,args="], text=True,
                             errors="replace", capture_output=True).stdout
        return [int(l.split(None, 1)[0]) for l in out.splitlines()
                if " --master-of " + sp in l]

    def spawn(tmp, n, owner=None):
        e = dict(env0, XDG_RUNTIME_DIR=tmp, HOME=tmp,
                 XDG_STATE_HOME=os.path.join(tmp, "state"))
        if owner is not None:
            e["DCHTEST_OWNER"] = str(owner)
        r = subprocess.run([DCH, "--spawn", n, "--size", "80x24", "sh"], env=e,
                           capture_output=True, text=True, timeout=30)
        spawned.append((tmp, n))
        return r.returncode == 0 and bool(masters(tmp, n))

    def sweep(under, **kw):
        e = dict(os.environ, DCH_SWEEP_UNDER=under, **kw)
        return subprocess.run(["sh", SWEEP], env=e, capture_output=True,
                              text=True, timeout=60).stdout

    def gone(tmp, n, t=5.0):
        end = time.time() + t
        while masters(tmp, n) and time.time() < end:
            time.sleep(0.05)
        return not masters(tmp, n)

    try:
        # a killed run: its owner pid has exited
        p = subprocess.Popen(["true"])
        p.wait()
        ok = spawn(tv, "dead", p.pid) and spawn(tv, "live", os.getpid()) \
            and spawn(tv, "young") and spawn(to, "plain")
        check("four masters spawned", ok)
        dm = masters(tv, "dead")

        out = sweep(tv, DCH_SWEEP_DRY="1")
        check("dry run lists the dead owner's master, stops nothing",
              ok and out.split() == [str(dm[0]), os.path.join(sockdir(tv), "dead.sock")]
              and masters(tv, "dead") == dm)

        out = sweep(tv)
        check("dead owner: its master is stopped", ok and gone(tv, "dead"))
        check("sweep prints only that master",
              ok and out.split() == [str(dm[0]), os.path.join(sockdir(tv), "dead.sock")])
        check("live owner (a concurrent run): master untouched",
              ok and masters(tv, "live"))
        check("no mark, younger than 2 h: master untouched",
              ok and masters(tv, "young"))

        # past the age: an unmarked master under a dchv* dir goes
        sweep(tv, DCH_SWEEP_AGE="0")
        check("no mark, dchv dir, older than the age: stopped",
              ok and gone(tv, "young"))
        check("live owner still untouched past the age",
              ok and masters(tv, "live"))
        sweep(to, DCH_SWEEP_AGE="0")
        check("no mark, not under a dchv dir (a live session): untouched",
              ok and masters(to, "plain"))

        # the user's live sessions: a machine-wide dry run never lists a
        # socket in a /tmp/dch-* dir (read-only, stops nothing)
        e = dict(os.environ, DCH_SWEEP_DRY="1")
        e.pop("DCH_SWEEP_UNDER", None)
        out = subprocess.run(["sh", SWEEP], env=e, capture_output=True,
                             text=True, timeout=60).stdout
        check("machine-wide dry run lists no /tmp/dch-* session",
              "/tmp/dch-" not in out)
    finally:
        for tmp, n in spawned:
            subprocess.run([DCH, "-k", n], env=dict(env0, XDG_RUNTIME_DIR=tmp),
                           capture_output=True, timeout=30)
    if fails:
        print("FAIL: %d" % len(fails))
        sys.exit(1)
    print("PASS")


if __name__ == "__main__":
    main()
