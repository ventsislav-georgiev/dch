"""dch --read-file <session> <path> --json (#963): one text file, here and
over a loopback dch serve.

Each code of the answer; the path forms; what is no regular file; the 1 MiB
cut; X-ray's deny list on the path as given, on the real one and on the one of
the opened file; the .md files of a .claude folder; a git worktree; a file or
folder swapped between the check and the open (dch stops itself there:
DCH_TEST_READ_STOP); the folder of a Claude and of a Codex. Then ctl: the same
answers, the refused requests, the largest answer, the log, and the client
with an older host.

Run:  python3 tests/read_file_test.py        (uses ./dch)
"""
import isolate  # noqa: F401  first (#930)
import serve_lib as lib
from serve_lib import *
from remote_client_test import Fake

MIB = 1 << 20
BAD = [["@"], ["@", "a.txt"], ["@", "--json"], ["@", "", "--json"],
       ["@", "a.txt", "b.txt", "--json"], ["@", "-x", "--json"],
       ["@", "a.txt", "--json", "--json"], ["@", "--json", "--json"],
       ["@", "a.txt", "-f", "--json"], ["@", "a.txt", "--all", "--json"],
       ["@", "--", "a.txt", "--json"], ["@", "a\tb", "--json"],
       ["@", "a\u0085b", "--json"], ["@", "a\u202eb", "--json"],
       ["@", "x" * 4097, "--json"], ["@", "\u20ac" * 1366, "--json"], ["--json", "@", "a.txt"]]


def main():
    L = lib.setup()
    tmp, env, benv, check, ts, serve, stop, text, ctl1 = (
        L[k] for k in ("tmp", "env", "benv", "check", "ts", "serve", "stop",
                       "text", "ctl1"))
    home = env["HOME"]
    proj = os.path.join(tmp, "proj")
    out = os.path.join(tmp, "out")

    def put(p, data=b"hello\n"):
        os.makedirs(os.path.dirname(p), exist_ok=True)
        with open(p, "wb") as f:
            f.write(data)
        return p

    def P(*a):
        return os.path.join(proj, *a)

    def dch(*a, e=env, timeout=30):
        return subprocess.run([DCH] + list(a), env=e, text=True,
                              capture_output=True, timeout=timeout)

    def answer(r):
        try:
            o = json.loads(r.stdout)
        except ValueError:
            return {"bad": (r.returncode, r.stdout[:200], r.stderr)}
        if r.stdout.count("\n") != 1 or r.stderr or \
                r.returncode != (0 if o.get("ok") else 1):
            return {"bad": (r.returncode, o, r.stderr)}
        return o

    def get(path, s="rf"):
        return answer(dch("--read-file", s, path, "--json"))

    def ok(what, path, want="hello\n", real=None, s="rf"):
        o = get(path, s)
        check("%s: its text" % what, o.get("ok") is True and
              o.get("text") == want and (real is None or o["path"] == real),
              repr(o)[:400])
        return o

    def no(what, path, code, s="rf"):
        o = get(path, s)
        check("%s: %s" % (what, code), sorted(o) ==
              ["code", "message", "ok", "schema"] and o["schema"] == 1 and
              o["ok"] is False and o["code"] == code and o["message"],
              repr(o)[:400])
        return o

    def spawn(name, cwd, *cmd, e=env):
        return dch("--cwd", cwd, "--spawn", name, "--size", "100x30", "--",
                   *(cmd or ("sleep", "600")), e=e)

    try:
        put(P("a.txt"))
        put(os.path.join(out, "b.txt"), b"outside\n")
        put(os.path.join(home, "n", "h.txt"), b"home\n")
        os.makedirs(P(".git"))
        spawn("rf", proj)

        # --- the path's forms ---------------------------------------------
        o = ok("relative", "a.txt", real=P("a.txt"))
        st = os.stat(P("a.txt"))
        check("the answer's keys, size and mtime", list(o) == [
            "schema", "ok", "path", "size", "mtime", "cut", "text"] and
            (o["schema"], o["size"], o["mtime"], o["cut"]) ==
            (1, 6, int(st.st_mtime), False), o)
        ok("--json first", "a.txt")
        check("--json before the path", answer(dch(
            "--read-file", "rf", "--json", "a.txt")).get("ok") is True)
        ok("absolute, outside the project", os.path.join(out, "b.txt"),
           "outside\n")
        ok("..", "../out/b.txt", "outside\n", os.path.join(out, "b.txt"))
        ok("//, /./ and a last /", ".//./a.txt/", real=P("a.txt"))
        ok("~/", "~/n/h.txt", "home\n", os.path.join(home, "n", "h.txt"))
        no("~name/", "~root/x", "not_found")
        no("~", "~", "not_found")
        put(P("~x"))
        no("a relative ~x", "~x", "not_found")
        ok("...as ./~x", "./~x")
        put(P("-x"))
        ok("./-x", "./-x")
        put(P("a:b.txt"))
        ok("a ':' in the path", "a:b.txt")
        os.symlink(out, P("ln"))
        ok("a symlinked folder", "ln/b.txt", "outside\n",
           os.path.join(out, "b.txt"))
        os.symlink(P("a.txt"), P("ln.txt"))
        ok("a symlink: the file it leads to, by its real path", "ln.txt",
           real=P("a.txt"))

        # --- the codes ----------------------------------------------------
        no("no such file", "none.txt", "not_found")
        no("a file as a folder", "a.txt/x", "not_found")
        os.symlink("loop", P("loop"))
        no("a symlink loop", "loop", "not_found")
        no("a path over PATH_MAX", "x/" * 2048, "not_found")
        no("a name over NAME_MAX", "x" * 300, "not_found")
        no("no such session", "a.txt", "no_session", "gone")
        no("no such session, a secret name", ".env", "no_session", "gone")
        r = dch("--read-file", "zz:gone", "a.txt", "--json")
        check("a host nobody knows: no_session, as --stop-shell",
              r.returncode == 1 and
              json.loads(r.stdout or "{}").get("code") == "no_session", r)
        put(P("shut.txt"))
        os.chmod(P("shut.txt"), 0)
        put(P("shutd", "x.txt"))
        os.chmod(P("shutd"), 0)
        if os.getuid():
            no("a file one may not read", "shut.txt", "no_permission")
            no("a folder one may not enter", "shutd/x.txt", "no_permission")
        os.chmod(P("shutd"), 0o700)
        os.mkfifo(P("fifo"))
        t = time.time()
        no("a fifo", "fifo", "not_regular")
        check("...without a wait", time.time() - t < 10)
        w = subprocess.Popen([sys.executable, "-c", "import sys; "
                              "open(sys.argv[1], \"wb\")", P("fifo")])
        time.sleep(1)
        no("a fifo with a writer", "fifo", "not_regular")
        time.sleep(0.5)
        check("...which does not notice", w.poll() is None)
        w.kill()
        w.wait()
        no("a folder", ".", "not_regular")
        no("/", "/", "not_regular")
        no("a device", "/dev/null", "not_regular")
        no("a name under /dev", "/dev/no-such", "not_regular")
        no("a name under /proc", "/proc/self/environ", "not_regular")
        os.symlink("/dev/null", P("dev"))
        no("a link to a device", "dev", "not_regular")
        if os.path.exists("/proc/self/environ"):
            os.symlink("/proc/self/environ", P("envl"))
            no("a link to /proc/self/environ", "envl", "not_regular")
        put(P("two.txt"))
        os.link(P("two.txt"), P("two2.txt"))
        no("two hard links", "two.txt", "not_regular")

        # --- the text and its cut -----------------------------------------
        def big(what, data, want, cut):
            put(P("big.txt"), data)
            o = get("big.txt")
            check("%s: %d bytes, cut %s" % (what, len(want), cut),
                  o.get("ok") is True and o["text"].encode() == want and
                  o["cut"] is cut and o["size"] == len(data),
                  repr(o)[:300])
        line = b"0123456789abcde\n"
        full = line * (MIB // 16)
        big("empty", b"", b"", False)
        big("no line end", b"abc", b"abc", False)
        big("1 MiB", full, full, False)
        big("1 MiB, no line end", b"x" * MIB, b"x" * MIB, False)
        big("1 MiB + 1", full + b"y", full, True)
        big("1 MiB + 1, its last line", full[:-1] + b"xy", full[:-16], True)
        big("1 MiB + 1 without a line end", b"x" * (MIB + 1), b"x" * MIB,
            True)
        for c in ("\u00e9", "\u20ac", "\U0001f600"):
            u = c.encode()
            for k in range(1, len(u) + 1):
                n = MIB - k
                big("a character of %d bytes, %d of them in the first MiB"
                    % (len(u), k), b"x" * n + u + b"x",
                    b"x" * n + (u if k == len(u) else b""), True)
        big("a cut character behind a line end", b"a\n" + b"x" * (MIB - 3) +
            "\u20ac".encode(), b"a\n", True)
        big("escapes", b"\x1b[31m\"\\\r\n", b"\x1b[31m\"\\\r\n", False)
        for what, data in (("a NUL", b"a\0b"), ("not UTF-8", b"a\xffb"),
                           ("a character cut at the end", b"a\xe2\x82"),
                           ("a surrogate", b"\xed\xa0\x80"),
                           ("a NUL behind the last line of a cut one",
                            b"a\n" + b"x" * (MIB - 3) + b"\0x"),
                           ("a cut one of bad bytes", b"\x80" * (MIB + 1))):
            put(P("bad.txt"), data)
            no(what, "bad.txt", "not_text")

        # --- the deny list ------------------------------------------------
        os.symlink("a.txt", P("id_link"))
        no("a denied name that leads to a plain file", "id_link",
           "secret_name")
        names = [".env", ".env.local", ".ssh/config", ".ssh/x.md",
                 ".aws/x.txt", "k/a.pem", "k/id_rsa", "k/credentials",
                 "k/.zsh_history", ".git/config", ".claude/settings.json",
                 ".claude/x.txt", ".codex/x.md", ".config/gh/hosts.yml",
                 ".claude/.env.md", ".claude/.ssh/x.md", "k/.claude.json",
                 "run/secrets/token", ".config/sops/age/keys.txt"]
        for k, x in enumerate(names):
            no("%s, not there" % x, x, "secret_name")
            put(P(x))
            no("%s as given" % x, x, "secret_name")
            os.symlink(P(x), P("plain%d" % k))
            no("%s behind a plain link" % x, "plain%d" % k, "secret_name")
        # the name says no before the open would say anything else
        put(P(".ssh", "shut"))
        os.chmod(P(".ssh", "shut"), 0)
        os.symlink(P(".ssh", "shut"), P("plainshut"))
        no("a plain link to a denied file one may not read", "plainshut",
           "secret_name")
        no("a rule of two parts around //", ".config//gh/none", "secret_name")
        os.makedirs(P("q", ".config"))
        no("...and with no such folder", "q/.config//gh/x", "secret_name")
        no("...and around /./", "q/.config/./gh/x", "secret_name")
        no("...and /./ with none of it there", "none/.config/./gh/x",
           "secret_name")
        os.symlink(P(".ssh"), P("keys"))
        no("a folder link into .ssh", "keys/config", "secret_name")
        no("...and what is not there says the same", "keys/none",
           "secret_name")
        no("...two folders down", "keys/no/none", "secret_name")
        put(os.path.join(home, ".claude", "settings.json"))
        no("~/.claude/settings.json", "~/.claude/settings.json",
           "secret_name")
        if sys.platform == "darwin":
            put(P("k", "credentials"))
            o = get("k/credentials/..namedfork/data")
            check("the data fork of a denied file: no text",
                  o.get("ok") is False, o)
            # other ways this system names a file: the opened one's path or
            # no real path stops them
            put(P(".ssh", "alias"))
            st = os.stat(P(".ssh", "alias"))
            for x in ("/.nofollow" + os.path.realpath(P(".ssh", "alias")),
                      "/.vol/%d/%d" % (st.st_dev, st.st_ino)):
                o = get(x)
                check("a denied file as %s/...: no text" % x[:x.index("/", 1)],
                      o.get("ok") is False and "text" not in o, o)

        # --- .md in .claude -----------------------------------------------
        for x in ("x.md", "skills/a/SKILL.md", "projects/-p/memory/m.md"):
            put(P(".claude", x), b"# md\n")
            ok(".claude/" + x, ".claude/" + x, "# md\n")
            put(os.path.join(home, ".claude", x), b"# md\n")
            ok("~/.claude/" + x, "~/.claude/" + x, "# md\n")
        no(".claude/none.md", ".claude/none.md", "not_found")
        no("a folder named .claude alone", ".claude", "secret_name")
        no("not .MD", ".claude/y.MD", "secret_name")
        os.symlink(P(".claude", "settings.json"), P(".claude", "l.md"))
        no(".claude/l.md that leads to settings.json", ".claude/l.md",
           "secret_name")
        os.symlink(P(".claude", "settings.json"), P("notes.md"))
        no("notes.md that leads to settings.json", "notes.md", "secret_name")
        os.symlink(P(".claude", "x.md"), P("notes.txt"))
        no("notes.txt that leads to .claude/x.md", "notes.txt",
           "secret_name")
        os.symlink(P("a.txt"), P(".claude", "p.md"))
        no(".claude/p.md that leads to a.txt", ".claude/p.md", "secret_name")

        # --- a git worktree in <repo>/.claude/worktrees -------------------
        wt = P(".claude", "worktrees", "w")
        put(os.path.join(wt, "src.c"), b"int x;\n")
        put(os.path.join(wt, ".git"),
            b"gitdir: %s\n" % P(".git", "worktrees", "w").encode())
        put(P(".claude", "worktrees", "o", "src.c"))
        spawn("wt", wt)
        ok("a session in a worktree: its file", "src.c", "int x;\n", s="wt")
        ok("...by its whole path", os.path.join(wt, "src.c"), "int x;\n",
           s="wt")
        ok("...the main repository's", "../../../a.txt", s="wt")
        put(os.path.join(wt, ".env"))
        put(os.path.join(wt, ".claude", "settings.json"))
        put(os.path.join(wt, ".claude", "n.md"), b"n\n")
        no("...its .env", ".env", "secret_name", "wt")
        no("...its own .claude", ".claude/settings.json", "secret_name", "wt")
        ok("...its .claude/n.md", ".claude/n.md", "n\n", s="wt")
        no("...another worktree", "../o/src.c", "secret_name", "wt")
        no("...the repository's settings", "../../settings.json",
           "secret_name", "wt")
        no("a session outside the worktree", ".claude/worktrees/w/src.c",
           "secret_name")
        # the lifted part has a number: the same one of a path elsewhere
        # keeps the rules
        deep = os.path.join(*(["/"] + proj.split("/")[1:-1] +
                              ["other", ".aws", "x.txt"]))
        put(deep)
        no("...a denied folder as deep as the lifted one, elsewhere", deep,
           "secret_name", "wt")
        hw = os.path.join(home, ".claude", "worktrees", "h")
        os.makedirs(os.path.join(home, ".git"))
        put(os.path.join(hw, "src.c"))
        put(os.path.join(hw, ".git"), b"gitdir: %s\n" % os.path.join(
            home, ".git", "worktrees", "h").encode())
        spawn("hw", hw)
        no("a worktree in the home's own .claude", "src.c", "secret_name",
           "hw")

        # --- swapped between the check and the open ------------------------
        def swapped(what, fn, code, path):
            p = subprocess.Popen([DCH, "--read-file", "rf", path, "--json"],
                                 env=dict(env, DCH_TEST_READ_STOP="1"),
                                 stdout=subprocess.PIPE,
                                 stderr=subprocess.PIPE, text=True)
            _, s = os.waitpid(p.pid, os.WUNTRACED)
            stopped = os.WIFSTOPPED(s)
            if stopped:
                fn()
                os.kill(p.pid, signal.SIGCONT)
            try:
                o, e = p.communicate(timeout=10)
            except subprocess.TimeoutExpired:
                p.kill()
                o, e = "", "it waits"
                p.communicate()
            j = json.loads(o or "{}")
            check("%s: %s" % (what, code or "its text"), stopped and
                  (j.get("code") == code if code else j.get("ok") is True),
                  (stopped, o[:300], e))

        def move(a, b):
            def fn():
                os.makedirs(os.path.dirname(b), exist_ok=True)
                os.rename(a, b)
            return fn

        def link_for(a, b):	# a becomes a link to b, which it was
            def fn():
                move(a, b)()
                os.symlink(b, a)
            return fn
        put(P("s0", "f.txt"))
        swapped("nothing swapped", lambda: None, None, "s0/f.txt")
        put(P("s1", "f.txt"))
        swapped("the file for a link to it",
                link_for(P("s1", "f.txt"), P("s1", "g.txt")), "not_found",
                "s1/f.txt")
        put(P("s2", "f.txt"))
        swapped("its folder for a link into .ssh",
                link_for(P("s2"), P(".ssh", "s2")), "secret_name",
                "s2/f.txt")
        put(P("s3", ".claude", "f.md"))

        def md():
            os.rename(P("s3", ".claude"), P("s3", "was"))
            put(P("s3", "t", ".claude", "f.md"))
            os.symlink(P("s3", "t", ".claude"), P("s3", ".claude"))
        swapped("a .claude for a link to another one", md, None,
                "s3/.claude/f.md")
        put(P("s4", "f.txt"))

        def fifo():
            os.unlink(P("s4", "f.txt"))
            os.mkfifo(P("s4", "f.txt"))
        swapped("the file for a fifo", fifo, "not_regular", "s4/f.txt")
        put(P("s5", "f.txt"))
        swapped("a second link made", lambda: os.link(
            P("s5", "f.txt"), P("s5", "g.txt")), "not_regular", "s5/f.txt")
        put(P("s6", "f.txt"))
        swapped("the file gone", lambda: os.unlink(P("s6", "f.txt")),
                "not_found", "s6/f.txt")
        if os.path.exists("/proc/self/environ"):
            put(P("s7", "environ"))
            swapped("its folder for a link to /proc/self",
                    lambda: (os.rename(P("s7"), P("s7w")),
                             os.symlink("/proc/self", P("s7"))),
                    "not_regular", "s7/environ")

        # --- the folder of the session's agent ----------------------------
        fb, fc = os.path.join(tmp, "bin"), os.path.join(tmp, "fc")
        cenv = dict(env, FAKE_CLAUDE_DIR=fc, PATH=fb + ":" + env["PATH"],
                    CODEX_HOME=os.path.join(home, ".codex"),
                    FAKE_CODEX_TUI="")
        run = lambda *a: dch(*a, e=cenv)  # noqa: E731
        lib.manage_claude(run, home, fc, fb)
        put(P("sub", "who.txt"), b"sub\n")
        put(P("who.txt"), b"proj\n")
        with open(os.path.join(fc, "cl.ctl"), "w") as f:
            json.dump({"peer": {"cwd": P("sub")}}, f)
        spawn("cl", proj, "claude", e=cenv)
        b = subprocess.run(["cc", "-o", os.path.join(fb, "codex"),
                            os.path.join(HERE, "fake_codex.c")],
                           capture_output=True, text=True)
        check("the fake Codex builds", b.returncode == 0, b.stderr)
        spawn("cx", proj, "sh", "-c", "(cd sub && codex </dev/tty); :",
              e=cenv)
        for n, what in (("cl", "Claude"), ("cx", "Codex")):
            end = time.time() + 20
            while time.time() < end and \
                    get("who.txt", n).get("text") != "sub\n":
                time.sleep(0.1)
            ok("relative to the folder of the session's %s" % what,
               "who.txt", "sub\n", s=n)

        # --- wrong words ---------------------------------------------------
        for a in BAD:
            r = dch("--read-file", *[x.replace("@", "rf") for x in a])
            check("usage: %s" % " ".join(map(repr, a))[:60],
                  r.returncode == 1 and not r.stdout and
                  r.stderr == "dch: usage: dch --read-file <session> <path> "
                  "--json\n", r)

        # --- over ctl ------------------------------------------------------
        ts()
        p, port, log = serve(e=dict(benv, DCH_TEST_READ_STOP="1"))
        check("the first log line lists ctl-files", "ops: ctl, ctl-block, ctl-block-act, ctl-cancel, "
              "ctl-files, ctl-interrupt, ctl-manage," in text(log), text(log))

        def wire(*a):
            return ctl1(port, ["--read-file"] + list(a))
        got = wire("rf", "a.txt", "--json")
        check("ctl: a file, without --allow-create", got[:3] ==
              ("ran", 0, None) and json.loads(got[3])["text"] == "hello\n",
              got)
        for path, code in ((".env", "secret_name"), ("none", "not_found"),
                           ("k/none.pem", "secret_name")):
            got = wire("rf", path, "--json")
            check("ctl: %s: %s, exit 1" % (path, code), got[:3] ==
                  ("ran", 1, None) and json.loads(got[3])["code"] == code,
                  got)
        put(P("ctl.txt"), b"\x01" * MIB)
        got = wire("rf", "ctl.txt", "--json")
        check("ctl: 1 MiB of control characters comes whole", got[:3] ==
              ("ran", 0, None) and json.loads(got[3])["text"] ==
              "\x01" * MIB, (got[:3], len(got[3] if len(got) > 3 else "")))
        ran = text(log).count("(pid")
        for a in BAD + [["q:rf", "a.txt", "--json"],
                        ["127.0.0.1:rf", "a.txt", "--json"]]:
            a = [x.replace("@", "rf") for x in a]
            got = wire(*a)
            check("ctl refuses %s" % " ".join(map(repr, a))[:60],
                  got[0] == "refused" and
                  got[1] != "--read-file is not allowed", got)
        check("...and none of them ran", text(log).count("(pid") == ran,
              text(log)[-500:])
        check("the log has no path and no text", "a.txt" not in text(log) and
              "hello" not in text(log) and ".env" not in text(log),
              text(log)[-800:])

        # --- the client ----------------------------------------------------
        H = ["--hosts", "q=127.0.0.1:%d" % port]
        for how, a in (("--host", ["--host", "q", "--read-file", "rf"]),
                       ("host:name", ["--read-file", "q:rf"])):
            o = answer(dch(*H, *a, "a:b.txt", "--json"))
            check("client by %s: the file" % how, o.get("text") == "hello\n",
                  o)
            o = answer(dch(*H, *a, ".env", "--json"))
            check("client by %s: a refusal, exit 1" % how,
                  o.get("code") == "secret_name", o)
        check("--hosts and a local name: this host's", answer(dch(
            *H, "--read-file", "rf", "a.txt", "--json")).get("ok") is True)
        stop(p)
        ops = ["ctl", "ctl-cancel", "ctl-files", "ctl-interrupt",
               "ctl-manage", "ctl-put", "ctl-revive-model", "ctl-say-stdin",
               "ctl-stdin", "ctl-tail",
               "ctl-tell", "watch", "xray", "xray-recent"]
        f = Fake("ctllist", ops=ops)
        H = ["--hosts", "q=127.0.0.1:%d" % f.port]
        dch(*H, "--read-file", "q:x", "~/a b", "--json")
        check("client: sent as typed, the host off",
              [json.loads(b) for b in f.bodies] ==
              [{"argv": ["--read-file", "x", "~/a b", "--json"]}], f.bodies)
        f.bodies.clear()
        r = dch(*H, "--host", "q", "--read-file", "x", "-x", "--json")
        check("client: a bad path is refused here, nothing sent",
              r.returncode == 1 and r.stderr and not f.bodies, (r, f.bodies))
        f.close()
        f = Fake("ctllist", ops=[o for o in ops if o != "ctl-files"])
        H = ["--hosts", "q=127.0.0.1:%d" % f.port]
        for a in (["--host", "q", "--read-file", "x"], ["--read-file", "q:x"]):
            r = dch(*H, *a, "a.txt", "--json")
            check("client: an older host: exit 6, nothing sent (%s)" % a[0],
                  r.returncode == 6 and not f.bodies and not r.stdout and
                  r.stderr == "dch: q: does not support --read-file (needs "
                  "dch serve 1.309.0+)\n", (r, f.bodies))
        f.close()
    finally:
        lib.cleanup(L)
    lib.verdict(L)


if __name__ == "__main__":
    main()
