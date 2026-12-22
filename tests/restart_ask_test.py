"""#920: Claude Code's folder-trust prompt ("Trust this folder?", "Trust
this repository?") and its model-switch prompt on a resumed conversation
("Switch model?") wait for a human: Enter or Esc on the trust prompt picks
its default, "No, exit", and ends the session.

dch reads them as blocked: --ls-json gives state "blocked", the question as
state_reason and "prompt": "trust" | "model_switch". --say skips them with
reason "prompt". A restart that finds one on the screen, or whose relaunch
(claude --resume) lands on one, stops at once with reason "prompt" and the
question, and types nothing onto it (no Enter, no resume message). Both
option layouts are covered: numbered ("1. Yes") and bare ("Yes").

Drives tests/fake_claude.py as `claude` (the "ask", "ask_on" and
"ask_numbered" knobs), HOME and XDG_RUNTIME_DIR in a temp dir.

Run:  python3 tests/restart_ask_test.py        (uses ./dch)
"""
import json, os, sys, time

from agent_restart_lib import (DCH, TAG, run, until, ndjson, agent_finals,
                               alive, finish)
import agent_restart_lib
import shutil, stat, subprocess, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
Q = {"folder": ("Trust this folder?", "trust"),
     "repository": ("Trust this repository?", "trust"),
     "switch": ("Switch model?", "model_switch")}


def main():
    if not os.access(DCH, os.X_OK):
        print("FAIL: dch not executable at", DCH)
        return 1
    tmp = tempfile.mkdtemp()
    home = os.path.join(tmp, "home")
    fc = os.path.join(tmp, "fc")
    bindir = os.path.join(tmp, "bin")
    proj = os.path.join(tmp, "proj")
    for d in (home, fc, bindir, proj):
        os.mkdir(d)
    os.makedirs(os.path.join(home, ".claude", "sessions"), mode=0o700)
    p = os.path.join(bindir, "claude")
    shutil.copy(os.path.join(HERE, "fake_claude.py"), p)
    os.chmod(p, os.stat(p).st_mode | stat.S_IXUSR)
    with open(os.path.join(fc, "version"), "w") as f:
        f.write("1.0.0")
    os.environ.update(HOME=home, XDG_RUNTIME_DIR=tmp, FAKE_CLAUDE_DIR=fc,
                      PATH=bindir + os.pathsep + os.environ["PATH"],
                      DCH_AGENT_SETTLE_MS="500", DCH_AGENT_STEP_MS="10000",
                      DCH_AGENT_TIMEOUT_MS="30000")
    for k in ("DCH_SESSION", "DCH_SOCKET_DIR", "CLAUDE_CONFIG_DIR",
              "DCH_PAUSE_MSG", "DCH_RESUME_MSG", "DCH_NO_DETECT"):
        os.environ.pop(k, None)
    os.chdir(proj)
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

    def sess(base, **ctl):
        n = "%s%s" % (base, TAG)
        names.append(n)
        setctl(n, **ctl)
        subprocess.run([DCH, "--spawn", n, "--size", "100x30", "claude"],
                       capture_output=True, check=True)
        return n

    def events(n):
        try:
            with open(os.path.join(fc, n + ".log")) as f:
                return [json.loads(l) for l in f if l.strip()]
        except OSError:
            return []

    def starts(n):
        return [e for e in events(n) if e["ev"] == "start"]

    def keys(n, ev="ask_key"):
        return [e for e in events(n) if e["ev"] == ev]

    def up(n, count=1, text="auto mode on", t=15.0):
        s = until(lambda: len(starts(n)) >= count and starts(n)[count - 1], t)
        if s:
            pids.add(s["pid"])
            rec = os.path.join(home, ".claude", "sessions",
                               "%d.json" % s["pid"])
            until(lambda: os.path.exists(rec), t)
            until(lambda: text in run("--read", n).stdout, t)
        return s

    def row(n):
        try:
            rows = json.loads(run("--ls-json").stdout)
        except ValueError:
            return {}
        return next((r for r in rows if r.get("name") == n), {})

    lite = False
    try:
        probe = "probe%s" % TAG
        subprocess.run([DCH, "--spawn", probe, "sh"], capture_output=True)
        lite = run("--read", probe).returncode == 3
        run("-k", probe)
        if lite:
            print("  skip: dch-lite has no terminal mirror")
            return finish(fails, tmp, names, pids)

        # --- A/B: the prompt on start; --ls-json and --say ----------------
        for kind, numbered in (("folder", True), ("repository", True),
                               ("switch", True), ("folder", False),
                               ("switch", False)):
            q, pk = Q[kind]
            lay = "numbered" if numbered else "bare"
            n = sess("ask" + kind[:3] + lay[0], ask=kind,
                     ask_numbered=numbered)
            s = up(n, text=q)
            scr = run("--read", n).stdout
            check("%s (%s): the fake drew the prompt" % (kind, lay),
                  s and q in scr and
                  (("1. Yes" in scr) == numbered))
            r = until(lambda: row(n).get("state") == "blocked" and row(n), 5)
            r = r or row(n)
            sr = run("--say", n, "--json", "--", "hello")
            objs = ndjson(sr.stdout) or []
            print("     | ls %s; say %s" % (json.dumps(
                {k: r.get(k) for k in ("state", "state_source",
                                       "state_reason", "prompt")}),
                [(o.get("result"), o.get("reason")) for o in objs]))
            check("%s (%s): --ls-json state blocked, state_reason %r, "
                  "prompt %r; --say skipped, reason prompt, nothing typed" %
                  (kind, lay, q, pk),
                  (r.get("state"), r.get("state_source"),
                   r.get("state_reason"), r.get("prompt")) ==
                  ("blocked", "screen", q, pk) and
                  [(o.get("result"), o.get("reason")) for o in objs] ==
                  [("skipped", "prompt")] and keys(n) == [] and
                  keys(n, "line") == [])
            run("-k", n)
            names.remove(n)

        # --- C: a restart that finds the switch prompt on the screen ------
        n = sess("askrs", ask="switch")
        up(n, text="Switch model?")
        with open(os.path.join(fc, "version"), "w") as f:
            f.write("2.0.0")
        r = run("--restart", n, "--include-agents", "--json", timeout=120)
        fin = agent_finals(ndjson(r.stdout)).get(n) or {}
        check("restart onto a shown switch prompt: skipped, reason prompt, "
              "the question in the detail, nothing typed",
              fin.get("reason") == "prompt" and
              "Switch model?" in (fin.get("detail") or "") and
              keys(n) == [] and keys(n, "line") == [] and
              len(starts(n)) == 1)
        run("-k", n)
        names.remove(n)

        # --- D: the relaunch (claude --resume) lands on the prompt --------
        ver = 2
        for kind, numbered in (("folder", True), ("repository", True),
                               ("switch", True), ("repository", False)):
            q, pk = Q[kind]
            lay = "numbered" if numbered else "bare"
            n = sess("askd" + kind[:3] + lay[0], ask=kind, ask_on="resume",
                     ask_numbered=numbered)
            up(n)
            ver += 1
            with open(os.path.join(fc, "version"), "w") as f:
                f.write("%d.0.0" % ver)
            t0 = time.time()
            r = run("--restart", n, "--include-agents", "--json",
                    timeout=120)
            took = time.time() - t0
            fin = agent_finals(ndjson(r.stdout)).get(n) or {}
            s2 = starts(n)[1] if len(starts(n)) > 1 else None
            if s2:
                pids.add(s2["pid"])
            print("     | %s" % json.dumps(fin))
            check("%s (%s): relaunch lands on the prompt: reason prompt, "
                  "%r in the detail, under the step limit (%.1fs), nothing "
                  "typed onto it, the relaunched claude still up" %
                  (kind, lay, q, took),
                  fin.get("reason") == "prompt" and
                  q in (fin.get("detail") or "") and took < 9.0 and
                  s2 is not None and "--resume" in s2["argv"] and
                  keys(n) == [] and
                  [e for e in keys(n, "line") if e["pid"] == s2["pid"]] == []
                  and alive(s2["pid"]))
            r2 = row(n)
            check("%s (%s): --ls-json after the relaunch: blocked, %r, "
                  "prompt %r" % (kind, lay, q, pk),
                  (r2.get("state"), r2.get("state_reason"),
                   r2.get("prompt")) == ("blocked", q, pk))
            run("-k", n)
            names.remove(n)

        # --- E (guard, passes on the base too): a question row with no
        # Yes and No option rows below it is ordinary text, not a prompt --
        n = sess("askno", screen=["Trust this folder?", "Yes, I read it",
                                  "2) No way", "Nothing to do"])
        up(n, text="Nothing to do")
        r = row(n)
        check("a question with a Yes row but no No option row (\"2) No\" "
              "is not an N. number): no prompt field",
              r.get("name") == n and "prompt" not in r and
              r.get("state_reason") is None)
        run("-k", n)
        names.remove(n)
    except Exception:
        import traceback
        traceback.print_exc()
        fails += 1
    return finish(fails, tmp, names, pids)


if __name__ == "__main__":
    sys.exit(main())
