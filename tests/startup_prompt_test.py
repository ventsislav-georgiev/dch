"""#923: startup prompts of Claude Code that share a hints line, --revive
on a prompt, and a revived agent that never draws.

  A  A menu that ends in "enter to confirm · esc to cancel" (the resume menu;
     the trust question wrapped over two rows; the hints wrapped too, at 30
     columns) reads blocked, with its `prompt` word (#933: "resume_summary",
     no question; "trust", the question on one line); --wait
     --state blocked returns; --say skips it with reason "prompt".
  B  Text that quotes those hints is no prompt: an answer above the composer,
     a shown file, a command's output under a "❯" shell prompt, prose.
  C  --restart whose relaunch lands on one stops at once, reason "prompt".
  D  --revive with a message that lands on one, or on a trust or model-switch
     prompt, stops at once too and names the question.
  E  A revived claude that drew nothing reads working (source restart,
     relaunch "relaunching"), after the limits blocked and never_drew, and
     its usual state once it draws. A new session and a revived program that
     is no agent stay as they were.
  F  #932: a relaunched claude that first draws the old conversation, which
     ends in a quoted menu or trust prompt, and its composer 150 or 800 ms
     (400 under sanitizers) later: --revive and --restart send the message.
     Quoted first, a prompt of its own after: that one is reported.
  G  --restart of several: the one at a prompt fails, the others have their
     message. Several at a prompt are reported together.
  H  #933: menus and wrapped questions that are not those two, or not quite:
     blocked by their hints line as before, with the word or without.

Nothing is typed onto any prompt, with `auto_allow = true` in the config.
Drives tests/fake_claude.py as `claude`; HOME, the runtime and the state dir
are temporary. The codex row of E is in stop_codex_test.py.

Run:  python3 tests/startup_prompt_test.py        (uses ./dch)
"""
import isolate  # noqa: F401  first (#930)
import json, os, shutil, signal, stat, subprocess, sys, tempfile, time
import traceback
import uuid

HERE = os.path.dirname(os.path.abspath(__file__))
DCH = os.path.abspath(os.environ.get("DCH", os.path.join(HERE, "..", "dch")))
WRAP = [" Trust this repository and", " your home folder?"]
HINTS = "enter to confirm \u00b7 esc to cancel"
MENU = ["  \u276f 1. Resume from summary (instant, recommended)",
        "    2. Resume full session as-is", "", "  " + HINTS]
OPTS = ["", " \u276f No, exit", "   Yes, I trust it", "", " " + HINTS]
# F: how long a quoted prompt is up. dch reports one after ASK_STAND_MS (1000
# ms); a sanitizer build on a slow runner, and once GitHub's Mac, took over
# 200 ms more to draw the composer. Read here: main() drops every DCH_ variable.
LATE_MS = 400 if (os.environ.get("DCH_TEST_NO_BUDGET") or
                  os.environ.get("CI")) else 800
OTHER = ["", "  \u276f 1. Go on", "    2. Go back", "", "  " + HINTS]


def run(*args, timeout=90, **env):
    return subprocess.run([DCH] + list(args), capture_output=True, text=True,
                          timeout=timeout, env=dict(os.environ, **env))


def until(fn, timeout=10.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        v = fn()
        if v:
            return v
        time.sleep(0.05)
    return fn()


def final(r):
    """The last --json result line of a verb."""
    for l in reversed(r.stdout.splitlines()):
        try:
            o = json.loads(l)
        except ValueError:
            continue
        if "result" in o and "phase" not in o:
            return o
    return {"raw": r.stdout + r.stderr}


def main():
    if not os.access(DCH, os.X_OK):
        print("FAIL: dch not executable at", DCH)
        return 1
    tmp = os.path.realpath(tempfile.mkdtemp(prefix="dchsp", dir=os.environ.get(
        "DCH_TEST_TMP", "/tmp")))
    home, fc, bindir, proj, state = (os.path.join(tmp, d) for d in (
        "home", "fc", "bin", "proj", "state"))
    for d in (fc, bindir, proj, os.path.join(home, ".claude", "sessions")):
        os.makedirs(d, mode=0o700)
    claude = os.path.join(bindir, "claude")
    shutil.copy(os.path.join(HERE, "fake_claude.py"), claude)
    os.chmod(claude, os.stat(claude).st_mode | stat.S_IXUSR)
    with open(os.path.join(tmp, "config"), "w") as f:
        f.write("auto_allow = true\n")
    for k in list(os.environ):
        if k.startswith(("CLAUDE", "DCH_", "Malloc")):
            del os.environ[k]
    os.environ.update(HOME=home, XDG_RUNTIME_DIR=tmp, XDG_STATE_HOME=state,
                      FAKE_CLAUDE_DIR=fc, DCH_CONFIG=os.path.join(tmp, "config"),
                      PATH=bindir + os.pathsep + os.environ["PATH"],
                      DCH_NO_REMOTE="1", DCH_NO_GITHUB="1", DCH_LOGIN_ENV="0",
                      DCH_RECORD_MS="300", DCH_AGENT_SETTLE_MS="500",
                      DCH_AGENT_STEP_MS="20000", DCH_AGENT_TIMEOUT_MS="30000")
    sockdir = os.path.join(tmp, "dch-%d" % os.getuid())
    recdir = os.path.join(state, "dch", "sessions", sockdir.replace("/", "-"))
    os.chdir(proj)
    fails, names = [0], []

    def check(msg, cond):
        print("  %s %s" % ("ok  " if cond else "FAIL", msg))
        if not cond:
            fails[0] += 1

    def setctl(n, **ctl):
        p = os.path.join(fc, n + ".ctl")
        with open(p + ".tmp", "w") as f:
            json.dump(ctl, f)
        os.rename(p + ".tmp", p)

    def version(v):
        with open(os.path.join(fc, "version"), "w") as f:
            f.write(v)

    def spawn(n, *argv, size="100x30", **ctl):
        names.append(n)
        setctl(n, **ctl)
        r = run("--spawn", n, "--size", size, *(argv or ("claude",)))
        if r.returncode:
            check("%s spawned: %s" % (n, r.stderr), False)

    def plant(n, argv=None, agent=True):
        """The record of a session whose master was killed; agent: it ran a
        claude: as its command, or with argv in a way the record lacks."""
        names.append(n)
        sid, now = str(uuid.uuid4()), int(time.time())
        r = dict(name=n, sock_dir=sockdir, alias="", cwd=proj,
                 argv=argv or [claude], started=now - 900, updated=now - 30,
                 end="", agent=None if not agent else dict(
                     kind="claude", session_id=sid, name="", cwd=proj,
                     **({} if argv else {"launch": [claude]})))
        os.makedirs(recdir, mode=0o700, exist_ok=True)
        fd = os.open(os.path.join(recdir, n + ".json"),
                     os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
        with os.fdopen(fd, "w") as f:
            f.write(json.dumps(r, separators=(",", ":")) + "\n")

    def events(n, *evs):
        try:
            with open(os.path.join(fc, n + ".log")) as f:
                return [e for e in map(json.loads, f) if e["ev"] in evs]
        except OSError:
            return []

    def screen(n):
        return run("--read", n).stdout

    def row(n, **env):
        try:
            rows = json.loads(run("--ls-json", **env).stdout)
        except ValueError:
            return {}
        return next((r for r in rows if r.get("name") == n), {})

    def st(r):
        return tuple(r.get(k) for k in ("state", "state_source",
                                        "state_reason", "prompt", "relaunch"))

    def untouched(n):
        return not events(n, "ask_key", "line", "key", "trust_key")

    def drop(n):
        run("-k", n)
        names.remove(n)

    BLOCKED = ("blocked", "screen", None, None, None)
    HOME = "Trust this repository and your home folder?"
    WORD = {"resume": BLOCKED[:3] + ("resume_summary", None),
            "home": BLOCKED[:2] + (HOME, "trust", None)}
    # how --restart and --revive name it
    SAYS = {"resume": "claude shows a prompt (enter to confirm, esc to "
                      "cancel), which waits for you",
            "home": 'claude asks "%s" (trust prompt)' % HOME}
    # (prompt, columns, what its screen shows)
    SHAPES = [("resume", 100, HINTS), ("resume", 45, HINTS),
              ("resume", 30, "esc to\n"), ("home", 40, "home\n"),
              ("home", 30, "and\n"), ("home", 100, HOME)]
    try:
        if run("--build").stdout.strip() == "lite":
            print("  skip: dch-lite has no terminal mirror")
            return 0
        version("1.0.0")

        # --- A -----------------------------------------------------------
        for kind, cols, text in SHAPES:
            n = "a%s%d" % (kind, cols)
            spawn(n, size="%dx30" % cols, ask=kind)
            up = until(lambda: "cancel" in screen(n), 15)
            check("A %s at %d columns: the fake drew it" % (kind, cols),
                  up and text in "\n".join(
                      l.rstrip() for l in screen(n).splitlines()) + "\n")
            r = row(n)
            check("A %s at %d columns: blocked, its word (%r)" % (
                kind, cols, st(r)), st(r) == WORD[kind])
            w = run("--wait", n, "--state", "blocked", "--timeout", "3000")
            check("A %s at %d columns: --wait --state blocked returns (rc %d)"
                  % (kind, cols, w.returncode), w.returncode == 0)
            f = final(run("--say", n, "--json", "--", "hello"))
            check("A %s at %d columns: --say skips it, reason prompt, nothing "
                  "typed (%r)" % (kind, cols, f.get("reason")),
                  (f.get("result"), f.get("reason")) == ("skipped", "prompt")
                  and untouched(n))
            if cols == 45:
                run("--report", n, "done")
                r = row(n)
                check("A %s reported done: no word (%r)" % (kind, st(r)),
                      r.get("state") == "done" and "prompt" not in r)
            drop(n)

        # --- B: guards, they pass on the base too ------------------------
        for cols in (100, 45):
            n = "bq%d" % cols
            spawn(n, size="%dx30" % cols, above=["\u23fa It shows:"] + MENU)
            until(lambda: "auto mode on" in screen(n), 15)
            r = row(n)
            check("B an answer quoting the menu above the composer, %d "
                  "columns: idle (%r)" % (cols, st(r)),
                  HINTS in screen(n) and r.get("state") == "idle" and
                  "prompt" not in r)
            f = final(run("--say", n, "--json", "--", "hello"))
            check("B ... and --say types into it (%r)" % f.get("result"),
                  f.get("result") not in (None, "skipped", "failed"))
            drop(n)
        n = "bqwrap"
        spawn(n, above=["\u23fa It shows:"] + WRAP + OPTS)
        until(lambda: "auto mode on" in screen(n), 15)
        r = row(n)
        check("B an answer quoting the wrapped trust question: idle, no word "
              "(%r)" % (st(r),), "home folder?" in screen(n) and
              r.get("state") == "idle" and "prompt" not in r)
        drop(n)
        for n, lines in (
                ("bfile", MENU + ["$ "]),
                ("bshell", ["\u276f grep hints notes", HINTS]),
                ("bprose", ["  \u276f a list", "It says " + HINTS]),
                ("bquote", ["  \u276f a list", '"%s"' % HINTS]),
                ("bword", ["  \u276f a list", HINTS + " it all"]),
                ("bnofoot", WRAP + OPTS[:-1] + ["done"]),
                ("bbare", ["Notes", "  " + HINTS]),
                ("bblock", ["  \u276f a list", "  enter to confirm \u00b7",
                            "", "  esc to cancel"]),
                ("bfar", ["  \u276f a list"] + ["text"] * 12 + [HINTS])):
            p = os.path.join(tmp, n + ".txt")
            with open(p, "w") as f:
                f.write("\n".join(lines))
            spawn(n, "sh", "-c", 'cat "$1"; exec sleep 300', "sh", p)
            up = until(lambda: lines[-1].strip() in screen(n))
            r = row(n)
            check("B %s: not blocked (%r)" % (n, st(r)),
                  up and r.get("state") in ("idle", "working") and
                  "prompt" not in r)
            drop(n)

        # --- C -----------------------------------------------------------
        for i, (kind, cols, _) in enumerate(SHAPES):
            n = "c%s%d" % (kind, cols)
            version("1.0.0")
            spawn(n, size="%dx30" % cols, ask=kind, ask_on="resume")
            until(lambda: "auto mode on" in screen(n), 15)
            version("2.0.0")
            t0 = time.time()
            f = final(run("--restart", n, "--include-agents", "--json"))
            took = time.time() - t0
            pid = (events(n, "start") or [{}])[-1].get("pid")
            check("C %s at %d columns: --restart stops at once (%.1fs), "
                  "reason prompt, nothing typed on it (%r)" % (
                      kind, cols, took, f.get("detail")),
                  f.get("reason") == "prompt" and took < 15 and
                  SAYS[kind] in f.get("detail", "") and
                  len(events(n, "start")) == 2 and
                  not events(n, "ask_key") and
                  not [e for e in events(n, "line") if e["pid"] == pid] and
                  st(row(n)) == WORD[kind])
            drop(n)

        # --- D -----------------------------------------------------------
        for kind, cols, want in (
                ("resume", 100, SAYS["resume"]),
                ("resume", 45, SAYS["resume"]),
                ("home", 40, SAYS["home"]),
                ("folder", 100, '"Trust this folder?" (trust prompt)'),
                ("folder", 45, '"Trust this folder?" (trust prompt)'),
                ("switch", 100, '"Switch model?" (model_switch prompt)')):
            n = "d%s%d" % (kind, cols)
            plant(n)
            setctl(n, ask=kind)
            t0 = time.time()
            r = run("--revive", n, "--size", "%dx30" % cols, "--json")
            took = time.time() - t0
            f = final(r)
            check("D %s at %d columns: --revive stops at once (%.1fs), rc 1, "
                  "reason prompt, names it, nothing typed (%r)" % (
                      kind, cols, took, f.get("detail", f)),
                  r.returncode == 1 and f.get("reason") == "prompt" and
                  want in f.get("detail", "") and took < 15 and
                  "cancel" in screen(n) and untouched(n))
            drop(n)

        # --- E -----------------------------------------------------------
        n = "enodraw"
        plant(n)
        setctl(n, nodraw=99)
        r = run("--revive", n, "--no-message", "--json")
        until(lambda: events(n, "nodraw"), 15)
        s = row(n)
        check("E a revived claude that drew nothing: working, relaunching "
              "(rc %d, %r)" % (r.returncode, st(s)), r.returncode == 0 and
              st(s) == ("working", "restart", None, None, "relaunching"))
        w = run("--wait", n, "--state", "idle", "--timeout", "1500")
        check("E ... --wait --state idle does not return (rc %d)" %
              w.returncode, w.returncode != 0)
        s = row(n, DCH_AGENT_DRAW_MS="1", DCH_AGENT_STEP_MS="1")
        check("E ... past the limits: blocked, never_drew (%r)" % (st(s),),
              (s.get("state"), s.get("state_source"), s.get("relaunch")) ==
              ("blocked", "restart", "never_drew") and
              "claude drew nothing" in (s.get("state_reason") or ""))
        setctl(n, nodraw=99, trust_raw=1)
        s = until(lambda: row(n).get("prompt") and row(n), 8) or row(n)
        check("E ... it draws after all: its prompt, relaunch null (%r)" % (
            st(s),), "relaunch" in s and st(s) == (
                "blocked", "screen", "Trust this folder?", "trust", None))
        drop(n)

        n = "edraws"
        plant(n)
        setctl(n)
        r = run("--revive", n, "--json")
        s = row(n)
        check("E a revived claude that draws: message sent, relaunch null "
              "(rc %d, %r)" % (r.returncode, st(s)), r.returncode == 0 and
              "relaunch" in s and s["relaunch"] is None and
              s.get("state_source") != "restart")
        drop(n)

        n = "enew"
        spawn(n, "claude", "--resume", str(uuid.uuid4()), nodraw=99)
        until(lambda: events(n, "nodraw"), 15)
        s = row(n)
        check("E a new session's claude that drew nothing: as before (%r)" % (
            st(s),), "relaunch" in s and s["relaunch"] is None and
            s.get("state_source") != "restart")
        drop(n)

        # no agent; and one that ran a claude dch cannot start again (its
        # launch command is unknown), so it comes back without it
        for n, agent in (("esleep", False), ("enolaunch", True)):
            plant(n, ["sleep", "300"], agent)
            r = run("--revive", n, "--no-message", "--json")
            s = row(n)
            check("E %s, a revived program that is no agent itself: as before "
                  "(rc %d, %r)" % (n, r.returncode, st(s)),
                  "relaunch" in s and s["relaunch"] is None and
                  s.get("state_source") != "restart")
            drop(n)

        # --- F -----------------------------------------------------------
        trust = ["Trust this folder?", "", "  \u276f No, exit",
                 "    Yes, I trust this folder", "", "  " + HINTS]
        quoted = {"menu": ["\u23fa It shows:"] + MENU,
                  "trust": ["\u23fa It shows:"] + trust}

        def relaunch(verb, n, **ctl):
            """--revive of a planted n, or --restart of a live one, whose
            new claude has the knobs ctl; its result line."""
            if verb == "--revive":
                plant(n)
                setctl(n, **ctl)
                return final(run("--revive", n, "--json"))
            version("1.0.0")
            spawn(n, "claude", **ctl)
            until(lambda: "auto mode on" in screen(n), 15)
            version("2.0.0")
            return final(run("--restart", n, "--include-agents", "--json"))

        def typed_new(n):
            """What the relaunched claude was typed."""
            pid = (events(n, "start") or [{}])[-1].get("pid")
            return [e for e in events(n, "line", "key", "ask_key")
                    if e.get("pid") == pid]

        for verb in ("--revive", "--restart"):
            for what, rows in quoted.items():
                for ms in (LATE_MS, 150):
                    n = "f%s%s%d" % (verb[4:6], what, ms)
                    f = relaunch(verb, n, first=[[ms, rows]], above=rows)
                    check("F %s, %s quoted, the composer %d ms later: ok, "
                          "one message (%r)" % (verb, what, ms, f),
                          f.get("result") == "ok" and events(n, "first") and
                          len(typed_new(n)) == 1)
                    drop(n)
            # it goes and comes back: its second starts again
            n = "f%sback" % verb[4:6]
            f = relaunch(verb, n, first=[[500, trust], [900, ["Loading"]],
                                         [500, trust]])
            check("F %s, a quoted prompt twice, then the composer: ok, one "
                  "message (%r)" % (verb, f), f.get("result") == "ok" and
                  len(typed_new(n)) == 1)
            drop(n)
            # two prompts: the first goes before it has stood long enough
            n = "f%stwo" % verb[4:6]
            f = relaunch(verb, n, first=[[600, trust]], ask="switch",
                         ask_on="resume")
            check("F %s, a trust prompt, then a model switch: that one is "
                  "reported, nothing typed (%r)" % (verb, f),
                  f.get("reason") == "prompt" and "Switch model?" in
                  f.get("detail", "") and not typed_new(n))
            drop(n)
            # prompts that never stand long enough: the step limit still ends
            # it, on the one then up. A slow Mac can read the same of the two
            # twice, a second apart, and miss the other between: again then
            for i in range(5):
                n = "f%sflip%d" % (verb[4:6], i)
                if verb == "--revive":
                    plant(n)
                    setctl(n, ask="folder")
                else:
                    version("1.0.0")
                    spawn(n, "claude", ask="folder", ask_on="resume")
                    until(lambda: "auto mode on" in screen(n), 15)
                    version("2.0.0")
                p = subprocess.Popen(
                    [DCH, verb, n, "--json"] + (
                        ["--include-agents"] if verb == "--restart" else []),
                    stdout=subprocess.PIPE, text=True,
                    env=dict(os.environ, DCH_AGENT_STEP_MS="4000"))
                until(lambda: len(events(n, "start")) == (
                    1 if verb == "--revive" else 2), 20)
                t0, k = time.time(), 0
                while p.poll() is None and time.time() - t0 < 10:
                    k += 1
                    setctl(n, ask=("folder", "repository")[k % 2],
                           ask_on="resume")
                    time.sleep(0.4)
                took = time.time() - t0
                out = p.communicate(timeout=30)[0]
                f = final(subprocess.CompletedProcess([], 0, out, ""))
                safe = f.get("reason") == "prompt" and not typed_new(n)
                drop(n)
                if took > 2.5 or not safe:
                    break
            check("F %s, prompts that keep changing: reported at the step "
                  "limit (%.1fs, try %d), nothing typed (%r)" % (
                      verb, took, i + 1, f), safe and 2.5 < took < 8)

        # a claude that ends before its composer: said at once, not after
        # the step limit
        for what, ctl in (("silent", dict(draw_ms=60000)),
                          ("at a prompt", dict(first=[[60000, trust]]))):
            n = "fend%s" % what[:2]
            plant(n)
            setctl(n, **ctl)
            p = subprocess.Popen([DCH, "--revive", n, "--json"],
                                 stdout=subprocess.PIPE, text=True)
            pid = (until(lambda: events(n, "start"), 20) or [{}])[-1].get(
                "pid")
            if what != "silent":
                until(lambda: events(n, "first"), 10)
            t0 = time.time()
            if pid:
                os.kill(pid, signal.SIGKILL)
            out = p.communicate(timeout=90)[0]
            took = time.time() - t0
            f = final(subprocess.CompletedProcess([], 0, out, ""))
            check("F --revive, a claude that ends %s: claude_exited at once "
                  "(%.1fs, %r)" % (what, took, f), pid and took < 10 and
                  f.get("result") == "failed" and
                  f.get("reason") == "claude_exited" and
                  "the session ended" in f.get("detail", ""))
            drop(n)

        # --- G -----------------------------------------------------------
        version("1.0.0")
        ns = ["g0", "g1", "g2"]
        for n in ns:
            spawn(n, "claude", **(dict(ask="folder", ask_on="resume")
                                  if n == "g1" else {}))
        for n in ns:
            until(lambda: "auto mode on" in screen(n), 15)
        version("2.0.0")
        r = run("--restart", "--all", "--include-agents", "--json")
        res = {}
        for l in r.stdout.splitlines():
            o = json.loads(l)
            if "result" in o and "phase" not in o:
                res[o.get("name")] = (o["result"], o.get("reason"))
        check("G three restarted, one at a trust prompt: that one fails, the "
              "others are ok (%r)" % res,
              [res.get(n, ("",))[0] for n in ns] == ["ok", "failed", "ok"]
              and res["g1"][1] == "prompt")
        check("G ... nothing typed onto it, one message to each other",
              [len(typed_new(n)) for n in ns] == [1, 0, 1])
        for n in ns:
            drop(n)
        # each waits on its own clock: one after the other would be 3 s
        version("1.0.0")
        ns = ["h0", "h1", "h2", "h3"]
        for n in ns:
            spawn(n, "claude", ask="folder", ask_on="resume")
        for n in ns:
            until(lambda: "auto mode on" in screen(n), 15)
        version("2.0.0")
        p = subprocess.Popen([DCH, "--restart", "--all", "--include-agents",
                              "--json"], stdout=subprocess.PIPE, text=True)
        at = []
        for l in p.stdout:
            o = json.loads(l)
            if o.get("reason") == "prompt" and "phase" not in o:
                at.append(time.time())
        p.wait(30)
        check("G four at a prompt: reported together (%r s)" % [
            round(t - at[0], 1) for t in at], len(at) == 4 and
            at[-1] - at[0] < 2.5)
        for n in ns:
            drop(n)

        # --- H -----------------------------------------------------------
        long = [" Trust this " + "x" * 98]
        for n, lines, why, word in (
                # 2.1.280's menu; the caret on its third row
                ("hthird", ["    1. Resume from summary (recommended)",
                            "    2. Resume full session as-is",
                            "  \u276f 3. Don't ask me again", "",
                            "  " + HINTS], None, "resume_summary"),
                ("hbare", ["  \u276f Resume from summary",
                           "    Resume full session", "", "  " + HINTS],
                 None, "resume_summary"),
                ("hsecond", ["    1. Resume from summary",
                             "  \u276f 2. Resume full session", "",
                             "  " + HINTS], None, "resume_summary"),
                ("hone", ["  \u276f 1. Resume from summary",
                          "    2. Go back", "", "  " + HINTS], None, None),
                ("htwo", ["  \u276f 1. Go back",
                          "    2. Resume full session", "", "  " + HINTS],
                 None, None),
                ("hmid", ["  \u276f 1. Never Resume from summary",
                          "    2. Resume full session", "", "  " + HINTS],
                 None, None),
                ("hsplit", ["  \u276f 1. Resume from summary",
                            "    2. Go back", "", "  Resume full session",
                            "", "  " + HINTS], None, None),
                ("hword", ["  \u276f 1. Resume from summary",
                           "    2. Resume full sessions", "", "  " + HINTS],
                 None, None),
                ("habove", MENU[:2] + OTHER, None, None),
                ("htrustabove", WRAP + OPTS[:3] + MENU, None,
                 "resume_summary"),
                ("honeabove", [" Trust this folder?"] + OPTS[:3] + MENU,
                 None, "resume_summary"),
                ("hwrap", WRAP + OPTS, HOME, "trust"),
                ("hadd", [" Add and trust this", " folder?"] + OPTS,
                 "Add and trust this folder?", "trust"),
                ("hyes", WRAP + ["", " \u276f Yes, I trust it", "",
                                 " " + HINTS], None, None),
                ("hthree", [" Trust this repository", " and your home",
                            " folder?"] + OPTS, None, None),
                ("hgap", [WRAP[0], "", WRAP[1]] + OPTS, None, None),
                ("hasked", [" Trust this? If so,", " which one?"] + OPTS,
                 None, None),
                ("hplain", [" About this repository and",
                            " your home folder?"] + OPTS, None, None),
                ("hquoted", WRAP + OPTS[:3] + OTHER, None, None),
                ("hcaret", ["  \u276f a list"] + WRAP + [
                    "", "   No, exit", "   Yes, I trust it", "",
                    " " + HINTS], None, None),
                # no hints line: the one-row question alone counts
                ("hkeep", [" Trust this folder?", " Trust me on",
                           " that one?"] + OPTS[:-1] + [" done"],
                 "Trust this folder?", "trust"),
                ("h200", [long[0], " " + "y" * 89 + "?"] + OPTS,
                 long[0].strip() + " " + "y" * 89 + "?", "trust"),
                ("h201", [long[0], " " + "y" * 90 + "?"] + OPTS, None,
                 None)):
            p = os.path.join(tmp, n + ".txt")
            with open(p, "w") as f:
                f.write("\n".join(lines))
            spawn(n, "sh", "-c", 'cat "$1"; exec sleep 300', "sh", p,
                  size="130x30")
            up = until(lambda: lines[-1].strip() in screen(n))
            r = row(n)
            check("H %s: blocked, %r, %r (%r)" % (n, why, word, st(r)),
                  up and st(r) == ("blocked", "screen", why, word, None) and
                  (word or "prompt" not in r))
            drop(n)
    except Exception:
        traceback.print_exc()
        fails[0] += 1
    finally:
        for n in names:
            subprocess.run([DCH, "-k", n], capture_output=True, timeout=30)
        shutil.rmtree(tmp, ignore_errors=True)
    print("FAIL: %d" % fails[0] if fails[0] else "all checks passed")
    return 1 if fails[0] else 0


if __name__ == "__main__":
    sys.exit(main())
