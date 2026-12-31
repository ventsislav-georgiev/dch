"""memory_dir_command (#823): each named Claude launch's auto-memory folder.

Opt-in: with the config key set, every Claude launch dch builds (a spawn, an
agent relaunch, --revive) runs `<cmd> --session <claude-name> --dch <dch-name>
--cwd <cwd>` first and gives claude `--settings {"autoMemoryDirectory":<dir>}`
right after its token (or merges the key into its own inline JSON
--settings, whose own key wins). The flag reaches the exec'd argv only:
--cmd, the History record's argv and launch never carry it, and every launch
recomputes. No Claude name: no call. A failing, slow or wrong answer: the
launch goes on without it and --json says memory_warn. --ls-json has
memory_dir while one was given.

Drives tests/fake_claude.py as `claude` (its start log has the argv) with
HOME, the runtime dir, the state dir and the config all temporary.

Run:  python3 tests/memory_dir_test.py        (uses ./dch)
"""
import isolate  # noqa: F401  first (#930)
import json, os, shutil, stat, subprocess, sys, tempfile, time, traceback
import uuid

HERE = os.path.dirname(os.path.abspath(__file__))
DCH = os.path.abspath(os.environ.get("DCH", os.path.join(HERE, "..", "dch")))

HOOK = r'''#!/usr/bin/env python3
import json, os, sys, time
d = os.path.dirname(os.path.abspath(__file__))
with open(os.path.join(d, "hook.log"), "a") as f:
    f.write(json.dumps(sys.argv[1:]) + "\n")
mode = open(os.path.join(d, "mode")).read().strip()
if mode == "fail":
    sys.stderr.write("no folder\n")
    sys.exit(1)
if mode == "sleep":
    time.sleep(8)
if mode == "nul":
    sys.stdout.buffer.write(os.fsencode(os.path.join(d, "mem")) + b"\0junk\n")
    sys.exit(0)
if mode == "long":      # #829: past xcmd's 1024 bytes, a dir at the cut
    sys.stdout.write(os.path.join(d, "mem") + "/" * 1100 + "x\n")
    sys.exit(0)
if mode == "huge":      # #829: a first line past XCMD_LINE_MAX, then a dir
    sys.stdout.write("x" * 70000 + "\n" + os.path.join(d, "mem") + "\n")
    sys.exit(0)
if mode == "badutf8":
    sys.stdout.buffer.write(os.path.join(os.fsencode(d), b"bad\xff") + b"\n")
    sys.exit(0)
print({"ok": os.path.join(d, "mem"), "empty": "", "rel": "rel/mem",
       "link": os.path.join(d, "link"), "file": os.path.join(d, "afile")
       }.get(mode, ""))
'''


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


def main():
    if not os.access(DCH, os.X_OK):
        print("FAIL: dch not executable at", DCH)
        return 1
    tmp = os.path.realpath(tempfile.mkdtemp(prefix="dchmd", dir=os.environ.get(
        "DCH_TEST_TMP", "/tmp")))
    home, fc, bindir, hk = (os.path.join(tmp, d)
                            for d in ("home", "fc", "bin", "hook"))
    proj, state = os.path.join(tmp, "proj"), os.path.join(tmp, "state")
    for d in (home, fc, bindir, proj, hk, os.path.join(hk, "mem")):
        os.makedirs(d)
    os.symlink(os.path.join(hk, "mem"), os.path.join(hk, "link"))
    open(os.path.join(hk, "afile"), "w").close()
    mem = os.path.join(hk, "mem")
    claude = os.path.join(bindir, "claude")
    shutil.copy(os.path.join(HERE, "fake_claude.py"), claude)
    os.chmod(claude, os.stat(claude).st_mode | stat.S_IXUSR)
    hook = os.path.join(hk, "memdir.py")
    with open(hook, "w") as f:
        f.write(HOOK)
    os.chmod(hook, 0o755)
    with open(os.path.join(fc, "version"), "w") as f:
        f.write("1.0.0")
    for k in list(os.environ):
        if k.startswith("CLAUDE") or k.startswith("DCH_") or \
                k.startswith("Malloc"):
            del os.environ[k]
    cfg = os.path.join(tmp, "config")
    os.environ.update(HOME=home, XDG_RUNTIME_DIR=tmp, XDG_STATE_HOME=state,
                      FAKE_CLAUDE_DIR=fc, DCH_RECORD_MS="300",
                      DCH_CONFIG=cfg, DCH_MEMDIR_WALL_MS="4000",
                      PATH=bindir + os.pathsep + os.environ["PATH"],
                      DCH_AGENT_STEP_MS="20000", DCH_LOGIN_ENV="0",
                      DCH_NO_GITHUB="1")
    sockdir = os.path.join(tmp, "dch-%d" % os.getuid())
    recdir = os.path.join(state, "dch", "sessions", sockdir.replace("/", "-"))
    os.chdir(proj)
    fails = [0]
    J = '{"autoMemoryDirectory":%s}' % json.dumps(mem)

    def check(msg, cond):
        print("  %s %s" % ("ok  " if cond else "FAIL", msg))
        if not cond:
            fails[0] += 1

    lite = run("--build").stdout.strip() == "lite"   # no agent relaunch

    def rcheck(msg, fn):
        """A row that needs an agent relaunch: dch-lite has none."""
        if lite:
            print("  skip %s (dch-lite: no agent relaunch)" % msg)
        else:
            check(msg, fn())

    def config(on):
        with open(cfg, "w") as f:
            f.write("memory_dir_command = %s\n" % hook if on else "")

    def mode(m):
        with open(os.path.join(hk, "mode"), "w") as f:
            f.write(m)

    def calls():
        try:
            with open(os.path.join(hk, "hook.log")) as f:
                out = [json.loads(l) for l in f]
            os.unlink(os.path.join(hk, "hook.log"))
            return out
        except OSError:
            return []

    def starts(session):
        """Every argv the fake claude in session started with."""
        out = []
        try:
            with open(os.path.join(fc, session + ".log")) as fh:
                for l in fh:
                    o = json.loads(l)
                    if o.get("ev") == "start":
                        out.append(o["argv"])
        except (OSError, ValueError):
            pass
        return out

    def spawn(name, *args):
        r = subprocess.run([DCH, "--spawn", name, "--size", "100x30",
                            claude] + list(args), capture_output=True,
                           text=True, timeout=30)
        got = until(lambda: starts(name), 15)
        until(lambda: sid_of(name), 15)
        # the relaunch types /exit only into a painted composer
        until(lambda: lite or "auto mode on" in run("--read", name).stdout, 15)
        return r, (got[-1] if got else None)

    def sid_of(name):
        for e in ls():
            if e.get("name") == name and e.get("claude_session_id"):
                return e["claude_session_id"]
        return None

    def ls():
        r = run("--ls-json")
        try:
            return json.loads(r.stdout)
        except ValueError:
            return []

    def row(name):
        return next((e for e in ls() if e.get("name") == name), {})

    ver = [1]

    def restart(name):
        if lite:
            return subprocess.CompletedProcess([], 0, "", ""), [], {}
        # a new claude version: --include-agents relaunches only then
        ver[0] += 1
        with open(os.path.join(fc, "version"), "w") as f:
            f.write("1.0.%d" % ver[0])
        n0 = len(starts(name))
        r = run("--restart", name, "--include-agents", "--json")
        until(lambda: len(starts(name)) > n0, 20)
        fin = [json.loads(l) for l in r.stdout.splitlines()
               if '"result"' in l]
        return r, starts(name)[-1], (fin[-1] if fin else {})

    def recorded(name):
        try:
            with open(os.path.join(recdir, name + ".json")) as f:
                return json.loads(f.read())
        except (OSError, ValueError):
            return {}

    def flat(o):
        return json.dumps(o)

    try:
        # --- off by default: no call, the argv as typed ---------------------
        config(False)
        mode("ok")
        r, got = spawn("off", "--name", "x")
        check("off: argv as typed, no call, no memory_dir [got=%r]" % got,
              got == ["--name", "x"] and calls() == [] and
              "memory_dir" not in row("off"))
        run("-k", "off", timeout=30)

        # --- a named spawn -----------------------------------------------------
        config(True)
        r, got = spawn("s1", "--name", "x")
        c = calls()
        check("named spawn: --settings right after the token [got=%r err=%r]"
              % (got, r.stderr), got == ["--settings", J, "--name", "x"])
        check("named spawn: the command saw --session --dch --cwd [%r]" % c,
              c == [["--session", "x", "--dch", "s1", "--cwd", proj]])
        check("named spawn: --ls-json memory_dir [%r]" % row("s1").get(
            "memory_dir"), row("s1").get("memory_dir") == mem)
        ci = json.loads(run("--cmd", "s1").stdout or "{}")
        check("named spawn: --cmd argv clean [%r]" % ci.get("argv"),
              "--settings" not in flat(ci.get("argv")))

        # --- an unnamed claude: no call ------------------------------------
        r, got = spawn("u1")
        check("unnamed: no call, no flag [got=%r]" % got,
              got == [] and calls() == [] and "memory_dir" not in row("u1"))

        # --- a relaunch recomputes, no doubled flags, record clean ----------
        sid = sid_of("s1")
        r, got, fin = restart("s1")
        c = calls()
        rcheck("relaunch: one --settings, after the token [got=%r out=%r "
              "err=%r]" % (got, r.stdout, r.stderr),
              lambda: (got == ["--settings", J, "--resume", sid, "--name", "x"]))
        rcheck("relaunch: recomputed (one call) [%r]" % c,
              lambda: (c == [["--session", "x", "--dch", "s1", "--cwd", proj]]))
        r, got, fin = restart("s1")
        calls()
        rcheck("second relaunch: still one --settings [got=%r]" % got,
              lambda: (got is not None and got.count("--settings") == 1))
        ci = json.loads(run("--cmd", "s1").stdout or "{}")
        time.sleep(1)
        rec = recorded("s1")
        rcheck("relaunch: --cmd, History argv and launch clean [%r %r]" %
              (ci.get("argv"), rec.get("agent")),
              lambda: (rec and "autoMemoryDirectory" not in flat(ci.get("argv")) and
              "autoMemoryDirectory" not in flat(rec.get("argv")) and
              "autoMemoryDirectory" not in flat(
                  (rec.get("agent") or {}).get("launch")) and
              (rec.get("agent") or {}).get("launch")))
        rcheck("relaunch: --ls-json memory_dir kept",
              lambda: (row("s1").get("memory_dir") == mem))

        # --- a rename between launches: the new name ------------------------
        with open(os.path.join(fc, "u1.ctl"), "w") as f:
            json.dump({"peer": {"name": "renamed", "nameSource": "user"}}, f)
        sid = sid_of("u1")
        time.sleep(1)
        r, got, fin = restart("u1")
        c = calls()
        rcheck("rename: the relaunch takes the new name [%r got=%r]" %
              (c, got), lambda: (c == [["--session", "renamed", "--dch", "u1",
                               "--cwd", proj]] and
              got == ["--settings", J, "--resume", sid]))
        with open(os.path.join(fc, "u1.ctl"), "w") as f:
            json.dump({"peer": {"name": "auto", "nameSource": "derived"}}, f)
        time.sleep(1)
        r, got, fin = restart("u1")
        rcheck("derived name: no call, no flag [got=%r]" % got,
              lambda: (calls() == [] and got == ["--resume", sid] and
              "memory_dir" not in row("u1")))
        with open(os.path.join(fc, "u1.ctl"), "w") as f:
            json.dump({"peer": {"name": "Ready check",
                                "nameSource": "auto"}}, f)
        time.sleep(1)
        r, got, fin = restart("u1")
        rcheck("a title Claude made (auto): no call, no flag [got=%r]" % got,
              lambda: (row("u1").get("harness_source") == "auto" and
              calls() == [] and got == ["--resume", sid] and
              "memory_dir" not in row("u1")))
        run("-k", "u1", timeout=30)

        # --- inline JSON merged, the user's key wins, a file skipped --------
        r, got = spawn("j1", "--settings", '{"a": 1}', "--name", "j")
        calls()
        check("inline --settings merged [got=%r]" % got,
              got == ["--settings", '{"a": 1,"autoMemoryDirectory":%s}' %
                      json.dumps(mem), "--name", "j"])
        r, got = spawn("j2", '--settings={}', "-n", "j")
        calls()
        check("--settings={} merged [got=%r]" % got,
              got == ['--settings={"autoMemoryDirectory":%s}' %
                      json.dumps(mem), "-n", "j"])
        mine = '{"autoMemoryDirectory":"/mine"}'
        r, got = spawn("j3", "--settings", mine, "--name", "j")
        calls()
        check("the user's own key wins [got=%r]" % got,
              got == ["--settings", mine, "--name", "j"] and
              "memory_dir" not in row("j3"))
        sf = os.path.join(tmp, "s.json")
        open(sf, "w").write("{}")
        r, got = spawn("j4", "--settings", sf, "--name", "j")
        calls()
        check("a file --settings: skipped [got=%r]" % got,
              got == ["--settings", sf, "--name", "j"] and
              "memory_dir" not in row("j4"))
        r, got, fin = restart("j4")
        rcheck("a file --settings: memory_warn on the relaunch [%r]" % fin,
              lambda: ("not injected" in fin.get("memory_warn", "") and
              got.count("--settings") == 1))
        r, got, fin = restart("j1")
        rcheck("merged relaunch: one key, History clean [got=%r]" % got,
              lambda: (flat(got).count("autoMemoryDirectory") == 1 and
              "autoMemoryDirectory" not in flat(recorded("j1").get("argv"))))
        for n in ("j1", "j2", "j3", "j4"):
            run("-k", n, timeout=30)

        # --- failures: the launch goes on without it, the warning said -----
        rows = [("fail", "exit 1"), ("sleep", "stopped early"),
                ("rel", "not an absolute path"),
                ("link", "not an absolute path"),
                ("file", "not an absolute path"),
                ("nul", "not an absolute path"),   # #826 NIT-XI69
                ("long", "(too long"), ("huge", "lines skipped")]  # #829
        try:    # #826 LOW-XI67: a folder name that is not UTF-8
            os.mkdir(os.path.join(os.fsencode(hk), b"bad\xff"))
            rows.append(("badutf8", "not valid UTF-8"))
        except OSError as e:    # macOS APFS: EILSEQ
            print("  skip badutf8 (cannot make the folder: %s)" % e)
        for m, want in rows:
            mode(m)
            t0 = time.time()
            r, got = spawn("f" + m, "--name", "f")
            dt = time.time() - t0
            check("%s: spawned without the flag [got=%r rc=%d %.1fs]" %
                  (m, got, r.returncode, dt), got == ["--name", "f"] and
                  r.returncode == 0 and "memory_dir" not in row("f" + m))
            r, got, fin = restart("f" + m)
            rcheck("%s: the relaunch goes on, memory_warn [%r]" % (m, fin),
                  lambda: (fin.get("result") == "ok" and
                  want in fin.get("memory_warn", "") and
                  "--settings" not in got))
            run("-k", "f" + m, timeout=30)
        mode("empty")
        r, got = spawn("fe", "--name", "f")
        check("an empty answer: no flag, no warning [got=%r]" % got,
              got == ["--name", "f"])
        r, got, fin = restart("fe")
        rcheck("an empty answer: no memory_warn [%r]" % fin,
              lambda: (fin.get("result") == "ok" and "memory_warn" not in fin))
        run("-k", "fe", timeout=30)
        mode("ok")
        calls()

        # --- --revive: the recorded explicit name ---------------------------
        def kill_rv():
            """-k, then its master gone: it writes rv's record as it ends"""
            run("-k", "rv", timeout=30)
            m = "--master-of " + os.path.join(sockdir, "rv.sock")
            until(lambda: m not in subprocess.run(
                ["ps", "-axww", "-o", "command="], capture_output=True,
                text=True, errors="replace").stdout, 15)

        rsid, now = str(uuid.uuid4()), int(time.time())
        rec = dict(name="rv", sock_dir=sockdir, alias="", cwd=proj,
                   argv=[claude], started=now - 900, updated=now - 30, end="",
                   agent=dict(kind="claude", session_id=rsid, name="named",
                              name_source="user", cwd=proj,
                              launch=[claude]))
        os.makedirs(recdir, mode=0o700, exist_ok=True)
        with open(os.path.join(recdir, "rv.json"), "w") as f:
            f.write(json.dumps(rec) + "\n")
        r = run("--revive", "rv", "--no-message", "--json")
        got = until(lambda: starts("rv"), 15)
        c = calls()
        check("revive: the recorded name, the flag [got=%r calls=%r out=%r]"
              % (got, c, r.stdout), got and
              got[-1] == ["--settings", J, "--resume", rsid] and
              c == [["--session", "named", "--dch", "rv", "--cwd", proj]] and
              row("rv").get("memory_dir") == mem)
        kill_rv()
        for src in ("auto", "derived"):
            asid, was = str(uuid.uuid4()), len(starts("rv"))
            with open(os.path.join(recdir, "rv.json"), "w") as f:
                f.write(json.dumps(dict(rec, agent=dict(
                    rec["agent"], session_id=asid, name="Ready check",
                    name_source=src))) + "\n")
            r = run("--revive", "rv", "--no-message", "--json")
            got = until(lambda: len(starts("rv")) > was and starts("rv"), 15)
            c = calls()
            check("revive: a recorded %s title: no call, no flag [got=%r "
                  "calls=%r out=%r]" % (src, got, c, r.stdout),
                  got and got[-1] == ["--resume", asid] and c == [])
            kill_rv()
        mode("fail")
        rsid = str(uuid.uuid4())
        rec["agent"]["session_id"] = rsid
        with open(os.path.join(recdir, "rv.json"), "w") as f:
            f.write(json.dumps(rec) + "\n")
        r = run("--revive", "rv", "--no-message", "--json")
        fin = [json.loads(l) for l in r.stdout.splitlines() if '"result"' in l]
        got = until(lambda: starts("rv")[-1:] == [["--resume", rsid]] and
                    starts("rv"), 15)
        check("revive: a failing command, memory_warn [%r got=%r]" %
              (fin, got), fin and "exit 1" in fin[-1].get("memory_warn", "")
              and got and got[-1] == ["--resume", rsid])
        kill_rv()
        # --- #827: a Claude typed into a revived shell: its folder goes
        # with it when it exits (the shell stays) ---------------------------
        tsid = str(uuid.uuid4())
        rec = dict(name="ty", sock_dir=sockdir, alias="", cwd=proj,
                   argv=["/bin/sh"], started=now - 900, updated=now - 30,
                   end="", agent=dict(kind="claude", session_id=tsid,
                                      name="named", name_source="user",
                                      cwd=proj, launch=[claude]))
        with open(os.path.join(recdir, "ty.json"), "w") as f:
            f.write(json.dumps(rec) + "\n")
        mode("ok")
        r = run("--revive", "ty", "--no-message", "--json")
        got = until(lambda: starts("ty"), 20)
        rcheck("typed into a shell: the flag typed, memory_dir shown "
               "[got=%r out=%r]" % (got, r.stdout),
               lambda: got and "--settings" in got[-1] and
               until(lambda: row("ty").get("memory_dir") == mem, 10))
        def updated():
            try:
                with open(os.path.join(recdir, "ty.json")) as fh:
                    return json.loads(fh.read()).get("updated", 0)
            except (OSError, ValueError):
                return 0

        painted = seen = None
        if got and not lite:
            painted = until(lambda: "auto mode on" in
                            run("--read", "ty").stdout, 15)
            # the master clears only a Claude its record tick has seen
            # (rec_probe): /exit right after the paint can beat the tick
            # (every CI run on Linux did), so wait for a record written
            # in a later second than the paint, after its probe
            t = int(time.time()) + 1
            seen = until(lambda: updated() >= t, 10)
            run("--send", "ty", "\x15/exit\r")

        def ty_gone():
            if until(lambda: "memory_dir" not in row("ty") and
                     row("ty").get("name") == "ty", 20):
                return True
            try:
                with open(os.path.join(fc, "ty.log")) as fh:
                    evs = [json.loads(l).get("ev") for l in fh]
            except (OSError, ValueError):
                evs = []
            scr = run("--read", "ty").stdout.replace(tmp, "<tmp>")
            print("    painted=%r tick_after=%r fake_exit=%r row=%r\n"
                  "    screen tail=%r" % (bool(painted), bool(seen),
                                          "exit" in evs, row("ty"),
                                          scr.rstrip()[-400:]))
            return False
        rcheck("typed Claude exited: no memory_dir left", ty_gone)
        run("-k", "ty", timeout=30)
        # --- #830: the same across a live master restart (the new master
        # re-reads the folder from .memdir and must still clear it) ---------
        tsid = str(uuid.uuid4())
        rec["name"] = "tr"
        rec["agent"]["session_id"] = tsid
        with open(os.path.join(recdir, "tr.json"), "w") as f:
            f.write(json.dumps(rec) + "\n")
        r = run("--revive", "tr", "--no-message", "--json")
        got = until(lambda: starts("tr"), 20)
        rcheck("typed, then a live restart: memory_dir shown [got=%r]" % got,
               lambda: got and until(
                   lambda: row("tr").get("memory_dir") == mem, 10))
        v0 = row("tr").get("version")
        rr = run("--restart", "tr", timeout=60)
        up = until(lambda: row("tr").get("memory_dir") == mem, 20)
        rcheck("live restart keeps memory_dir [rc=%r err=%r row=%r]" %
               (rr.returncode, rr.stderr, row("tr")), lambda: up)

        def updated_tr():
            try:
                with open(os.path.join(recdir, "tr.json")) as fh:
                    return json.loads(fh.read()).get("updated", 0)
            except (OSError, ValueError):
                return 0

        seen = None
        if got and up and not lite:
            until(lambda: "auto mode on" in run("--read", "tr").stdout, 15)
            t = int(time.time()) + 1
            seen = until(lambda: updated_tr() >= t, 10)
            run("--send", "tr", "\x15/exit\r")

        def tr_gone():
            if until(lambda: "memory_dir" not in row("tr") and
                     row("tr").get("name") == "tr", 20):
                return True
            print("    tick_after=%r row=%r ver0=%r screen tail=%r" %
                  (bool(seen), row("tr"), v0,
                   run("--read", "tr").stdout.replace(tmp, "<tmp>")
                   .rstrip()[-400:]))
            return False
        rcheck("typed Claude exited after a live restart: no memory_dir "
               "left", tr_gone)
        run("-k", "tr", timeout=30)
        # a spawned Claude (the child IS the Claude) is never cleared by
        # a live restart, however many record ticks follow
        r, got = spawn("sp", "--name", "x")
        rcheck("spawned Claude: memory_dir shown [got=%r]" % got,
               lambda: until(lambda: row("sp").get("memory_dir") == mem, 10))
        run("--restart", "sp", timeout=60)
        t = int(time.time()) + 1
        until(lambda: recorded("sp").get("updated", 0) >= t, 10)
        time.sleep(1.5)
        rcheck("spawned Claude: memory_dir kept across a live restart "
               "[row=%r]" % row("sp"),
               lambda: row("sp").get("memory_dir") == mem)
        run("-k", "sp", timeout=30)
    except Exception:
        traceback.print_exc()
        fails[0] += 1
    finally:
        for s in os.listdir(sockdir) if os.path.isdir(sockdir) else []:
            if s.endswith(".sock"):
                run("-k", s[:-5], timeout=30)
        shutil.rmtree(tmp, ignore_errors=True)
    print("%s: %d failed" % (os.path.basename(__file__), fails[0]))
    return 1 if fails[0] else 0


if __name__ == "__main__":
    sys.exit(main())
