"""dch --list-dirs [<path>] --json (#987): the folders in one folder, here and
over a loopback dch serve.

The path's forms and the wrong ones; links; the names left out, counted and
cut; each code; a reader that hangs (it waits while a file of
$DCH_TEST_DIRS_HANG is there: "open" before it opens the folder, "stat" before
it looks at a link) and what it holds; the four readers at once. Then ctl:
only with --allow-create, the refused requests, the log, a hang beside other
requests, and the client with an older host.

Run:  python3 tests/list_dirs_test.py        (uses ./dch)
"""
import isolate  # noqa: F401  first (#930)
import threading
import serve_lib as lib
from serve_lib import *
from remote_client_test import Fake

MARK = "zqmark"
BAD = [[], ["/"], [MARK, "--json"], ["./" + MARK, "--json"],
       ["../" + MARK, "--json"], ["~" + MARK, "--json"],
       ["~%s/x" % MARK, "--json"], ["", "--json"],
       ["/" + MARK, "/tmp", "--json"], ["/tmp", "/" + MARK, "--json"],
       ["/" + MARK, "--json", "--json"], ["--json", "--json"],
       ["-" + MARK, "--json"], ["--" + MARK, "--json"], ["-f", "--json"],
       ["--", "/" + MARK, "--json"], ["--all", "--json"],
       ["/%s\tb" % MARK, "--json"], ["/%s\u0085b" % MARK, "--json"],
       ["/%s\u202eb" % MARK, "--json"], ["/" + MARK + "x" * 4096, "--json"]]


def alive(pid):
    r = subprocess.run(["ps", "-o", "stat=", "-p", str(pid)],
                       capture_output=True, text=True)
    return bool(r.stdout.strip()) and "Z" not in r.stdout


def until(fn, secs=10):
    end = time.time() + secs
    while time.time() < end:
        if fn():
            return True
        time.sleep(0.05)
    return bool(fn())


def main():
    L = lib.setup()
    tmp, env, benv, check, ts, serve, stop, text, ctl1 = (
        L[k] for k in ("tmp", "env", "benv", "check", "ts", "serve", "stop",
                       "text", "ctl1"))
    home = env["HOME"]
    top = os.path.join(tmp, "top")
    hang = os.path.join(tmp, "hang")
    os.makedirs(hang)
    henv = dict(env, DCH_TEST_DIRS_HANG=hang)
    readers = []

    def P(*a):
        return os.path.join(top, *a)

    def mk(*a):
        os.makedirs(P(*a), exist_ok=True)
        return P(*a)

    def put(p):
        with open(p, "wb"):
            pass
        return p

    def dch(*a, e=env, timeout=30, **kw):
        return subprocess.run([DCH] + list(a), env=e, text=True,
                              capture_output=True, timeout=timeout, **kw)

    def answer(r):
        try:
            o = json.loads(r.stdout)
        except ValueError:
            return {"bad": (r.returncode, r.stdout[:200], r.stderr)}
        if r.stdout.count("\n") != 1 or r.stderr or \
                r.returncode != (0 if o.get("ok") else 1):
            return {"bad": (r.returncode, o, r.stderr)}
        return o

    def get(*a, e=env):
        return answer(dch("--list-dirs", *a, "--json", e=e))

    def ok(what, a, dirs, path, more=False, skipped=0, e=env):
        o = get(*a, e=e)
        up = None if path == "/" else os.path.dirname(path)
        check(what, o == {"schema": 1, "ok": True, "path": path,
                          "parent": up, "dirs": dirs, "more": more,
                          "skipped": skipped}, repr(o)[:600])
        return o

    def no(what, a, code, e=env):
        o = get(*a, e=e)
        check("%s: %s" % (what, code), sorted(o) ==
              ["code", "message", "ok", "schema"] and o["schema"] == 1 and
              o["ok"] is False and o["code"] == code and o["message"],
              repr(o)[:400])

    def start(path, ms, e=henv, shut=()):
        """--list-dirs in the background, started with the descriptors
        shut closed: (it, its reader's pid)"""
        p = subprocess.Popen([DCH, "--list-dirs", path, "--json"],
                             env=dict(e, DCH_DIRS_MS=str(ms)), text=True,
                             stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                             preexec_fn=lambda: [os.close(f) for f in shut])
        kid = []

        def found():
            r = subprocess.run(["pgrep", "-P", str(p.pid)],
                               capture_output=True, text=True)
            kid[:] = r.stdout.split()
            return kid
        until(found)
        pid = int(kid[0]) if kid else 0
        readers.append(pid)
        return p, pid

    def end(p, timeout=15):
        try:
            o, e = p.communicate(timeout=timeout)
        except subprocess.TimeoutExpired:
            p.kill()
            return {"bad": "it waits"}
        return answer(subprocess.CompletedProcess([], p.returncode, o, e))

    try:
        for d in ("b", "a", "Z", "C.app", ".git", ".hid/in", "a/deep"):
            mk(d)
        put(P("file"))
        for d in ("work", "docs", ".ssh"):
            os.makedirs(os.path.join(home, d))
        put(os.path.join(home, "h.txt"))

        # --- the path's forms ---------------------------------------------
        t = time.time()
        o = ok("no path: the home folder", [], ["docs", "work"], home)
        check("...at once", time.time() - t < 3, time.time() - t)
        check("the answer's keys in order", list(o) == [
            "schema", "ok", "path", "parent", "dirs", "more", "skipped"], o)
        ok("~", ["~"], ["docs", "work"], home)
        ok("~/", ["~/"], ["docs", "work"], home)
        ok("~/x", ["~/work"], [], os.path.join(home, "work"))
        ok("absolute, sorted by bytes, no file and no dot name", [top],
           ["C.app", "Z", "a", "b"], top)
        check("--json first", answer(dch("--list-dirs", "--json", top)).get(
            "dirs") == ["C.app", "Z", "a", "b"])
        ok("a path in a dot folder", [P(".hid")], ["in"], P(".hid"))
        ok("//, /./, .. and a last /", [P("a") + "//.././a/"], ["deep"],
           P("a"))
        o = get("/")
        check("/: no parent", o.get("ok") is True and o["path"] == "/" and
              o["parent"] is None and
              "usr" in o["dirs"], repr(o)[:400])
        o = get("/usr")
        check("/usr: its parent is /", o.get("parent") == "/", o)
        no("no HOME", [], "failed",
           {k: v for k, v in env.items() if k != "HOME"})

        for fds in ("<&-", "2>&-", "<&- 2>&-"):
            r = subprocess.run(["/bin/sh", "-c", "\"$0\" --list-dirs --json "
                                + fds, DCH], env=env, text=True,
                               capture_output=True, timeout=30)
            check("run with %s" % fds, answer(r).get("dirs") ==
                  ["docs", "work"], r)

        # --- links ---------------------------------------------------------
        mk("links", "real")
        put(P("links", "f"))
        os.symlink(P("a"), P("links", "lnk"))
        os.symlink("../a/deep", P("links", "Rel"))
        os.symlink(P("file"), P("links", "tofile"))
        os.symlink("nowhere", P("links", "broken"))
        os.symlink("loop", P("links", "loop"))
        os.symlink(P("a"), P("links", ".hid"))
        ok("links to folders are listed, the others not", [P("links")],
           ["Rel", "lnk", "real"], P("links"))
        ok("a link's folder, by its real path", [P("links", "lnk")],
           ["deep"], P("a"))

        # --- names ----------------------------------------------------------
        odd = ['q"uo\\te', "\U0001f600 x", "sp ace", "a:b", "-dash", "~t"]
        for d in odd:
            mk("odd", d)
        ok("a quote, a backslash, an emoji", [P("odd")],
           sorted(odd, key=str.encode), P("odd"))
        for d in odd[:2]:
            ok("...and asked for: %r" % d, [P("odd", d)], [], P("odd", d))
        for d in ("fine", "nl\nx", "esc\x1b[1m", "rtl\u202ex", ".dot\n"):
            mk("ctl", d)
        put(P("ctl", "file\n"))
        os.symlink(P("a"), P("ctl", "link\n"))
        ok("control characters: counted, no file and no dot name with them",
           [P("ctl")], ["fine"], P("ctl"), skipped=4)
        mk("bytes", "fine")
        try:
            os.mkdir(os.fsencode(P("bytes")) + b"/\xff\xfe")
            ok("a name that is not UTF-8: counted", [P("bytes")], ["fine"],
               P("bytes"), skipped=1)
        except OSError:
            print("  skip a name that is not UTF-8: none on this disk")
        os.symlink(P("ctl", "nl\nx"), P("tonl"))
        no("a link to a folder nobody could ask for", [P("tonl")],
           "failed")
        many = ["d%04d" % k for k in range(1001)]
        for d in many[:1000]:
            mk("many", d)
        ok("1000 folders", [P("many")], many[:1000], P("many"))
        mk("many", many[1000])
        ok("1001: the first 1000 of the sorted ones, more", [P("many")],
           many[:1000], P("many"), more=True)
        mk("crowd")
        for k in range(100000):
            os.close(os.open(P("crowd", "f%d" % k), os.O_CREAT, 0o600))
        ok("100000 entries: read to the end", [P("crowd")], [], P("crowd"))
        put(P("crowd", "one"))
        ok("100001: more", [P("crowd")], [], P("crowd"), more=True)

        # --- the codes -----------------------------------------------------
        no("no such folder", [P("none")], "not_found")
        no("a broken link", [P("links", "broken")], "not_found")
        no("a loop", [P("links", "loop")], "not_found")
        no("a name over NAME_MAX", ["/" + "x" * 300], "not_found")
        no("a path over PATH_MAX", ["/" + "x/" * 2047], "not_found")
        no("a file", [P("file")], "not_dir")
        no("a link to a file", [P("links", "tofile")], "not_dir")
        os.mkfifo(P("fifo"))
        no("a fifo", [P("fifo")], "not_dir")
        if os.getuid():
            os.chmod(mk("shut", "in"), 0o700)
            os.chmod(P("shut"), 0)
            no("a folder one may not read", [P("shut")], "no_permission")
            no("...and one in it", [P("shut", "in")], "no_permission")
            os.chmod(P("shut"), 0o700)

        # --- wrong words ---------------------------------------------------
        for a in BAD:
            r = dch("--list-dirs", *a)
            check("usage: %s" % " ".join(map(repr, a))[:60],
                  r.returncode == 1 and not r.stdout and r.stderr ==
                  "dch: usage: dch --list-dirs [<path>] --json, the path "
                  "from / or ~/\n", r)
        r = dch("--cwd", top, "--list-dirs", "--json")
        check("usage: --cwd before it", r.returncode == 1 and
              "usage" in r.stderr and not r.stdout, r)

        # --- a reader that hangs --------------------------------------------
        mk("slow")
        real = ["r%02d" % k for k in range(20)]
        for d in real:
            mk("slow", d)
        for k in range(10):
            os.symlink(P("a"), P("slow", "l%d" % k))
        mk("onlylinks")
        os.symlink(P("a"), P("onlylinks", "l"))
        stat, opened = (os.path.join(hang, x) for x in ("stat", "open"))
        short = dict(henv, DCH_DIRS_MS="700")
        put(stat)
        t = time.time()
        ok("a link that hangs: the real folders, more", [P("slow")], real,
           P("slow"), more=True, e=short)
        took = time.time() - t
        check("...when the time is up", 0.6 < took < 5, took)
        no("nothing but a link that hangs", [P("onlylinks")], "timeout",
           short)
        ok("no link: nothing to hang on", [P("a")], ["deep"], P("a"),
           e=short)
        os.unlink(stat)
        put(opened)
        no("a folder that hangs", [P("slow")], "timeout", short)

        p, pid = start(P("slow"), 700)
        check("the time is up: the answer", end(p).get("code") == "timeout")
        check("...and its reader is stopped", pid and
              until(lambda: not alive(pid)), pid)
        p, pid = start(P("slow"), 60000)
        check("the reader has a session of its own", pid and
              os.getsid(pid) == pid, pid)
        p.kill()
        t = time.time()
        try:
            p.communicate(timeout=10)
        except subprocess.TimeoutExpired:
            pass
        check("a reader left behind: nobody waits for its stdout or stderr",
              time.time() - t < 5 and pid and alive(pid), time.time() - t)
        os.unlink(opened)
        check("...and it ends by itself", until(lambda: not alive(pid)))

        put(opened)
        # two of them without a stdin or stderr: a lock on 0 or 2 counts too
        four = [start(P("a"), 60000, shut=f) for f in ((), (0,), (0, 2), ())]
        t = time.time()
        no("the fifth reader at once", [P("b")], "failed")
        check("...without a wait", time.time() - t < 5)
        four[0][0].kill()
        four[0][0].communicate(timeout=10)
        no("the fifth, one of them left behind", [P("b")], "failed")
        os.kill(four[0][1], signal.SIGKILL)
        until(lambda: not alive(four[0][1]))
        ok("the fifth once one has ended", [P("b")], [], P("b"))
        os.unlink(opened)
        for p, _ in four[1:]:
            check("one of the four, once it goes on",
                  end(p).get("dirs") == ["deep"])
        r = dch("--ls-json")
        check("the lock files are no sessions", json.loads(r.stdout) == [], r)

        # --- over ctl --------------------------------------------------------
        ts()
        p, port, log = serve()
        got = ctl1(port, ["--list-dirs", "/" + MARK, "--json"])
        check("ctl without --allow-create: refused", got == (
            "refused", "--list-dirs is off on this host (needs dch serve "
            "--allow-create)"), got)
        check("...no ctl-dirs in ops, no path in the log",
              "ctl-dirs" not in text(log) and MARK not in text(log),
              text(log))
        stop(p)
        p, port, log = serve("--allow-create", e=dict(
            benv, DCH_TEST_DIRS_HANG=hang, DCH_DIRS_MS="3000"))
        check("with it: ctl-dirs in ops", "ctl-cancel, ctl-dirs, ctl-files"
              in text(log), text(log))
        mk(MARK, "in")

        def wire(*a):
            return ctl1(port, ["--list-dirs"] + list(a))
        got = wire(P(MARK), "--json")
        check("ctl: a folder", got[:3] == ("ran", 0, None) and
              json.loads(got[3])["dirs"] == ["in"], got)
        got = wire("--json")
        check("ctl: the home folder", got[:3] == ("ran", 0, None) and
              json.loads(got[3])["path"] == home, got)
        got = wire(P(MARK, "none"), "--json")
        check("ctl: not_found, exit 1", got[:3] == ("ran", 1, None) and
              json.loads(got[3])["code"] == "not_found", got)
        ran = text(log).count("(pid")
        for a in BAD:
            got = wire(*a)
            check("ctl refuses %s" % " ".join(map(repr, a))[:60],
                  got[0] == "refused" and MARK not in got[1] and
                  got[1] != "--list-dirs is not allowed", got)
        check("...and none of them ran", text(log).count("(pid") == ran)
        check("the log has the verb and no part of a path",
              "ctl --list-dirs  (pid" in text(log) and
              MARK not in text(log) and top not in text(log),
              text(log)[-800:])

        put(stat)
        res = []
        th = threading.Thread(
            target=lambda: res.append(wire(P("slow"), "--json")))
        t = time.time()
        th.start()
        time.sleep(0.5)
        got = wire(P("a"), "--json")
        took = time.time() - t
        check("ctl: another request beside one that hangs", not res and
              got[:2] == ("ran", 0) and took < 2.8, (took, got, res))
        th.join(15)
        took = time.time() - t
        check("ctl: the one that hangs: the real folders, more",
              res and res[0][:3] == ("ran", 0, None) and
              json.loads(res[0][3])["dirs"] == real and
              json.loads(res[0][3])["more"] is True and took < 10,
              (took, res))
        os.unlink(stat)

        # --- the client ------------------------------------------------------
        H = ["--hosts", "q=127.0.0.1:%d" % port]
        o = answer(dch(*H, "--host", "q", "--list-dirs", P("links"),
                       "--json"))
        check("client: the folders there", o.get("dirs") ==
              ["Rel", "lnk", "real"], o)
        o = answer(dch(*H, "--host", "q", "--list-dirs", P("none"),
                       "--json"))
        check("client: a refusal, exit 1", o.get("code") == "not_found", o)
        check("--hosts without --host: this host's", answer(dch(
            *H, "--list-dirs", "--json")).get("path") == home)
        stop(p)
        ops = ["create", "create_group", "ctl", "ctl-cancel", "ctl-dirs",
               "ctl-files", "watch"]
        f = Fake("ctllist", ops=ops)
        H = ["--hosts", "q=127.0.0.1:%d" % f.port, "--host", "q"]
        dch(*H, "--list-dirs", "~/a b", "--json")
        check("client: sent as typed", [json.loads(b) for b in f.bodies] ==
              [{"argv": ["--list-dirs", "~/a b", "--json"]}], f.bodies)
        f.bodies.clear()
        r = dch(*H, "--list-dirs", MARK, "--json")
        check("client: a bad path is refused here, nothing sent",
              r.returncode == 1 and "usage" in r.stderr and not f.bodies,
              (r, f.bodies))
        f.close()
        f = Fake("ctllist", ops=[x for x in ops if x != "ctl-dirs"])
        r = dch("--hosts", "q=127.0.0.1:%d" % f.port, "--host", "q",
                "--list-dirs", "--json")
        check("client: a host without the op: exit 6, nothing sent",
              r.returncode == 6 and not f.bodies and not r.stdout and
              r.stderr == "dch: q: does not support --list-dirs (needs dch "
              "serve 1.317.0+ --allow-create)\n", (r, f.bodies))
        f.close()
        check("no reader is left", until(
            lambda: not any(x and alive(x) for x in readers)), readers)
    finally:
        for x in ("stat", "open"):
            if os.path.exists(os.path.join(hang, x)):
                os.unlink(os.path.join(hang, x))
        lib.cleanup(L)
    lib.verdict(L)


if __name__ == "__main__":
    main()
