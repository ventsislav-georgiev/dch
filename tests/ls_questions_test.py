#!/usr/bin/env python3
"""--ls-json "questions" (#755): the session master runs questions_command
(as `dch --xray <n> --questions --json` does) on a slow tick and caches the
pending rows' count in <sock>.questions; --ls-json reads it, never spawns.

Covered: 2 pending + 1 done -> "questions":2; 0 pending -> 0 after the next
tick; a failing run keeps the last count; --ls-json stays fast while a slow
command runs; no questions_command -> no key; a --questions read updates the
count at once (a session with a long tick, before its first run: no key);
3 sessions with short ticks run their questions_command one at a time
(machine-wide lock), each still getting its count.
DCH_QUESTIONS_TICK_MS (test-only) shortens the tick. Temp HOME, DCH_CONFIG,
runtime dir.

Run:  python3 tests/ls_questions_test.py        (uses ./dch; run.sh isolates)
"""
import json, os, shutil, subprocess, sys, tempfile, time

HERE = os.path.dirname(os.path.abspath(__file__))
DCH = os.path.abspath(os.environ.get("DCH", os.path.join(HERE, "..", "dch")))
fails = [0]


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
                    if x == "lqo.sock.questions":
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


def serial():
    """3 masters contend: their runs must never overlap."""
    log = os.path.join(T, "runs.log")
    sq = os.path.join(T, "sq.sh")
    with open(sq, "w") as f:
        f.write('#!/bin/sh\nperl -MTime::HiRes=time -e \'printf "start %%.4f\\n", time\' >> %s\n'
                'sleep 0.5\necho \'{"id":"Q","title":"t","status":"pending"}\'\n'
                'perl -MTime::HiRes=time -e \'printf "end %%.4f\\n", time\' >> %s\n'
                % (log, log))
    os.chmod(sq, 0o755)
    with open(CONFIG, "w") as f:
        f.write("questions_command = %s\n" % sq)
    fast = dict(ENV, DCH_QUESTIONS_TICK_MS="1500")  # all due at once; a run is 0.5 s
    names = ["sq1", "sq2", "sq3"]
    try:
        for n in names:
            dch("--spawn", n, "sh", "-c", "sleep 120", env=fast)
        end = time.time() + 15
        while time.time() < end:
            rows = [row(n) for n in names]
            if all(x.get("questions") == 1 for x in rows):
                break
            time.sleep(0.2)
        check("3 contending sessions each get their count",
              all(x.get("questions") == 1 for x in rows), rows)
        time.sleep(1.5)
    finally:
        for n in names:
            dch("-k", n)
    time.sleep(1)		# a run still in flight finishes its end line
    ev = [l.split() for l in open(log).read().split("\n") if l]
    iv, cur, ok = [], None, True
    for k, t in ev:
        if k == "start":
            ok = ok and cur is None
            cur = float(t)
        else:
            ok = ok and cur is not None
            iv.append((cur, float(t)))
            cur = None
    check("questions runs never overlap (%d runs)" % len(iv),
          ok and len(iv) >= 3, ev[-12:])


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
    old_master()
    gone_exe()
    serial()
    print("%s: %d failure(s)" % (os.path.basename(__file__), fails[0]))
    return 1 if fails[0] else 0


if __name__ == "__main__":
    try:
        rc = main()
    finally:
        shutil.rmtree(T, ignore_errors=True)
    sys.exit(rc)
