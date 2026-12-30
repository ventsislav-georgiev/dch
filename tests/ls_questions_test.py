#!/usr/bin/env python3
"""--ls-json "questions" (#755): the session master runs questions_command
(as `dch --xray <n> --questions --json` does) on a slow tick and caches the
pending rows' count in <sock>.questions; --ls-json reads it, never spawns.

Covered: 2 pending + 1 done -> "questions":2; 0 pending -> 0 after the next
tick; a failing run keeps the last count; --ls-json stays fast while a slow
command runs; no questions_command -> no key; a --questions read updates the
count at once (a session with a long tick, before its first run: no key);
#789: the kept answer (<sock>.questions.json): fresh answers with no run;
#856: older answers at once "refreshing" with one background refresh (one
at a time per session, one start per 10 s, a failed one keeps the answer,
an answer meanwhile keeps nothing); stale + a failed or timed-out run only
when no refresh can start; no kept answer + a failure and no command keep
today's answers, an answer drops it;
3 sessions with short ticks run their questions_command one at a time
(machine-wide lock), each still getting its count; #815: 5 sessions on a
tick shorter than their runs' total each run again within a bound. #788: the count pass
survives the start binary's deletion after --restart onto another copy,
after a PATH-style symlink is retargeted, and with a dead argv[0].
DCH_QUESTIONS_TICK_MS (test-only) shortens the tick. Temp HOME, DCH_CONFIG,
runtime dir.

Run:  python3 tests/ls_questions_test.py        (uses ./dch; run.sh isolates)
"""
import isolate  # noqa: F401  first (#930)
import json, os, shutil, subprocess, sys, tempfile, time

HERE = os.path.dirname(os.path.abspath(__file__))
DCH = os.path.abspath(os.environ.get("DCH", os.path.join(HERE, "..", "dch")))
fails = [0]
MEDIAN_IDLE_MAX = float(os.environ.get("MEDIAN_IDLE_MAX", "0.6"))


def check(msg, cond, detail=""):
    print("  %s %s" % ("ok  " if cond else "FAIL", msg))
    if not cond:
        fails[0] += 1
        if detail:
            print("       " + str(detail)[:900])


T = os.path.realpath(tempfile.mkdtemp(prefix="lsq",
                                      dir=os.environ.get("DCH_TEST_TMP")))
HOME = os.path.join(T, "home")
os.makedirs(HOME)
CONFIG = os.path.join(T, "config")
MODE = os.path.join(T, "mode")
ENV = {k: v for k, v in os.environ.items()
       if not k.startswith(("DCH_SESSION", "DCH_SOCKET_DIR", "DCH_DEBUG",
                            "CLAUDE", "Malloc"))}
ENV.update(XDG_RUNTIME_DIR=T, XDG_STATE_HOME=os.path.join(T, "state"),
           HOME=HOME, DCH_CONFIG=CONFIG, DCH_LOGIN_ENV="0", DCH_NO_REMOTE="1")
SCRIPT = os.path.join(T, "q.py")
with open(SCRIPT, "w") as f:
    f.write("#!%s\n" % sys.executable + r'''
import json, sys, time
mode = open(%r).read().strip()
if mode == "fail":
    sys.exit(1)
if mode == "slow":
    time.sleep(3)
    mode = "1"
for i in range(int(mode)):
    print(json.dumps({"id": "Q%%d" %% i, "title": "open %%d" %% i,
                      "status": "pending", "label": "OPEN"}))
print(json.dumps({"id": "D", "title": "done one", "status": "done"}))
''' % MODE)
os.chmod(SCRIPT, 0o755)


def dch(*a, env=None, timeout=30):
    return subprocess.run([DCH] + list(a), capture_output=True, text=True,
                          timeout=timeout, env=env or ENV,
                          stdin=subprocess.DEVNULL)


def config(on):
    with open(CONFIG, "w") as f:
        if on:
            f.write("questions_command = %s\n" % SCRIPT)


def mode(m):
    with open(MODE, "w") as f:
        f.write(m)


def row(name):
    r = dch("--ls-json")
    try:
        return {x["name"]: x for x in json.loads(r.stdout)}.get(name, {})
    except ValueError:
        return {"bad": r.stdout}


def until(name, pred, secs=8.0):
    end = time.time() + secs
    while True:
        r = row(name)
        if pred(r) or time.time() > end:
            return r
        time.sleep(0.1)


def verfile(name):
    for d, _, fs in os.walk(T):
        if name + ".sock.ver" in fs:
            return os.path.join(d, name + ".sock.ver")


def old_master():
    """#760: --questions on a master older than 1.217.0 (or with no version
    sidecar) writes no count; one that reports 1.217.0 does."""
    slow = dict(ENV, DCH_QUESTIONS_TICK_MS="600000")
    mode("2")
    config(True)
    dch("--spawn", "lqo", "sh", "-c", "sleep 120", env=slow)
    try:
        vf = verfile("lqo")
        check("version sidecar found", vf is not None)
        for what, ver in (("1.216.0", "1.216.0"), ("no sidecar", None),
                          ("empty", ""), ("1.217.0", "1.217.0")):
            if ver is None:
                os.unlink(vf)
            else:
                with open(vf, "w") as f:
                    f.write(ver)
            q = dch("--xray", "lqo", "--questions", "--json")
            got = row("lqo")
            want = 2 if ver == "1.217.0" else None
            check("--questions on a master with version %s: %s" % (what,
                  "count stored" if want else "no sidecar"),
                  q.returncode == 0 and got.get("questions") == want,
                  (q.returncode, got))
            for d, _, fs in os.walk(T):
                for x in fs:
                    # #789: the kept answer too, so the next read runs
                    if x in ("lqo.sock.questions", "lqo.sock.questions.json"):
                        os.unlink(os.path.join(d, x))
    finally:
        dch("-k", "lqo")


def gone_exe():
    """#760: the master's dch binary vanishes (brew upgrade removed the
    keg): the next tick drops the count; a failing run (exit 1) kept it."""
    X = os.path.join(T, "cellar", "1.217.0", "bin")
    os.makedirs(X)
    exe = os.path.join(X, "dch")
    shutil.copy2(DCH, exe)
    fast = dict(ENV, DCH_QUESTIONS_TICK_MS="300")
    mode("2")
    config(True)
    subprocess.run([exe, "--spawn", "lqx", "sh", "-c", "sleep 120"],
                   env=fast, stdin=subprocess.DEVNULL, capture_output=True)
    try:
        got = until("lqx", lambda x: x.get("questions") == 2)
        check("count 2 through the copied binary", got.get("questions") == 2,
              got)
        mode("fail")
        time.sleep(1.5)
        check("exit 1 keeps the count", row("lqx").get("questions") == 2)
        os.rename(os.path.dirname(X), os.path.dirname(X) + ".gone")
        got = until("lqx", lambda x: "questions" not in x)
        check("binary gone (exec fails, 127): the key goes away",
              "questions" not in got and got.get("name") == "lqx", got)
    finally:
        dch("-k", "lqx")


def master_cmd(name):
    """The command line of the master serving <name> ('' if none)."""
    r = subprocess.run(["ps", "-axww", "-o", "command="], capture_output=True,
                       text=True, errors="replace")
    for l in r.stdout.splitlines():
        if "--master-of" in l and "/%s.sock " % name in l:
            return l
    return ""


def kept_exe():
    """#788: the count pass keeps running when the binary a session was
    started from is deleted after an upgrade."""
    fast = dict(ENV, DCH_QUESTIONS_TICK_MS="300")
    mode("2")
    config(True)
    bins = {}
    for d in ("A", "B", "C", "D"):
        os.makedirs(os.path.join(T, "keg", d))
        bins[d] = os.path.join(T, "keg", d, "dch")
        shutil.copy2(DCH, bins[d])

    # --restart onto B, then the old keg A goes (brew cleanup)
    subprocess.run([bins["A"], "--spawn", "lqr", "sh", "-c", "sleep 120"],
                   env=fast, stdin=subprocess.DEVNULL, capture_output=True)
    try:
        got = until("lqr", lambda x: x.get("questions") == 2)
        check("restart: count 2 from keg A", got.get("questions") == 2, got)
        r = subprocess.run([bins["B"], "--restart", "lqr"], env=fast,
                           stdin=subprocess.DEVNULL, capture_output=True,
                           text=True, timeout=30)
        check("restart onto keg B", r.returncode == 0, r.stderr)
        shutil.rmtree(os.path.dirname(bins["A"]))
        check("restart: the master's argv[0] is keg B",
              master_cmd("lqr").startswith(bins["B"] + " "), master_cmd("lqr"))
        mode("3")
        got = until("lqr", lambda x: x.get("questions") == 3)
        check("restart, keg A deleted: the count pass still runs (3)",
              got.get("questions") == 3, got)
        sock = verfile("lqr")[:-4]
        sockdir = os.path.dirname(sock)
        check("restart, keg A deleted: <sock>.questions kept",
              os.path.exists(sock + ".questions"))
    finally:
        dch("-k", "lqr")

    # started through an absolute symlink: the master keeps the symlink,
    # so retargeting it (an upgrade) and deleting the old keg is survived
    link = os.path.join(T, "keg", "bin-dch")
    os.symlink(bins["C"], link)
    mode("2")
    subprocess.run([link, "--spawn", "lqs", "sh", "-c", "sleep 120"],
                   env=fast, stdin=subprocess.DEVNULL, capture_output=True)
    try:
        check("symlink: the master's argv[0] is the symlink",
              master_cmd("lqs").startswith(link + " "), master_cmd("lqs"))
        got = until("lqs", lambda x: x.get("questions") == 2)
        check("symlink: count 2", got.get("questions") == 2, got)
        os.unlink(link)
        os.symlink(bins["D"], link)
        shutil.rmtree(os.path.dirname(bins["C"]))
        mode("4")
        got = until("lqs", lambda x: x.get("questions") == 4)
        check("symlink retargeted, old keg deleted: count pass runs (4)",
              got.get("questions") == 4, got)
    finally:
        dch("-k", "lqs")

    # a --restart by an older master: the new image (D) comes up with
    # argv[0] naming the old keg (B, still there), which is deleted later.
    # DCH_RESUME marks the re-exec (a stale value: this one cold-starts).
    mode("2")
    p = subprocess.Popen([bins["B"], "--master-of", os.path.join(sockdir,
                          "lqp.sock"), "--", "sh", "-c", "sleep 120"],
                         executable=bins["D"],
                         env=dict(fast, DCH_RESUME=os.path.join(T, "x")),
                         stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                         stderr=subprocess.DEVNULL, start_new_session=True)
    try:
        got = until("lqp", lambda x: x.get("questions") == 2)
        shutil.rmtree(os.path.dirname(bins["B"]))
        mode("5")
        got = until("lqp", lambda x: x.get("questions") == 5)
        check("restart by an older master, old keg deleted after: count "
              "pass runs (5)", got.get("questions") == 5, got)
    finally:
        dch("-k", "lqp")
        try:
            p.wait(timeout=5)
        except subprocess.TimeoutExpired:
            p.kill()
            p.wait()

    # an image started with a dead argv[0], as a --restart by an older
    # master leaves it: it falls back to its own running path
    mode("2")
    dead = os.path.join(T, "keg", "gone", "dch")
    p = subprocess.Popen([dead, "--master-of", os.path.join(sockdir,
                          "lqd.sock"), "--", "sh", "-c", "sleep 120"],
                         executable=bins["D"], env=fast,
                         stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                         stderr=subprocess.DEVNULL, start_new_session=True)
    try:
        got = until("lqd", lambda x: x.get("questions") == 2)
        check("dead argv[0]: the count pass still runs (2)",
              got.get("questions") == 2, got)
    finally:
        dch("-k", "lqd")
        try:
            p.wait(timeout=5)
        except subprocess.TimeoutExpired:
            p.kill()
            p.wait()


def serial():
    """3 masters contend: their runs must never overlap."""
    log = os.path.join(T, "runs.log")
    sq = os.path.join(T, "sq.sh")
    with open(sq, "w") as f:
        f.write('#!/bin/sh\nperl -MTime::HiRes=time -e \'printf "start %%.4f %%s\\n", time, $ENV{DCH_SESSION}\' >> %s\n'
                'sleep 0.5\necho \'{"id":"Q","title":"t","status":"pending"}\'\n'
                'perl -MTime::HiRes=time -e \'printf "end %%.4f %%s\\n", time, $ENV{DCH_SESSION}\' >> %s\n'
                % (log, log))
    os.chmod(sq, 0o755)
    with open(CONFIG, "w") as f:
        f.write("questions_command = %s\n" % sq)
    # #785: all due at once (no jitter under the test tick), a run is 0.5 s
    # + a dch start. The tick must outlast the 3 runs with room: at 1500 ms
    # the lock was busy all the time, so two masters, each due again just
    # as the other's run ended, took it in turns and the third's busy
    # retry (0.5-1.5 s) never found it free (seen: 5.6 s locally, over
    # 15 s on CI). 4000 ms leaves CI room for runs twice as slow.
    fast = dict(ENV, DCH_QUESTIONS_TICK_MS="4000")
    names = ["sq1", "sq2", "sq3"]
    try:
        for n in names:
            dch("--spawn", n, "sh", "-c", "sleep 120", env=fast)
        t0 = time.time()
        end = t0 + 30
        hist = {n: [] for n in names}	# (secs, count) each time it changed
        while True:
            rows = [row(n) for n in names]
            for n, x in zip(names, rows):
                q = x.get("questions")
                if not hist[n] or hist[n][-1][1] != q:
                    hist[n].append((round(time.time() - t0, 2), q))
            if all(x.get("questions") == 1 for x in rows) or \
               time.time() > end:
                break
            time.sleep(0.2)
        try:
            order = [(round(float(w[1]) - t0, 2), w[0][0], w[2:])
                     for w in (l.split() for l in open(log)) if len(w) > 1]
        except OSError:
            order = []
        ok = all(x.get("questions") == 1 for x in rows)
        check("3 contending sessions each get their count", ok, rows)
        if not ok:
            print("       count history (s, questions): %s" % hist)
            print("       runs (s, start/end, session): %s" % order)
        time.sleep(1.5)
    finally:
        for n in names:
            dch("-k", n)
    time.sleep(1)		# a run still in flight finishes its end line
    ev = [l.split() for l in open(log).read().split("\n") if l]
    iv, cur, ok = [], None, True
    for k, t, *_ in ev:
        if k == "start":
            ok = ok and cur is None
            cur = float(t)
        else:
            ok = ok and cur is not None
            iv.append((cur, float(t)))
            cur = None
    check("questions runs never overlap (%d runs)" % len(iv),
          ok and len(iv) >= 3, ev[-12:])


def wait_bg(side, secs=20.0):
    """#856: until no background refresh holds <sock>.questions.refresh"""
    import fcntl
    end = time.time() + secs
    p = side[:-5] + ".refresh"
    while time.time() < end:
        try:
            with open(p, "a") as f:
                fcntl.flock(f, fcntl.LOCK_EX | fcntl.LOCK_NB)
                return True
        except BlockingIOError:
            time.sleep(0.05)
        except OSError:
            return True
    return False


def kept():
    """#789: a live session's last clean answer, <sock>.questions.json. A
    fresh one answers with no run; older, a failed or timed-out run answers
    it with "stale":true and its age, exit 0; no kept answer and a failure
    is source none + warn as before; no command stays apart (no warn)."""
    runs = os.path.join(T, "kruns")
    kq = os.path.join(T, "kq.py")
    with open(kq, "w") as f:
        f.write("#!%s\n" % sys.executable + r"""
import json, os, sys, time
open(%r, "a").write("p\n" if os.environ.get("DCH_LIST_PASS") else
                   "b\n" if os.environ.get("DCH_QS_REFRESH") else "r\n")
mode = open(%r).read().strip()
if mode == "fail":
    sys.exit(1)
if mode == "hang":
    time.sleep(8)
if mode == "slow2":		# #795: the pre-answer list, 2 s late
    time.sleep(2)
    mode = "2"
t = "k" * 110 if mode == "big" else ""	# #795: over the 4 MB keep cap
if mode == "big":
    mode = "40000"
for i in range(int(mode)):
    print(json.dumps({"id": "K%%d" %% i, "title": t or "k %%d" %% i,
                      "status": "pending"}))
""" % (runs, MODE))
    os.chmod(kq, 0o755)
    ans = os.path.join(T, "ka.sh")
    with open(ans, "w") as f:
        f.write("#!/bin/sh\ncat >/dev/null\nexit 0\n")
    os.chmod(ans, 0o755)

    def conf(on, answer=False):
        with open(CONFIG, "w") as f:
            if on:
                f.write("questions_command = %s\n" % kq)
            if answer:
                f.write("answer_command = %s\n" % ans)

    def nruns():
        try:
            # a read's runs; a pass ("p") would only refresh it
            return open(runs).read().split().count("r")
        except OSError:
            return 0

    def nbg():
        try:	# #856: background refreshes
            return open(runs).read().split().count("b")
        except OSError:
            return 0

    def read():
        r = dch("--xray", "lqk", "--questions", "--json")
        try:
            ls = [json.loads(l) for l in r.stdout.splitlines()]
        except ValueError:
            ls = [{}]
        return r.returncode, (ls or [{}])[0], ls[1:], r

    def age_by(sec):
        with open(side) as f:
            k, rest = f.read().split("\n", 1)
        w = k.split()
        w[2] = str(int(w[2]) - sec)
        if len(w) > 3:	# the run's start in us (#795) moves with it
            w[3] = str(int(w[3]) - sec * 1000000)
        with open(side, "w") as f:
            f.write("%s\n%s" % (" ".join(w), rest))

    def unlimit():	# #856: the last refresh start, long past
        with open(side[:-5] + ".refresh", "w") as f:
            f.write("1\n")

    slow = dict(ENV, DCH_QUESTIONS_TICK_MS="600000")
    mode("2")
    conf(True)
    dch("--spawn", "lqk", "sh", "-c", "sleep 120", env=slow)
    try:
        side = verfile("lqk")[:-4] + ".questions"
        side += ".json"
        rc, h, rows, r = read()
        check("kept: a clean read runs once and keeps its answer",
              rc == 0 and nruns() == 1 and len(rows) == 3 and
              "cached" not in h and os.path.exists(side), (rc, nruns(), r.stdout))
        st = os.stat(side)
        check("kept: a regular 0600 file of ours",
              st.st_uid == os.getuid() and st.st_mode & 0o777 == 0o600,
              oct(st.st_mode))
        mode("3")
        rc, h, rows, r = read()
        check("kept: fresh, the answer comes with no run (cached, age)",
              rc == 0 and nruns() == 1 and h.get("cached") is True and
              0 <= h.get("age", -1) < 5 and "stale" not in h and
              h.get("source") == "command" and len(rows) == 3 and
              rows[-1].get("count") == 2, (rc, nruns(), r.stdout))
        age_by(11)
        t0 = time.time()
        rc, h, rows, r = read()
        dt = time.time() - t0
        check("#856: 11 s old (budget 10 s): the kept answer at once, "
              "refreshing, no stale, no run in the read (%.2fs)" % dt,
              rc == 0 and nruns() == 1 and h.get("cached") is True and
              h.get("refreshing") is True and "stale" not in h and
              h.get("age", 0) >= 11 and len(rows) == 3 and dt < 1.0,
              (rc, nruns(), r.stdout))
        wait_bg(side)
        rc, h, rows, r = read()
        check("#856: one background refresh ran and kept 3 rows; the next "
              "read is cached, not refreshing",
              rc == 0 and nbg() == 1 and nruns() == 1 and
              h.get("cached") is True and "refreshing" not in h and
              len(rows) == 4, (rc, nbg(), nruns(), r.stdout))
        # #856: a failing refresh keeps the old answer; no start in 10 s.
        # #861: its outcome is recorded; the reads after it are stale with
        # its warn, refreshing only while one runs
        rf = side[:-5] + ".refresh"

        def rline():
            w = open(rf).read().rstrip("\n").split(" ", 2)
            return int(w[0]), int(w[1]) if len(w) > 1 else 0, \
                w[2] if len(w) > 2 else ""

        def start_at(us):	# the last start moved, its failure kept
            _, fl, wn = rline()
            with open(rf, "w") as f:
                f.write("%d %d %s\n" % (us, fl, wn) if fl else "%d 0\n" % us)

        def now_us():
            return int(time.time() * 1000000)

        age_by(200)
        mode("fail")
        unlimit()
        rc, h, rows, r = read()
        wait_bg(side)
        rc2, h2, rows2, r2 = read()
        st, fl, wn = rline()
        check("#861: a failed refresh: the read that started it is "
              "refreshing; the next, rate-limited, is stale with its warn "
              "and not refreshing",
              rc == 0 and h.get("refreshing") is True and "stale" not in h
              and nbg() == 2 and rc2 == 0 and h2.get("stale") is True and
              h2.get("warn") == "questions_command: exit 1" and
              "refreshing" not in h2 and h2.get("cached") is True and
              len(rows2) == 4 and nruns() == 1,
              (nbg(), nruns(), r.stdout, r2.stdout))
        check("#861: .questions.refresh: '<start us> <fail us> <warn>', "
              "a regular 0600 file",
              st > 10 ** 15 and fl == st and wn == "questions_command: "
              "exit 1" and os.stat(rf).st_mode & 0o777 == 0o600,
              open(rf).read())
        start_at(now_us() - 9500000)	# 9.5 s ago: none starts
        rc, h, rows, r = read()
        b9 = nbg()
        time.sleep(0.6)			# 10.1 s: one starts
        rc2, h2, rows2, r2 = read()
        check("#861: the rate limit in us: 9.5 s after a start none "
              "starts (stale), 10.1 s after one does (stale + refreshing)",
              b9 == 2 and h.get("stale") is True and "refreshing" not in h
              and h2.get("stale") is True and
              h2.get("refreshing") is True and
              h2.get("warn") == "questions_command: exit 1" and
              len(rows2) == 4, (b9, nbg(), r.stdout, r2.stdout))
        wait_bg(side)
        check("#861: still failing: stale, not refreshing",
              read()[1].get("stale") is True and nbg() == 3, nbg())
        mode("hang")
        start_at(1)
        read()
        wait_bg(side)
        rc, h, rows, r = read()
        check("#861: a timed-out refresh: stale with a 'stopped' warn",
              rc == 0 and h.get("stale") is True and
              "stopped" in h.get("warn", "") and "refreshing" not in h and
              nbg() == 4 and len(rows) == 4, (nbg(), r.stdout))
        mode("3")
        start_at(1)
        rc, h, rows, r = read()
        wait_bg(side)
        rc2, h2, rows2, r2 = read()
        check("#861: the command fixed: the read that starts the refresh is "
              "stale + refreshing; after it lands, cached, no stale",
              h.get("stale") is True and h.get("refreshing") is True and
              rc2 == 0 and h2.get("cached") is True and "stale" not in h2
              and "refreshing" not in h2 and "warn" not in h2 and
              len(rows2) == 4 and nbg() == 5 and rline()[1] == 0,
              (nbg(), r.stdout, r2.stdout, open(rf).read()))
        # #861: 1.269.0's line, a bare epoch in seconds, still parses
        age_by(200)
        with open(rf, "w") as f:
            f.write("%d\n" % int(time.time()))
        rc, h, rows, r = read()
        b5 = nbg()
        with open(rf, "w") as f:
            f.write("%d\n" % (int(time.time()) - 11))
        rc2, h2, rows2, r2 = read()
        wait_bg(side)
        check("#861: a 1.269.0 seconds-only .questions.refresh: now, none "
              "starts, stale (XI101: no lock held, not refreshing); 11 s ago, one does",
              b5 == 5 and "refreshing" not in h and
              h.get("stale") is True and h2.get("refreshing") is True and
              nbg() == 6, (b5, nbg(), r.stdout, r2.stdout))
        age_by(200)
        # #856: a read while one runs starts none (its flock, whatever
        # the rate limit says)
        mode("hang")
        unlimit()
        read()
        time.sleep(0.5)
        unlimit()
        rc, h, rows, r = read()
        check("#856: a read while a refresh is pending or running starts "
              "none and answers refreshing",
              rc == 0 and h.get("refreshing") is True and nbg() == 7 and
              len(rows) == 4, (nbg(), r.stdout))
        wait_bg(side)
        # #789 stale: only when no refresh can start (here the refresh's
        # state file is not a regular file): the read runs the command
        os.unlink(side[:-5] + ".refresh")
        os.symlink("/dev/null", side[:-5] + ".refresh")
        mode("fail")
        rc, h, rows, r = read()
        check("kept: stale + a failing run: the kept answer, stale, age, "
              "the warn, exit 0",
              rc == 0 and nruns() == 2 and h.get("stale") is True and
              h.get("cached") is True and h.get("age", 0) >= 200 and
              h.get("warn") == "questions_command: exit 1" and
              len(rows) == 4 and rows[0]["question"]["id"] == "K0",
              (rc, nruns(), r.stdout))
        mode("hang")
        t0 = time.time()
        rc, h, rows, r = read()
        check("kept: stale + a timed-out run: stale, exit 0 (%.1fs)"
              % (time.time() - t0),
              rc == 0 and h.get("stale") is True and
              "stopped" in h.get("warn", "") and len(rows) == 4,
              (rc, nruns(), r.stdout))
        mode("4")
        rc, h, rows, r = read()
        check("kept: stale + a clean run: the new answer, kept again",
              rc == 0 and "cached" not in h and len(rows) == 5 and
              read()[1].get("cached") is True, (rc, nruns(), r.stdout))
        os.unlink(side[:-5] + ".refresh")
        os.unlink(side)
        mode("fail")
        rc, h, rows, r = read()
        check("kept: none + a failing run: source none + warn, exit 0 "
              "(as before)",
              rc == 0 and h.get("source") == "none" and
              h.get("warn") == "questions_command: exit 1" and
              "stale" not in h and "cached" not in h and
              not os.path.exists(side), (rc, nruns(), r.stdout))
        mode("2")
        read()
        conf(False)
        n = nruns()
        rc, h, rows, r = read()
        check("kept: not configured: source none, no warn, no kept answer",
              rc == 0 and h.get("source") == "none" and "warn" not in h and
              "cached" not in h and nruns() == n, (rc, nruns(), r.stdout))
        conf(True, answer=True)
        dch("--spawn", "lqk2", "sh", "-c", "sleep 120", env=slow)
        side2 = verfile("lqk2")[:-4] + ".questions.json"
        read()
        b = dch("--xray", "lqk2", "--questions", "--json")
        check("kept: session B keeps its answer", b.returncode == 0 and
              os.path.exists(side2), b.stdout)
        a = subprocess.run([DCH, "--xray", "lqk", "--answer", "K0", "-",
                            "--json"], input="yes", capture_output=True,
                           text=True, env=ENV, timeout=30)
        check("kept: an answer drops the kept answer (the list follows)",
              a.returncode == 0 and not os.path.exists(side),
              (a.returncode, a.stdout, a.stderr))
        n = nruns()
        b = dch("--xray", "lqk2", "--questions", "--json")
        check("kept: an answer in A drops B's too: B's read runs, not "
              "cached", b.returncode == 0 and nruns() == n + 1 and
              '"cached"' not in b.stdout.split("\n")[0], (nruns(), n,
                                                          b.stdout))
        # #795: an answer while a run is in flight; that run keeps nothing
        mode("slow2")
        bg = subprocess.Popen([DCH, "--xray", "lqk", "--questions",
                               "--json"], stdout=subprocess.DEVNULL,
                              stderr=subprocess.DEVNULL, env=ENV,
                              stdin=subprocess.DEVNULL)
        time.sleep(0.8)
        mode("1")		# the ledger after the answer
        a = subprocess.run([DCH, "--xray", "lqk", "--answer", "K1", "-",
                            "--json"], input="yes", capture_output=True,
                           text=True, env=ENV, timeout=30)
        bg.wait(timeout=30)
        rc, h, rows, r = read()
        check("#795: an answer beats an in-flight run: the next read runs, "
              "1 question, not cached",
              a.returncode == 0 and rc == 0 and "cached" not in h and
              len(rows) == 2 and rows[0]["question"]["id"] == "K0",
              (a.returncode, rc, r.stdout))
        # #856: the same answer while a background refresh runs
        mode("slow2")
        with open(os.path.join(os.path.dirname(side), ".questions.dropped"),
                  "w") as f:
            f.write("1\n")	# the last answer long past, so aging keeps it
        age_by(11)
        unlimit()
        n = nbg()
        rc, h, rows, r = read()
        time.sleep(0.8)
        mode("1")
        a = subprocess.run([DCH, "--xray", "lqk", "--answer", "K1", "-",
                            "--json"], input="yes", capture_output=True,
                           text=True, env=ENV, timeout=30)
        wait_bg(side)
        n2 = nruns()
        rc, h2, rows2, r2 = read()
        check("#856: an answer during a background refresh: it keeps "
              "nothing, the next read runs (no question)",
              h.get("refreshing") is True and nbg() == n + 1 and
              a.returncode == 0 and "cached" not in h2 and
              nruns() == n2 + 1 and len(rows2) == 2,
              (h, nbg(), n, a.stdout, r2.stdout))
        mode("2")
        read()
        dm = os.path.join(os.path.dirname(side), ".questions.dropped")
        st = os.lstat(dm)
        check("#795: the drop marker, a regular 0600 file of ours",
              st.st_uid == os.getuid() and st.st_mode & 0o777 == 0o600 and
              (st.st_mode & 0o170000) == 0o100000, oct(st.st_mode))
        # #795: a clean answer too big to keep drops the older one
        check("#795: kept before the big run", os.path.exists(side))
        age_by(11)
        mode("big")
        rc, h, rows, r = read()
        check("#795: a clean run over the keep cap unlinks the kept answer",
              rc == 0 and len(rows) == 40001 and not os.path.exists(side),
              (rc, len(rows), r.stdout[:300]))
        mode("fail")
        rc, h, rows, r = read()
        check("#795: so a failure after it serves no older list",
              rc == 0 and h.get("source") == "none" and "stale" not in h,
              (rc, r.stdout[:300]))
    finally:
        dch("-k", "lqk")
        dch("-k", "lqk2")
    check("kept: gone with the session", not os.path.exists(side))


def fair():
    """#815: 5 masters on a tick shorter than their runs' total: the lock is
    always wanted, so without an order two masters could take it in turns.
    The runs go oldest-due first: every session runs again within a bound,
    and runs never overlap."""
    log = os.path.join(T, "fruns.log")
    sq = os.path.join(T, "fq.sh")
    with open(sq, "w") as f:
        f.write('#!/bin/sh\nperl -MTime::HiRes=time -e \'printf "start %%.4f %%s\\n", time, $ENV{DCH_SESSION}\' >> %s\n'
                'sleep 0.5\necho \'{"id":"Q","title":"t","status":"pending"}\'\n'
                'perl -MTime::HiRes=time -e \'printf "end %%.4f %%s\\n", time, $ENV{DCH_SESSION}\' >> %s\n'
                % (log, log))
    os.chmod(sq, 0o755)
    with open(CONFIG, "w") as f:
        f.write("questions_command = %s\n" % sq)
    fast = dict(ENV, DCH_QUESTIONS_TICK_MS="1500")
    names = ["fq%d" % i for i in range(1, 6)]
    secs = 30
    try:
        for n in names:
            dch("--spawn", n, "sh", "-c", "sleep 120", env=fast)
        t0 = time.time()
        time.sleep(secs)
    finally:
        for n in names:
            dch("-k", n)
    t1 = time.time()
    time.sleep(1)		# a run still in flight finishes its end line
    try:
        ev = [l.split() for l in open(log).read().split("\n") if l]
    except OSError:
        ev = []
    starts = {n: [t0] for n in names}
    cur, ok = None, True
    for w in ev:
        if w[0] == "start":
            ok = ok and cur is None
            cur = float(w[1])
            # only runs while all 5 are up: fq1 runs alone while the rest
            # spawn (5 runs, 2 of them fq1's, in that phase under ASan on
            # macOS CI, #914)
            if len(w) > 2 and w[2] in starts and t0 <= cur < t1:
                starts[w[2]].append(cur)
        else:
            ok = ok and cur is not None
            cur = None
    gap = {n: round(max(b - a for a, b in zip(v, v[1:] + [t1])), 1)
           for n, v in starts.items()}
    runs = {n: len(v) - 1 for n, v in starts.items()}
    # in turn, oldest-due first: their run counts differ by at most 1 (seen
    # 5-6 each, worst gap 6-7.4 s); with no order, 1 to 12 and 21 s
    check("#815: 5 sessions on a busy lock take turns: runs differ by <= 1, "
          "each runs again within 15 s (worst gaps %s, runs %s)"
          % (gap, runs),
          all(g <= 15 for g in gap.values()) and min(runs.values()) >= 2
          and max(runs.values()) - min(runs.values()) <= 1,
          [(round(float(w[1]) - t0, 2), w[0][0], w[2:]) for w in ev][-40:])
    check("#815: their runs never overlap (%d runs)" % sum(runs.values()),
          ok and ev, ev[-12:])


def head_retry():
    """#819: 10 masters, a 1500 ms tick, 0.4 s runs: the head waiter retries
    in 0.1-0.25 s, so the lock does not idle between queued runs. Measured
    as the median idle gap (next start - previous end, perl timestamps)
    between consecutive runs in 25 s, which machine load barely moves; a
    run count did (#835: 27 < 28 twice on macOS CI, 16 at load 90 here).
    1.244 (head retry 0.5-1.5 s) idled a median 0.72 s (QA 1.256.0); the fix 0.24-0.41 s;
    MEDIAN_IDLE_MAX 0.6 sits between the two (see the check text)."""
    log = os.path.join(T, "hruns.log")
    sq = os.path.join(T, "hq.sh")
    pl = ('perl -MTime::HiRes=time -e \'printf "%.3f", time\'')
    with open(sq, "w") as f:
        f.write('#!/bin/sh\ns=$(%s)\nsleep 0.4\ne=$(%s)\n'
                'echo "$s $e" >> %s\n'
                'echo \'{"id":"Q","title":"t","status":"pending"}\'\n'
                % (pl, pl, log))
    os.chmod(sq, 0o755)
    with open(CONFIG, "w") as f:
        f.write("questions_command = %s\n" % sq)
    fast = dict(ENV, DCH_QUESTIONS_TICK_MS="1500")
    names = ["hq%d" % i for i in range(1, 11)]
    secs = 25
    try:
        for n in names:
            dch("--spawn", n, "sh", "-c", "sleep 120", env=fast)
        time.sleep(secs)
    finally:
        for n in names:
            dch("-k", n)
    try:
        rs = sorted(tuple(float(x) for x in l.split())
                    for l in open(log).read().split("\n") if l)
    except (OSError, ValueError):
        rs = []
    gaps = sorted(rs[i + 1][0] - rs[i][1] for i in range(len(rs) - 1))
    med = gaps[len(gaps) // 2] if gaps else -1.0
    if os.environ.get("DCH_TEST_NO_BUDGET"):  # sanitizer build
        print("  skip #819 idle-gap budget (sanitizer build, median %.2f)"
              % med)
        return
    check("#819: 10 sessions on a busy lock keep it busy: median idle gap "
          "%.2f s <= %.2f s (%d gaps, %d runs)"
          % (med, MEDIAN_IDLE_MAX, len(gaps), len(rs)),
          len(rs) >= 8 and len(gaps) >= 8 and med <= MEDIAN_IDLE_MAX, gaps)


def unq():
    """#819: a master queued behind a busy lock, stopped normally, leaves no
    file of its own pid in .questions.q."""
    import fcntl
    with open(CONFIG, "w") as f:
        f.write("questions_command = %s\n" % os.path.join(T, "hq.sh"))
    fast = dict(ENV, DCH_QUESTIONS_TICK_MS="300")
    dch("--spawn", "uq", "sh", "-c", "sleep 120", env=fast)
    qd = os.path.join(os.path.dirname(verfile("uq")), ".questions.q")
    lk = open(os.path.join(os.path.dirname(verfile("uq")),
                           ".questions.lock"), "a+")
    fcntl.flock(lk, fcntl.LOCK_EX)
    try:
        end = time.time() + 15
        while time.time() < end and not (os.path.isdir(qd) and os.listdir(qd)):
            time.sleep(0.1)
        queued = os.path.isdir(qd) and os.listdir(qd)
        dch("-k", "uq")
        time.sleep(1)
        left = os.listdir(qd) if os.path.isdir(qd) else []
    finally:
        dch("-k", "uq")
        lk.close()
    check("#819: a queued master leaves its queue file (%s)" % queued,
          bool(queued), queued)
    check("#819: a stopped master unlinks its own .questions.q file",
          not left, left)


def main():
    mode("2")
    config(True)
    fast = dict(ENV, DCH_QUESTIONS_TICK_MS="300")
    r = dch("--spawn", "lq", "sh", "-c", "sleep 120", env=fast)
    check("session spawned", r.returncode == 0, r.stderr)
    try:
        got = until("lq", lambda x: x.get("questions") == 2)
        check("2 pending + 1 done -> \"questions\":2", got.get("questions")
              == 2, got)
        check("#789: the pass keeps its answer in <sock>.questions.json",
              os.path.exists(verfile("lq")[:-4] + ".questions.json"))
        mode("0")
        got = until("lq", lambda x: x.get("questions") == 0)
        check("0 pending -> \"questions\":0 after the next tick",
              got.get("questions") == 0, got)
        mode("1")
        until("lq", lambda x: x.get("questions") == 1)
        mode("fail")
        time.sleep(1.5)
        got = row("lq")
        check("a failing run keeps the last count (1)",
              got.get("questions") == 1, got)
        mode("slow")
        time.sleep(0.5)		# a slow run in flight now
        worst = 0.0
        for _ in range(5):
            t0 = time.time()
            got = row("lq")
            worst = max(worst, time.time() - t0)
            time.sleep(0.3)
        check("--ls-json stays fast while a slow command runs (%.2fs)"
              % worst, worst < 1.5 and "questions" in got, got)
        config(False)
        got = until("lq", lambda x: "questions" not in x)
        check("no questions_command -> no \"questions\" key",
              "questions" not in got and got.get("name") == "lq", got)

        # a --questions read writes the count at once (long tick)
        slow = dict(ENV, DCH_QUESTIONS_TICK_MS="600000")
        mode("2")
        config(True)
        r = dch("--spawn", "lq2", "sh", "-c", "sleep 120", env=slow)
        check("second session spawned", r.returncode == 0, r.stderr)
        got = row("lq2")
        check("before the first run: no key", got.get("name") == "lq2" and
              "questions" not in got, got)
        mode("3")
        q = dch("--xray", "lq2", "--questions", "--json")
        got = row("lq2")
        check("a --questions read updates \"questions\" at once (3)",
              q.returncode == 0 and got.get("questions") == 3,
              (q.returncode, q.stdout[-300:], got))
        mode("fail")
        dch("--xray", "lq2", "--questions", "--json")
        got = row("lq2")
        check("a failed --questions read keeps it",
              got.get("questions") == 3, got)
    finally:
        dch("-k", "lq")
        dch("-k", "lq2")
    kept()
    old_master()
    gone_exe()
    kept_exe()
    serial()
    fair()
    head_retry()
    unq()
    print("%s: %d failure(s)" % (os.path.basename(__file__), fails[0]))
    return 1 if fails[0] else 0


if __name__ == "__main__":
    try:
        rc = main()
    finally:
        shutil.rmtree(T, ignore_errors=True)
    sys.exit(rc)
