"""#1002: what a session spawned with --block is left out of, and what not.

It runs no agent and its screen is not read, so its master keeps no X-ray ring
and counts no questions or schedules, and the verbs for agents pass it by.

  X  X-ray: no ring, also after a live --restart, and after one whose .block
     is gone; the ordinary twin keeps its rows through both.
  Q  The questions pass runs for the twin and never for the block; a count an
     older master left shows nothing. No schedules count either.
  A  --restart --all upgrades its master as any: same program, its marker and
     its last report stay. --say --all, and --say by name, type nothing, even
     with a Claude below it. --interrupt: no_agent. --stop --all leaves it
     running, --stop by name ends it.
  K  -kl ends it with the rest.
  R  --revive --all brings it back a block: type, title and beside.

Each --all verb takes every session of the runtime dir, so the steps go one
after another. Programs: sh scripts and tests/fake_claude.py. HOME, the config,
the runtime and the state dir are temporary. On dch-lite (no mirror) no session
has a ring and --say types nowhere: the twins' rows for these are skipped.

Run:  python3 tests/block_session_test.py        (uses ./dch)
"""
import isolate  # noqa: F401  first (#930)
import json, os, shutil, signal, stat, subprocess, sys, tempfile, time

HERE = os.path.dirname(os.path.abspath(__file__))
DCH = os.path.abspath(os.environ.get("DCH", os.path.join(HERE, "..", "dch")))
MARK = {"type": "review", "title": "PR 304 \u2713", "beside": "ord"}
MARK_ARGS = ["--block", "review", "--block-title", MARK["title"],
             "--block-beside", "ord"]
ROWS = ('i=0; while [ $i -lt 90 ]; do echo "row $i"; i=$((i+1)); done; '
        'exec cat')
TICK = 300
fails = [0]


def check(msg, cond):
    print("  %s %s" % ("ok  " if cond else "FAIL", msg), flush=True)
    if not cond:
        fails[0] += 1


def run(*args, timeout=60, **env):
    args = [DCH] + list(args)
    try:
        return subprocess.run(args, capture_output=True, text=True,
                              stdin=subprocess.DEVNULL, timeout=timeout,
                              env=dict(os.environ, **env))
    except subprocess.TimeoutExpired:
        return subprocess.CompletedProcess(args, 124, "", "timed out")


def until(fn, timeout=15.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        v = fn()
        if v:
            return v
        time.sleep(0.05)
    return fn()


def slurp(p):
    try:
        with open(p, encoding="utf-8") as f:
            return f.read()
    except OSError:
        return ""


def objs(text):
    out = []
    for l in text.splitlines():
        try:
            out.append(json.loads(l))
        except ValueError:
            pass
    return out


def main():
    if not os.access(DCH, os.X_OK):
        print("FAIL: dch not executable at", DCH)
        return 1
    tmp = os.path.realpath(tempfile.mkdtemp(prefix="dchbv", dir=os.environ.get(
        "DCH_TEST_TMP", "/tmp")))
    home, state, fc, bindir = (os.path.join(tmp, d) for d in (
        "home", "state", "fc", "bin"))
    for d in (home, state, fc, bindir):
        os.makedirs(d, mode=0o700)
    os.makedirs(os.path.join(home, ".claude", "sessions"), mode=0o700)
    claude = os.path.join(bindir, "claude")
    shutil.copy(os.path.join(HERE, "fake_claude.py"), claude)
    os.chmod(claude, os.stat(claude).st_mode | stat.S_IXUSR)
    for k in list(os.environ):
        if k.startswith(("CLAUDE", "CODEX", "DCH_", "Malloc")):
            del os.environ[k]
    config = os.path.join(tmp, "config")
    qcmd = os.path.join(bindir, "questions")
    with open(qcmd, "w") as f:
        f.write("#!/bin/sh\necho '{\"id\":\"Q1\",\"title\":\"open\","
                "\"status\":\"pending\",\"label\":\"OPEN\"}'\n")
    os.chmod(qcmd, 0o755)
    with open(config, "w") as f:
        f.write("questions_command = %s\n" % qcmd)
    os.environ.update(HOME=home, XDG_RUNTIME_DIR=tmp, XDG_STATE_HOME=state,
                      XDG_CONFIG_HOME=os.path.join(tmp, "conf"),
                      TERM="xterm-256color", DCH_CONFIG=config,
                      DCH_NO_REMOTE="1", DCH_NO_GITHUB="1", DCH_LOGIN_ENV="0",
                      DCH_RECORD_MS="200", DCH_QUESTIONS_TICK_MS=str(TICK),
                      DCH_AGENT_TIMEOUT_MS="8000", FAKE_CLAUDE_DIR=fc,
                      PATH=bindir + os.pathsep + os.environ["PATH"])
    sockdir = os.path.join(tmp, "dch-%d" % os.getuid())
    recdir = os.path.join(state, "dch", "sessions", sockdir.replace("/", "-"))
    os.chdir(tmp)

    def path(n, ext=""):
        return os.path.join(sockdir, n + ".sock" + ext)

    def spawn(n, *cmd, mark=()):
        r = run("--spawn", n, "--size", "100x30", *mark, "--", *cmd)
        if r.returncode:
            check("%s spawned (rc %d, %s)" % (n, r.returncode, r.stderr), False)

    def row(n):
        try:
            return {r["name"]: r for r in json.loads(
                run("--ls-json").stdout)}.get(n, {})
        except ValueError:
            return {}

    def pid(n):
        return (objs(run("--cmd", n).stdout) or [{}])[0].get("pid")

    def xray(n):
        x = (objs(run("--xray", n, "--json").stdout) or [{}])[0]
        return x.get("corpus"), x.get("reason"), x.get("lines")

    def master(n):
        for l in subprocess.run(["ps", "-axww", "-o", "pid=,command="],
                                capture_output=True, text=True,
                                errors="replace").stdout.splitlines():
            if "--master-of %s " % path(n) in l:
                return int(l.split()[0])
        return 0

    def results(r):
        """{name: (result, reason)} of a verb's --json lines."""
        return {o["name"]: (o["result"], o.get("reason"))
                for o in objs(r.stdout) if "result" in o}

    def turns(n):
        return [e["text"] for e in objs(slurp(os.path.join(fc, n + ".log")))
                if e["ev"] in ("turn", "line", "paste", "key")
                and e.get("text")]

    mirror = run("--build").stdout.strip() != "lite"
    if not mirror:
        print("  skip: dch-lite has no terminal mirror: no ring, no --say")
    try:
        # --- X -----------------------------------------------------------
        spawn("ord", "sh", "-c", ROWS)
        spawn("blk", "sh", "-c", ROWS, mark=MARK_ARGS)
        none = ("none", "off" if mirror else "lite", None)

        def rings(what):
            if mirror:
                x = until(lambda: (lambda v: v if (v[2] or 0) >= 90 else None)(
                    xray("ord"))) or xray("ord")
                check("X %s: the ordinary twin has its rows %r" % (what, x),
                      x[0] == "shell" and (x[2] or 0) >= 90)
                until(lambda: "row 89" in run("--read", "blk").stdout)
            x = xray("blk")
            check("X %s: the block has no ring %r" % (what, x), x == none)
        rings("spawned")
        if mirror:
            check("X ... its screen is still there for --read",
                  "row 89" in run("--read", "blk").stdout)
        rc = [run("--restart", n).returncode for n in ("ord", "blk")]
        rings("a live --restart (rc %r)" % rc)
        run("--send", "blk", "".join("more %d\r" % i for i in range(60)))
        until(lambda: '"block"' in slurp(os.path.join(recdir, "blk.json")))
        os.unlink(path("blk", ".block"))
        rc = [run("--restart", n).returncode for n in ("ord", "blk")]
        rings("a live --restart with .block gone (rc %r)" % rc)
        check("X ... marked again from its record (%r)" % row("blk").get(
            "block"), row("blk").get("block") == MARK)

        # --- Q -----------------------------------------------------------
        def count(n):
            return slurp(path(n, ".questions")).strip()
        got = until(lambda: count("ord") == "1" and
                    row("ord").get("questions") == 1)
        # the twin's count again, three times over: as many ticks of the block
        for _ in range(3):
            if got and os.path.exists(path("ord", ".questions")):
                os.unlink(path("ord", ".questions"))
            got = got and until(lambda: count("ord") == "1")
        check("Q the twin's questions are counted, tick after tick", got)
        left = [e for e in (".questions", ".questions.json", ".schedules")
                if os.path.exists(path("blk", e))]
        check("Q the block's master counted nothing %r" % left, not left)
        for e in (".questions", ".schedules"):
            with open(path("blk", e), "w") as f:
                f.write("7\n")
            with open(path("ord", e), "w") as f:
                f.write("7\n")
        o, b = row("ord"), row("blk")
        check("Q counts an older master left: no questions or schedules key "
              "for the block, both for the twin %r" % [
                  [r.get(k, "absent") for k in ("questions", "schedules")]
                  for r in (b, o)],
              b.get("block") == MARK and "questions" not in b and
              "schedules" not in b and "questions" in o and "schedules" in o)

        # --- A -----------------------------------------------------------
        run("--report", "blk", "blocked")
        was = [(pid(n), master(n)) for n in ("ord", "blk")]
        cur = slurp(path("blk", ".ver"))
        for n in ("ord", "blk"):
            with open(path(n, ".ver"), "w") as f:
                f.write("1.0.0")
        r = run("--restart", "--all")
        vers = [slurp(path(n, ".ver")) for n in ("ord", "blk")]
        b = row("blk")
        check("A --restart --all upgrades its master as the twin's, the same "
              "programs (rc %d, %r)" % (r.returncode, vers),
              r.returncode == 0 and cur and vers == [cur, cur] and
              all(x and y for x, y in was) and
              was == [(pid(n), master(n)) for n in ("ord", "blk")])
        check("A ... its marker and its last report stay (%r, %r)" % (
            b.get("block"), b.get("state")),
            b.get("block") == MARK and b.get("state") == "blocked" and
            b.get("state_source") == "report")
        spawn("cord", "claude")
        spawn("cblk", "claude", mark=["--block", "app"])
        up = until(lambda: all(row(n).get("agent") == "claude"
                               for n in ("cord", "cblk")))
        check("A a Claude runs in an ordinary session and below a block", up)
        if mirror:
            until(lambda: all("\u276f" in run("--read", n).stdout
                              for n in ("cord", "cblk")))
        r = results(run("--say", "--all", "--json", "--", "hello all"))
        no = ("skipped", "not_claude")
        check("A --say --all: not_claude for both blocks and for the shell %r"
              % r, r.get("blk") == r.get("cblk") == r.get("ord") == no)
        if mirror:
            check("A ... sent to the ordinary session's Claude %r %r" % (
                r.get("cord"), turns("cord")),
                  r.get("cord", ("",))[0] == "ok" and
                  until(lambda: "hello all" in turns("cord")))
        r = results(run("--say", "cblk", "--json", "--", "hello you"))
        check("A --say by name says it too %r" % r, r == {"cblk": no})
        check("A ... and nothing was typed %r" % turns("cblk"),
              not turns("cblk"))
        r = run("--interrupt", "blk", "--json")
        o = (objs(r.stdout) or [{}])[0]
        check("A --interrupt: nothing to interrupt (rc %d, %r)" % (
            r.returncode, o), r.returncode == 3 and
            o.get("why") == ("no_agent" if mirror else "no_screen"))
        keep = {n: (pid(n), master(n)) for n in ("blk", "cblk")}
        q = run("--stop", "--all", "--json", timeout=90)
        r = results(q)
        check("A --stop --all passes both blocks by and ends the shell "
              "(rc %d, %r)" % (q.returncode, r),
              r.get("blk") == r.get("cblk") == no and
              r.get("ord", ("",))[0] == "ok" and not os.path.exists(
                  path("ord")))
        if mirror:
            check("A ... and the ordinary session's Claude",
                  r.get("cord", ("",))[0] == "ok")
        check("A ... the blocks run on, nothing typed %r" % keep,
              all(x and y for x, y in keep.values()) and
              keep == {n: (pid(n), master(n)) for n in keep} and
              not turns("cblk"))
        r = results(run("--stop", "blk", "--json"))
        check("A --stop by name ends it, as any session without an agent %r" %
              r, r.get("blk", ("",))[0] == "ok" and
              until(lambda: not master("blk")))

        # --- K -----------------------------------------------------------
        spawn("blk", "sh", "-c", "exec sleep 300", mark=MARK_ARGS)
        spawn("ord", "sh", "-c", "exec sleep 300")
        names = [f[:-5] for f in os.listdir(sockdir) if f.endswith(".sock")]
        r = run("-kl")
        left = until(lambda: not [n for n in names if master(n)] and
                     not [f for f in os.listdir(sockdir) if f.startswith(
                         ("blk.", "cblk."))])
        check("K -kl ends the blocks with the rest, no file of theirs left (rc %d)"
              % r.returncode, r.returncode == 0 and left and
              {"blk", "cblk", "ord"} <= set(names))

        # --- R -----------------------------------------------------------
        spawn("blk", "sh", "-c", ROWS, mark=MARK_ARGS)
        spawn("ord", "sh", "-c", ROWS)
        for n in ("blk", "ord"):
            p = os.path.join(recdir, n + ".json")
            until(lambda: '"argv"' in slurp(p))
            m = master(n)
            if m:
                os.kill(m, signal.SIGKILL)
                until(lambda: not master(n))
            rec = json.loads(slurp(p))      # --all takes sessions of 5 min
            rec.update(started=int(time.time()) - 900,
                       updated=int(time.time()) - 30)
            with open(p, "w", encoding="utf-8") as f:
                f.write(json.dumps(rec, separators=(",", ":"),
                                   ensure_ascii=False) + "\n")
        r = run("--revive", "--all", "--no-message", "--json")
        o, b = row("ord"), row("blk")
        check("R --revive --all: a block again with its type, title and "
              "beside, the twin none (rc %d, %r, %r)" % (
                  r.returncode, b.get("block"), o.get("block", "absent")),
              r.returncode == 0 and b.get("block") == MARK and
              o.get("block", 0) is None)
        rings("revived")
    finally:
        run("-kl")
        shutil.rmtree(tmp, ignore_errors=True)
    print("FAIL: %d" % fails[0] if fails[0] else "all checks passed")
    return 1 if fails[0] else 0


if __name__ == "__main__":
    sys.exit(main())
