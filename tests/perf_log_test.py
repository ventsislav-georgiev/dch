#!/usr/bin/env python3
"""The slow-operation log (#894): masters and clients append a record for a
hot-path op over the threshold (20 ms; DCH_PERF_MS=0 here logs every one) to
<sock>.perf, a 256-slot ring, or the machine-wide <sock dir>/.<op>.perf;
`dch --perf-log [--json]` reads every ring, newest first.

Checks: --ls-json logs "ls_json" (no session), "ls_row" and the master's
"cmd"; --xray one-shot, --say, an attach ("attach", and "replay" when the
build has the mirror) and an X-ray follow's start land in the session's
ring; the JSON keys and order; the ring stops at 256 records; over a high
threshold nothing is written; the ring is 0600 and -k removes it.
Self-isolating (own XDG_RUNTIME_DIR); never a real Claude.

Run:  python3 tests/perf_log_test.py          (uses ./dch)
"""
import isolate  # noqa: F401  first (#930)
import os, sys, json, time, signal, shutil, tempfile, threading, subprocess

HERE = os.path.dirname(os.path.abspath(__file__))
DCH = os.environ.get("DCH", os.path.join(HERE, "..", "dch"))

TMP = tempfile.mkdtemp(dir=os.environ.get("DCH_TEST_TMP", "/tmp"), prefix="dchpl")
ENV = dict(os.environ, XDG_RUNTIME_DIR=TMP, XDG_STATE_HOME=TMP + "/state",
           HOME=TMP + "/home", DCH_CONFIG=TMP + "/config",
           DCH_LOGIN_ENV="0", DCH_NO_REMOTE="1", DCH_PERF_MS="0")
for k in ("DCH_SOCKET_DIR", "DCH_SESSION"):
    ENV.pop(k, None)
SOCKDIR = os.path.join(TMP, "dch-%d" % os.getuid())
fails = []


def dch(*args, env=None):
    return subprocess.run([DCH] + list(args), env=env or ENV,
                          capture_output=True, text=True, timeout=30)


def expect(cond, what):
    print(("ok   " if cond else "FAIL: ") + what)
    if not cond:
        fails.append(what)
    return cond


def log():
    r = dch("--perf-log", "--json")
    return json.loads(r.stdout) if r.returncode == 0 else None


def ops(rows, session):
    return [o["op"] for o in rows if o["session"] == session]


def wait_op(op, session, deadline):
    while time.time() < deadline:
        rows = log() or []
        if op in ops(rows, session):
            return True
        time.sleep(0.05)
    return False


def drain(fd):
    try:
        while os.read(fd, 65536):
            pass
    except OSError:
        pass


def main():
    os.makedirs(TMP + "/home", exist_ok=True)
    r = dch("--spawn", "p1", "--size", "80x24", "--", "sh", "-c",
            "echo ready; exec sleep 600")
    if not expect(r.returncode == 0, "spawn p1 (%s)" % r.stderr.strip()):
        return
    full = "lite" not in dch("--build").stdout

    dch("--ls-json")
    rows = log()
    expect(rows is not None and isinstance(rows, list), "--perf-log --json is an array")
    rows = rows or []
    expect(all(set(o) == {"session", "ts", "op", "ms", "bytes"} for o in rows),
           "each row has exactly session, ts, op, ms, bytes")
    expect("ls_json" in ops(rows, None), "--ls-json logs ls_json, session null")
    expect("ls_row" in ops(rows, "p1"), "--ls-json logs ls_row for p1")
    expect("cmd" in ops(rows, "p1"), "the master logs its cmd round trip")

    dch("--xray", "nosuch", "--json")     # no session: the machine's .xray.perf
    dch("--xray", "p1", "--json")
    dch("--say", "p1", "--", "hello")
    rows = log() or []
    expect("xray" in ops(rows, "p1"), "--xray one-shot logs xray into p1")
    expect("say" in ops(rows, "p1"), "--say logs say into p1")
    expect(rows and rows[0]["op"] == "say",
           "newest first: the --say is the first row")
    expect(all(a["ts"] >= b["ts"] for a, b in zip(rows, rows[1:])),
           "ts never rises down the list")
    expect(all(isinstance(o["ms"], (int, float)) and o["ms"] >= 0 and
               isinstance(o["bytes"], int) for o in rows), "ms and bytes are numbers")

    # an attach: the master's handshake (and its replay with the mirror)
    pid, fd = os.forkpty()
    if pid == 0:
        os.execve(DCH, [DCH, "-a", "p1"], ENV)
        os._exit(127)
    threading.Thread(target=drain, args=(fd,), daemon=True).start()
    expect(wait_op("attach", "p1", time.time() + 5), "an attach logs attach")
    if full:
        expect(wait_op("replay", "p1", time.time() + 5),
               "an attach's replay logs replay (mirror build)")
    os.kill(pid, signal.SIGKILL)
    os.waitpid(pid, 0)

    # an X-ray follow's start: logged at its first snapshot
    p = subprocess.Popen([DCH, "--xray", "p1", "--json", "--follow"], env=ENV,
                         stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
    expect(wait_op("xray_follow", "p1", time.time() + 5),
           "an X-ray follow logs xray_follow at its first snapshot")
    p.kill()
    p.wait()

    text = dch("--perf-log")
    expect(text.returncode == 0 and " say " in text.stdout and " p1\n" in text.stdout,
           "plain --perf-log prints op and session per line")

    # the ring: --ls-json adds ls_row + cmd to p1's, so 140 calls wrap it;
    # 260 wrap the machine's .ls_json.perf too
    for _ in range(260):
        dch("--ls-json")
    rows = log() or []
    expect(ops(rows, None).count("ls_json") == 256,
           "the machine's ls_json ring holds the last 256 (%d)"
           % ops(rows, None).count("ls_json"))
    expect("xray" in ops(rows, None),
           "an earlier machine-wide xray survives the ls_json flood")
    expect(os.path.exists(os.path.join(SOCKDIR, ".ls_json.perf")) and
           os.path.exists(os.path.join(SOCKDIR, ".xray.perf")),
           "one machine-wide ring per op: .ls_json.perf, .xray.perf")
    expect(len(ops(rows, "p1")) == 256, "p1's ring holds the last 256 (%d)"
           % len(ops(rows, "p1")))
    expect(ops(rows, "p1")[-1] in ("ls_row", "cmd"),
           "the oldest kept are --ls-json's: the earlier ones were overwritten")
    nm = len(ops(rows, None))

    # over the threshold only: a 100 s one never logs
    dch("--ls-json", env=dict(ENV, DCH_PERF_MS="100000"))
    expect(len(ops(log() or [], None)) == nm, "under the threshold nothing is written")

    ring = os.path.join(SOCKDIR, "p1.sock.perf")
    expect(os.path.exists(ring) and os.stat(ring).st_mode & 0o777 == 0o600,
           "the ring is mode 0600")
    expect(os.path.getsize(ring) <= 16 + 256 * 48, "the ring never grows past 256 slots")
    dch("-k", "p1")
    expect(not os.path.exists(ring), "-k removes <sock>.perf")
    expect(os.path.exists(os.path.join(SOCKDIR, ".ls_json.perf")),
           "the machine-wide rings stay")


try:
    main()
finally:
    dch("-k", "p1")
    shutil.rmtree(TMP, ignore_errors=True)
if fails:
    print("%d FAIL" % len(fails))
    sys.exit(1)
print("PASS")
