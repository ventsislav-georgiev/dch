"""`dch --view-agent <name> <id|main>` (#713, Prosper #2050/#2053): switch a
Claude Code's main view to a subagent (or main) through the /tasks dialog.

Drives tests/fake_claude.py as `claude` with its tasks knob: a "Background"
list in Claude Code 2.1.332's layout (#832) (shell rows, local agents, the
"main" leader row while viewing an agent), its transcript stamped with a
version and its subagents' files on disk. The fake logs every byte it reads.
Covers: switching to the 2nd and the 3rd subagent behind a shell row (the
second from viewing-agent, past the main row), a label cut with "…",
ambiguous, not_listed (no such id, ended, failed, a blocking agent: no key
at all, its --ls-json row run_in_background false, #792; a label missing from the dialog: from main closed with Esc, from
viewing-agent with f on main and the detail saying so), prompt_not_empty
(no byte after the gate), not_claude, main from viewing-agent,
already_main (Esc), rows outside "Background agents" (a Completed row, the
"Earlier in this session" row; #832), one task straight into its detail pane (the target: f;
another: Space), a busy Claude (#831: switched, the dialog the screen's
bottom block; refused busy on another version), another Claude Code version (refused
unverified before /tasks, no key at all; #832), a main row that appears between
the reads (f on it, not Esc), DCH_NO_DETECT, and the text-mode shape.
#724 (QA 1.200.0): rows painted as icon + name column + facts (and a name
column cut at 50), a reply's "Background" line above a busy line, only a
line's top-level "version" (C1, C2), descriptions over 200 bytes shown
whole (ASCII, CJK), a shell row equal to the description.
#879 (QA 1.275.0): a busy turn that ends mid-drive (0.1, 0.5, 1 s in,
between two Downs, in a detail pane: switched; a refusal then: closed),
a Space the detail pane ignores (dialog_open), list and pane at 56-80 columns.
Every row: no Ctrl-C (03) and no x (78) byte after /tasks, Esc only where
the close rule allows it and never while the fake views an agent. On
dch-lite: every Claude row is refused no_screen, nothing typed.

The fake approximates Claude Code's rendering; it is not Claude Code.

Run:  python3 tests/view_agent_test.py        (uses ./dch)
"""
import isolate  # noqa: F401  first (#930)
import json, os, re, shutil, signal, stat, subprocess, sys, tempfile, threading, time

HERE = os.path.dirname(os.path.abspath(__file__))
DCH = os.path.abspath(os.environ.get("DCH", os.path.join(HERE, "..", "dch")))
TAG = str(os.getpid())
V = "2.1.332"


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


def ag(i, desc, state="running", bg=True, **kw):
    return dict({"id": i, "type": "general-purpose", "desc": desc,
                 "state": state, "bg": bg}, **kw)


def row(label, i=None, kind="agent"):
    return {"label": label, "id": i, "kind": kind}


SHELL = row("sleep 300", kind="shell")


def main():
    if not os.access(DCH, os.X_OK):
        print("FAIL: dch not executable at", DCH)
        return 1
    tmp = tempfile.mkdtemp(prefix="dchva")
    home, fc, bindir = (os.path.join(tmp, d) for d in ("home", "fc", "bin"))
    for d in (home, fc, bindir):
        os.mkdir(d)
    os.makedirs(os.path.join(home, ".claude", "sessions"), mode=0o700)
    p = os.path.join(bindir, "claude")
    shutil.copy(os.path.join(HERE, "fake_claude.py"), p)
    os.chmod(p, os.stat(p).st_mode | stat.S_IXUSR)
    for k in list(os.environ):
        if k.startswith("CLAUDE") or k in ("DCH_SESSION", "DCH_SOCKET_DIR",
                                           "DCH_NO_DETECT"):
            del os.environ[k]
    os.environ.update(HOME=home, XDG_RUNTIME_DIR=tmp,
                      XDG_STATE_HOME=os.path.join(tmp, "state"),
                      FAKE_CLAUDE_DIR=fc,
                      PATH=bindir + os.pathsep + os.environ["PATH"])
    os.chdir(tmp)
    names = []
    fails = 0

    def check(msg, cond, extra=""):
        nonlocal fails
        print("  %s %s%s" % ("ok  " if cond else "FAIL", msg,
                             "" if cond else " (%s)" % (extra,)))
        if not cond:
            fails += 1

    def events(n):
        try:
            with open(os.path.join(fc, n + ".log")) as f:
                return [json.loads(l) for l in f if l.strip()]
        except OSError:
            return []

    def sess(base, tasks=None, cmd=("claude",), size="100x30", **ctl):
        n = "%s%s" % (base, TAG)
        names.append(n)
        if tasks is not None:
            ctl["tasks"] = tasks
        with open(os.path.join(fc, n + ".ctl"), "w") as f:
            json.dump(ctl, f)
        subprocess.run([DCH, "--spawn", n, "--size", size] + list(cmd),
                       capture_output=True, check=True)
        if cmd == ("claude",):
            s = until(lambda: [e for e in events(n) if e["ev"] == "start"], 15)
            if s:
                rec = os.path.join(home, ".claude", "sessions",
                                   "%d.json" % s[0]["pid"])
                until(lambda: os.path.exists(rec), 15)
                until(lambda: lite or "auto mode on" in run("--read",
                                                            n).stdout, 15)
        return n

    def view(n, target, env=None, json_=True):
        """Run the verb; (rc, parsed json or stderr, events it caused)."""
        k = len(events(n))
        r = run("--view-agent", n, target, *(["--json"] if json_ else []),
                env=dict(os.environ, **env) if env else None)
        time.sleep(0.3)     # the fake logs a last key after dch returned
        ev = events(n)[k:]
        if json_:
            try:
                o = json.loads(r.stdout)
            except ValueError:
                o = {"raw": r.stdout, "err": r.stderr}
        else:
            o = r.stderr
        return r.returncode, o, ev

    def viewing(n, env=None):
        """--ls-json's "viewing" of session n (#796), "-" when absent."""
        r = run("--ls-json", env=dict(os.environ, **env) if env else None)
        for o in json.loads(r.stdout):
            if o.get("name") == n:
                return o.get("viewing", "-")
        return None

    def keys(ev):
        """(bytes after /tasks opened, lone Escs with the view then)."""
        i = next((k for k, e in enumerate(ev) if e["ev"] == "tasks_open"),
                 None)
        after = [e for e in ev[i:] if e["ev"] == "byte"] if i is not None \
            else []
        esc = [e for k, e in enumerate(after) if e["text"] == "1b" and
               not (k + 1 < len(after) and after[k + 1]["text"] == "5b")]
        return after, esc

    def safe(what, ev, escs=0):
        after, esc = keys(ev)
        check("%s: no Ctrl-C or x after /tasks" % what,
              not [e for e in after if e["text"] in ("03", "78")],
              [e["text"] for e in after])
        check("%s: %d Esc, never while viewing an agent" % (what, escs),
              len(esc) == escs and all(e.get("view") is None and e.get("dlg")
                                       for e in esc), esc)
        check("%s: nothing stopped or killed" % what,
              not [e for e in ev if e["ev"] in ("kill", "stop")],
              [e for e in ev if e["ev"] in ("kill", "stop")])

    def append_line(o):
        """One more transcript line, in Claude Code's compact JSON."""
        d = os.path.join(home, ".claude", "projects", "-fake")
        f = max((os.path.join(d, x) for x in os.listdir(d)
                 if x.endswith(".jsonl")), key=os.path.getmtime)
        with open(f, "a") as fh:
            fh.write(json.dumps(o, separators=(",", ":")) + "\n")

    def views(ev):
        return [e["text"] for e in ev if e["ev"] == "view"]

    def is_(o, result, reason=""):
        return isinstance(o, dict) and o.get("result") == result and \
            o.get("reason") == reason and \
            sorted(o) == ["detail", "name", "reason", "result"]

    global lite
    try:
        # --- switch to the 2nd and the 3rd subagent behind a shell row ---
        three = [ag("a1", "Explore the parser"), ag("a2", "Write the tests"),
                 ag("a3", "Review the docs")]
        n = sess("sw", {"version": V, "agents": three,
                        "rows": [SHELL, row("Explore the parser", "a1"),
                                 row("Write the tests", "a2"),
                                 row("Review the docs", "a3")]})
        lite = run("--read", n).returncode == 3
        rc, o, ev = view(n, "a2")
        if lite:
            check("lite: refused no_screen, exit 1, nothing typed",
                  rc == 1 and is_(o, "refused", "no_screen") and
                  not [e for e in ev if e["ev"] == "byte"], (rc, o))
            check("#796 lite: no viewing key", viewing(n) == "-",
                  viewing(n))
            c = sess("lnc", cmd=("sh",))
            rc, o, ev = view(c, "main")
            check("lite: a plain shell is not_claude", rc == 1 and
                  is_(o, "refused", "not_claude"), (rc, o))
            return fails
        check("2nd subagent behind a shell: switched, exit 0",
              rc == 0 and is_(o, "switched"), (rc, o))
        check("2nd subagent: the fake views a2", views(ev) == ["a2"],
              views(ev))
        v = until(lambda: viewing(n) == "a2", 5)
        check("#796: viewing an agent: its id", v, viewing(n))
        safe("2nd subagent", ev)
        rc, o, ev = view(n, "a3")
        check("3rd subagent, from viewing a2 (main row first): switched",
              rc == 0 and is_(o, "switched") and views(ev) == ["a3"],
              (rc, o, views(ev)))
        safe("3rd subagent", ev)

        # --- a truncated label ---------------------------------------------
        n = sess("tr", {"version": V, "agents": [
            ag("t1", "Investigate the flaky login test on CI")],
            "rows": [SHELL, row("Investigate the flaky…", "t1")]})
        rc, o, ev = view(n, "t1")
        check("a label cut with …: switched", rc == 0 and is_(o, "switched")
              and views(ev) == ["t1"], (rc, o, views(ev)))
        safe("cut label", ev)

        # --- ambiguous: late refusal from main, closed with Esc ------------
        n = sess("am", {"version": V, "agents": [ag("b1", "Run checks"),
                                                 ag("b2", "Run checks")],
                        "rows": [SHELL, row("Run checks", "b1"),
                                 row("Run checks", "b2")]})
        rc, o, ev = view(n, "b1")
        check("two rows read the description: ambiguous, exit 1",
              rc == 1 and is_(o, "refused", "ambiguous"), (rc, o))
        check("ambiguous: the list closed by Esc, the view untouched",
              views(ev) == [] and
              [e["text"] for e in ev if e["ev"] == "tasks_close"] == ["esc"],
              ev[-3:])
        safe("ambiguous", ev, escs=1)

        # X7a (#739): same description, only e2 shown: targeting e1 is ambiguous
        n = sess("xq", {"version": V, "agents": [ag("e1", "Explore"),
                                                  ag("e2", "Explore")],
                         "rows": [SHELL, row("Explore", "e2")]})
        rc, o, ev = view(n, "e1")
        check("X7a: a same-description agent not shown: ambiguous, no f",
              rc == 1 and is_(o, "refused", "ambiguous") and views(ev) == [],
              (rc, o, views(ev)))
        safe("X7a", ev, escs=1)

        # --- not_listed before any key: missing, ended, failed, blocking ---
        n = sess("nl", {"version": V, "agents": [
            ag("c1", "Done already", "done"), ag("c2", "Broke", "failed"),
            ag("c3", "Blocking one", bg=False), ag("c4", "Live one")],
            "rows": [SHELL, row("Live one", "c4")]})
        for tid, what in (("nope", "no such id"), ("c1", "ended"),
                          ("c2", "failed"), ("c3", "a blocking agent")):
            rc, o, ev = view(n, tid)
            check("%s: not_listed, exit 1, no key sent" % what,
                  rc == 1 and is_(o, "refused", "not_listed") and
                  not [e for e in ev if e["ev"] == "byte"], (rc, o))
        rc, o, ev = view(n, "c1")
        check("ended: detail names it and says why it is not in /tasks",
              o.get("detail") == "subagent c1 ended its turn; an agent whose "
              "turn ended is not in /tasks, even while its shells run", o)
        # #792: the --ls-json row says the rule the refusal reads
        rc, o, ev = view(n, "c3")
        sub = {}
        for r in json.loads(run("--ls-json").stdout):
            if r.get("name") == n:
                sub = {s["id"]: s.get("run_in_background", "-")
                       for s in r.get("subagents") or []}
        check("#792: blocking: detail says foreground; its row "
              "run_in_background false, the live one's true (%s, %s)"
              % (o.get("detail"), sub),
              "runs in the foreground" in o.get("detail", "") and
              sub.get("c3") is False and sub.get("c4") is True)
        rc, o, ev = view(n, "c4")
        check("#792: backgrounded (run_in_background true): no foreground "
              "refusal (%s)" % o, "foreground" not in o.get("detail", ""))

        # --- not_listed late: the label missing from the dialog ------------
        n = sess("lm", {"version": V, "agents": [ag("d1", "Hidden agent"),
                                                 ag("d2", "Shown agent")],
                        "rows": [SHELL, row("Shown agent", "d2")]})
        rc, o, ev = view(n, "d1")
        check("missing from the dialog, on main: not_listed",
              rc == 1 and is_(o, "refused", "not_listed"), (rc, o))
        check("missing, on main: closed with Esc, the view untouched",
              views(ev) == [], views(ev))
        safe("missing on main", ev, escs=1)
        n = sess("lv", {"version": V, "view": "d2",
                        "agents": [ag("d1", "Hidden agent"),
                                   ag("d2", "Shown agent")],
                        "rows": [SHELL, row("Shown agent", "d2")]})
        rc, o, ev = view(n, "d1")
        check("missing, viewing an agent: not_listed, detail says the view "
              "moved to main", rc == 1 and is_(o, "refused", "not_listed")
              and "view moved to main" in o.get("detail", ""), (rc, o))
        check("missing, viewing an agent: f on main", views(ev) == ["main"],
              views(ev))
        safe("missing viewing an agent", ev)

        # --- prompt_not_empty: no byte after the gate ----------------------
        n = sess("pn", {"version": V, "agents": [ag("e1", "Some agent")],
                        "rows": [row("Some agent", "e1")]}, draft="hello")
        rc, o, ev = view(n, "e1")
        check("a draft in the composer: prompt_not_empty, no byte sent",
              rc == 1 and is_(o, "refused", "prompt_not_empty") and
              not [e for e in ev if e["ev"] == "byte"], (rc, o))
        # a prompt up: --say's code
        n = sess("pd", {"version": V, "agents": [ag("e2", "Some agent")],
                        "rows": [row("Some agent", "e2")]}, dialog=True)
        rc, o, ev = view(n, "e2")
        check("a prompt up: --say's prompt code, no byte sent",
              rc == 1 and is_(o, "refused", "prompt") and
              not [e for e in ev if e["ev"] == "byte"], (rc, o))
        check("#796: a prompt covering the composer: no viewing key",
              viewing(n) == "-", viewing(n))

        # #796: the /tasks dialog in the composer's place, viewing an agent
        t = sess("tv", {"version": V, "view": "h1",
                        "agents": [ag("h1", "Viewed one")],
                        "rows": [row("Viewed one", "h1")]})
        run("--run", t, "/tasks")
        v = until(lambda: [e for e in events(t) if e["ev"] == "tasks_open"],
                  5) and (time.sleep(0.3) or viewing(t))
        check("#796: the /tasks dialog covering the composer: no viewing "
              "key", v == "-", v)

        # --- not_claude ----------------------------------------------------
        c = sess("nc", cmd=("sh",))
        rc, o, ev = view(c, "main")
        check("a plain shell: not_claude, exit 1", rc == 1 and
              is_(o, "refused", "not_claude"), (rc, o))

        # --- main from viewing-agent, already_main -------------------------
        # #871: 2.1.332's /tasks lists no main; back through the agents
        # panel under the composer: Down, Down, Enter on main, Up, Up
        def pan(ev):
            return [e["text"] for e in ev if e["ev"] == "panel"]

        def nokey(ev):
            return not [e for e in ev if e["ev"] in (
                "byte", "line", "tasks_open", "view", "kill", "stop")]

        def pan_ok(what, ev):
            b = [e["text"] for e in ev if e["ev"] == "byte"]
            esc = [k for k, t in enumerate(b) if t == "1b" and
                   not (k + 1 < len(b) and b[k + 1] == "5b")]
            check("%s: no /tasks, no Esc, no history recall, focus back on "
                  "the composer" % what, not esc and not [
                      e for e in ev if e["ev"] in ("tasks_open", "history",
                                                   "kill", "stop")] and
                  pan(ev)[-1:] in ([], ["0 0"]), (pan(ev), esc))
        # both shapes captured: with shells listed the first Down focuses
        # the footer, the second the rows on main; with none (live, 80
        # columns) the first Down goes straight to the rows, the cursor on
        # the viewed agent, and Up from the first row to the composer
        for ft in (True, False):
            for b in (False, True):
                what = "%s, %s" % ("busy" if b else "idle",
                                   "footer step" if ft else "no footer step")
                n = sess("p%s%s" % ("f" if ft else "n", "b" if b else "i"), {
                    "version": V, "view": "p2", "panel": True,
                    "panel_footer": ft, "agents": [ag("p1", "Other one"),
                                                   ag("p2", "Viewed one")],
                    "rows": ([SHELL] if ft else []) + [
                        row("Other one", "p1"), row("Viewed one", "p2")]},
                    busy=b)
                rc, o, ev = view(n, "main")
                check("#871 %s: main from an agent's view through the panel: "
                      "switched" % what, rc == 0 and is_(o, "switched") and
                      views(ev) == ["main"] and pan(ev) == (
                          ["1 0", "2 0", "2 0", "1 0", "0 0"] if ft else
                          ["2 2", "2 1", "2 0", "2 0", "0 0"]),
                      (rc, o, views(ev), pan(ev)))
                pan_ok("#871 main " + what, ev)
                v = until(lambda: viewing(n) == "main", 5)
                check("#871 %s: after the panel switch: viewing main" % what,
                      v, viewing(n))
                rc, o, ev = view(n, "main")
                check("#871 %s: then main again: already_main, no key" %
                      what, rc == 0 and is_(o, "already_main") and nokey(ev),
                      (rc, o))
        # live: idle, viewing a finished agent; once main is viewed the
        # panel is gone ("/tasks to see subagents"), the focus on the
        # composer: switched with no Up
        n = sess("pg", {"version": V, "view": "g9", "panel": True,
                        "panel_gone": True,
                        "agents": [ag("g9", "Done one", state="done")],
                        "rows": [row("Done one", "g9", kind="completed")]})
        rc, o, ev = view(n, "main")
        check("#871: the panel gone after Enter on main: switched, no Up",
              rc == 0 and is_(o, "switched") and views(ev) == ["main"] and
              pan(ev) == ["2 1", "2 0", "0 0"], (rc, o, views(ev), pan(ev)))
        pan_ok("#871 panel gone", ev)
        rc, o, ev = view(n, "main")
        check("#871: the panel gone, main again: already_main, no key",
              rc == 0 and is_(o, "already_main") and nokey(ev), (rc, o))
        n = sess("pb", {"version": V, "view": "q2", "panel": True,
                        "panel_footer": True, "panel_bad": "rows",
                        "agents": [ag("q2", "Viewed one")],
                        "rows": [row("Viewed one", "q2")]})
        rc, o, ev = view(n, "main")
        check("#871: the rows never take the focus: refused timeout, the "
              "focus given back, the view untouched", rc == 1 and
              is_(o, "refused", "timeout") and not views(ev) and
              o["detail"].startswith("Down did not focus the panel's rows")
              and o["detail"].endswith("; focus back on the composer") and
              pan(ev) == ["1 0", "1 0", "0 0"], (rc, o, pan(ev)))
        pan_ok("#871 refused", ev)
        n = sess("pc", {"version": V, "view": "q2", "panel": True,
                        "panel_bad": "rows",
                        "agents": [ag("q2", "Viewed one")],
                        "rows": [row("Viewed one", "q2")]})
        rc, o, ev = view(n, "main")
        check("#871: Down leaves the focus on the composer: refused timeout, "
              "no Up, the view untouched", rc == 1 and
              is_(o, "refused", "timeout") and not views(ev) and
              o["detail"].startswith("Down did not move the focus off the "
                                     "composer") and
              o["detail"].endswith("; focus back on the composer") and
              pan(ev) == ["0 0"], (rc, o, pan(ev)))
        pan_ok("#871 refused, no footer", ev)
        n = sess("pz", {"version": V, "view": "q3",
                        "agents": [ag("q3", "Viewed one")],
                        "rows": [row("Viewed one", "q3")]})
        rc, o, ev = view(n, "main")
        check("#871: an agent's view, no agents panel: refused timeout, no "
              "key", rc == 1 and is_(o, "refused", "timeout") and
              nokey(ev), (rc, o))
        # #889: an agent whose turn ended while its shell runs is only in
        # the panel ("waiting on 1 shell · <desc> · since …", 2.1.332
        # captured): Down to the footer, Down to the rows, Down to its row,
        # Enter, Up back to the composer; never x, never Esc
        def pan889(what, ev):
            b = [e["text"] for e in ev if e["ev"] == "byte"]
            pan_ok(what, ev)
            check("#889 %s: no x byte" % what, "78" not in b, b)

        def wait_sub(n, i, want):
            def st():
                for r in json.loads(run("--ls-json").stdout):
                    if r.get("name") == n:
                        return {s["id"]: s.get("state") for s in
                                r.get("subagents") or []}.get(i)
            until(lambda: st() == want, 5)
            return st()
        n = sess("wa", {"version": V, "panel": True, "panel_footer": True,
                        "agents": [ag("w1", "Main helper"),
                                   ag("w2", "shellkeeper", "done", shells=1)],
                        "rows": [SHELL, row("Main helper", "w1")]})
        s = wait_sub(n, "w2", "background")
        check("#889: the fixture: --ls-json reads w2 background", s ==
              "background", s)
        rc, o, ev = view(n, "w2")
        check("#889: ended, its shell running: switched through the panel",
              rc == 0 and is_(o, "switched") and views(ev) == ["w2"] and
              pan(ev) == ["1 0", "2 0", "2 1", "2 2", "2 2", "2 1", "2 0",
                          "1 0", "0 0"], (rc, o, views(ev), pan(ev)))
        pan889("switch", ev)
        v = until(lambda: viewing(n) == "w2", 5)
        check("#889: then viewing w2", v, viewing(n))
        rc, o, ev = view(n, "w2")
        check("#889: w2 again: switched, no key", rc == 0 and
              is_(o, "switched") and nokey(ev), (rc, o, ev))
        rc, o, ev = view(n, "main")
        check("#889: back to main from its view: switched, Up to main, "
              "Enter", rc == 0 and is_(o, "switched") and
              views(ev) == ["main"] and pan(ev)[-4:] == ["2 0", "2 0", "1 0",
                                                         "0 0"],
              (rc, o, views(ev), pan(ev)))
        pan889("back to main", ev)
        long_ = ("Watch the integration suite on the staging cluster and "
                 "report every flaky test with its log tail")
        n = sess("wt", {"version": V, "panel": True, "panel_footer": True,
                        "agents": [ag("t7", long_, "done", shells=2)],
                        "rows": [SHELL], "vcut": 50}, size="80x30")
        rc, o, ev = view(n, "t7")
        r = run("--read", n).stdout
        check("#889: the row cut with … at 80 columns: switched",
              rc == 0 and is_(o, "switched") and views(ev) == ["t7"] and
              "waiting on 2 shells \u00b7 Watch the integ" in r and
              long_ not in r, (rc, o, views(ev)))
        pan889("cut row", ev)
        n = sess("w2a", {"version": V, "panel": True, "panel_footer": True,
                         "agents": [ag("u1", "Watch the build", "done",
                                       shells=1),
                                    ag("u2", "Watch the logs", "done",
                                       shells=1)],
                         "rows": [SHELL]})
        rc, o, ev = view(n, "u2")
        check("#889: two waiting agents: the second's row, switched",
              rc == 0 and is_(o, "switched") and views(ev) == ["u2"] and
              pan(ev)[:4] == ["1 0", "2 0", "2 1", "2 2"],
              (rc, o, views(ev), pan(ev)))
        pan889("two agents", ev)
        n = sess("wr", {"version": V, "panel": True, "panel_footer": True,
                        "agents": [ag("r1", "Done no shell", "done"),
                                   ag("r2", "Failed with shell", "failed",
                                      shells=1),
                                   ag("r3", "Foreground with shell", "done",
                                      bg=False, shells=1)],
                        "rows": [SHELL]})
        for tid, what in (("r1", "done, no shell"), ("r2", "failed"),
                          ("r3", "foreground")):
            rc, o, ev = view(n, tid)
            check("#889 %s: not_listed, no key" % what, rc == 1 and
                  is_(o, "refused", "not_listed") and nokey(ev), (rc, o))
        n = sess("wb", {"version": V, "panel": True, "panel_footer": True,
                        "agents": [ag("b7", "shellkeeper", "done", shells=1)],
                        "rows": [SHELL]}, busy=True, queued=["queued note"],
                 spin="\u2733 Lollygagging\u2026 (12s \u00b7 \u2193 122 tokens)")
        # #890 (captured on a busy main): the same panel path; the mode row
        # adds "esc to interrupt" except while the footer is focused, the
        # turn keeps running and no key reaches it; a queued message is
        # allowed, as on the /tasks busy path
        q = until(lambda: "\u276f queued note" in run("--read", n).stdout, 5)
        check("#890: the fixture: a message queued on the busy main", q,
              run("--read", n).stdout)
        rc, o, ev = view(n, "b7")
        check("#890: main busy: switched through the panel", rc == 0 and
              is_(o, "switched") and views(ev) == ["b7"] and
              pan(ev) == ["1 0", "2 0", "2 1", "2 1", "2 0", "1 0",
                          "0 0"],
              (rc, o, views(ev), pan(ev)))
        pan889("#890 busy switch", ev)
        rc, o, ev = view(n, "main")
        check("#890: main busy: back to main from its view: switched",
              rc == 0 and is_(o, "switched") and views(ev) == ["main"] and
              pan(ev)[-4:] == ["2 0", "2 0", "1 0", "0 0"],
              (rc, o, views(ev), pan(ev)))
        pan889("#890 busy back to main", ev)
        check("#890: the turn kept running, the message still queued",
              "esc to interrupt" in run("--read", n).stdout and
              "\u276f queued note" in run("--read", n).stdout,
              run("--read", n).stdout)
        # #905 (LOW-XI123): a permission prompt that comes up after the
        # 1st, 2nd or 3rd Down of the panel drive (idle and busy main):
        # refused prompt, no byte after that key, no Enter, no Up home
        for tag, busy, k in (("1st", False, 1), ("2nd", False, 2),
                             ("3rd", False, 3), ("busy 2nd", True, 2)):
            n = sess("pd" + tag.replace(" ", ""), {
                "version": V, "panel": True, "panel_footer": True,
                "agents": [ag("d1", "Main helper"),
                           ag("d2", "shellkeeper", "done", shells=1)],
                "rows": [SHELL, row("Main helper", "d1")]}, busy=busy,
                dialog_after_keys=k)
            rc, o, ev = view(n, "d2")
            b = [e["text"] for e in ev if e["ev"] == "byte"]
            check("#905 %s: a prompt after the %s Down: refused prompt, "
                  "%d key bytes only, no Enter, nothing viewed" % (
                      tag, tag, 3 * k), rc == 1 and
                  is_(o, "refused", "prompt") and len(b) == 3 * k and
                  "0d" not in b and not views(ev), (rc, o, b))
        # #907: the 5th panel key (the Up after Enter) raises the prompt; 4 is
        # the last Down, #905
        for k in (5,):
            n = sess("ph%d" % k, {
                "version": V, "panel": True, "panel_footer": True,
                "agents": [ag("d1", "Main helper"),
                           ag("d2", "shellkeeper", "done", shells=1)],
                "rows": [SHELL, row("Main helper", "d1")]},
                dialog_after_keys=k)
            rc, o, ev = view(n, "d2")
            b = [e["text"] for e in ev if e["ev"] == "byte"]
            check("#907 k=%d: a prompt on the way home: refused prompt, "
                  "no byte after the one that raised it" % k,
                  rc == 1 and is_(o, "refused", "prompt") and
                  "moved to the agent" in o["detail"] and
                  b[-4:] == ["0d", "1b", "5b", "41"] and len(b) == 16,
                  (rc, o, b))
        n = sess("wv", {"version": "2.1.330", "panel": True,
                        "panel_footer": True,
                        "agents": [ag("v7", "shellkeeper", "done", shells=1)],
                        "rows": [SHELL]})
        rc, o, ev = view(n, "v7")
        check("#889: another version: refused unverified, no key",
              rc == 1 and is_(o, "refused", "unverified") and nokey(ev),
              (rc, o))
        n = sess("mv", {"version": V, "view": "f1", "panel": True,
                        "agents": [ag("f1", "Viewed one")],
                        "rows": [row("Viewed one", "f1")]})
        check("#796: viewing at start: its id", viewing(n) == "f1",
              viewing(n))
        check("#796: DCH_NO_DETECT: no viewing key",
              viewing(n, {"DCH_NO_DETECT": "1"}) == "-")
        rc, o, ev = view(n, "main")
        check("main from viewing an agent: switched, the fake on main",
              rc == 0 and is_(o, "switched") and views(ev) == ["main"],
              (rc, o, views(ev)))
        v = until(lambda: viewing(n) == "main", 5)
        check("#796: after switching back: main", v, viewing(n))
        safe("main from viewing", ev)
        pan_ok("main from viewing", ev)
        # #797: a titled session's rule holds its title on main, as live
        n = sess("tm", {"version": V, "agents": [ag("h1", "Other one")],
                        "rows": [row("Other one", "h1")]},
                 name="Prosper Work", peer={"name": "Prosper Work"})
        v = until(lambda: viewing(n) == "main", 5)
        check("#797: a title on the rule, no agent: main", v, viewing(n))
        n = sess("tx", {"version": V, "agents": [ag("k1", "Other one")],
                        "rows": [row("Other one", "k1")]},
                 name="Not the title", peer={"name": "Prosper Work"})
        time.sleep(1)
        check("#797: a label that is neither: no viewing key",
              viewing(n) == "-", viewing(n))
        # #803: a title wider than the rule, cut with "…"
        n = sess("tc", {"version": V, "agents": [ag("m1", "Other one")],
                        "rows": [row("Other one", "m1")]},
                 name="Prosper Wo…", peer={"name": "Prosper Work"})
        v = until(lambda: viewing(n) == "main", 5)
        check("#803: the title cut with …, no agent: main", v, viewing(n))
        n = sess("td", {"version": V, "agents": [ag("q1", "Other one")],
                        "rows": [row("Other one", "q1")]},
                 name="Prosper Xy…", peer={"name": "Prosper Work"})
        time.sleep(1)
        check("#803: a cut label that is no stem of the title: no viewing key",
              viewing(n) == "-", viewing(n))
        n = sess("am2", {"version": V, "agents": [ag("g1", "One"),
                                                  ag("g2", "Two")],
                         "rows": [SHELL, row("One", "g1"), row("Two", "g2")]})
        rc, o, ev = view(n, "main")
        check("main while on main: already_main, exit 0, no key (#871)",
              rc == 0 and is_(o, "already_main") and nokey(ev),
              (rc, o, views(ev)))

        # --- one task: straight into its detail pane -----------------------
        n = sess("dt", {"version": V, "agents": [ag("h1", "Only agent")],
                        "rows": [row("Only agent", "h1")]})
        rc, o, ev = view(n, "h1")
        check("one task, the target, in its detail pane: f, switched",
              rc == 0 and is_(o, "switched") and views(ev) == ["h1"] and
              [e["text"] for e in ev if e["ev"] == "tasks_open"] ==
              ["detail"], (rc, o, views(ev)))
        safe("detail target", ev)
        n = sess("dn", {"version": V, "agents": [ag("h2", "Not shown")],
                        "rows": [SHELL]})
        rc, o, ev = view(n, "h2")
        check("one task, not the target: Space closes, not_listed",
              rc == 1 and is_(o, "refused", "not_listed") and
              [e["text"] for e in ev if e["ev"] == "tasks_close"] ==
              ["space"] and views(ev) == [], (rc, o, ev[-3:]))
        safe("detail non-target", ev)

        # --- #833: a footer (a rule, then text) below the dialog -------------
        # must not retitle it: the list is still the list, the detail pane
        # still the pane
        for i, ft in enumerate([["\u2500" * 12, "my status"],
                                ["\u2500" * 40, "cpu 3%"],
                                ["\u2594" * 12, "x"]]):
            n = sess("fl%d" % i, {"version": V, "agents": [
                ag("l1", "Alpha"), ag("l2", "Beta")],
                "rows": [SHELL, row("Alpha", "l1"), row("Beta", "l2")]},
                footer=ft)
            rc, o, ev = view(n, "l2")
            check("#833: footer %d below the list: l2, switched" % i,
                  rc == 0 and is_(o, "switched") and views(ev) == ["l2"],
                  (rc, o, views(ev)))
            safe("footer list %d" % i, ev)
        n = sess("fd", {"version": V, "agents": [ag("l3", "Only agent")],
                        "rows": [row("Only agent", "l3")]},
                 footer=["\u2500" * 40, "cpu 3%"])
        rc, o, ev = view(n, "l3")
        check("#833: footer below a detail pane, the target: switched",
              rc == 0 and is_(o, "switched") and views(ev) == ["l3"], (rc, o))
        safe("footer detail target", ev)
        n = sess("fe", {"version": V, "agents": [ag("l4", "Not shown")],
                        "rows": [SHELL]}, footer=["\u2500" * 40, "cpu 3%"])
        rc, o, ev = view(n, "l4")
        check("#833: footer below a detail pane, not the target: not_listed",
              rc == 1 and is_(o, "refused", "not_listed") and views(ev) == [],
              (rc, o, ev[-3:]))
        safe("footer detail non-target", ev)
        # a decoy pane streamed above the real one: the last complete pane
        # wins, whatever the decoy is titled
        dp = ["\u2594" * 40, "Not shown", "", " Esc to close"]
        n = sess("fp", {"version": V, "agents": [ag("l5", "Not shown")],
                        "rows": [SHELL]}, above=dp)
        rc, o, ev = view(n, "l5")
        check("#833: a decoy pane above the real one, titled the target: "
              "not_listed, closed with Space",
              rc == 1 and is_(o, "refused", "not_listed") and views(ev) == []
              and [e["text"] for e in ev if e["ev"] == "tasks_close"] ==
              ["space"], (rc, o, ev[-3:]))
        safe("decoy pane non-target", ev)
        n = sess("fq", {"version": V, "agents": [ag("l6", "Only agent")],
                        "rows": [row("Only agent", "l6")]},
                 above=["\u2594" * 40, "Other task", "", " Esc to close"],
                 footer=["\u2500" * 40, "cpu 3%"])
        rc, o, ev = view(n, "l6")
        check("#833: a decoy pane above, the real pane, a footer below: "
              "the real pane wins, switched",
              rc == 0 and is_(o, "switched") and views(ev) == ["l6"],
              (rc, o, views(ev)))
        safe("decoy above, footer below", ev)
        # XI77: a decoy pane BELOW the real one, titled the target: f acts on
        # the real pane's agent, so the verb must not say switched
        n = sess("xa", {"version": V, "agents": [ag("x1", "Real one"),
                                                 ag("x2", "Decoy target")],
                        "rows": [row("Real one", "x1")],
                        "below": ["\u2594" * 40, "Decoy target", "",
                                  " Esc to close"]})
        rc, o, ev = view(n, "x2")
        check("XI77: a decoy pane below the real pane, titled the target: "
              "refused timeout naming the view, never switched",
              rc == 1 and is_(o, "refused", "timeout") and
              "real one" in o["detail"]
              and "x2" not in views(ev), (rc, o, views(ev)))
        safe("XI77 decoy below", ev)
        # XI82: earlier output shaped like a complete pane (a rule, a line,
        # a line naming "Esc to close") above the real list must not hide it
        for i, ab in enumerate([["\u2500" * 40, "Notes",
                                 "Press Esc to close the dialog."],
                                ["\u2594" * 40, "Beta", "", " Esc to close"]]):
            n = sess("xk%d" % i, {"version": V, "agents": [
                ag("k%da" % i, "Alpha"), ag("k%db" % i, "Beta")],
                "rows": [SHELL, row("Alpha", "k%da" % i),
                         row("Beta", "k%db" % i)]}, above=ab)
            rc, o, ev = view(n, "k%db" % i)
            check("XI82: pane-shaped output %d above the real list: switched"
                  % i, rc == 0 and is_(o, "switched") and
                  views(ev) == ["k%db" % i], (rc, o, views(ev)))
            safe("XI82 above %d" % i, ev)
        n = sess("xk2", {"version": V, "agents": [ag("k2a", "Alpha"),
                                                 ag("k2b", "Beta")],
                         "rows": [row("Alpha", "k2a"), row("Beta", "k2b")]},
                 above=["\u2500" * 40, "Beta", "Press Esc to close it."])
        rc, o, ev = view(n, "k2b")
        check("XI82: output titled the target above a list focused on Alpha: "
              "switched to Beta, never Alpha", rc == 0 and
              is_(o, "switched") and views(ev) == ["k2b"], (rc, o, views(ev)))
        safe("XI82 focus Alpha", ev)
        # XI83: the XI77 shape with 20 agent-panel rows under the composer:
        # the rule is past tail_fold's last 20 lines, still refused
        n = sess("xl", {"version": V, "agents": [ag("l8", "Other one"),
                                                 ag("l9", "Target one")],
                        "rows": [row("Other one", "l8")]},
                 footer=["\u2594" * 40, "Target one", "", " Esc to close"],
                 subagents=20)
        rc, o, ev = view(n, "l9")
        check("XI83: the XI77 shape under 20 panel rows: refused timeout",
              rc == 1 and is_(o, "refused", "timeout") and
              "l9" not in views(ev), (rc, o, views(ev)))
        safe("XI83 tall panel", ev)
        # XI84: a pane, then a footer rule+text, then a footer
        # rule+"Background": the pane still counts
        n = sess("xm", {"version": V, "agents": [ag("m1", "Only agent")],
                        "rows": [row("Only agent", "m1")],
                        "below": ["\u2500" * 40, "x", "\u2500" * 40,
                                  "Background"]})
        rc, o, ev = view(n, "m1")
        check("XI84: a pane, two footers, the second 'Background': switched",
              rc == 0 and is_(o, "switched") and views(ev) == ["m1"],
              (rc, o, views(ev)))
        safe("XI84 two footers", ev)
        # XI85: pane-shaped output titled the target above a real list with
        # no hints row, focus on Alpha: never a key that moves the view
        n = sess("xn", {"version": V, "hints": False,
                        "agents": [ag("n1", "Alpha"), ag("n2", "Beta")],
                        "rows": [row("Alpha", "n1"), row("Beta", "n2")]},
                 above=["\u2500" * 40, "Beta", "Press Esc to close it."])
        rc, o, ev = view(n, "n2")
        check("XI85: pane-shaped output above a list with no hints row: "
              "refused, the view never moves to Alpha",
              rc == 1 and "n1" not in views(ev), (rc, o, views(ev)))
        safe("XI85 no hints", ev)
        # XI78: a rule and "Background" below the list must not restart it
        n = sess("xb", {"version": V, "agents": [ag("y1", "Alpha"),
                                                 ag("y2", "Beta")],
                        "rows": [SHELL, row("Alpha", "y1"), row("Beta", "y2")],
                        "below": ["\u2500" * 40, "Background"]})
        rc, o, ev = view(n, "y2")
        check("XI78: a rule and 'Background' below the list: switched",
              rc == 0 and is_(o, "switched") and views(ev) == ["y2"],
              (rc, o, views(ev)))
        safe("XI78 footer Background", ev)
        # XI80: the same footer below a one-task detail pane
        n = sess("xh", {"version": V, "agents": [ag("z1", "Only agent")],
                        "rows": [row("Only agent", "z1")],
                        "below": ["\u2500" * 40, "Background"]})
        rc, o, ev = view(n, "z1")
        check("XI80: a rule and 'Background' below a detail pane: switched",
              rc == 0 and is_(o, "switched") and views(ev) == ["z1"],
              (rc, o, views(ev)))
        safe("XI80 footer Background", ev)
        # XI79: a label that reads as another agent AND the target is an
        # unconfirmed switch, not a refusal
        n = sess("xi", {"version": V, "vcut": 21, "agents": [
            ag("w1", "Investigate the flaky login test in CI"),
            ag("w2", "Investigate the flaky login test locally")],
            "rows": [SHELL, row("Investigate the flaky login test in CI", "w1"),
                     row("Investigate the flaky login test locally", "w2")]})
        rc, o, ev = view(n, "w2")
        check("XI79: a cut label shared by two agents: switched",
              rc == 0 and is_(o, "switched") and views(ev) == ["w2"],
              (rc, o, views(ev)))
        safe("XI79 cut label", ev)
        n = sess("xj", {"version": V, "agents": [ag("v1", "Fix  the bug"),
                                                 ag("v2", "the bug")],
                        "rows": [SHELL, row("Fix  the bug", "v1"),
                                 row("the bug", "v2")]})
        rc, o, ev = view(n, "v1")
        check("XI79: the target 'Fix  the bug' next to agent 'the bug': "
              "switched",
              rc == 0 and is_(o, "switched") and views(ev) == ["v1"],
              (rc, o, views(ev)))
        safe("XI79 blanks", ev)
        # a rule and text streamed above with no hints row (not a pane) must
        # not hide the real pane below it
        n = sess("fr", {"version": V, "agents": [ag("l7", "Only agent")],
                        "rows": [row("Only agent", "l7")]},
                 above=["\u2500" * 40, "some output"])
        rc, o, ev = view(n, "l7")
        check("#833: a rule and text above the real pane: switched",
              rc == 0 and is_(o, "switched") and views(ev) == ["l7"],
              (rc, o, views(ev)))
        safe("rule text above pane", ev)

        # --- #832: 2.1.332's sections ----------------------------------------
        # only rows under "Background agents" are agents': the unheaded
        # "Earlier in this session (N)" row past a blank (its text less the
        # first word reads as an agent's description) and a "Completed" row
        # equal to it are not; closed with Esc (no main row)
        n = sess("sx", {"version": V, "agents": [
            ag("q1", "Explore"), ag("q2", "in this session (2)")],
            "rows": [SHELL, row("Explore", "q1"),
                     row("Earlier in this session (2)", kind="history")]})
        m = sess("sy", {"version": V, "agents": [
            ag("q4", "Explore"), ag("q3", "Ship it")],
            "rows": [row("Explore", "q4"),
                     row("Ship it", "q3", kind="completed")]})
        for s_, tgt in ((n, "q2"), (m, "q3")):
            rc, o, ev = view(s_, tgt)
            check("#832 %s: a row outside 'Background agents' reading the "
                  "description: not_listed, closed with Esc" % tgt,
                  rc == 1 and is_(o, "refused", "not_listed") and
                  views(ev) == [] and
                  [e["text"] for e in ev if e["ev"] == "tasks_close"] ==
                  ["esc"], (rc, o, views(ev)))
            safe("#832 " + tgt, ev, escs=1)
        rc, o, ev = view(n, "q1")
        check("#832: the agent past a shell, above the history row: "
              "switched", rc == 0 and is_(o, "switched") and
              views(ev) == ["q1"], (rc, o, views(ev)))
        safe("#832 q1", ev)

        # X9a (#741): one-task detail pane of e2, target e1, same description
        n = sess("xd", {"version": V, "agents": [ag("e1", "Explore"),
                                                  ag("e2", "Explore")],
                         "rows": [row("Explore", "e2")]})
        rc, o, ev = view(n, "e1")
        check("X9a: one-task pane of a same-description agent: ambiguous, no f",
              rc == 1 and is_(o, "refused", "ambiguous") and views(ev) == [] and
              [e["text"] for e in ev if e["ev"] == "tasks_close"] ==
              ["space"], (rc, o, ev[-3:]))
        safe("X9a", ev)

        # X9e (#742): the title has no facts; "Fix   the bug" is one name
        n = sess("xe", {"version": V, "agents": [ag("k1", "Fix   the bug"),
                                                  ag("k2", "Fix")],
                         "rows": [row("Fix   the bug", "k1")]})
        rc, o, ev = view(n, "k1")
        check("X9e: one-task pane 'Fix   the bug', other agent 'Fix': switched",
              rc == 0 and is_(o, "switched") and views(ev) == ["k1"],
              (rc, o, views(ev)))
        safe("X9e", ev)
        n = sess("xf", {"version": V, "agents": [ag("k1", "Fix   the bug"),
                                                  ag("k2", "Fix")],
                         "rows": [row("Fix   the bug", "k1")]})
        rc, o, ev = view(n, "k2")
        check("X9e: pane 'Fix   the bug', target 'Fix': no f, not switched",
              rc == 1 and (is_(o, "refused", "not_listed") or
               is_(o, "refused", "ambiguous")) and
              views(ev) == [], (rc, o, ev[-3:]))
        safe("X9e rev", ev)
        n = sess("xg", {"version": V, "agents": [ag("k1", "Fix the bug now")],
                         "rows": [row("Fix the\u2026", "k1")]})
        rc, o, ev = view(n, "k1")
        check("X9e: pane title cut with an ellipsis still matches its agent",
              rc == 0 and is_(o, "switched") and views(ev) == ["k1"],
              (rc, o, views(ev)))
        safe("X9e cut", ev)

        # X9l (#746): two agents cut at the desc cap; only B shown whole
        pre = "L" * 233
        for tag, rows in (("mode 2", [row(pre + " beta", "m2")]),
                          ("list", [row(pre + " beta", "m2"),
                                    row("Other", "m3")])):
            n = sess("xl" + tag[:2], {"version": V, "agents": [
                ag("m1", pre + " alpha"), ag("m2", pre + " beta"),
                ag("m3", "Other")][:3 if tag == "list" else 2],
                "rows": rows}, size="300x30")
            rc, o, ev = view(n, "m1")
            check("X9l: %s, A cut at the cap, only B shown whole: "
                  "ambiguous, no f" % tag, rc == 1 and
                  is_(o, "refused", "ambiguous") and views(ev) == [],
                  (rc, o, ev[-3:]))
            safe("X9l " + tag, ev, escs=1 if tag == "list" else 0)

        # X10a (#749): the X9l pair as no-facts rows (the facts-bearing
        # list twin is cut by the name column on 1.211 too, so guards nothing)
        n = sess("xla", {"version": V, "agents": [
            ag("m1", pre + " alpha"), ag("m2", pre + " beta"),
            ag("m3", "Other")],
            "rows": [dict(row(pre + " beta", "m2"), meta=[]),
                     dict(row("Other", "m3"), meta=[])]}, size="300x30")
        rc, o, ev = view(n, "m1")
        check("X10a: list, no facts, A cut at the cap, only B shown whole: "
              "ambiguous, no f", rc == 1 and
              is_(o, "refused", "ambiguous") and views(ev) == [],
              (rc, o, ev[-3:]))
        check("X10a: the detail quotes B's row, not the target's cut prefix",
              ('"%s beta"' % pre) in o.get("detail", "") and
              "reads as another agent too" in o.get("detail", ""), o)
        safe("X10a", ev, escs=1)

        # --- a busy Claude (#831) -----------------------------------------
        # 2.1.332 busy: /tasks replaces the composer, the dialog the bottom
        # block, the spinner and output above its rule (captured)
        def no_keys(ev):
            return not [e for e in ev if e["ev"] in (
                "byte", "line", "tasks_open", "view", "kill", "stop")]

        def busy_refused(o):
            return is_(o, "refused", "busy") and \
                o["detail"] == "Claude is mid-turn; try when idle"
        BZ = {"agents": [ag("i1", "Busy helper"), ag("i0", "Gone one")],
              "rows": [SHELL, row("Busy helper", "i1")]}
        for b in (True, False):
            n = sess("bz" if b else "bi", dict(BZ, version=V), busy=b)
            rc, o, ev = view(n, "i1")
            check("#831 %s turn: switched" % ("busy" if b else "idle"),
                  rc == 0 and is_(o, "switched") and views(ev) == ["i1"],
                  (rc, o, views(ev)))
            safe("#831 %s switch" % b, ev)
        # a decoy list naming the target streamed above the real list's
        # rule: the real one is read, not_listed, closed with Esc
        n = sess("bd", dict(BZ, version=V), busy=True, above=[
            "\u2594" * 60, " Background", " 1 active", "",
            "   Background agents", " \u276f \u25cf Gone one   running", "",
            " Esc to close"])
        rc, o, ev = view(n, "i0")
        check("#831 busy: a decoy above the rule: not_listed, closed by Esc",
              rc == 1 and is_(o, "refused", "not_listed") and
              views(ev) == [] and [e["text"] for e in ev
                                   if e["ev"] == "tasks_close"] == ["esc"],
              (rc, o, ev[-4:]))
        safe("#831 busy decoy", ev, escs=1)
        # text under the dialog: not the bottom block, never read, no key
        n = sess("bb", dict(BZ, version=V, below=["\u23fa output"]),
                 busy=True)
        rc, o, ev = view(n, "i1")
        check("#831 busy: text under the dialog: timeout, no f, no Esc",
              rc == 1 and is_(o, "refused", "timeout") and views(ev) == []
              and not keys(ev)[1], (rc, o, ev[-4:]))
        # #831 live (80 columns): the hints row wraps, "Esc to" / "close";
        # 76 columns: "Esc" / "to close". The detail pane, busy and idle
        for i, (sz, b) in enumerate((("80x30", True), ("76x30", True),
                                     ("80x30", False))):
            n = sess("wd%d" % i, {"version": V,
                                  "agents": [ag("w1", "Only agent")],
                                  "rows": [row("Only agent", "w1")]},
                     busy=b, size=sz)
            rc, o, ev = view(n, "w1")
            check("#831 %s, %s: a wrapped detail pane's hints row: f, "
                  "switched" % (sz, "busy" if b else "idle"), rc == 0 and
                  is_(o, "switched") and views(ev) == ["w1"] and
                  [e["text"] for e in ev if e["ev"] == "tasks_open"] ==
                  ["detail"], (rc, o, views(ev)))
            safe("#831 wrapped detail " + sz, ev)
        # the list's hints row: 78 columns "Esc to" / "close", 72 "Esc" /
        # "to close"; busy, a move then f
        for sz in ("78x30", "72x30"):
            n = sess("wl" + sz[:2], {"version": V, "agents": [
                ag("w2", "First helper"), ag("w3", "Second helper")],
                "rows": [row("First helper", "w2"),
                         row("Second helper", "w3")]}, busy=True, size=sz)
            rc, o, ev = view(n, "w3")
            check("#831 %s busy: a wrapped list's hints row: switched" % sz,
                  rc == 0 and is_(o, "switched") and views(ev) == ["w3"],
                  (rc, o, views(ev)))
            safe("#831 wrapped list " + sz, ev)
        # XI112: the busy turn ends mid-drive; 2.1.332 then paints the mode
        # row under the open dialog again: still read, switched
        TW = {"version": V, "agents": [ag("e1", "First helper"),
                                       ag("e2", "Second helper"),
                                       ag("e3", "Third helper")],
              "rows": [row("First helper", "e1"), row("Second helper", "e2"),
                       row("Third helper", "e3")]}
        for i, (ev_, ms) in enumerate((("key", 100), ("key", 500),
                                       ("key", 1000), ("down", 0))):
            n = sess("xe%d" % i, TW, busy=True, idle_after=[ev_, ms])
            rc, o, ev = view(n, "e3")
            check("XI112: busy list drive, the turn ends %s %d ms: switched"
                  % ("into the drive" if ev_ == "key" else
                     "between two Downs", ms),
                  rc == 0 and is_(o, "switched") and views(ev) == ["e3"] and
                  [e for e in ev if e["ev"] == "idle_arm"], (rc, o, views(ev)))
            safe("XI112 %s %d" % (ev_, ms), ev)
        for i, (ev_, ms) in enumerate((("key", 100), ("tasks", 0))):
            n = sess("xd%d" % i, {"version": V,
                                  "agents": [ag("e4", "Only agent")],
                                  "rows": [row("Only agent", "e4")]},
                     busy=True, idle_after=[ev_, ms])
            rc, o, ev = view(n, "e4")
            check("XI112: busy detail-pane drive, the turn ends (%s %d ms): "
                  "switched" % (ev_, ms), rc == 0 and is_(o, "switched") and
                  views(ev) == ["e4"] and
                  [e["text"] for e in ev if e["ev"] == "tasks_open"] ==
                  ["detail"], (rc, o, views(ev)))
            safe("XI112 detail %s" % ev_, ev)
        # a refusal after /tasks while the turn ends: the list closed by Esc
        n = sess("xr", dict(BZ, version=V), busy=True, idle_after=["key", 300])
        rc, o, ev = view(n, "i0")
        check("XI112: not_listed as the turn ends: the list closed by Esc",
              rc == 1 and is_(o, "refused", "not_listed") and
              views(ev) == [] and [e["text"] for e in ev
                                   if e["ev"] == "tasks_close"] == ["esc"],
              (rc, o, ev[-4:]))
        safe("XI112 refusal", ev, escs=1)
        # XI117: busy, a list block and a mode-row line stream above the
        # real detail pane (e4's), the decoy focusing the target e5: never
        # an f, nothing viewed; refused, the pane closed by the Esc of
        # XI119's idle re-read. Control: the decoy with no mode-row line
        DECOY = ["▔" * 100, " Background", " 2 active", "",
                 "   Background agents",
                 " ❯ ● Second helper   running · opus/medium",
                 "   ● Third helper   running · opus/medium", "",
                 "  ↑/↓ to navigate · x to stop · f to "
                 "foreground · Enter to view · Esc to close",
                 "  ⏵⏵ auto mode on"]
        for lab, dec in (("XI117 decoy", DECOY), ("XI119 decoy control",
                                                  DECOY[:-1])):
            n = sess("xk%d" % len(dec), {
                "version": V, "agents": [ag("e4", "Only agent"),
                                         ag("e5", "Second helper")],
                "rows": [row("Only agent", "e4")]}, busy=True,
                above_open=dec)
            rc, o, ev = view(n, "e5")
            after, _ = keys(ev)
            check("%s above a busy detail pane: no f, nothing viewed, "
                  "refused, the pane closed" % lab, rc == 1 and
                  o.get("result") == "refused" and views(ev) == [] and
                  not [e for e in after if e["text"] == "66"] and
                  [e["text"] for e in ev if e["ev"] == "tasks_close"] ==
                  ["esc"], (rc, o, [e["text"] for e in after]))
            safe(lab, ev, escs=1)
        # XI119: two status lines between the list and the mode row as the
        # turn ends: switched, or refused with the list closed by Esc
        n = sess("xt", TW, busy=True, idle_after=["key", 300],
                 pre_mode=["  ✻ Worked for 3s", "  2 shells running"])
        rc, o, ev = view(n, "e3")
        sw = rc == 0 and is_(o, "switched") and views(ev) == ["e3"]
        check("XI119: two status lines over the mode row as the turn ends: "
              "switched, or refused and closed", sw or (
                  rc == 1 and o.get("result") == "refused" and
                  views(ev) == [] and [e["text"] for e in ev
                                       if e["ev"] == "tasks_close"] ==
                  ["esc"]), (rc, o, ev[-4:]))
        safe("XI119 two status lines", ev, escs=0 if sw else 1)
        # XI113: a detail pane that ignores the close rule's Space: said
        n = sess("xs", {"version": V, "nospace": True,
                        "agents": [ag("e6", "Only agent"), ag("e7", "Other")],
                        "rows": [row("Only agent", "e6")]})
        rc, o, ev = view(n, "e7")
        check("XI113: Space left the detail pane open: not_listed, "
              "dialog_open", rc == 1 and is_(o, "refused", "not_listed") and
              o["detail"].endswith("; dialog_open") and views(ev) == [],
              (rc, o))
        safe("XI113", ev)
        # XI114: the fake's rules at the pane's width; every width switches
        for cols in (56, 60, 64, 72, 80):
            for b in (True, False):
                n = sess("xc%d%s" % (cols, "b" if b else "i"), TW, busy=b,
                         size="%dx30" % cols)
                rc, o, ev = view(n, "e2")
                check("XI114: %d columns, %s list: switched" % (
                      cols, "busy" if b else "idle"), rc == 0 and
                      is_(o, "switched") and views(ev) == ["e2"],
                      (rc, o, views(ev)))
                safe("XI114 list %d %s" % (cols, b), ev)
            n = sess("xp%d" % cols, {"version": V,
                                     "agents": [ag("e5", "Only agent")],
                                     "rows": [row("Only agent", "e5")]},
                     busy=True, size="%dx30" % cols)
            rc, o, ev = view(n, "e5")
            check("XI114: %d columns, busy detail pane: switched" % cols,
                  rc == 0 and is_(o, "switched") and views(ev) == ["e5"],
                  (rc, o, views(ev)))
            safe("XI114 detail %d" % cols, ev)
        # another version: busy stays the refusal, before any key
        n = sess("bv", dict(BZ, version="2.1.300"), busy=True)
        rc, o, ev = view(n, "i1")
        check("busy Claude 2.1.300: refused busy before /tasks, no key sent",
              rc == 1 and busy_refused(o) and no_keys(ev), (rc, o, ev))
        # a background agent running, Claude's own turn idle: its record
        # reads busy, the screen shows no turn spinner (civ2, 2026-12-03)
        n = sess("bg", {"version": V, "agents": [ag("i9", "Bg worker")],
                        "rows": [SHELL, row("Bg worker", "i9")]},
                 bgbusy=True)
        rc, o, ev = view(n, "i9")
        check("record busy, turn idle (a background agent runs): switched",
              rc == 0 and is_(o, "switched") and views(ev) == ["i9"],
              (rc, o, views(ev)))
        safe("bg busy", ev)

        # LOW-XI86: a running turn whose spinner row 2.1.332 replaces (API
        # wait/retry rows), has no timer, or is indented: still busy
        for k, spin in enumerate((
                "Waiting for API response · will retry in 5s · check your "
                "network",
                "· next try in 4s · attempt 2 · esc to interrupt",
                "No response from the API after 30s · retrying, waiting up "
                "to 60s · attempt 1/3",
                "Overloaded · retrying in 5s · attempt 2/10",
                "✻ Thinking… (esc to interrupt)",
                "  ✻ Working… (3s)")):
            n = sess("sp%d" % k, {"version": "2.1.300",
                                  "agents": [ag("i8", "Spin helper")],
                                  "rows": [SHELL, row("Spin helper", "i8")]},
                     busy=True, spin=spin)
            rc, o, ev = view(n, "i8")
            check("busy turn, spinner row %r: refused busy, no key" % spin,
                  rc == 1 and busy_refused(o) and no_keys(ev), (rc, o, ev))
        # an idle turn's "Crunched for" summary row is not a running turn
        n = sess("cr", {"version": V, "agents": [ag("i7", "Bg two")],
                        "rows": [SHELL, row("Bg two", "i7")]},
                 bgbusy=True, above=["✻ Crunched for 1h 40m 41s · done 7:33 AM"
                                     " · 7 shells still running"])
        rc, o, ev = view(n, "i7")
        check("record busy, idle turn with a 'Crunched for' row: switched",
              rc == 0 and is_(o, "switched") and views(ev) == ["i7"],
              (rc, o, views(ev)))
        safe("crunched", ev)
        # NIT-XI87: the marks in output higher up than the status rows over
        # the composer do not make an idle turn busy
        n = sess("hi", {"version": V, "agents": [ag("i6", "Bg three")],
                        "rows": [SHELL, row("Bg three", "i6")]},
                 bgbusy=True, above=[
                     "  ⎿  gh: HTTP 502, retrying in 5s", "Hit esc to "
                     "interrupt it", "  ✻ Working… (3s · esc to interrupt)",
                     "Waiting for API response · will retry in 5s", "",
                     "⏺ one", "⏺ two", "", "⏺ three", "⏺ four"])
        rc, o, ev = view(n, "i6")
        check("record busy, idle turn, marks 5+ rows above the composer: "
              "switched", rc == 0 and is_(o, "switched") and
              views(ev) == ["i6"], (rc, o, views(ev)))
        safe("marks above", ev)
        # ... but a spinner with three status rows under it still is busy
        n = sess("hb", {"version": "2.1.300", "agents": [ag("i5", "Spin four")],
                        "rows": [SHELL, row("Spin four", "i5")]},
                 busy=True, spin="✻ Working… (3s · esc to interrupt)\r\n"
                 "  ⎿  Tip: one\r\n  ⎿  two\r\n  ⎿  three")
        rc, o, ev = view(n, "i5")
        check("busy turn, spinner 4th status row up: refused busy, no key",
              rc == 1 and busy_refused(o) and no_keys(ev), (rc, o, ev))
        # #843: a todo list under the spinner (indented rows) pushes it far
        # above the composer; the turn still reads busy
        n = sess("ht", {"version": "2.1.300", "agents": [ag("i4", "Spin five")],
                        "rows": [SHELL, row("Spin five", "i4")]},
                 busy=True, spin="✻ Working… (3s · esc to interrupt)\r\n"
                 "  ⎿  ☐ todo 1\r\n" + "".join(
                     "     ☐ todo %d\r\n" % i for i in range(2, 10)))
        rc, o, ev = view(n, "i4")
        check("busy turn, spinner over a 9-row todo list: refused busy, "
              "no key", rc == 1 and busy_refused(o) and no_keys(ev),
              (rc, o, ev))
        # #844 (QA NIT-XI90): an unindented row under the spinner hides it
        # from the window; the mode row's "esc to interrupt" still reads busy
        n = sess("hm", {"version": "2.1.300", "agents": [ag("i3", "Spin six")],
                        "rows": [SHELL, row("Spin six", "i3")]},
                 busy=True, spin="✻ Working… (3s)\r\nTip: an unindented row")
        rc, o, ev = view(n, "i3")
        check("busy turn, spinner hidden by an unindented row, mode row "
              "'esc to interrupt': refused busy, no key",
              rc == 1 and busy_refused(o) and no_keys(ev), (rc, o, ev))
        # #845 (NIT-XI91): the words in a panel row under a blank, not the
        # mode row, do not read busy
        n = sess("hp", {"version": V, "agents": [ag("i2", "Bg four")],
                        "rows": [SHELL, row("Bg four", "i2")]},
                 bgbusy=True, footer=["", "◯ worker-x  fix the esc to "
                                      "interrupt bug"])
        rc, o, ev = view(n, "i2")
        check("record busy, idle turn, 'esc to interrupt' in a panel row "
              "under a blank: switched", rc == 0 and is_(o, "switched") and
              views(ev) == ["i2"], (rc, o, views(ev)))
        safe("panel esc", ev)
        # #845: viewing a running agent, the mode row may offer esc for its
        # turn; main idle, the switch back to main is not refused busy
        n = sess("hv", {"version": V, "view": "i1", "panel": True,
                        "agents": [ag("i1", "Viewed one")],
                        "rows": [SHELL, row("Viewed one", "i1")]},
                 bgbusy=True, mode_esc=True)
        rc, o, ev = view(n, "main")
        check("viewing a running agent, mode row 'esc to interrupt', main "
              "idle: back to main switched", rc == 0 and
              is_(o, "switched") and views(ev) == ["main"],
              (rc, o, views(ev)))

        # --- #832: another version: refused unverified, no key at all ------
        def unverified(o, v):
            return is_(o, "refused", "unverified") and \
                o["detail"] == "Claude Code %s is not %s, the version " \
                "--view-agent was verified on; no key sent" % (v, V)
        n = sess("vm", {"version": "2.1.300",
                        "agents": [ag("j1", "Hidden"), ag("j2", "Shown")],
                        "rows": [SHELL, row("Shown", "j2")]})
        for tgt in ("j2", "main"):
            rc, o, ev = view(n, tgt)
            check("version 2.1.300, %s: refused unverified before /tasks, "
                  "no key sent" % tgt, rc == 1 and unverified(o, "2.1.300")
                  and no_keys(ev), (rc, o, [e["ev"] for e in ev][-6:]))

        # --- a main row appears between the reads: f, not Esc --------------
        n = sess("ma", {"version": V, "main_after_ms": 3000,
                        "agents": [ag("k1", "Hidden"), ag("k2", "Shown")],
                        "rows": [SHELL, row("Shown", "k2")]})
        rc, o, ev = view(n, "k1", env={"DCH_VIEW_CLOSE_PAUSE_MS": "4000"})
        check("main row appeared before the close: f on it, detail says "
              "the view moved to main", rc == 1 and
              is_(o, "refused", "not_listed") and
              "view moved to main" in o.get("detail", "") and
              views(ev) == ["main"], (rc, o, views(ev)))
        safe("main appeared", ev, escs=0)

        # --- #724 (QA 1.200.0 XI1-XI5) ------------------------------------
        # XI1: rows are icon + name column + facts; the dialog painted so
        # while the close pauses, read from outside
        n = sess("x5", {"version": V, "agents": [
            ag("x51", "sleep 300"), ag("x52", "Write the tests")],
            "rows": [SHELL, row("sleep 300", "x51"),
                     row("Write the tests", "x52")]})
        seen = []
        th = threading.Thread(target=lambda: seen.append(until(
            lambda: [x for x in [run("--read", n).stdout]
                     if "Background agents" in x], 8)))
        th.start()
        rc, o, ev = view(n, "x51", env={"DCH_VIEW_CLOSE_PAUSE_MS": "3000"})
        th.join()
        scr = seen[0][0] if seen and seen[0] else ""
        check("XI1: the fake paints an agent row as icon, name column, "
              "then the facts joined ' \u00b7 '", re.search(
                  "\u25cf sleep 300 {3,}running \u00b7 opus/medium", scr),
              repr(scr[-700:]))
        # XI5: a shell row reading the description is not a match
        check("XI5: a shell row equal to the description is not counted: "
              "switched, not ambiguous", rc == 0 and is_(o, "switched") and
              views(ev) == ["x51"], (rc, o, views(ev)))
        safe("XI5 shell twin", ev)
        long_ = "Investigate the flaky login test that fails on CI runners"
        n = sess("x1", {"version": V, "agents": [ag("x11", long_),
                                                 ag("x12", "Other")],
                        "rows": [row(long_, "x11"), row("Other", "x12")]})
        rc, o, ev = view(n, "x11")
        check("XI1: a 58-column description, its name column cut at 50 "
              "with \u2026: switched", rc == 0 and is_(o, "switched") and
              views(ev) == ["x11"], (rc, o, views(ev)))
        safe("XI1 cut name column", ev)

        # XI8: 3+ blanks inside a description, edge blanks, a name that
        # starts another's (no-facts rows: a pane too narrow for facts)
        cases = [("interior 3 blanks", ["Fix   the bug", "Other"], "y1"),
                 ("trailing blank", ["Write the tests ", "Other"], "y1"),
                 ("leading blank", [" Write the tests", "Other"], "y1"),
                 ("Fix + Fix   the bug", ["Fix", "Fix   the bug"], "y1"),
                 ("Fix + Fix   the bug", ["Fix", "Fix   the bug"], "y2")]
        for k, (tag, descs, hit) in enumerate(cases):
            for facts in (True, False):
                if not facts and tag.startswith("Fix +"):
                    continue
                rr = [row(d, "y%d" % (j + 1)) for j, d in enumerate(descs)]
                if not facts:
                    rr = [dict(r, meta=[]) for r in rr]
                n = sess("y%d%d" % (k, facts), {"version": V, "agents": [
                    ag("y%d" % (j + 1), d) for j, d in enumerate(descs)],
                    "rows": rr})
                rc, o, ev = view(n, hit)
                check("XI8: %s, target %s, %s: switched" % (
                      tag, hit, "facts" if facts else "no facts"),
                      rc == 0 and is_(o, "switched") and views(ev) == [hit],
                      (rc, o, views(ev)))
                safe("XI8 " + tag, ev)

        # XI16: no-facts rows, "Fix" not in the list, "Fix   the bug" is:
        # that row is the other agent's, not "Fix" + facts
        n = sess("x9", {"version": V, "agents": [
            ag("z1", "Fix"), ag("z2", "Fix   the bug")],
            "rows": [dict(row("Fix   the bug", "z2"), meta=[]), SHELL]})
        rc, o, ev = view(n, "z1")
        check("XI16: no facts, Fix not listed, Fix   the bug is: refused, "
              "no f", rc == 1 and o.get("result") == "refused" and
              o.get("reason") in ("not_listed", "ambiguous") and
              views(ev) == [], (rc, o))
        check("XI16: the forced detail quotes the /tasks row, not the target",
              o.get("detail") == 'the /tasks row "Fix   the bug" reads as '
              'another agent too', o)
        safe("XI16", ev, escs=1)

        # XI27 (#752): a 124-emoji no-facts row quoted whole, the close's
        # "view moved to main" suffix survives (viewing an agent: the main
        # row), valid UTF-8
        big = "Fix   the bug " + "\U0001F600" * 124
        n = sess("x27", {"version": V, "main_after_ms": 0, "agents": [
            ag("w1", "Fix"), ag("w2", big)],
            "rows": [dict(row(big, "w2"), meta=[]), SHELL]}, size="300x30")
        rc, o, ev = view(n, "w1")
        dt = o.get("detail", "") if isinstance(o, dict) else ""
        check("XI27: long row quote whole, 'view moved to main' suffix "
              "kept", rc == 1 and big in dt and
              "reads as another agent too" in dt and
              dt.endswith("; view moved to main"), (rc, dt[-120:]))

        # XI2: a reply heading "Background" above a busy line
        n = sess("x2", {"version": V, "agents": [ag("x21", "Explore"),
                                                 ag("x22", "Write it")],
                        "rows": [row("Explore", "x21"),
                                 row("Write it", "x22")]},
                 above=["\u23fa Summary", "", "  Background", "",
                        "  The parser is slow.",
                        "\u273b Thinking\u2026 (esc to interrupt)"])
        rc, o, ev = view(n, "x22")
        check("XI2: a reply's 'Background' line does not hide the dialog: "
              "switched", rc == 0 and is_(o, "switched") and
              views(ev) == ["x22"], (rc, o, views(ev)))
        safe("XI2 reply heading", ev)

        # XI7: the dialog's shape (rule, title, a row, hints) in output
        # above the composer is not the dialog dch opened
        decoy = ["\u2594" * 40, "Background", "", "   Background agents",
                 " ❯ ● Decoy   running", "", " Esc to close"]

        def lone_esc(ev):
            b = [e["text"] for e in ev if e["ev"] == "byte"]
            return [k for k, t in enumerate(b) if t == "1b" and
                    not (k + 1 < len(b) and b[k + 1] == "5b")]
        n = sess("r1", {"version": V, "agents": [ag("r11", "Explore"),
                                                 ag("r12", "Write it")],
                        "rows": [row("Explore", "r11"),
                                 row("Write it", "r12")]},
                 above=decoy + ["✻ Thinking… (esc to interrupt)"])
        rc, o, ev = view(n, "r12")
        check("XI7 R1: the dialog's shape in a reply above the open dialog: "
              "switched", rc == 0 and is_(o, "switched") and
              views(ev) == ["r12"], (rc, o, views(ev)))
        safe("XI7 R1", ev)
        for tag, above in (("R2", decoy[1:]), ("R3", decoy)):
            n = sess("r" + tag[1], {"version": V, "agents": [
                ag("r31", "Explore")], "rows": [row("Explore", "r31")],
                "view": "r31", "shut": True}, above=above, busy=True)
            rc, o, ev = view(n, "main")
            check("XI7 %s: the shape%s above a busy composer while viewing "
                  "an agent (#831: /tasks queued): timeout, no Esc, no f, "
                  "nothing stopped" %
                  (tag, "" if tag == "R3" else " without its rule"),
                  rc == 1 and is_(o, "refused", "timeout") and
                  not lone_esc(ev) and not views(ev) and not [
                      e for e in ev if e["ev"] in ("kill", "stop")],
                  (rc, o, lone_esc(ev), [e["ev"] for e in ev][-6:]))
        # LOW-XI13: a decoy streamed in after /tasks was typed (busy: D1,
        # D1t, /tasks queued; idle: I1) sits above a live composer, so it is
        # not the dialog (timeout, no Esc)
        def late_decoy(n):
            def go():
                k = len(events(n))
                if until(lambda: [e for e in events(n)[k:] if e["ev"] in (
                        "line", "tasks_open")], 8):
                    p = os.path.join(fc, n + ".ctl")
                    with open(p) as f:
                        c = json.load(f)
                    c["above"] = decoy
                    with open(p + ".t", "w") as f:
                        json.dump(c, f)
                    os.replace(p + ".t", p)
            th = threading.Thread(target=go)
            th.start()
            return th
        for tag, tgt, busy in (("D1t", "r52", True), ("I1", "r52", False)):
            n = sess(tag.lower(), {"version": V, "agents": [
                ag("r51", "Explore"), ag("r52", "Decoy")],
                "rows": [row("Explore", "r51")], "view": "r51",
                "shut": True}, busy=busy)
            th = late_decoy(n)
            rc, o, ev = view(n, tgt)
            th.join()
            check("XI13 %s: a decoy streamed in above the live "
                  "composer: timeout, no Esc, no f, nothing stopped" %
                  tag, rc == 1 and is_(o, "refused", "timeout") and
                  "no /tasks dialog" in o["detail"] and
                  not lone_esc(ev) and not views(ev) and
                  not [e for e in ev if e["ev"] in ("kill", "stop") or
                       (e["ev"] == "byte" and e["text"] == "66")],
                  (rc, o, lone_esc(ev), [e["ev"] for e in ev][-6:]))
        # LOW-XI121: busy, /tasks opens nothing; 0.3 s after dch's Enter a
        # permission prompt comes up under a list look-alike (P2: the mode
        # row painted under the prompt). XI119's idle re-read must not send
        # its Esc into the prompt. Controls: P1 the composer kept, P3 no
        # mode row, P4 the prompt alone
        dec = ["▔" * 100, " Background", " 2 active", "",
                            "   Background agents",
                            " ❯ ● Second helper   running · opus/medium",
                            "   ● Third helper   running · opus/medium", "",
                            "  ↑/↓ to navigate · x to stop · f to foreground"
                            " · Enter to view · Esc to close"]
        for tag, add in (("P1", {"above": dec}),
                         ("P2", {"above": dec, "dialog": True}),
                         ("P3", {"above": dec, "dialog": True,
                                 "mode_row": ""}),
                         ("P4", {"dialog": True})):
            n = sess("x121" + tag.lower(), {
                "version": V, "shut": True, "agents": [
                    ag("e4", "Only agent"), ag("e5", "Second helper")],
                "rows": [row("Only agent", "e4")]}, busy=True)

            def prompt_after_enter(n=n, add=add):
                if until(lambda: [e for e in events(n) if e["ev"] == "byte"
                                  and e["text"] == "0d"], 8):
                    time.sleep(0.3)
                    p = os.path.join(fc, n + ".ctl")
                    with open(p) as f:
                        c = json.load(f)
                    c.update(add)
                    with open(p + ".t", "w") as f:
                        json.dump(c, f)
                    os.replace(p + ".t", p)
            th = threading.Thread(target=prompt_after_enter)
            th.start()
            rc, o, ev = view(n, "e5", env={"DCH_VIEW_MS": "2000"})
            th.join()
            check("XI121 %s: a permission prompt after /tasks%s: refused, "
                  "no Esc, nothing viewed" % (tag, {
                      "P1": " (control: the composer kept, look-alike "
                            "above)", "P2": ", look-alike above, the mode "
                            "row under it", "P3": ", look-alike above, no "
                            "mode row", "P4": " alone"}[tag]),
                  rc == 1 and o.get("result") == "refused" and
                  not lone_esc(ev) and not views(ev) and
                  not [e for e in ev if e["ev"] in ("kill", "stop")],
                  (rc, o, [e["text"] for e in ev if e["ev"] == "byte"][-6:]))
        n = sess("r4", {"version": V, "agents": [ag("r41", "Explore")],
                        "rows": [SHELL, row("Explore", "r41")],
                        "hints": False})
        rc, o, ev = view(n, "r41")
        check("XI7: a list with no 'Esc to close' hints row is not the "
              "dialog: timeout, no key", rc == 1 and
              is_(o, "refused", "timeout") and not views(ev) and
              not lone_esc(ev), (rc, o, views(ev)))

        # XI3: only a transcript line's top-level "version" counts
        n = sess("x3", {"version": V, "agents": [ag("x31", "Write it")],
                        "rows": [row("Write it", "x31"), SHELL]})
        append_line({"type": "assistant", "version": V, "message": {
            "content": [{"type": "tool_use", "id": "toolu_x",
                         "name": "mcp__pkg__info",
                         "input": {"version": "1.0.0"}}]}})
        rc, o, ev = view(n, "main")
        check("XI3 C1: on %s a later tool input's version 1.0.0 is not the "
              "version: already_main (no key, #871)" % V, rc == 0 and
              is_(o, "already_main") and not [
                  e for e in ev if e["ev"] == "byte"], (rc, o))
        n = sess("x4", {"version": "2.1.999", "agents": [
            ag("x41", "Write it")], "rows": [row("Write it", "x41"), SHELL]})
        append_line({"type": "assistant", "version": "2.1.999", "message": {
            "content": [{"type": "tool_use", "id": "toolu_y",
                         "name": "mcp__pkg__pin",
                         "input": {"version": V}}]}})
        rc, o, ev = view(n, "main")
        check("XI3 C2: on 2.1.999 a tool input's version %s does not "
              "count: refused unverified, no key" % V, rc == 1 and
              unverified(o, "2.1.999") and no_keys(ev), (rc, o))

        # XI4: a description over the meta's 200-byte cap, shown whole
        asc = "Investigate " + "the flaky login test " * 11
        n = sess("x6", {"version": V, "agents": [ag("x61", asc),
                                                 ag("x62", "Other")],
                        "rows": [dict(row(asc.rstrip(), "x61"), meta=[]),
                                 dict(row("Other", "x62"), meta=[])]},
                 size="260x30")
        rc, o, ev = view(n, "x61")
        check("XI4: %d bytes of ASCII shown whole at 260 columns: switched"
              % len(asc.rstrip()), rc == 0 and is_(o, "switched") and
              views(ev) == ["x61"], (rc, o, views(ev)))
        safe("XI4 ASCII", ev)
        cjk = "\u4fee\u590d\u767b\u5f55\u6d4b\u8bd5" * 12
        n = sess("x7", {"version": V, "agents": [ag("x71", cjk),
                                                 ag("x72", "Other")],
                        "rows": [dict(row(cjk, "x71"), meta=[]),
                                 dict(row("Other", "x72"), meta=[])]},
                 size="200x30")
        rc, o, ev = view(n, "x71")
        check("XI4: 72 CJK characters (216 bytes) shown whole at 200 "
              "columns: switched", rc == 0 and is_(o, "switched") and
              views(ev) == ["x71"], (rc, o, views(ev)))
        safe("XI4 CJK", ev)

        # XI15: the same over-cap descriptions with facts shown: the name
        # column is cut at 50 with "\u2026", the want itself at its cap
        for tag, d in (("242 B ASCII", asc), ("216 B CJK", cjk)):
            n = sess("x8" + tag[:2].strip(), {"version": V, "agents": [
                ag("x81", d), ag("x82", "Other")],
                "rows": [row(d.rstrip(), "x81"), row("Other", "x82")]})
            rc, o, ev = view(n, "x81")
            check("XI15: %s with facts, name cut with \u2026: switched" % tag,
                  rc == 0 and is_(o, "switched") and views(ev) == ["x81"],
                  (rc, o, views(ev)))
            safe("XI15 " + tag, ev)

        # #793 (Prosper #2222): a hard total cap, and the close rule on
        # SIGTERM. "stuck" ignores Up/Down, so each key waits out va_until.
        stuck = {"version": V, "agents": [ag("h1", "Near one"),
                                          ag("h2", "Far one")],
                 "rows": [row("Near one", "h1"), row("Far one", "h2")],
                 "stuck": True}
        n = sess("hc", stuck)
        t0 = time.time()
        rc, o, ev = view(n, "h2", env={"DCH_VIEW_TOTAL_MS": "4500"})
        took = time.time() - 0.3 - t0
        check("#793: a stuck focus under DCH_VIEW_TOTAL_MS 4500: timeout, "
              "the detail names the cap, the list closed by Esc, %.1f s"
              % took, rc == 1 and is_(o, "refused", "timeout") and
              "4.5 s cap was reached" in o.get("detail", "") and
              "the dialog is closed" in o.get("detail", "") and
              [e["text"] for e in ev if e["ev"] == "tasks_close"] ==
              ["esc"] and took <= 5.5, (rc, o, took))
        safe("#793 cap", ev, escs=1)
        n = sess("hs", stuck)
        k = len(events(n))
        p = subprocess.Popen([DCH, "--view-agent", n, "h2", "--json"],
                             stdout=subprocess.PIPE, text=True)
        until(lambda: [e for e in events(n)[k:] if e["ev"] == "tasks_open"],
              10)
        time.sleep(0.5)     # Down sent, its wait running
        t0 = time.time()
        p.send_signal(signal.SIGTERM)
        out = p.communicate(timeout=20)[0]
        took = time.time() - t0
        time.sleep(0.3)
        ev = events(n)[k:]
        try:
            o = json.loads(out)
        except ValueError:
            o = {"raw": out}
        check("#793: SIGTERM mid-drive: interrupted, the list closed by Esc "
              "within %.1f s" % took, p.returncode == 1 and
              is_(o, "refused", "interrupted") and
              "the dialog is closed" in o.get("detail", "") and
              [e["text"] for e in ev if e["ev"] == "tasks_close"] ==
              ["esc"] and took <= 4, (p.returncode, o, took))
        safe("#793 SIGTERM", ev, escs=1)

        # --- DCH_NO_DETECT, and the text shape -----------------------------
        n = sess("nd", {"version": V, "agents": [ag("l1", "Agent")],
                        "rows": [row("Agent", "l1")]})
        rc, o, ev = view(n, "l1", env={"DCH_NO_DETECT": "1"})
        check("DCH_NO_DETECT: no_screen, no byte", rc == 1 and
              is_(o, "refused", "no_screen") and
              not [e for e in ev if e["ev"] == "byte"], (rc, o))
        rc, err, ev = view(n, "zz", json_=False)
        check("text mode: stderr 'dch: <name>: <what> (not_listed)', exit 1",
              rc == 1 and err.startswith("dch: %s: " % n) and
              err.rstrip().endswith("(not_listed)"), (rc, err))
        r = run("--view-agent", n)
        check("usage: one word is exit 1", r.returncode == 1 and
              "usage" in r.stderr, r.stderr)
    finally:
        for n in names:
            try:
                run("-k", n, timeout=30)
            except Exception:
                pass
        # whatever -k missed: XDG_RUNTIME_DIR is this run's tmp
        run("-kl", timeout=60)
        shutil.rmtree(tmp, ignore_errors=True)
    print("PASS" if not fails else "%d FAIL" % fails)
    return fails


lite = False
if __name__ == "__main__":
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(143))
    sys.exit(1 if main() else 0)
