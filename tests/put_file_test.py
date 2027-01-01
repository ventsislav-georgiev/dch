"""`dch --put-file [<host>] <name> --json < file` (#967): a file into a new
private folder of the temporary folder, its path back.

Here: sizes, names, modes under two umasks, the parent folder that is not
dch's, the 7-day sweep and what it leaves alone, the 256 MiB limit, the lock,
a signal and an error while it writes. Then ctl: the same file, the refused
requests, a cut at each stage, silence, two at once, the log. Then the
client: the wire form, what it refuses before it dials, an older host.

Every run has a TMPDIR of its own inside the test's folder.

Run:  python3 tests/put_file_test.py        (uses ./dch)
"""
import isolate  # noqa: F401  first (#930)
import fcntl
import stat
import threading
import serve_lib as lib
from serve_lib import *
from remote_client_test import Fake

MAX = 32 << 20
ALL = 256 << 20
DAY = 86400
USAGE = "dch: usage: dch --put-file [<host>] <name> --json < file\n"
BAD_NAMES = ["", ".", "..", "-x", "a/b", "/abs", "../x", "a\nb", "a\x1bb",
             "a\x7fb", "a\u0085b", "a\u061cb", "a\u200eb", "a\u200fb",
             "a\u202ab", "a\u202eb", "a\u2066b", "a\u2069b", "a\u2028b",
             "a\u2029b", "x" * 256, "\u00e9" * 128, b"a\xffb"]
NAMES = ["a b", "it's \"q\" $(x)", "h:n", "caf\u00e9.txt", "x" * 255, ".part",
         ".env"]


def main():
    L = lib.setup()
    tmp, env, benv, check, ts, serve, stop, text, conn, send, frame = (
        L[k] for k in ("tmp", "env", "benv", "check", "ts", "serve", "stop",
                       "text", "conn", "send", "frame"))
    count = [0]

    def place(make=True):
        """A new TMPDIR and the parent folder dch uses in it."""
        count[0] += 1
        d = os.path.join(tmp, "t%d" % count[0])
        os.makedirs(d)
        p = os.path.join(d, "dch-files-%d" % os.getuid())
        if make:
            os.mkdir(p)
            os.chmod(p, 0o700)
        return d, p

    def start(d, *a, stdin=subprocess.PIPE, um=0o022, **kw):
        return subprocess.Popen(
            [DCH] + list(a), env=dict(env, TMPDIR=d, **kw), stdin=stdin,
            stdout=subprocess.PIPE, stderr=subprocess.PIPE,
            preexec_fn=lambda: os.umask(um))

    def end(p, data=None, secs=60):
        try:
            out, err = p.communicate(data, timeout=secs)
        except subprocess.TimeoutExpired:
            p.kill()
            out, err = p.communicate()
            return {"bad": "hung"}
        try:
            o = json.loads(out)
        except ValueError:
            return {"bad": (p.returncode, out[:200], err[:300])}
        if out.count(b"\n") != 1 or err or \
                p.returncode != (0 if o.get("ok") else 1):
            return {"bad": (p.returncode, o, err[:300])}
        return o

    def put(d, name="f.txt", data=b"x", **kw):
        return end(start(d, "--put-file", name, "--json", **kw), data)

    def tree(p):
        return sorted(os.path.relpath(os.path.join(r, x), p)
                      for r, ds, fs in os.walk(p) for x in ds + fs)

    def good(o, p, name, data):
        """o is the answer for data as name in a new folder of p."""
        q = o.get("path", "")
        f = os.path.dirname(q)
        if o != {"schema": 1, "ok": True, "path": q, "size": len(data)} or \
                os.path.dirname(f) != os.path.realpath(p) or \
                not re.fullmatch("[0-9a-f]{32}", os.path.basename(f)) or \
                os.listdir(f) != [os.path.basename(q)] or \
                os.path.basename(q) != name:
            return False
        with open(q, "rb") as h:
            return h.read() == data and \
                stat.S_IMODE(os.stat(q).st_mode) == 0o600 and \
                stat.S_IMODE(os.stat(f).st_mode) == 0o700

    def folder(p, i, files=(), age=0):
        """A folder of dch's shape, its files (name, size), age in days."""
        f = os.path.join(p, "%032x" % i)
        os.mkdir(f, 0o700)
        for n, size in files:
            with open(os.path.join(f, n), "wb") as h:
                h.truncate(size)
        t = time.time() - age * DAY
        for n, size in files:
            os.utime(os.path.join(f, n), (t, t))
        os.utime(f, (t, t))
        return f

    def stopped(p):
        fin = time.time() + 20
        while time.time() < fin:
            pid, st = os.waitpid(p.pid, os.WNOHANG | os.WUNTRACED)
            if pid:
                return os.WIFSTOPPED(st)
            time.sleep(0.01)
        return False

    try:
        # --- sizes ------------------------------------------------------
        d, p = place(make=False)
        blob = os.urandom(1 << 20)
        for what, data in (("1 byte", b"\0"), ("1 MiB with NULs", blob),
                           ("32 MiB", blob * 32)):
            o = put(d, "b.bin", data)
            check("%s: whole, 0600 in a 0700 folder" % what,
                  good(o, p, "b.bin", data), o)
        check("the parent is made 0700",
              stat.S_IMODE(os.stat(p).st_mode) == 0o700)
        d, p = place(make=False)
        for data, code in ((b"", "empty"), (blob * 32 + b"x", "too_large")):
            o = put(d, data=data)
            check("%s: nothing made" % code, o.get("code") == code and
                  o["ok"] is False and not os.path.exists(p), o)
        for ln in ("2", "4", "03", ""):
            o = put(d, data=b"abc", DCH_STDIN_LEN=ln)
            check("DCH_STDIN_LEN=%r with 3 bytes: cut, nothing made" % ln,
                  o.get("code") == "cut" and not os.path.exists(p), o)
        o = put(d, data=b"abc", DCH_STDIN_LEN="3")
        check("DCH_STDIN_LEN that fits: put", good(o, p, "f.txt", b"abc"), o)

        # --- names --------------------------------------------------------
        d, p = place()
        for n in NAMES:
            o = put(d, n, b"n")
            check("the name %.30r" % n, good(o, p, n, b"n"), o)
        a, b = put(d, "same", b"1"), put(d, "same", b"2")
        check("one name twice: two paths, both there",
              good(a, p, "same", b"1") and good(b, p, "same", b"2") and
              a["path"] != b["path"], (a, b))
        d, p = place(make=False)
        words = [[n, "--json"] for n in BAD_NAMES] + [
            ["h", n, "--json"] for n in ("a/b", "-x", "")] + [
            [], ["--json"], ["a"], ["h", "a"], ["h", "a", "b", "--json"],
            ["a", "--json", "--json"], ["h:x", "a", "--json"],
            ["", "a", "--json"], ["-h", "a", "--json"]]
        for w in words:
            # stdin stays open: a dch that reads it first hangs
            r = start(d, "--put-file", *w)
            try:
                rc = r.wait(20)
            except subprocess.TimeoutExpired:
                r.kill()
                rc = r.wait()
            out, err = r.communicate()
            check("usage before stdin is read: %.50r" % (w,), rc == 1 and
                  not out and err.decode() == USAGE and not os.path.exists(p),
                  (rc, out, err))
        for w in (["--host", "h"], ["--cwd", tmp]):
            r = start(d, *w, "--put-file", "a", "--json")
            out, err = r.communicate(b"x", timeout=20)
            check("with %s: usage" % w[0], r.returncode == 1 and not out and
                  err.decode() == USAGE and not os.path.exists(p), (out, err))

        # --- umasks -------------------------------------------------------
        for um in (0, 0o077, 0o777):
            d, p = place(make=False)
            o = put(d, um=um)
            check("umask %03o: 0600 and 0700, both folders" % um,
                  good(o, p, "f.txt", b"x") and
                  stat.S_IMODE(os.stat(p).st_mode) == 0o700, o)

        # --- a parent that is not dch's -----------------------------------
        for what in ("a link to a folder", "a file", "mode 0755",
                     "mode 01700", "a dead link"):
            d, p = place(make=False)
            other = os.path.join(d, "other")
            os.mkdir(other, 0o700)
            if what == "a file":
                open(p, "w").close()
            elif "link" in what:
                os.symlink(other if "folder" in what else other + "x", p)
            else:
                os.mkdir(p)
                os.chmod(p, 0o755 if "755" in what else 0o1700)
            was = tree(d)
            o = put(d)
            check("the parent is %s: no_permission, nothing written" % what,
                  o.get("code") == "no_permission" and tree(d) == was,
                  (o, tree(d)))
        d, p = place()
        o = put(os.path.join(d, "gone"))
        check("a TMPDIR that is not there: error", o.get("code") == "error",
              o)
        # relative or unset: the user's own folder, so nothing may be written
        # outside tmp here; the refusal names the place
        if sys.platform == "darwin":
            prof = "(version 1)(allow default)(deny file-write* " \
                "(require-not (subpath \"%s\")))" % tmp
            want = os.confstr(65537).rstrip("/")
            for what, t in (("relative", "rel"), ("empty", ""),
                            ("unset", None)):
                e = dict(env)
                e.pop("TMPDIR", None)
                if t is not None:
                    e["TMPDIR"] = t
                cwd = os.path.join(tmp, "cwd")
                os.makedirs(os.path.join(cwd, "rel"), exist_ok=True)
                r = subprocess.run(["/usr/bin/sandbox-exec", "-p", prof, DCH,
                                    "--put-file", "f", "--json"], env=e,
                                   input=b"x", capture_output=True, cwd=cwd,
                                   timeout=30)
                check("TMPDIR %s: the user's temporary folder (denied here)"
                      % what, r.returncode == 1 and
                      b"no_permission" in r.stdout and
                      (want + "/").encode() in r.stdout and
                      tree(cwd) == ["rel"], r)

        # --- the sweep ------------------------------------------------------
        d, p = place()
        gone = [folder(p, 1, [("a", 5)], 7.1), folder(p, 2, (), 8),
                folder(p, 3, [(".part", 5)], 30)]
        keep = [folder(p, 4, [("a", 5)], 6.9), folder(p, 5, (), 1),
                folder(p, 6, [("a", 1), ("b", 1)], 30)]
        outside = os.path.join(d, "outside")
        os.mkdir(outside)
        with open(os.path.join(outside, "f"), "w") as f:
            f.write("mine")
        old = time.time() - 30 * DAY
        f = folder(p, 7)
        os.mkdir(os.path.join(f, "sub"))
        keep.append(f)
        f = folder(p, 8)
        os.symlink(os.path.join(outside, "f"), os.path.join(f, "ln"))
        keep.append(f)
        for n in ("A" * 32, "a" * 31, "a" * 33, "notes"):
            f = os.path.join(p, n)
            os.mkdir(f, 0o700)
            open(os.path.join(f, "a"), "w").close()
            os.utime(os.path.join(f, "a"), (old, old))
            keep.append(f)
        # an old one whose file was written again since
        f = folder(p, 11, [("a", 5)], 30)
        os.utime(os.path.join(f, "a"), (old, time.time() - 6.9 * DAY))
        keep.append(f)
        for f in keep[3:]:
            os.utime(f, (old, old))
        was = {f: tree(f) for f in keep}
        os.utime(outside, (old, old))
        link = os.path.join(p, "%032x" % 9)
        os.symlink(outside, link)
        lone = os.path.join(p, "%032x" % 10)
        open(lone, "w").close()
        os.utime(lone, (old, old))
        o = put(d)
        check("a put beside old folders", good(o, p, "f.txt", b"x"), o)
        check("the old ones with one file or none are gone",
              not [f for f in gone if os.path.lexists(f)], tree(p))
        check("young, two files, a folder, a link, a wrong name, a file "
              "changed since: kept, with all in them",
              was == {f: tree(f) for f in keep if os.path.lexists(f)},
              tree(p))
        check("a link and a file named like a folder: kept, not followed",
              os.path.islink(link) and os.path.isfile(lone) and
              text(os.path.join(outside, "f")) == "mine", tree(d))

        # --- the limit -----------------------------------------------------
        for size, over in ((ALL - 5000, 0), (ALL - 4999, 1)):
            d, p = place()
            folder(p, 1, [("a", size)])
            o = put(d, data=b"y" * 5000)
            check("%d byte over 256 MiB in all: %s" % (over, "full" if over
                                                       else "put"),
                  o.get("code") == "full" and len(tree(p)) == 2 if over else
                  good(o, p, "f.txt", b"y" * 5000), o)
        d, p = place()
        folder(p, 1, [("a", ALL - 8192)])
        folder(p, 2, [("a", 1)])
        a, b = put(d), put(d)
        check("a small file counts for 4 KiB", a.get("ok") and
              b.get("code") == "full", (a, b))
        d, p = place()
        folder(p, 1, [("a", ALL)], 8)
        o = put(d)
        check("a swept file is not counted", good(o, p, "f.txt", b"x"), o)

        # --- the lock; a stop while it writes ------------------------------
        d, p = place()
        folder(p, 1, [("a", ALL - 4096)])
        one = start(d, "--put-file", "one", "--json", DCH_TEST_PUT_STOP="1")
        one.stdin.write(b"1")
        one.stdin.close()
        one.stdin = None
        at = stopped(one)
        two = start(d, "--put-file", "two", "--json")
        two.stdin.write(b"2")
        two.stdin.close()
        two.stdin = None
        time.sleep(0.5)
        waits = two.poll() is None
        part = [x for x in tree(p) if x.endswith("/.part")]
        os.kill(one.pid, signal.SIGCONT)
        a, b = end(one), end(two)
        check("two at once at the limit: the second waits, then full",
              at and waits and a.get("ok") and b.get("code") == "full",
              (at, waits, a, b))
        check("until it is whole its name is .part", len(part) == 1, part)
        d, p = place()
        h = os.open(p, os.O_RDONLY)
        fcntl.flock(h, fcntl.LOCK_EX)
        t = time.time()
        o = put(d, DCH_PUT_LOCK_MS="700")
        t = time.time() - t
        check("the lock held elsewhere: busy at the limit, nothing made",
              o.get("code") == "busy" and not tree(p) and 0.6 < t < 10, (o, t))
        r = start(d, "--put-file", "w", "--json")
        r.stdin.write(b"1")
        r.stdin.close()
        r.stdin = None
        time.sleep(0.7)
        r.send_signal(signal.SIGTERM)
        check("SIGTERM while it waits for the lock: ends by it",
              r.wait(8) == -signal.SIGTERM and not tree(p), r.returncode)
        os.close(h)
        for size in (1, 3 << 20):
            for sig in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP):
                r = start(d, "--put-file", "w", "--json",
                          DCH_TEST_PUT_STOP="1")
                r.stdin.write(b"z" * size)
                r.stdin.close()
                r.stdin = None
                at, was = stopped(r), tree(p)
                r.send_signal(sig)
                os.kill(r.pid, signal.SIGCONT)
                out, err = r.communicate(timeout=20)
                check("%s after a write, %d bytes: ends by it, nothing left"
                      % (sig.name, size), at and len(was) == 2 and
                      r.returncode == -sig and not out and not tree(p),
                      (at, was, r.returncode, out, err, tree(p)))
        a, b = os.pipe()
        os.close(a)
        for what, sh in (("closed", 'exec "$0" "$@" >&-'),
                         ("a pipe nobody reads",
                          'trap "" PIPE; exec "$0" "$@"')):
            r = subprocess.run(["/bin/sh", "-c", sh, DCH, "--put-file", "w",
                                "--json"], env=dict(env, TMPDIR=d), input=b"z",
                               stdout=b, stderr=subprocess.PIPE, timeout=30)
            check("stdout is %s: exit 1, said, nothing left" % what,
                  r.returncode == 1 and b"could not be written" in r.stderr and
                  not tree(p), (r, tree(p)))
        os.close(b)
        r = start(d, "--put-file", "w", "--json", DCH_TEST_PUT_STOP="1")
        r.stdin.write(b"z")
        r.stdin.close()
        r.stdin = None
        stopped(r)
        for x in tree(p):
            if x.endswith("/.part"):
                os.unlink(os.path.join(p, x))
        os.kill(r.pid, signal.SIGCONT)
        o = end(r)
        check("an error on the way: said, its folder gone",
              o.get("code") == "error" and not tree(p), (o, tree(p)))

        # --- over ctl -------------------------------------------------------
        ts()
        d, p = place(make=False)
        senv = dict(benv, TMPDIR=d, DCH_TEST_PUT_STOP="1")
        sp, port, log = serve(e=senv)
        check("the first log line lists ctl-put", "ctl-manage, ctl-put, "
              "ctl-revive-model" in text(log), text(log))

        def ask(s, size, *w):
            send(s, 0x30, dict({"argv": ["--put-file"] + list(w)},
                               **({} if size is None else {"stdin": size})))

        def tx(s, data):
            for k in range(0, len(data), 65536):
                send(s, 0x38, data[k:k + 65536])

        def fin(s):
            out = b""
            s.settimeout(60)
            try:
                while True:
                    t, pl = frame(s)
                    if t == 0x31:
                        out += pl
                    elif t in (0x13, 0x33):
                        return json.loads(pl), json.loads(out or b"{}")
            except (EOFError, OSError, ValueError) as x:
                return {"lost": str(x)}, {}

        s = conn(port)
        for what, data in (("1 byte", b"\0"), ("32 MiB", blob * 32)):
            ask(s, len(data), "SECRET-name", "--json")
            tx(s, data)
            r = fin(s)
            check("ctl, no --allow-create, %s: whole" % what,
                  r[0] == {"exit": 0} and good(r[1], p, "SECRET-name", data),
                  r)
        s.close()
        was = tree(p)
        ran = text(log).count("(pid")
        for size, w in [(None, ["SECRET", "--json"]),
                        (0, ["SECRET", "--json"]),
                        (-1, ["SECRET", "--json"]),
                        (MAX + 1, ["SECRET", "--json"]),
                        (1, ["q", "SECRET", "--json"]),
                        (1, ["127.0.0.1", "SECRET", "--json"]),
                        (1, ["SECRET"]), (1, ["--json"]),
                        (1, ["SECRET", "--json", "--json"]),
                        (1, ["SECRET", "--json", "--host"]),
                        (1, ["-SECRET", "--json"])] + [
                (1, [n, "--json"]) for n in BAD_NAMES if type(n) is str]:
            s = conn(port)
            ask(s, size, *w)
            r = fin(s)
            check("ctl refuses N %s, %.40r" % (size, w), r[0].get("message")
                  and "is not allowed" not in r[0]["message"], r)
            s.close()
        check("...and none of them ran", text(log).count("(pid") == ran and
              tree(p) == was, text(log)[-500:])
        for size, sent in ((MAX, 0), (MAX, 20 << 20), (70000, 69999)):
            for how in ("cancel", "close"):
                mark = len(text(log))
                s = conn(port)
                ask(s, size, "SECRET", "--json")
                tx(s, (blob * 20)[:sent])
                if how == "cancel":
                    send(s, 0x34)
                    r = fin(s)
                s.close()
                fend = time.time() + 20
                while time.time() < fend and "ctl done" not in \
                        text(log)[mark:]:
                    time.sleep(0.05)
                check("%s after %d of %d bytes: nothing left" % (
                    how, sent, size), "ctl done" in text(log)[mark:] and
                    tree(p) == was and (how == "close" or r[0] == {
                        "exit": 2, "why": "cancel"}), text(log)[mark:])
        two = [conn(port), conn(port)]
        for k, s in enumerate(two):
            ask(s, 200000, "SECRET%d" % k, "--json")
            tx(s, b"%d" % k * 100000)
        for k, s in enumerate(two):
            tx(s, b"%d" % k * 100000)
        r = [fin(s) for s in two]
        check("two transfers at once: both whole", all(
            good(r[k][1], p, "SECRET%d" % k, b"%d" % k * 200000)
            for k in (0, 1)), r)
        for s in two:
            s.close()
        check("the log has the verb and N, no name", "ctl --put-file  (stdin "
              "200000)" in text(log) and "SECRET" not in text(log),
              text(log)[-800:])

        # serve keeps nothing of a transfer, however many one connection
        # brings (ASan holds what is freed)
        if not os.environ.get("DCH_TEST_NO_BUDGET"):
            s, kb, ok = conn(port), [], True
            for k in range(5):
                ask(s, 32 << 20, "again", "--json")
                tx(s, blob * 32)
                r = fin(s)
                ok = ok and good(r[1], p, "again", blob * 32)
                shutil.rmtree(os.path.dirname(r[1]["path"]))
                # the connection's process, a child of sp
                ps = subprocess.run(["ps", "-axo", "ppid=,rss="],
                                    capture_output=True, text=True).stdout
                kb.append(max([int(x.split()[1]) for x in ps.splitlines()
                               if x.split()[0] == str(sp.pid)] or [0]))
            check("five times 32 MiB on one connection: serve's memory does "
                  "not grow", ok and kb[0] and
                  kb[-1] - kb[0] < 32 << 10, kb)
            s.close()

        # --- the client -----------------------------------------------------
        H = ["--hosts", "q=127.0.0.1:%d" % port]
        cd, cp = place(make=False)
        for w in (["q", "h:n", "--json"], ["--json", "q", "h:n"]):
            o = end(start(cd, *H, "--put-file", *w), blob * 32)
            check("the client, %s: 32 MiB on the host, none here" % w,
                  good(o, p, "h:n", blob * 32) and not os.path.exists(cp), o)
        o = end(start(cd, *H, "--put-file", "here", "--json"), b"x")
        check("--hosts and no host: this machine", good(o, cp, "here", b"x"),
              o)
        stop(sp)
        sp, port, log = serve(e=dict(benv, TMPDIR=d,
                                     DCH_CTL_STDIN_MS="1500"))
        was = tree(p)
        s = conn(port)
        ask(s, 70000, "SECRET", "--json")
        tx(s, b"x" * 69999)
        r = fin(s)
        check("a client that goes silent: timeout, nothing left",
              r[0] == {"exit": 2, "why": "timeout"} and tree(p) == was, r)
        s.close()
        stop(sp)

        # --- a slow link, a verb slow to take its bytes ---------------------
        sp, port, log = serve(e=dict(benv, TMPDIR=d))
        ls = socket.socket()
        ls.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 32768)
        ls.bind(("127.0.0.1", 0))
        ls.listen(1)

        def back(a, b):
            try:
                while True:
                    x = b.recv(65536)
                    if not x:
                        return
                    a.sendall(x)
            except OSError:
                pass

        def slow():
            """About 4 MiB/s towards the host."""
            a, _ = ls.accept()
            b = socket.create_connection(("127.0.0.1", port))
            threading.Thread(target=back, args=(a, b), daemon=True).start()
            try:
                while True:
                    x = a.recv(65536)
                    if not x:
                        break
                    b.sendall(x)
                    time.sleep(len(x) / (4 << 20))
            except OSError:
                pass
            b.close()
        threading.Thread(target=slow, daemon=True).start()
        t = time.time()
        # the client gives up after 100 ms and RM_ATTACH_MS with no progress
        o = end(start(cd, "--hosts", "q=127.0.0.1:%d" % ls.getsockname()[1],
                      "--put-file", "q", "slow", "--json",
                      DCH_CTL_TIMEOUT_MS="100"), blob * 32)
        t = time.time() - t
        check("32 MiB on a slow link: whole, though it takes longer than the "
              "client waits without progress", t > 6 and
              good(o, p, "slow", blob * 32), (t, o))
        ls.close()
        stop(sp)
        sb = os.path.join(tmp, "stand")
        os.makedirs(sb)
        with open(os.path.join(sb, "dch"), "w") as h:
            h.write("#!/bin/sh\ncase \"$2\" in late) sleep 3; cat | wc -c;; "
                    "*) exec sleep 60;; esac\n")
        os.chmod(os.path.join(sb, "dch"), 0o755)
        sp, port, log = serve(e=dict(benv, TMPDIR=d, PATH=sb + ":" +
                                     benv["PATH"]), argv0="dch")
        s = conn(port)
        ask(s, MAX, "late", "--json")
        tx(s, blob * 32)
        r = fin(s)
        check("a verb that takes nothing for 3 s: 32 MiB are held for it",
              r == ({"exit": 0}, MAX), r)
        send(s, 0x30, {"argv": ["--follow", "idle"]})
        ask(s, 1 << 20, "x", "--json")
        tx(s, blob)
        r = fin(s)
        time.sleep(0.5)
        send(s, 0x34)
        r2 = fin(s)
        check("busy with 1 MiB: dropped, the running verb goes on",
              r[0].get("code") == "busy" and
              r2[0] == {"exit": 2, "why": "cancel"}, (r, r2))
        s.close()
        stop(sp)
        ops = ["ctl", "ctl-cancel", "ctl-files", "ctl-interrupt",
               "ctl-manage", "ctl-put", "ctl-revive-model", "ctl-say-stdin",
               "ctl-stdin", "ctl-tail",
               "ctl-tell", "watch", "xray", "xray-recent"]
        f = Fake("ctldrop", ops=ops)
        H = ["--hosts", "q=127.0.0.1:%d" % f.port]
        for data, code in ((b"", "empty"), (blob * 32 + b"x", "too_large")):
            o = end(start(cd, *H, "--put-file", "q", "n", "--json"), data)
            check("the client, %s: said here, the host not dialled" % code,
                  o.get("code") == code and not f.conns, (o, f.conns))
        r = start(cd, *H, "--put-file", "q", "n", "--json")
        out, err = r.communicate(b"y" * 65537, timeout=30)
        check("sent without the host, \"stdin\":N and 0x38s; a lost link is "
              "exit 7", r.returncode == 7 and
              [json.loads(x) for x in f.bodies] == [{
                  "argv": ["--put-file", "n", "--json"], "stdin": 65537}],
              (r.returncode, out, err, f.bodies))
        f.close()
        f = Fake("ctldrop", ops=[x for x in ops if x != "ctl-put"])
        r = start(cd, "--hosts", "q=127.0.0.1:%d" % f.port, "--put-file", "q",
                  "n", "--json")
        out, err = r.communicate(b"y", timeout=30)
        check("an older host: exit 6, nothing sent", r.returncode == 6 and
              not f.bodies and not out and err == b"dch: q: does not support "
              b"--put-file (needs dch serve 1.310.0+)\n",
              (r.returncode, err, f.bodies))
        f.close()
    finally:
        lib.cleanup(L)
    lib.verdict(L)


if __name__ == "__main__":
    main()
