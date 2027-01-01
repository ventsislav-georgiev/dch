#!/usr/bin/env python3
"""`dch --interrupt <n> --json` (#981): one Escape to a working Claude, which
no prompt can get: the master reads its own screen and types in one step.

A fake Claude (FAKE below) paints what it is told, over a control socket, and
keeps every byte it reads. Covered: working, each busy sign; idle; a frozen
screen; each prompt, question, plan, trust dialog, menu and tip, the spinner
still drawn; a prompt drawn at the moment of the request, 300 rounds at random
delays; a frame in pieces and a synchronized one; output without a pause;
input that waits; Ctrl-Z, a shell, a Codex, a held session; no mirror, no
detection; an old master, a silent one; a requester that gave up; a waiter on
the same session; twice; a live upgrade; usage; host:name and --host over a
loopback dch serve, forged requests, an older host.

Run:  python3 tests/interrupt_test.py     (uses ./dch; run.sh isolates)
      INT_ONLY=race_rows,...              only these groups of rows
"""
import isolate  # noqa: F401  first (#930)
import json, os, random, shutil, signal, socket, struct, subprocess, sys
import tempfile, threading, time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from remote_client_test import Fake, OWNER, WHOIS  # noqa: E402
from serve_lib import fake_ts  # noqa: E402
from tell_test import forged  # noqa: E402

DCH = os.path.abspath(os.environ.get("DCH", os.path.join(HERE, "..", "dch")))
USAGE = "dch: usage: dch --interrupt <session> --json\n"
MSG_ACK, MSG_INTERRUPT = 11, 27
ROUNDS = int(os.environ.get("INT_ROUNDS", "300"))
# The master's last look at the pty and its write are two system calls: a prompt
# drawn between them gets the Escape, which declines it. A busy Mac can stop the
# master right there, so a few rounds may, each this soon after the prompt.
GAP_MS = 10.0
GAP_SHARE = 0.03
LATE_MAX = 1        # ... or, on a slow Mac, stop it there for longer
# prompt, not_working, and what a prompt drawn slowly may read as: no_screen
# (half of it stands, no composer), busy (no pause within the look's 100 ms)
WHYS = (11, 12, 2, 4)
fails = [0]

# argv: the control socket's path. Each datagram is a JSON command, its answer
# one datagram back. "paint": strings written one by one, "gap" ms apart;
# "round": wait "delay" ms, then write "prompt", then see what comes for
# "watch" ms; "flood": spinner frames without a pause for "ms"; "deaf": read
# no input (or again); "take": the bytes read so far, as hex.
FAKE = r'''import array, fcntl, json, os, select, signal, socket, subprocess
import sys, termios, threading, time, tty
pid = os.getpid()
start = subprocess.run(["/bin/ps", "-o", "lstart=", "-p", str(pid)],
                       capture_output=True, text=True,
                       env={"LC_ALL": "C", "TZ": "UTC"}).stdout.strip()
d = os.path.join(os.environ["HOME"], ".claude", "sessions")
rec = {"pid": pid, "sessionId": "00000000-0000-4000-8000-%012d" % pid,
       "cwd": os.getcwd(), "startedAt": int(time.time() * 1000),
       "procStart": start, "version": "2.1.355", "kind": "interactive",
       "entrypoint": "cli", "status": "busy"}
with open("%s/%d.tmp" % (d, pid), "w") as f:
    json.dump(rec, f)
os.rename("%s/%d.tmp" % (d, pid), "%s/%d.json" % (d, pid))
tty.setraw(0)
raw = termios.tcgetattr(0)
signal.signal(signal.SIGCONT,
              lambda *a: termios.tcsetattr(0, termios.TCSANOW, raw))
s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
s.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 1 << 18)  # macOS: 2 KB
s.bind(sys.argv[1])
got, deaf = b"", False


def put(t):
    b = t.encode()
    while b:
        b = b[os.write(1, b):]


def waits():
    n = array.array("i", [0])
    fcntl.ioctl(0, termios.FIONREAD, n)
    return n[0]


while True:
    r = select.select([s] if deaf else [0, s], [], [])[0]
    if 0 in r:
        b = os.read(0, 4096)
        if not b:
            break
        got += b
    if s not in r:
        continue
    b, peer = s.recvfrom(65536)
    c, a = json.loads(b), {}
    for i, t in enumerate(c.get("paint", [])):
        if i:
            time.sleep(c.get("gap", 0) / 1000)
        put(t)
    if "deaf" in c:
        deaf = c["deaf"]
    if "round" in c:
        q = c["round"]
        s.sendto(b"{}", peer)       # the request goes now
        end = time.perf_counter() + q["delay"] / 1000
        while time.perf_counter() < end:
            pass
        put(q["prompt"])
        t0, before = time.perf_counter(), waits()
        a["before"], a["late"] = before, []
        while time.perf_counter() < t0 + q["watch"] / 1000:
            n = waits()
            if n > before:
                a["late"].append((time.perf_counter() - t0) * 1000)
                before = n
    if "flood" in c:
        s.sendto(b"{}", peer)
        end = time.time() + c["flood"] / 1000
        k = 0
        while time.time() < end:
            k += 1
            put("\033[1;1H%d" % k)
    if "take" in c:
        while not deaf and waits():
            got += os.read(0, 4096)
        a["got"], got = got.hex(), b""
    s.sendto(json.dumps(a).encode(), peer)
'''


def check(msg, cond, detail=""):
    print("  %s %s" % ("ok  " if cond else "FAIL", msg), flush=True)
    if not cond:
        fails[0] += 1
        if detail != "":
            print("       " + str(detail)[:900])


T = os.path.realpath(tempfile.mkdtemp(prefix="int",
                                      dir=os.environ.get("DCH_TEST_TMP")))
SD = tempfile.mkdtemp(prefix="xi", dir="/tmp")  # sun_path's 104 bytes
BASE = {k: v for k, v in os.environ.items()
        if not k.startswith(("DCH_", "CLAUDE", "Malloc"))}
for keep in ("DCH_LOGIN_ENV", "DCHTEST_OWNER"):
    if keep in os.environ:
        BASE[keep] = os.environ[keep]


def side(name, **kw):
    d = os.path.join(T, name)
    os.makedirs(os.path.join(d, "home", ".claude", "sessions"), mode=0o700)
    return dict(BASE, XDG_RUNTIME_DIR=d, XDG_STATE_HOME=d + "/st",
                HOME=d + "/home", DCH_LOGIN_ENV="0", DCH_CONFIG=d + "/config",
                SHELL="/bin/sh", DCH_NO_REMOTE="1", DCH_NO_GITHUB="1", **kw)


RULE = "\u2500" * 60
SPIN = "\u273b Working\u2026 (3s \u00b7 esc to interrupt)"
MODE = "  \u23f5\u23f5 auto mode on"
COMP = [RULE, "\u276f Try \"fix the tests\"", RULE]


def scr(rows):
    return "\033[H\033[2J" + "\r\n".join(rows)


def work(spin=SPIN, mode=MODE + " \u00b7 esc to interrupt", above=()):
    return scr(["\u23fa Building.", "", spin, *above] + COMP + [mode])


def shot(name):
    with open(os.path.join(HERE, "screens", name), encoding="utf-8") as f:
        return f.read().rstrip("\n").split("\n")


def asks(what):
    return [RULE, " Trust this %s?" % what, "", " /tmp/proj", "",
            " Files here can run code without asking. Learn more", "",
            " \u276f No, exit", "   Yes, I trust this " + what, "",
            " enter to confirm \u00b7 esc to cancel"]


BASH = [RULE, " Bash command", "", "   rm -rf build", "",
        " Do you want to proceed?", " \u276f 1. Yes", "   2. No", "",
        " Esc to cancel \u00b7 Tab to amend"]
TIP = [RULE, "  Teach auto mode about your environment?",
       "  Auto mode works better when it knows your environment. Takes about "
       "a minute.", "  \u276f 1. Yes", "    2. Not now",
       "    3. Don't show again", "  enter to confirm \u00b7 esc to cancel"]
TOP = ["\u23fa Building.", "", SPIN, ""]     # still there above a prompt
PROMPTS = [
    ("a permission prompt", scr(TOP + BASH), "prompt"),
    ("a question", scr(TOP + [
        RULE, " \u2610 Proceed", "", "Which one?", "", "\u276f 1. This",
        "  2. That", "", "Enter to select \u00b7 Esc to cancel"]), "prompt"),
    ("a plan's approval", scr(TOP + shot("plan-caret-2.txt")[-16:]),
     "prompt"),
    ("the trust dialog", scr(TOP + asks("folder")), "prompt"),
    ("a tip over the composer", work(above=TIP), "prompt"),
    ("a menu below the composer", scr(TOP + COMP + [
        "  /model   Pick a model", "  arrow keys to navigate"]), "prompt"),
    ("the transcript view", scr(TOP + COMP + [
        "  Showing detailed transcript \u00b7 ctrl+o to toggle"]), "prompt"),
    ("a dialog no rule knows, in the composer's place", scr(TOP + [
        RULE, " A new kind of prompt", "", " \u276f 1. Yes", "   2. No", "",
        " Pick one"]), "no_screen"),
]


class Host:
    """one host's sessions; a session's program by its control socket"""

    def __init__(self, name):
        self.env = env = side(name)
        self.d, self.names = env["XDG_RUNTIME_DIR"], []
        b = self.d + "/bin"
        os.makedirs(b)
        self.claude = b + "/claude"
        with open(self.claude, "w") as f:
            f.write("#!%s\n" % sys.executable + FAKE)
        os.chmod(self.claude, 0o755)
        env["PATH"] = b + os.pathsep + env["PATH"]
        self.socks = "%s/dch-%d" % (self.d, os.getuid())
        self.c = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
        self.c.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 1 << 18)
        self.c.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1 << 18)
        self.c.bind("%s/%s.me" % (SD, name))
        self.c.settimeout(20)

    def run(self, *av, **kw):
        return subprocess.run([DCH, *av], env=dict(self.env, **kw),
                              cwd=self.d, capture_output=True, text=True,
                              timeout=60)

    def spawn(self, n, *av, size="100x40", **kw):
        self.names.append(n)
        return self.run("--spawn", n, "--size", size, *av, **kw)

    def claude_up(self, n, shell=False, **kw):
        """a Claude n on its working screen; in a shell when asked"""
        p = "%s/%s" % (SD, n)
        if shell:
            self.spawn(n, "/bin/sh", **kw)
            self.run("--run", n, "%s %s" % (self.claude, p))
        else:
            self.spawn(n, self.claude, p, **kw)
        end = time.time() + 20
        while time.time() < end and not os.path.exists(p):
            time.sleep(0.05)
        self.paint(n, work())
        return n

    def do(self, n, **c):
        self.c.sendto(json.dumps(c).encode(), "%s/%s" % (SD, n))
        return json.loads(self.c.recv(1 << 18))

    def paint(self, n, *parts, **c):
        """paint, and wait until the master has it all"""
        self.do(n, paint=list(parts), **c)
        self.run("--read", n)

    def got(self, n, wait=0.15):
        time.sleep(wait)
        return bytes.fromhex(self.do(n, take=1)["got"])

    def hit(self, n, *pre, **kw):
        """(exit, the line, stderr)"""
        r = self.run(*pre, "--interrupt", n, "--json", **kw)
        out = r.stdout
        if out.count("\n") == 1 and out.startswith("{"):
            out = json.loads(out)
        return r.returncode, out, r.stderr

    def pid(self, n):
        for r in json.loads(self.run("--ls-json").stdout or "[]"):
            if r["name"] == n:
                return r.get("pid")

    def stop(self):
        for n in self.names:
            self.run("-k", n)
        self.c.close()


def yes(n):
    return 0, {"session": n, "ok": True}, ""


def no(n, why):
    return 3, {"session": n, "ok": False, "why": why}, ""


def refused(h, n, why, what):
    r, b = h.hit(n), h.got(n)
    check("%s: %s, nothing sent" % (what, why), r == no(n, why) and b == b"",
          (r, b))


def screen_rows(h):
    n = h.claude_up("w")
    r, b = h.hit(n), h.got(n)
    check("working: ok, exit 0, one Escape byte and nothing else",
          r == yes(n) and b == b"\x1b", (r, b))
    for what, s in (
            ("the spinner row alone", work("\u2736 Pondering\u2026 (1m 2s "
                                           "\u00b7 thinking)", MODE)),
            ("the mode row alone", work("")),
            ("background agents", work("  Waiting for 2 background agents to "
                                       "finish", MODE)),
            ("a draft in the composer", scr(TOP + [
                RULE, "\u276f half a thought", RULE, MODE])),
            ("a quoted prompt above the composer", work(above=[
                "  Do you want to proceed?"]))):
        h.paint(n, s)
        r, b = h.hit(n), h.got(n)
        check("working, %s: one Escape" % what, r == yes(n) and b == b"\x1b",
              (r, b))
    h.paint(n, work("", MODE))
    refused(h, n, "not_working", "idle")
    for what, s, why in PROMPTS:
        h.paint(n, s)
        refused(h, n, why, what + ", the spinner still drawn")
        h.paint(n, work())
        r, b = h.hit(n), h.got(n)
        check("...gone, and working again: one Escape",
              r == yes(n) and b == b"\x1b", (r, b))
    for rows in (8, 10, 12):    # the tip's own top rule is off the first two
        low = h.claude_up("low%d" % rows, size="80x%d" % rows)
        end = COMP + [MODE + " \u00b7 esc to interrupt"]
        h.paint(low, scr((TOP + TIP + end)[-rows:]))
        refused(h, low, "prompt", "a tip on a screen of %d rows" % rows)
        h.paint(low, scr((["  " + x for x in TIP[1:]] + [""] + end)[
            -rows:]))
        r, b = h.hit(low), h.got(low)
        check("a quoted tip on %d rows, working: one Escape" % rows,
              r == yes(low) and b == b"\x1b", (r, b))
    act = "%s/%s.sock.act" % (h.socks, n)
    os.utime(act, (time.time() - 60,) * 2)
    refused(h, n, "not_working", "a working screen with no output for 60 s")
    os.utime(act)       # the master writes it at intervals only
    h.paint(n, work())
    r = h.hit(n)
    h.paint(n, work("", MODE))          # what Claude makes of it
    r2, b = h.hit(n), h.got(n)
    check("twice in a row: the second is not_working, one Escape in all",
          r == yes(n) and r2 == no(n, "not_working") and b == b"\x1b",
          (r, r2, b))


def ask(path):
    """a raw request: its connection"""
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(20)
    s.connect(path)
    s.sendall(struct.pack("<BH", MSG_INTERRUPT, 0))
    return s


def answer(s):
    b = b""
    while len(b) < 3:
        k = s.recv(3 - len(b))
        if not k:
            return None
        b += k
    s.close()
    return struct.unpack("<BH", b)


def race_rows(h):
    """the row that matters: a prompt drawn as the request comes"""
    n = h.claude_up("race")
    path = "%s/%s.sock" % (h.socks, n)
    ok = none = bad = 0
    late, gap = [], []
    # the look takes some 10 ms: prompts before, in and after it. Two frames:
    # one write, and one in a synchronized update as Claude Code draws it
    full = [scr(TOP + BASH), "\033[?2026h" + scr(TOP + BASH) + "\033[?2026l"]
    random.seed(981)
    for i in range(ROUNDS):
        h.do(n, paint=[work()])
        h.do(n, take=1)
        time.sleep(0.02)
        h.do(n, round={"delay": random.uniform(0, 25), "watch": 60,
                       "prompt": full[i % 2]})
        s = ask(path)
        q = json.loads(h.c.recv(65536))
        st = answer(s)
        b = bytes.fromhex(h.do(n, take=1)["got"])
        if st == (MSG_ACK, 0) and b == b"\x1b":
            ok += 1
        elif st and st[0] == MSG_ACK and st[1] in WHYS and b == b"":
            none += 1
        else:
            bad += 1
            print("       round %d: %r %r %r" % (i, st, b, q))
        if st == (MSG_ACK, 0) and not q["before"] and not q["late"]:
            late.append(60)     # sent, but after the watch
        for ms in q["late"]:
            (late if ms > GAP_MS else gap).append(round(ms, 3))
    print("       %d rounds: %d sent, %d not; after the prompt's last byte: "
          "%d in %s ms %r, %d later %r" % (ROUNDS, ok, none, len(gap), GAP_MS,
                                           gap, len(late), late))
    check("a prompt drawn as the request comes, %d rounds: an Escape or a "
          "why each time" % ROUNDS, not bad and ok + none == ROUNDS, bad)
    check("...both happened", min(ok, none) >= ROUNDS / 15, (ok, none))
    check("...at most one later than %d ms after the prompt was written" %
          GAP_MS, len(late) <= LATE_MAX, late)
    check("...and at most 3 in 100 rounds within them, the last look's own gap",
          len(gap) <= ROUNDS * GAP_SHARE, gap)


def frame_rows(h):
    n = h.claude_up("fr")
    for what, parts, gap in (
            ("a prompt in pieces 3 ms apart",
             [work() + "\033[4;1H\033[J"] +
             ["\r\n" + x for x in BASH], 3),
            ("a synchronized frame, its prompt 30 ms behind the clear",
             ["\033[?2026h" + work(), "\033[4;1H\033[J" + "\r\n".join(BASH) +
              "\033[?2026l"], 30)):
        # never an Escape. Half a prompt that stands for over 5 ms has no
        # composer: no_screen. A slow Mac holds a frame past the 100 ms: again
        good = {(MSG_ACK, 11)} | ({(MSG_ACK, 2)} if gap == 3 else set())
        seen = []
        while not good & set(seen) and len(seen) < 8:
            h.paint(n, work())
            h.c.sendto(json.dumps({"paint": parts, "gap": gap}).encode(),
                       "%s/%s" % (SD, n))
            time.sleep(0.01)
            s = ask("%s/%s.sock" % (h.socks, n))
            seen.append(answer(s))
            h.c.recv(65536)
            b = h.got(n)
            if b or not seen[-1] or seen[-1][1] not in WHYS:
                break
        check("%s: prompt, nothing sent" % what, b == b"" and
              seen[-1] in good, (seen, b))
    h.paint(n, "\033[?2026h" + work())
    refused(h, n, "busy", "a synchronized frame that never ends")
    h.paint(n, "\033[?2026l" + work())
    h.do(n, flood=1500)
    r = h.hit(n)
    h.c.recv(65536)
    b = h.got(n)
    check("output without a pause: busy, nothing sent",
          r == no(n, "busy") and b == b"", (r, b))
    h.paint(n, work())
    r, b = h.hit(n), h.got(n)
    check("...and after it: one Escape", r == yes(n) and b == b"\x1b", (r, b))


def input_rows(h):
    n = h.claude_up("in")
    h.do(n, deaf=True)
    h.run("--keys", n, "x")
    r = h.hit(n)
    h.do(n, deaf=False)
    b = h.got(n)
    check("a key the program has not read: busy, nothing behind it",
          r == no(n, "busy") and b == b"x", (r, b))
    h.do(n, deaf=True)
    r, r2 = h.hit(n), h.hit(n)
    h.do(n, deaf=False)
    b = h.got(n)
    check("twice at a program that reads nothing: ok, then busy, one Escape",
          r == yes(n) and r2 == no(n, "busy") and b == b"\x1b", (r, r2, b))
    h.do(n, deaf=True)
    p = subprocess.run([DCH, "--send", n, "y" * 9000], env=h.env,
                       capture_output=True, timeout=30)
    r = h.hit(n)
    h.do(n, deaf=False)
    b = h.got(n, 0.5)
    check("more input than the terminal holds: busy, no Escape in it",
          p.returncode == 0 and r == no(n, "busy") and b.count(b"y") == 9000
          and b"\x1b" not in b, (p, r, len(b)))
    r, b = h.hit(n), h.got(n)
    check("...and once it is read: one Escape", r == yes(n) and
          b == b"\x1b", (r, b))


def agent_rows(h):
    n = h.claude_up("sh", shell=True)
    r, b = h.hit(n), h.got(n)
    check("a Claude started from a shell: one Escape", r == yes(n) and
          b == b"\x1b", (r, b))
    pid = next((json.load(open(os.path.join(d, f)))["pid"]
                for d, _, fs in os.walk(h.env["HOME"] + "/.claude/sessions")
                for f in fs if f.endswith(".json") and subprocess.run(
                    ["ps", "-o", "args=", "-p", f[:-5]], capture_output=True,
                    text=True).stdout.rstrip().endswith("/sh")), None)
    os.kill(pid, signal.SIGSTOP)        # as Ctrl-Z: the shell is in front
    end = time.time() + 10
    r = h.hit(n)
    while r == yes(n) and time.time() < end:    # not yet at the prompt
        time.sleep(0.1)
        r = h.hit(n)
    h.run("--run", n, "printf '\\033[H\\033[2J'; cat %s/scr; read x" % h.d)
    time.sleep(0.5)
    r = h.hit(n)
    check("suspended, its working screen still there: not_foreground, "
          "nothing sent", r == no(n, "not_foreground"), r)
    os.kill(pid, signal.SIGCONT)
    h.spawn("plain", "/bin/sh", "-c", "cat %s/scr; exec cat" % h.d)
    time.sleep(0.5)
    r = h.hit("plain")
    check("a shell with a working screen: no_agent", r == no("plain",
                                                             "no_agent"), r)
    r = subprocess.run(["cc", "-o", h.d + "/bin/codex", HERE +
                        "/fake_codex.c"], capture_output=True, timeout=60)
    check("the fake codex builds", r.returncode == 0, r.stderr)
    cx = h.d + "/cx"
    os.makedirs(cx)
    with open(cx + "/mode", "w") as f:
        f.write("busy")
    h.spawn("cx", h.d + "/bin/codex", FAKE_CODEX_DIR=cx, FAKE_CODEX_TUI=HERE +
            "/fake_codex_tui.py", FAKE_CODEX_LOG=cx + "/log")
    h.run("--wait", "cx", "--match", "Working")
    k0 = open(cx + "/keys.log").read() if os.path.exists(cx + "/keys.log") else ""
    r = h.hit("cx")
    time.sleep(0.3)
    check("a Codex: not_claude, nothing sent", r == no("cx", "not_claude") and
          (open(cx + "/keys.log").read() if os.path.exists(cx + "/keys.log")
           else "") == k0, (r, k0))
    n = h.claude_up("held")
    h.run("--respawn", n)               # holds when the program ends
    os.kill(h.do(n, take=1) and next(
        json.load(open(os.path.join(d, f)))["pid"]
        for d, _, fs in os.walk(h.env["HOME"] + "/.claude/sessions")
        for f in fs if f.endswith(".json") and subprocess.run(
            ["ps", "-o", "args=", "-p", f[:-5]], capture_output=True,
            text=True).stdout.rstrip().endswith("/held")), signal.SIGKILL)
    time.sleep(0.5)
    r = h.hit(n)
    check("held with no program: no_agent", r == no(n, "no_agent"), r)
    r = h.hit("nobody")
    check("no such session: no_session", r == no("nobody", "no_session"), r)


def master_rows(h):
    for n, kw in (("novt", {"DCH_NO_VT": "1"}),
                  ("nodet", {"DCH_NO_DETECT": "1"})):
        h.claude_up(n, **kw)
        refused(h, n, "no_screen", "a session with %s" % next(iter(kw)))
    srv = {}
    for n in ("old", "mute"):
        srv[n] = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        srv[n].bind("%s/%s.sock" % (h.socks, n))
        srv[n].listen(8)

    def old():
        while True:
            try:
                c, _ = srv["old"].accept()
            except OSError:
                return
            with c:
                if c.recv(4096):        # as master.c for a type it lacks
                    c.sendall(struct.pack("<BH", MSG_ACK, 5))
    threading.Thread(target=old, daemon=True).start()
    r = h.hit("old")
    check("a master older than the message: old_master", r == no(
        "old", "old_master"), r)
    r = h.hit("mute")
    check("a master that never answers: failed", r == no("mute", "failed"), r)
    for n in srv:
        srv[n].close()
        os.unlink("%s/%s.sock" % (h.socks, n))
    n = h.claude_up("up")
    m = int(subprocess.run(["pgrep", "-f", "--", "--master-of %s/%s.sock" % (
        h.socks, n)], capture_output=True, text=True).stdout.split()[0])
    os.kill(m, signal.SIGSTOP)
    r = h.hit(n)
    os.kill(m, signal.SIGCONT)
    b = h.got(n, 0.5)
    check("a master stopped past the client's 2 s: failed, and no Escape once "
          "it goes on", r == no(n, "failed") and b == b"", (r, b))
    # text that only the look itself reads, nothing after it: a request that
    # forgets the waiters leaves about one in three of these asleep
    lost, bad = 0, []
    for i in range(10):
        m = "Marker%dx" % i
        h.paint(n, work())
        w = subprocess.Popen([DCH, "--wait", n, "--match", m], env=h.env,
                             stdout=subprocess.PIPE, text=True)
        time.sleep(0.25)
        h.c.sendto(json.dumps({"paint": ["\033[1;1H.", "\033[1;1H" + m],
                               "gap": 2 + i}).encode(), "%s/%s" % (SD, n))
        r = answer(ask("%s/%s.sock" % (h.socks, n)))
        if r not in ((MSG_ACK, 0), (MSG_ACK, 4)):   # busy on a slow Mac
            bad.append(r)
        h.c.recv(65536)
        try:
            w.communicate(timeout=5)
        except subprocess.TimeoutExpired:
            lost += 1
            w.kill()
            w.communicate()
    check("a --wait on the session is told of text the look read, 10 times",
          not lost and not bad, (lost, bad))
    h.got(n)
    r = h.run("--restart", n, "--include-agents")
    r2 = h.run("--restart", n)
    h.paint(n, work())
    r3, b = h.hit(n), h.got(n)
    check("a live upgrade of the master: one Escape after it",
          0 in (r.returncode, r2.returncode) and r3 == yes(n) and
          b == b"\x1b", (r3, b, r2, r))


def usage_rows(h):
    n = h.claude_up("us")
    for what, av in (("no --json", [n]), ("no name", ["--json"]),
                     ("two names", [n, n, "--json"]),
                     ("--json twice", [n, "--json", "--json"]),
                     ("another flag", [n, "--force", "--json"]),
                     ("a bad name", ["-x", "--json"])):
        r = h.run("--interrupt", *av)
        check("%s: exit 2, the usage" % what, r.returncode == 2 and
              not r.stdout and r.stderr.startswith("dch: ") and
              r.stderr.endswith(USAGE), r)
    r = h.hit(n, DCH_SESSION="peer")
    check("from inside a session: refused, exit 2", r == (
        2, "", "dch: --interrupt is the operator's: not from inside a "
        "session\n"), r)
    b = h.got(n)
    check("...and nothing was sent by any of them", b == b"", b)
    r = h.run("--help")
    check("--help has it", "dch --interrupt <name> --json" in
          r.stdout + r.stderr)


def serve_rows(h):
    n = h.claude_up("sv")
    tmp = os.path.join(T, "net")
    fk = tmp + "/fake"
    os.makedirs(fk)
    fake_ts(fk)
    for name, obj in (("status.json", OWNER), ("whois.json", WHOIS)):
        with open(os.path.join(fk, name), "w") as f:
            json.dump(obj, f)
    with open(fk + "/ip.txt", "w") as f:
        f.write("100.100.1.1\n")
    os.chmod(fk + "/tailscale", 0o755)
    log = tmp + "/serve.log"
    with open(log, "w") as lf:
        sp = subprocess.Popen(
            [DCH, "serve", "--bind", "127.0.0.1", "--port", "0"],
            env=dict(h.env, DCH_SERVE_TEST_LOOPBACK="1",
                     PATH=fk + ":" + h.env["PATH"]),
            stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=lf)
    cl = Host("cli")
    cl.env.update(DCH_NO_REMOTE="0", DCH_REMOTE_BOX_MS="5000",
                  PATH=fk + ":/usr/bin:/bin")
    try:
        port, end = None, time.time() + 30
        while time.time() < end and port is None and sp.poll() is None:
            with open(log) as f:
                t = f.read()
            if "listening on 127.0.0.1:" in t and "ops:" in t:
                port = int(t.split("listening on 127.0.0.1:")[1].split()[0])
            time.sleep(0.05)
        check("dch serve listens on a loopback test port, ctl-interrupt in "
              "its ops", port and "ctl-interrupt, " in t, t[-600:])
        if not port:
            return

        def conf(s):
            with open(cl.env["DCH_CONFIG"], "w") as f:
                f.write("remote_hosts = " + s + "\n")
        conf("srv=127.0.0.1:%d" % port)
        for pre, name in (((), "srv:" + n), (("--host", "srv"), n)):
            r, b = cl.hit(name, *pre), h.got(n)
            check("%s: that host's Claude, one Escape" % " ".join(
                [*pre, name]), r == yes(n) and b == b"\x1b", (r, b))
        h.paint(n, scr(TOP + BASH))
        r, b = cl.hit("srv:" + n), h.got(n)
        check("host:name, a prompt open: its line, exit 3, nothing sent",
              r == no(n, "prompt") and b == b"", (r, b))
        h.paint(n, work())
        r = cl.hit("srv:" + n, DCH_SESSION="peer")
        check("host:name from inside a session: exit 2, nothing sent",
              r[0] == 2 and not r[1] and h.got(n) == b"", r)
        for what, av, data in (
                ("no --json", ["--interrupt", n], None),
                ("--json twice", ["--interrupt", n, "--json", "--json"],
                 None),
                ("a second name", ["--interrupt", n, "x", "--json"], None),
                ("another host's name", ["--interrupt", "a:" + n, "--json"],
                 None),
                ("bytes", ["--interrupt", n, "--json"], b"x")):
            r, b = forged(port, av, data), h.got(n, 0.3)
            check("serve, a forged --interrupt with %s: refused" % what,
                  isinstance(r, str) and r != "exit 0" and b == b"", (r, b))
        r, b = forged(port, ["--interrupt", n, "--json"]), h.got(n, 0.3)
        check("...one that passes runs", r == "exit 0" and b == b"\x1b",
              (r, b))
        f = Fake("ctldrop", ops=["ctl", "ctl-cancel", "ctl-files",
                                 "ctl-manage", "ctl-put", "ctl-revive-model",
                                 "ctl-say-stdin", "ctl-stdin",
                                 "ctl-tail", "ctl-tell", "watch", "xray"])
        conf("old=127.0.0.1:%d" % f.port)
        r = cl.hit("old:" + n)
        check("an older host: exit 6, said, nothing sent", r == (
            6, "", "dch: old: does not support --interrupt (needs dch serve "
            "1.316.0+)\n") and not any(t == 0x30 for t, _ in f.seen), r)
        f.close()
    finally:
        sp.send_signal(signal.SIGTERM)
        try:
            sp.wait(10)
        except subprocess.TimeoutExpired:
            sp.kill()
            sp.wait(10)
        cl.stop()


def main():
    if not os.access(DCH, os.X_OK):
        print("FAIL: dch not executable at", DCH)
        return 1
    h = Host("h")
    with open(h.d + "/scr", "w") as f:
        f.write(work().replace("\r", ""))
    only = [x for x in os.environ.get("INT_ONLY", "").split(",") if x]
    try:
        h.spawn("probe", "/bin/sh")
        if h.run("--read", "probe").returncode == 3:    # dch-lite
            n = h.claude_up("lite")
            refused(h, n, "no_screen", "a lite build")
            usage_rows(h)
            return fails[0] != 0
        for rows in (screen_rows, race_rows, frame_rows, input_rows,
                     agent_rows, master_rows, usage_rows, serve_rows):
            if not only or rows.__name__ in only:
                rows(h)
    finally:
        h.stop()
        shutil.rmtree(SD, ignore_errors=True)
        shutil.rmtree(T, ignore_errors=True)
    print("%d failed" % fails[0] if fails[0] else "all passed")
    return fails[0] != 0


if __name__ == "__main__":
    sys.exit(main())
