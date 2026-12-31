"""`dch --say`: one gated message to the Claude Code sessions (#045).

Drives tests/fake_claude.py as `claude` first on PATH, with HOME and the
runtime dir temporary so no real ~/.claude or session is touched. Covers:
sent (typed and submitted), busy and shell (sent: Claude Code queues it,
and takes it once the turn ends; another message joins the queue), a dialog
and a draft, busy or not (nothing typed, no Enter on the dialog; the draft
left as it was, also under queued messages), not_claude (a plain sh
session), self (DCH_SESSION), a Claude typed into a shell, explicit names vs --all,
no_session, an old master, the --json shape (pure NDJSON), the re-pressed
Enter when one is eaten, not_submitted when every Enter is eaten, exit
codes, usage errors, and concurrency: several slow sessions cost about the
slowest one, and a fast one reports first. On dch-lite: every Claude session
is skipped/no_screen, nothing typed, exit 0.

Run:  python3 tests/say_test.py        (uses ./dch)
"""
import isolate  # noqa: F401  first (#930)
import json, os, shutil, socket, stat, subprocess, sys, tempfile
import threading, time, unicodedata

HERE = os.path.dirname(os.path.abspath(__file__))
DCH = os.path.abspath(os.environ.get("DCH", os.path.join(HERE, "..", "dch")))
TAG = str(os.getpid())
KEYS = ["detail", "name", "reason", "result"]


def run(*args, timeout=120, env=None):
    return subprocess.run([DCH] + list(args), capture_output=True, text=True,
                          timeout=timeout, env=env)


def until(fn, timeout=10.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        v = fn()
        if v:
            return v
        time.sleep(0.05)
    return fn()


def alive(pid):
    try:
        os.kill(pid, 0)
        return True
    except OSError:
        return False


def lines(out):
    """Text mode: {name: rest of its line}, and the number of lines."""
    ls = [l for l in out.splitlines() if l]
    return dict(l.split(": ", 1) for l in ls), len(ls)


def main():
    if not os.access(DCH, os.X_OK):
        print("FAIL: dch not executable at", DCH)
        return 1
    tmp = tempfile.mkdtemp(prefix="dchv")
    home = os.path.join(tmp, "home")
    fc = os.path.join(tmp, "fc")
    bindir = os.path.join(tmp, "bin")
    for d in (home, fc, bindir):
        os.mkdir(d)
    os.makedirs(os.path.join(home, ".claude", "sessions"), mode=0o700)
    shutil.copy(os.path.join(HERE, "fake_claude.py"),
                os.path.join(bindir, "claude"))
    p = os.path.join(bindir, "claude")
    os.chmod(p, os.stat(p).st_mode | stat.S_IXUSR)
    for k in list(os.environ):
        if k.startswith("CLAUDE") or k in ("DCH_SESSION", "DCH_SOCKET_DIR",
                                           "DCH_NO_DETECT"):
            del os.environ[k]
    os.environ.update(HOME=home, XDG_RUNTIME_DIR=tmp,
                      XDG_STATE_HOME=os.path.join(tmp, "state"),
                      FAKE_CLAUDE_DIR=fc,
                      PATH=bindir + os.pathsep + os.environ["PATH"])
    sockdir = os.path.join(tmp, "dch-%d" % os.getuid())
    os.chdir(tmp)
    names, pids = [], set()
    fails = 0

    def check(msg, cond):
        nonlocal fails
        print("  %s %s" % ("ok  " if cond else "FAIL", msg))
        if not cond:
            fails += 1

    def setctl(n, **ctl):
        with open(os.path.join(fc, n + ".ctl.tmp"), "w") as f:
            json.dump(ctl, f)
        os.rename(os.path.join(fc, n + ".ctl.tmp"),
                  os.path.join(fc, n + ".ctl"))

    def sess(base, *cmd, env=None, size="100x30", **ctl):
        n = "%s%s" % (base, TAG)
        names.append(n)
        setctl(n, **ctl)
        subprocess.run([DCH, "--spawn", n, "--size", size] + list(cmd),
                       capture_output=True, check=True,
                       env=dict(os.environ, **env) if env else None)
        return n

    def events(n):
        try:
            with open(os.path.join(fc, n + ".log")) as f:
                return [json.loads(l) for l in f if l.strip()]
        except OSError:
            return []

    def typed(n):
        return [e["text"] for e in events(n) if e["ev"] == "line"]

    def up(n):
        s = until(lambda: [e for e in events(n) if e["ev"] == "start"], 15)
        if s:
            pids.add(s[0]["pid"])
            # the fake logs "start" before it writes its session record,
            # and --say finds a Claude by that record: wait for it too, or
            # under load lite reports not_claude instead of no_screen
            rec = os.path.join(home, ".claude", "sessions",
                               "%d.json" % s[0]["pid"])
            until(lambda: os.path.exists(rec), 15)
            until(lambda: lite or "auto mode on" in run("--read", n).stdout)
        return s

    def idle(n):
        """The fake's turn is over (it paints "Working" while busy)."""
        return until(lambda: "Working" not in run("--read", n).stdout, 15)

    def say(*args, env=None):
        return run("--say", *args, env=env)

    lite = False
    try:
        probe = sess("probe", "sh")
        lite = run("--read", probe).returncode == 3
        run("-k", probe)
        names.remove(probe)

        # --- usage: exit 1, nothing on stdout ----------------------------
        for args, why in (([], "nothing"), (["x"], "no --"),
                          (["--", "hi"], "no names, no --all"),
                          (["x", "--all", "--", "hi"], "names and --all"),
                          (["x", "--"], "empty text"),
                          (["x", "--", " ", ""], "blank text"),
                          (["x", "-q", "--", "hi"], "unknown flag"),
                          (["x", "--", "!"], "a bare !"),
                          (["x", "--", "/"], "a bare /"),
                          (["x", "--", "!", " "], "a bare ! and a blank"),
                          # what is left once cleaned counts (#970)
                          (["x", "--", "\x1b\x07\x7f", "\u009b"], "ESC only"),
                          (["x", "--", "\x1b/"], "ESC and a bare /"),
                          (["x", "--", "!\x1b"], "a bare ! and ESC"),
                          (["x", "--", "\u00a0 \u00a0"], "U+00A0 only"),
                          (["x", "--", "\ufeff\u200a"], "U+FEFF only")):
            r = say(*args)
            check("usage error (%s): exit 1, stdout empty" % why,
                  r.returncode == 1 and r.stdout == "" and r.stderr)

        if lite:
            c = sess("lc", "claude")
            s = sess("ls", "sh")
            up(c)
            r = say("--all", "--", "hello", "there")
            got, n = lines(r.stdout)
            check("lite: claude session skipped/no_screen, sh not_claude, "
                  "exit 0", r.returncode == 0 and n == 2 and
                  got.get(c) == "skipped — the composer is not on screen"
                  and got.get(s) == "skipped — no claude runs in the "
                  "session")
            r = say(c, "nosuch" + TAG, "--json", "--", "hi")
            objs = [json.loads(l) for l in r.stdout.splitlines()]
            check("lite: --json no_screen + no_session, exit 1",
                  r.returncode == 1 and
                  sorted((o["reason"], o["result"]) for o in objs) ==
                  [("no_screen", "skipped"), ("no_session", "failed")])
            check("lite: nothing typed", typed(c) == [])
            r = say("--all", "--", "/x")
            check("lite: --all /x is a usage error, nothing typed",
                  r.returncode == 1 and r.stdout == "" and r.stderr and
                  typed(c) == [])
            r = say("--all", "--", "!x")
            check("lite: --all !x is a usage error, nothing typed",
                  r.returncode == 1 and r.stdout == "" and
                  len(r.stderr.splitlines()) == 1 and typed(c) == [])
            r = say(c, s, "--json", "--", "/model", "m")
            objs = sorted((o["name"] == c, o["reason"]) for o in
                          map(json.loads, r.stdout.splitlines()))
            check("lite: /command: no_screen / not_claude, nothing typed",
                  objs == [(False, "not_claude"), (True, "no_screen")] and
                  typed(c) == [])
            return finish(fails, tmp, names, pids)

        # --- --all: one result per session -------------------------------
        a = sess("sa", "claude")
        b = sess("sb", "claude")
        busy = sess("sbusy", "claude", busy=True)
        shl = sess("sshl", "claude", shell=True)
        dlg = sess("sdlg", "claude", dialog=True)
        bdlg = sess("sbdlg", "claude", busy=True, dialog=True)
        drf = sess("sdrf", "claude", draft="half typed")
        bdrf = sess("sbdrf", "claude", busy=True, draft="half typed")
        me = sess("sme", "claude")
        sh = sess("ssh", "sh")
        shc = sess("sshc", "sh")
        run("--run", shc, "claude")
        for n in (a, b, busy, shl, dlg, bdlg, drf, bdrf, me, shc):
            up(n)
        r = say("--all", "--", "resume", "work,", "limits are back",
                env=dict(os.environ, DCH_SESSION=me))
        print("     | " + r.stdout.rstrip().replace("\n", "\n     | "))
        got, n = lines(r.stdout)
        msg = "resume work, limits are back"
        check("--all: exit 0 (skips are not failures)", r.returncode == 0)
        check("--all: exactly one line per session", n == 11 and
              set(got) == {a, b, busy, shl, dlg, bdlg, drf, bdrf, me, sh,
                           shc})
        check("sent: text arrives and is submitted",
              got.get(a) == "sent" and got.get(b) == "sent" and
              typed(a) == [msg] and typed(b) == [msg] and
              until(lambda: any(e["ev"] == "turn" and e["text"] == msg
                                for e in events(a))))
        check("busy: sent, submitted, queued (not started) while busy",
              got.get(busy) == "sent" and typed(busy) == [msg] and
              not any(e["ev"] == "turn" for e in events(busy)) and
              "ctrl+enter to send now" in run("--read", busy).stdout and
              "❯ " + msg in run("--read", busy).stdout)
        check("shell (a background shell): sent and taken",
              got.get(shl) == "sent" and typed(shl) == [msg] and
              until(lambda: any(e["ev"] == "turn" and e["text"] == msg
                                for e in events(shl))))
        for n, d in ((dlg, "dialog"), (bdlg, "busy + dialog")):
            check("%s: skipped/prompt, nothing typed, no Enter on it" % d,
                  got.get(n) == "skipped — a prompt or dialog is waiting "
                  "for you" and not any(e["ev"] in ("line", "enter_dialog")
                                        for e in events(n)))
        setctl(dlg)
        check("dialog: no text left behind in the composer",
              until(lambda: "Try" in run("--read", dlg).stdout) and
              "resume" not in run("--read", dlg).stdout)
        # a reply quoting "Do you want to proceed?" above the composer,
        # with a subagent running, is not a prompt (Prosper #757)
        qt = sess("squote", "claude", quote=True, subagents=1)
        up(qt)
        r = say(qt, "--", "hi")
        check("quoted prompt above the composer: sent",
              r.returncode == 0 and lines(r.stdout)[0].get(qt) == "sent"
              and typed(qt) == ["hi"])
        for n, d in ((drf, "draft"), (bdrf, "busy + draft")):
            check("%s: skipped, draft untouched" % d,
                  got.get(n) == "skipped — the composer holds an unsent "
                  "draft" and typed(n) == [] and
                  "half typed" in run("--read", n).stdout and
                  "resume" not in run("--read", n).stdout)

        # --- busy with a message queued: another joins the queue --------
        r = say(busy, "--json", "--", "second")
        check("queued: a second message into the busy one is sent",
              r.returncode == 0 and json.loads(r.stdout or "{}") ==
              {"name": busy, "result": "ok", "reason": "", "detail": ""} and
              typed(busy) == [msg, "second"] and
              sum(e["ev"] == "line" for e in events(busy)) == 2)
        setctl(busy, busy=True, draft="mine")
        until(lambda: "mine" in run("--read", busy).stdout)
        r = say(busy, "--json", "--", "third")
        check("queued + draft: skipped/draft, nothing typed",
              json.loads(r.stdout or "{}").get("reason") == "draft" and
              typed(busy) == [msg, "second"])
        setctl(busy)
        check("busy over: both queued messages taken as turns, in order",
              until(lambda: [e["text"] for e in events(busy)
                             if e["ev"] == "turn"] == [msg, "second"], 15))
        check("self (DCH_SESSION): skipped, nothing typed",
              got.get(me) == "skipped — the session you are in" and
              typed(me) == [])
        check("plain sh: skipped/not_claude",
              got.get(sh) == "skipped — no claude runs in the session")
        check("claude typed into a shell: sent",
              got.get(shc) == "sent" and typed(shc) == [msg])

        # --- explicit names; --json ---------------------------------------
        idle(a)
        idle(b)
        r = say(b, "--", "only", "b")
        check("explicit name: only that session, one line, exit 0",
              r.returncode == 0 and r.stdout == "%s: sent\n" % b and
              typed(b) == [msg, "only b"] and typed(a) == [msg])
        idle(b)
        r = say(a, busy, "nosuch" + TAG, sh, "--json", "--", "json", "msg")
        objs = []
        try:
            objs = [json.loads(l) for l in r.stdout.splitlines()]
        except ValueError:
            pass
        check("--json: every stdout line is one JSON object, one per name",
              len(objs) == 4 == len(r.stdout.splitlines()) and
              all(isinstance(o, dict) and sorted(o) == KEYS for o in objs))
        by = {o.get("name"): o for o in objs if isinstance(o, dict)}
        check("--json: results and reasons",
              by.get(a) == {"name": a, "result": "ok", "reason": "",
                            "detail": ""} and
              by.get(busy, {}).get("result") == "ok" and
              by.get(sh, {}).get("reason") == "not_claude" and
              by.get("nosuch" + TAG, {}).get("result") == "failed" and
              by["nosuch" + TAG]["reason"] == "no_session")
        check("--json: a failure exits 1", r.returncode == 1)
        check("--json: the sent one got it", typed(a)[-1:] == ["json msg"])
        for n in (busy, shl, dlg, bdlg, drf, bdrf, me, sh, shc):
            run("-k", n)
            names.remove(n)

        # --- a one-line /command is typed as keys ------------------------
        idle(a)
        idle(b)
        na, nb = len(events(a)), len(events(b))
        r = say(a, "--json", "--", "/model", "opus")
        check("/command: --json ok",
              r.returncode == 0 and json.loads(r.stdout or "{}") ==
              {"name": a, "result": "ok", "reason": "", "detail": ""})
        check("/command: arrives as keys, no bracketed paste",
              typed(a)[-1:] == ["/model opus"] and
              not any(e["ev"] == "paste" for e in events(a)[na:]))
        sh = sess("ssh2", "sh")
        r = say(sh, "--json", "--", "/model", "opus")
        check("/command: not_claude skipped, nothing typed",
              json.loads(r.stdout or "{}").get("reason") == "not_claude"
              and typed(sh) == [])
        r = say("--all", "--", "/x")
        check("--all /x: exit 1, one stderr line, nothing typed",
              r.returncode == 1 and r.stdout == "" and
              len(r.stderr.splitlines()) == 1 and
              len(events(b)) == nb and typed(b) == [msg, "only b"])
        idle(a)
        r = say(b, "--", "/x\ny")
        check("two-line /text still pastes",
              r.returncode == 0 and
              any(e["ev"] == "paste" for e in events(b)[nb:]))
        idle(b)
        # the text never shows as typed: the say waits out DCH_AGENT_LAND_MS,
        # 3 s here, not its 30 s; an early submit is a line at the paste
        land = dict(os.environ, DCH_AGENT_LAND_MS="3000")
        # --- cleaned before it is typed (#970): one message, no key -------
        # the ESC[201~ ends the fake's paste, as it does Claude Code's; each
        # row a fresh fake, so one that goes wrong spoils no other
        end = "\x1b[201~"
        for what, verb, text, want, keys in (
                ("an end of paste, then a !command", "--say",
                 end + "!run echo X\r", "[201~!run echo X\n", 0),
                ("an end of paste, then a CR", "--say",
                 "look at this " + end + "\rsecond message\r",
                 "look at this [201~\nsecond message\n", 0),
                ("the first with U+009B", "--say",
                 "\u009b201~!run echo X\r", "201~!run echo X\n", 0),
                ("the second with U+009B", "--say",
                 "look at this \u009b201~\rsecond message\r",
                 "look at this 201~\nsecond message\n", 0),
                ("a raw 0x9b byte", "--say", "a\udc9b201~b", "a201~b", 0),
                ("c2, ESC, 9b: no U+009B is made", "--say",
                 # past the 32 bytes the composer is compared by
                 "x" * 40 + "\udcc2\x1b\udc9b201~b",
                 "x" * 40 + "\ufffd201~b", 0),
                ("broken UTF-8 at the start (#973)", "--say",
                 "caf\udce9 \udce2\udc82 x", "caf\ufffd \ufffd x", 0),
                ("broken UTF-8 in a /command", "--say", "/x\udcff y",
                 "/x\ufffd y", 1),
                ("--run, broken UTF-8", "--run", "\udcff go", "\ufffd go",
                 0),
                ("a blank and /x to one session", "--say", " /x", " /x", 0),
                ("/x<CR>hello stays a paste", "--say", "/x\rhello",
                 "/x\nhello", 0),
                ("CR LF line ends", "--say", "one\r\ntwo\r\n", "one\ntwo\n",
                 0),
                ("a coloured log", "--say",
                 "\x1b[31merror\x1b[0m: no file", "[31merror[0m: no file", 0),
                ("umlauts, an emoji, U+00A0: as they are", "--say",
                 "gr\u00fc\u00dfe \U0001f389 a\u00a0b",
                 "gr\u00fc\u00dfe \U0001f389 a\u00a0b", 0),
                # no width: the screen loses it, the text goes as it is (#976)
                ("a keycap emoji first", "--say", "1\ufe0f\u20e3 first step",
                 "1\ufe0f\u20e3 first step", 0),
                ("U+200B after a blank", "--say", "say \u200bnext",
                 "say \u200bnext", 0),
                ("U+FEFF after a blank", "--say", "say \ufeffnext",
                 "say \ufeffnext", 0),
                ("U+2028 after a blank", "--say", "say \u2028next",
                 "say \u2028next", 0),
                ("U+200E after a blank, --run", "--run", "say \u200enext",
                 "say \u200enext", 0),
                ("only U+200D: compared by it", "--say", "\u200d", "\u200d",
                 0),
                ("/x<U+0085>y is the command /xy", "--say", "/x\u0085y",
                 "/xy", 1),
                ("--run, an end of paste", "--run", end + "!run echo X\r",
                 "[201~!run echo X\n", 0),
                ("--run, ESC before a /command", "--run", "\x1b/x", "/x", 1),
                ("--run, /x<CR>hello", "--run", "/x\rhello", "/x\nhello",
                 0)):
            cl = sess("scl", "claude")
            up(cl)
            r = run(verb, cl, *(["--"] if verb == "--say" else []), text,
                    env=land)
            time.sleep(0.3)
            ev = [e["ev"] for e in events(cl)]
            check("cleaned, %s: sent, one message, no shell command" % what,
                  r.returncode == 0 and typed(cl) == [want] and
                  "bash" not in ev and ev.count("paste") == (not keys))
            run("-k", cl)
            os.unlink(os.path.join(fc, cl + ".log"))
            names.remove(cl)
        # --- the box shows our text another way (#977): composed as the
        # real Claude Code does, a joined emoji as its first part; typed as
        # it is. Another text there is not ours, however alike
        def nfd(s):
            return unicodedata.normalize("NFD", s)

        fam = "\U0001f468\u200d\U0001f469\u200d\U0001f467"
        for what, text, shows, ok in (
                ("an accent", nfd("caf\u00e9 au lait"), 0, 1),
                ("Cyrillic", nfd("\u041c\u043e\u0439 \u0444\u0430\u0439\u043b"),
                 0, 1),
                ("two accents on one", nfd("Ti\u1ebfng Vi\u1ec7t"), 0, 1),
                ("an accent at the 32nd byte", "x" * 31 + "e\u0301y", 0, 1),
                ("Korean, an accent on one",
                 nfd("\ud55c\uad6d\uc5b4 \ud14d\uc2a4\uac00\u0301"), 0, 1),
                ("kana", nfd("\u304c\u30d1\u30f4\u3094\u30f7\u30fa"), 0, 1),
                ("a joined emoji", "a " + fam + " b", "a \U0001f468 b", 1),
                ("a skin tone", "\U0001f44d\U0001f3fd b", "\U0001f44d b", 1),
                ("a skin tone, joined",
                 "\U0001f469\U0001f3fd\u200d\U0001f4bb b",
                 "\U0001f469 b", 1),
                ("a heart on fire", "\u2764\ufe0f\u200d\U0001f525 b",
                 "\u2764\ufe0f b", 1),
                ("flags", "\U0001f1e7\U0001f1ec\U0001f1e9\U0001f1ea b",
                 "\U0001f1e7\U0001f1e9 b", 1),
                ("a joined emoji before another",
                 "\U0001f9d4\u200d\u2642\ufe0f\U0001f937 b",
                 "\U0001f9d4\u200d\U0001f937 b", 1),
                ("another emoji", "\U0001f468 b", "\U0001f469 b", 0),
                ("another word after an accent", nfd("caf\u00e9 au"),
                 "caf\u00e9 ou", 0),
                ("an accent we did not type", "cafe au", "caf\u00e9 au", 0),
                ("an accent alone", nfd("\u00e9"), "\u0436", 0),
                ("another letter after ten accents", nfd("\u00e9" * 10) +
                 "abc", "\u00e9" * 10 + "abd", 0),
                ("an accent after a blank", "ae \u0301x", "a\u00e9x", 0),
                ("a kana mark on a letter", "a\u3099x", "bx", 0),
                ("other Korean", nfd("\ud55c\uad6d\uc5b4"),
                 "\uc911\uad6d\uc5b4", 0),
                ("other kana", nfd("\u304c\u304e"), "\u3060\u3062", 0),
                ("no emoji before U+200D", "a\u200d\U0001f389b", "ab", 0),
                ("a letter after it", "\U0001f468\u200dab", "\U0001f468b",
                 0)):
            cl = sess("scl", "claude", shows=shows or "composed")
            up(cl)
            r = say(cl, "--json", "--", text,
                    env=land if ok else dict(land, DCH_AGENT_LAND_MS="1500"))
            time.sleep(0.3)
            check("shown another way, %s: %s" % (
                      what, "sent as typed" if ok else "not_typed"),
                  json.loads(r.stdout or "{}").get("reason") ==
                  ("" if ok else "not_typed") and
                  typed(cl) == ([text] if ok else []))
            run("-k", cl)
            os.unlink(os.path.join(fc, cl + ".log"))
            names.remove(cl)

        # --- a tip over the empty composer takes the keys (#977) ----------
        rule = "\u2500" * 60
        tip = ["  Teach auto mode about your environment?",
               "  Auto mode works better when it knows your environment. "
               "Takes about a minute.",
               "  \u276f 1. Yes", "    2. Not now", "    3. Don't show again",
               "  enter to confirm \u00b7 esc to cancel"]
        for what, above, ok in (
                ("up", ["\u23fa ok", rule] + tip, 0),
                ("quoted, a blank row under it", ["\u23fa ok", rule] + tip +
                 [""], 1),
                ("quoted without its rule", ["\u23fa ok"] + tip, 1),
                ("quoted, its rule indented", ["\u23fa so:", "  " + rule] +
                 tip, 1),
                ("quoted, prose under it", ["\u23fa ok", rule] + tip +
                 ["  That is the tip."], 1),
                # more rows than dch looks at, all indented: the first of
                # those is not the screen's first (#983)
                ("quoted without its rule, under 24 indented rows",
                 ["\u23fa so:"] + ["  row %d" % k for k in range(24)] + tip,
                 1)):
            cl = sess("scl", "claude", above=above, size="100x40"
                      if len(above) > 20 else "100x30")
            up(cl)
            r = say(cl, "--json", "--", "hi", env=land)
            check("a tip %s: %s" % (what, "sent" if ok else
                                    "prompt, nothing typed"),
                  json.loads(r.stdout or "{}").get("reason") ==
                  ("" if ok else "prompt") and
                  typed(cl) == (["hi"] if ok else []) and
                  any(e["ev"] == "paste" for e in events(cl)) == bool(ok))
            run("-k", cl)
            os.unlink(os.path.join(fc, cl + ".log"))
            names.remove(cl)
        nb = len(events(b))
        for t in ("\x1b/clear", "/clear\n", "/clear\t", "!ls\nx",
                  " /clear", "\t/clear", "\n\r /clear", " !ls",
                  "\u00a0/clear", "\ufeff/clear", "\u3000 !ls",
                  "\u2003\u2028/clear"):
            r = say("--all", "--", t, env=land)
            check("--all %r: refused as a command, nothing typed" % t,
                  r.returncode == 1 and r.stdout == "" and
                  "a /command" in r.stderr and len(events(b)) == nb)

        # --- a one-line !command is typed as keys: bash mode --------------
        bs = sess("sbash", "claude")
        bm = sess("sbmode", "claude", bash=True)
        up(bs)
        up(bm)
        nb = len(events(bs))
        r = say(bs, "--json", "--", "!", "echo", "hi")
        check("!command: --json ok",
              r.returncode == 0 and json.loads(r.stdout or "{}") ==
              {"name": bs, "result": "ok", "reason": "", "detail": ""})
        check("!command: arrives as keys (no paste), a bash submit",
              not any(e["ev"] == "paste" for e in events(bs)[nb:]) and
              [e["text"] for e in events(bs) if e["ev"] == "bash"] ==
              [" echo hi"] and typed(bs) == [])
        r = say(bm, "--json", "--", "!ls")
        check("composer already in bash mode: skipped/draft, nothing typed",
              r.returncode == 0 and
              json.loads(r.stdout or "{}").get("reason") == "draft" and
              not any(e["ev"] in ("paste", "line", "bash")
                      for e in events(bm)) and
              "!ls" not in run("--read", bm).stdout.replace(" ", "")
              .replace("\xa0", ""))
        nb = len(events(bs))
        r = say("--all", "--", "!x")
        check("--all !x: exit 1, one stderr line, nothing typed",
              r.returncode == 1 and r.stdout == "" and
              len(r.stderr.splitlines()) == 1 and len(events(bs)) == nb)
        r = say(bs, "--", "!x\ny", env=land)
        check("!text with a control byte pastes, not typed",
              any(e["ev"] == "paste" for e in events(bs)[nb:]) and
              not any(e["ev"] == "bash" for e in events(bs)[nb:]))
        for n in (bs, bm):
            run("-k", n)
            names.remove(n)

        # --- old master: failed/old_master -------------------------------
        old = os.path.join(sockdir, "old%s.sock" % TAG)
        srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        srv.bind(old)
        srv.listen(8)

        def oldmaster():
            # predates MSG_CMD: answers every verb with DCH_ST_UNSUP
            while True:
                try:
                    conn, _ = srv.accept()
                except OSError:
                    return
                conn.settimeout(2)
                try:
                    if conn.recv(4096):
                        conn.sendall(bytes([11, 5, 0]))
                except OSError:
                    pass
                conn.close()
        threading.Thread(target=oldmaster, daemon=True).start()
        r = say("old" + TAG, "--json", "--", "hi")
        srv.close()
        os.unlink(old)
        check("old master: failed/old_master, exit 1",
              r.returncode == 1 and
              json.loads(r.stdout or "{}").get("reason") == "old_master")

        # --- eaten Enters: pressed again; all eaten: not_submitted -------
        ea = sess("seat", "claude", eat_enters=2)
        nx = sess("snx", "claude", eat_enters=99)
        up(ea)
        up(nx)
        fast = dict(os.environ, DCH_AGENT_REENTER_MS="1000")
        r = say(ea, nx, "--", "eaten", env=fast)
        got, n = lines(r.stdout)
        check("eaten Enters: re-pressed until it took",
              got.get(ea) == "sent" and typed(ea) == ["eaten"] and
              sum(e["ev"] == "enter_eaten" for e in events(ea)) == 2)
        check("every Enter eaten: failed/not_submitted, exit 1",
              got.get(nx) == "failed — the message stayed in the composer "
              "through every Enter" and typed(nx) == [] and
              r.returncode == 1)
        # a "!" text left behind would run on the person's next Enter (#635)
        bx = sess("sbnx", "claude", eat_enters=99)
        bt = sess("sbnt", "claude", key_cap=5)
        up(bx)
        up(bt)
        # its byte that is no UTF-8 is U+FFFD there, and still ours (#973)
        r = say(bx, "--json", "--", "!", "echo", "left\udcff", env=fast)
        o = json.loads(r.stdout or "{}")
        check("!text, every Enter eaten: not_submitted, taken back, back to "
              "an empty prompt", r.returncode == 1 and
              o.get("reason") == "not_submitted" and
              "taken back" in o.get("detail", "") and
              until(lambda: "❯" in run("--read", bx).stdout and
                    "echoleft" not in run("--read", bx).stdout
                    .replace(" ", "").replace("\xa0", ""), 5) and
              not any(e["ev"] == "bash" for e in events(bx)))
        r = say(bt, "--json", "--", "!", "echo", "left",
                env=dict(os.environ, DCH_AGENT_LAND_MS="2000"))
        o = json.loads(r.stdout or "{}")
        check("!text that never lands whole: not_typed, taken back, back to "
              "an empty prompt", r.returncode == 1 and
              o.get("reason") == "not_typed" and
              "taken back" in o.get("detail", "") and
              until(lambda: "❯" in run("--read", bt).stdout and
                    "!echo" not in run("--read", bt).stdout
                    .replace(" ", "").replace("\xa0", ""), 5) and
              not any(e["ev"] == "bash" for e in events(bt)))
        bk = sess("sbk", "claude", key_cap=5, type_on_kill="zzz")
        up(bk)
        r = say(bk, "--json", "--", "!", "echo", "left",
                env=dict(os.environ, DCH_AGENT_LAND_MS="2000"))
        o = json.loads(r.stdout or "{}")
        check("!text, take-back stops early: not_typed, told it may be left "
              "in bash mode", r.returncode == 1 and
              o.get("reason") == "not_typed" and
              "bash mode, so clear it before pressing Enter" in
              o.get("detail", "") and "taken back" not in o.get("detail", ""))
        for n in (ea, nx, bx, bt, bk):
            run("-k", n)
            names.remove(n)

        # --- /exit to a session that ends with Claude: sent (MED-VT1) ----
        for what, ctl in (("ends at once", {}),
                          ("lingers 3 s", {"die_ms": 3000}),
                          ("quits partway", {"exit_ms": 1200})):
            xs = sess("sx", "claude", **ctl)
            up(xs)
            r = say(xs, "--json", "--", "/exit")
            check("--say /exit, Claude %s: ok, rc 0" % what,
                  r.returncode == 0 and
                  json.loads(r.stdout or "{}").get("result") == "ok")
            run("-k", xs)
            names.remove(xs)

        # --- socket unlinked mid-send is not "sent" (LOW-VU1) ------------
        gs = sess("gx", "claude", eat_enters=99)
        up(gs)
        sk = os.path.join(sockdir, gs + ".sock")
        pr = subprocess.Popen([DCH, "--say", gs, "--json", "--", "hello", "there"],
                              stdout=subprocess.PIPE, text=True,
                              env=dict(os.environ, DCH_AGENT_REENTER_MS="1000"))
        unlinked = False
        if until(lambda: any(e["ev"] == "enter_eaten" for e in events(gs)), 15):
            try:
                os.rename(sk, sk + ".aside")  # no heal: stays gone until put back
                unlinked = True
            except OSError:
                pass
        try:
            out = pr.communicate(timeout=60)[0]
        except subprocess.TimeoutExpired:
            pr.kill()
            out = ""
        j = json.loads(out or "{}")
        check("--say, socket unlinked mid-send: failed/not_submitted",
              unlinked and j.get("result") == "failed" and
              j.get("reason") == "not_submitted")
        if unlinked:
            os.rename(sk + ".aside", sk)
        run("-k", gs)
        names.remove(gs)

        # --- DCH_DEBUG trace: 0600, no typed bytes, no symlink (#640) ----
        tr = os.path.join(tmp, "trace.log")
        mk = "zqx7marker"
        t1 = sess("tr", "claude", env=dict(DCH_DEBUG=tr))
        up(t1)
        say(t1, "--", mk, env=dict(os.environ, DCH_DEBUG=tr))
        time.sleep(0.5)
        body = open(tr, errors="replace").read() if os.path.exists(tr) else ""
        check("trace: file exists, has push lines", "push fd=" in body)
        check("trace: mode 0600", os.path.exists(tr) and
              stat.S_IMODE(os.stat(tr).st_mode) == 0o600)
        check("trace: no typed marker, no last= byte field",
              mk not in body and "last=" not in body)
        run("-k", t1)
        names.remove(t1)
        tgt = os.path.join(tmp, "target.log")
        lnk = os.path.join(tmp, "link.log")
        open(tgt, "w").close()
        os.symlink(tgt, lnk)
        t2 = sess("tl", "claude", env=dict(DCH_DEBUG=lnk))
        up(t2)
        say(t2, "--", mk, env=dict(os.environ, DCH_DEBUG=lnk))
        time.sleep(0.5)
        run("-k", t2)
        names.remove(t2)
        check("trace: a symlink at DCH_DEBUG is not followed",
              os.path.getsize(tgt) == 0)

        # WG3: marker typed key by key (--send, one char per call)
        tr = os.path.join(tmp, "trace-keys.log")
        t3 = sess("tk", "claude", env=dict(DCH_DEBUG=tr))
        up(t3)
        for c in "zqx7kk":
            run("--send", t3, c, env=dict(os.environ, DCH_DEBUG=tr))
        time.sleep(0.5)
        body = open(tr, errors="replace").read() if os.path.exists(tr) else ""
        check("trace: key-by-key typing leaves no marker (and wrote a trace)",
              "push fd=" in body and "zqx7kk" not in body and "last=" not in body)
        run("-k", t3)
        names.remove(t3)

        # WG1/WG2: a client call that traces (--spawn), bounded
        def spawn_traced(base, path, keep=False):
            n = "%s%s" % (base, TAG)
            names.append(n)
            try:
                subprocess.run([DCH, "--spawn", n, "--size", "100x30",
                                "sleep", "60"], capture_output=True,
                               timeout=10, env=dict(os.environ, DCH_DEBUG=path))
                ok = True
            except subprocess.TimeoutExpired:
                ok = False  # run() kills the child it spawned on timeout
            if not keep:
                run("-k", n, timeout=20)
                names.remove(n)
            return ok

        # WG1: FIFO at DCH_DEBUG must not hang the client
        ff = os.path.join(tmp, "fifo.log")
        os.mkfifo(ff)
        check("trace: a FIFO at DCH_DEBUG does not hang dch",
              spawn_traced("tf", ff))

        # WG2: a hard link at DCH_DEBUG is refused, target untouched
        hl = os.path.join(tmp, "hard.log")
        hv = os.path.join(tmp, "hard.target")
        with open(hv, "w") as f:
            f.write("keep")
        os.chmod(hv, 0o644)
        os.link(hv, hl)
        spawn_traced("th", hl)
        st = os.stat(hv)
        check("trace: a hard link at DCH_DEBUG is not appended/chmodded",
              st.st_size == 4 and stat.S_IMODE(st.st_mode) == 0o644)

        # #647 (QA NIT-WK1): a pty slave at DCH_DEBUG is no master ctty
        # (ps tty column: ?? on macOS, ? on Linux)
        mfd, sfd = os.openpty()
        os.set_blocking(mfd, False)
        try:
            spawn_traced("tp", os.ttyname(sfd), keep=True)
            n = "tp%s" % TAG
            ps = subprocess.run(["ps", "-axo", "pid=,tty=,command="],
                                capture_output=True, text=True,
                                errors="replace").stdout
            rows = [l.split(None, 2) for l in ps.splitlines()
                    if "--master-of" in l and n in l]
            try:
                got = os.read(mfd, 4096)
            except BlockingIOError:
                got = b""
            ok = bool(rows) and all(r[1] in ("?", "??") for r in rows) and got == b""
            if not ok:
                print("      | ps rows %r, read %r" % (rows, got))
            check("trace: a pty slave at DCH_DEBUG is no master ctty, gets no bytes", ok)
        finally:
            run("-k", "tp%s" % TAG, timeout=20)
            names.remove("tp%s" % TAG)
            os.close(mfd)
            os.close(sfd)

        # --- concurrency: about the slowest session, not the sum ---------
        # Each slow one: two eaten Enters, 3 s apart = 6 s+; five in a row
        # would take 30 s+.
        slow = [sess("sc%d" % k, "claude", eat_enters=2) for k in range(5)]
        quick = sess("sq", "claude")
        for n in slow + [quick]:
            up(n)
        t0 = time.time()
        r = say(*(slow + [quick]), "--", "together",
                env=dict(os.environ, DCH_AGENT_REENTER_MS="3000"))
        dt = time.time() - t0
        print("     | %.1fs: " % dt +
              r.stdout.rstrip().replace("\n", "\n     | "))
        got, n = lines(r.stdout)
        check("concurrent: all sent, exit 0", r.returncode == 0 and n == 6
              and all(got.get(s) == "sent" for s in slow + [quick]))
        check("concurrent: %.1fs, well under the 30s+ sum" % dt, dt < 20)
        check("concurrent: results print as each finishes (the quick one, "
              "named last, first)",
              r.stdout.splitlines()[0] == "%s: sent" % quick)
        return finish(fails, tmp, names, pids)
    except Exception:
        import traceback
        traceback.print_exc()
        finish(fails, tmp, names, pids)
        return 1


def finish(fails, tmp, names, pids):
    for n in names:
        subprocess.run([DCH, "-k", n], capture_output=True)
    time.sleep(0.3)
    for p in pids:          # safety net: only the fakes this test started
        if alive(p):
            try:
                os.kill(p, 9)
            except OSError:
                pass
    shutil.rmtree(tmp, ignore_errors=True)
    if fails:
        print("FAIL: %d --say check(s) failed" % fails)
        return 1
    print("PASS: --say")
    return 0


if __name__ == "__main__":
    sys.exit(main())
