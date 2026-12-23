"""Session history and `dch --revive` (#042).

Every master keeps $XDG_STATE_HOME/dch/sessions/<socket dir slug>/<name>.json:
cwd, argv, how the session ended, and the Claude Code agent inside it. `--history` lists the
ended ones; `--revive <name> [--as <new>]` / `--revive --all` start them again
in their cwd with their argv, claude resumed with --resume <id> (as the
command, or typed into the shell it was started from) and told to carry on.

Covers: the record (modes, fields, refresh, alias), its end (exit N, signal
N, killed by -k, vanished after a SIGKILLed master), --history and --json
filtering, revive in the right cwd with the same argv, --resume
substitution, a shell-launched agent typed back in (with a cd), name
collisions (named: refused; --all: next free -N), a missing cwd (others
carry on), the caller's Claude env stripped, the message typed only once the
composer is up and re-Entered when an Enter does not take, the lite path,
pruning, two runtime dirs sharing one state dir (records apart, same names
not clobbered, --history/--all blind to the other dir), a path-like
--as or --spawn name refused before anything starts (#203), and what --all
takes (abnormal, seen in the last 3 days, ran 5+ minutes; the rest by
name), DCH_NO_HISTORY (no record, nothing under the state dir), records
the loader must refuse (0664, a symlink, a g+w records dir), a typed launch
word starting with '=' quoted for zsh, stale *.tmp pruned, and --json
(NDJSON phases and one final per record with "as"). Drives tests/fake_claude.py as `claude` with HOME, the runtime
dir and the state dir all temporary.

Run:  python3 tests/revive_test.py        (uses ./dch)
"""
import isolate  # noqa: F401  first (#930)
import json, os, shutil, signal, socket, stat, subprocess, sys, tempfile
import threading, time, traceback

HERE = os.path.dirname(os.path.abspath(__file__))
DCH = os.path.abspath(os.environ.get("DCH", os.path.join(HERE, "..", "dch")))
RESUME = "resume all work. This session ended"
CALLER_ENV = {"CLAUDECODE": "1", "CLAUDE_CODE_SESSION_ID": "caller-sid",
              "CLAUDE_PID": "1", "CLAUDE_CODE_MESSAGING_TOKEN": "x",
              # E1 (#067): the caller's IDE link, hook files, and what
              # Claude Code sets for its own tool commands
              "CLAUDE_CODE_SSE_PORT": "1", "CLAUDE_ENV_FILE": "/nonexistent",
              "CLAUDE_PROJECT_DIR": "/nonexistent", "GIT_EDITOR": "true",
              "AI_AGENT": "claude-code_test", "COREPACK_ENABLE_AUTO_PIN": "0",
              "NoDefaultCurrentDirectoryInExePath": "1"}


def run(*args, timeout=90, env=None):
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


def main(part):
    if not os.access(DCH, os.X_OK):
        print("FAIL: dch not executable at", DCH)
        return 1
    tmp = os.path.realpath(tempfile.mkdtemp(prefix="dchrv", dir=os.environ.get("DCH_TEST_TMP", "/tmp")))
    home, fc, bindir = (os.path.join(tmp, d) for d in ("home", "fc", "bin"))
    proj, state = os.path.join(tmp, "proj"), os.path.join(tmp, "state")
    for d in (home, fc, bindir, proj, os.path.join(proj, "sub")):
        os.makedirs(d)
    shutil.copy(os.path.join(HERE, "fake_claude.py"),
                os.path.join(bindir, "claude"))
    with open(os.path.join(bindir, "fakewrap"), "w") as f:
        f.write('#!/bin/sh\n[ "$1" = wrap ] && shift\n"$@"\nexit $?\n')
    for b in ("claude", "fakewrap"):
        p = os.path.join(bindir, b)
        os.chmod(p, os.stat(p).st_mode | stat.S_IXUSR)
    with open(os.path.join(fc, "version"), "w") as f:
        f.write("1.0.0")
    for k in list(os.environ):
        if k.startswith("CLAUDE") or k in ("DCH_SESSION", "DCH_SOCKET_DIR",
                                           "DCH_NO_DETECT", "DCH_REVIVE_MSG",
                                           "DCH_NO_HISTORY"):
            del os.environ[k]
    os.environ.update(CALLER_ENV)
    os.environ.update(HOME=home, XDG_RUNTIME_DIR=tmp, XDG_STATE_HOME=state,
                      FAKE_CLAUDE_DIR=fc, DCH_RECORD_MS="300",
                      PATH=bindir + os.pathsep + os.environ["PATH"],
                      DCH_AGENT_STEP_MS="20000", DCH_AGENT_REENTER_MS="700",
                      # the login shell's env is tested on its own below
                      DCH_LOGIN_ENV="0")
    # a bare argv[0] is recorded as the path the child exec'd
    sh_, sleep_ = shutil.which("sh"), shutil.which("sleep")
    sockdir = os.path.join(tmp, "dch-%d" % os.getuid())
    # records are per socket dir: sessions/<socket dir, '/' as '-'>
    recroot = os.path.join(state, "dch", "sessions")
    recdir = os.path.join(recroot, sockdir.replace("/", "-"))
    rt2 = os.path.join(tmp, "rt2")     # a second runtime dir, same state dir
    sockdir2 = os.path.join(rt2, "dch-%d" % os.getuid())
    recdir2 = os.path.join(recroot, sockdir2.replace("/", "-"))
    os.makedirs(rt2)
    os.chdir(proj)
    names, fails = [], [0]
    held = []

    def check(msg, cond):
        print("  %s %s" % ("ok  " if cond else "FAIL", msg))
        if not cond:
            fails[0] += 1

    def env2():
        return dict(os.environ, XDG_RUNTIME_DIR=rt2)

    def spawn(n, *cmd, cwd=proj, env=None):
        names.append((n, env) if env else n)
        subprocess.run([DCH, "--spawn", n, "--size", "100x30"] + list(cmd),
                       capture_output=True, check=True, cwd=cwd, env=env)
        return n

    def rec(n, d=None):
        try:
            with open(os.path.join(d or recdir, n + ".json")) as f:
                return json.loads(f.read())
        except (OSError, ValueError):
            return None

    def rewrite(n, d=None, **fields):
        """Edit a record as stored (same compact form, 0600): how a test
        makes a session look older or longer-lived than it was."""
        r = rec(n, d)
        r.update(fields)
        p = os.path.join(d or recdir, n + ".json")
        fd = os.open(p + ".t", os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
        with os.fdopen(fd, "w") as f:
            f.write(json.dumps(r, separators=(",", ":")) + "\n")
        os.rename(p + ".t", p)

    def ran(n, secs, d=None):
        """Backdate `started`, as if the session had run `secs`."""
        r = rec(n, d)
        rewrite(n, d, started=(r["ended"] or r["updated"]) - secs)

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

    def ev(n, kind, pid):
        return [e for e in events(n) if e["ev"] == kind and e["pid"] == pid]

    def child(n):
        r = run("--cmd", n)
        return json.loads(r.stdout)["pid"] if r.returncode == 0 else 0

    def master(n):
        sock = os.path.join(sockdir, n + ".sock")
        out = subprocess.run(["ps", "-eo", "pid,command"],
                             capture_output=True, text=True, errors="replace").stdout
        for l in out.splitlines():
            if "--master-of" in l and l.rstrip().split(" -- ")[0].endswith(
                    " " + sock):
                return int(l.split()[0])
        return 0

    def vanish(n):
        """SIGKILL the session's master: no end gets written."""
        m = master(n)
        if m:
            os.kill(m, signal.SIGKILL)
        until(lambda: not master(n))

    def gone(n):
        return until(lambda: (rec(n) or {}).get("ended", 0) > 0)

    def plant(n, mode=0o600, **fields):
        """A record of a dead session --all would take (exit 3, ran 10
        minutes, ended a minute ago), written as the master would."""
        now = int(time.time())
        r = dict(name=n, sock_dir=sockdir, alias="", cwd=proj,
                 argv=["sleep", "60"], started=now - 660, updated=now - 60,
                 ended=now - 60, end="exit 3", agent=None)
        r.update(fields)
        p = os.path.join(tmp, n + ".plant")
        with open(p, "w") as f:
            f.write(json.dumps(r, separators=(",", ":")) + "\n")
        os.chmod(p, mode)
        return p

    def history(env=None):
        r = run("--history", "--json", env=env)
        try:
            return {e["name"]: e for e in json.loads(r.stdout)}
        except ValueError:
            return None

    def ended_by_flag(n, code, env=None):
        flag = os.path.join(tmp, n + ".%d.go" % code)
        spawn(n, "sh", "-c", "while [ ! -e '%s' ]; do sleep 0.05; done; "
              "exit %d" % (flag, code), env=env)
        return flag

    try:
        if part == "a":
            # --- usage --------------------------------------------------------
            check("--revive with no name: usage error",
                  run("--revive").returncode == 1)
            check("--as without --revive: usage error",
                  run("--as", "x", "-ls").returncode == 1)
            check("--revive --all --as: usage error",
                  run("--revive", "--all", "--as", "x").returncode == 1)
            check("--history with nothing ended: empty",
                  run("--history").stdout == "" and history() == {})

            # --- DCH_NO_HISTORY in the master's env: nothing kept ------------
            spawn("rnoh", "sleep", "60",
                  env=dict(os.environ, DCH_NO_HISTORY="1"))
            until(lambda: child("rnoh"))
            time.sleep(1.0)         # past a few DCH_RECORD_MS refreshes
            sdch = os.path.join(state, "dch")
            check("DCH_NO_HISTORY=1: no record, no records dir while it runs",
                  not os.path.exists(sdch))
            run("-k", "rnoh")
            until(lambda: not master("rnoh"))
            check("DCH_NO_HISTORY=1: still nothing after it ends",
                  not os.path.exists(sdch))

        probe = spawn("probe", "sh")
        if part == "a":
            check("a later spawn without DCH_NO_HISTORY writes its record",
                  until(lambda: rec(probe)))
        else:
            until(lambda: rec(probe))
        lite = run("--read", probe).returncode == 3
        run("-k", probe)

        if part == "a":
            # --- the record ---------------------------------------------------
            sh = spawn("rsh", "sh", "-c", "pwd > '%s/rsh.pwd'; exec sleep 60" %
                       tmp)
            r0 = until(lambda: rec(sh))
            check("record written at start, 0600 in a 0700 dir",
                  r0 and stat.S_IMODE(os.stat(recdir).st_mode) == 0o700 and
                  stat.S_IMODE(os.stat(os.path.join(recdir, sh + ".json"))
                               .st_mode) == 0o600)
            check("record fields: name, cwd, argv, live end, no agent",
                  r0 and r0["name"] == sh and r0["cwd"] == proj and
                  r0["argv"][:2] == [sh_, "-c"] and r0["end"] == "" and
                  r0["ended"] == 0 and r0["agent"] is None and
                  r0["started"] > 0)
            run("-m", sh, "My Alias")
            check("record refreshed: updated moves, alias picked up",
                  until(lambda: (rec(sh) or {}).get("alias") == "My Alias" and
                        rec(sh)["updated"] >= r0["updated"]))
            check("record never stores the environment",
                  "caller-sid" not in open(os.path.join(recdir, sh + ".json"))
                  .read())

            flag3 = ended_by_flag("rex", 3)
            flag0 = ended_by_flag("rok", 0)
            until(lambda: rec("rex") and rec("rok"))
            open(flag3, "w").close()
            open(flag0, "w").close()
            check("child exit 3 -> end \"exit 3\"",
                  gone("rex") and rec("rex")["end"] == "exit 3")
            check("child exit 0 -> end \"exit 0\"",
                  gone("rok") and rec("rok")["end"] == "exit 0")
            os.unlink(flag3)        # a revived rex keeps running

            spawn("rsig", "sh", "-c", "pwd > '%s/rsig.pwd'; exec sleep 60" % tmp)
            until(lambda: rec("rsig") and child("rsig"))
            os.kill(child("rsig"), signal.SIGKILL)
            check("child killed by SIGKILL -> end \"signal 9\"",
                  gone("rsig") and rec("rsig")["end"] == "signal 9")

            spawn("rkill", "sleep", "60")
            until(lambda: rec("rkill"))
            run("-k", "rkill")
            check("dch -k -> end \"killed\"",
                  gone("rkill") and rec("rkill")["end"] == "killed")

            time.sleep(1.1)         # a later second, for the order check
            spawn("rvan", "sleep", "60")
            until(lambda: rec("rvan"))
            vanish("rvan")
            r = rec("rvan")
            check("SIGKILLed master leaves end \"\" (no exit write)",
                  r and r["end"] == "" and r["ended"] == 0)

            h = history()
            check("--history --json: ended sessions only, the live one left out",
                  h is not None and sh not in h and
                  {"rex", "rok", "rsig", "rkill", "rvan"} <= set(h))
            check("--history --json: a SIGKILLed master reads \"vanished\"",
                  h and h["rvan"]["end"] == "vanished")
            out = run("--history").stdout.splitlines()
            check("--history: newest first, one line each with end and cwd",
                  out and out[0].startswith("rvan  ") and " vanished  " in out[0]
                  and "  %s  $ %s 60" % (proj, sleep_) in out[0] and
                  any(l.startswith("rkill  ") and " killed " in l for l in out))

            # --- two runtime dirs, one state dir: records stay apart --------
            f1 = ended_by_flag("twin", 4)
            f2 = ended_by_flag("twin", 5, env=env2())
            until(lambda: rec("twin") and rec("twin", recdir2))
            open(f1, "w").close()
            open(f2, "w").close()
            until(lambda: (rec("twin") or {}).get("ended") and
                  (rec("twin", recdir2) or {}).get("ended"))
            os.unlink(f1)           # a revived twin keeps running
            os.unlink(f2)
            t1, t2 = rec("twin"), rec("twin", recdir2)
            check("same name in two socket dirs: two records, neither clobbered",
                  t1 and t2 and t1["end"] == "exit 4" and t2["end"] == "exit 5"
                  and t1["sock_dir"] == sockdir and t2["sock_dir"] == sockdir2)
            h2 = history(env2())
            check("--history sees only its own socket dir's records",
                  h2 is not None and set(h2) == {"twin"} and
                  h2["twin"]["end"] == "exit 5" and
                  history()["twin"]["end"] == "exit 4")
            shutil.copy(os.path.join(recdir, "rex.json"),
                        os.path.join(recdir2, "rex.json"))
            check("a record whose sock_dir is another dir's is ignored",
                  set(history(env2()) or {}) == {"twin"})
            r = run("--revive", "--all", env=env2())
            check("--all with only a short-lived session: nothing to revive, "
                  "pointing at --history and revive by name",
                  r.returncode == 0 and r.stdout.startswith("nothing to revive")
                  and "dch --history" in r.stdout and "by name" in r.stdout)

            # --- named revive: same cwd, same argv ----------------------------
            os.chdir("/")
            pwdf = os.path.join(tmp, "rsig.pwd")
            os.unlink(pwdf)
            r = run("--revive", "rsig")
            check("--revive <name>: one line, exit 0",
                  r.returncode == 0 and
                  r.stdout == "rsig: revived as rsig in %s\n" % proj)
            check("revived in its cwd (not the caller's) with its argv",
                  until(lambda: os.path.exists(pwdf)) and
                  open(pwdf).read().strip() == proj and
                  json.loads(run("--cmd", "rsig").stdout)["argv"] ==
                  rec("rsig")["argv"])
            r = run("--revive", "rsig")
            check("named revive of a live name: refused with a clear message",
                  r.returncode == 1 and "is live" in r.stderr)
            r = run("--revive", "rsig", "--as", "rsig2")
            check("...--as does not clone the live session (#059): nothing "
                  "ended to revive", r.returncode == 1 and "is live" in r.stderr
                  and rec("rsig2") is None)
            r = run("--revive", "rkill", "--as", "rkill2")
            names.append("rkill2")
            check("--revive <name> --as <new>: started under the new name, "
                  "the old record retired",
                  r.returncode == 0 and "rkill: revived as rkill2" in r.stdout
                  and until(lambda: rec("rkill2")) and rec("rkill") is None)
            check("--revive <unknown>: exit 1",
                  run("--revive", "nosuch").returncode == 1)

            # --- the agent, as the session's command --------------------------
            cl = spawn("rcl", "fakewrap", "wrap", "claude", "--chrome")
            s1 = until(lambda: starts(cl) and starts(cl)[0])
            check("caller's Claude env does not reach a plain --spawn (#111)",
                  s1 and "CLAUDECODE" not in s1["env"])
            a = until(lambda: ((rec(cl) or {}).get("agent") or {})
                      .get("session_id") == s1["sid"] and rec(cl)["agent"])
            check("record picks up the agent: kind, id, cwd, launch",
                  a and a["kind"] == "claude" and a["cwd"] == proj and
                  os.path.basename(a["launch"][0]) == "claude" and
                  a["launch"][1:] == ["--chrome"])
            vanish(cl)

            # --- the agent, typed into a shell --------------------------------
            shc = spawn("rshc", "sh")
            time.sleep(0.3)
            run("--run", shc, "cd sub && fakewrap wrap claude --chrome")
            s2 = until(lambda: starts(shc) and starts(shc)[0])
            a = until(lambda: s2 and ((rec(shc) or {}).get("agent") or {})
                      .get("session_id") == s2["sid"] and rec(shc)["agent"])
            check("shell session: launch is the typed command, script as typed",
                  a and a["launch"] == [os.path.join(bindir, "fakewrap"), "wrap",
                                        "claude", "--chrome"] and
                  a["cwd"] == os.path.join(proj, "sub"))
            vanish(shc)

            # --- collisions and a missing cwd ---------------------------------
            col = spawn("rcol", "sleep", "60")
            until(lambda: rec(col) and child(col))
            os.kill(child(col), signal.SIGKILL)
            gone(col)
            lsock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            lsock.bind(os.path.join(sockdir, "rcol.sock"))
            lsock.listen(8)
            held.append(lsock)
            # a live master accepts: on Linux an unaccepted backlog of 8 makes
            # the 9th connect of any later verb block for ever (macOS refuses
            # it); held, never read or answered, like a wedged one
            def hold():
                try:
                    while True:
                        held.append(lsock.accept()[0])
                except OSError:	# closed by finish()
                    pass
            threading.Thread(target=hold, daemon=True).start()
            r = run("--revive", "rcol")
            check("ended record, name taken by a live session: named refused",
                  r.returncode == 1 and "is live" in r.stderr)
            gdir = os.path.join(tmp, "gone")
            os.mkdir(gdir)
            spawn("rgone", "sleep", "60", cwd=gdir)
            until(lambda: rec("rgone") and child("rgone"))
            os.kill(child("rgone"), signal.SIGKILL)
            gone("rgone")
            os.rmdir(gdir)

            # --- --revive --all: what it takes --------------------------------
            # Sessions here live seconds; --all wants 5 minutes, so the ones it
            # should take are made to look it. rshort (seconds) and rold (four
            # days ago) are left out of --all but revive by name.
            spawn("rshort", "sleep", "60")
            spawn("rold", "sleep", "60")
            until(lambda: rec("rshort") and child("rshort") and rec("rold") and
                  child("rold"))
            os.kill(child("rshort"), signal.SIGKILL)
            os.kill(child("rold"), signal.SIGKILL)
            gone("rshort")
            gone("rold")
            for n in ("rex", "rok", "rvan", "rcol", "rgone", cl, shc,
                      "twin"):
                ran(n, 600)
            ago = int(time.time()) - 4 * 86400
            rewrite("rold", started=ago - 3600, updated=ago, ended=ago)
            ran("twin", 600, recdir2)
            r = run("--revive", "--all", env=env2())
            names.append(("twin", env2()))
            check("--all in another socket dir revives only that dir's records",
                  r.returncode == 0 and
                  r.stdout == "twin: revived as twin in %s\n" % proj and
                  json.loads(run("--cmd", "twin", env=env2()).stdout)
                  ["argv"][:2] == [sh_, "-c"])
            names.append("twin")
            if not lite:
                setctl(cl, dialog=True, eat_enters=2)
                setctl(shc)

                def undialog():
                    time.sleep(3.0)
                    setctl(cl, eat_enters=2)
                threading.Thread(target=undialog, daemon=True).start()
            r = run("--revive", "--all", timeout=120)
            names.extend(["rex", "rvan", "rcol-2", cl, shc])
            print("     | " + r.stdout.rstrip().replace("\n", "\n     | "))
            lines = r.stdout.splitlines()
            check("--all: exit 1 (one failed), the rest carried on",
                  r.returncode == 1)
            check("--all: skips a short-lived and a 4-day-old abnormal end",
                  not any(l.startswith(("rshort:", "rold:")) for l in lines))
            r2 = run("--revive", "rshort")
            r3 = run("--revive", "rold")
            check("...both still revive by name",
                  r2.returncode == 0 and r3.returncode == 0 and
                  child("rshort") and child("rold"))
            check("--all: skips exit 0 and -k, takes exit N, signal, vanished",
                  not any(l.startswith(("rok:", "rkill:")) for l in lines) and
                  "rex: revived as rex in %s" % proj in lines and
                  "rvan: revived as rvan in %s" % proj in lines)
            check("--all: a missing cwd fails alone, with the reason",
                  any(l.startswith("rgone: NOT revived") and gdir in l
                      for l in lines))
            check("--all: a taken name goes to the next free -N, printed",
                  "rcol: revived as rcol-2 in %s" % proj in lines and
                  json.loads(run("--cmd", "rcol-2").stdout)["argv"] ==
                  [sleep_, "60"])

            c2 = until(lambda: len(starts(cl)) > 1 and starts(cl)[1], 20)
            check("command agent: relaunched with --resume <id> after the token",
                  json.loads(run("--cmd", cl).stdout)["argv"] ==
                  [os.path.join(bindir, "fakewrap"), "wrap", "claude",
                   "--resume", s1["sid"],
                   "--chrome"] and c2 and c2["sid"] == s1["sid"] and
                  c2["cwd"] == proj)
            check("the caller's Claude identity and harness env (E1) are "
                  "stripped from the revived env",
                  c2 and not any(k in c2["env"] for k in CALLER_ENV))
            t2 = until(lambda: len(starts(shc)) > 1 and starts(shc)[1], 20)
            check("shell agent: shell revived, launch + --resume typed, with cd",
                  t2 and t2["argv"] == ["--resume", s2["sid"], "--chrome"] and
                  t2["cwd"] == os.path.join(proj, "sub") and
                  json.loads(run("--cmd", shc).stdout)["argv"] == [sh_])
            check("...and the claude typed into it has none of the caller's "
                  "env either", t2 and not any(k in t2["env"] for k in CALLER_ENV))
            if lite:
                check("lite: agents resumed, the message skipped and said so",
                      all(any(l.startswith(n + ": revived as") and
                              "resumed " in l and "dch-lite" in l
                              for l in lines) for n in (cl, shc)) and
                      not ev(cl, "line", c2["pid"]))
            else:
                check("--all: one line per agent, message sent",
                      "%s: revived as %s in %s, claude resumed %s; resume "
                      "message sent" % (cl, cl, proj, s1["sid"]) in lines and
                      any(l.startswith(shc + ": revived as") and
                          l.endswith("resume message sent") for l in lines))
                tl = ev(cl, "turn", c2["pid"])
                check("message typed only once the dialog was gone (no Enter on "
                      "it), re-Entered past two Enters that did not take",
                      not ev(cl, "enter_dialog", c2["pid"]) and
                      len(ev(cl, "enter_eaten", c2["pid"])) == 2 and
                      len(tl) == 1 and tl[0]["text"].startswith(RESUME) and
                      "(vanished, last seen" in tl[0]["text"])
                check("shell agent got the message",
                      any(e["text"].startswith(RESUME)
                          for e in ev(shc, "turn", t2["pid"])))

                # --- the Enter never takes: bounded, reported -------------------
                nx = spawn("rnx", "claude")
                s3 = until(lambda: starts(nx) and starts(nx)[0])
                until(lambda: ((rec(nx) or {}).get("agent") or {})
                      .get("session_id") == s3["sid"])
                vanish(nx)
                setctl(nx, eat_enters=99)
                t0 = time.time()
                r = run("--revive", nx, timeout=120)
                s4 = until(lambda: len(starts(nx)) > 1 and starts(nx)[1])
                check("Enter that never takes: 1 + 5 presses, then reported",
                      r.returncode == 1 and
                      "it stayed in the composer through every Enter" in r.stdout
                      and s4 and len(ev(nx, "enter_eaten", s4["pid"])) == 6 and
                      not ev(nx, "turn", s4["pid"]) and time.time() - t0 < 30)

            # --- #056: a paste that shows late is still sent; the revived
            # record has the agent from its first write, at the default
            # DCH_RECORD_MS (its first refresh a minute away) ------------------
            ln = spawn("rlate", "claude")
            s5 = until(lambda: starts(ln) and starts(ln)[0])
            until(lambda: ((rec(ln) or {}).get("agent") or {})
                  .get("session_id") == s5["sid"])
            vanish(ln)
            setctl(ln, lag_ms=4000)     # past the old 3 s land window
            slow = {k: v for k, v in os.environ.items() if k != "DCH_RECORD_MS"}
            r = run("--revive", ln, env=slow, timeout=120)
            a = (rec(ln) or {}).get("agent") or {}
            check("revived record carries the resumed agent at once: kind, id, "
                  "cwd, launch",
                  a.get("kind") == "claude" and a.get("session_id") == s5["sid"]
                  and a.get("cwd") == proj and
                  os.path.basename((a.get("launch") or [""])[0]) == "claude")
            s6 = until(lambda: len(starts(ln)) > 1 and starts(ln)[1])
            check("...handed to the master only, not to the session's child",
                  s6 and not any(k.startswith("DCH_REVIVE") for k in s6["env"]))
            if not lite:
                check("a paste that shows 4 s late is still sent",
                      r.returncode == 0 and "resume message sent" in r.stdout and
                      any(e["text"].startswith(RESUME)
                          for e in ev(ln, "turn", s6["pid"])))
            if not lite:
                # --- #364: dch starts the revived Claude with
                # MCP_CONNECTION_NONBLOCKING=0, so it reports idle (and takes the
                # resume message) only once its MCP servers have connected -----
                mc = spawn("rmcp", "claude")
                s7 = until(lambda: starts(mc) and starts(mc)[0])
                until(lambda: ((rec(mc) or {}).get("agent") or {})
                      .get("session_id") == s7["sid"])
                vanish(mc)
                setctl(mc, mcp_ms=3000)
                r = run("--revive", mc, timeout=120)
                s8 = until(lambda: len(starts(mc)) > 1 and starts(mc)[1])
                tm = s8 and until(lambda: ev(mc, "turn", s8["pid"]))
                check("#364: a plain start has no MCP_CONNECTION_NONBLOCKING",
                      s7["nonblocking"] is None)
                check("#364: the revived Claude has MCP_CONNECTION_NONBLOCKING=0",
                      s8 and s8["nonblocking"] == "0")
                # #381: the master (and any later child) must not keep it
                mo = os.path.join(tmp, "mcp381.out")
                if s8:
                    run("--respawn", mc, "--", "sh", "-c",
                        "echo MCP=${MCP_CONNECTION_NONBLOCKING-unset} > %s; "
                        "sleep 30" % mo)
                    os.kill(s8["pid"], signal.SIGKILL)
                check("#381: a program respawned after a revive has no "
                      "MCP_CONNECTION_NONBLOCKING",
                      until(lambda: os.path.exists(mo) and
                            open(mo).read().strip(), 15) == "MCP=unset")
                check("#364: the resume message is taken after the MCP servers "
                      "connect",
                      r.returncode == 0 and tm and
                      tm[0]["text"].startswith(RESUME) and tm[0]["mcp"] is True)
                mk = spawn("rmcp1", "claude")
                s9 = until(lambda: starts(mk) and starts(mk)[0])
                until(lambda: ((rec(mk) or {}).get("agent") or {})
                      .get("session_id") == s9["sid"])
                vanish(mk)
                r = run("--revive", mk, timeout=120,
                        env=dict(os.environ, MCP_CONNECTION_NONBLOCKING="1"))
                s10 = until(lambda: len(starts(mk)) > 1 and starts(mk)[1])
                check("#364: a MCP_CONNECTION_NONBLOCKING the user set is kept",
                      s10 and s10["nonblocking"] == "1")
            run("-k", ln)
            until(lambda: not master(ln))
            spawn(ln, "sleep", "60", env=slow)
            check("a new session under that name starts with no agent",
                  until(lambda: (rec(ln) or {}).get("end") == "" and
                        rec(ln)["argv"][0] == sleep_) and
                  rec(ln)["agent"] is None)

            check("a revived session writes its own record again",
                  until(lambda: ((rec(cl) or {}).get("argv") or [])[3:5] ==
                        ["--resume", s1["sid"]]))

            # --- prune ----------------------------------------------------------
            lone = os.path.join(recroot, "-some-old-dir")
            os.mkdir(lone, 0o700)
            olds = [os.path.join(d, "ancient.json") for d in (recdir, lone)]
            t = time.time() - 31 * 86400
            for old in olds:
                with open(old, "w") as f:
                    f.write(json.dumps({"name": "ancient"}))
                os.utime(old, (t, t))
            # a master killed between write and rename leaves <rec>.<pid>.tmp
            tmps = [os.path.join(recdir, "x.json.%d.tmp" % i) for i in (1, 2)]
            for p, age in zip(tmps, (2 * 86400, 3600)):
                open(p, "w").close()
                os.utime(p, (time.time() - age, time.time() - age))
            spawn("rprune", "sleep", "60")
            check("a cold start prunes records older than 30 days, in every "
                  "socket dir's subdir, and drops the subdirs left empty",
                  until(lambda: not any(map(os.path.exists, olds))) and
                  until(lambda: not os.path.exists(lone)) and
                  rec("rok") is not None and rec("twin", recdir2) is not None)
            check("...and *.tmp older than a day, a fresh one kept",
                  until(lambda: not os.path.exists(tmps[0])) and
                  os.path.exists(tmps[1]))
        else:
            # --- #203: a path-like name for a new session, refused up front --
            # (base: --as ../x revived into $tmp/x.sock and a record outside
            # the store, consuming the record; --spawn ../x the same socket)
            pr = os.path.join(recdir, "rpath.json")
            os.rename(plant("rpath", argv=["sleep", "2"]), pr)
            for bad in ("../rpx", "rpa/b", os.path.join(tmp, "rpabs"), "rp\x01c"):
                for js in ([], ["--json"]):
                    r = run("--revive", "rpath", "--as", bad, *js)
                    check("--revive --as %r %s: exit 2, bad session name, no "
                          "output" % (bad, " ".join(js)),
                          r.returncode == 2 and r.stdout == "" and
                          "bad session name" in r.stderr)
                r = run("--spawn", bad, "--", "sh", "-c", "sleep 2")
                check("--spawn %r: exit 2, bad session name" % bad,
                      r.returncode == 2 and "bad session name" in r.stderr)
            check("...no socket outside the socket dir, the record untouched",
                  not [f for f in os.listdir(tmp) if f.startswith("rp")] and
                  not os.path.exists(recdir + "-..") and os.path.exists(pr))
            if os.path.exists(pr):	# base: the revive consumed it
                os.unlink(pr)
            # a record whose own name holds a '/' is not loaded (base: --revive
            # rpq revived it as ../rpq, its socket beside the socket dir)
            os.rename(plant("rpq", name="../rpq", argv=["sleep", "2"]),
                      os.path.join(recdir, "rpq.json"))
            r = run("--revive", "rpq")
            check("a record named ../rpq: not in --history, not revived, no "
                  "socket outside", r.returncode == 1 and
                  "../rpq" not in (history() or {}) and
                  not os.path.exists(os.path.join(tmp, "rpq.sock")))
            if os.path.exists(os.path.join(recdir, "rpq.json")):
                os.unlink(os.path.join(recdir, "rpq.json"))

            # --- records the loader refuses -----------------------------------
            os.rename(plant("rgood"), os.path.join(recdir, "rgood.json"))
            os.rename(plant("rmode", 0o664), os.path.join(recdir, "rmode.json"))
            os.symlink(plant("rlink"), os.path.join(recdir, "rlink.json"))
            # #274 (QA 1.60.0 LOW-X12): a name no session can be given (#203's
            # name_ok: here an ESC) is a bad record too (base: listed, revived
            # under it, the ESC printed raw); after a leading '-' as well
            os.rename(plant("rctl", name="rc\x1bd"),
                      os.path.join(recdir, "rctl.json"))
            os.rename(plant("rdctl", name="-rc\x1bd"),
                      os.path.join(recdir, "rdctl.json"))
            h = history() or {}
            check("--history skips a 0664 record and a symlinked one "
                  "(a valid twin is listed)",
                  "rgood" in h and "rmode" not in h and "rlink" not in h)
            hs = [run("--history", *a) for a in ([], ["--json"])]
            check("records named rc<ESC>d, -rc<ESC>d: not in --history (text, "
                  "--json)", "rc\x1bd" not in h and "-rc\x1bd" not in h and
                  not any("\x1b" in x.stdout or "\\u001b" in x.stdout
                          for x in hs))
            r = run("--revive", "rc\x1bd")
            check("...--revive rc<ESC>d: exit 1, no history, nothing started",
                  r.returncode == 1 and "no history" in r.stderr and
                  not os.path.exists(os.path.join(sockdir, "rc\x1bd.sock")))
            r = run("--revive", "--all", timeout=120)
            names.append("rgood")
            check("--all revives neither (the valid twin, yes), no crash",
                  r.returncode in (0, 1) and
                  "rgood: revived as rgood in %s" % proj in r.stdout.splitlines()
                  and "rmode" not in r.stdout and "rlink" not in r.stdout and
                  not child("rmode") and not child("rlink"))
            check("...nor rc<ESC>d: no ESC printed, no socket",
                  "\x1b" not in r.stdout + r.stderr and
                  not os.path.exists(os.path.join(sockdir, "rc\x1bd.sock")))
            if os.path.exists(os.path.join(sockdir, "rc\x1bd.sock")):
                names.append("rc\x1bd")	# base: revived, ended in finally
            for f in ("rctl.json", "rdctl.json"):
                if os.path.exists(os.path.join(recdir, f)):
                    os.unlink(os.path.join(recdir, f))
            os.rename(plant("rgw"), os.path.join(recdir, "rgw.json"))
            os.chmod(recdir, 0o770)
            try:
                h = history()
                r = run("--revive", "--all", timeout=120)
                check("a g+w records dir: --history lists nothing from it",
                      "rgw" not in (h or {}))
                check("a g+w records dir: --all revives nothing, no crash",
                      r.returncode in (0, 1) and "rgw" not in r.stdout and
                      not child("rgw"))
            finally:
                os.chmod(recdir, 0o700)
            check("...the same dir back at 0700 lists it (control)",
                  "rgw" in (history() or {}))
            os.unlink(os.path.join(recdir, "rgw.json"))

            # --- a typed launch word starting with '=' (zsh's =cmd) -----------
            zsh = shutil.which("zsh")
            if zsh:
                zid = "11111111-2222-3333-4444-555555555555"
                os.rename(plant("rzsh", argv=[zsh, "-f"], end="signal 9",
                                agent=dict(kind="claude", session_id=zid,
                                           name="", cwd=proj,
                                           launch=[os.path.join(bindir, "claude"),
                                                   "--model", "=x"])),
                          os.path.join(recdir, "rzsh.json"))
                names.append("rzsh")
                run("--revive", "rzsh", timeout=120)
                z = until(lambda: starts("rzsh") and starts("rzsh")[0], 15)
                # an option's value: a bare "=x" would be the one-shot prompt,
                # which no relaunch sends again (#138)
                check("zsh shell revive: '=x' quoted, claude got it verbatim",
                      z and z["argv"] == ["--resume", zid, "--model", "=x"])

            # --- a bare argv[0] under launchd's PATH (#044) --------------------
            # --env PATH decides what the record resolves: dup is on both PATHs.
            alt, lbin = os.path.join(tmp, "alt"), os.path.join(tmp, "lbin")
            for d, b in ((alt, "dup"), (bindir, "dup"), (lbin, "lprog")):
                os.makedirs(d, exist_ok=True)
                with open(os.path.join(d, b), "w") as f:
                    f.write('#!/bin/sh\nexec sleep "$@"\n')
                os.chmod(os.path.join(d, b), 0o755)
            spawn("rpath", "--env", "PATH=%s:/usr/bin:/bin" % alt, "dup", "60")
            check("--env PATH=<dir>: the record's argv[0] follows that PATH",
                  until(lambda: ((rec("rpath") or {}).get("argv") or [""])[0]
                        == os.path.join(alt, "dup")))
            # own runtime dir: --all here sees only these records
            rt3 = os.path.join(tmp, "rt3")
            sockdir3 = os.path.join(rt3, "dch-%d" % os.getuid())
            recdir3 = os.path.join(recroot, sockdir3.replace("/", "-"))
            os.makedirs(rt3)
            os.makedirs(recdir3, 0o700)
            launchd = "/usr/bin:/bin:/usr/sbin:/sbin"
            lenv = dict(os.environ, XDG_RUNTIME_DIR=rt3, PATH=launchd)
            for n, av in (("lone", ["lprog", "60"]), ("lbad", ["lprog", "60"]),
                          ("lgood", ["sleep", "60"])):
                os.rename(plant(n, sock_dir=sockdir3, argv=av),
                          os.path.join(recdir3, n + ".json"))
            r = run("--revive", "lone", env=lenv)
            check("--revive of a bare argv[0] not on PATH: exit 1, the exec "
                  "error, no 'revived as', the record left as it was",
                  r.returncode == 1 and
                  "lone: lprog: No such file or directory" in r.stderr and
                  "revived as" not in r.stdout and
                  "lone: NOT revived" in r.stdout and
                  rec("lone", recdir3)["argv"][0] == "lprog" and
                  rec("lone", recdir3)["end"] == "exit 3")
            r = run("--revive", "lone", env=dict(lenv, PATH=lbin + ":" + launchd))
            names.append(("lone", lenv))
            check("...with its dir on PATH it revives, recorded resolved",
                  r.returncode == 0 and
                  "lone: revived as lone in %s" % proj in r.stdout and
                  until(lambda: ((rec("lone", recdir3) or {}).get("argv") or
                                 [""])[0] == os.path.join(lbin, "lprog")))
            r = run("--revive", "--all", env=lenv, timeout=120)
            names.append(("lgood", lenv))
            lines = r.stdout.splitlines()
            check("--all: the bad record fails alone, the good one revives, "
                  "exit 1",
                  r.returncode == 1 and
                  "lbad: lprog: No such file or directory" in r.stderr and
                  any(l.startswith("lbad: NOT revived") for l in lines) and
                  "lgood: revived as lgood in %s" % proj in lines and
                  run("--cmd", "lgood", env=lenv).returncode == 0)

            # --- the login shell's environment (#057) ------------------------
            # A revive run by a GUI app (Prosper) got that app's PATH: no gcloud,
            # no prodguard. It now takes what `$SHELL -l -i` builds, but keeps
            # DCH_* (where sessions live) its own.
            rt6 = os.path.join(tmp, "rt6")
            sockdir6 = os.path.join(rt6, "dch-%d" % os.getuid())
            recdir6 = os.path.join(recroot, sockdir6.replace("/", "-"))
            os.makedirs(rt6)
            os.makedirs(recdir6, 0o700)
            lsh = os.path.join(tmp, "loginsh")
            with open(lsh, "w") as f:
                f.write('#!/bin/sh\n'
                        '[ "$1 $2 $3" = "-l -i -c" ] || exit 2\n'
                        'echo rc noise; echo rc noise >&2\n'
                        'export LOGIN_RC=1 PATH="/login-rc/bin:$PATH" '
                        'DCH_SOCKET_DIR=/nonexistent ANTHROPIC_BASE_URL=rc '
                        'FOO=rc\n'
                        '[ -n "$LOGIN_HANG" ] && sleep 30\n'
                        'exec /bin/sh -c "$4" "$5" "$6"\n')
            os.chmod(lsh, 0o755)
            genv = {k: v for k, v in os.environ.items() if k != "DCH_LOGIN_ENV"}
            genv.update(XDG_RUNTIME_DIR=rt6, SHELL=lsh)

            def envof(n, *args, **extra):
                out = os.path.join(tmp, n + ".env")
                os.rename(plant(n, sock_dir=sockdir6, argv=[
                    sh_, "-c", "env > %s; exec sleep 60" % out]),
                    os.path.join(recdir6, n + ".json"))
                t0 = time.time()
                r = run("--revive", n, *args, env=dict(genv, **extra))
                names.append((n, genv))
                took = time.time() - t0
                until(lambda: os.path.exists(out) and os.path.getsize(out))
                try:
                    with open(out) as f:
                        e = dict(l.split("=", 1) for l in f.read().splitlines()
                                 if "=" in l)
                except OSError:
                    e = {}
                return r, e, took

            r, e, _ = envof("lgin")
            check("--revive takes the login shell's env: its PATH and vars "
                  "reach the session, DCH_SOCKET_DIR stays dch's",
                  r.returncode == 0 and e.get("LOGIN_RC") == "1" and
                  e.get("ANTHROPIC_BASE_URL") == "rc" and
                  e.get("PATH", "").startswith("/login-rc/bin:") and
                  e.get("DCH_SOCKET_DIR") != "/nonexistent" and
                  os.path.exists(os.path.join(sockdir6, "lgin.sock")))
            r, e, took = envof("lhang", LOGIN_HANG="1", DCH_LOGIN_ENV_MS="500")
            check("...a login shell that hangs is cut off: revived, own env",
                  r.returncode == 0 and took < 10 and "LOGIN_RC" not in e and
                  e.get("PATH", "").split(":")[0] == bindir)
            r, e, _ = envof("loff", DCH_LOGIN_ENV="0")
            check("...DCH_LOGIN_ENV=0 skips it",
                  r.returncode == 0 and "LOGIN_RC" not in e)

            # --- #466: --env and --unset win over the login shell's env -------
            # Prosper strips ANTHROPIC_BASE_URL to route a resume through its
            # pool; an rc that exports it must not put it back.
            r, e, _ = envof("lset", "--env", "FOO=cli", "--unset",
                            "ANTHROPIC_BASE_URL")
            check("--revive --env FOO=cli --unset ANTHROPIC_BASE_URL over an "
                  "rc that exports both: FOO=cli, the URL absent [%r]"
                  % (r.stderr,), r.returncode == 0 and e.get("FOO") == "cli"
                  and "ANTHROPIC_BASE_URL" not in e and e.get("LOGIN_RC") == "1")
            r, e, _ = envof("lempty", "--env", "ANTHROPIC_BASE_URL=")
            check("...--env K= sets it empty, as --spawn's",
                  r.returncode == 0 and e.get("ANTHROPIC_BASE_URL") == "" and
                  e.get("FOO") == "rc")
            r, e, _ = envof("lres", "--env", "DCH_SESSION=x", "--unset",
                            "DCH_SESSION")
            check("...DCH_SESSION stays dch's over --env and --unset",
                  r.returncode == 0 and e.get("DCH_SESSION") == "lres")
            r, e, _ = envof("lsock", "--env", "DCH_SOCKET_DIR=/elsewhere",
                            "--unset", "XDG_RUNTIME_DIR")
            check("...DCH_SOCKET_DIR and XDG_RUNTIME_DIR stay dch's over "
                  "--env and --unset (#471) [%r]" % (r.stderr,),
                  r.returncode == 0 and
                  e.get("DCH_SOCKET_DIR") != "/elsewhere" and
                  e.get("XDG_RUNTIME_DIR") == rt6 and
                  os.path.exists(os.path.join(sockdir6, "lsock.sock")))
            os.rename(plant("lbadu", sock_dir=sockdir6),
                      os.path.join(recdir6, "lbadu.json"))
            for args, why in ((["--unset", "A=B"], "dch: --unset wants KEY"),
                              (["--unset", ""], "dch: --unset wants KEY"),
                              (["--unset"], "dch: --unset wants KEY"),
                              (sum((["--env", "K%d=v" % k] for k in range(33)),
                                   []), "dch: --env: too many (max 32)"),
                              (sum((["--unset", "K%d" % k] for k in range(33)),
                                   []), "dch: --unset: too many (max 32)")):
                r = run("--revive", "lbadu", *args, env=genv)
                check("--revive %s: usage error, exit 1, nothing revived"
                      % " ".join(args)[:40], r.returncode == 1 and
                      r.stderr == why + "\n" and r.stdout == "" and
                      not os.path.exists(os.path.join(sockdir6, "lbadu.sock")))
            r = run("--unset", "K", "-ls", env=genv)
            check("--unset without --revive: usage error",
                  r.returncode == 1 and "--unset only works with --revive"
                  in r.stderr)
            # --all: the plain and the claude record both get them
            rt9 = os.path.join(tmp, "rt9")
            sockdir9 = os.path.join(rt9, "dch-%d" % os.getuid())
            recdir9 = os.path.join(recroot, sockdir9.replace("/", "-"))
            os.makedirs(rt9)
            os.makedirs(recdir9, 0o700)
            aenv = dict(genv, XDG_RUNTIME_DIR=rt9)
            aout = os.path.join(tmp, "aplain.env")
            aid = "46646646-0000-4000-8000-000000000466"
            acl = os.path.join(bindir, "claude")
            os.rename(plant("aplain", sock_dir=sockdir9, argv=[
                sh_, "-c", "env > %s; exec sleep 60" % aout]),
                os.path.join(recdir9, "aplain.json"))
            os.rename(plant("acl", sock_dir=sockdir9, argv=[acl],
                            agent=dict(kind="claude", session_id=aid, name="",
                                       cwd=proj, launch=[acl])),
                      os.path.join(recdir9, "acl.json"))
            r = run("--revive", "--all", "--no-message", "--env", "FOO=cli",
                    "--env", "ANTHROPIC_API_KEY=k", "--unset",
                    "ANTHROPIC_BASE_URL", env=aenv, timeout=120)
            names.extend((n, aenv) for n in ("aplain", "acl"))
            until(lambda: os.path.exists(aout) and os.path.getsize(aout))
            try:
                with open(aout) as f:
                    e = dict(l.split("=", 1) for l in f.read().splitlines()
                             if "=" in l)
            except OSError:
                e = {}
            s = until(lambda: starts("acl") and starts("acl")[-1], 20) or {}
            check("--revive --all --env --unset: every revived session gets "
                  "them, claude resumed with them too [%r %r]"
                  % (r.stdout, s.get("env")),
                  r.returncode == 0 and e.get("FOO") == "cli" and
                  "ANTHROPIC_BASE_URL" not in e and
                  s.get("argv", [])[:2] == ["--resume", aid] and
                  "ANTHROPIC_API_KEY" in s.get("env", []) and
                  "ANTHROPIC_BASE_URL" not in s.get("env", []))

            # --- --json (#047): phases, then one final per record with "as" ----
            rt4 = os.path.join(tmp, "rt4")
            sockdir4 = os.path.join(rt4, "dch-%d" % os.getuid())
            recdir4 = os.path.join(recroot, sockdir4.replace("/", "-"))
            os.makedirs(rt4)
            os.makedirs(recdir4, 0o700)
            jenv = dict(os.environ, XDG_RUNTIME_DIR=rt4)
            jid = "22222222-3333-4444-5555-666666666666"
            for n, kw in (("jplain", {}), ("jbad", dict(argv=["lprog", "60"])),
                          ("jcl", dict(argv=[os.path.join(bindir, "claude")],
                                       agent=dict(kind="claude", session_id=jid,
                                                  name="", cwd=proj,
                                                  launch=[os.path.join(
                                                      bindir, "claude")])))):
                os.rename(plant(n, sock_dir=sockdir4, **kw),
                          os.path.join(recdir4, n + ".json"))
            r = run("--revive", "nosuch", "--json", env=jenv)
            check("--revive <unknown> --json: one failed no_history object",
                  r.returncode == 1 and ndjson(r.stdout) == [
                      {"name": "nosuch", "as": "nosuch", "result": "failed",
                       "reason": "no_history", "detail":
                       "no history for this session", "session_id": "",
                       "agent": None, "running": False}])
            r = run("--revive", "jplain", "--as", "jnew", "--json", env=jenv)
            names.append(("jnew", jenv))
            check("--revive <n> --as <new> --json: starting, then ok with \"as\"",
                  r.returncode == 0 and ndjson(r.stdout) == [
                      {"name": "jplain", "phase": "starting"},
                      {"name": "jplain", "as": "jnew", "result": "ok",
                       "reason": "", "detail": "revived as jnew in %s" % proj,
                       "session_id": "", "agent": None, "running": False}])
            r = run("--revive", "--all", "--json", env=jenv, timeout=120)
            names.extend([("jbad", jenv), ("jcl", jenv)])
            print("     | " + r.stdout.rstrip().replace("\n", "\n     | "))
            objs = ndjson(r.stdout) or []
            fin = {o["name"]: o for o in objs if "result" in o}
            ph = [(o["name"], o["phase"]) for o in objs if "phase" in o]
            check("--revive --all --json: pure NDJSON, exit 1 (jbad), one final "
                  "each with \"as\"",
                  ndjson(r.stdout) is not None and r.returncode == 1 and
                  sorted(fin) == ["jbad", "jcl"] and
                  all(fin[n]["as"] == n for n in fin) and
                  len(objs) == len(fin) + len(ph))
            check("...a program that cannot start: failed not_started",
                  fin.get("jbad", {}).get("result") == "failed" and
                  fin["jbad"]["reason"] == "not_started" and
                  "No such file" in r.stderr)
            check("...the agent: starting%s, ok with its session id" %
                  ("" if lite else ", resuming"),
                  ("jcl", "starting") in ph and
                  (("jcl", "resuming") in ph) != lite and
                  fin.get("jcl", {}).get("session_id") == jid and
                  fin["jcl"]["result"] == "ok" and
                  fin["jcl"]["reason"] == ("no_screen" if lite else "") and
                  ("resume message sent" in fin["jcl"]["detail"]) != lite)
            check("#676 \"agent\": claude for the Claude record, null for "
                  "the plain program that never started",
                  fin.get("jcl", {}).get("agent") == "claude" and
                  "agent" in fin.get("jbad", {}) and
                  fin["jbad"]["agent"] is None)
            check("...\"running\" (#182), the last key: true for the agent, "
                  "false for the program that never started",
                  all(list(fin.get(n, {}))[-1:] == ["running"] for n in fin) and
                  fin.get("jcl", {}).get("running") is True and
                  fin.get("jbad", {}).get("running") is False)
            os.unlink(os.path.join(recdir4, "jbad.json"))
            r = run("--revive", "--all", "--json", env=jenv)
            check("--revive --all --json, nothing to revive: empty stdout",
                  r.returncode == 0 and r.stdout == "")

            # --- --no-message (#055): claude resumed, nothing typed into it.
            # The argv orders are Prosper's, verbatim. -------------------------
            r = run("--no-message", "-ls")
            check("--no-message without --revive: refused, exit 1",
                  r.returncode == 1 and
                  "--no-message only works with --revive" in r.stderr)
            rt5 = os.path.join(tmp, "rt5")
            sockdir5 = os.path.join(rt5, "dch-%d" % os.getuid())
            recdir5 = os.path.join(recroot, sockdir5.replace("/", "-"))
            os.makedirs(rt5)
            os.makedirs(recdir5, 0o700)
            nenv = dict(os.environ, XDG_RUNTIME_DIR=rt5)
            nslow = {k: v for k, v in nenv.items() if k != "DCH_RECORD_MS"}
            nids = {}

            def nplant(n, shell):
                nids[n] = "33333333-4444-5555-6666-%012d" % len(nids)
                os.rename(plant(n, sock_dir=sockdir5,
                                argv=[sh_] if shell else
                                [os.path.join(bindir, "claude")],
                                agent=dict(kind="claude", session_id=nids[n],
                                           name="", cwd=proj,
                                           launch=[os.path.join(bindir,
                                                                "claude")])),
                          os.path.join(recdir5, n + ".json"))

            def quiet(n, sid):
                """Resumed with --resume <sid>, then nothing typed into it."""
                s = until(lambda: starts(n) and starts(n)[-1], 20)
                time.sleep(1.5)
                return (s and s["argv"][:2] == ["--resume", sid] and
                        not ev(n, "line", s["pid"]) and
                        not ev(n, "turn", s["pid"]))

            def nm_detail(as_, sid):
                return ("revived as %s in %s, claude resumed %s; resume message "
                        "not sent (--no-message)" % (as_, proj, sid))

            nplant("nmcl", False)
            r = run("--revive", "nmcl", "--as", "nmcl2", "--no-message", "--json",
                    env=nslow, timeout=120)
            names.append(("nmcl2", nenv))
            check("--revive <n> --as <new> --no-message --json: starting, then "
                  "ok with the not-sent detail, no resuming phase",
                  r.returncode == 0 and ndjson(r.stdout) == [
                      {"name": "nmcl", "phase": "starting"},
                      {"name": "nmcl", "as": "nmcl2", "result": "ok",
                       "reason": "", "detail": nm_detail("nmcl2", nids["nmcl"]),
                       "session_id": nids["nmcl"], "agent": "claude",
                       "running": True}])
            check("...its record has the agent at once (#056)",
                  ((rec("nmcl2", recdir5) or {}).get("agent") or {})
                  .get("session_id") == nids["nmcl"])
            check("...argv claude relaunched with --resume, nothing typed",
                  quiet("nmcl2", nids["nmcl"]))
            nplant("nmsh", True)
            nplant("nmcl3", False)
            r = run("--revive", "--all", "--no-message", "--json", env=nenv,
                    timeout=120)
            names.extend([("nmsh", nenv), ("nmcl3", nenv)])
            objs = ndjson(r.stdout) or []
            fin = {o["name"]: o for o in objs if "result" in o}
            check("--revive --all --no-message --json: starting then ok each, "
                  "no resuming phase",
                  r.returncode == 0 and sorted(fin) == ["nmcl3", "nmsh"] and
                  all(fin[n]["result"] == "ok" and fin[n]["reason"] == "" and
                      fin[n]["detail"] == nm_detail(n, nids[n]) for n in fin) and
                  [o.get("phase") for o in objs if "phase" in o] ==
                  ["starting", "starting"])
            check("...shell claude: --resume typed into the shell, nothing typed "
                  "into claude; argv claude likewise",
                  quiet("nmsh", nids["nmsh"]) and quiet("nmcl3", nids["nmcl3"]))
            check("...\"running\" true for the argv claude at once (#182)",
                  fin.get("nmcl3", {}).get("running") is True)
            nplant("nmtx", True)
            r = run("--revive", "nmtx", "--no-message", env=nenv, timeout=120)
            names.append(("nmtx", nenv))
            check("--revive <n> --no-message (text): the not-sent line, exit 0",
                  r.returncode == 0 and
                  r.stdout == "nmtx: %s\n" % nm_detail("nmtx", nids["nmtx"]) and
                  quiet("nmtx", nids["nmtx"]))

            # --- #065: the agent's config_dir comes back with it --------------
            # A claude started under its own CLAUDE_CONFIG_DIR (or HOME) keeps
            # its conversation there: --revive resumes it under that dir, as
            # the child's env (argv claude) or `env CLAUDE_CONFIG_DIR=…` typed
            # (shell claude). One --all, so the caller's env must come back
            # between spawns; a record without the field is resumed as before.
            rt7 = os.path.join(tmp, "rt7")
            sockdir7 = os.path.join(rt7, "dch-%d" % os.getuid())
            recdir7 = os.path.join(recroot, sockdir7.replace("/", "-"))
            os.makedirs(rt7)
            os.makedirs(recdir7, 0o700)
            cenv = dict(os.environ, XDG_RUNTIME_DIR=rt7)
            alt = os.path.join(tmp, "alt cfg")    # a space: quoted when typed
            cl = os.path.join(bindir, "claude")
            cids = {}

            def tsh(n):
                """A shell that keeps the line typed into it, then runs it."""
                return [sh_, "-c", "printf '$ '; read -r l; printf '%%s\\n' "
                        "\"$l\" > %s; eval \"$l\"" % os.path.join(fc, n + ".typed")]

            def typed1(n):
                p = os.path.join(fc, n + ".typed")
                return until(lambda: os.path.exists(p) and open(p).read(), 20)

            def cplant(n, argv, launch, age, **cfg):
                cids[n] = "65656565-0000-4000-8000-%012d" % len(cids)
                now = int(time.time())
                os.rename(plant(n, sock_dir=sockdir7, argv=argv,
                                updated=now - age, ended=now - age,
                                agent=dict(kind="claude", session_id=cids[n],
                                           name="", cwd=proj, launch=launch,
                                           **cfg)),
                          os.path.join(recdir7, n + ".json"))

            cplant("cfcl", [cl], [cl], 60, config_dir=alt)
            cplant("cfsh", tsh("cfsh"), [cl], 70, config_dir=alt)
            cplant("cfenv", tsh("cfenv"), ["/usr/bin/env",
                                           "CLAUDE_CONFIG_DIR=" + alt, cl], 80,
                   config_dir=alt)
            cplant("cfdef", [cl], [cl], 90, config_dir="")
            cplant("cfold", [sh_], [cl], 100)
            r = run("--revive", "--all", "--no-message", env=cenv, timeout=180)
            names.extend((n, cenv) for n in cids)

            def cstart(n):
                s = until(lambda: starts(n) and starts(n)[-1], 20)
                return s and s["argv"][:2] == ["--resume", cids[n]] and s["cfg"]

            check("--revive --all of five records: exit 0 [rc=%d %r %r]"
                  % (r.returncode, r.stdout, r.stderr), r.returncode == 0)
            check("argv claude with config_dir: resumed with "
                  "CLAUDE_CONFIG_DIR=<it> in its env, the argv untouched",
                  cstart("cfcl") == alt and
                  json.loads(run("--cmd", "cfcl", env=cenv).stdout)["argv"] ==
                  [cl, "--resume", cids["cfcl"]])
            line = typed1("cfsh")
            check("shell claude with config_dir: `env 'CLAUDE_CONFIG_DIR=<it>' "
                  "claude --resume <id>` typed, quoted, and resumed under it "
                  "[%r]" % line,
                  line == "env 'CLAUDE_CONFIG_DIR=%s' %s --resume %s\n"
                  % (alt, cl, cids["cfsh"]) and cstart("cfsh") == alt)
            check("...the revived record keeps config_dir (#065)",
                  until(lambda: ((rec("cfsh", recdir7) or {}).get("agent") or {})
                        .get("config_dir") == alt, 15))
            line = typed1("cfenv")
            check("shell claude whose launch sets CLAUDE_CONFIG_DIR itself: "
                  "not set twice, resumed under it [%r]" % line,
                  line and line.count("CLAUDE_CONFIG_DIR=") == 1 and
                  cstart("cfenv") == alt)
            check("config_dir \"\" (the default): no CLAUDE_CONFIG_DIR, even "
                  "right after a config_dir revive in the same --all",
                  until(lambda: starts("cfdef"), 20) and
                  cstart("cfdef") is None and
                  starts("cfdef")[-1]["argv"][:2] == ["--resume", cids["cfdef"]])
            check("old record without config_dir: resumed as before, no "
                  "CLAUDE_CONFIG_DIR",
                  until(lambda: starts("cfold"), 20) and
                  cstart("cfold") is None and
                  starts("cfold")[-1]["argv"][:2] == ["--resume", cids["cfold"]])

            # --- #182: "running" on every final line, last key, per reason ----
            # true when the session's agent is alive as the line is written.
            rt8 = os.path.join(tmp, "rt8")
            sockdir8 = os.path.join(rt8, "dch-%d" % os.getuid())
            recdir8 = os.path.join(recroot, sockdir8.replace("/", "-"))
            os.makedirs(rt8)
            os.makedirs(recdir8, 0o700)
            renv = dict(os.environ, XDG_RUNTIME_DIR=rt8, DCH_AGENT_STEP_MS="4000",
                        DCH_AGENT_LAND_MS="1500")

            dets = []

            def rfinal(n, launch=True, argv=None, **ctl):
                sid = "18218218-0000-4000-8000-%012d" % len(names)
                ag = dict(kind="claude", session_id=sid, name="", cwd=proj)
                if launch:
                    ag["launch"] = [cl]
                os.rename(plant(n, sock_dir=sockdir8, argv=argv or [cl],
                                agent=ag), os.path.join(recdir8, n + ".json"))
                if ctl:
                    setctl(n, **ctl)
                r = run("--revive", n, "--json", env=renv, timeout=120)
                names.append((n, renv))
                f = [o for o in ndjson(r.stdout) or [] if "result" in o]
                o = f[0] if len(f) == 1 else {}
                dets.append(o.get("detail") or "")
                return (o.get("result"), o.get("reason"), o.get("running"),
                        list(o)[-1:] == ["running"])

            for n, kw, want in (
                    ("rlu", dict(launch=False, argv=["sleep", "60"]),
                     ("failed", "launch_unknown", False, True)),
                    # a shell gone before any output: revive types into
                    # no session. Not "echo up": revive types 300 ms after
                    # output, and a loaded runner's master can outlive
                    # that, so lite said ok no_screen (#650)
                    ("rrf", dict(argv=[sh_, "-c", "exit 0"]),
                     ("failed", "relaunch_failed", False, True))):
                got = rfinal(n, **kw)
                if n == "rlu":
                    check("launch_unknown detail has no double space (#678): "
                          "%r" % dets[-1], "  " not in dets[-1]
                          and "claude NOT resumed" in dets[-1])
                if n == "rrf":
                    check("relaunch_failed detail has no double space (#681): "
                          "%r" % dets[-1], "  " not in dets[-1]
                          and "claude could not be started" in dets[-1])
                check("--revive --json %s: running %s, the last key [%r]"
                      % (want[1], want[2], got), got == want)
            for n, kw, why in (
                    ("rbusy", dict(busy=True), "no_screen"),
                    ("rdlg", dict(dialog=True), "prompt"),
                    ("rsdlg", dict(argv=[sh_], dialog=True), "prompt"),
                    ("rdrf", dict(draft="half a thought"), "draft"),
                    ("reat", dict(eat_enters=99), "not_submitted"),
                    ("rlag", dict(lag_ms=4000), "not_typed")):
                # lite writes a shell's line as its claude is typed, before it
                # is up: false or true by timing, so only the full build asserts
                if lite and n == "rsdlg":
                    continue
                got = rfinal(n, **kw)
                want = (("ok", "no_screen") if lite else ("failed", why)) + (
                    True, True)
                # a typed claude not up and painted within revive's 4s
                # (DCH_AGENT_STEP_MS, a loaded machine) is revive's own wait
                # expiring: no_screen, running false or (up just after the
                # last look) true. The line was still typed: that claude
                # comes up (#284)
                if n == "rsdlg" and got[:2] == ("failed", "no_screen") and \
                        got[3] and until(lambda: starts(n), 20):
                    want, why = got, "prompt (no_screen: up after revive's 4s)"
                check("--revive --json, claude up but %s: running true, the "
                      "last key [%r]" % (why, got), got == want)
            # --- #606: Prosper's resume with a message: --revive --no-message,
            # then at once --say of a ~600-char paragraph with a long path,
            # in a narrow pane (it wraps over 10 rows). The just-resumed
            # Claude eats Enters, and its repaints of the long draft are read
            # halfway (no composer on screen): neither is the text sent.
            long_msg = ("(supervisor, for the operator) This session was "
                        "stopped and resumed so it picks up the kit PATH "
                        "switch. Every background watcher or shell you had "
                        "running died with the old process: re-arm each one "
                        "still needed, then carry on where you were. Tools run "
                        "by name are now denied by the hook; call them as "
                        "/Users/someone/.config/prosper/kits/io.github.some"
                        "one.prosper-agentkit/bin/<tool> instead, and leave "
                        "gcloud by name as it is. Nothing else changed: the "
                        "ledger, the worktrees and the open pull requests are "
                        "where you left them, so pick the next step up from "
                        "your notes and report when the batch is done.")
            nenv = dict(renv, COLUMNS="60", LINES="40")
            # rtear3/4 (#631): a torn frame up 1.5 s of every 1.9, longer
            # than AG_GONE_MS, as reads that each land on a torn repaint
            # see it: no composer that long must not read as sent. A paste
            # waits up to DCH_AGENT_LAND_MS for a composer: longer than that.
            for n, eat, want, tear in (
                    ("rtear", 99, ("failed", "not_submitted"), [120, 200]),
                    ("rtear2", 2, ("ok", ""), [120, 200]),
                    ("rtear3", 99, ("failed", "not_submitted"), [1500, 400]),
                    ("rtear4", 2, ("ok", ""), [1500, 400]),
                    # rtear5 (#738): a 500 ms cycle, about 2 of dch's
                    # AG_POLL_MS reads: fixed-period reads alias onto the
                    # torn 400 and miss the whole 100 past the land.
                    # [700, 50] base-fails 1.206 more often but its 50 ms
                    # clear is under one read on a slow CI host (#740)
                    ("rtear5", 2, ("ok", ""), [400, 100])):
                if lite:
                    continue
                sid = "60660660-0000-4000-8000-%012d" % len(names)
                os.rename(plant(n, sock_dir=sockdir8, argv=[cl],
                                agent=dict(kind="claude", session_id=sid,
                                           name="", cwd=proj, launch=[cl])),
                          os.path.join(recdir8, n + ".json"))
                setctl(n, eat_enters=eat, tear=tear)
                r = run("--revive", n, "--no-message", "--json", env=nenv,
                        timeout=120)
                names.append((n, renv))
                said = []

                def say_up():
                    r2 = run("--say", n, "--json", "--", long_msg,
                             # rtear5 (#744): land is wall time since
                             # #740; 1.5 s holds 3 clear 100 ms windows, too
                             # few for a slow CI host's reads
                             env=dict(renv, DCH_AGENT_LAND_MS="6000"
                                      if tear[0] > 1000 else "3000"
                                      if n == "rtear5" else "1500"),
                             timeout=120)
                    o = (ndjson(r2.stdout) or [{}])[-1]
                    said[:] = [r2, (o.get("result"), o.get("reason"))]
                    # not up yet: no claude, or no composer, so far
                    return said[1] not in (("skipped", "not_claude"),
                                           ("skipped", "no_screen"))

                until(say_up, 20)
                s = starts(n)[-1] if starts(n) else {}
                if want[0] == "ok":     # an Enter that did take: its turn logged
                    until(lambda: ev(n, "turn", s.get("pid")), 10)
                else:                   # a late turn must still be caught
                    time.sleep(1.5)
                turns = ev(n, "turn", s.get("pid"))
                check("#606 revive --no-message, then --say of a long wrapped "
                      "message, %d Enters eaten, repaints read halfway "
                      "(tear %r): %s "
                      "[rc=%d %r] [revive rc=%d turns=%d %r eaten=%d last=%r]"
                      % (eat, tear, "/".join(want).strip("/"),
                         said[0].returncode, said[0].stdout, r.returncode,
                         len(turns), [x.get("text", "")[:60] for x in turns],
                         len(ev(n, "enter_eaten", s.get("pid"))),
                         events(n)[-5:]),
                      r.returncode == 0 and said[1] == want and
                      (len(turns) == 1 and turns[0]["text"] == long_msg
                       if want[0] == "ok" else not turns and
                       len(ev(n, "enter_eaten", s.get("pid"))) == 6))
            # lite's revive returns before its claude has written its record:
            # running is true once it has
            live = []

            def rlive():
                r = run("--revive", "rdlg", "--json", env=renv)
                live[:] = [r, (ndjson(r.stdout) or [{}])[-1]]
                return live[1].get("running") is True

            until(rlive, 20)
            r, o = live
            check("--revive --json of a live session with claude in it: failed "
                  "live, running true [%r]" % r.stdout,
                  r.returncode == 1 and o.get("reason") == "live" and
                  o.get("running") is True)

            # QA 1.56.0 NIT-R-C: a path-like name or --as is refused by
            # name_ok before "running" builds a socket path from it, so a
            # listening socket where the path points records no connection
            probe = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            probe.bind(os.path.join(rt8, "probe.sock"))
            probe.listen(4)
            probe.setblocking(False)
            # (#203: a path-like --as is refused before that, exit 2, no JSON,
            # as an id-shaped --as is)
            for args in (("../probe",), ("nosuch", "--as", "../probe")):
                r = run("--revive", *args, "--json", env=renv, timeout=60)
                o = (ndjson(r.stdout) or [{}])[-1]
                try:
                    probe.accept()[0].close()
                    hit = True
                except BlockingIOError:
                    hit = False
                check("--revive %s --json: no_history, running false (--as: "
                      "refused, exit 2), no connection outside the socket dir "
                      "[%r]"
                      % (" ".join(args), r.stdout),
                      (r.returncode == 2 and r.stdout == "" if len(args) > 1
                       else r.returncode == 1 and
                       o.get("reason") == "no_history" and
                       o.get("running") is False) and not hit)
            probe.close()
    except Exception:
        traceback.print_exc()
        fails[0] += 1
    return finish(fails[0], tmp, names, held)


def finish(fails, tmp, names, held):
    for s in held:
        s.close()
    for n in names:
        n, env = n if isinstance(n, tuple) else (n, None)
        subprocess.run([DCH, "-k", n], capture_output=True, env=env)
    time.sleep(0.3)
    # safety net: only the fakes this test started (their records name them)
    fc = os.path.join(tmp, "fc")
    for fn in os.listdir(fc) if os.path.isdir(fc) else []:
        if fn.endswith(".log"):
            for l in open(os.path.join(fc, fn)):
                try:
                    p = json.loads(l)["pid"]
                    os.kill(p, 0)
                    os.kill(p, signal.SIGKILL)
                except (OSError, ValueError, KeyError):
                    pass
    shutil.rmtree(tmp, ignore_errors=True)
    if fails:
        print("FAIL: %d revive check(s) failed" % fails)
        return 1
    print("PASS: session history and --revive")
    return 0
