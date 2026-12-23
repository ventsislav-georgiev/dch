#!/usr/bin/env python3
"""The program's own report (OSC 7501) as the session's state (#939).

  1  The order: --report done, a relaunch that never drew, a blocker on the
     screen, a relaunch drawing, --report, then the program ("program").
  2  Each reported state's word and state_reason, the same in --status,
     --ls-json and --wait --state.
  3  A blocker on the screen without a question of its own takes the msg.
  4  A stale record is not used: its reporter was killed, suspended or
     replaced. Child records alone say nothing. Killed in a shell that goes on
     to its next program, too (#940), but not when it starts a child itself.
  5  since moves with state, kind and msg, not with progress or app.
  6  A block has only its --report.
  7  An attach hands the terminal the record; leaving the terminal (detach,
     switch, suspend, a signal) clears it, only if it was handed one.

The programs are fakes that write the bytes they are handed. Nothing runs on
dch-lite: it has no mirror, so no record.

Run:  python3 tests/program_state_test.py        (uses ./dch)
"""
import isolate  # noqa: F401  first (#930)
import base64, json, os, pty, select, shutil, signal, socket, subprocess, sys
import tempfile, threading, time

HERE = os.path.dirname(os.path.abspath(__file__))
DCH = os.path.abspath(os.environ.get("DCH", os.path.join(HERE, "..", "dch")))
ROOT = tempfile.mkdtemp(prefix="dchpt", dir=os.environ.get("DCH_TEST_TMP", "/tmp"))
ENV = dict(os.environ, DCH_SOCKET_DIR=os.path.join(ROOT, "s"),
           XDG_STATE_HOME=os.path.join(ROOT, "state"),
           HOME=os.path.join(ROOT, "home"),
           DCH_CONFIG=os.path.join(ROOT, "config"), DCH_LOGIN_ENV="0",
           DCH_NO_REMOTE="1", TERM="xterm-256color", PS1="$ ", ENV="")
for k in ("DCH_SESSION", "DCH_NO_VT", "MallocStackLogging",
          "MallocStackLoggingNoCompact"):
    ENV.pop(k, None)
# argv: a folder. Writes its pid, then its files 0, 1, ... to the tty as they
# appear (one that starts "child" starts a sleep first), and logs what the tty
# sends it.
PROG = '''import os, select, subprocess, sys, tty
d, n = sys.argv[1], 0
fd = os.open("/dev/tty", os.O_RDWR)
tty.setraw(fd)
log = open(d + "/log", "ab", 0)
open(d + "/pid", "w").write(str(os.getpid()))
while True:
    if select.select([fd], [], [], 0.02)[0]:
        log.write(os.read(fd, 65536))
    p = "%s/%d" % (d, n)
    if os.path.exists(p):
        n += 1
        b = open(p, "rb").read()
        if b.startswith(b"child"):
            b = b[5:]
            c = subprocess.Popen(["sleep", "600"], stdin=subprocess.DEVNULL)
            open(d + "/child", "w").write(str(c.pid))
        os.write(fd, b)
'''
PAYLOAD = (8, 10, 12, 16, 17, 19, 26)	# the frames whose length is a payload's, not a status
SHOWN, CLEAR = b"\033]7501;state=", b"\033]7501;state=clear\033\\"
MENU = b"\033[H\033[2JDo you want to proceed?\r\n"
fails = []
sent = {}
names = []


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


def argv(d):
    d = os.path.join(ROOT, d)
    os.makedirs(d, exist_ok=True)
    return [sys.executable, os.path.join(ROOT, "prog.py"), d]


def read(*p):
    try:
        with open(os.path.join(ROOT, *p), "rb") as f:
            return f.read()
    except OSError:
        return b""


def spawn(n, *a):
    names.append(n)
    r = run("--spawn", n, *a)
    check("%s: spawned" % n, r.returncode == 0, r.stderr)


def osc(*bodies):
    return b"".join(b"\033]7501;" + b.encode() + b"\033\\" for b in bodies)


def msg(s):
    return ":msg=" + base64.b64encode(s.encode()).decode()


def said(d, data, seen=False):
    """Writes data; back once the master has read it: DECRQM's answer (none
    while a client that does not answer is attached: seen)."""
    had = read(d, "log").count(b"\033[?2026;")
    p = os.path.join(ROOT, d, str(sent.setdefault(d, 0)))
    with open(p + ".t", "wb") as f:
        f.write(data + (b"" if seen else b"\033[?2026$p"))
    os.rename(p + ".t", p)
    sent[d] += 1
    if not seen and not until(
            lambda: read(d, "log").count(b"\033[?2026;") > had):
        check("%s: the program wrote" % d, False, data)


def row(n):
    return {r["name"]: r for r in json.loads(run("--ls-json").stdout)}[n]


def told(n):
    r = row(n)
    return r["state"], r["state_source"], r["state_reason"]


def expect(what, n, *want):
    got, st = told(n), run("--status", n).stdout.strip()
    check("%s: %s/%s/%s" % ((what,) + want), got == want and st == want[0],
          got, st)


def older(new, old, fields):
    """A socket old in front of new's master that cuts its MSG_CMD_STATUS
    frames to the fields an older master sent."""
    at = os.path.join(ENV["DCH_SOCKET_DIR"], "%s.sock")
    srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    srv.bind(at % old)
    srv.listen(8)

    def serve(c):
        m, b = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM), b""
        with c, m:
            m.connect(at % new)
            while True:
                for s in select.select([c, m], [], [])[0]:
                    got = s.recv(65536)
                    if not got:
                        return
                    if s is c:
                        m.sendall(got)
                        continue
                    b += got
                    while len(b) >= 3:
                        n = 3 + (b[1] | b[2] << 8 if b[0] in PAYLOAD else 0)
                        if len(b) < n:
                            break
                        f, b = b[:n], b[n:]
                        if f[0] == 26:
                            p = b"".join(x + b"\0" for x in
                                         f[3:].split(b"\0")[:fields])
                            f = bytes((26, len(p) & 255, len(p) >> 8)) + p
                        c.sendall(f)

    def quiet(c):
        try:
            serve(c)
        except OSError:
            pass

    def loop():
        while True:
            threading.Thread(target=quiet, args=(srv.accept()[0],),
                             daemon=True).start()
    threading.Thread(target=loop, daemon=True).start()


def attach(n, *a):
    pid, fd = pty.fork()
    if pid == 0:
        os.execve(DCH, [DCH] + list(a) + ["-a", n], ENV)
        os._exit(127)
    os.set_inheritable(fd, False)
    return pid, fd


def shown(fd, want, timeout=8.0):
    """What the client writes until want is in it (or timeout), 0.4 s more."""
    got, end, done = b"", time.time() + timeout, False
    while time.time() < end:
        if select.select([fd], [], [], 0.05)[0]:
            try:
                b = os.read(fd, 65536)
            except OSError:
                break
            if not b:
                break
            got += b
        if not done and want in got:
            done, end = True, time.time() + 0.4
    return got


def gone(pid, fd):
    try:
        os.kill(pid, signal.SIGKILL)
    except OSError:
        pass
    os.waitpid(pid, 0)
    os.close(fd)


def main():
    os.makedirs(ENV["HOME"])
    with open(os.path.join(ROOT, "prog.py"), "w") as f:
        f.write(PROG)
    if run("--build").stdout.strip() != "full":
        print("  skip: no mirror on a lite build")
        return
    spawn("a", "--", *argv("a"))
    said("a", b"hello\r\n")
    check("no record: not from the program",
          told("a")[1] == "output", told("a"))

    # 2
    for body, *want in (
            ("state=working:app=claude-code", "working", None),
            ("state=working:progress=40" + msg("Reading"), "working", None),
            ("state=blocked:kind=permission" + msg("approve Bash: ls"),
             "blocked", "approve Bash: ls"),
            ("state=blocked:kind=question", "blocked", "question"),
            ("state=blocked", "blocked", None),
            ("state=error" + msg("no network"), "blocked", "no network"),
            ("state=error", "blocked", "error"),
            ("state=done", "idle", None),
            ("state=idle:app=claude-code", "idle", None)):
        said("a", osc(body))
        expect("2 " + body[:44], "a", want[0], "program", want[1])
        r = run("--wait", "a", "--state", want[0], "--timeout", "300")
        check("2 ... and --wait --state %s" % want[0], r.returncode == 0 and
              r.stdout.strip() == want[0], r)
    r = run("--wait", "a", "--state", "done", "--timeout", "300")
    check("2 a program's done is not --wait's", r.returncode == 2, r)

    # 1
    ask = osc("state=blocked:kind=permission" + msg("approve Bash: ls"))
    said("a", ask)
    run("--report", "a", "working")
    expect("1 --report before the program", "a", "working", "report", None)
    said("a", MENU)
    expect("1 a blocker on the screen before --report", "a", "blocked",
           "screen", "approve Bash: ls")
    run("--report", "a", "done")
    expect("1 --report done before all", "a", "done", "report", None)
    run("--report", "a", "clear")
    older("a", "a8", 8)
    check("3 a 1.299.0 master's msg too", told("a8") ==
          ("blocked", "screen", "approve Bash: ls"), told("a8"))
    said("a", osc("state=working"))
    expect("1 a blocker on the screen before a stale working", "a",
           "blocked", "screen", None)
    rl = os.path.join(ROOT, "s", "a.sock.relaunch")
    with open(rl, "w") as f:
        f.write("never_drew it drew nothing")
    expect("1 a relaunch that never drew before both", "a", "blocked",
           "restart", "it drew nothing")
    said("a", b"\033[H\033[2J" + osc("state=idle"))
    with open(rl, "w") as f:
        f.write("relaunching\n%d claude" % (time.time() * 1000))
    expect("1 a relaunch drawing before the program", "a", "working",
           "restart", None)
    os.unlink(rl)

    # 3
    said("a", MENU + osc("state=blocked:kind=question"))
    expect("3 a record without a msg gives no reason", "a", "blocked",
           "screen", None)
    said("a", b"\033[H\033[2J Trust this folder?\r\n\r\n \xe2\x9d\xaf No, exit"
         b"\r\n   Yes, I trust this folder\r\n\r\n Enter to confirm \xc2\xb7 "
         b"Esc to cancel\r\n" + ask)
    r = row("a")
    check("3 a screen with its own question keeps it", r["state_source"] ==
          "screen" and r.get("prompt") == "trust" and r["state_reason"] and
          "approve" not in r["state_reason"], r)
    said("a", b"\033[H\033[2J")

    # 5
    said("a", osc("state=blocked:kind=question" + msg("one")))
    t = [row("a")["program_status"]["since"]]
    for what, body, moves in (
            ("progress", "state=blocked:kind=question:progress=3" +
             msg("one"), False),
            ("app", "state=blocked:kind=question:app=x" + msg("one"), False),
            ("msg", "state=blocked:kind=question" + msg("two"), True),
            ("kind", "state=blocked:kind=auth" + msg("two"), True),
            ("state", "state=error:kind=auth" + msg("two"), True)):
        time.sleep(1.1)
        said("a", osc(body))
        t.append(row("a")["program_status"]["since"])
        check("5 %s %s since" % (what, "moves" if moves else "keeps"),
              (t[-1] > t[-2]) == moves, t)

    # 4: child records
    said("a", osc("state=clear", "state=blocked:id=k1", "state=working:id=k2"))
    check("4 child records alone: not the program's word",
          told("a")[1] == "output", told("a"))
    said("a", osc("state=done"))
    expect("4 children that work, a root that is done", "a", "idle",
           "program", None)

    # 4: under a shell with job control, and in one group with a shell. "\n":
    # a killed program leaves the tty raw, and dash has no line editor
    spawn("j", "--", "/bin/sh", "-i")
    spawn("g", "--", "/bin/sh", "-c", '"$@"; read x; echo $x; read x', "sh",
          *argv("g0"))
    for n, d, how in (("j", "j0", "killed"), ("j", "j1", "suspended"),
                      ("g", "g0", "killed")):
        if n == "j":
            run("--send", n, " ".join(argv(d)) + "\n")
        until(lambda: read(d, "pid"))
        said(d, osc("state=blocked" + msg("why")))
        expect("4 %s: in front" % d, n, "blocked", "program", "why")
        said(d, osc("state=working"))
        pid = int(read(d, "pid"))
        os.kill(pid, signal.SIGKILL if how == "killed" else signal.SIGSTOP)
        until(lambda: told(n)[1] != "program", 5)
        check("4 %s: %s while it works: not used" % (d, how),
              told(n)[1] == "output", told(n), row(n)["program_status"])
        check("4 ... --status neither", until(
            lambda: run("--status", n).stdout.strip() == "idle", 9))
    # idle is stale too when another program is in front
    run("--send", "j", " ".join(argv("j2")) + "\n")
    until(lambda: read("j2", "pid"))
    said("j2", osc("state=idle"))
    expect("4 j2: in front", "j", "idle", "program", None)
    os.kill(int(read("j2", "pid")), signal.SIGKILL)
    until(lambda: told("j")[1] != "program", 5)
    run("--send", "j", " ".join(argv("j3")) + "\n")
    until(lambda: read("j3", "pid"))
    said("j3", b"compiling\r\n")
    check("4 the next program does not get the last one's idle",
          told("j")[:2] == ("working", "output"), told("j"))

    # 4: sh -c 'agent; next' (#940). The agent starts a child after its
    # report: still there. Killed: next is not the one that reported
    for n, body, want, nxt in (
            ("k0", "state=working", ("working", "program", None), b""),
            ("k1", "state=blocked" + msg("why"),
             ("blocked", "program", "why"), b""),
            ("k2", "state=idle", ("idle", "program", None), b"building\r\n"),
            ("k3", "state=done", ("idle", "program", None), b"building\r\n")):
        a = argv(n)
        spawn(n, "--", "/bin/sh", "-c", '"$1" "$2" "$3"; "$1" "$2" "$4"',
              "sh", *a, argv(n + "n")[2])
        until(lambda: read(n, "pid"))
        said(n, osc(body))
        said(n, b"child")
        expect("4 %s: it started a child after its report" % n, n, *want)
        if n == "k0":
            r = run("--restart", n)
            check("4 k0: --restart", r.returncode == 0, r.stderr)
            expect("4 k0: a new master", n, *want)
            older(n, "o8", 8)
            older(n, "o7", 7)
            expect("4 a 1.299.0 master, no time of the report", "o8", *want)
            check("4 a 1.298.0 master: not used", told("o7")[1] == "output" and
                  row("o7")["program_status"], row("o7"))
        os.kill(int(read(n, "pid")), signal.SIGKILL)
        until(lambda: read(n + "n", "pid"))
        said(n + "n", nxt)
        got = told(n)
        check("4 %s: killed, the next program does not get it" % n,
              got[1] == "output" and (not nxt or got[0] == "working"), got)
        if not nxt:
            check("4 ... --status neither", until(
                lambda: run("--status", n).stdout.strip() == "idle", 9))

    # 6
    spawn("b", "--block", "note", "--", *argv("b"))
    said("b", osc("state=blocked" + msg("why")))
    expect("6 a block", "b", "idle", "report", None)

    # 7
    said("a", b"<none>" + osc("state=clear"))
    said("a", b"\033c")
    pid, fd = attach("a", "-E")
    got = shown(fd, b"\033[H", 5)
    os.kill(pid, signal.SIGUSR1)
    got += shown(fd, b"\033[?1049l", 5)
    check("7 no record: nothing on attach, nothing on detach",
          b"\033[?1049l" in got and b"7501" not in got, got)
    gone(pid, fd)
    full = "state=blocked:app=claude-code:kind=question:progress=7"
    for text in ("a", "ab", "why \u00b7 not?"):
        said("a", osc(full + msg(text)))
        pid, fd = attach("a", "-E")
        want = osc(full + msg(text))
        got = shown(fd, want)
        check("7 the attach gets the record, once (%d bytes of msg)" %
              len(text.encode()), got.count(want) == 1 and
              got.count(b"7501") == 1, got)
        if len(text) < 3:
            gone(pid, fd)
    os.kill(pid, signal.SIGUSR1)
    got = shown(fd, CLEAR, 5)
    check("7 dch -d's signal: cleared", got.count(CLEAR) == 1, got)
    gone(pid, fd)
    for what, keys, sig in (("the detach key", b"\034", 0),
                            ("a session switch", b"\034\034", 0),
                            ("SIGTERM", b"", signal.SIGTERM)):
        pid, fd = attach("a")
        got = shown(fd, SHOWN)
        check("7 %s: attached" % what, SHOWN in got and CLEAR not in got, got)
        if sig:
            os.kill(pid, sig)
        else:
            os.write(fd, keys)
        got = shown(fd, CLEAR, 5)
        check("7 %s: cleared" % what, CLEAR in got, got)
        gone(pid, fd)
    pid, fd = attach("a")
    shown(fd, SHOWN)
    os.write(fd, b"\032")		# the fork's own session: not resumed by a shell
    got = shown(fd, CLEAR, 5)
    os.kill(pid, signal.SIGCONT)
    got += shown(fd, b"state=blocked", 5)
    check("7 a suspend clears it, the resume gives it again",
          CLEAR in got and SHOWN + b"blocked" in got.split(CLEAR)[-1], got)
    gone(pid, fd)
    said("a", osc("state=clear"))
    pid, fd = attach("a", "-E")
    shown(fd, b"\033[H", 2)
    said("a", b"\033]7501;?\033\\", True)
    got = shown(fd, b"7501;!", 5)
    os.kill(pid, signal.SIGUSR1)
    got += shown(fd, b"\033[?1049l", 5)
    check("7 the program's query is no report: nothing to clear",
          b"7501;!" in got and CLEAR not in got, got)
    gone(pid, fd)
    pid, fd = attach("a", "-E")
    shown(fd, b"\033[H", 2)
    said("a", osc("state=working"), True)
    got = shown(fd, SHOWN, 5)
    os.kill(pid, signal.SIGUSR1)
    got = shown(fd, CLEAR, 5)
    check("7 a report that came while attached is cleared too",
          CLEAR in got, got)
    gone(pid, fd)

    pid, fd = attach("j", "-E")
    got = shown(fd, b"compiling")
    check("7 a stale record is not handed over", b"7501" not in got and
          b"compiling" in got and row("j")["program_status"], got)
    gone(pid, fd)

    # --restart
    said("a", ask)
    r = run("--restart", "a")
    check("--restart", r.returncode == 0, r.stderr)
    expect("the new master still has it in front", "a", "blocked", "program",
           "approve Bash: ls")


try:
    main()
finally:
    for name in names:
        run("-k", name)
    for p in (("j1", "pid"), ("k0", "child"), ("k1", "child"),
              ("k2", "child"), ("k3", "child")):
        if read(*p):
            try:
                os.kill(int(read(*p)), signal.SIGKILL)
            except OSError:
                pass
    shutil.rmtree(ROOT, ignore_errors=True)
print("PASS" if not fails else "FAILED: %d" % len(fails))
sys.exit(1 if fails else 0)
