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
records against the rule), wide() (over 1024 processes).
Each checked locally on the
host, then from a client over a real `dch serve` on 127.0.0.1
(DCH_SERVE_TEST_LOOPBACK=1, --port 0, a fake `tailscale` for whois), as
`dch --xray srv:<name> --json` and the view of srv:<name>: the host's answer
passes through. Each view runs on a pty this test owns.

Run:  python3 tests/xray_claudes_test.py      (uses ./dch)
"""
import isolate  # noqa: F401  first (#930)
import fcntl, json, os, pty, random, re, select, shutil, signal
import struct, subprocess, sys, tempfile, termios, time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from remote_client_test import OWNER, WHOIS  # noqa: E402
from serve_lib import fake_ts  # noqa: E402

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
    Claudes at both ends of it are found."""
    env = side("wide")
    sess = os.path.join(env["HOME"], ".claude", "sessions")
    ks = []
    dch(env, "--spawn", "nc-wide", "/bin/sh", "-c",
        "i=0; while [ $i -lt 1060 ]; do /bin/sleep 300 & i=$((i+1)); done; "
        "wait")
    try:
        sh = until(lambda: child(env, "nc-wide"))
        ks = until(lambda: (lambda k: k if len(k) == 1060 else None)(
            ps_tree().get(sh, [])), 60) or []
        for i, k in enumerate((min(ks), max(ks)) if ks else ()):
            record(k, "%08d-9571-4000-8000-000000000000" % i, sess)
        o = answer(env, "nc-wide")
        check("wide: both Claudes of a tree of 1061 processes are found",
              ks and o.get("claudes") == 2, (len(ks), o))
    finally:
        for k in ks:
            os.kill(k, signal.SIGTERM)
        dch(env, "-k", "nc-wide")


def main():
    sp = None
    try:
        sessions()
        checks(SENV, "", "local")
        follow()
        up()
        trees()
        wide()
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
