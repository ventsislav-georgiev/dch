#!/usr/bin/env python3
"""Why a live session has no X-ray corpus while an agent runs (#256): the
--xray --json answer's "claudes" (the live Claudes found under the session,
there only when its ring is paused for an agent) and the view's line for it.

Two sessions on the host, each a plain child with hand-written Claude Code
records (procStart verified) under a temp HOME, never ~/.claude:
  nc-two   two sibling sleeps, both with a record: "claudes": 2, the view
           says "2 Claude sessions run here; X-ray reads one";
  nc-none  one sleep whose record sits under the master's own HOME, which
           neither the X-ray client's HOME nor the sleep's own (its env,
           which Linux lets the client read) holds: the master pauses its
           ring for that Claude, the client finds none: "claudes": 0, the view
           says "No Claude session found here" (dch-lite keeps no ring: its
           reason "lite" stands, the count is still there).
A plain shell with no agent has no "claudes". nc-fl (QA 1.61.0 LOW-X16):
an open view and `--xray --follow --json` follow the count when one of two
Claudes exits. nc-up (#314, QA 1.63.0 LOW-X21): an open view and --follow
on one Claude's transcript when a second Claude starts below a subshell
(deeper, so the master's agent pid stays the first's and only the count
changes): they keep the first's transcript and say "2 Claude sessions";
when the second exits, the count goes. #957: trees() (made-up trees and
records against the rule), wide() (over 1024 processes), looks() (a followed
master searches for the agent when something moved, not each second).
Each checked locally on the
host, then from a client over a real `dch serve` on 127.0.0.1
(DCH_SERVE_TEST_LOOPBACK=1, --port 0, a fake `tailscale` for whois), as
`dch --xray srv:<name> --json` and the view of srv:<name>: the host's answer
passes through. Each view runs on a pty this test owns.

Run:  python3 tests/xray_claudes_test.py      (uses ./dch)
"""
import isolate  # noqa: F401  first (#930)
import fcntl, json, os, pty, random, re, resource, select, shutil, signal
import socket
import struct, subprocess, sys, tempfile, termios, threading, time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from remote_client_test import OWNER, WHOIS  # noqa: E402
from serve_lib import fake_ts  # noqa: E402
import xray_ring  # noqa: E402

DCH = os.path.abspath(os.environ.get("DCH", os.path.join(HERE, "..", "dch")))
TWO = b"2 Claude sessions run here; X-ray reads one"
NONE = b"No Claude session found here"
LITE = b"X-ray needs the full dch build"
fails = [0]


def check(msg, cond, detail=""):
    print("  %s %s" % ("ok  " if cond else "FAIL", msg))
    if not cond:
        fails[0] += 1
        if detail:
            print("       " + repr(detail)[-900:])


T = os.path.realpath(tempfile.mkdtemp(prefix="xrc", dir=os.environ.get("DCH_TEST_TMP", "/tmp")))
FAKE = os.path.join(T, "fake")
os.makedirs(FAKE)
fake_ts(FAKE)
for nm, o in (("status.json", OWNER), ("whois.json", WHOIS)):
    with open(os.path.join(FAKE, nm), "w") as f:
        f.write(json.dumps(o))
BASE = {k: v for k, v in os.environ.items()
        if not k.startswith(("DCH_", "Malloc", "CLAUDE", "NO_COLOR",
                             "COLORTERM"))}


def side(name):
    d = os.path.join(T, name)
    os.makedirs(os.path.join(d, "home"))
    return dict(BASE, XDG_RUNTIME_DIR=d, XDG_STATE_HOME=os.path.join(d, "st"),
                HOME=os.path.join(d, "home"), DCH_LOGIN_ENV="0",
                DCH_CONFIG=os.path.join(d, "config"), SHELL="/bin/sh",
                PATH=FAKE + ":/usr/bin:/bin", TERM="xterm-256color",
                NO_COLOR="1")


SENV = side("srv")
CENV = side("cli")
OTHER = os.path.join(T, "masterhome")	# nc-none's master's HOME
SLOG = os.path.join(T, "serve.log")


def dch(env, *a):
    return subprocess.run([DCH] + list(a), capture_output=True, text=True,
                          timeout=30, env=env, stdin=subprocess.DEVNULL)


def until(fn, secs=15.0):
    end = time.time() + secs
    while time.time() < end:
        v = fn()
        if v:
            return v
        time.sleep(0.05)
    return fn()


def answer(env, name):
    try:
        return json.loads(dch(env, "--xray", name, "--json").stdout)
    except ValueError:
        return {}


class Pty:
    """A program on a pty: out holds every byte it wrote."""

    def __init__(self, argv, env):
        self.out = b""
        self.rc = None
        self.pid, self.fd = pty.fork()
        if self.pid == 0:
            fcntl.ioctl(0, termios.TIOCSWINSZ,
                        struct.pack("HHHH", 30, 100, 0, 0))
            os.execve(argv[0], argv, env)
        os.set_inheritable(self.fd, False)

    def pump(self, secs):
        end = time.time() + secs
        while time.time() < end:
            r, _, _ = select.select([self.fd], [], [],
                                    max(0, end - time.time()))
            if not r:
                return
            try:
                b = os.read(self.fd, 65536)
            except OSError:
                b = b""
            if not b:
                self.reap()
                return
            self.out += b

    def reap(self):
        if self.rc is None:
            p, st = os.waitpid(self.pid, os.WNOHANG)
            if p:
                self.rc = os.waitstatus_to_exitcode(st)
        return self.rc

    def wait(self, what, secs=10.0):
        end = time.time() + secs
        while what not in self.out and time.time() < end and \
                self.rc is None:
            self.pump(0.1)
        return what in self.out

    def close(self):
        try:
            os.write(self.fd, b"q")
        except OSError:
            pass
        end = time.time() + 5
        while self.reap() is None and time.time() < end:
            self.pump(0.1)
        os.close(self.fd)
        if self.reap() is None:
            os.kill(self.pid, signal.SIGKILL)
            end = time.time() + 10
            while self.reap() is None and time.time() < end:
                time.sleep(0.05)
        return self.rc


def record(pid, sid, sessdir):
    start = subprocess.run(["/bin/ps", "-o", "lstart=", "-p", str(pid)],
                           capture_output=True, text=True,
                           env={"LC_ALL": "C", "TZ": "UTC"}).stdout.strip()
    rec = {"pid": pid, "sessionId": sid, "cwd": T, "procStart": start,
           "version": "2.1.0", "kind": "interactive", "status": "idle",
           "statusUpdatedAt": 1}
    os.makedirs(sessdir, exist_ok=True)
    path = os.path.join(sessdir, "%d.json" % pid)
    with open(path + ".tmp", "w") as f:
        json.dump(rec, f)
    os.rename(path + ".tmp", path)


def child(env, name):
    try:
        return json.loads(dch(env, "--cmd", name).stdout)["pid"]
    except (ValueError, KeyError, TypeError):
        return None


def kids(pid, n):
    return until(lambda: (lambda k: k if len(k) == n else None)(
        subprocess.run(["/usr/bin/pgrep", "-P", str(pid)],
                       capture_output=True, text=True).stdout.split()))


def sessions():
    with open(SENV["DCH_CONFIG"], "w") as f:
        f.write("xray_ring = 64K\n")
    dch(SENV, "--spawn", "nc-sh", "/bin/sleep", "300")
    dch(SENV, "--spawn", "nc-two", "/bin/sh", "-c",
        "/bin/sleep 300 & /bin/sleep 300 & wait")
    sh = until(lambda: child(SENV, "nc-two"))
    two = kids(sh, 2) if sh else None
    for i, k in enumerate(two or []):
        record(int(k), "%08d-2560-4000-8000-000000000000" % i,
               os.path.join(SENV["HOME"], ".claude", "sessions"))
    # the master's HOME holds the record, the host's X-ray client's not; the
    # sleep's HOME is a third one, since a client follows a Claude's own
    # HOME (#062), and Linux lets it read the env of any process of its uid
    os.makedirs(OTHER)
    dch(dict(SENV, HOME=OTHER), "--spawn", "nc-none", "/usr/bin/env",
        "HOME=" + T, "/bin/sleep", "300")
    one = until(lambda: child(SENV, "nc-none"))
    if one:
        record(one, "00000000-2561-4000-8000-000000000000",
               os.path.join(OTHER, ".claude", "sessions"))
    check("host: nc-two's two Claudes and nc-none's one recorded",
          two and one, (two, one))


def serve():
    with open(SLOG, "w") as lf:
        sp = subprocess.Popen([DCH, "serve", "--bind", "127.0.0.1",
                               "--port", "0"],
                              env=dict(SENV, DCH_SERVE_TEST_LOOPBACK="1"),
                              stdin=subprocess.DEVNULL,
                              stdout=subprocess.DEVNULL, stderr=lf)
    end = time.time() + 10
    while time.time() < end and sp.poll() is None:
        m = re.search(r"listening on 127\.0\.0\.1:(\d+)", open(SLOG).read())
        if m:
            return sp, int(m.group(1))
        time.sleep(0.05)
    return sp, None


def checks(env, pre, where):
    o = answer(env, pre + "nc-two")
    check("%s: %snc-two answers corpus none, claudes 2" % (where, pre),
          o.get("corpus") == "none" and o.get("claudes") == 2, o)
    o = answer(env, pre + "nc-none")
    lite = o.get("reason") == "lite"
    check("%s: %snc-none answers corpus none, claudes 0" % (where, pre),
          o.get("corpus") == "none" and o.get("claudes") == 0, o)
    o = answer(env, pre + "nc-sh")
    check("%s: %snc-sh, no agent: no claudes" % (where, pre),
          o.get("corpus") and "claudes" not in o, o)
    for name, want in (("nc-two", TWO), ("nc-none", LITE if lite else NONE)):
        v = Pty([DCH, "--xray", pre + name], env)
        try:
            check("%s: the view of %s%s says %r" % (where, pre, name,
                                                    want.decode()),
                  v.wait(want), v.out[-600:])
        finally:
            rc = v.close()
        check("%s: q exits the view of %s%s with 0" % (where, pre, name),
              rc == 0, rc)


def snaps(buf):
    """claudes of each --follow snapshot in buf (absent: None)."""
    out = []
    for ln in buf.decode(errors="replace").splitlines():
        try:
            o = json.loads(ln)
        except ValueError:
            continue
        if "snapshot" in o:
            out.append(o["snapshot"].get("claudes"))
    return out


def follow():
    """LOW-X16: the count changes under an open view and --follow."""
    dch(SENV, "--spawn", "nc-fl", "/bin/sh", "-c",
        "/bin/sleep 300 & /bin/sleep 300 & wait")
    sh = until(lambda: child(SENV, "nc-fl"))
    two = kids(sh, 2) if sh else None
    sess = os.path.join(SENV["HOME"], ".claude", "sessions")
    for i, k in enumerate(two or []):
        record(int(k), "%08d-2562-4000-8000-000000000000" % i, sess)
    if not two:
        check("nc-fl: two Claudes recorded", False, (sh, two))
        return
    until(lambda: answer(SENV, "nc-fl").get("claudes") == 2)
    fl = Pty([DCH, "--xray", "nc-fl", "--follow", "--json"], SENV)
    v = Pty([DCH, "--xray", "nc-fl"], SENV)
    try:
        fl.wait(b"\n")
        check("nc-fl: --follow's snapshot says claudes 2, the view the line",
              snaps(fl.out) == [2] and v.wait(TWO), (fl.out[-300:],
                                                      v.out[-300:]))
        os.kill(int(two[0]), signal.SIGTERM)
        k, n = len(v.out), len(fl.out)
        end = time.time() + 10
        while time.time() < end and (len(snaps(fl.out)) < 2 or
                                     b"Claude sessions" in v.out[k:]):
            fl.pump(0.1)
            v.pump(0.1)
        new = snaps(fl.out[n:])
        check("nc-fl: one exits: --follow resets, its snapshot is not "
              "claudes 2", b'"reset"' in fl.out[n:] and new and
              new[-1] != 2, fl.out[n:][-400:])
        check("nc-fl: one exits: the view drops the 2 Claude sessions line",
              b"X-ray reset" in v.out[k:] or b"No X-ray corpus" in
              v.out[k:], v.out[k:][-400:])
    finally:
        v.close()
        fl.close()


def snapobjs(buf):
    """Each --follow snapshot in buf."""
    out = []
    for ln in buf.decode(errors="replace").splitlines():
        try:
            o = json.loads(ln)
        except ValueError:
            continue
        if "snapshot" in o:
            out.append(o["snapshot"])
    return out


def up():
    """#314: 1 -> 2 Claudes under a follow of the first one's transcript."""
    a, b = ("%08d-2563-4000-8000-000000000000" % i for i in range(2))
    sess = os.path.join(SENV["HOME"], ".claude", "sessions")
    pdir = os.path.join(SENV["HOME"], ".claude", "projects", "-nc-up")
    os.makedirs(pdir)
    with open(os.path.join(pdir, a + ".jsonl"), "w") as f:
        f.write(json.dumps({"type": "user", "message": {
            "role": "user", "content": "nc-up first prompt"},
            "timestamp": "2026-11-14T10:00:00.000Z", "cwd": T}) + "\n")
    fifo = os.path.join(T, "nc-up.fifo")
    os.mkfifo(fifo)
    dch(SENV, "--spawn", "nc-up", "/bin/sh", "-c",
        "/bin/sleep 300 & read x < %s; /bin/sh -c '/bin/sleep 300; :' & "
        "wait" % fifo)
    sh = until(lambda: child(SENV, "nc-up"))
    one = kids(sh, 1) if sh else None
    if not one:
        check("nc-up: one Claude recorded", False, (sh, one))
        return
    record(int(one[0]), a, sess)
    o = until(lambda: (lambda o: o if o.get("session_id") == a else None)(
        answer(SENV, "nc-up")))
    check("nc-up: one Claude: its transcript, no claudes",
          o and o.get("corpus") == "claude" and "claudes" not in o, o)
    fl = Pty([DCH, "--xray", "nc-up", "--follow", "--json"], SENV)
    v = Pty([DCH, "--xray", "nc-up"], SENV)
    try:
        fl.wait(b"\n")
        v.wait(b"nc-up first prompt")
        with open(fifo, "w") as f:
            f.write("\n")
        two = kids(sh, 2)
        sub = [k for k in two or [] if k != one[0]]
        new = kids(int(sub[0]), 1) if sub else None
        if new:
            record(int(new[0]), b, sess)
        k, n = len(v.out), len(fl.out)
        end = time.time() + 10
        while time.time() < end and not (
                [x for x in snapobjs(fl.out[n:]) if x.get("claudes") == 2]
                and TWO in v.out[k:]):
            fl.pump(0.1)
            v.pump(0.1)
        s2 = snapobjs(fl.out[n:])
        check("nc-up: a second starts: --follow resets to a snapshot of the "
              "same transcript with claudes 2", new and s2 and
              s2[-1].get("session_id") == a and
              s2[-1].get("corpus") == "claude" and
              s2[-1].get("claudes") == 2, fl.out[n:][-400:])
        check("nc-up: a second starts: the view says %r" % TWO.decode(),
              TWO in v.out[k:], v.out[k:][-400:])
        if not new:
            return
        os.kill(int(new[0]), signal.SIGTERM)
        n = len(fl.out)
        end = time.time() + 10
        while time.time() < end and not snapobjs(fl.out[n:]):
            fl.pump(0.1)
            v.pump(0.1)
        s1 = snapobjs(fl.out[n:])
        check("nc-up: it exits: a snapshot of the same transcript, no "
              "claudes", s1 and s1[-1].get("session_id") == a and
              s1[-1].get("corpus") == "claude" and
              "claudes" not in s1[-1], fl.out[n:][-400:])
    finally:
        v.close()
        fl.close()


def models(tree, root, good):
    """(count, shallowest) of the pids of good at or below root, by dch's
    rule: those below the shallowest are part of it."""
    dep, q = {root: 0}, [root]
    for p in q:
        for k in tree.get(p, []):
            dep[k] = dep[p] + 1
            q.append(k)
    v = sorted((dep[p], p) for p in good if p in dep)
    if not v:
        return 0, None
    sub, q = {v[0][1]}, [v[0][1]]
    for p in q:
        sub.update(tree.get(p, []))
        q.extend(tree.get(p, []))
    return (1 if all(p in sub for _, p in v) else len(v)), v[0][1]


def ps_tree():
    t = {}
    for ln in subprocess.run(["/bin/ps", "-axo", "pid=,ppid="],
                             capture_output=True, text=True).stdout.split("\n"):
        if ln.strip():
            p, pp = map(int, ln.split())
            t.setdefault(pp, []).append(p)
    return t


def below(tree, root):
    q = [root]
    for p in q:
        q.extend(tree.get(p, []))
    return q


SHAPES = ("S", "S S", "(S)", "(S) S", "(S S) (S)", "((S) S) S", "(((S))) S")


def shape_cmd(s):
    """A shape as a shell command: S a sleep, (..) a shell with those below."""
    out, i = [], 0
    while i < len(s):
        if s[i] == "S":
            out.append("/bin/sleep 300 &")
        elif s[i] == "(":
            d = j = 1
            while d:
                d += {"(": 1, ")": -1}.get(s[i + j], 0)
                j += 1
            out.append("/bin/sh -c '%s' &" %
                       shape_cmd(s[i + 1:i + j - 1]).replace("'", "'\\''"))
            i += j - 1
        i += 1
    return " ".join(out) + " wait"


def trees():
    """#957: a search for one session opens only the records of the pids in
    it. Its answer, over made-up trees and records, is the rule's (models):
    the same rows pass with a dch that read every record."""
    env = side("trees")
    sess = os.path.join(env["HOME"], ".claude", "sessions")
    pdir = os.path.join(env["HOME"], ".claude", "projects", "-t")
    os.makedirs(pdir)
    os.makedirs(sess)
    rnd = random.Random(957)
    names = []
    try:
        for i, s in enumerate(SHAPES):
            names.append("tr%d" % i)
            dch(env, "--spawn", names[-1], "/bin/sh", "-c", shape_cmd(s))
        roots = [until(lambda: child(env, n)) for n in names]
        want = [1 + s.count("S") + s.count("(") for s in SHAPES]
        up = until(lambda: (lambda t: t if [len(below(t, r)) for r in roots]
                            == want else None)(ps_tree()))
        check("trees: %d sessions up" % len(names), up,
              (roots, want, [below(ps_tree(), r) for r in roots]))
        if not up:
            return
        bad, seen = [], {0: 0, 1: 0, 2: 0}
        for rnd_no in range(6):
            for f in os.listdir(sess):
                os.unlink(os.path.join(sess, f))
            good, why = set(), {}
            for r in roots:
                for p in below(up, r):
                    k = why[p] = rnd.choice(
                        ("ok", "ok", "ok", "none", "none", "zero", "start",
                         "pid", "kind", "name"))
                    if k == "none":
                        continue
                    record(p, "%08d-9570-4000-8000-%012d" % (rnd_no, p), sess)
                    path = os.path.join(sess, "%d.json" % p)
                    with open(path) as f:
                        o = json.load(f)
                    if k == "start":		# a dead Claude's, its pid reused
                        o["procStart"] = "Thu Jan  1 00:00:00 2026"
                    elif k == "pid":		# name and content disagree
                        o["pid"] = os.getpid()
                    elif k == "kind":
                        o["kind"] = "print"
                    with open(path, "w") as f:
                        json.dump(o, f)
                    if k == "zero":		# still that pid's name
                        os.rename(path, os.path.join(sess, "0%d.json" % p))
                    elif k == "name":		# no pid's name
                        os.rename(path, os.path.join(sess, "%dx.json" % p))
                    if k in ("ok", "zero"):
                        good.add(p)
                    with open(os.path.join(pdir, o["sessionId"] + ".jsonl"),
                              "w") as f:
                        f.write(json.dumps({"type": "user", "cwd": T,
                                            "message": {"role": "user",
                                                        "content": "t"}})
                                + "\n")
            for n, r in zip(names, roots):
                c, best = models(up, r, good)
                o = answer(env, n)
                seen[min(c, 2)] += 1
                got = (o.get("claudes", 1 if o.get("corpus") == "claude"
                             else 0),
                       o.get("session_id") if c == 1 else None)
                exp = (c, "%08d-9570-4000-8000-%012d" % (rnd_no, best)
                       if c == 1 else None)
                if got != exp:
                    bad.append((n, rnd_no, exp, o,
                                {p: why[p] for p in below(up, r)}))
        check("trees: %d answers as the rule says (none, one, more: %s)" %
              (sum(seen.values()), sorted(seen.values())),
              not bad and min(seen.values()) > 3, bad[:3])
    finally:
        for n in names:
            dch(env, "-k", n)


def wide():
    """A session of more processes than a walk of its tree keeps (1024): the
    Claudes at both ends of it are found. Skipped where the user may not have
    that many (a GitHub Mac), as the tests beside this one need some too."""
    room = resource.getrlimit(resource.RLIMIT_NPROC)[0]
    if room == resource.RLIM_INFINITY:
        room = 1 << 30
    room -= len(subprocess.run(["/bin/ps", "-U", str(os.getuid()), "-o",
                                "pid="], capture_output=True).stdout.split())
    if room < 1500:
        print("  skip wide: room for %d more processes, 1500 wanted" % room)
        return
    env = side("wide")
    err = os.path.join(env["HOME"], "err")
    sess = os.path.join(env["HOME"], ".claude", "sessions")
    ks = []
    dch(env, "--spawn", "nc-wide", "/bin/sh", "-c",
        "exec 2>" + err + "; i=0; while [ $i -lt 1060 ]; do /bin/sleep 300 & i=$((i+1)); done; "
        "wait")
    try:
        sh = until(lambda: child(env, "nc-wide"))
        ks = until(lambda: (lambda k: k if len(k) == 1060 else None)(
            ps_tree().get(sh, [])), 60) or []
        for i, k in enumerate((min(ks), max(ks)) if ks else ()):
            record(k, "%08d-9571-4000-8000-000000000000" % i, sess)
        o = answer(env, "nc-wide")
        check("wide: both Claudes of a tree of 1061 processes are found",
              ks and o.get("claudes") == 2,
              (len(ks), room, tail(err, 0)[-200:], o))
    finally:
        for k in ks:
            os.kill(k, signal.SIGTERM)
        dch(env, "-k", "nc-wide")


class Relay(threading.Thread):
    """<name>.sock in front of real's master: every frame passes, and right
    behind the reply to the k-th subscribing ring read, for k in wakes, one
    MSG_RING_WAKE in the same send (#964). reads: those reads so far."""

    def __init__(self, env, name, real, wakes):
        threading.Thread.__init__(self, daemon=True)
        self.real, self.wakes, self.reads = sock_of(env, real), wakes, 0
        self.path = sock_of(env, name)
        self.ls = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.ls.bind(self.path)
        self.ls.listen(8)
        self.start()

    def run(self):
        try:
            while True:
                c = self.ls.accept()[0]
                m = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                m.connect(self.real)
                q = []		# per request sent: k of a subscribing read, or 0
                for f in (self.up, self.down):
                    threading.Thread(target=f, args=(c, m, q),
                                     daemon=True).start()
        except OSError:
            pass

    def up(self, c, m, q):
        try:
            while True:
                h = xray_ring.recv_exact(c, 3)
                t, n = struct.unpack("<BH", h)
                p = xray_ring.recv_exact(c, n)
                if t == xray_ring.MSG_RING_READ:
                    sub = p[12] & xray_ring.F_SUB
                    self.reads += bool(sub)
                    q.append(self.reads if sub else 0)
                m.sendall(h + p)
        except (OSError, EOFError):
            m.close()

    def down(self, c, m, q):
        try:
            while True:
                t, n, p = xray_ring.recv_frame(m)
                b = struct.pack("<BH", t, n) + p
                if t == xray_ring.MSG_READ_END and q and \
                        q.pop(0) in self.wakes:
                    b += struct.pack("<BH", xray_ring.MSG_RING_WAKE, 0)
                c.sendall(b)
        except (OSError, EOFError):
            c.close()

    def close(self):
        self.ls.close()
        os.unlink(self.path)


def wakes():
    """#964: a wake right behind the reply to a follower's ring read, its
    first or a later one, is answered by one more read; dropped, the master
    would send no other."""
    env = side("wakes")
    sess = os.path.join(env["HOME"], ".claude", "sessions")
    dch(env, "--spawn", "nc-wk", "/bin/sh", "-c", "/bin/sleep 300 & wait")
    try:
        k = (until(lambda: kids(child(env, "nc-wk"), 1)) or [0])[0]
        record(int(k), "00000001-9640-4000-8000-000000000000", sess)
        for ws, want in (((), 1), ((1,), 2), ((1, 2), 3)):
            r = Relay(env, "nc-rl", "nc-wk", ws)
            fl = Pty([DCH, "--xray", "nc-rl", "--follow", "--json"], env)
            try:
                fl.wait(b"\n")
                until(lambda: r.reads >= want, 5)
                fl.pump(0.5)		# and no more than that
                check("wakes: behind the replies %s: %d reads" % (ws, want),
                      r.reads == want and
                      b'00000001-9640' in fl.out, (r.reads, fl.out[:300]))
            finally:
                fl.close()
                r.close()
    finally:
        dch(env, "-k", "nc-wk")


def tail(path, off):
    with open(path) as f:
        f.seek(off)
        return f.read()


def sock_of(env, name):
    return os.path.join(env["XDG_RUNTIME_DIR"], "dch-%d" % os.getuid(),
                        name + ".sock")


def respawn_op(env, name, op):
    """One MSG_RESPAWN (14) to name's master, its answer read."""
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
        s.settimeout(10)
        s.connect(sock_of(env, name))
        s.sendall(struct.pack("<BH", 14, len(op)) + op)
        return xray_ring.recv_frame(s)


class Sub:
    """A subscription and nothing more, in place of a Pty with a follower:
    dch's own sees a rewritten record itself and reads the ring, and that
    read searches in full whatever the master's look said."""

    def __init__(self, env, name):
        self.s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.s.settimeout(10)
        self.s.connect(sock_of(env, name))
        self.on = xray_ring.read(self.s, sub=True)[0]["status"] & \
            xray_ring.S_SUB

    def pump(self, secs):		# one wake stays unread: no read, no next
        time.sleep(secs)

    def close(self):
        self.s.close()


class Probes:
    """The master's agent probes in its trace: "find" a full search, "same"
    a look that saved one (#957). fl is the follower, whose output is read
    along: on a full pty it stands still, unsubscribed."""

    def __init__(self, path, pid, fl):
        self.path, self.pid, self.fl = path, "pid=%d " % pid, fl

    def seen(self, off=0):
        self.fl.pump(0.02)
        out = []
        with open(self.path) as f:
            f.seek(off)
            for ln in f:
                if self.pid in ln:
                    out += (["find"] if " claude_find " in ln else
                            ["same"] if "unchanged, no search" in ln else [])
        return out

    def size(self):
        return os.path.getsize(self.path)

    def quiet(self, off=0):
        """Right after a full search (past off) and two looks: the next full
        one that is due by time alone is some 7 s off. Its trace offset."""
        def tail():
            return self.seen(off)[-3:] == ["find", "same", "same"]
        return self.size() if until(tail, 30) else None

    def next_finds(self, off):
        """A change is made: one of the next two probes searches (the first
        can have looked before it)."""
        until(lambda: len(self.seen(off)) >= 2, 20)
        return "find" in self.seen(off)[:2]


def looks():
    """#957: with a follower on, the master searches for the agent when a
    look says something moved, not each second. Each way it can move."""
    env = side("looks")
    home = os.path.join(env["HOME"], ".claude")
    sess = os.path.join(home, "sessions")
    pdir = os.path.join(home, "projects", "-l")
    os.makedirs(pdir)
    os.makedirs(sess)
    tr = os.path.join(T, "trace-looks")
    open(tr, "w").close()
    fifo = os.path.join(T, "looks.fifo")
    os.mkfifo(fifo)
    own = os.path.join(T, "own")		# a CLAUDE_CONFIG_DIR
    sid = ["%08d-9572-4000-8000-000000000000" % i for i in range(9)]
    for s in sid:
        with open(os.path.join(pdir, s + ".jsonl"), "w") as f:
            f.write(json.dumps({"type": "user", "cwd": T, "message": {
                "role": "user", "content": "ask " + s[:8]}}) + "\n")
    # each line of the fifo is run: a process below the shell; nohup, for
    # the Claude that outlives it
    dch(dict(env, DCH_DEBUG=tr), "--spawn", "nc-lk", "/bin/sh", "-c",
        "trap '' HUP; exec 3<>%s; while read c <&3; do eval \"$c\"; done"
        % fifo)
    sh = until(lambda: child(env, "nc-lk"))
    if not sh:
        check("looks: a session", False, sh)
        return
    par = subprocess.run(["/bin/ps", "-o", "ppid=", "-p", str(sh)],
                         capture_output=True, text=True).stdout.strip()
    mine = [sh]

    def new(cmd="/bin/sleep 300 &"):
        had = set(ps_tree().get(sh, []))
        with open(fifo, "w") as f:
            f.write(cmd + "\n")
        got = until(lambda: set(ps_tree().get(sh, [])) - had)
        mine.extend(got)
        return got.pop() if got else None

    def deep():
        """One below a shell of its own: of two at one depth the agent is
        the one whose record the folder lists first."""
        k = int((kids(new("/bin/sh -c '/bin/sleep 300; :' &"), 1) or [0])[0])
        mine.append(k)
        return k

    fl = Pty([DCH, "--xray", "nc-lk", "--follow", "--json"], env)
    pr = Probes(tr, int(par), fl)

    def snap(off, **kv):
        """A snapshot past off with these keys (None: not there)."""
        def hit():
            fl.pump(0.05)
            return [s for s in snapobjs(fl.out[off:])
                    if all(s.get(k) == v for k, v in kv.items())]
        return bool(until(hit, 20))

    try:
        fl.wait(b"\n")
        off = pr.size()
        until(lambda: len(pr.seen(off)) >= 4, 20)
        check("looks: no agent: every probe searches",
              pr.seen(off)[:4] == ["find"] * 4, pr.seen(off))
        # an empty record is read again for up to 50 ms, but not opened
        # when its pid is not in the session
        a, off = new(), pr.size()
        for p in (a, os.getpid()):
            open(os.path.join(sess, "%d.json" % p), "w").close()
        until(lambda: pr.seen(off).count("find") >= 3, 20)
        os.unlink(os.path.join(sess, "%d.json" % os.getpid()))
        tx = [ln for ln in tail(tr, off).splitlines() if pr.pid in ln]
        check("looks: the session's empty record is read again, another "
              "process's is not opened",
              any("/%d.json: empty, read again" % a in ln for ln in tx) and
              not any("/%d.json" % os.getpid() in ln for ln in tx), tx[-6:])
        n = len(fl.out)
        record(a, sid[0], sess)
        check("looks: a Claude that starts under the follower is followed",
              snap(n, corpus="claude", session_id=sid[0]), fl.out[n:][-400:])
        off = pr.quiet()
        check("looks: with it known and nothing moved, no search", off,
              pr.seen()[-12:])

        # /clear: a new id, in place, in the same file
        path = os.path.join(sess, "%d.json" % a)
        with open(path) as f:
            o = json.load(f)
        o["sessionId"] = sid[1]
        n, off = len(fl.out), pr.size()
        with open(path, "w") as f:
            json.dump(o, f)
        check("looks: /clear: its record's new id is followed",
              snap(n, corpus="claude", session_id=sid[1]),
              (pr.seen(off), fl.out[n:][-400:]))

        # the same with a follower that reads nothing: the look alone
        pr.fl = sub = Sub(env, "nc-lk")
        os.kill(fl.pid, signal.SIGKILL)		# q is the view's
        fl.close()
        ok = sub.on and pr.quiet(off)
        off = pr.size()
        with open(path, "w") as f:
            json.dump(o, f)
        check("looks: a record rewritten in place is searched for by one of "
              "the next two looks", ok and pr.next_finds(off),
              (sub.on, pr.seen(off)))

        # a change while a search runs, which can have read the record
        # already: another one's empty record keeps it busy for 50 ms
        b, off = deep(), pr.size()
        open(os.path.join(sess, "%d.json" % b), "w").close()
        busy = "/%d.json: empty, read again" % b
        end = time.time() + 5
        while busy not in tail(tr, off) and time.time() < end:
            time.sleep(0.001)
        with open(path, "a") as f:
            f.write(" ")
        off = pr.size()
        until(lambda: pr.seen(off), 5)
        check("looks: a record written during a search is searched for by "
              "the next look", busy in tail(tr, 0) and
              pr.seen(off)[:1] == ["find"], pr.seen(off))

        os.unlink(os.path.join(sess, "%d.json" % b))
        os.kill(b, signal.SIGKILL)

        # a second one, killed before a look has seen it alive
        pr.quiet(off)
        b, off = deep(), pr.size()
        record(b, sid[2], sess)
        ok = until(lambda: "find" in pr.seen(off), 5)
        time.sleep(0.1)		# that search to its end
        off = pr.size()
        os.kill(b, signal.SIGKILL)
        until(lambda: pr.seen(off), 5)
        check("looks: a second Claude killed right after it was found is "
              "searched for by the next look", ok and
              pr.seen(off)[:1] == ["find"], pr.seen(off))
        os.unlink(os.path.join(sess, "%d.json" % b))
        sub.close()
        off = pr.size()
        pr.fl = fl = Pty([DCH, "--xray", "nc-lk", "--follow", "--json"], env)
        fl.wait(b"\n")

        # a second one in the same folder, then killed: its record stays
        pr.quiet(off)
        n, b = len(fl.out), deep()
        off = pr.size()
        record(b, sid[2], sess)
        check("looks: a second Claude in the folder is searched for and "
              "counted", pr.next_finds(off) and snap(n, claudes=2),
              (pr.seen(off), fl.out[n:][-400:]))
        pr.quiet()
        n, off = len(fl.out), pr.size()
        os.kill(b, signal.SIGKILL)
        check("looks: it is killed and leaves its record: searched for, no "
              "longer counted", pr.next_finds(off) and
              snap(n, claudes=None, session_id=sid[1]),
              (pr.seen(off), fl.out[n:][-400:]))

        # a read searches whatever the looks said
        hit = []
        for _ in range(3):
            off = pr.size()
            until(lambda: "same" in pr.seen(off), 20)
            off = pr.size()
            with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
                s.settimeout(10)
                s.connect(sock_of(env, "nc-lk"))
                xray_ring.read(s)
            hit.append(pr.seen(off)[:1] == ["find"])
        check("looks: a ring read right after a look searches", all(hit),
              (hit, pr.seen()[-12:]))

        # #830: a folder handed over for a Claude typed into the shell
        pr.quiet()
        off = pr.size()
        respawn_op(env, "nc-lk", b"m/mem\0")
        check("looks: a memory folder for a typed Claude: searched once, "
              "then settled", pr.next_finds(off) and pr.quiet(), pr.seen(off))

        # its own config folder: no look sees it, the timed search does
        pr.quiet()
        n, off = len(fl.out), pr.size()
        c = new("CLAUDE_CONFIG_DIR=%s %s -c "
                "'import time; time.sleep(300)' &" % (own, sys.executable))
        record(c, sid[3], os.path.join(own, "sessions"))
        check("looks: a second Claude under a config folder of its own is "
              "counted by the timed search", snap(n, claudes=2),
              (pr.seen(off), fl.out[n:][-400:]))
        # the first quits, the one with the other folder is the agent; then
        # one more starts in ours, which is not that one's
        n = len(fl.out)
        os.unlink(path)
        os.kill(a, signal.SIGTERM)
        check("looks: the first quits, the second takes its place",
              until(lambda: fl.pump(0.05) or
                    [s for s in snapobjs(fl.out[n:]) if s["corpus"] == "none"
                     or s.get("session_id") == sid[3]], 20),
              fl.out[n:][-400:])
        pr.quiet()
        # deeper, so that c stays the agent
        d = deep()
        off = pr.size()
        record(d, sid[4], sess)
        check("looks: one more starts in our folder, not the agent's: "
              "searched for", pr.next_finds(off), pr.seen(off))
        pr.quiet()
        g = new()
        off = pr.size()
        record(g, sid[6], os.path.join(own, "sessions"))
        check("looks: and one in the agent's: searched for",
              pr.next_finds(off), pr.seen(off))
        off = pr.size()
        for p in (c, g):
            os.unlink(os.path.join(own, "sessions", "%d.json" % p))
            os.kill(p, signal.SIGTERM)

        # dch --stop has left its mark
        pr.quiet(off)
        mark = sock_of(env, "nc-lk") + ".stopped"
        off = pr.size()
        with open(mark, "w") as f:
            f.write("{}")
        until(lambda: "agent gone, resumed" in tail(tr, off), 5)
        check("looks: dch --stop's mark ends the pause within a probe or "
              "two", "agent gone, resumed" in tail(tr, off) and
              pr.seen(off).count("same") < 2, tail(tr, off)[-400:])
        off = pr.size()
        os.unlink(mark)
        check("looks: the mark is taken back: searched for, paused again",
              pr.next_finds(off) and
              until(lambda: "paused for agent" in tail(tr, off), 5),
              tail(tr, off)[-400:])

        # killed with no clean exit
        pr.quiet()
        n, off = len(fl.out), pr.size()
        os.kill(d, signal.SIGKILL)
        check("looks: the agent is killed: searched for, the ring resumes",
              pr.next_finds(off) and
              until(lambda: "agent gone, resumed" in tail(tr, off), 5),
              tail(tr, off)[-400:])
        check("looks: and the follower is reset (#964)",
              until(lambda: fl.pump(0.05) or b'"reset"' in fl.out[n:], 10),
              fl.out[n:][-400:])

        # held: the child is gone, its Claude outlived it
        e = new("/usr/bin/nohup /bin/sleep 300 >/dev/null 2>&1 &")
        record(e, sid[5], sess)
        pr.quiet()
        off = pr.size()
        respawn_op(env, "nc-lk", b"h")
        os.kill(sh, signal.SIGKILL)
        until(lambda: "child reaped" in tail(tr, off), 5)
        # from that line on, not from the file's end: a probe can come first
        off += len(tail(tr, off).partition("child reaped")[0].encode())
        until(lambda: "agent gone, resumed" in tail(tr, off), 4)
        check("looks: the child is gone and held: its Claude, which outlived "
              "it, no longer pauses the ring",
              "child reaped" in tail(tr, off) and
              "agent gone, resumed" in tail(tr, off) and
              "same" not in pr.seen(off), (off, tail(tr, off)[-500:]))
    finally:
        pr.fl.close()
        dch(env, "-k", "nc-lk")
        for p in mine:		# they ignore HUP
            try:
                os.kill(p, signal.SIGKILL)
            except OSError:
                pass

def main():
    sp = None
    try:
        sessions()
        checks(SENV, "", "local")
        follow()
        up()
        trees()
        wide()
        looks()
        wakes()
        sp, port = serve()
        check("dch serve listens on a loopback test port", port is not None,
              open(SLOG).read())
        if port is not None:
            with open(CENV["DCH_CONFIG"], "w") as f:
                f.write("remote_hosts = srv=127.0.0.1:%d\n" % port)
            checks(CENV, "srv:", "remote")
    finally:
        for n in ("nc-sh", "nc-two", "nc-none", "nc-fl", "nc-up"):
            dch(SENV, "-k", n)
        if sp:
            sp.terminate()
            try:
                sp.wait(10)
            except subprocess.TimeoutExpired:
                sp.kill()
                sp.wait()
        shutil.rmtree(T, ignore_errors=True)
    if fails[0]:
        print("%d failed" % fails[0])
        sys.exit(1)


if __name__ == "__main__":
    main()
