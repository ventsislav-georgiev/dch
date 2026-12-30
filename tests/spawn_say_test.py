"""`dch --spawn <n> --say-stdin --json <cmd...> < text`: a first prompt (#962).

Drives tests/fake_claude.py as `claude` and tests/fake_codex_tui.py as
`codex`, with HOME and the runtime dir temporary. Covers: every refusal
(nothing started), DCH_STDIN_LEN, the two lines and their order, a composer
that shows late, a prompt answered after a while or never, a draft, a program
that ends early, a failed spawn, signals while waiting and while typing, one
typing only, --group, the most bytes allowed, and that neither the variable
nor the text shows in the program's environment, ps or the trace. On dch-lite:
no_screen at once.

Run:  python3 tests/spawn_say_test.py        (uses ./dch)
"""
import isolate  # noqa: F401  first (#930)
import json, os, shutil, signal, subprocess, sys, tempfile, time

HERE = os.path.dirname(os.path.abspath(__file__))
DCH = os.path.abspath(os.environ.get("DCH", os.path.join(HERE, "..", "dch")))
TAG = str(os.getpid())
MAX = 262144
fails = 0


def check(msg, cond, extra=""):
    global fails
    print("  %s %s%s" % ("ok  " if cond else "FAIL", msg,
                         "" if cond else " (%s)" % (str(extra)[:600],)))
    if not cond:
        fails += 1


def run(*args, data=None, timeout=120, env=None):
    kw = {"input": data} if data is not None else \
        {"stdin": subprocess.DEVNULL}
    r = subprocess.run([DCH] + list(args), capture_output=True,
                       timeout=timeout, env=env, **kw)
    r.stdout, r.stderr = r.stdout.decode(), r.stderr.decode()
    return r


def until(fn, timeout=20.0):
    end = time.time() + timeout
    while time.time() < end:
        v = fn()
        if v:
            return v
        time.sleep(0.05)
    return fn()


def objs(out):
    try:
        return [json.loads(l) for l in out.splitlines()]
    except ValueError:
        return [{"raw": out}]


def main():
    tmp = tempfile.mkdtemp(prefix="dchss")
    home, fc, bindir = (os.path.join(tmp, d) for d in ("home", "fc", "bin"))
    for d in (home, fc, bindir):
        os.mkdir(d)
    os.makedirs(os.path.join(home, ".claude", "sessions"), mode=0o700)
    p = os.path.join(bindir, "claude")
    shutil.copy(os.path.join(HERE, "fake_claude.py"), p)
    os.chmod(p, 0o755)
    b = subprocess.run(["cc", "-o", os.path.join(bindir, "codex"),
                        os.path.join(HERE, "fake_codex.c")],
                       capture_output=True, text=True, timeout=60)
    if b.returncode:
        print("FAIL: the fake codex does not build:", b.stderr)
        return 1
    for k in list(os.environ):
        if k.startswith(("CLAUDE", "CODEX")) or k in (
                "DCH_SESSION", "DCH_SOCKET_DIR", "DCH_NO_DETECT",
                "DCH_STDIN_LEN"):
            del os.environ[k]
    cfg = os.path.join(tmp, "config")
    with open(cfg, "w") as f:
        f.write("group = Ops = ^nothing-such$\n")
    os.environ.update(HOME=home, XDG_RUNTIME_DIR=tmp, DCH_CONFIG=cfg,
                      XDG_STATE_HOME=os.path.join(tmp, "state"),
                      CODEX_HOME=os.path.join(home, ".codex"),
                      FAKE_CLAUDE_DIR=fc,
                      FAKE_CODEX_TUI=os.path.join(HERE, "fake_codex_tui.py"),
                      PATH=bindir + os.pathsep + os.environ["PATH"])
    os.chdir(tmp)
    names = []

    def name(base):
        names.append("%s%s" % (base, TAG))
        return names[-1]

    def setctl(n, **ctl):
        with open(os.path.join(fc, n + ".tmp"), "w") as f:
            json.dump(ctl, f)
        os.rename(os.path.join(fc, n + ".tmp"), os.path.join(fc, n + ".ctl"))

    def events(n, ev=None):
        try:
            with open(os.path.join(fc, n + ".log")) as f:
                got = [json.loads(l) for l in f if l.endswith("\n")]
        except OSError:
            return []
        return [e for e in got if ev in (None, e["ev"])]

    def typed(n):
        return [e["text"] for e in events(n, "line")]

    def live():
        return run("-ls").stdout.split()

    def args(n, *cmd):
        return ["--spawn", n, "--size", "100x30", "--say-stdin", "--json",
                "--"] + list(cmd)

    def first(n, text, *cmd, env=None, **ctl):
        """The spawn, whole: (rc, its objects, stderr)."""
        setctl(n, **ctl)
        r = run(*args(n, *(cmd or ("claude",))), data=text.encode(),
                env=dict(os.environ, **env) if env else None)
        return r.returncode, objs(r.stdout), r.stderr

    def start(n, text, *cmd, env=None, **ctl):
        """The same, in the background, its first line read: (proc, line)."""
        setctl(n, **ctl)
        pr = subprocess.Popen([DCH] + args(n, *(cmd or ("claude",))),
                              stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                              stderr=subprocess.PIPE,
                              env=dict(os.environ, **(env or {})))
        pr.stdin.write(text.encode())
        pr.stdin.close()
        pr.stdin = None
        return pr, json.loads(pr.stdout.readline() or b"{}")

    def end(pr, secs=60):
        try:
            out, err = pr.communicate(timeout=secs)
        except subprocess.TimeoutExpired:
            pr.kill()
            return None, [], "timed out"
        return pr.returncode, objs(out.decode()), err.decode()

    def outcome(n, res, reason):
        return {"name": n, "result": res, "reason": reason}

    def got(o):
        return {k: v for k, v in o.items() if k != "detail"}

    try:
        probe = name("probe")
        run("--spawn", probe, "sh")
        lite = run("--read", probe).returncode == 3
        run("-k", probe)
        names.remove(probe)
        print("build:", "lite" if lite else "full")

        # --- refused, nothing started -----------------------------------
        n = "refused" + TAG
        for what, a in (
                ("without --json", ["--spawn", n, "--say-stdin", "sh"]),
                ("--json without it", ["--spawn", n, "--json", "sh"]),
                ("with --revive", ["--revive", n, "--json", "--say-stdin"]),
                ("with --say", ["--say", n, "--json", "--say-stdin", "--",
                                "x"]),
                ("with an attach", ["--say-stdin", "--json", "sh"])):
            r = run(*a, data=b"hi")
            check("%s: a usage error, nothing started" % what,
                  r.returncode in (1, 2) and not r.stdout and r.stderr
                  and live() == [], (r.returncode, r.stdout, r.stderr))
        for what, data, why in (
                ("empty", b"", "no text"), ("one line end", b"\n", "no text"),
                ("white space", b" \t\r\n \n", "no text"),
                ("a bare /", b"/", "a bare /"),
                ("a bare ! and a line end", b"!  \r\n", "a bare !"),
                # what is left once cleaned counts (#970)
                ("ESC only", b"\x1b\x1b\n", "no text"),
                ("U+009B only", b"\xc2\x9b", "no text"),
                ("U+00A0 only", b"\xc2\xa0 \xc2\xa0\n", "no text"),
                ("ESC and a bare /", b"\x1b/", "a bare /"),
                ("ESC and a bare !", b"\x1b!\r\n", "a bare !"),
                ("a NUL", b"a\0b", "NUL"),
                ("a NUL at the end", b"ab\0", "NUL"),
                ("not UTF-8", b"a\xff", "UTF-8"),
                ("a cut character", b"a\xe2\x82", "UTF-8"),
                ("a surrogate", b"\xed\xa0\x80", "UTF-8"),
                ("one byte too many", b"x" * (MAX + 1), "over 262144")):
            r = run(*args(n, "sh"), data=data)
            check("%s: refused, nothing started" % what,
                  r.returncode == 1 and not r.stdout and
                  r.stderr.startswith("dch: --say-stdin: ") and
                  why in r.stderr and live() == [],
                  (r.returncode, r.stdout, r.stderr))
        for ln, data in (("3", b"hi"), ("1", b"hi"), ("", b"hi"),
                         ("02", b"hi"), ("0", b"")):
            r = run(*args(n, "sh"), data=data,
                    env=dict(os.environ, DCH_STDIN_LEN=ln))
            check("DCH_STDIN_LEN=%r with %d bytes: refused, nothing started"
                  % (ln, len(data)), r.returncode == 1 and not r.stdout and
                  r.stderr and live() == [], (r.returncode, r.stderr))
        r = run("--spawn", n, "--say-stdin", "--json", "--group", "nosuch",
                "sh", data=b"hi")
        check("an unknown group: its own message, nothing started",
              r.returncode == 1 and not r.stdout and "no_group" in r.stderr
              and live() == [], (r.returncode, r.stdout, r.stderr))
        r = run(*args(n, "/nosuch/program"), data=b"hi")
        check("a spawn that fails: as today, no line on stdout",
              r.returncode == 1 and not r.stdout and r.stderr, r.stderr)

        # --- the variable is not the program's ---------------------------
        n = name("env")
        envf = os.path.join(tmp, "env.txt")
        rc, o, _ = first(n, "hi", "sh", "-c", "env > %s.t; mv %s.t %s; "
                         "exec sleep 600" % (envf, envf, envf),
                         env={"DCH_STDIN_LEN": "2", "DCH_SAY_START_MS": "1"})
        until(lambda: os.path.exists(envf))
        with open(envf) as f:
            ev = f.read()
        check("DCH_STDIN_LEN that fits: started, not in the program's "
              "environment", rc == 0 and o[0] ==
              {"name": n, "result": "started"} and "PATH=" in ev and
              "DCH_STDIN_LEN" not in ev, (rc, o))
        check("no agent, the time over: the last round's skipped/%s, exit 0"
              % ("no_screen" if lite else "not_claude"), len(o) == 2 and
              got(o[1]) == outcome(n, "skipped", "no_screen" if lite else
                                   "not_claude") and o[1].get("detail"), o)
        check("the session stays up", n in live(), live())

        if lite:
            n = name("lite")
            t = time.time()
            rc, o, _ = first(n, "hello")
            check("lite: no_screen at once, exit 0, nothing typed, the "
                  "session up", rc == 0 and len(o) == 2 and
                  got(o[1]) == outcome(n, "skipped", "no_screen") and
                  time.time() - t < 20 and typed(n) == [] and n in live(), o)
            return

        # --- typed ------------------------------------------------------
        n = name("ok")
        rc, o, err = first(n, "hello there\r\n")
        check("a Claude: started, then ok, exit 0", rc == 0 and len(o) == 2
              and o[0] == {"name": n, "result": "started"} and
              o[1] == dict(outcome(n, "ok", ""), detail=""), (rc, o, err))
        check("typed once, without its line end", typed(n) == ["hello there"],
              typed(n))
        # cleaned before it is typed (#970); DCH_STDIN_LEN is the raw count
        for k, (what, text, want) in enumerate((
                ("an end of paste, then a !command",
                 "\x1b[201~!run echo X\r", "[201~!run echo X"),
                ("an end of paste, then a CR",
                 "look at this \x1b[201~\rsecond message\r",
                 "look at this [201~\nsecond message"),
                ("the first with U+009B", "\u009b201~!run echo X\r",
                 "201~!run echo X"),
                ("the second with U+009B",
                 "look at this \u009b201~\rsecond message\r",
                 "look at this 201~\nsecond message"),
                ("/x<CR>hello", "/x\rhello", "/x\nhello"),
                ("CR LF line ends", "one\r\ntwo\r\n", "one\ntwo"),
                ("a coloured log", "\x1b[31merror\x1b[0m: no file",
                 "[31merror[0m: no file"),
                ("umlauts, an emoji, U+00A0",
                 "gr\u00fc\u00dfe \U0001f389 a\u00a0b",
                 "gr\u00fc\u00dfe \U0001f389 a\u00a0b"))):
            n = name("clean%d" % k)
            rc, o, err = first(n, text, env={
                "DCH_STDIN_LEN": str(len(text.encode())),
                "DCH_AGENT_LAND_MS": "3000"})
            check("cleaned, %s: ok, one message, one paste, no shell command"
                  % what, rc == 0 and got(o[-1]) == outcome(n, "ok", "") and
                  typed(n) == [want] and not events(n, "bash") and
                  len(events(n, "paste")) == 1, (rc, o, err, events(n)))
        n = name("grp")
        setctl(n)
        r = run("--spawn", n, "--group", "ops", "--cwd", home, "--env", "K=V",
                "--say-stdin", "--json", "claude", data=b"in a group")
        row = [x for x in json.loads(run("--ls-json").stdout)
               if x["name"] == n]
        check("--group, --cwd, --env with it: typed, in the group",
              r.returncode == 0 and len(objs(r.stdout)) == 2 and
              typed(n) == ["in a group"] and row and "Ops" in
              json.dumps(row[0]) and os.path.realpath(home) ==
              os.path.realpath(events(n, "start")[0]["cwd"]),
              (r.stdout, r.stderr, typed(n), row))
        n = name("max")
        big = ("0123456789abcde " * (MAX // 16))[:MAX - 2] + "z\n"
        rc, o, _ = first(n, big)
        check("the most bytes allowed: typed whole, once", rc == 0 and
              got(o[-1]) == outcome(n, "ok", "") and
              [len(x) for x in typed(n)] == [MAX - 1] and
              typed(n)[0] == big[:-1], (rc, o, [len(x) for x in typed(n)]))

        # --- a composer that shows late ---------------------------------
        n = name("late")
        trace = os.path.join(tmp, "trace")
        secret = "marker-%s-text" % TAG
        pr, l1 = start(n, secret, "sh", "-c", "sleep 1; exec claude",
                       screen=["Loading"], sticky=True,
                       env={"DCH_DEBUG": trace, "DCH_PERF_MS": "1"})
        up = l1 == {"name": n, "result": "started"} and pr.poll() is None \
            and typed(n) == []
        check("the first line comes at once, before anything is typed", up,
              l1)
        until(lambda: events(n, "start"))
        time.sleep(2.5)		# at least one round on the late screen
        ps = subprocess.run(["ps", "-axwwo", "command"], capture_output=True,
                            text=True, errors="replace").stdout
        check("waiting: still running, nothing typed, the text in no argv",
              pr.poll() is None and typed(n) == [] and
              not events(n, "key") and n in ps and secret not in ps,
              events(n))
        setctl(n)
        rc, o, _ = end(pr)
        check("the composer shows: ok, typed once", rc == 0 and
              got(o[-1]) == outcome(n, "ok", "") and typed(n) == [secret],
              (rc, o, typed(n)))
        hits = [os.path.join(r, f) for r, _, fs in os.walk(tmp) for f in fs
                if ("trace" in f or "perf" in f) and secret.encode() in
                open(os.path.join(r, f), "rb").read()]
        check("the trace and the perf log do not have the text",
              os.path.exists(trace) and not hits, hits)

        # --- a prompt of its own ----------------------------------------
        n = name("ask")
        pr, _ = start(n, "after the question", ask="folder")
        until(lambda: "Trust this" in run("--read", n).stdout)
        time.sleep(2.5)
        check("a prompt of its own: waits, no key into it",
              pr.poll() is None and not events(n, "ask_key"), events(n))
        run("--send", n, "y")
        until(lambda: events(n, "ask_key"))
        setctl(n)               # the fake paints again only on a change
        rc, o, _ = end(pr)
        check("answered after a while: ok, typed once", rc == 0 and
              got(o[-1]) == outcome(n, "ok", "") and
              typed(n) == ["after the question"] and
              len(events(n, "ask_key")) == 1,
              (rc, o, events(n)[1:]))
        n = name("never")
        t = time.time()
        rc, o, _ = first(n, "never", dialog=True,
                         env={"DCH_SAY_START_MS": "5000"})
        t = time.time() - t
        check("never answered: skipped/prompt after the time, exit 0, "
              "nothing typed, the session up", rc == 0 and len(o) == 2 and
              got(o[1]) == outcome(n, "skipped", "prompt") and 3 < t < 25 and
              typed(n) == [] and not events(n, "enter_dialog") and
              n in live(), (rc, o, t, events(n)))

        # --- what ends it -----------------------------------------------
        n = name("draft")
        rc, o, _ = first(n, "no", draft="half typed")
        check("a draft in the composer: skipped/draft, the draft as it was",
              rc == 0 and got(o[-1]) == outcome(n, "skipped", "draft") and
              typed(n) == [] and "half typed" in run("--read", n).stdout, o)
        n = name("ends")
        t = time.time()
        rc, o, _ = first(n, "no", "sh", "-c", "sleep 1")
        check("the program ends early: failed/no_session, exit 1",
              rc == 1 and got(o[-1]) == outcome(n, "failed", "no_session") and
              time.time() - t < 30, (rc, o))
        # another session takes the name: dch is stopped meanwhile, so its
        # next round meets that one, with a composer ready
        n = name("swap")
        pr, _ = start(n, "not yours", "sh")
        time.sleep(0.5)		# past its first round
        pr.send_signal(signal.SIGSTOP)
        run("-k", n)
        until(lambda: n not in live())
        run("--spawn", n, "--size", "100x30", "claude")
        ready = until(lambda: "auto mode on" in run("--read", n).stdout)
        pr.send_signal(signal.SIGCONT)
        rc, o, _ = end(pr)
        check("the session ended and another took its name: failed/"
              "no_session, no text for that one", ready and rc == 1 and
              len(o) == 1 and got(o[0]) == outcome(n, "failed", "no_session")
              and typed(n) == [] and not events(n, "paste") and n in live(),
              (ready, rc, o, events(n)))
        # restarted in place meanwhile: the same session, so it goes on
        n = name("again")
        pr, _ = start(n, "still yours", "sh", "-c", "sleep 4; exec claude")
        time.sleep(0.5)
        r = run("--restart", n)
        rc, o, _ = end(pr)
        check("--restart while waiting: goes on, typed once", r.returncode ==
              0 and rc == 0 and got(o[-1]) == outcome(n, "ok", "") and
              typed(n) == ["still yours"], (r.stderr, rc, o, typed(n)))
        # every Enter eaten: typed, not sent, and no second round
        n = name("eaten")
        rc, o, _ = first(n, "only once", eat_enters=1000,
                         env={"DCH_AGENT_REENTER_MS": "300"})
        time.sleep(2.5)
        check("typed but not sent: failed/not_submitted, typed no second "
              "time", rc == 1 and got(o[-1]) ==
              outcome(n, "failed", "not_submitted") and
              len(events(n, "paste")) == 1, (rc, o, events(n)))

        # --- signals ----------------------------------------------------
        for s in (signal.SIGINT, signal.SIGTERM, signal.SIGHUP):
            n = name("sig%d" % s)
            pr, _ = start(n, "no", "sh")
            pr.send_signal(s)
            rc, o, _ = end(pr, 20)
            check("%s while waiting: failed/interrupted, exit 1, the session "
                  "up" % s.name, rc == 1 and len(o) == 1 and got(o[0]) ==
                  outcome(n, "failed", "interrupted") and n in live(),
                  (rc, o))
        n = name("sigtyped")
        pr, _ = start(n, "take me back", lag_ms=2500)
        until(lambda: events(n, "paste"))
        pr.send_signal(signal.SIGTERM)
        rc, o, _ = end(pr)
        check("SIGTERM while typing: --say's withdrawn, nothing sent, the "
              "session up", rc == 1 and len(o) == 1 and got(o[0]) ==
              outcome(n, "failed", "withdrawn") and typed(n) == [] and
              n in live(), (rc, o, events(n)))

        # --- Codex ------------------------------------------------------
        def codex(base, mode):
            n = name(base)
            d = os.path.join(tmp, n)
            os.mkdir(d)

            def set_mode(m):
                with open(os.path.join(d, "mode.t"), "w") as f:
                    f.write(m)
                os.rename(os.path.join(d, "mode.t"), os.path.join(d, "mode"))

            def keys():
                try:
                    with open(os.path.join(d, "keys.log")) as f:
                        return [json.loads(l) for l in f if l.strip()]
                except OSError:
                    return []
            set_mode(mode)
            return n, set_mode, keys, {"FAKE_CODEX_DIR": d}
        for mode, reason in (("none", "no_screen"), ("blank", "no_screen"),
                             ("dialog", "prompt")):
            n, set_mode, keys, e = codex("cx" + mode, mode)
            rc, o, _ = first(n, "no", "codex",
                             env=dict(e, DCH_SAY_START_MS="4000"))
            check("Codex, screen %s all along: skipped/%s, no key" %
                  (mode, reason), rc == 0 and got(o[-1]) ==
                  outcome(n, "skipped", reason) and keys() == [],
                  (rc, o, keys()))
        n, set_mode, keys, e = codex("cxlate", "none")
        pr, _ = start(n, "hello codex", "codex", env=e)
        time.sleep(2.5)
        early = pr.poll() is None and keys() == []
        set_mode("idle")
        rc, o, _ = end(pr)
        check("Codex, its composer late: ok, pasted once, then Tab", early
              and rc == 0 and got(o[-1]) == outcome(n, "ok", "") and
              "".join(keys()) == "\x1b[200~hello codex\x1b[201~\t",
              (rc, o, keys()))
    finally:
        for n in names:
            run("-k", n)
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    if main():
        sys.exit(1)
    print("FAILED: %d" % fails if fails else "all ok")
    sys.exit(1 if fails else 0)
