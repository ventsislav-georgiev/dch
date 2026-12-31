#!/usr/bin/env python3
"""A signal to a child the master has forked and that has not exec'd (#984).

Such a child is a copy of the master, its SIGTERM and SIGINT handler
included. A signal there ran the master's end in the child: the live
session's socket and sidecars were unlinked and its record said ended. The
signals are now held over the fork and the child gets the defaults first.

The window is a few microseconds, so tests/forkhold.c, built here with the
system cc and loaded into the master (DYLD_INSERT_LIBRARIES on macOS,
LD_PRELOAD on Linux), keeps the child, or the parent, inside the fork call
until the test lets it go.

Covers: SIGTERM and SIGINT to the held questions run (fork) and to a held
relaunch of the session's program (forkpty): the child dies of it before its
exec, the socket, the sidecars, the record and the master stay; the blocked
and ignored signals a new, a relaunched and a questions program start with;
SIGTERM to the master inside its fork call still ends the session. Skips,
with the reason, where the shim cannot be built or loaded.

Run:  python3 tests/master_fork_sig_test.py      (uses ./dch)
"""
import isolate  # noqa: F401  first (#930)
import json, os, shutil, signal, subprocess, sys, tempfile, time

HERE = os.path.dirname(os.path.abspath(__file__))
DCH = os.path.abspath(os.environ.get("DCH", os.path.join(HERE, "..", "dch")))
VAR = "DYLD_INSERT_LIBRARIES" if sys.platform == "darwin" else "LD_PRELOAD"
fails = [0]
masters = []

T = os.path.realpath(tempfile.mkdtemp(prefix="mfs", dir="/tmp"))
ENV = {k: v for k, v in os.environ.items()
       if not k.startswith(("DCH_SESSION", "DCH_SOCKET_DIR", "DCH_DEBUG",
                            "CLAUDE", "Malloc", "DYLD_INSERT", "LD_PRELOAD"))}
ENV.update(XDG_RUNTIME_DIR=T, XDG_STATE_HOME=os.path.join(T, "state"),
           HOME=os.path.join(T, "home"), DCH_CONFIG=os.path.join(T, "config"),
           DCH_LOGIN_ENV="0", DCH_NO_REMOTE="1", TERM="xterm-256color")
SOCKS = os.path.join(T, "dch-%d" % os.getuid())
RECS = os.path.join(T, "state", "dch", "sessions", SOCKS.replace("/", "-"))
FH = os.path.join(T, "fh")      # the shim's folder
PROG = os.path.join(T, "prog")  # not a system one: macOS drops the shim there


def check(msg, cond, detail=""):
    print("  %s %s" % ("ok  " if cond else "FAIL", msg))
    if not cond:
        fails[0] += 1
        if detail:
            print("       " + repr(detail)[-600:])
    return cond


def dch(*a, env=ENV, **kw):
    return subprocess.run([DCH] + list(a), capture_output=True, text=True,
                          timeout=60, env=env, **kw)


def until(fn, secs=20.0):
    end = time.time() + secs
    while time.time() < end:
        v = fn()
        if v:
            return v
        time.sleep(0.02)
    return fn()


def alive(pid):
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return False
    return True


def cmd(n):
    r = dch("--cmd", n)
    return json.loads(r.stdout) if r.returncode == 0 else {}


def rec(n):
    try:
        with open(os.path.join(RECS, n + ".json")) as f:
            return json.load(f)
    except (OSError, ValueError):
        return {}


def files(n):
    """The session's socket (with its inode) and lasting sidecars."""
    got = {f for f in os.listdir(SOCKS) if f.startswith(n + ".sock.")}
    try:
        ino = os.stat(os.path.join(SOCKS, n + ".sock")).st_ino
    except OSError:
        ino = 0
    return ino, got & {n + ".sock" + s for s in (".ver", ".meta", ".memdir")}


def given(pid):
    try:
        with open(os.path.join(FH, "sig.%d" % pid)) as f:
            return f.read()
    except OSError:
        return ""


def hold(what):
    open(os.path.join(FH, "hold" + what), "w").close()


def free(what):
    os.remove(os.path.join(FH, "hold" + what))


def held(prefix):
    """The pid of the process the shim holds under <prefix>, 0 for none."""
    for f in os.listdir(FH):
        if f.startswith(prefix):
            return int(f[len(prefix):])
    return 0


def shim():
    """Build the shim and the program; (path, None) or (None, why not)."""
    cc = shutil.which("cc")
    if not cc:
        return None, "no cc"
    lib, src = os.path.join(T, "forkhold.so"), os.path.join(T, "prog.c")
    with open(src, "w") as f:
        f.write("#include <unistd.h>\nint main(void){for(;;)pause();}\n")
    for argv in ([cc, "-shared", "-fPIC", "-o", lib,
                  os.path.join(HERE, "forkhold.c"), "-ldl"],
                 [cc, "-o", PROG, src]):
        r = subprocess.run(argv, capture_output=True, text=True)
        if r.returncode:
            return None, "cc: " + r.stderr.strip()[-300:]
    r = dch("-ls", env=dict(ENV, **{VAR: lib, "DCH_FORKHOLD": FH}))
    if not os.listdir(FH):
        return None, "%s is not honoured for this dch: rc %d %s" % (
            VAR, r.returncode, r.stderr.strip()[-200:])
    return lib, None


def spawn(n, lib, tick="3600000", **kw):
    """A session with the shim in its master; (master, child) pids. No heal
    tick: a socket bound anew would hide a removed one."""
    r = dch("--spawn", n, "--size", "80x24", PROG, env=dict(
        ENV, **{VAR: lib, "DCH_FORKHOLD": FH, "DCH_HEAL_MS": "3600000",
                "DCH_QUESTIONS_TICK_MS": tick}), **kw)
    kid = cmd(n).get("pid", 0)
    o = subprocess.run(["ps", "-o", "ppid=", "-p", str(kid)],
                       capture_output=True, text=True).stdout.strip()
    m = int(o or 0)
    if m > 1:
        masters.append(m)
    ok = check("%s: the session is up" % n, r.returncode == 0 and kid > 1 and
               m > 1 and until(lambda: rec(n) and files(n)[1]), r.stderr)
    return (m, kid) if ok else (0, 0)


def finish(m):
    """SIGKILL, unless it ended by itself meanwhile"""
    try:
        if alive(m):
            os.kill(m, signal.SIGKILL)
    except ProcessLookupError:
        pass


def end(n, m):
    dch("-k", n)
    finish(m)       # its socket is gone: -k cannot find it


def signalled(n, m, what, sig, before):
    """Signal the held child, let it go, look at the session."""
    pid = until(lambda: held("%s.%d." % (what, m)))
    if not check("%s %s: the child is held in its fork" % (what, sig.name),
                 pid > 1, os.listdir(FH)):
        free("." + what)
        return
    if what == "pty":   # armed again, so the session outlives this child
        r = dch("--respawn", n, "--", PROG)
        check("pty %s: armed again" % sig.name, r.returncode == 0, r.stderr)
    os.kill(pid, sig)
    free("." + what)
    row = "%s %s: " % (what, sig.name)
    check(row + "the child ends of it, before its exec",
          until(lambda: not alive(pid)) and not given(pid), given(pid))
    os.remove(os.path.join(FH, "%s.%d.%d" % (what, m, pid)))
    if what == "pty":
        check(row + "the session runs its next program",
              until(lambda: cmd(n).get("pid", pid) != pid), cmd(n))
    now = files(n)
    check(row + "the socket is the master's still", now[0] == before[0],
          (before, now))
    check(row + "so are the sidecars", now[1] == before[1], (before, now))
    check(row + "the record has no end", rec(n) and not rec(n)["ended"],
          rec(n))
    check(row + "the master serves", alive(m) and cmd(n).get("pid", 0) > 1)


def test_questions(lib):
    n = "qs"
    m, _ = spawn(n, lib, tick="300")
    if not m:
        return
    before = files(n)
    for sig in (signal.SIGTERM, signal.SIGINT):
        hold(".fork")
        signalled(n, m, "fork", sig, before)
    end(n, m)


def test_relaunch(lib):
    n = "pt"
    m, kid = spawn(n, lib)
    if not m:
        return
    before = files(n)
    for sig in (signal.SIGTERM, signal.SIGINT):
        hold(".pty")
        dch("--respawn", n, "--", PROG)
        old = cmd(n).get("pid", 0)
        if not check("pty %s: a program to replace" % sig.name, old > 1):
            free(".pty")
            break
        os.kill(old, signal.SIGKILL)
        signalled(n, m, "pty", sig, before)
    end(n, m)


def test_given(lib):
    """What the programs start with: as before #984."""
    n = "gv"
    m, kid = spawn(n, lib, tick="300")
    if not m:
        return
    none = "blocked; ignored"
    check("a new program: nothing blocked or ignored",
          until(lambda: given(kid)) == none, given(kid))
    dch("--respawn", n, "--", PROG)
    os.kill(kid, signal.SIGKILL)
    new = until(lambda: cmd(n).get("pid", kid) not in (0, kid) and
                cmd(n)["pid"])
    check("a relaunched one: the same", until(lambda: given(new)) == none,
          given(new))
    hold(".fork")
    pid = until(lambda: held("fork.%d." % m))
    free(".fork")
    want = "blocked; ignored HUP PIPE TTIN TTOU XFSZ"
    check("the questions run: nothing blocked, the master's ignored ones",
          pid and until(lambda: given(pid)) == want, given(pid))
    end(n, m)
    # a cold start leaves the caller's ignored SIGTERM to the program
    m, kid = spawn("ig", lib, preexec_fn=lambda: signal.signal(
        signal.SIGTERM, signal.SIG_IGN))
    if m:
        check("a caller's ignored SIGTERM stays ignored in the program",
              until(lambda: given(kid)) == none + " TERM", given(kid))
        end("ig", m)


def test_parent(lib):
    n = "pa"
    m, kid = spawn(n, lib)
    if not m:
        return
    hold("-parent.pty")
    dch("--respawn", n, "--", PROG)
    os.kill(kid, signal.SIGKILL)
    pid = until(lambda: held("parent.pty."))
    check("the master is held in its fork", pid == m, (pid, m))
    if pid == m:
        os.kill(m, signal.SIGTERM)
    free("-parent.pty")
    check("SIGTERM to the master there: it ends right after",
          until(lambda: not alive(m), 10))
    # macOS keeps no sender for a signal that was held: "signal 15" alone
    check("...its record names the signal",
          str(rec(n).get("end")).startswith("signal 15"), rec(n).get("end"))
    check("...and its files are gone", files(n) == (0, set()), files(n))


def main():
    # a shell's background job starts with these ignored, and the master would
    # hand that on to the programs the rows look at
    signal.signal(signal.SIGINT, signal.default_int_handler)
    signal.signal(signal.SIGQUIT, signal.SIG_DFL)
    os.makedirs(ENV["HOME"])
    os.makedirs(FH)
    try:
        lib, why = shim()
        if not lib:
            print("  skip signals between the master's fork and exec (%s)" %
                  why)
            return 0
        test_questions(lib)
        test_relaunch(lib)
        test_given(lib)
        test_parent(lib)
    finally:
        for m in masters:   # what a row that raised left
            finish(m)
        shutil.rmtree(T, ignore_errors=True)
    print("FAIL: %d check(s)" % fails[0] if fails[0] else "PASS")
    return 1 if fails[0] else 0


if __name__ == "__main__":
    sys.exit(main())
