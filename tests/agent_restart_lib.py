"""Agent-aware `dch --restart --include-agents`: pause Claude, wait, relaunch
with --resume.

Drives tests/fake_claude.py installed as `claude` first on PATH, with HOME
pointing at a temp dir so its session records never touch a real ~/.claude.
Covers the end-to-end restart under a wrapper (`fakewrap wrap claude ...`),
argv rewriting, concurrency (a slow agent does not hold up the rest), the
holds (shell status, subagent panel, a pause queued while busy), the gate
(dialog, draft: nothing typed), timeout, /exit that never comes, a crash,
self-restart, shell-launched Claude, an old master, -f, a decoy resume line
and a mangled (SGR-split, hard-wrapped) exit line. Also: Enter only once the
text shows in the composer (a prompt raised by the paste gets no Enter, a
"[Pasted text #1]" placeholder counts), SIGTERM while waiting (resume typed),
a second Ctrl-C once claude is relaunched (no "resume by hand", #067),
a pending respawn, a crash's last output in the report, a master stalled
(SIGSTOP, 3 s) right after /exit or right after the relaunch: waited out, not
taken for a gone session, relaunched once. The agent step is opt-in: without
--include-agents nothing is typed, and `--restart <name>` touches only that
session's agent. A Claude typed into the session's shell is skipped, -f
or stale (#049: /exit would hand the shell back and run what followed
claude on its line; `claude; touch f` never runs the touch). --json: stdout
is NDJSON, the master pass included. On dch-lite it checks the step is skipped with a note, only when a
session runs claude and the flag is given.

Run:  python3 tests/agent_restart_test.py        (uses ./dch)
"""
import isolate  # noqa: F401  first (#930)
import json, os, shutil, signal, socket, stat, subprocess, sys, tempfile
import threading, time, traceback

HERE = os.path.dirname(os.path.abspath(__file__))
DCH = os.path.abspath(os.environ.get("DCH", os.path.join(HERE, "..", "dch")))
TAG = str(os.getpid())
PAUSE = "pause all work, i need to restart you"
RESUME = "resume all work"


def run(*args, timeout=60, env=None):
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


def ndjson(out):
    """Every stdout line parsed, or None when one is not a JSON object."""
    try:
        objs = [json.loads(l) for l in out.splitlines()]
    except ValueError:
        return None
    return objs if all(isinstance(o, dict) for o in objs) else None


def agent_finals(objs):
    """The agent pass's result objects by name (not the master pass's)."""
    return {o["name"]: o for o in objs or []
            if "result" in o and "phase" not in o}


def alive(pid):
    try:
        os.kill(pid, 0)
        return True
    except OSError:
        return False


def main(part):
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
    shutil.copy(os.path.join(HERE, "fake_claude.py"),
                os.path.join(bindir, "claude"))
    with open(os.path.join(bindir, "fakewrap"), "w") as f:
        # headroom-like: stays the session's child, claude its grandchild
        f.write('#!/bin/sh\n[ "$1" = wrap ] && shift\n"$@"\nexit $?\n')
    for b in ("claude", "fakewrap"):
        p = os.path.join(bindir, b)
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
    sockdir = os.path.join(tmp, "dch-%d" % os.getuid())
    os.chdir(proj)
    names, pids = [], set()
    fails = 0

    def check(msg, cond):
        nonlocal fails
        print("  %s %s" % ("ok  " if cond else "FAIL", msg))
        if not cond:
            fails += 1

    def sess(base, *cmd, **ctl):
        n = "%s%s" % (base, TAG)
        names.append(n)
        if ctl:
            setctl(n, **ctl)
        subprocess.run([DCH, "--spawn", n, "--size", "100x30"] + list(cmd),
                       capture_output=True, check=True)
        return n

    def setctl(n, **ctl):
        with open(os.path.join(fc, n + ".ctl.tmp"), "w") as f:
            json.dump(ctl, f)
        os.rename(os.path.join(fc, n + ".ctl.tmp"),
                  os.path.join(fc, n + ".ctl"))

    def events(n):
        try:
            with open(os.path.join(fc, n + ".log")) as f:
                return [json.loads(l) for l in f if l.strip()]
        except OSError:
            return []

    def starts(n):
        return [e for e in events(n) if e["ev"] == "start"]

    def typed(n, pid=None):
        return [e["text"] for e in events(n)
                if e["ev"] == "line" and (pid is None or e["pid"] == pid)]

    def up(n, count=1, t=10.0):
        """The fake's count-th start, once it has painted its screen."""
        s = until(lambda: len(starts(n)) >= count and starts(n)[count - 1], t)
        if s:
            pids.add(s["pid"])
            until(lambda: lite or "auto mode on" in run("--read", n).stdout)
        return s

    def cmd(n):
        r = run("--cmd", n)
        return json.loads(r.stdout) if r.returncode == 0 else None

    def masters(sock):
        out = subprocess.run(["ps", "-eo", "pid,command"],
                             capture_output=True, text=True, errors="replace").stdout
        return [int(l.split()[0]) for l in out.splitlines()
                if "--master-of" in l and sock in l]

    def restart_all(*extra, env=None):
        return run("--restart", "--all", "--include-agents", *extra, env=env,
                   timeout=120)

    lite = False
    try:
        probe = sess("probe", "sh")
        lite = run("--read", probe).returncode == 3
        run("-k", probe)
        names.remove(probe)
        if part == "a":
            r = run("-ls", "--include-agents")
            check("--include-agents without --restart: usage error",
                  r.returncode == 1 and
                  "--include-agents only works with --restart" in r.stderr)
            r = run("-ls", "--json")
            check("--json elsewhere: usage error",
                  r.returncode == 1 and "--json only works with" in r.stderr)

        if lite and part != "a":
            return finish(fails, tmp, names, pids)
        if lite:
            sh = sess("litesh", "sh")
            r = restart_all()
            check("lite: no note when no session runs claude",
                  "agents:" not in r.stdout)
            run("-k", sh)
            names.remove(sh)
            n = sess("lite", "claude")
            up(n)
            with open(os.path.join(fc, "version"), "w") as f:
                f.write("2.0.0")
            r = restart_all()
            check("lite: agent step skipped with a one-line note",
                  "dch-lite has no terminal mirror" in r.stdout)
            r = restart_all("--json")
            objs = ndjson(r.stdout)
            check("lite: --json pure NDJSON, the agent skipped no_screen",
                  objs is not None and r.returncode == 0 and
                  (agent_finals(objs).get(n) or {}).get("reason") ==
                  "no_screen" and
                  all(o.get("phase") == "master" for o in objs
                      if o["name"] != n))
            # #673: a Codex and a shell get a final line too
            cxb = subprocess.run(["cc", "-o", os.path.join(bindir, "codex"),
                                  os.path.join(HERE, "fake_codex.c")],
                                 capture_output=True)
            d = os.path.join(tmp, "cxdir")
            os.makedirs(d, exist_ok=True)
            os.environ["FAKE_CODEX_DIR"] = d
            xn = sess("litex", "codex", "--no-daemon")
            del os.environ["FAKE_CODEX_DIR"]
            sn = sess("lites", "sh")
            time.sleep(0.5)
            r = restart_all("--json")
            fin = agent_finals(ndjson(r.stdout))
            got = {k: ((fin.get(v) or {}).get("result"),
                       (fin.get(v) or {}).get("reason"),
                       (fin.get(v) or {}).get("agent"))
                   for k, v in (("c", n), ("x", xn), ("s", sn))}
            check("lite: --all --json, one final per session: Claude and "
                  "Codex skipped/no_screen, the shell skipped/not_claude/null",
                  cxb.returncode == 0 and got == {
                      "c": ("skipped", "no_screen", "claude"),
                      "x": ("skipped", "no_screen", "codex"),
                      "s": ("skipped", "not_claude", None)})
            hn = sess("liteh", "sh")
            time.sleep(0.5)
            run("--run", hn, "claude")
            until(lambda: len(starts(hn)) >= 1)
            time.sleep(0.5)
            r = restart_all("--json")
            f2 = (agent_finals(ndjson(r.stdout)).get(hn) or {})
            check("lite: Claude typed into a shell: skipped/no_screen/claude",
                  (f2.get("result"), f2.get("reason"), f2.get("agent")) ==
                  ("skipped", "no_screen", "claude"))
            r = run("--restart", "--all")
            check("lite: no note without --include-agents",
                  "agents:" not in r.stdout)
            check("lite: nothing typed into the agent", typed(n) == [])
            return finish(fails, tmp, names, pids)

        if part == "a":
            # --- end to end: a wrapper, two agents, holds, concurrency -------
            a = sess("aga", "fakewrap", "wrap", "claude", "--chrome",
                     "--continue", "--model", "sonnet", "--fork-session",
                     decoy=True)
            b = sess("agb", "claude", "-r", "--session-id=1234", "--", "hi",
                     shell=True, mangle=True)
            c = sess("agc", "claude", subagents=1)
            d = sess("agd", "claude", busy=True)
            sa, sb, sc, sd = up(a), up(b), up(c), up(d)
            asock = os.path.join(sockdir, a + ".sock")
            m0, ino0 = masters(asock), os.lstat(asock).st_ino
            # a turn before the pause puts a decoy resume line on a's screen
            run("--send", a, "hello")
            run("--keys", a, "enter")
            until(lambda: any(e["ev"] == "turn" for e in events(a)))
            time.sleep(1.0)
            with open(os.path.join(fc, "version"), "w") as f:
                f.write("2.0.0")

            # b's shell must hold for the whole run: no DCH_AGENT_SHELL_MS grace
            proc = subprocess.Popen([DCH, "--restart", "--all", "--include-agents"],
                                    stdout=subprocess.PIPE,
                                    stderr=subprocess.STDOUT, text=True,
                                    env=dict(os.environ,
                                             DCH_AGENT_SHELL_MS="600000"))
            # four pauses go out one by one first; seen to take ~14s on a busy host
            a2 = up(a, 2, 45.0)
            check("a relaunched while b (shell), c (subagent), d (busy) wait",
                  a2 and not any(t == "/exit" for n in (b, c, d)
                                 for t in typed(n)))
            check("a got the resume message after the relaunch",
                  until(lambda: any(t.startswith(RESUME)
                                    for t in typed(a, a2 and a2["pid"]))))
            check("pause queued while busy: d took nothing yet",
                  not any(e["ev"] == "turn" for e in events(d)))
            time.sleep(1.5)
            check("shell status holds b", "/exit" not in typed(b))
            check("subagent panel holds c", "/exit" not in typed(c))
            setctl(b, mangle=True)
            setctl(c)
            setctl(d)
            out, _ = proc.communicate(timeout=90)
            print("     | " + out.rstrip().replace("\n", "\n     | "))
            check("--restart --all exits 0", proc.returncode == 0)

            # a: the whole flow
            ta = typed(a, sa["pid"])
            check("a received the pause text, then /exit",
                  ta[-2:-1] and ta[-2].startswith(PAUSE) and "TaskStop" in ta[-2]
                  and ta[-1] == "/exit")
            want = ["fakewrap", "wrap", "claude", "--resume", sa["sid"],
                    "--chrome", "--model", "sonnet"]
            check("a relaunched as wrapper + original args + --resume <id>",
                  (cmd(a) or {}).get("argv") == want)
            check("a's new claude got --resume <id> right after the token",
                  a2 and a2["argv"] == want[3:])
            check("a resumed the real id, not the decoy",
                  a2 and a2["sid"] == sa["sid"] and
                  "%s: claude 1.0.0 -> 2.0.0, resumed %s" % (a, sa["sid"]) in out)
            check("#364: the relaunched claude has MCP_CONNECTION_NONBLOCKING=0, "
                  "the first start none",
                  a2 and a2["nonblocking"] == "0" and sa["nonblocking"] is None)
            check("a relaunched in the same cwd",
                  a2 and os.path.realpath(a2["cwd"]) == os.path.realpath(proj))
            check("a: same master pid, same socket inode",
                  masters(asock) == m0 and os.lstat(asock).st_ino == ino0)
            # b: -r with no value, --session-id=, positional after --
            b2 = up(b, 2)
            check("b relaunched: -r (no value), --session-id= and the "
                  "one-shot `-- hi` dropped (#138)",
                  (cmd(b) or {}).get("argv") ==
                  ["claude", "--resume", sb["sid"]])
            check("b: SGR-split, wrapped exit line still gives the real id",
                  b2 and b2["sid"] == sb["sid"] and "exit line said" not in out
                  and "no resume line" not in out)
            check("c restarted once its subagent panel cleared",
                  up(c, 2) and RESUME in " ".join(typed(c)))
            ev = [(e["ev"], e.get("text", "")) for e in events(d)]
            tp = [i for i, e in enumerate(ev)
                  if e[0] == "turn" and e[1].startswith(PAUSE)]
            tx = [i for i, e in enumerate(ev) if e == ("line", "/exit")]
            check("d: the queued pause was taken before /exit",
                  tp and tx and tp[0] < tx[0])
            check("every agent got the resume message",
                  all(any(t.startswith(RESUME) for t in typed(n))
                      for n in (a, b, c, d)))

            # --- current agents are left alone without -f -------------------
            counts = {n: len(typed(n)) for n in (a, b, c, d)}
            r = restart_all()
            check("all current: one summary line, nothing typed",
                  "all claude agents already on claude 2.0.0" in r.stdout and
                  all(len(typed(n)) == counts[n] for n in (a, b, c, d)) and
                  r.returncode == 0)

            # --- opt-in, and one session at a time ---------------------------
            def snap():
                return {n: (len(starts(n)), len(typed(n))) for n in (a, b, c, d)}
            with open(os.path.join(fc, "version"), "w") as f:
                f.write("2.5.0")
            z = sess("agz", "sh")
            s0 = snap()
            r = run("--restart", "--all", timeout=120)
            check("--restart --all without --include-agents: masters only, no "
                  "agent lines, nothing typed",
                  r.returncode == 0 and "claude" not in r.stdout and
                  snap() == s0)
            r = run("--restart", c, timeout=120)
            check("--restart <name> without the flag: agent untouched",
                  r.returncode == 0 and "claude" not in r.stdout and
                  snap() == s0)
            r = run("--restart", c, "--include-agents", timeout=120)
            s1 = snap()
            check("--restart <name> --include-agents: only that stale agent",
                  r.returncode == 0 and up(c, 3) and
                  "%s: claude 2.0.0 -> 2.5.0" % c in r.stdout and
                  all(s1[n] == s0[n] for n in (a, b, d)))
            r = run("--restart", c, "--include-agents", timeout=120)
            check("--restart <name> --include-agents, current: one line for it",
                  r.returncode == 0 and snap() == s1 and
                  "%s: already on claude 2.5.0" % c in r.stdout and
                  "all claude agents" not in r.stdout)
            r = run("-f", "--restart", c, "--include-agents", timeout=120)
            check("-f --restart <name> --include-agents restarts a current agent",
                  r.returncode == 0 and up(c, 4) and
                  "%s: claude 2.5.0 -> 2.5.0" % c in r.stdout and
                  all(snap()[n] == s0[n] for n in (a, b, d)))
            r = run("--restart", z, "--include-agents", timeout=120)
            check("--restart <sh session> --include-agents: no agent line",
                  r.returncode == 0 and len(r.stdout.splitlines()) == 1 and
                  r.stdout.startswith("%s: restarted on dch" % z))
            with open(os.path.join(fc, "version"), "w") as f:
                f.write("2.0.0")
            for n in (b, c, d, z):
                run("-k", n)
                names.remove(n)
            # a long pause text: the composer shows Claude's paste placeholder
            longp = PAUSE + ". " + "please " * 150
            r = restart_all("-f", env=dict(os.environ, DCH_PAUSE_MSG=longp))
            check("-f restarts a current agent; a collapsed paste counts as "
                  "landed", r.returncode == 0 and up(a, 3) and
                  "%s: claude 2.0.0 -> 2.0.0" % a in r.stdout and
                  longp.strip() in [t.strip() for t in typed(a)])
            # a hidden end of paste in both messages (#970): the composer is
            # compared with the cleaned text, so both count as landed
            esc = "\x1b[201~%s\rand more"
            r = restart_all("-f", env=dict(
                os.environ, DCH_PAUSE_MSG=esc % "hold",
                DCH_RESUME_MSG=esc % "go on", DCH_AGENT_LAND_MS="5000"))
            check("an end of paste in the pause and resume messages: each "
                  "one message, landed", r.returncode == 0 and up(a, 4) and
                  "[201~hold\nand more" in typed(a) and
                  "resume message typed" not in r.stderr and
                  until(lambda: "[201~go on\nand more" in
                        typed(a, up(a, 4)["pid"])))

            # --- dch -k after an agent restart leaves no claude alive ---------
            a3 = up(a, 4) or {"pid": 0}
            wrapper = (cmd(a) or {}).get("pid")
            run("-k", a)
            names.remove(a)
            check("dch -k after an agent restart leaves no claude behind",
                  until(lambda: not alive(a3["pid"]) and
                        not (wrapper and alive(wrapper)), 5.0))

            # --- failure paths: each reported, exit 1 ------------------------
            # Pauses go out one after another and a paste that never lands
            # takes DCH_AGENT_LAND_MS, so this batch gets a pause timeout with real
            # headroom; the timeout case runs on its own below.
            g = sess("agg", "claude", dialog=True)
            h = sess("agh", "sh", "-c", "claude; sleep 60")
            dr = sess("agr", "claude", draft="half typed")
            x = sess("agx", "claude", noexit=True)
            k = sess("agk", "claude", crash=True)
            pp = sess("agp", "claude", dialog_on_paste=True, pasted_decoy=True)
            q = sess("agq", "claude")
            for n in (g, h, dr, x, k, pp, q):
                up(n)
            run("--respawn", q, "--", "true")
            with open(os.path.join(fc, "version"), "w") as f:
                f.write("3.0.0")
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
            xsock = os.path.join(sockdir, x + ".sock")
            t0 = time.time()
            # DCH_AGENT_LAND_MS stays: agp's prompt is one dch cannot detect,
            # so only the land window ends its wait (the known one: below)
            r = restart_all(env=dict(os.environ, DCH_AGENT_TIMEOUT_MS="60000",
                                     DCH_AGENT_STEP_MS="3000",
                                     DCH_AGENT_LAND_MS="3000"))
            took = time.time() - t0
            srv.close()
            print("     | failure batch took %.1fs" % took)
            print("     | " + r.stdout.rstrip().replace("\n", "\n     | "))
            check("failures exit 1", r.returncode == 1)
            check("dialog up: reported, nothing typed",
                  "%s: NOT restarted — a prompt or dialog" % g in r.stdout and
                  typed(g) == [])
            check("draft in the composer: reported, nothing typed",
                  "%s: NOT restarted — the composer holds an unsent draft" % dr
                  in r.stdout and typed(dr) == [])
            check("claude started in a shell: skipped",
                  "%s: skipped — claude was started inside the session's shell"
                  % h in r.stdout and typed(h) == [])
            cx = cmd(x)
            check("/exit never happens: hold cancelled, claude still running",
                  "%s: NOT restarted — /exit did not end claude" % x in r.stdout
                  and cx and cx["state"] == "running" and len(starts(x)) == 1)
            check("crash on /exit: reported with its last output, not "
                  "relaunched, session ended",
                  "%s: NOT restarted — claude exited with status 3" % k
                  in r.stdout and "Error: fake claude crashed / at teardown "
                  "(fake.js:42))" in r.stdout and len(starts(k)) == 1 and
                  until(lambda: not os.path.exists(
                      os.path.join(sockdir, k + ".sock"))))
            check("prompt raised by the paste: no Enter reaches it, reported",
                  "%s: NOT restarted — the pause message did not land in the "
                  "composer; Enter not pressed" % pp in r.stdout and
                  not any(e["ev"] in ("enter_dialog", "line")
                          for e in events(pp)))
            check("pending respawn: skipped as such",
                  "%s: skipped — a respawn is pending (armed)" % q in r.stdout
                  and typed(q) == [])
            run("--respawn", q, "--cancel")
            check("old master: skipped with a note",
                  "old%s: skipped — its master predates agent restart" % TAG
                  in r.stdout)
            if os.path.exists(old):
                os.unlink(old)
            for n in (g, h, dr, x, k, pp, q):
                if n in names:
                    run("-k", n)
                    names.remove(n)

            # --- a known prompt raised by the paste: reported at once (#055),
            # not after the 30 s land window; still no Enter on it ------------
            pk = sess("agpk", "claude", dialog_on_paste="known")
            up(pk)
            t0 = time.time()
            r = run("-f", "--restart", pk, "--include-agents", timeout=120)
            took = time.time() - t0
            print("     | known dialog on paste: %.1fs" % took)
            check("known prompt raised by the paste: reported within seconds, "
                  "no Enter reaches it",
                  r.returncode == 1 and took < 15 and
                  "%s: NOT restarted — the pause message did not land in the "
                  "composer; Enter not pressed" % pk in r.stdout and
                  not any(e["ev"] in ("enter_dialog", "line")
                          for e in events(pk)))
            run("-k", pk)
            names.remove(pk)

            # --- claude typed into the session's shell: skipped (#049) ---------
            y = sess("agy", "sh")
            mark = os.path.join(tmp, y + ".ran")
            time.sleep(0.3)
            run("--run", y, "claude; touch %s" % mark)
            y1 = up(y)
            z = sess("agz", "claude")
            z1 = up(z)
            with open(os.path.join(fc, "version")) as f:
                ver = f.read().strip()
            r = run("-f", "--restart", y, "--include-agents", timeout=120)
            print("     | " + r.stdout.rstrip().replace("\n", "\n     | "))
            check("shell claude -f: skipped as in 1.23, nothing typed, exit 0",
                  r.returncode == 0 and y1 and typed(y) == [] and
                  "%s: skipped — claude was started inside the session's shell, "
                  "not as its command\n" % y in r.stdout)
            # stale without -f, and --json: the master pass is NDJSON too
            ver2 = ver + ".1"
            with open(os.path.join(fc, "version"), "w") as f:
                f.write(ver2)
            r = run("--restart", y, "--include-agents", "--json", timeout=120)
            print("     | " + r.stdout.rstrip().replace("\n", "\n     | "))
            objs = ndjson(r.stdout) or []
            check("--json, stale shell claude: master ok, then skipped/in_shell",
                  r.returncode == 0 and ndjson(r.stdout) is not None and
                  [(o.get("phase"), o.get("result")) for o in objs] ==
                  [("master", "ok"), (None, "skipped")] and
                  objs[-1] == {"name": y, "result": "skipped",
                               "reason": "in_shell",
                               "detail": "claude was started inside the "
                               "session's shell, not as its command",
                               "session_id": "", "agent": "claude"})
            time.sleep(1)
            check("shell claude: still running, nothing typed, the touch never "
                  "ran", y1 and alive(y1["pid"]) and typed(y) == [] and
                  len(starts(y)) == 1 and not os.path.exists(mark))
            # the command claude, stale, --json: every phase, then the final
            r = run("--restart", z, "--include-agents", "--json", timeout=120)
            print("     | " + r.stdout.rstrip().replace("\n", "\n     | "))
            objs = ndjson(r.stdout) or []
            z2 = up(z, 2, 30.0)
            check("--json, stale claude command: master, pausing, exiting, "
                  "relaunching, resuming, then one final ok with the id",
                  r.returncode == 0 and ndjson(r.stdout) is not None and
                  [(o.get("phase"), o.get("result")) for o in objs] ==
                  [("master", "ok"), ("pausing", None), ("exiting", None),
                   ("relaunching", None), ("resuming", None), (None, "ok")] and
                  objs[0]["detail"].startswith("restarted on dch ") and
                  sorted(objs[0]) == ["detail", "name", "phase", "reason",
                                      "result", "session_id"] and
                  all(sorted(o) == ["name", "phase"] for o in objs[1:5]) and
                  z1 and objs[-1] == {"name": z, "result": "ok", "reason": "",
                                      "detail": "claude %s -> %s, resumed %s" %
                                      (ver, ver2, z1["sid"]),
                                      "session_id": z1["sid"],
                                      "agent": "claude"} and
                  z2 and z2["sid"] == z1["sid"])
            # --all --json over a mix: one master object and one agent result
            # per session, nothing typed
            w = sess("agw", "sh")
            time.sleep(0.3)
            n0 = len(typed(z))
            r = restart_all("--json")
            objs = ndjson(r.stdout)
            fin = agent_finals(objs)
            mo = {o["name"]: o for o in objs or [] if o.get("phase") == "master"}
            check("--all --include-agents --json, all current: pure NDJSON, "
                  "master skipped/current, agents in_shell / current / "
                  "not_claude",
                  objs is not None and r.returncode == 0 and len(objs) == 6 and
                  all(mo.get(n, {}).get("reason") == "current" and
                      mo[n]["result"] == "skipped" for n in (y, z, w)) and
                  fin.get(y, {}).get("reason") == "in_shell" and
                  fin.get(z, {}).get("reason") == "current" and
                  fin[z]["detail"] == "already on claude %s" % ver2 and
                  fin.get(w, {}).get("reason") == "not_claude" and
                  len(typed(z)) == n0 and typed(y) == [])
            r = run("-f", "--restart", "--all", "--json", timeout=120)
            objs = ndjson(r.stdout)
            check("-f --restart --all --json without --include-agents: master "
                  "objects only, each ok",
                  objs is not None and r.returncode == 0 and
                  sorted(o["name"] for o in objs) == sorted([y, z, w]) and
                  all(o["phase"] == "master" and o["result"] == "ok"
                      for o in objs))
            check("shell claude after all that: still the first one, the touch "
                  "never ran", alive(y1["pid"]) and len(starts(y)) == 1 and
                  not os.path.exists(mark))
            for n in (y, z, w):
                run("-k", n)
                names.remove(n)

        else:
            # --- a stalled master is not a gone session ----------------------
            # SIGSTOP this session's master for 3 s (> CTL_IDLE_MS) right after
            # /exit lands, or right after the relaunched claude starts: the
            # step must wait it out, relaunch once and type the resume message.
            def stall(base, ver, phase, hit):
                n = sess(base, "claude")
                s1 = up(n)
                with open(os.path.join(fc, "version")) as f:
                    was = f.read().strip()
                with open(os.path.join(fc, "version"), "w") as f:
                    f.write(ver)
                # only this test's master: the sock path is in our tmp; the pid
                # holds across --restart (exec in place), so look it up first
                m = masters(os.path.join(sockdir, n + ".sock"))
                proc = subprocess.Popen([DCH, "--restart", n, "--include-agents"],
                                        stdout=subprocess.PIPE,
                                        stderr=subprocess.STDOUT, text=True)
                stopped, at = False, 0
                try:
                    end = time.time() + 45.0
                    while len(m) == 1 and time.time() < end and not hit(n):
                        time.sleep(0.005)
                    if len(m) == 1 and hit(n):
                        os.kill(m[0], signal.SIGSTOP)
                        stopped = True
                        at = len(starts(n))
                        time.sleep(3.0)
                finally:
                    if stopped:
                        os.kill(m[0], signal.SIGCONT)
                out = proc.communicate(timeout=120)[0]
                print("     | " + out.rstrip().replace("\n", "\n     | "))
                s2 = up(n, 2)
                ci = cmd(n) or {}
                check("%s: the master was stalled %s" % (base, phase),
                      stopped and at == (1 if phase == "before the relaunch"
                                         else 2))
                check("%s: exits 0, resumed the same session" % base,
                      proc.returncode == 0 and s1 and
                      "%s: claude %s -> %s, resumed %s" % (n, was, ver, s1["sid"])
                      in out)
                check("%s: resume message typed into the relaunched claude"
                      % base, s2 and until(lambda: any(
                          t.startswith(RESUME) for t in typed(n, s2["pid"]))))
                check("%s: running as --resume <id>, relaunched once" % base,
                      ci.get("state") == "running" and s1 and
                      ci.get("argv") == ["claude", "--resume", s1["sid"]] and
                      len(starts(n)) == 2)
                run("-k", n)
                names.remove(n)
            stall("agse", "3.1.0", "before the relaunch",
                  lambda n: "/exit" in typed(n))
            stall("agss", "3.2.0", "after the relaunch",
                  lambda n: len(starts(n)) >= 2)

            # --- pause timeout, alone so nothing else eats its clock ----------
            t = sess("agt", "claude", shell=True)
            up(t)
            with open(os.path.join(fc, "version"), "w") as f:
                f.write("3.5.0")
            r = restart_all(env=dict(os.environ, DCH_AGENT_TIMEOUT_MS="3000"))
            print("     | " + r.stdout.rstrip().replace("\n", "\n     | "))
            check("timeout: reported, resume message typed, no /exit",
                  r.returncode == 1 and
                  "%s: NOT restarted — not ready within 3s (status shell" % t
                  in r.stdout and typed(t)[0].startswith(PAUSE) and
                  typed(t)[-1].startswith(RESUME) and "/exit" not in typed(t))
            run("-k", t)
            names.remove(t)

            # --- #143: Claude Code 2.1.322's /exit and shell status -----------
            # A shell the agent does not see keeps its record on "shell": once
            # that has held DCH_AGENT_SHELL_MS dch goes on, and /exit's
            # "Background work is running" prompt gets 1 (exit and stop tasks).
            # The composer's top rule carries the session name, as 2.1.322's.
            def one(n, ver, **env):
                with open(os.path.join(fc, "version")) as f:
                    one.was = f.read().strip()
                with open(os.path.join(fc, "version"), "w") as f:
                    f.write(ver)
                return run("--restart", n, "--include-agents", timeout=120,
                           env=dict(os.environ, **env))

            def answers(n):
                return [e["text"] for e in events(n) if e["ev"] == "exit_answer"]

            sh = sess("agsh", "claude", shell=True, name="prosper")
            s1 = up(sh)
            # 1 stops the shell: the relaunched claude has none
            stopped = threading.Thread(target=lambda: until(
                lambda: answers(sh) and setctl(sh, name="prosper") is None, 60))
            stopped.start()
            r = one(sh, "3.7.0", DCH_AGENT_SHELL_MS="1500")
            stopped.join()
            print("     | " + r.stdout.rstrip().replace("\n", "\n     | "))
            s2 = up(sh, 2)
            check("shell past DCH_AGENT_SHELL_MS: restarted, the exit prompt "
                  "answered 1 once, what it stopped reported",
                  r.returncode == 0 and s1 and
                  "%s: claude %s -> 3.7.0, resumed %s (at /exit claude "
                  "stopped the background work it still ran: shell \u00b7 sleep "
                  "300)" % (sh, one.was, s1["sid"]) in r.stdout and answers(sh) == ["1"]
                  and len(starts(sh)) == 2)
            def resumed(n, pid, work):
                """The relaunched claude got the resume message naming work."""
                return until(lambda: any(
                    t.startswith(RESUME) and t.endswith(
                        " At exit, Claude Code stopped background work that was "
                        "still running: %s. Re-arm what is still needed." % work)
                    for t in typed(n, pid)))

            check("shell: the relaunched claude's resume message names what "
                  "/exit stopped",
                  s2 and resumed(sh, s2["pid"], "shell \u00b7 sleep 300"))
            run("-k", sh)
            names.remove(sh)

            # an idle record, and work only /exit's prompt shows (a monitor);
            # the second item carries a paste end and a bell: the screen text
            # dch pastes back never ends the paste early
            bw = sess("agbw", "claude", bgwork=["monitor \u00b7 watch PRs",
                                                "agent \x1b[201~\x07build"])
            b1 = up(bw)
            r = one(bw, "3.8.0")
            print("     | " + r.stdout.rstrip().replace("\n", "\n     | "))
            b2 = up(bw, 2)
            check("idle, work only /exit lists: answered 1, restarted",
                  r.returncode == 0 and b1 and
                  "%s: claude %s -> 3.8.0, resumed %s (at /exit claude "
                  "stopped the background work it still ran: monitor \u00b7 "
                  "watch PRs; agent build)" % (bw, one.was, b1["sid"])
                  in r.stdout and answers(bw) == ["1"] and b2)
            check("idle: the resume message names it, one paste, no control byte",
                  b2 and resumed(bw, b2["pid"],
                                 "monitor \u00b7 watch PRs; agent build") and
                  not any(ord(ch) < 0x20 for t in typed(bw, b2["pid"])
                          for ch in t))
            run("-k", bw)
            names.remove(bw)

            # #152: the listed work is cut at dch's 200-byte cap; the cut falls
            # inside a 3-byte "€" and must not split it (4 joined items are 186
            # bytes, the cap leaves 11 for the 5th: 3 whole "€", 2 bytes over)
            u8 = sess("agu8", "claude", bgwork=["€" * 15] * 5)
            u1 = up(u8)
            with open(os.path.join(fc, "version")) as f:
                was = f.read().strip()
            with open(os.path.join(fc, "version"), "w") as f:
                f.write("3.8.5")
            rb = subprocess.run([DCH, "--restart", u8, "--include-agents"],
                                capture_output=True, timeout=120).stdout
            print("     | " + rb.decode("utf-8", "replace").rstrip()
                  .replace("\n", "\n     | "))
            work = "; ".join(["€" * 15] * 4 + ["€" * 3])
            u2 = up(u8, 2)
            check("work cut at the cap ends on a character boundary",
                  u1 and ("%s: claude %s -> 3.8.5, resumed %s (at /exit claude "
                          "stopped the background work it still ran: %s)"
                          % (u8, was, u1["sid"], work)).encode() in rb and
                  u2 and resumed(u8, u2["pid"], work))
            run("-k", u8)
            names.remove(u8)

            # /exit stays in the composer through every Enter: once the step
            # gives up, it is taken back out (a later Enter would end the
            # session with no hold)
            ee = sess("agee", "claude", exit_eaten=True)
            up(ee)
            r = one(ee, "3.9.0", DCH_AGENT_STEP_MS="2000",
                    DCH_AGENT_REENTER_MS="200")
            print("     | " + r.stdout.rstrip().replace("\n", "\n     | "))
            scr = run("--read", ee).stdout
            check("/exit never taken: reported, taken back out of the composer",
                  r.returncode == 1 and
                  "%s: NOT restarted — /exit did not end claude within 2s; hold "
                  "cancelled, claude left running" % ee in r.stdout and
                  "/exit taken back out of the composer" in r.stdout and
                  "\u276f /exit" not in scr and "Try" in scr and
                  len(starts(ee)) == 1)
            run("-k", ee)
            names.remove(ee)

            # --- SIGTERM while waiting: the paused agent is resumed -----------
            i = sess("agi", "claude", shell=True)
            up(i)
            proc = subprocess.Popen([DCH, "--restart", "--all", "--include-agents",
                                     "-f"],
                                    stdout=subprocess.PIPE,
                                    stderr=subprocess.STDOUT, text=True)
            first = ""
            while "pause message sent" not in first:
                first = proc.stdout.readline()
                if not first:
                    break
            until(lambda: typed(i))
            time.sleep(0.5)
            proc.send_signal(15)
            out = first + proc.communicate(timeout=30)[0]
            print("     | " + out.rstrip().replace("\n", "\n     | "))
            ci = cmd(i)
            check("SIGTERM while waiting: resume typed, exit non-zero, session "
                  "still running",
                  proc.returncode not in (0, None) and
                  "%s: NOT restarted — interrupted (signal 15) while waiting for "
                  "it to pause; resume message typed" % i in out and
                  typed(i)[-1].startswith(RESUME) and "/exit" not in typed(i) and
                  ci and ci["state"] == "running" and len(starts(i)) == 1)
            run("-k", i)
            names.remove(i)

            # --- #067: a second Ctrl-C once claude is relaunched (AG_START) ---
            # It already runs as --resume <id>: no "resume by hand" (a second
            # claude on the conversation), just that the message was not typed.
            g = sess("ag2c", "claude", dialog=False)
            sg = up(g)
            with open(os.path.join(fc, "version"), "w") as f:
                f.write("3.6.0")
            proc = subprocess.Popen([DCH, "--restart", g, "--include-agents",
                                     "--json"], stdout=subprocess.PIPE,
                                    stderr=subprocess.DEVNULL, text=True)
            # the relaunched claude comes up behind a prompt: no empty composer,
            # so the step sits in AG_START
            until(lambda: "/exit" in typed(g), 30)
            setctl(g, dialog=True)
            s2 = up(g, 2, 30)
            proc.send_signal(signal.SIGINT)
            time.sleep(0.01)
            proc.send_signal(signal.SIGINT)
            out = proc.communicate(timeout=60)[0]
            print("     | " + out.rstrip().replace("\n", "\n     | "))
            f = agent_finals(ndjson(out)).get(g, {})
            check("second Ctrl-C after the relaunch: interrupted with the id, "
                  "says it runs, no 'resume by hand'",
                  proc.returncode == 1 and sg and s2 and
                  f.get("result") == "interrupted" and
                  f.get("session_id") == sg["sid"] and
                  "claude --resume %s is started in the session" % sg["sid"]
                  in f.get("detail", "") and
                  "resume by hand" not in f.get("detail", "") and
                  len(starts(g)) == 2 and (cmd(g) or {}).get("state") ==
                  "running")
            setctl(g)
            run("-k", g)
            names.remove(g)

            # --- SIGTERM with nobody reading stdout: no SIGPIPE death --------
            i1 = sess("agu", "claude", shell=True)
            i2 = sess("agv", "claude", shell=True)
            up(i1)
            up(i2)
            proc = subprocess.Popen([DCH, "--restart", "--all", "--include-agents",
                                     "-f"],
                                    stdout=subprocess.PIPE,
                                    stderr=subprocess.DEVNULL, text=True)
            seen = 0
            while seen < 2:
                line = proc.stdout.readline()
                if not line:
                    break
                seen += "pause message sent" in line
            until(lambda: typed(i1) and typed(i2))
            time.sleep(0.5)
            proc.stdout.close()         # the reader goes away (`| head`)
            proc.send_signal(15)
            proc.wait(timeout=30)
            check("SIGTERM with stdout closed: both waiting agents resumed",
                  proc.returncode != 0 and
                  until(lambda: all(typed(n)[-1].startswith(RESUME)
                                    for n in (i1, i2)), 5.0) and
                  all("/exit" not in typed(n) for n in (i1, i2)))
            for n in (i1, i2):
                run("-k", n)
                names.remove(n)

            # --- a skipped Codex must not taint the next session (#672) ------
            # --all walks the socket dir in readdir order, so the roles go to
            # names in the order this filesystem lists them: a Codex skipped
            # no_thread (no shell snapshot), then a shell and a Claude, and a
            # shell, a Codex, a Claude
            if not lite:
                cxb = subprocess.run(
                    ["cc", "-o", os.path.join(bindir, "codex"),
                     os.path.join(HERE, "fake_codex.c")], capture_output=True)
                scr = os.path.join(tmp, "ord")
                os.mkdir(scr)
                cand = ["lk%s%d" % (TAG, i) for i in range(8)]
                for c in cand:
                    open(os.path.join(scr, c + ".sock"), "w").close()
                order = [e.name[:-5] for e in os.scandir(scr)]
                for c in cand:
                    os.remove(os.path.join(scr, c + ".sock"))
                os.rmdir(scr)
                for label, roles in (("codex, shell, claude", "xsc"),
                                     ("shell, codex, claude", "sxc")):
                    nm = dict(zip(roles, order[:3]))
                    order = order[3:] + order[:3]
                    d = os.path.join(tmp, "cxdir")
                    os.makedirs(d, exist_ok=True)
                    os.environ["FAKE_CODEX_DIR"] = d
                    for r in roles:
                        names.append(nm[r])
                        argv = {"x": ["codex", "--no-daemon"], "s": ["sh"],
                                "c": ["claude"]}[r]
                        subprocess.run([DCH, "--spawn", nm[r], "--size",
                                        "100x30"] + argv,
                                       capture_output=True, check=True)
                        if r == "c":
                            up(nm[r])
                    del os.environ["FAKE_CODEX_DIR"]
                    time.sleep(0.5)
                    seen = [e.name[:-5] for e in os.scandir(sockdir)
                            if e.name.endswith(".sock") and
                            e.name[:-5] in nm.values()]
                    r = restart_all("-f", "--json")
                    fin = agent_finals(ndjson(r.stdout))
                    xs, ss, cs = (fin.get(nm[k], {}) for k in "xsc")
                    check("--all -f --json, %s (listed %s): the Codex skipped "
                          "no_thread/codex, the shell not_claude/null, the "
                          "Claude ok/claude and restarted" %
                          (label, ",".join(roles[[nm[k] for k in roles]
                           .index(n)] for n in seen)),
                          cxb.returncode == 0 and
                          (xs.get("result"), xs.get("reason"),
                           xs.get("agent")) ==
                          ("skipped", "no_thread", "codex") and
                          (ss.get("result"), ss.get("reason"),
                           ss.get("agent", 1)) ==
                          ("skipped", "not_claude", None) and
                          (cs.get("result"), cs.get("agent")) ==
                          ("ok", "claude") and len(starts(nm["c"])) == 2)
                    for r in roles:
                        run("-k", nm[r])
                        names.remove(nm[r])

            # --- self-restart: the orchestrator runs under the agent ---------
            s = sess("ags", "claude")
            up(s)
            with open(os.path.join(fc, "version"), "w") as f:
                f.write("4.0.0")
            run("--send", s, "!run '%s' --restart --all --include-agents" % DCH)
            run("--keys", s, "enter")
            so = os.path.join(fc, s + ".run.out")
            check("run under the agent: its own session skipped",
                  until(lambda: os.path.exists(so) and
                        "run from outside dch to restart this one" in
                        open(so).read(), 15.0))
            # --send types raw keys: the "!" opens bash mode, as in Claude
            # Code (#629), and the line runs there, not as a message
            check("run under the agent: nothing typed into it",
                  typed(s) == [] and
                  [e["text"] for e in events(s) if e["ev"] == "bash"] ==
                  ["run '%s' --restart --all --include-agents" % DCH])
    except Exception:
        traceback.print_exc()
        fails += 1
    return finish(fails, tmp, names, pids)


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
        print("FAIL: %d agent restart check(s) failed" % fails)
        return 1
    print("PASS: agent-aware restart")
    return 0
