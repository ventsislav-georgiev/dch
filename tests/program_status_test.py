#!/usr/bin/env python3
"""Program status, OSC 7501 (#938): dch answers the query, keeps the report and
shows it in --ls-json as program_status.

  A  The program gets exactly one answer: detached, with a client that does
     not answer (the query split across two writes) and with one that would.
     The client never sees the query, but every byte around it, reports too;
     an attach replays no query, and the last report once (#939).
  B  The lines captured from Claude Code each give their fields.
  C  A bad, oversized or masked line changes nothing; msg is cut and cleaned;
     clear, RIS, a shell's prompt and the cap of 64 child records.
  D  A live --restart keeps the record; a program that ends takes working and
     blocked with it, and leaves done.

The program is a dummy that writes the bytes it is handed. On dch-lite (no
mirror) the field is null and nothing else runs.

Run:  python3 tests/program_status_test.py        (uses ./dch)
"""
import isolate  # noqa: F401  first (#930)
import base64, json, os, pty, select, shutil, socket, subprocess, sys
import tempfile, time

HERE = os.path.dirname(os.path.abspath(__file__))
DCH = os.path.abspath(os.environ.get("DCH", os.path.join(HERE, "..", "dch")))
ROOT = tempfile.mkdtemp(prefix="dchps", dir=os.environ.get("DCH_TEST_TMP", "/tmp"))
ENV = dict(os.environ, DCH_SOCKET_DIR=os.path.join(ROOT, "s"),
           XDG_STATE_HOME=os.path.join(ROOT, "state"),
           HOME=os.path.join(ROOT, "home"),
           DCH_CONFIG=os.path.join(ROOT, "config"), DCH_LOGIN_ENV="0",
           DCH_NO_REMOTE="1", TERM="xterm-256color")
for k in ("DCH_SESSION", "DCH_NO_VT", "MallocStackLogging",
          "MallocStackLoggingNoCompact"):
    ENV.pop(k, None)
# argv: a folder. Writes its files 0, 1, ... to the tty as they appear (a \0
# in one is a pause) and logs what the tty sends it.
PROG = '''import os, select, sys, time, tty
d, n = sys.argv[1], 0
fd = os.open("/dev/tty", os.O_RDWR)
tty.setraw(fd)
log = open(d + "/log", "ab", 0)
while True:
    if select.select([fd], [], [], 0.02)[0]:
        log.write(os.read(fd, 65536))
    p = "%s/%d" % (d, n)
    if os.path.exists(p):
        n += 1
        for part in open(p, "rb").read().split(b"\\0"):
            while part:
                part = part[os.write(fd, part):]
            time.sleep(0.2)
'''
ASK = b"\033]7501;?\033\\"
ANSWER = b"\033]7501;?"
BLOCKED = "7501;state=blocked:app=claude-code:kind="
KID = "7501;state=working:app=claude-code:id=aedcda993d197afbb:title=UmVwbHkgd2l0aCBoaQ=="
fails = []
sent = {}


def check(what, ok, *extra):
    print(("  ok   " if ok else "  FAIL ") + what, flush=True)
    if not ok:
        fails.append(what)
        for e in extra:
            print("       " + repr(e)[:400])


def run(*a):
    return subprocess.run([DCH] + list(a), env=ENV, capture_output=True,
                          text=True, stdin=subprocess.DEVNULL, timeout=60)


def until(fn, timeout=15.0):
    end = time.time() + timeout
    while time.time() < end:
        v = fn()
        if v:
            return v
        time.sleep(0.05)
    return fn()


def argv(n):
    d = os.path.join(ROOT, n)
    os.makedirs(d, exist_ok=True)
    return [sys.executable, os.path.join(ROOT, "prog.py"), d]


def log(n):
    try:
        with open(os.path.join(ROOT, n, "log"), "rb") as f:
            return f.read()
    except OSError:
        return b""


def send(n, data):
    p = os.path.join(ROOT, n, str(sent.setdefault(n, 0)))
    with open(p + ".t", "wb") as f:
        f.write(data)
    os.rename(p + ".t", p)
    sent[n] += 1


def osc(*bodies):
    return b"".join(b"\033]" + b.encode() + b"\033\\" for b in bodies)


def status(n):
    rows = {r["name"]: r for r in json.loads(run("--ls-json").stdout)}
    return rows[n].get("program_status", "absent")


def said(n, data):
    """The status once the master has read data: DECRQM's answer says so."""
    had = log(n).count(b"\033[?2026;")
    send(n, data + b"\033[?2026$p")
    until(lambda: log(n).count(b"\033[?2026;") > had)
    return status(n)


def short(st):
    return [st[k] for k in ("state", "kind", "app", "msg", "children")] \
        if isinstance(st, dict) else st


def attach(n):
    pid, fd = pty.fork()
    if pid == 0:
        os.execve(DCH, [DCH, "-E", "-a", n], ENV)
        os._exit(127)
    os.set_inheritable(fd, False)
    return pid, fd


def screen(fd, answers, want, timeout=15.0):
    """What the client shows until want is in it, then 0.7 s more."""
    got, end, done = b"", time.time() + timeout, False
    while time.time() < end:
        if select.select([fd], [], [], 0.05)[0]:
            b = os.read(fd, 65536)
            got += b
            if answers and ASK in b:
                os.write(fd, b"\033]7501;?:states=idle\033\\")
        if not done and want in got:
            done, end = True, time.time() + 0.7
    return got


def b64(s):
    return base64.b64encode(s.encode()).decode()


def main():
    os.makedirs(ENV["HOME"])
    with open(os.path.join(ROOT, "prog.py"), "w") as f:
        f.write(PROG)
    run("--spawn", "a", "--", *argv("a"))
    if run("--build").stdout.strip() != "full":
        send("a", osc("7501;state=done"))
        time.sleep(1)
        check("lite: program_status is null", status("a") is None, status("a"))
        return

    # A
    send("a", ASK)
    until(lambda: ANSWER in log("a"))
    time.sleep(0.5)
    check("A detached: one answer, naming the states", log("a").count(ANSWER)
          == 1 and b"blocked" in log("a"), log("a"))
    for who, answers, q in (("a client that does not answer, a split query",
                             False, ASK[:7] + b"\0" + ASK[7:]),
                            ("a client that answers", True, ASK)):
        for part in (0, 1):
            if not part:
                pid, fd = attach("a")
                got = screen(fd, answers, b"\033[?2026", 3.0)
                # the record of the first client's turn: once (#939)
                last = osc("7501;state=done") if answers else b""
                check("A %s: the attach replays no query" % who,
                      got.count(b"7501") == (1 if answers else 0) and
                      last in got, got)
                continue
            had = log("a").count(ANSWER)
            send("a", b"<one>" + q + b"<two>" + osc("7501;state=done") +
                 b"<end>")
            got = screen(fd, answers, b"<end>")
            check("A %s: one answer" % who, log("a").count(ANSWER) == had + 1,
                  log("a"))
            check("A %s: it sees no query, all else unchanged" % who,
                  b"<one>\033]7501;!\033\\<two>" + osc("7501;state=done") +
                  b"<end>" in got and ANSWER not in got, got)
            os.write(fd, b"\034d")
            until(lambda: os.waitpid(pid, os.WNOHANG)[0], 5)
            os.close(fd)
    env = dict(ENV, DCH_NO_VT="1")
    subprocess.run([DCH, "--spawn", "b", "--"] + argv("b"), env=env,
                   capture_output=True, timeout=60)
    pid, fd = attach("b")
    screen(fd, False, b"\033[?2026", 1.0)
    send("b", ASK + b"<end>")
    got = screen(fd, True, b"<end>")
    check("A no mirror: the client's terminal is asked, and answers",
          ASK in got and log("b").count(ANSWER) == 1, got, log("b"))
    os.close(fd)
    os.waitpid(pid, 0)
    s = socket.socket(socket.AF_UNIX)
    s.connect(os.path.join(ROOT, "s", "a.sock"))
    s.sendall(b"\x0f\0\0")
    got = s.recv(1)
    s.close()
    check("A an older dch's MSG_CMD gets no status frame", got == b"\x08", got)

    # B
    t0 = int(time.time())
    CC = "claude-code"
    for line, want in (
            ("7501;state=idle:app=claude-code", ["idle", None, CC, None, 0]),
            ("7501;state=working:app=claude-code",
             ["working", None, CC, None, 0]),
            (BLOCKED + "permission:msg=YXBwcm92ZSBCYXNoOiB0b3VjaCBtYWRlLnR4dC"
             "AmJiBzbGVlcCAz", ["blocked", "permission", CC,
                                "approve Bash: touch made.txt && sleep 3", 0]),
            (BLOCKED + "question:msg=YW5zd2VyOiBUZWEgb3IgY29mZmVlPyAoVGVhIMK3"
             "IENvZmZlZSk=", ["blocked", "question", CC,
                              "answer: Tea or coffee? (Tea \u00b7 Coffee)", 0]),
            ("7501;state=working:app=claude-code",
             ["working", None, CC, None, 0]),
            (KID, ["working", None, CC, None, 1]),
            ("7501;state=clear:id=aedcda993d197afbb",
             ["working", None, CC, None, 0]),
            ("7501;state=done:app=claude-code", ["done", None, CC, None, 0]),
            ("7501;state=clear", None)):
        st = said("a", osc(line))
        check("B " + line[:60], short(st) == want, st)
    st = said("a", osc("7501;state=working:progress=40"))
    check("B progress and since", isinstance(st, dict) and
          st["progress"] == 40 and t0 <= st["since"] <= time.time() + 1, st)
    time.sleep(1.1)
    again = said("a", osc("7501;state=working:progress=40"))
    check("B the same report again keeps since", isinstance(st, dict) and
          again == st, again, st)
    again = said("a", osc("7501;state=working:progress=41"))
    check("B so does progress alone (#939)", isinstance(st, dict) and
          again["since"] == st["since"] and again["progress"] == 41, again, st)
    again = said("a", osc("7501;state=done"))
    check("B a changed state moves it", isinstance(st, dict) and
          again["since"] > st["since"], again, st)

    # C
    base = said("a", osc(BLOCKED + "auth:msg=" + b64('say "hi"')))
    check("C a quote in msg", short(base) == ["blocked", "auth", CC,
                                              'say "hi"', 0], base)
    for what, body in (("an unknown state", "state=busy"),
                       ("no state", "app=x"),
                       ("bad base64", "state=done:msg=A"),
                       ("a control character", "state=done:msg=" + b64("a\nb")),
                       ("oversized", "state=done:msg=" + "QUJD" * 1100),
                       ("a masked query", "!"),
                       ("a bad id", "state=done:id=a//b")):
        st = said("a", osc("7501;" + body))
        check("C %s changes nothing" % what, isinstance(st, dict) and
              st == base, st)
    st = said("a", osc("7501;state=done:msg=" + b64(
        "\u202ea\u200b\u2066\ufeff\U000e0041" + "x" * 198 + "\u00e9")))
    check("C msg: hidden characters out, cut at 200 bytes on a character",
          isinstance(st, dict) and st["msg"] == "a" + "x" * 198, st)
    ids = ("7501;state=working", "7501;state=working:id=a",
           "7501;state=working:id=a/b", "7501;state=working:id=ab",
           "7501;state=done:id=c")
    st = said("a", osc(*ids))
    check("C three of four children work", short(st)[-1:] == [3], st)
    st = said("a", osc("7501;state=clear:id=a"))
    check("C clear of an id takes what is beneath it, no more",
          short(st)[-1:] == [1], st)
    many = ["7501;state=working:id=k%d" % i for i in range(70)]
    st = said("a", osc(*many))
    check("C 64 children at most", short(st)[-1:] == [64], st)
    st = said("a", osc("7501;state=clear:id=k5", "7501;state=clear:id=k69"))
    check("C the oldest went", short(st)[-1:] == [63], st)
    check("C RIS clears all", said("a", b"\033c") is None)
    st = said("a", osc(ids[0], ids[1], "133;A"))
    check("C a shell's prompt ends working", st is None, st)
    st = said("a", osc("7501;state=done", "133;A"))
    check("C ... and its children, not done", short(st) ==
          ["done", None, None, None, 0], st)

    # D
    kept = said("a", osc(BLOCKED + "question:msg=" + b64("why \u00b7")
                         + ":progress=7", KID, "7501;state=done:id=x"))
    r = run("--restart", "a")
    st = status("a")
    check("D --restart keeps the record", r.returncode == 0 and
          isinstance(st, dict) and st["children"] == 1 and st["progress"] == 7
          and st == kept, st, kept, r.stderr)
    st = said("a", osc("7501;state=clear:id=aedcda993d197afbb"))
    check("D ... and the children's ids", short(st)[-1:] == [0], st)
    for last, want in (("working", None), ("blocked", None), ("done", "done")):
        send("a", osc("7501;state=" + last, KID))
        until(lambda: (short(status("a")) or [0])[0] == last, 5)
        shutil.rmtree(os.path.join(ROOT, "a"))
        sent.pop("a")
        old = json.loads(run("--cmd", "a").stdout)["pid"]
        run("--respawn", "a", "--", *argv("a"))
        os.kill(old, 9)
        until(lambda: json.loads(run("--cmd", "a").stdout)["pid"]
              not in (0, old))
        st = status("a")
        check("D a program that ended leaves %s" % (want or "no " + last),
              short(st) == (want and [want, None, None, None, 0]), st)


try:
    main()
finally:
    for name in "ab":
        run("-k", name)
    shutil.rmtree(ROOT, ignore_errors=True)
print("PASS" if not fails else "FAILED: %d" % len(fails))
sys.exit(1 if fails else 0)
