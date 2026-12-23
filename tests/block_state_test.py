"""#927: a session spawned with --block is an app, not an agent or a shell: its
state is what --report said last, else idle, and never what it shows.

  A  What a block shows says nothing: a permission prompt, a folder-trust
     prompt, an agent panel and constant output all read idle, while an
     ordinary twin of each reads as before. --ls-json, --status, --wait and the
     picker agree on each report. A block is not an agent: --say types nothing.
  B  A report goes with the program that made it: gone after a respawn, after
     a hold it was made in, after -k and --revive, after a killed master and a
     --revive or a new session of that name.
  C  The marker stays across a live --restart, a respawn, --revive and
     --revive --all, and is not handed to the next session revived.
  D  The sidecar: a deleted .block comes back, one that is broken, too large or
     no plain file means an ordinary session; none is left by -k, also after
     a killed master, or by a program that ends.
  E  --spawn refuses a bad marker with exit 2 and starts nothing.
  F  The program never sees the marker's environment variable, and one in the
     caller's environment marks nothing.

The programs are sh scripts, no agent. HOME, the config, the runtime and the
state dir are temporary. On dch-lite (no mirror) the screen's twins and the
picker are skipped.

Run:  python3 tests/block_state_test.py        (uses ./dch)
"""
import isolate  # noqa: F401  first (#930)
import json, os, shutil, signal, subprocess, sys, tempfile, threading, time
import traceback
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
DCH = os.path.abspath(os.environ.get("DCH", os.path.join(HERE, "..", "dch")))
TITLE = 'PR "304" \\ caf\u00e9 \u2713 \U0001f600'
MARK = {"type": "review", "title": TITLE, "beside": "dch-1"}
MARK_ARGS = ["--block", "review", "--block-title", TITLE,
             "--block-beside", "dch-1"]
PERM = [" Bash command", "", "   rm -rf build", "", " Do you want to proceed?",
        " \u276f 1. Yes", "   2. No", "", " Esc to cancel \u00b7 Tab to amend"]
TRUST = [" Trust this folder?", "", " /tmp/x", "", " \u276f No, exit",
         "   Yes, I trust this folder", "",
         " Enter to confirm \u00b7 Esc to cancel"]
PANEL = ["\u23fa main", "\u25ef general-purpose  count the files",
         "\u25ef general-purpose  read the notes"]
BUSY = "while :; do echo x; sleep 0.3; done"


def run(*args, timeout=30, **env):
    args = [DCH] + list(args)
    try:
        return subprocess.run(args, capture_output=True, text=True,
                              stdin=subprocess.DEVNULL, timeout=timeout,
                              env=dict(os.environ, **env))
    except subprocess.TimeoutExpired:
        return subprocess.CompletedProcess(args, 124, "", "timed out")


def until(fn, timeout=10.0):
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
        return None


def main():
    if not os.access(DCH, os.X_OK):
        print("FAIL: dch not executable at", DCH)
        return 1
    tmp = os.path.realpath(tempfile.mkdtemp(prefix="dchbs", dir=os.environ.get(
        "DCH_TEST_TMP", "/tmp")))
    home, conf, state = (os.path.join(tmp, d) for d in (
        "home", "conf", "state"))
    for d in (home, conf, state):
        os.makedirs(d, mode=0o700)
    for k in list(os.environ):
        if k.startswith(("CLAUDE", "CODEX", "DCH_", "Malloc")):
            del os.environ[k]
    os.environ.update(HOME=home, XDG_RUNTIME_DIR=tmp, XDG_STATE_HOME=state,
                      XDG_CONFIG_HOME=conf, TERM="xterm-256color",
                      DCH_CONFIG=os.path.join(tmp, "config"),
                      DCH_NO_REMOTE="1", DCH_NO_GITHUB="1", DCH_LOGIN_ENV="0",
                      DCH_RECORD_MS="200")
    sockdir = os.path.join(tmp, "dch-%d" % os.getuid())
    recdir = os.path.join(state, "dch", "sessions", sockdir.replace("/", "-"))
    os.chdir(tmp)
    fails, lock = [0], threading.Lock()

    def check(msg, cond):
        with lock:
            print("  %s %s" % ("ok  " if cond else "FAIL", msg), flush=True)
            if not cond:
                fails[0] += 1

    def path(n, ext=""):
        return os.path.join(sockdir, n + ".sock" + ext)

    def spawn(n, script, *args, mark=(), **env):
        """`script` under sh, args its $1...; the caller's cwd is tmp."""
        r = run("--spawn", n, "--size", "100x30", *mark, "--", "sh", "-c",
                script, "sh", *args, **env)
        if r.returncode:
            check("%s spawned (rc %d, %s)" % (n, r.returncode,
                                             r.stderr.strip()), False)

    def rows():
        try:
            return {r["name"]: r for r in json.loads(run("--ls-json").stdout)}
        except ValueError:
            return {}

    def row(n):
        return rows().get(n, {})

    def cmd(n):
        try:
            return json.loads(run("--cmd", n).stdout)
        except ValueError:
            return {}

    def is_block(r, st="idle", mark=MARK):
        """The whole of what a block's row says about its state."""
        return (r.get("block") == mark and r.get("state") == st and
                r.get("state_source") == "report" and "prompt" not in r and
                all(k in r and r[k] is None
                    for k in ("state_reason", "relaunch")) and
                r.get("agents") == 0)

    def told(r):
        return {k: r.get(k, "absent") for k in (
            "state", "state_source", "state_reason", "prompt", "relaunch",
            "agents", "block")}

    def master(n):
        out = subprocess.run(["ps", "-axww", "-o", "pid=,command="],
                             capture_output=True, text=True,
                             errors="replace").stdout
        for l in out.splitlines():
            if "--master-of %s " % path(n) in l:
                return int(l.split()[0])
        return 0

    def crash(n):
        """SIGKILL the session's master, once its record is on disk."""
        until(lambda: slurp(os.path.join(recdir, n + ".json")))
        m = master(n)
        if m:
            os.kill(m, signal.SIGKILL)
        return m and until(lambda: not master(n))

    def record(n):
        return json.loads(slurp(os.path.join(recdir, n + ".json")) or "{}")

    def swap(n, script, *args):
        """The next program in place of the running one, by a respawn."""
        old = cmd(n).get("pid")
        r = run("--respawn", n, "--", "sh", "-c", script, "sh", *args)
        if not old or r.returncode:
            return False
        os.kill(old, signal.SIGKILL)
        return until(lambda: cmd(n).get("pid") not in (None, old))

    def end(n):
        run("-k", n)
        return until(lambda: not os.path.exists(path(n)) and not master(n))

    def text(n, lines):
        p = os.path.join(tmp, n + ".txt")
        with open(p, "w", encoding="utf-8") as f:
            f.write("\n".join(lines))
        return p

    # it shows $1 and appends each line typed to it to $2
    SHOW = 'cat "$1"; exec cat >>"$2"'

    # --- A ---------------------------------------------------------------
    def a_screens():
        kinds = (("perm", PERM), ("trust", TRUST), ("panel", PANEL))
        for k, lines in kinds:
            # the ordinary twin sorts before the block: nothing it left
            # behind may show in the next row
            for n, mark in (("a%s0" % k, ()), ("a%s1" % k, MARK_ARGS)):
                spawn(n, SHOW, text(n, lines), os.path.join(tmp, n + ".in"),
                      mark=mark)
        if mirror:
            for k, lines in kinds:
                for n in ("a%s0" % k, "a%s1" % k):
                    if not until(lambda: lines[-1].strip() in
                                 run("--read", n).stdout):
                        check("A %s drew its screen" % n, False)
        rs = rows()
        for k, _ in kinds:
            r = rs.get("a%s1" % k, {})
            check("A a block that shows a %s: idle by report, no prompt, no "
                  "agents %r" % (k, told(r)), is_block(r))
        if mirror:
            r = [rs.get("a%s0" % k, {}) for k, _ in kinds]
            check("A ... the ordinary twins: blocked, blocked with its "
                  "prompt, 2 agents, block null %r" % [told(x) for x in r],
                  [x.get("state") for x in r[:2]] == ["blocked"] * 2 and
                  r[1].get("prompt") == "trust" and
                  r[2].get("agents") == 2 and
                  all("block" in x and x["block"] is None for x in r))
        # --say
        res = []
        for n in ("aperm0", "aperm1"):
            r = run("--say", n, "--json", "--", "hi")
            try:
                o = json.loads(r.stdout.splitlines()[-1])
            except (ValueError, IndexError):
                o = {}
            res.append((r.returncode, o.get("result"), o.get("reason")))
        check("A --say to a block that shows a prompt refuses as to any "
              "session without an agent %r" % res,
              res[0] == res[1] and res[1][1:] == ("skipped", "not_claude"))
        run("--send", "aperm1", "after\r")
        got = until(lambda: slurp(os.path.join(tmp, "aperm1.in")))
        check("A ... and nothing of it reached the program (%r)" % got,
              got == "after\n")
        if mirror:
            run("--spawn", "zpick", "--size", "160x40", "--", DCH, "-l")

            def line(n):
                return next((l for l in run("--read", "zpick").stdout
                             .splitlines() if n in l), "")
            until(lambda: line("apanel1") and line("aperm0"))
            ls = {n: line(n) for n in ("aperm0", "aperm1", "apanel0",
                                       "apanel1")}
            check("A the picker says it too: Needs input and Idle, 2 agents "
                  "and none %r" % ls,
                  "Needs input" in ls["aperm0"] and "Idle" in ls["aperm1"] and
                  "2" in ls["apanel0"].split() and "Idle" in ls["apanel1"] and
                  "2" not in ls["apanel1"].split())

    def a_output():
        spawn("aout0", BUSY)
        spawn("aout1", BUSY, mark=MARK_ARGS)
        spawn("atype", BUSY, mark=["--block", "x"])
        rs = until(lambda: (lambda x: x if (x.get("aout0", {}).get("state") ==
                                            "working") else None)(rows())) or {}
        r0, r1, r2 = (rs.get(n, {}) for n in ("aout0", "aout1", "atype"))
        check("A a block that prints all the time: idle %r" % told(r1),
              is_block(r1))
        check("A ... its ordinary twin: working by its output, block null %r" %
              told(r0), r0.get("state_source") == "output" and
              "block" in r0 and r0["block"] is None)
        check("A a type alone: title and beside are empty (%r)" %
              r2.get("block"),
              is_block(r2, mark={"type": "x", "title": "", "beside": ""}))
        for st in ("working", "blocked", "done", "idle", "clear"):
            want = "idle" if st == "clear" else st
            run("--report", "aout1", "working" if want == "idle" else "idle")
            run("--report", "aout1", st)
            r = row("aout1")
            s = run("--status", "aout1").stdout.strip()
            w = run("--wait", "aout1", "--state", want, "--timeout", "3000")
            check("A --report %s: %s for --ls-json, --status and --wait "
                  "(%r, %r, rc %d)" % (st, want, told(r), s, w.returncode),
                  is_block(r, want) and s == want and w.returncode == 0)
        run("--report", "aout1", "working")
        w = run("--wait", "aout1", "--state", "idle", "--timeout", "300")
        check("A --wait --state idle on a block that reports working times "
              "out (rc %d)" % w.returncode, w.returncode == 2)

    # --- B, C: one block through all of it -------------------------------
    def b_respawn():
        for n, mark in (("bres0", ()), ("bres1", MARK_ARGS)):
            spawn(n, "exec sleep 300", mark=mark)
            run("--report", n, "blocked")
        ok = [swap(n, "exec sleep 301") for n in ("bres0", "bres1")]
        rs = rows()
        r0, r1 = rs.get("bres0", {}), rs.get("bres1", {})
        check("B a respawn after a report: idle, marked, relaunch null while "
              "the program is silent %r" % told(r1), all(ok) and is_block(r1))
        check("B ... an ordinary session keeps its report and its relaunch "
              "word %r" % told(r0), r0.get("state") == "blocked" and
              r0.get("relaunch") == "relaunching")

        # a report made while no program runs
        n = "bres1"
        run("--report", n, "blocked")
        run("--respawn", n)
        r = row(n)
        check("B a respawn only armed: the report stands %r" % told(r),
              is_block(r, "blocked"))
        pid = cmd(n).get("pid")
        if pid:
            os.kill(pid, signal.SIGKILL)
        held = until(lambda: cmd(n).get("state") == "held")
        r = row(n)
        check("B held: idle, marked %r" % told(r), held and is_block(r))
        run("--report", n, "working")
        r = row(n)
        check("B ... a report during the hold is read %r" % told(r),
              is_block(r, "working"))
        run("--respawn", n, "--", "sleep", "302")
        up = until(lambda: cmd(n).get("pid"))
        r = row(n)
        check("B ... and gone once the next program runs %r" % told(r),
              up and is_block(r))

    def c_life():
        n = "clife"
        spawn(n, "exec sleep 300", mark=MARK_ARGS)
        run("--report", n, "blocked")
        pid = cmd(n).get("pid")
        rs = run("--restart", n)
        r = row(n)
        check("C a live --restart: marked, the report stands, same program "
              "(rc %d, %r)" % (rs.returncode, told(r)), rs.returncode == 0 and
              pid and cmd(n).get("pid") == pid and is_block(r, "blocked"))
        # "started" comes after a long argv in the record
        k = "clong"
        spawn(k, "exec sleep 300", "x" * 3000)
        was = until(lambda: record(k).get("started"))
        time.sleep(1.1)
        rs = run("--restart", k)
        upd = record(k).get("updated")
        until(lambda: record(k).get("updated") != upd, 3)
        now = record(k).get("started")
        check("C a live --restart keeps the start time of a session with a "
              "long command line (rc %d, %r, %r)" % (rs.returncode, was, now),
              rs.returncode == 0 and was and now == was)
        # the new image knows the marker itself, not only the file
        ok = swap(n, "exec sleep 301")
        r = row(n)
        check("C ... a respawn after it: marked, idle %r" % told(r),
              ok and is_block(r))
        rec = until(lambda: "sleep 301" in str(record(n).get("argv")) and
                    record(n)) or record(n)
        check("C ... and the history record has the marker (%r)" %
              rec.get("block"), rec.get("block") == MARK)

        gone = os.path.exists(path(n, ".block"))
        if gone:
            os.unlink(path(n, ".block"))
        rs = run("--restart", n)
        r = row(n)
        check("C a live --restart whose .block is gone: marked from the "
              "record, .block back (rc %d, %r)" % (rs.returncode, told(r)),
              gone and rs.returncode == 0 and is_block(r) and
              until(lambda: record(n).get("block") == MARK) and
              os.path.exists(path(n, ".block")))

        run("--report", n, "working")
        ok = end(n)
        left = [f for f in os.listdir(sockdir) if f.startswith(n + ".")]
        check("D -k leaves no .block and no other file (%r)" % left,
              ok and not left)
        rv = run("--revive", n, "--no-message", "--json")
        r = row(n)
        check("B -k and --revive: marked, idle (rc %d, %r)" % (
            rv.returncode, told(r)), rv.returncode == 0 and is_block(r))

        run("--report", n, "working")
        ok = crash(n)
        left = os.path.exists(path(n, ".state"))
        rv = run("--revive", n, "--no-message", "--json")
        r = row(n)
        check("B a killed master and --revive: marked, idle (left a report: "
              "%s, rc %d, %r)" % (left, rv.returncode, told(r)),
              ok and left and rv.returncode == 0 and is_block(r))

        run("--report", n, "working")
        ok = crash(n)
        left = os.path.exists(path(n, ".state"))
        spawn(n, "exec sleep 300", mark=["--block", "notes"])
        r = row(n)
        check("B a killed master and a new block of that name: idle, the new "
              "marker (left a report: %s, %r)" % (left, told(r)),
              ok and left and is_block(r, mark={"type": "notes", "title": "",
                                               "beside": ""}))
        ok = crash(n)
        left = os.path.exists(path(n, ".block"))
        spawn(n, BUSY)
        r = until(lambda: (lambda x: x if x.get("state") == "working"
                           else None)(row(n))) or row(n)
        check("D a killed block and an ordinary session of that name: "
              "ordinary, no .block (left one: %s, %r)" % (left, told(r)),
              ok and left and r.get("state") == "working" and
              r.get("block", 0) is None and
              not os.path.exists(path(n, ".block")))

    def c_all():
        big = "\U0001f600" * 120
        mark = {"type": "t" * 32, "title": big, "beside": ""}
        # an ordinary one on either side: the block comes before one of
        # them in whichever order --all takes them
        for n, m in (("call1", ()), ("call2", ["--block", "t" * 32,
                                               "--block-title", big]),
                     ("call3", ())):
            spawn(n, "exec sleep 300", mark=m)
        r = row("call2")
        check("E a type of 32 and a title of 120 non-ASCII characters pass",
              is_block(r, mark=mark))
        names = ("call1", "call2", "call3")
        ok = all([crash(n) for n in names])
        for i, n in enumerate(names):       # --all takes sessions of 5 min
            rec, now = record(n), int(time.time())
            rec.update(started=now - 900, updated=now - 30 + i)
            p = os.path.join(recdir, n + ".json")
            fd = os.open(p + ".t", os.O_WRONLY | os.O_CREAT | os.O_TRUNC,
                         0o600)
            with os.fdopen(fd, "w", encoding="utf-8") as f:
                f.write(json.dumps(rec, separators=(",", ":"),
                                   ensure_ascii=False) + "\n")
            os.rename(p + ".t", p)
        rv = run("--revive", "--all", "--no-message", "--json")
        rs = rows()
        r = [rs.get(n, {}) for n in names]
        check("C --revive --all: the block marked, the ordinary ones not "
              "(rc %d, %r)" % (rv.returncode, [
                  (x.get("block", "absent") or {}) and "marked" for x in r]),
              ok and rv.returncode == 0 and is_block(r[1], mark=mark) and
              all(x.get("block", 0) is None for x in (r[0], r[2])))

    # --- D ---------------------------------------------------------------
    def d_files():
        spawn("dheal", "exec sleep 300", mark=MARK_ARGS, DCH_HEAL_MS="300")
        if os.path.exists(path("dheal", ".block")):
            os.unlink(path("dheal", ".block"))
        back = until(lambda: is_block(row("dheal")), 5)
        check("D a deleted .block comes back", back)
        # its times stay young too, or a cleaner of old files takes it
        now = time.time()
        if back:
            os.utime(path("dheal", ".block"), (1, 1))
        check("D ... and the heal tick keeps its access time fresh", back and
              until(lambda: os.stat(path("dheal", ".block")).st_atime >
                    now - 60, 5))

        spawn("dexit", "exec sleep 300", mark=MARK_ARGS)
        spawn("dcrash", "exec sleep 300", mark=MARK_ARGS)
        had = [os.path.exists(path(n, ".block")) for n in ("dexit", "dcrash")]
        pid = cmd("dexit").get("pid")
        if pid:
            os.kill(pid, signal.SIGKILL)
        gone = pid and until(lambda: not os.path.exists(path("dexit")) and
                             not master("dexit"))
        check("D a program that ends takes its .block along",
              had[0] and gone and not os.path.exists(path("dexit", ".block")))
        ok = crash("dcrash") and os.path.exists(path("dcrash", ".block"))
        run("-k", "dcrash")
        check("D -k after a killed master leaves no .block",
              had[1] and ok and not os.path.exists(path("dcrash", ".block")))

        spawn("dfile", BUSY)
        until(lambda: row("dfile").get("state") == "working")
        good = json.dumps(MARK, ensure_ascii=False)
        side, other = path("dfile", ".block"), os.path.join(tmp, "good.block")
        with open(other, "w", encoding="utf-8") as f:
            f.write(good)

        def put(data):
            with open(side, "wb") as f:
                f.write(data)

        def bad(**kw):
            return json.dumps(dict(MARK, **kw), ensure_ascii=False).encode()

        for what, make in (
                ("empty", lambda: put(b"")),
                ("no JSON", lambda: put(b"review\n")),
                ("cut short", lambda: put(good.encode()[:-20])),
                ("without a type", lambda: put(b'{"title":"x"}')),
                ("with a bad type", lambda: put(bad(type="Re view"))),
                ("with a type of 33", lambda: put(bad(type="t" * 33))),
                ("with a control character in the title",
                 lambda: put(bad(title="a\x1b[31m"))),
                ("with a title of 121", lambda: put(bad(title="t" * 121))),
                ("with a bad beside", lambda: put(bad(beside="a/b"))),
                ("of over 4096 bytes",
                 lambda: put(good.encode() + b" " * 4096)),
                ("that is a symlink", lambda: os.symlink(other, side)),
                ("that is a fifo", lambda: os.mkfifo(side, 0o600)),
                ("that is a directory", lambda: os.mkdir(side))):
            make()
            r = row("dfile")
            check("D a .block %s: an ordinary session %r" % (what, (
                r.get("state"), r.get("state_source"),
                r.get("block", "absent"))), r.get("state") == "working" and
                r.get("state_source") == "output" and
                r.get("block", 0) is None)
            (os.rmdir if what.endswith("directory") else os.unlink)(side)
        put(good.encode())
        r = row("dfile")
        check("D ... the same file whole and plain: a block %r" % told(r),
              is_block(r))

    # --- E ---------------------------------------------------------------
    def e_refused():
        ran = os.path.join(tmp, "e.ran")
        tail = ["--", "sh", "-c", 'echo >>"$1"; exec sleep 300', "sh", ran]
        B = ["--block", "review"]
        T, S = B + ["--block-title"], B + ["--block-beside"]
        bad = []
        for i, (what, args) in enumerate((
                ("type Review", ["--block", "Review"]),
                ("type a_b", ["--block", "a_b"]),
                ("type with a space", ["--block", "a b"]),
                ("type non-ASCII", ["--block", "caf\u00e9"]),
                ("empty type", ["--block", ""]),
                ("type of 33", ["--block", "t" * 33]),
                ("empty title", T + [""]),
                ("title with a tab", T + ["a\tb"]),
                ("title with an escape", T + ["a\x1b[31mb"]),
                ("title with a bidi mark", T + ["a\u202eb"]),
                ("title not UTF-8", T + [b"a\xffb"]),
                ("title of 121", T + ["t" * 121]),
                ("title of 121 non-ASCII", T + ["\u00e9" * 121]),
                ("title without a type", ["--block-title", "x"]),
                ("beside without a type", ["--block-beside", "x"]),
                ("empty beside", S + [""]),
                ("beside a/b", S + ["a/b"]))):
            n = "eref%d" % i
            r = run("--spawn", n, *args, *tail)
            if r.returncode != 2 or os.path.exists(path(n)) or not r.stderr:
                bad.append((what, r.returncode, r.stderr[:80]))
        check("E --spawn with a bad marker: exit 2, no session %r" % bad,
              not bad)
        bad = []
        for what, args in (
                ("a type with no value", ["--spawn", "enov", "--block"]),
                ("--block alone", ["--block", "enov"]),
                ("--block before --spawn", B + ["--spawn", "enov"] + tail),
                ("--block with -n", ["-n", "enov"] + B + tail)):
            r = run(*args)
            if r.returncode != 2 or os.path.exists(path("enov")):
                bad.append((what, r.returncode, r.stderr[:80]))
        check("E --block without --spawn or a value: exit 2, no session %r" %
              bad, not bad)
        cfg = os.path.join(tmp, "remote.config")
        with open(cfg, "w") as f:       # refused at once, were it dialled
            f.write("remote_hosts = there=127.0.0.1:1\n")
        for args in (["--spawn", "there:eref"],
                     ["--host", "there", "--spawn", "eref"]):
            r = run(*args, *B, *tail, DCH_NO_REMOTE="", DCH_CONFIG=cfg)
            check("E %s with --block: exit 2, local only (rc %d, %r)" % (
                " ".join(args), r.returncode, r.stderr.strip()[:80]),
                r.returncode == 2 and "--block is local only" in r.stderr)
        check("E none of the refused programs ran", not os.path.exists(ran))

    # --- F ---------------------------------------------------------------
    def f_env():
        out = os.path.join(tmp, "f.env")
        dump = 'env >"$1.t"; mv "$1.t" "$1"; exec sleep 300'
        spawn("fenv", dump, out, mark=MARK_ARGS)
        env = [until(lambda: slurp(out)) or ""]
        swap("fenv", dump, out + "2")
        env.append(until(lambda: slurp(out + "2")) or "")
        # the title as JSON or as text; a bare 304 can be in any
        # pid or id
        why = [("no environment" if "HOME=" not in e else "") or
               [w for w in ("BLOCK", '"304', "caf\u00e9") if w in e] for e in env]
        check("F neither the first nor a respawned program sees the marker%s"
              % (" %r" % why if any(why) else ""), not any(why))
        spawn("fown", dump, out + "3", DCH_SPAWN_BLOCK=json.dumps(MARK))
        e = until(lambda: slurp(out + "3")) or ""
        r = row("fown")
        check("F the variable in the caller's environment marks nothing (%r)" %
              r.get("block", "absent"), r.get("block", 0) is None and
              "HOME=" in e and "DCH_SPAWN_BLOCK" not in e)

    def guarded(fn):
        try:
            fn()
        except Exception:
            with lock:
                traceback.print_exc(file=sys.stdout)
                print("  FAIL %s stopped" % fn.__name__)
                fails[0] += 1

    mirror = run("--build").stdout.strip() != "lite"
    if not mirror:
        print("  skip: dch-lite has no terminal mirror: the ordinary twins' "
              "screens, the picker")
    try:
        with ThreadPoolExecutor(8) as ex:
            list(ex.map(guarded, (a_screens, a_output, b_respawn, c_life,
                                  c_all, d_files, e_refused, f_env)))
    finally:
        for f in (os.listdir(sockdir) if os.path.isdir(sockdir) else ()):
            if f.endswith(".sock"):
                run("-k", f[:-5])
        shutil.rmtree(tmp, ignore_errors=True)
    print("FAIL: %d" % fails[0] if fails[0] else "all checks passed")
    return 1 if fails[0] else 0


if __name__ == "__main__":
    sys.exit(main())
