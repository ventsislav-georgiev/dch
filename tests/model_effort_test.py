"""--restart --include-agents and --revive with --model and --effort (#922).

Both go to the relaunched Claude as its own launch flags, after --resume <id>
and in place of the command's own; nothing is typed and settings.json stays as
it is. Without --effort the effort the conversation last ran at (its
transcript's newest main assistant entry) is passed; without --model nothing.

  U  usage errors: exit 2, nothing touched
  V  --revive --all with no flag, one planted record per row: each launch form
     (command, wrapper, typed into the shell, a launcher with no claude word)
     and each transcript (none, sidechain, synthetic, hostile values, a last
     line longer than the first window, an entry older than the launch)
  W  --revive <name> with the flags: each launch form; what the record keeps
     for the next revive; a Codex runs without them and says so
  H  --revive host:name and --host over dch serve (#997): both flags, one, a
     model with ':', '/' and [1m]; each bad value and a flag twice refused
  R  --restart --include-agents, no flag, both flags, no flag again: a
     wrapper, and one whose first relaunch hangs (#919's retry)

Drives tests/fake_claude.py as `claude`; HOME, the runtime and the state dir
are temporary and every transcript is made up here.

Run:  python3 tests/model_effort_test.py        (uses ./dch)
"""
import isolate  # noqa: F401  first (#930)
import json, os, re, shutil, signal, stat, subprocess, sys, tempfile, time
import traceback, uuid
from remote_client_test import OWNER, WHOIS
from serve_lib import fake_ts

HERE = os.path.dirname(os.path.abspath(__file__))
DCH = os.path.abspath(os.environ.get("DCH", os.path.join(HERE, "..", "dch")))
NOTE = "--model and --effort were not used"
SETTINGS = b'{"model": "opus[1m]",  "effortLevel":"medium"}\n'


def run(*args, timeout=90):
    return subprocess.run([DCH] + list(args), capture_output=True, text=True,
                          timeout=timeout)


def until(fn, timeout=15.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        v = fn()
        if v:
            return v
        time.sleep(0.05)
    return fn()


def entry(effort=None, ago=0, **kw):
    """One assistant line of a transcript, ended ago seconds ago."""
    e = {"type": "assistant", "isSidechain": False,
         "message": {"role": "assistant", "model": "claude-opus-4-6",
                     "content": [{"type": "text", "text": "ok"}]}}
    if effort is not None:
        e["effort"] = effort
    e["timestamp"] = time.strftime("%Y-%m-%dT%H:%M:%S.000Z",
                                   time.gmtime(time.time() - ago))
    e.update(kw)
    return e


def user(text="hi"):
    return {"type": "user", "effort": "low", "message": {
        "role": "user", "content": text + ' "type":"assistant"'}}


def main():
    if not os.access(DCH, os.X_OK):
        print("FAIL: dch not executable at", DCH)
        return 1
    tmp = os.path.realpath(tempfile.mkdtemp(prefix="dchme", dir="/tmp"))
    home, fc, bindir, proj, state = (
        os.path.join(tmp, d) for d in ("home", "fc", "bin", "proj", "state"))
    cfg = os.path.join(home, ".claude")
    tdir = os.path.join(cfg, "projects", "-fake")
    for d in (home, fc, bindir, proj, tdir):
        os.makedirs(d)
    settings = os.path.join(cfg, "settings.json")
    with open(settings, "wb") as f:
        f.write(SETTINGS)
    claude = os.path.join(bindir, "claude")
    shutil.copy(os.path.join(HERE, "fake_claude.py"), claude)
    scripts = {
        # headroom-like: stays the session's child, claude its grandchild
        "fakewrap": '#!/bin/sh\n[ "$1" = wrap ] && shift\n"$@"\nexit $?\n',
        # a launcher whose own command line has no claude word
        "cc-start": '#!/bin/sh\n%s "$@"\nexit $?\n' % claude,
        # renamed: the test must not read half of it
        "codex": '#!/bin/sh\nprintf "%%s\\n" "$@" > %s/codex.new\n'
                 'mv %s/codex.new %s/codex.args\nexec sleep 60\n'
                 % (fc, fc, fc)}
    for n, body in scripts.items():
        with open(os.path.join(bindir, n), "w") as f:
            f.write(body)
    for n in ["claude"] + list(scripts):
        p = os.path.join(bindir, n)
        os.chmod(p, os.stat(p).st_mode | stat.S_IXUSR)
    with open(os.path.join(fc, "version"), "w") as f:
        f.write("1.0.0")
    for k in list(os.environ):
        if k.startswith(("CLAUDE", "DCH_", "Malloc")) and k != "DCH_MAXRSS":
            del os.environ[k]
    os.environ.update(
        HOME=home, XDG_RUNTIME_DIR=tmp, XDG_STATE_HOME=state,
        FAKE_CLAUDE_DIR=fc, DCH_RECORD_MS="300", DCH_LOGIN_ENV="0",
        DCH_CONFIG=os.path.join(tmp, "config"), DCH_NO_REMOTE="1",
        PATH=bindir + os.pathsep + os.environ["PATH"], SHELL="/bin/sh",
        DCH_AGENT_SETTLE_MS="500", DCH_AGENT_STEP_MS="10000",
        DCH_AGENT_TIMEOUT_MS="30000", DCH_AGENT_DRAW_MS="2000")
    sockdir = os.path.join(tmp, "dch-%d" % os.getuid())
    recdir = os.path.join(state, "dch", "sessions", sockdir.replace("/", "-"))
    os.makedirs(recdir, mode=0o700)
    os.chdir(proj)
    fails = [0]
    serve = []

    def check(msg, cond, extra=""):
        print("  %s %s%s" % ("ok  " if cond else "FAIL", msg,
                             "" if cond else " [%s]" % (extra,)))
        if not cond:
            fails[0] += 1

    def transcript(sid, lines):
        with open(os.path.join(tdir, sid + ".jsonl"), "w") as f:
            for l in lines:
                f.write((l if isinstance(l, str) else json.dumps(
                    l, separators=(",", ":"))) + "\n")

    def plant(name, argv, lines=None, launch=None, codex=None, ago=900):
        """A vanished record started ago seconds ago, and its transcript."""
        sid, now = str(uuid.uuid4()), int(time.time())
        r = dict(name=name, sock_dir=sockdir, alias="", cwd=proj, argv=argv,
                 started=now - ago, updated=now - 30, end="")
        if codex:
            r["codex"] = dict(thread_id=codex, home=os.path.join(home,
                                                                 ".codex"))
        else:
            r["agent"] = dict(kind="claude", session_id=sid, name="",
                              cwd=proj, launch=launch or argv)
        p = os.path.join(recdir, name + ".json")
        fd = os.open(p, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
        with os.fdopen(fd, "w") as f:
            f.write(json.dumps(r, separators=(",", ":")) + "\n")
        if lines is not None:
            transcript(sid, lines)
        return sid

    def starts(name):
        try:
            with open(os.path.join(fc, name + ".log")) as f:
                return [o for o in map(json.loads, f) if o["ev"] == "start"]
        except (OSError, ValueError):
            return []

    def argv_of(name, count=1):
        s = until(lambda: len(starts(name)) >= count and starts(name))
        return s[count - 1]["argv"] if s else None

    def record(name):
        try:
            with open(os.path.join(recdir, name + ".json")) as f:
                return json.load(f)
        except (OSError, ValueError):
            return {}

    def die(name):
        """The master SIGKILLed, then its programs: the record stays."""
        sock = os.path.join(sockdir, name + ".sock")
        out = subprocess.run(["ps", "-axo", "pid,command"],
                             capture_output=True, text=True,
                             errors="replace").stdout
        ms = [int(l.split()[0]) for l in out.splitlines()
              if "--master-of" in l and sock in l]
        for p in ms + [s["pid"] for s in starts(name)]:
            try:
                os.kill(p, signal.SIGKILL)
            except OSError:
                pass
        until(lambda: subprocess.run(["ps", "-p", ",".join(map(str, ms))],
                                     capture_output=True).returncode, 5)
        try:
            os.unlink(sock)
        except OSError:
            pass

    try:
        # --- U: usage errors ------------------------------------------------
        sid = plant("ua", ["claude"], [entry("high")])
        before = open(os.path.join(recdir, "ua.json"), "rb").read()
        bad = [["--effort"], ["--model"], ["--effort", ""], ["--effort", "-x"],
               ["--model", "--effort"], ["--effort", "a b"],
               ["--model", "a\tb"], ["--model", "a\x7f"], ["--model", "é"],
               ["--model", "m" * 129]]
        got = [run("--revive", "ua", *b) for b in bad]
        check("U: --revive refuses each bad value: exit 2, the flag named",
              all(r.returncode == 2 and " wants one word" in r.stderr and
                  b[0] in r.stderr and not r.stdout
                  for b, r in zip(bad, got)),
              [(b, r.returncode, r.stderr) for b, r in zip(bad, got)])
        got = [run(*a) for a in (
            ["--restart", "ua", "--model", "m"],
            ["--restart", "--all", "--effort", "high"],
            ["-ls", "--effort", "high"])]
        check("U: --restart without --include-agents, and -ls: exit 2",
              all(r.returncode == 2 and "only work with --revive" in r.stderr
                  and not r.stdout for r in got),
              [(r.returncode, r.stderr) for r in got])
        check("U: nothing started, the record untouched",
              not starts("ua") and not run("-ls").stdout.count("ua") and
              open(os.path.join(recdir, "ua.json"), "rb").read() == before)
        os.unlink(os.path.join(recdir, "ua.json"))

        # --- V: the kept effort ---------------------------------------------
        S = ["/bin/sh"]
        old = entry("high", ago=3600)
        long = user("x" * (3 << 20))
        syn = entry("max")
        syn["message"]["model"] = "<synthetic>"
        # name, argv, launch, transcript, the words after --resume <id>
        rows = [
            ("command", ["claude", "--chrome"], None,
             [entry("low"), user(), entry("high"), user()],
             ["--effort", "high", "--chrome"]),
            ("wrapper", ["fakewrap", "wrap", "claude", "--effort", "low",
                         "--model", "sonnet"], None, [entry("xhigh")],
             ["--effort", "xhigh", "--model", "sonnet"]),
            ("equals", ["claude", "--effort=low", "--chrome"], None,
             [entry("max")], ["--effort", "max", "--chrome"]),
            ("value", ["claude", "--append-system-prompt", "--effort",
                       "--chrome"], None, [entry("max")],
             ["--effort", "max", "--append-system-prompt", "--effort",
              "--chrome"]),
            ("shell", S, ["claude", "--effort", "low", "--chrome"],
             [entry("high")], ["--effort", "high", "--chrome"]),
            ("launcher", S, ["cc-start", "--effort", "low", "--chrome"],
             [entry("high")], None),
            ("none", ["claude", "--effort", "low"], None, None,
             ["--effort", "low"]),
            ("side", ["claude"], None,
             [entry("high"), entry("low", isSidechain=True), syn],
             ["--effort", "high"]),
            ("onlyside", ["claude"], None, [entry("low", isSidechain=True)],
             []),
            ("nofield", ["claude"], None, [entry("high"), entry()], []),
            ("dash", ["claude"], None, [entry("high"), entry("--x")], []),
            ("space", ["claude"], None, [entry("a b")], []),
            ("empty", ["claude"], None, [entry("")], []),
            ("number", ["claude"], None, [entry(3)], []),
            ("huge", ["claude"], None, [entry("a" * (1 << 20))], []),
            ("c17", ["claude"], None, [entry("a" * 17)], []),
            ("c16", ["claude"], None, [entry("a" * 16)],
             ["--effort", "a" * 16]),
            ("longline", ["claude"], None, [entry("high"), long],
             ["--effort", "high"]),
            ("cut", ["claude"], None,
             [entry("high"), json.dumps(entry("low"))[:-9]],
             ["--effort", "high"]),
            # its --effort is newer than the last turn: it stays
            ("newer", ["claude", "--effort", "max"], None, [old],
             ["--effort", "max"]),
            # a mode, not a level: the transcript has the level only (XI134)
            ("ultra", ["claude", "--effort", "ultracode"], None,
             [entry("xhigh")], ["--effort", "ultracode"]),
            ("ultraeq", ["claude", "--effort=ultracode"], None,
             [entry("xhigh")], ["--effort=ultracode"]),
            ("older", ["claude", "--chrome"], None, [old],
             ["--effort", "high", "--chrome"]),
        ]
        sids = {r[0]: plant(r[0], r[1], r[3], r[2]) for r in rows}
        r = run("--revive", "--all", "--no-message", "--json")
        check("V: --revive --all: exit 0", r.returncode == 0,
              r.stdout[-600:] + r.stderr)
        for name, _, launch, _, want in rows:
            want = ["--resume", sids[name]] + want if want is not None else \
                ["--chrome", "--resume", sids[name], "--effort", "high"]
            got = argv_of(name)
            check("V: %s: claude gets %s" % (name, " ".join(want)[:90]),
                  got == want, str(got)[:300])
        # the record holds the revived command from the next tick on, and a
        # turn since that revive makes the transcript's effort the newer one
        until(lambda: sids["launcher"] in json.dumps(
            (record("launcher").get("agent") or {}).get("launch")))
        transcript(sids["launcher"], [entry("high", ago=-60)])
        die("launcher")
        r = run("--revive", "launcher", "--no-message", "--json")
        got = argv_of("launcher", 2)
        check("V: launcher, revived again: --resume is not doubled (XI135)",
              got == ["--chrome", "--resume", sids["launcher"], "--effort",
                      "high"], (got, r.stdout, r.stderr))
        for name in sids:
            run("-k", name)

        # --- W: given flags -------------------------------------------------
        F = ["--model", "opus[1m]", "--effort", "max"]
        # no record tick: what die() leaves is the first write
        os.environ["DCH_RECORD_MS"] = "60000"
        for name, argv, launch in (
                ("wa", ["claude", "--model=sonnet", "--effort=low",
                        "--chrome"], None),
                ("wb", ["fakewrap", "wrap", "claude", "--model", "sonnet",
                        "--chrome"], None),
                ("wc", S, ["claude", "--effort", "low", "--model", "sonnet",
                           "--chrome"])):
            sid = plant(name, argv, [entry("high")], launch)
            r = run("--revive", name, "--no-message", "--json", *F)
            got = argv_of(name)
            check("W: %s: the given flags replace the command's" % name,
                  r.returncode == 0 and got == ["--resume", sid] + F +
                  ["--chrome"], (got, r.stdout, r.stderr))
            key = "launch" if launch else "argv"

            def words(rec):
                return (rec.get("agent") or {}).get("launch") if launch \
                    else rec.get("argv")
            # died at once, no turn on the new effort; then with one
            die(name)
            w = words(record(name)) or []
            check("W: %s: its record's %s holds each flag once" % (name, key),
                  [w.count(x) for x in F] == [1] * 4 and "low" not in w and
                  "sonnet" not in w, w)
            transcript(sid, [entry("high", ago=3600)])
            r = run("--revive", name, "--no-message", "--json")
            got = argv_of(name, 2)
            check("W: %s: a revive without them keeps both, once" % name,
                  got and sorted(got) == sorted(["--resume", sid] + F +
                                                ["--chrome"]),
                  (got, r.stdout, r.stderr))
            die(name)
            transcript(sid, [entry("low")])
            r = run("--revive", name, "--no-message", "--json")
            got = argv_of(name, 3)
            check("W: %s: a turn at another effort wins the next time" % name,
                  got and got[:4] == ["--resume", sid, "--effort", "low"] and
                  "max" not in got and got.count("opus[1m]") == 1,
                  (got, r.stdout, r.stderr))
            run("-k", name)
        cx = "019a5555-1111-7222-8333-444455556601"
        plant("wx", ["codex", "--no-daemon", "--model", "gpt"], codex=cx)
        r = run("--revive", "wx", "--no-message", "--json", *F)
        fin = [json.loads(l) for l in r.stdout.splitlines() if '"result"' in l]
        args = until(lambda: os.path.exists(fc + "/codex.args") and
                     open(fc + "/codex.args").read().split("\n")[:-1])
        check("W: a Codex is revived without them, its detail says so",
              r.returncode == 0 and args == [
                  "resume", cx, "-C", proj, "--no-daemon", "--model", "gpt"]
              and fin and fin[-1]["result"] == "ok" and
              NOTE in fin[-1]["detail"], (args, r.stdout, r.stderr))
        run("-k", "wx")

        # --- H: on another host ----------------------------------------------
        fk = os.path.join(tmp, "fk")
        os.makedirs(fk)
        fake_ts(fk)
        for nm, obj in (("status.json", OWNER), ("whois.json", WHOIS)):
            with open(os.path.join(fk, nm), "w") as f:
                json.dump(obj, f)
        with open(os.path.join(fk, "ip.txt"), "w") as f:
            f.write("100.100.1.1\n")
        slog = os.path.join(tmp, "serve.log")
        with open(slog, "w") as f:
            serve.append(subprocess.Popen(
                [DCH, "serve", "--bind", "127.0.0.1", "--port", "0",
                 "--allow-create"], stdin=subprocess.DEVNULL,
                stdout=subprocess.DEVNULL, stderr=f,
                env=dict(os.environ, DCH_SERVE_TEST_LOOPBACK="1",
                         PATH=fk + os.pathsep + os.environ["PATH"])))
        m = until(lambda: re.search(r"listening on 127\.0\.0\.1:(\d+)",
                                    open(slog).read()), 30)
        check("H: dch serve listens", m, open(slog).read())
        hosts = ["--hosts", "srv=127.0.0.1:%s" % (m and m.group(1))]
        url = "anthropic/x:y.z[1m]"
        for name, at, given, want in (
                ("ha", ["--revive", "srv:ha"], F, F),
                ("hb", ["--host", "srv", "--revive", "hb"],
                 ["--effort", "max", "--model", url],
                 ["--model", url, "--effort", "max"]),
                ("hc", ["--revive", "srv:hc"], ["--model", url],
                 ["--model", url, "--effort", "high"]),
                ("hd", ["--revive", "srv:hd"], ["--effort", "low"],
                 ["--effort", "low"]),
                ("he", ["--revive", "srv:he"], [], ["--effort", "high"])):
            sid = plant(name, ["claude", "--chrome"], [entry("high")])
            r = run(*hosts, *at, *given, "--no-message", "--json")
            got = argv_of(name)
            check("H: %s %s: Claude's argv has them" % (at[-1], given),
                  r.returncode == 0 and got == ["--resume", sid] + want +
                  ["--chrome"], (got, r.stdout, r.stderr))
            run("-k", name)
        plant("hx", ["claude"], [entry("high")])
        mark = open(slog).read().count("ctl --revive hx")
        for b in bad + [["--model", "a", "--model", "a"],
                        ["--effort", "a", "--effort", "b"]]:
            twice = len(b) == 4
            r = run(*hosts, "--revive", "srv:hx", "--json", *b)
            check("H: %r refused here" % (b,), not r.stdout and
                  r.returncode == (1 if twice else 2) and
                  ("%s twice" % b[0] if twice else " wants one word")
                  in r.stderr, (r.returncode, r.stderr))
        r = run(*hosts, "--host", "srv", "--restart", "hx", "--include-agents",
                "--json", "--model", "a")
        check("H: --restart takes none there", r.returncode == 1 and
              "--model is not allowed" in r.stderr, (r.returncode, r.stderr))
        check("H: ...and nothing ran there", not starts("hx") and
              open(slog).read().count("ctl --revive hx") == mark)

        # --- R: --restart ----------------------------------------------------
        if run("--build").stdout.strip() == "lite":
            print("  --   dch-lite: no agent restart")
        else:
            names = {"rw": ["fakewrap", "wrap", "claude", "--effort=low",
                            "--model", "sonnet"], "rh": ["claude"],
                     "ro": ["claude", "--effort", "max"]}
            for n, argv in names.items():
                run("--spawn", n, "--size", "100x30", *argv)
            ids = {n: (until(lambda: starts(n)) or [{}])[0].get("sid")
                   for n in names}
            until(lambda: all("auto mode on" in run("--read", n).stdout
                              for n in names))

            def restart(*flags):
                with open(os.path.join(fc, "rh.ctl"), "w") as f:
                    json.dump({"nodraw": 1}, f)
                try:
                    os.unlink(os.path.join(fc, "rh.nodrawn"))
                except OSError:
                    pass
                return run("--restart", "--all", "--include-agents", "-f",
                           "--json", *flags)
            for n in names:
                transcript(ids[n], [entry("high", ago=-60)])
            transcript(ids["ro"], [entry("high", ago=3600)])
            r = restart()
            check("R: no flag: exit 0", r.returncode == 0,
                  r.stdout[-900:] + r.stderr)
            got = [s["argv"] for s in starts("rw")[1:]]
            check("R: a wrapper: the last effort replaces --effort=low, its "
                  "--model stays", got == [["--resume", ids["rw"], "--effort",
                                            "high", "--model", "sonnet"]], got)
            got = [s["argv"] for s in starts("rh")[1:]]
            check("R: the hung relaunch and its retry both get the effort",
                  got == [["--resume", ids["rh"], "--effort", "high"]] * 2,
                  got)
            got = [s["argv"] for s in starts("ro")[1:]]
            check("R: no turn since its launch: --effort max stays", got == [
                ["--resume", ids["ro"], "--effort", "max"]], got)
            r = restart(*F)
            check("R: both flags: exit 0", r.returncode == 0,
                  r.stdout[-900:] + r.stderr)
            for n, i in (("rw", 1), ("rh", 2)):
                got = [s["argv"] for s in starts(n)[-i:]]
                check("R: %s: the given flags, each once, on every launch" % n,
                      got == [["--resume", ids[n]] + F] * i, got)
            transcript(ids["rw"], [entry("low", ago=-60)])
            r = run("--restart", "rw", "--include-agents", "-f", "--json")
            got = argv_of("rw", 4)
            check("R: the next one without flags: the last effort, the given "
                  "model still the command's", got == [
                      "--resume", ids["rw"], "--effort", "low", "--model",
                      "opus[1m]"], (got, r.stdout, r.stderr))
            with open(os.path.join(fc, "version")) as f:
                ver = f.read().strip()
            for js in ([], ["--json"]):
                r = run("--restart", "rw", "--include-agents", *js, *F)
                check("R: up to date, no -f%s: left alone, and says the flags "
                      "were not used" % (js and " --json" or ""),
                      r.returncode == 0 and len(starts("rw")) == 4 and
                      "already on claude %s; %s" % (ver, NOTE) in r.stdout,
                      (r.returncode, r.stdout, r.stderr))
            typed = []
            for n in names:
                with open(os.path.join(fc, n + ".log")) as f:
                    typed += [o["text"] for o in map(json.loads, f)
                              if o["ev"] == "line"]
            check("R: no /model or /effort typed", typed and not any(
                t.startswith(("/model", "/effort")) for t in typed), typed)
        with open(settings, "rb") as f:
            check("settings.json is byte for byte the same",
                  f.read() == SETTINGS)
    except Exception:
        traceback.print_exc()
        fails[0] += 1
    finally:
        for p in serve:
            p.terminate()
            p.wait()
        for s in os.listdir(sockdir) if os.path.isdir(sockdir) else []:
            if s.endswith(".sock"):
                run("-k", s[:-5])
        shutil.rmtree(tmp, ignore_errors=True)
    print("%s: %d failed" % (os.path.basename(__file__), fails[0]))
    return 1 if fails[0] else 0


if __name__ == "__main__":
    sys.exit(main())
