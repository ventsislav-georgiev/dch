#!/usr/bin/env python3
"""#858: a warm `dch --xray <n> --questions --json` (a live Claude session's
kept answer under 10 s) is served without running the command and without a
process walk: no xr_names (every process) and no claude_find (the session's
tree and every record). The DCH_DEBUG trace shows each walk; a cold read
shows both (the control). A new conversation (/clear: the record's sid
changes) or a second Claude beside the first never gets the kept answer.
#856: past 10 s the same warm path answers "refreshing" (one background
refresh), or exact at any age while the questions_watch files' stamp holds
(a written file, a created missing one, a changed line: refreshing again).
#902: the master's pass (DCH_LIST_PASS=1) runs no command while the kept
answer's watch stamp holds, up to 60 min old (#915); dch --config knows
questions_watch.

Run:  python3 tests/xray_questions_warm_test.py   (uses ./dch; run.sh isolates)
"""
import isolate  # noqa: F401  first (#930)
import json, os, shutil, signal, subprocess, sys, tempfile, time

HERE = os.path.dirname(os.path.abspath(__file__))
DCH = os.path.abspath(os.environ.get("DCH", os.path.join(HERE, "..", "dch")))
fails = [0]


def check(msg, cond, detail=""):
    print("  %s %s" % ("ok  " if cond else "FAIL", msg))
    if not cond:
        fails[0] += 1
        if detail:
            print("       " + str(detail)[:900])


T = os.path.realpath(tempfile.mkdtemp(prefix="xqw",
                                      dir=os.environ.get("DCH_TEST_TMP")))
HOME = os.path.join(T, "home")
RECS = os.path.join(HOME, ".claude", "sessions")
os.makedirs(RECS)
CONFIG = os.path.join(T, "config")
RUNS = os.path.join(T, "runs")
ENV = {k: v for k, v in os.environ.items()
       if not k.startswith(("DCH_SESSION", "DCH_SOCKET_DIR", "DCH_DEBUG",
                            "CLAUDE", "Malloc"))}
ENV.update(XDG_RUNTIME_DIR=T, XDG_STATE_HOME=os.path.join(T, "state"),
           HOME=HOME, DCH_CONFIG=CONFIG, DCH_LOGIN_ENV="0", DCH_NO_REMOTE="1",
           DCH_QUESTIONS_TICK_MS="600000")
SID1 = "11111111-2222-4333-8444-555555555555"
SID2 = "66666666-7777-4888-8999-aaaaaaaaaaaa"
SID3 = "bbbbbbbb-cccc-4ddd-8eee-ffffffffffff"

# a Claude stand-in: its record as Claude Code writes it; SIGUSR1 rewrites
# it with the sid in <T>/newsid (a /clear)
FAKE = os.path.join(T, "fake.py")
with open(FAKE, "w") as f:
    f.write("#!%s\n" % sys.executable + r'''
import json, os, signal, subprocess, sys, time
pid = os.getpid()
start = subprocess.run(["/bin/ps", "-o", "lstart=", "-p", str(pid)],
                       capture_output=True, text=True,
                       env={"LC_ALL": "C", "TZ": "UTC"}).stdout.strip()
def rec(sid):
    p = os.path.join(%r, "%%d.json" %% pid)
    with open(p + ".tmp", "w") as f:
        json.dump({"pid": pid, "sessionId": sid, "cwd": os.getcwd(),
                   "procStart": start, "version": "2.1.0",
                   "kind": "interactive", "status": "idle",
                   "statusUpdatedAt": int(time.time() * 1000)}, f)
    os.chmod(p + ".tmp", 0o600)
    os.rename(p + ".tmp", p)
signal.signal(signal.SIGUSR1,
              lambda *a: rec(open(%r).read().strip()))
rec(sys.argv[1])
while True:
    time.sleep(1)
''' % (RECS, os.path.join(T, "newsid")))
os.chmod(FAKE, 0o755)
Q = os.path.join(T, "q.py")
with open(Q, "w") as f:
    f.write("#!%s\n" % sys.executable + r'''
import json, os, sys
open(%r, "a").write("b\n" if os.environ.get("DCH_QS_REFRESH") else "r\n")
if os.path.exists(%r):
    sys.exit(1)
for i in range(2):
    print(json.dumps({"id": "W%%d" %% i, "title": "w %%d" %% i,
                      "status": "pending"}))
''' % (RUNS, os.path.join(T, "qfail")))
os.chmod(Q, 0o755)
with open(CONFIG, "w") as f:
    f.write("questions_command = %s\n" % Q)


def dch(*a, env=None):
    return subprocess.run([DCH] + list(a), capture_output=True, text=True,
                          timeout=30, env=env or ENV, stdin=subprocess.DEVNULL)


def nruns():
    try:
        return open(RUNS).read().split().count("r")
    except OSError:
        return 0


def read(name):
    """the header, the rows, this read's own trace lines"""
    tr = os.path.join(T, "trace")
    if os.path.exists(tr):
        os.unlink(tr)
    p = subprocess.Popen([DCH, "--xray", name, "--questions", "--json"],
                         stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                         stdin=subprocess.DEVNULL, text=True,
                         env=dict(ENV, DCH_DEBUG=tr))
    out, _ = p.communicate(timeout=30)
    try:
        ls = [json.loads(l) for l in out.splitlines()]
    except ValueError:
        ls = [{}]
    try:
        own = [l for l in open(tr) if (" %d " % p.pid) in l or
               ("[%d]" % p.pid) in l or ("pid=%d" % p.pid) in l]
    except OSError:
        own = []
    walks = [w for w in ("xr_names", "claude_find")
             if any(w + " " in l for l in own)]
    return p.returncode, (ls or [{}])[0], ls[1:], walks, out


def nbg():
    try:
        return open(RUNS).read().split().count("b")
    except OSError:
        return 0


def side():
    for d, _, fs in os.walk(T):
        if "xqw.sock.questions.json" in fs:
            return os.path.join(d, "xqw.sock.questions.json")
    return os.path.join(T, "none")


def age_by(sec):
    """the kept answer sec older (its epoch and its run's start in us)"""
    with open(side()) as f:
        k, rest = f.read().split("\n", 1)
    w = k.split(" ")
    w[2] = str(int(w[2]) - sec)
    w[3] = str(int(w[3]) - sec * 1000000)
    with open(side(), "w") as f:
        f.write("%s\n%s" % (" ".join(w), rest))


def wait_bg(secs=20.0):
    """#856: until no background refresh holds <sock>.questions.refresh"""
    import fcntl
    end = time.time() + secs
    while time.time() < end:
        try:
            with open(side()[:-5] + ".refresh", "a") as f:
                fcntl.flock(f, fcntl.LOCK_EX | fcntl.LOCK_NB)
                return True
        except BlockingIOError:
            time.sleep(0.05)
    return False


def unlimit():
    with open(side()[:-5] + ".refresh", "w") as f:
        f.write("1\n")


def watch_conf(*files):
    with open(CONFIG, "w") as f:
        f.write("questions_command = %s\n" % Q)
        if files:
            f.write("questions_watch = %s\n" % " ".join(files))


def qpass():
    """#902: the master's pass, as master.c runs it (DCH_LIST_PASS=1)"""
    return dch("--xray", "xqw", "--questions", "--json",
               env=dict(ENV, DCH_LIST_PASS="1")).returncode


def recs():
    # the records, not a <pid>.json.tmp a fake is writing (#863): dch
    # reads only *.json, so until rename() a second Claude is not one
    return sorted(n for n in os.listdir(RECS) if n.endswith(".json"))


def until(pred, secs=8.0):
    end = time.time() + secs
    while not pred() and time.time() < end:
        time.sleep(0.05)
    return pred()


def main():
    go = os.path.join(T, "go")
    # the second Claude starts beside the first when go appears
    dch("--spawn", "xqw", "sh", "-c",
        "%s %s & while [ ! -e %s ]; do sleep 0.1; done; %s %s & wait"
        % (FAKE, SID1, go, FAKE, SID3))
    try:
        check("the fake Claude's record", until(lambda: len(recs()) == 1),
              recs())
        rc, h, rows, walks, out = read("xqw")
        check("cold: the command runs, the Claude's sid, no cache",
              rc == 0 and nruns() == 1 and h.get("session_id") == SID1 and
              "cached" not in h and len(rows) == 3, (rc, nruns(), out))
        check("cold: the trace shows both walks (the control)",
              walks == ["xr_names", "claude_find"], walks)
        cold = out
        rc, h, rows, walks, out = read("xqw")
        check("warm: the kept answer, no run",
              rc == 0 and nruns() == 1 and h.get("cached") is True and
              h.get("session_id") == SID1 and len(rows) == 3,
              (rc, nruns(), out))
        check("warm: no process walk (no xr_names, no claude_find)",
              walks == [], walks)
        check("warm: the same bytes as the cold answer, plus cached/age",
              out.replace(',"cached":true,"age":%d' % h.get("age", -1), "",
                          1) == cold, (cold[:200], out[:200]))

        # /clear: a new conversation in the same Claude
        with open(os.path.join(T, "newsid"), "w") as f:
            f.write(SID2)
        pid = int(recs()[0].split(".")[0])
        os.kill(pid, signal.SIGUSR1)
        check("the record names the new sid", until(lambda: SID2 in open(
            os.path.join(RECS, recs()[0])).read()))
        rc, h, rows, walks, out = read("xqw")
        check("/clear: the new sid's answer, the command runs, not cached",
              rc == 0 and nruns() == 2 and h.get("session_id") == SID2 and
              "cached" not in h, (rc, nruns(), out))
        rc, h, rows, walks, out = read("xqw")
        check("/clear: then warm again with no walk",
              rc == 0 and nruns() == 2 and h.get("cached") is True and
              h.get("session_id") == SID2 and walks == [], (nruns(), walks))

        # #856: past 10 s, the kept answer at once on the warm path:
        # refreshing (one background run), or exact by questions_watch
        led = os.path.join(T, "ledger.sqlite3")
        wal = os.path.join(T, "ledger.sqlite3-wal")
        with open(led, "w") as f:
            f.write("v1")
        watch_conf(led, wal)	# the wal missing: a stamp too
        age_by(11)
        t0 = time.time()
        rc, h, rows, walks, out = read("xqw")
        dt = time.time() - t0
        check("#856 warm: 11 s old, no watch stamp kept: refreshing, no "
              "run in the read, no walk (%.3fs)" % dt,
              rc == 0 and h.get("cached") is True and
              h.get("refreshing") is True and "stale" not in h and
              nruns() == 2 and walks == [] and len(rows) == 3,
              (rc, nruns(), walks, out[:300]))
        check("#856 warm: exactly one background refresh",
              wait_bg() and nbg() == 1, nbg())
        rc, h, rows, walks, out = read("xqw")
        check("#856 warm: after it, cached, not refreshing, its W stamp",
              rc == 0 and h.get("cached") is True and
              "refreshing" not in h and nbg() == 1 and walks == [] and
              "\nW " in open(side()).read(), (nbg(), walks, out[:300]))
        age_by(100)
        rc, h, rows, walks, out = read("xqw")
        check("#856 warm: 100 s old, watched files unchanged: exact, no "
              "refreshing, no run",
              rc == 0 and h.get("cached") is True and h.get("age", 0) >= 100
              and "refreshing" not in h and nbg() == 1 and nruns() == 2 and
              walks == [], (nbg(), walks, out[:300]))
        n = 1
        for what, change in (
                ("a watched file written",
                 lambda: open(led, "a").write("x")),
                ("a missing watched file created",
                 lambda: open(wal, "w").write("w")),
                ("the questions_watch line changed",
                 lambda: watch_conf(led))):
            change()
            unlimit()
            rc, h, rows, walks, out = read("xqw")
            ok = wait_bg()
            n += 1
            check("#856 warm: %s: refreshing, one refresh" % what,
                  rc == 0 and h.get("refreshing") is True and ok and
                  nbg() == n and walks == [], (nbg(), n, out[:300]))
            age_by(100)
            rc, h, rows, walks, out = read("xqw")
            check("#856 warm: %s: then exact again at 100 s" % what,
                  rc == 0 and "refreshing" not in h and nbg() == n,
                  (nbg(), out[:300]))
        # #902: the master's pass skips the command while the kept
        # answer's watch stamp holds, under the 10 min floor
        r0 = nruns()
        cnt = side()[:-5]
        check("#902 pass: stamp unchanged: no run, the count kept",
              qpass() == 0 and nruns() == r0 and os.path.exists(cnt),
              (nruns(), r0))
        open(led, "a").write("y")
        check("#902 pass: a watched file written: the command runs",
              qpass() == 0 and nruns() == r0 + 1, (nruns(), r0))
        check("#902 pass: then no run again",
              qpass() == 0 and nruns() == r0 + 1, (nruns(), r0))
        # #915: an hour of the master's 60 s passes, the watch unchanged:
        # one run at the 60 min floor (the 10 min one ran six)
        h0 = nruns()
        for _ in range(60):
            age_by(60)
            qpass()
        print("  #915 runs in one hour of passes, watch unchanged: %d"
              % (nruns() - h0))
        check("#915 pass: an hour, watch unchanged: one run, not six",
              nruns() - h0 == 1, nruns() - h0)
        r0 = nruns()
        age_by(610)
        check("#915 pass: 610 s old, watch unchanged: no run",
              qpass() == 0 and nruns() == r0, (nruns(), r0))
        age_by(1200)
        open(led, "a").write("y")
        check("#915 pass: a watched file written at 30 min: a run at once",
              qpass() == 0 and nruns() == r0 + 1, (nruns(), r0))
        r0 = nruns()
        age_by(3590)
        check("#915 pass: 3590 s old: still no run",
              qpass() == 0 and nruns() == r0, (nruns(), r0))
        age_by(20)
        check("#915 pass: past the 60 min floor: the command runs",
              qpass() == 0 and nruns() == r0 + 1, (nruns(), r0))
        os.unlink(cnt)
        check("#902 pass: no <sock>.questions count: the command runs",
              qpass() == 0 and nruns() == r0 + 2 and os.path.exists(cnt),
              (nruns(), r0))
        watch_conf()
        check("#902 pass: no questions_watch: the command runs every pass",
              qpass() == 0 and qpass() == 0 and nruns() == r0 + 4,
              (nruns(), r0))
        # #902: dch --config knows questions_watch
        rs = (dch("--config", "questions_watch", led).returncode,
              dch("--config", "questions_watch").stdout.strip(),
              "questions_watch = %s" % led in dch("--config").stdout,
              dch("--config", "questions_watch", "--unset").returncode,
              "questions_watch" in open(CONFIG).read())
        check("#902 --config questions_watch: sets, reads, lists, unsets",
              rs == (0, led, True, 0, False), rs)

        # #861: a failed background refresh, on the warm path too: stale
        # with its warn, not refreshing while none runs
        open(os.path.join(T, "qfail"), "w").close()
        age_by(100)
        unlimit()
        rc, h, rows, walks, out = read("xqw")
        ok = wait_bg()
        rc2, h2, rows2, walks2, out2 = read("xqw")
        check("#861 warm: a failed refresh: then stale with its warn, not "
              "refreshing, no walk, no run",
              rc == 0 and h.get("refreshing") is True and ok and
              nbg() == n + 1 and rc2 == 0 and h2.get("stale") is True and
              h2.get("warn") == "questions_command: exit 1" and
              "refreshing" not in h2 and walks2 == [] and nruns() == r0 + 4 and
              len(rows2) == 3, (nbg(), nruns(), walks2, out2[:300]))
        os.unlink(os.path.join(T, "qfail"))

        # NIT-XI101: a refresh that died before its outcome leaves a fresh
        # start line and no lock: stale, never refreshing, nothing started
        with open(side()[:-5] + ".refresh", "w") as f:
            f.write("%d\n" % int(time.time()))
        age_by(100)
        b0 = nbg()
        rc, h, rows, walks, out = read("xqw")
        check("XI101 warm: a dead refresh's fresh line: stale, not "
              "refreshing, none started",
              rc == 0 and h.get("cached") is True and h.get("stale") is True
              and "refreshing" not in h and nbg() == b0 and walks == [],
              (nbg(), b0, out[:300]))

        # a second Claude beside the first: claude_find counts two, so the
        # first one's kept answer is not this session's
        open(go, "w").close()
        check("the second record", until(lambda: len(recs()) == 2), recs())
        rc, h, rows, walks, out = read("xqw")
        check("two Claudes: the full path (walks), never the kept answer",
              rc == 0 and "cached" not in h and nruns() == r0 + 5 and
              h.get("session_id") not in (SID2, SID3) and
              "claude_find" in walks, (rc, nruns(), walks, out[:300]))
    finally:
        dch("-k", "xqw")
    print("%s: %d failure(s)" % (os.path.basename(__file__), fails[0]))
    return 1 if fails[0] else 0


if __name__ == "__main__":
    try:
        rc = main()
    finally:
        shutil.rmtree(T, ignore_errors=True)
    sys.exit(rc)
