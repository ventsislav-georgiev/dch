"""dch serve (#073): Prosper's remote frames 1.1 over TCP.

The server runs on 127.0.0.1 with a fake `tailscale` first on PATH and the
test-only loopback bypass (DCH_SERVE_TEST_LOOPBACK=1 plus a loopback --bind);
it never binds a tailnet address. Ports are the kernel's pick (--port 0).
Covers: the golden fixtures (tests/remote-frames, --mutating); the peer gate
(owner mismatch, tagged peer, whois down closed and open, no bypass); startup
refusals (tagged host without --allow-user, --allow-user on an untagged host,
tailscale ip -4 failing or empty, wildcard and non-unicast binds, the port in
use); --allow-user by id and by login (case-insensitive); create off without
--allow-create; the newest attach retiring the older, told so with a 0x13
{"code":"taken"} before the FIN (#102); 0x09 from the mirror;
a newer proto major; an oversize control frame; a client half-close; SIGTERM;
0x01's optional "scrollback" reaching the spawned client (#101). #114: the
ctl op (goldens 17-39, some against a dch serve of their own: create off,
a lowered cap, a lowered timeout); a 0x30 on an attached connection; a
client's close ending its dch. #118: 0x34 cancel, warm reuse, busy, the
idle close (goldens 40-43); a 0x34 then the FIN still gets its 0x33.
#124: a --say stand-in cut by the close or a 0x34 outlives the 2 s grace and
ends on its own; a --status is SIGKILLed 2 s after its SIGTERM. #126: the
real --run and --say cut mid-gate take their text back out of a fake
Claude's composer and end at once; #128: a --say with a short first line
cut by the close leaves the composer empty.
Security review F1-F8: --whois-optional only while tailscaled is down; this
host's own address and node refused; log escaping; the CLI from absolute
PATH entries; odd whois/status JSON failing closed; the test variable unset
for children; refused peers cached before fork. #094: every refusal of a
tailnet peer is one exact 0x13 {"code","message"} then the close (the
cached one too); an address off the tailnet gets no byte. #095: past the
per-peer limit, the transient {"code":"busy"} then the close, never cached.
#202: a device runs at most 2 --xray --follow of one session; a third ends
the oldest as a timeout cut, never busy for it; 4 stalled follows of one
device leave 2 master slots free. #201: a one-shot ctl's 6 MiB answer comes
whole to a reader that stalls 30 s; 16 peers that never read free their
slots 20 s past their ctl timeout.

Run:  python3 tests/serve_test.py        (uses ./dch)
"""
import isolate  # noqa: F401  first (#930)
import serve_lib as lib
from serve_lib import *

TS_KNOB = "1500"	# DCH_TS_MS for the whois-stall rows: a stall still runs past it


def manage_checks(L, mirror):
    """#960: the four "ctl-manage" verbs as raw 0x30s: the refused forms,
    the create gate on --restart alone, and a --restart --include-agents cut
    while its Claude is busy or exits: by a 0x34, the close, serve's timeout
    and serve's own end. The agent goes on each time."""
    tmp, env, benv, check, serve, stop, text, conn, send, frame, ctl1 = (
        L[k] for k in ("tmp", "env", "benv", "check", "serve", "stop", "text",
                       "conn", "send", "frame", "ctl1"))
    fb, fc = os.path.join(tmp, "mbin"), os.path.join(tmp, "mfc")
    cenv = dict(env, FAKE_CLAUDE_DIR=fc, DCH_AGENT_SETTLE_MS="300",
                PATH="%s:%s" % (fb, env["PATH"]))
    mine = {k: v for k, v in cenv.items() if env.get(k) != v}

    def run(*a):
        return subprocess.run([DCH] + list(a), env=cenv, text=True,
                              capture_output=True, timeout=30)

    start, events, typed, wait, version = lib.manage_claude(
        run, env["HOME"], fc, fb)
    p, port, log = serve("--allow-create", e=dict(benv, **mine))
    run("--spawn", "mg-sh", "--size", "20x2", "--", "sleep", "600")
    for a in lib.MANAGE_BAD:
        a = [{"@": "mg-sh", "@2": "mg-sh2"}.get(x, x) for x in a]
        got = ctl1(port, a)
        check("#960: serve refuses %s" % " ".join(map(repr, a)),
              got[0] == "refused" and got[1] != a[0] + " is not allowed", got)
    check("#960: ...and none of them ran", not re.search(
        r" ctl --(restart|group-set|stop-shell|view-agent) \S* \(pid",
        text(log)), text(log)[-600:])
    # #975: a group's verbs, well formed or not, get an unknown verb's answer
    cfg = env.get("DCH_CONFIG", "")
    was = open(cfg).read() if os.path.exists(cfg) else None
    unknown = ctl1(port, ["--nope-verb", "x", "--json"])
    check("#975: an unknown verb's answer",
          unknown == ("refused", "--nope-verb is not allowed"), unknown)
    for a in lib.GROUPS_GOOD + [["--group-rename", "a"],
                                ["--group-edit", "a", "--bogus"]]:
        got = ctl1(port, a)
        check("#975: serve refuses %s as an unknown verb"
              % " ".join(repr(x[:20]) for x in a),
              got == ("refused", a[0] + " is not allowed"), got)
    check("#975: ...none of them ran, the config as it was",
          " ctl --group-" not in text(log).replace(
              " ctl --group-set", "") and was ==
          (open(cfg).read() if os.path.exists(cfg) else None),
          text(log)[-600:])
    stop(p)

    # without --allow-create: --restart is off, in words of its own, and the
    # other three run
    p, port, log = serve(e=dict(benv, **mine))
    got = ctl1(port, ["--restart", "mg-sh", "--include-agents", "--json"])
    check("#960: --restart without --allow-create: refused, says so",
          got == ("refused", "--restart is off on this host (needs dch serve "
                  "--allow-create)"), got)
    for a, why in ((["--group-set", "mg-sh", "--auto"], ""),
                   (["--stop-shell", "mg-sh", "b1"], "not_claude"),
                   (["--view-agent", "mg-sh", "main"], "not_claude")):
        got = ctl1(port, a + ["--json"])
        check("#960: %s runs without --allow-create" % a[0],
              got[0] == "ran" and got[2] is None and
              got[1] == (1 if why else 0) and
              json.loads(got[3] or b"{}").get("reason") == why, got)
    stop(p)
    run("-k", "mg-sh")
    if not mirror:
        return

    # 0x34 and the close while the Claude is still busy: it hears the resume
    # message and never an /exit
    p, port, log = serve("--allow-create", e=dict(benv, **mine))
    ask = ["--include-agents", "--json"]
    for how in ("cancel", "closed"):
        n = "mg-w" + how
        version("1.0.0")
        up = start(n, turn_ms=12000)	# the pause's own turn
        version("2.0.0")
        s = conn(port)
        send(s, 0x30, {"argv": ["--restart", n] + ask})
        paused = wait(lambda: any(x.startswith("pause all work")
                                  for x in typed(n)))
        if how == "cancel":
            send(s, 0x34)
        else:
            s.close()
        cut = wait(lambda: "ctl cut short: " + how in text(log))
        back =wait(lambda: any(x.startswith("resume all work")
                                for x in typed(n)), 40)
        check("#960: --restart cut by %s while its Claude is busy: the resume "
              "message, no /exit, not restarted" % how,
              up and paused and cut and back and "/exit" not in typed(n) and
              len(events(n, "start")) == 1, (up, paused, cut, typed(n)))
        s.close()
        run("-k", n)
    stop(p)

    # serve's end while the Claude is still busy with the pause: no signal, so
    # the restart goes on
    p, port, log = serve("--allow-create", e=dict(benv, **mine))
    n = "mg-wstop"
    version("1.0.0")
    up = start(n, turn_ms=6000)
    version("2.0.0")
    s = conn(port)
    send(s, 0x30, {"argv": ["--restart", n] + ask})
    paused = wait(lambda: any(x.startswith("pause all work")
                              for x in typed(n)))
    rc = stop(p)
    wait(lambda: len(events(n, "start")) > 1, 40)
    told = wait(lambda: any(x.startswith("resume all work")
                            for x in typed(n)), 40)
    sid = [x.get("sid") for x in events(n, "start")]
    check("#960: serve stops while a --restart waits for the pause: Claude "
          "is back on its id and told to resume", up and paused and rc == 0 and
          len(sid) == 2 and sid[0] == sid[1] and told,
          (up, paused, rc, sid, typed(n), text(log)[-600:]))
    s.close()
    run("-k", n)

    # each cut between the /exit and the relaunch
    for how in ("cancel", "closed", "timeout", "stop"):
        n = "mg-x" + how
        e = dict(benv, **mine)
        if how == "timeout":
            e["DCH_CTL_TIMEOUT_MS"] = "10000"
        p, port, log = serve("--allow-create", e=e)
        version("1.0.0")
        up = start(n, exit_ms=14000 if how == "timeout" else 5000)
        version("2.0.0")
        s = conn(port)
        s.settimeout(60)
        send(s, 0x30, {"argv": ["--restart", n] + ask})
        quits = wait(lambda: "/exit" in typed(n), 30)
        first = len(events(n, "start"))
        if how == "cancel":
            send(s, 0x34)
        elif how == "closed":
            s.close()
        elif how == "stop":
            t0 = time.time()
            rc = stop(p)
            check("#960: serve stops at once with a --restart running",
                  rc == 0 and time.time() - t0 < 3 and
                  "left to finish" in text(log), (rc, text(log)[-400:]))
        if how in ("cancel", "timeout"):
            try:
                t = frame(s)
                while t[0] in (0x31, 0x32):
                    t = frame(s)
            except (EOFError, OSError) as x:
                t = (None, str(x))
            check("#960: --restart cut by %s: its 0x33 says so" % how,
                  t[0] == 0x33 and json.loads(t[1]) == {
                      "exit": 2, "why": how}, t)
        again = wait(lambda: len(events(n, "start")) > 1, 40)
        sid = [x.get("sid") for x in events(n, "start")]
        told = wait(lambda: any(x.startswith("resume all work")
                                for x in typed(n)), 40)
        check("#960: --restart cut by %s in mid-/exit: Claude is back on its "
              "id and told to resume" % how, up and quits and first == 1 and
              again and len(sid) == 2 and sid[0] == sid[1] and told,
              (up, quits, first, sid, typed(n), text(log)[-600:]))
        s.close()
        stop(p)
        run("-k", n)


def main():
    L = lib.setup()
    (tmp, fake, home, env, benv, procs, fails, whois_fail_ok, slow_whois,
     check, put, ts, log_n, serve, stop, calls, run_fail, text, conn, send,
     recv_exact, frame, frame_not, reply, refused, refusal, sessions, ctl1) = (
        L[k] for k in lib.NAMES)

    def xray_checks(port, log):
        """#157 (spec #832 4.4, 9.5): the --xray allowlist entries on a dch
        serve without --allow-create. Each accepted form runs the host's
        dch, its bytes and exit those of the same argv run locally; each
        refused one is a 0x13 naming 3.1's rule, nothing run."""
        def chk(msg, cond, extra):
            check(msg, cond)
            if not cond:
                print("       %r" % (extra,))

        n = "svx-none"		# no such session: every run ends at once
        bidi = ["\u200e", "\u200f", "\u202a", "\u202b", "\u202c",
                "\u202d", "\u202e", "\u2066", "\u2067", "\u2068",
                "\u2069"]
        url = "https://example.com/" + "a" * 236		# 256 bytes, a ref
        ok = [["--json"], ["--follow", "--json"], ["--json", "--follow"],
              ["--clear", "--json"], ["--json", "--clear"],
              ["--ref", "#831", "--json"],
              ["--json", "--budget-ms", "50", "--full", "--scope",
               "session", "--ref", "#831"],
              ["--ref", url, "--scope", "session", "--json"],
              ["--ref", "#831", "--scope", "project", "--json"],
              ["--ref", "#831", "--scope", "all", "--json"],
              ["--ref", "#831", "--budget-ms", "300", "--json"],
              ["--chapter", "a", "--json"],
              ["--chapter", "Az09:_.-", "--json"],
              ["--chapter", "-f", "--json"],
              ["--chapter", "c" * 128, "--json"],
              ["--search", "needle", "--json"],
              ["--json", "--search", "two words"],
              ["--search", "\u00e9", "--json"],
              ["--search", "s" * 200, "--json"],
              ["--search", "--json", "--json"],
              ["--memory", "--json"], ["--json", "--memory"],
              ["--tasks", "--json"],
              # #446: --follow carries --tasks and --memory
              ["--follow", "--tasks", "--json"],
              ["--memory", "--follow", "--json"],
              ["--json", "--memory", "--follow", "--tasks"],
              # #767: the light reads, --limit theirs
              ["--prompts", "--json"], ["--refs", "--limit", "50", "--json"]]
        names = ["9f9f9f9f-0000-4000-8000-000000000000", "rec.json",
                 "m0123456789abcdef"]
        no = [([], "--xray needs --json (the view is client-side only)"),
              (["--follow"], "--xray needs --json (the view is "
               "client-side only)"),
              (["--requests", "--json"],
               "--requests is not allowed with --xray"),
              (["--json", "--json"], "--json twice"),
              (["--clear", "--json", "--clear"], "--clear twice"),
              (["--ref", "#1", "--ref", "#2", "--json"], "--ref twice"),
              (["--json", "--ref"], "--ref needs a value"),
              (["--follow", "--ref", "#1", "--json"],
               "--ref, --search, --tasks, --memory, --questions, --follow, "
               "--chapter, --clear, --prompts, --refs, --schedules and "
               "--since exclude each other"),
              (["--clear", "--chapter", "a", "--json"],
               "--ref, --search, --tasks, --memory, --questions, --follow, "
               "--chapter, --clear, --prompts, --refs, --schedules and "
               "--since exclude each other"),
              (["--clear", "--full", "--json"],
               "--scope, --full and --budget-ms come with --ref"),
              (["--scope", "session", "--json"],
               "--scope, --full and --budget-ms come with --ref"),
              (["--json", "--config"], "--config is not allowed"),
              (["--json", "--cwd"], "--cwd is not allowed with --xray"),
              (["--json", "other"], "unexpected other after --xray"),
              (["--ref", "", "--json"], "bad ref"),
              (["--ref", url + "a", "--json"], "bad ref"),
              (["--ref", "#1\x01", "--json"], "bad ref"),
              (["--ref", "#1\x1b", "--json"], "bad ref"),
              (["--ref", "#1\x7f", "--json"], "bad ref"),
              (["--ref", "#1\x85", "--json"], "bad ref"),
              (["--ref", "#1\x9f", "--json"], "bad ref"),
              (["--ref", "x", "--json"], "not a ref"),
              # dash-led: the value, not a flag (else "--json twice")
              (["--ref", "--json", "--json"], "not a ref"),
              (["--chapter", "", "--json"], "bad anchor"),
              (["--chapter", "c" * 129, "--json"], "bad anchor"),
              (["--chapter", "a/b", "--json"], "bad anchor"),
              (["--chapter", "a b", "--json"], "bad anchor"),
              (["--chapter", "\u00e9", "--json"], "bad anchor"),
              (["--ref", "#1", "--scope", "Session", "--json"], "bad scope"),
              (["--ref", "#1", "--scope", "", "--json"], "bad scope"),
              (["--ref", "#1", "--scope", "none", "--json"], "bad scope"),
              (["--search", "a", "--ref", "#1", "--json"],
               "--ref, --search, --tasks, --memory, --questions, --follow, "
               "--chapter, --clear, --prompts, --refs, --schedules and "
               "--since exclude each other"),
              (["--search", "ab", "--search", "cd", "--json"],
               "--search twice"),
              (["--json", "--search"], "--search needs a value"),
              (["--memory", "--memory", "--json"], "--memory twice"),
              (["--tasks", "--memory", "--json"],
               "--ref, --search, --tasks, --memory, --questions, --follow, "
               "--chapter, --clear, --prompts, --refs, --schedules and "
               "--since exclude each other"),
              (["--memory"], "--xray needs --json (the view is "
               "client-side only)"),
              (["--tasks", "--memory", "--clear", "--follow", "--json"],
               "--ref, --search, --tasks, --memory, --questions, --follow, "
               "--chapter, --clear, --prompts, --refs, --schedules and "
               "--since exclude each other"),
              (["--memory", "--search", "ab", "--json"],
               "--ref, --search, --tasks, --memory, --questions, --follow, "
               "--chapter, --clear, --prompts, --refs, --schedules and "
               "--since exclude each other"),
              (["--prompts", "--refs", "--json"],
               "--ref, --search, --tasks, --memory, --questions, --follow, "
               "--chapter, --clear, --prompts, --refs, --schedules and "
               "--since exclude each other"),
              (["--limit", "5", "--json"],
               "--limit comes with --prompts or --refs"),
              (["--prompts", "--json", "--limit"], "--limit needs a value"),
              (["--memory", "--scope", "session", "--json"],
               "--scope, --full and --budget-ms come with --ref"),
              (["--search", "ab", "--full", "--json"],
               "--scope, --full and --budget-ms come with --ref")]
        no += [(["--search", t, "--json"], "bad search: 2 to 200 bytes, no control character")
               for t in ["", "x", "s" * 201, "a\x01b", "a\x1bb", "a\x7fb",
                         "a\x85b", "a\nb"] + ["a" + b for b in bidi]]
        no += [(["--ref", "#1" + b, "--json"], "bad ref") for b in bidi]
        no += [(["--ref", "#1", "--budget-ms", b, "--json"], "bad budget")
               for b in ("49", "301", "+50", "0x40", "4294967346", "",
                         " 50", "-50")]
        bad_names = [("-x", "a session name starting with - can't be "
                      "passed to dch"),
                     ("a:b", "a session name with ':' is local only"),
                     ("a/b", "invalid session name"),
                     ("", "invalid session name"),
                     ("a\x1bb", "invalid session name")]
        before = text(log).count(" ctl --xray ")
        for a in ok:
            got = ctl1(port, ["--xray", n] + a)
            loc = subprocess.run([DCH, "--xray", n] + a, env=env,
                                 capture_output=True, timeout=20)
            check("xray serve: --xray <n> %s runs, as local (exit %d)"
                  % (" ".join(x[:12] for x in a), loc.returncode),
                  got == ("ran", loc.returncode, None, loc.stdout,
                          loc.stderr), (got, loc.stdout, loc.stderr))
        for nm in names:
            a = ["--clear", "--json"] if nm[0] == "m" else ["--json"]
            got = ctl1(port, ["--xray", nm] + a)
            loc = subprocess.run([DCH, "--xray", nm] + a, env=env,
                                 capture_output=True, timeout=20)
            check("xray serve: the %s name form runs, as local" % nm,
                  got == ("ran", loc.returncode, None, loc.stdout,
                          loc.stderr))
        ran = text(log).count(" ctl --xray ")
        for a, why in no:
            got = ctl1(port, ["--xray", n] + a)
            check("xray serve: %r refused: %s" % (a, why),
                  got == ("refused", why))
        for nm, why in bad_names:
            got = ctl1(port, ["--xray", nm, "--json"])
            check("xray serve: name %r refused: %s" % (nm, why),
                  got == ("refused", why))
        # #466: --revive's --env/--unset are local only, never run here
        def rvran():
            return sum(" ctl --revive " in l and "(pid" in l
                       for l in text(log).splitlines())
        rv0 = rvran()
        for a in (["--env", "K=V"], ["--unset", "K"]):
            got = ctl1(port, ["--revive", n] + a + ["--json"])
            check("serve: --revive %s refused" % a[0],
                  got == ("refused", "%s is not allowed with --revive" % a[0]))
        # #696: --codex-config is checked here too: a bad one never runs
        cxw = ("--codex-config wants at most 16 K=V, K of [A-Za-z0-9_.-], "
               "1024 bytes, no control characters")
        for a in (["--codex-config", "bad key=1"],
                  ["--codex-config", "a=b\x01"],
                  ["--codex-config", "a=" + "x" * 1023],
                  ["--codex-config", "a=1"] * 17):
            got = ctl1(port, ["--revive", n] + a + ["--json"])
            check("serve: --revive %r... refused" % a[:2],
                  got == ("refused", cxw), got)
        check("serve: ...and no dch --revive ran",
              rvran() == rv0)
        got = ctl1(port, ["--revive", "nosuch696", "--codex-drop-provider",
                          "--codex-config", "a=1", "--json"])
        # (this host has no --allow-create: that refusal comes after the
        # allowlist passed)
        check("serve: --revive with the #696 flags passes the allowlist",
              got == ("refused", "creating sessions is off on this host "
                      "(dch serve --allow-create)"), got)
        check("xray serve: every accepted form ran a dch, no refused one",
              ran - before == len(ok) + len(names)
              and text(log).count(" ctl --xray ") == ran)

        # a live session: --clear (owner-gated like -k, no --allow-create)
        # and --follow, which no cap and no timeout cut; a 0x34 and a
        # close each end it
        subprocess.run([DCH, "--spawn", "svx", "--size", "40x5", "--",
                        "/bin/sh"], env=env, capture_output=True, timeout=15)
        subprocess.run([DCH, "--send", "svx", "--", "echo svx-mark"],
                       env=env, capture_output=True, timeout=15)
        time.sleep(0.5)
        got = ctl1(port, ["--xray", "svx", "--clear", "--json"])
        loc = subprocess.run([DCH, "--xray", "svx", "--clear", "--json"],
                             env=env, capture_output=True, timeout=20)
        chk("xray serve: --clear on a live session, create off: as local",
              got == ("ran", loc.returncode, None, loc.stdout, loc.stderr)
              and (not mirror or got[1] == 0), (got, loc))

        # #778: a bare --ls-json (argc 1: the phone's Agents/Shells tabs)
        # runs read only (svx runs no Claude: no subagents/shells); two within WATCH_REUSE_MS share one run of dch --ls-json
        def lsm():
            f = [os.path.join(r, "-") for r, _, fs in os.walk(tmp)
                 if ".serve-ls.json" in fs]
            return [os.stat(x[:-1] + ".serve-ls.json").st_mtime_ns
                    for x in f]
        # a shared run younger than 1.5 s may predate svx's --spawn: let
        # it age out, so the pair's first call runs (or reads) a list with svx
        time.sleep(1.6)
        lsr, lsmt = [], []
        for _ in range(2):
            lsr.append(ctl1(port, ["--ls-json"]))
            lsmt.append(lsm())
        try:
            rows = {r["name"]: r for r in json.loads(lsr[0][3])}
        except (ValueError, TypeError, KeyError, IndexError):
            rows = {}
        chk("serve: ctl --ls-json answers the session rows, exit 0",
            lsr[0][:3] == ("ran", 0, None) and "svx" in rows,
            (lsr[0][:3], rows.get("svx", sorted(rows))))
        chk("serve: a second ctl --ls-json within 1.5 s shares the run",
            lsr[1] == lsr[0] and len(lsmt[0]) == 1 and lsmt[1] == lsmt[0] and
            text(log).count("ctl --ls-json (shared list)") >= 2 and
            " ctl --ls-json  (pid" not in text(log), (lsmt, text(log)[-600:]))
        lsn = text(log).count("ctl --ls-json (shared list)")
        for a, why in ((["--remote"], "--remote is not allowed with "
                        "--ls-json"),
                       (["--follow"], "--follow is not allowed with "
                        "--ls-json"),
                       (["x"], "unexpected x after --ls-json"),
                       (["--json"], "--json is not allowed with --ls-json")):
            got = ctl1(port, ["--ls-json"] + a)
            chk("serve: ctl --ls-json %s refused: %s" % (a[0], why),
                got == ("refused", why), got)
        check("serve: ...and no --ls-json ran for them",
              text(log).count("ctl --ls-json (shared list)") == lsn and
              " ctl --ls-json  (pid" not in text(log))

        # #784: a helper holds .serve-ls.lock; ctl --ls-json waits 1.5 s at
        # most, then reads a young .serve-ls.json, or runs unshared
        lsd = os.path.dirname([os.path.join(r, ".serve-ls.json")
                               for r, _, fs in os.walk(tmp)
                               if ".serve-ls.json" in fs][0])
        hold = subprocess.Popen(
            [sys.executable, "-c", "import fcntl,os,sys,time;"
             "f=os.open(sys.argv[1],os.O_RDWR|os.O_CREAT,0o600);"
             "fcntl.flock(f,fcntl.LOCK_EX);print('ok',flush=True);"
             "time.sleep(60)", os.path.join(lsd, ".serve-ls.lock")],
            stdout=subprocess.PIPE)
        try:
            hold.stdout.readline()
            os.utime(os.path.join(lsd, ".serve-ls.json"))
            t0 = time.time()
            got = ctl1(port, ["--ls-json"])
            dt = time.time() - t0
            chk("serve: ctl --ls-json with the lock held reads a young "
                "cache in < 1 s", got == lsr[0] and dt < 1, (dt, got[:3]))
            os.unlink(os.path.join(lsd, ".serve-ls.json"))
            # 1.5 s wait + one unshared list run (~3 s on CI macOS); master
            # waits the holder out for 10 s first, so 8 s still tells them apart
            s = conn(port)
            s.settimeout(15)
            t0 = time.time()
            got = ctl1(port, ["--ls-json"], s)
            dt = time.time() - t0
            chk("serve: ctl --ls-json with the lock held and no cache runs "
                "unshared in < 8 s, not the 10 s wait, writing no cache",
                got[:3] == ("ran", 0, None) and "svx" in str(got[3]) and dt < 8
                and not os.path.exists(os.path.join(lsd, ".serve-ls.json")),
                (dt, got[:3]))
        finally:
            hold.kill()
            hold.wait()

        def follow(s, extra=()):
            send(s, 0x30, {"argv": ["--xray", "svx", "--follow", "--json"] +
                           list(extra)})
            t, pl = frame(s)
            m = None
            end = time.time() + 5
            while time.time() < end and not m:
                m = re.findall(r"ctl --xray svx \(pid (\d+)\)", text(log))
                time.sleep(0.05)
            return t, pl, int(m[-1]) if m else None

        def gone(pid):
            end = time.time() + 8
            while time.time() < end:
                try:
                    os.kill(pid, 0)	# a probe only
                except ProcessLookupError:
                    return True
                time.sleep(0.05)
            return False

        s = conn(port)
        t, pl, pid = follow(s)
        send(s, 0x34)
        try:
            t2, p2 = frame_not(s, (0x31, 0x32))
        except (EOFError, OSError):
            t2, p2 = None, b""
        s.settimeout(0.5)
        try:
            more = s.recv(1)
        except socket.timeout:
            more = None
        s.close()
        want = b'{"schema":1,"snapshot":{"schema":1,"session":"svx"'
        chk("xray serve: --follow streams 0x31; a 0x34 ends its dch with "
              "exactly one 0x33 cancel",
              # lite too: a ringless shell's --follow streams its corpus
              # none snapshot and waits for an agent (it never exits alone)
              t == 0x31 and pid and gone(pid) and pl.startswith(want)
              and (t2, p2) == (0x33, b'{"exit":2,"why":"cancel"}')
              and more is None, (t, pl[:60], t2, p2))
        # #446: --follow --tasks --memory over ctl: the snapshot, then a
        # tasks and a memory block (a shell: source none), then it waits
        s = conn(port)
        t, out, pid = follow(s, ["--tasks", "--memory"])
        try:
            while t == 0x31 and out.count(b'{"done":true') < 2:
                t, p = frame(s)
                out += p
        except (EOFError, OSError):
            pass
        send(s, 0x34)
        s.close()
        ls = out.split(b"\n")
        hd = lambda i: json.loads(ls[i]) if len(ls) > i else None
        chk("xray serve: --follow --tasks --memory streams the snapshot, "
            "then the tasks block and the memory block (source none)",
            t == 0x31 and pid and gone(pid) and ls[0].startswith(want) and
            (hd(1) or {}).get("session") == "svx" and
            (hd(1) or {}).get("source") == "none" and
            hd(2) == {"done": True, "count": 0, "dropped": 0} and
            hd(3) == {"schema": 1, "block": "memory", "source": "none",
                      "title": None, "partial": False} and
            hd(4) == {"done": True, "count": 0, "dropped": 0} and
            ls[5:] == [b""], (t, out[-400:]))
        if mirror:
            s = conn(port)
            t, pl, pid = follow(s)
            s.close()
            dead = bool(t == 0x31 and pid and gone(pid))
            # the handler reaps the dch (ctl_wait), then logs: the pid can
            # be gone before the line is written
            end = time.time() + 5
            while dead and time.time() < end and text(log).count(
                    "ctl done after the close") < 1:
                time.sleep(0.05)
            done = text(log).count("ctl done after the close")
            chk("xray serve: a peer close ends the --follow dch (one "
                "ctl done after the close)", dead and done == 1,
                (t, pid, dead, done, text(log)[-600:]))
        subprocess.run([DCH, "-k", "svx"], env=env, capture_output=True,
                       timeout=15)

        # the owner gate (whois) comes first: another user's peer never
        # reaches --clear (a server of its own: the refusal is cached)
        ts(who=whois(7, "other@example.com"))
        gp, gport, glog = serve()
        got = ctl1(gport, ["--xray", "svx", "--clear", "--json"])
        stop(gp)
        ts()
        chk("xray serve: --clear from another user's node: not_owner, "
              "nothing run", got == ("refused", CODES["not_owner"])
              and " ctl " not in text(glog), got)

        # DCH_CTL_CAP: --json is cut at the cap, --follow is not (4.4)
        cp, cport, clog = serve(e=dict(benv, DCH_CTL_CAP="64"))
        subprocess.run([DCH, "--spawn", "svc", "--size", "40x5", "--",
                        "/bin/sh"], env=env, capture_output=True, timeout=15)
        time.sleep(0.3)
        got = ctl1(cport, ["--xray", "svc", "--json"])
        chk("xray serve: --json under DCH_CTL_CAP=64 is cut (why cap)",
              got[:3] == ("ran", 2, "cap") and len(got[3]) == 64, got)
        if mirror:
            s = conn(cport)
            send(s, 0x30, {"argv": ["--xray", "svc", "--follow", "--json"]})
            out, t = b"", None
            s.settimeout(30)    # first frame waits on a loaded machine (LOW-T12)
            try:
                while len(out) < 200:
                    t, pl = frame(s)
                    if t != 0x31:
                        break
                    out += pl
            except (EOFError, OSError):
                pass
            s.close()
            chk("xray serve: --follow under DCH_CTL_CAP=64 streams on "
                  "past it", len(out) >= 200 and t == 0x31, (t, out[:80]))
        stop(cp)
        subprocess.run([DCH, "-k", "svc"], env=env, capture_output=True,
                       timeout=15)

    def wait_up(*names):
        """Poll until each name is a live session (spawn returns first)."""
        end = time.time() + 10
        while time.time() < end and not set(names) <= set(sessions()):
            time.sleep(0.05)

    def follow_cap_checks():
        """#202 (QA 1.56.0 LOW-R4, spec v3.2.4): a device (its address)
        runs at most 2 --xray --follow of one session; a third closes its
        oldest, which ends as a timeout cut does (0x33 exit 2, "timeout").
        The master's 4 subscriber slots stay as they are: a fifth of
        another identity is still busy (QA 1.52.0 LOW-7)."""
        ts()
        p, port, log = serve()
        want = b'{"schema":1,"snapshot":{"schema":1,"session":"'
        for n in ("svf", "svg"):
            subprocess.run([DCH, "--spawn", n, "--size", "40x5", "--",
                            "/bin/sh"], env=env, capture_output=True,
                           timeout=15)
        wait_up("svf", "svg")
        locs, evn = [], [0]

        def settle(k0, m, what="closed by the client; stopping its ctl"):
            """Poll until serve logged m more of `what` (a ctl's client
            close)."""
            end = time.time() + 5
            while time.time() < end and text(log).count(what) < k0 + m:
                time.sleep(0.05)

        def closes(what="closed by the client; stopping its ctl"):
            return text(log).count(what)

        def ran(n):
            return text(log).count(" ctl --xray %s (pid" % n)

        def fl(n="svf", src=None, order=("--follow", "--json"), read=True):
            """A follow from src: its socket, once its dch runs (and, read,
            with its first frame, the snapshot, in fl.first)."""
            k = ran(n)
            s = conn(port, src)
            send(s, 0x30, {"argv": ["--xray", n] + list(order)})
            end = time.time() + 8
            while time.time() < end and ran(n) <= k:
                time.sleep(0.05)
            fl.first = frame(s) if read else None
            return s

        def end_of(s, secs):
            """The 0x33 that ends s's follow within secs, else None."""
            s.settimeout(secs)
            try:
                t, pl = frame_not(s, (0x31, 0x32))
                return (t, pl)
            except socket.timeout:
                return None
            except (EOFError, OSError) as e:
                return ("lost", str(e))

        def event(socks):
            """Each of socks gets a 0x31 (a ref delta) after a line in svf
            that names a new ref."""
            evn[0] += 1
            subprocess.run([DCH, "--send", "svf", "--", "echo see o/r#%d"
                            % (202000 + evn[0])], env=env,
                           capture_output=True, timeout=15)
            got = []
            for s in socks:
                s.settimeout(6)
                try:
                    got.append(frame(s)[0] == 0x31)
                except (socket.timeout, EOFError, OSError):
                    got.append(False)
            return all(got)

        def local():
            """A local --xray svf --json --follow: "following" while it
            runs (its slot), else its exit and stderr."""
            out = os.path.join(tmp, "loc%d" % len(locs))
            lp = subprocess.Popen([DCH, "--xray", "svf", "--json",
                                   "--follow"], env=env,
                                  stdin=subprocess.DEVNULL,
                                  stdout=open(out, "w"),
                                  stderr=subprocess.PIPE)
            locs.append(lp)
            # it ends at once (busy) or writes its snapshot and runs on
            end = time.time() + 8
            while time.time() < end and lp.poll() is None and \
                    len(text(out)) < len(want):
                time.sleep(0.05)
            if lp.poll() is not None:
                return lp.poll(), lp.stderr.read()
            return "following", text(out)[:len(want)].encode()

        timeout = (0x33, b'{"exit":2,"why":"timeout"}')
        # three of one session from one device: the oldest ends as a
        # timeout cut; the two newest (one with its flags the other way
        # round) still run and still deliver an event
        a = fl()
        b = fl(order=("--json", "--follow"))
        c = fl()
        firsts = fl.first
        ea = end_of(a, 5)
        eb, ec = end_of(b, 1), end_of(c, 1)
        check("#202: a third --xray --follow of a session from one device "
              "ends its oldest: 0x33 exit 2, why timeout", ea == timeout)
        check("#202: the two newest still run (no 0x33)",
              eb is None and ec is None and firsts[0] == 0x31
              and firsts[1].startswith(want))
        if mirror:
            check("#202: the two newest still deliver an event",
                  event([b, c]))
        check("#202: the parent says which it closed",
              "the device's oldest --xray --follow of svf" in text(log))
        # another session's follows from the same device do not count
        g1, g2 = fl("svg"), fl("svg")
        check("#202: follows of another session from the device do not "
              "count with these", end_of(b, 1.5) is None
              and end_of(c, 0.2) is None and end_of(g1, 0.2) is None
              and end_of(g2, 0.2) is None)
        k0 = closes()
        for s in (a, b, c, g1, g2):
            s.close()
        settle(k0, 4)
        # QA 1.58.0 LOW-R6: counted by the session the name opens. On a
        # case-insensitive volume SVF opens svf: svf x2 then SVF x2 close
        # both svf; on a case-sensitive one SVF is a session of its own and
        # nothing is closed
        sd = os.path.join(tmp, "dch-%d" % os.getuid())
        alias = os.path.exists(os.path.join(sd, "SVF.sock"))
        if not alias:
            subprocess.run([DCH, "--spawn", "SVF", "--size", "40x5", "--",
                            "/bin/sh"], env=env, capture_output=True,
                           timeout=15)
            wait_up("SVF")
        print("#202 LOW-R6: the socket dir is case-%s" %
              ("insensitive" if alias else "sensitive"))
        k = text(log).count("--follow of SVF")
        a, b = fl(), fl()
        c, d = fl("SVF"), fl("SVF")
        if alias:
            check("#202 LOW-R6: svf x2 then SVF x2 from one device (one "
                  "session, case-insensitive): both svf closed, the SVF "
                  "run", end_of(a, 5) == timeout and end_of(b, 5) == timeout
                  and end_of(c, 0.5) is None and end_of(d, 0.2) is None
                  and text(log).count("--follow of SVF") == k + 2)
            if mirror:
                check("#202 LOW-R6: ... and a local --xray --follow finds a "
                      "slot", local() == ("following", want))
        else:
            check("#202 LOW-R6: svf x2 and SVF x2 from one device (two "
                  "sessions, case-sensitive): none closed",
                  all(end_of(s, 1 if s is a else 0.2) is None
                      for s in (a, b, c, d))
                  and text(log).count("--follow of SVF") == k)
        k0 = closes()
        for s in (a, b, c, d):
            s.close()
        for lp in locs:
            lp.terminate()
            lp.wait(5)
        del locs[:]
        if not alias:
            subprocess.run([DCH, "-k", "SVF"], env=env, capture_output=True,
                           timeout=15)
        settle(k0, 2)
        # another device: its own 2, never closing this device's
        try:
            with socket.socket() as t:
                t.bind(("127.0.0.2", 0))
            two = True
        except OSError:
            two = False
            print("skip #202 two devices (no 127.0.0.2 here: macOS lo0 "
                  "has only 127.0.0.1 unless aliased)")
        if two:
            d1, d2 = fl(), fl()
            o1, o2 = fl(src="127.0.0.2"), fl(src="127.0.0.2")
            check("#202: two devices, 2 follows each: none closed",
                  all(end_of(s, 1 if s is d1 else 0.2) is None
                      for s in (d1, d2, o1, o2)))
            o3 = fl(src="127.0.0.2")
            check("#202: a third from one device closes its own oldest "
                  "only", end_of(o1, 5) == timeout
                  and all(end_of(s, 0.5 if s is d1 else 0.2) is None
                          for s in (d1, d2, o2, o3)))
            k0 = closes()
            for s in (d1, d2, o1, o2, o3):
                s.close()
            settle(k0, 4)
        if mirror:
            # 4 that never read, from one device: 2 master slots stay free
            k = text(log).count("--follow of svf")
            st = [fl(read=False) for _ in range(4)]
            end = time.time() + 8
            while time.time() < end and \
                    text(log).count("--follow of svf") < k + 2:
                time.sleep(0.05)
            time.sleep(0.5)
            check("#202: a device's 4 stalled follows leave a local "
                  "--xray --follow a slot (not busy, LOW-R4)",
                  local() == ("following", want))
            # a follow that never read is cut as "closed" on its blocked
            # write, not seen as a client close: it ends "after the close"
            # (the device's 2 older ones were cut as timeout already)
            done = "ctl done after the close"
            k0 = closes(done)
            for s in st:
                s.close()
            for lp in locs:
                lp.terminate()
                lp.wait(5)
            del locs[:]
            settle(k0, 2, done)
            # 2 local followers and 2 of the device fill the 4 slots: the
            # device's third does not get busy for its own closing one
            l1, l2 = local(), local()
            a, b = fl(), fl()
            c = fl()
            firsts = fl.first
            check("#202: with the 4 slots full, the device's third gets "
                  "its snapshot, not busy",
                  l1 == l2 == ("following", want) and firsts[0] == 0x31
                  and firsts[1].startswith(want) and end_of(a, 5) == timeout
                  and end_of(c, 0.5) is None)
            check("#202: ... and runs on: an event reaches it", event([b, c]))
            check("#202: a fifth of another identity is still busy "
                  "(LOW-7 stands)", local()[0] == 1)
            k0 = closes()
            for s in (a, b, c):
                s.close()
            for lp in locs:
                lp.terminate()
                lp.wait(5)
            del locs[:]
            settle(k0, 2)
            # 4 local followers: the device's first is busy, after one run
            # more (its own older one might have been closing)
            ls = [local() for _ in range(4)]
            k = text(log).count("busy at its start")
            got = ctl1(port, ["--xray", "svf", "--follow", "--json"])
            check("#202: the slots full of others: a device's follow is "
                  "busy, once retried",
                  all(x == ("following", want) for x in ls)
                  and got == ("ran", 1, None, b"", b"dch: busy\n")
                  and text(log).count("busy at its start") == k + 1)
            for lp in locs:
                lp.terminate()
                lp.wait(5)
        stop(p)
        for n in ("svf", "svg"):
            subprocess.run([DCH, "-k", n], env=env, capture_output=True,
                           timeout=15)

    try:
        mirror = subprocess.run([DCH, "--build"], env=env, capture_output=True,
                                text=True).stdout.strip() == "full"

        # --- the goldens, every fixture, --mutating ----------------------
        # dch's own (17+, #114) with a "dch_serve" key need a server started
        # their way: plain run.py skips them (their requires_op is an op no
        # server names), so each group runs here against its own dch serve.
        # --read, --keys, --follow (dch_mirror) are the full build's.
        groups = {}
        gdir = os.path.dirname(RUNPY)
        for name in sorted(os.listdir(gdir)):
            if not name.endswith(".json"):
                continue
            with open(os.path.join(gdir, name)) as f:
                fx = json.load(f)
            if fx.get("dch_mirror") and not mirror:
                continue
            key = json.dumps(fx.get("dch_serve"), sort_keys=True)
            if "dch_serve" in fx:
                fx["requires_op"] = "ctl"
            groups.setdefault(key, []).append(fx)

        def golden(port, fxs, tag):
            d = os.path.join(tmp, "golden-" + tag)
            os.makedirs(d)
            for fx in fxs:
                with open(os.path.join(d, fx["id"] + ".json"), "w") as f:
                    json.dump(fx, f)
            r = subprocess.run([sys.executable, RUNPY, "127.0.0.1:%d" % port,
                                "--mutating", "--fixtures", d],
                               capture_output=True, text=True, timeout=180)
            if r.returncode or r.stdout.count("PASS ") != len(fxs):
                print(r.stdout + r.stderr)
            return r.returncode == 0 and r.stdout.count("PASS ") == len(fxs)

        ts()
        p, port, log = serve("--allow-create")
        check("serves on a loopback test port", port is not None)
        main_fx = groups.pop("null")
        check("golden fixtures 01-15, 17-34 and 39-42 pass (--mutating, %d)"
              % len(main_fx), len(main_fx) == 37 - 7 * (not mirror)
              and golden(port, main_fx, "main"))
        check("the bypass is logged loudly",
              "WARNING: DCH_SERVE_TEST_LOOPBACK=1" in text(log))
        for n, (key, fxs) in enumerate(sorted(groups.items())):
            cfg = json.loads(key)
            # ASan (DCH_TEST_NO_BUDGET): 37's --spawn alone can take ~1 s, past
            # the 800 ms ctl timeout; 38 still ends by the (longer) timeout
            if os.environ.get("DCH_TEST_NO_BUDGET") and \
                    "DCH_CTL_TIMEOUT_MS" in cfg["env"]:
                cfg["env"]["DCH_CTL_TIMEOUT_MS"] = "4000"
            gp, gport, _ = serve(*cfg["args"], e=dict(benv, **cfg["env"]))
            check("golden %s pass against dch serve %s %s"
                  % (", ".join(fx["id"][:2] for fx in fxs),
                     " ".join(cfg["args"]) or "(no flags)",
                     " ".join("%s=%s" % kv for kv in cfg["env"].items())),
                  gport is not None and golden(gport, fxs, str(n)))
            stop(gp)
        check("golden 35-38 and 43: every server-config group ran",
              sum(len(v) for v in groups.values()) == 5 - 2 * (not mirror))

        # --- QA 1.55.0 LOW-5 (#180): TCP keepalive on serve's connections,
        # so a peer gone with no FIN (its idle --follow holding a session's
        # subscriber slots) is closed in about 30 s. lsof -T f shows socket
        # options on macOS; where it does not, the check is skipped.
        ka = conn(port)
        send(ka, 0x08, {"proto": "1.0"})
        frame(ka)
        # a slow (ASan) runner may not have accepted/listed serve's side yet
        for _ in range(10):
            try:
                lo = subprocess.run(
                    ["lsof", "-nP", "-iTCP:%d" % port, "-T", "f"],
                    capture_output=True, text=True, timeout=20).stdout
            except (OSError, subprocess.TimeoutExpired):
                lo = ""
            side = [ln for ln in lo.splitlines()
                    if "127.0.0.1:%d->" % port in ln]
            if side or "SO=" not in lo:
                break
            time.sleep(0.3)
        if "SO=" in lo:
            # lsof prints the keepalive timer in ms (15022 seen for 15 s)
            ka_ms = [re.search(r"KEEPALIVE=(\d+)", ln) for ln in side]
            check("LOW-5: serve's end of a connection has SO_KEEPALIVE "
                  "(15 s idle)", side and all(
                      m and 14000 <= int(m.group(1)) <= 16000
                      for m in ka_ms), lo)
        else:
            print("  skip LOW-5: lsof shows no socket options here")
        ka.close()

        # --- 0x18 ---------------------------------------------------------
        s = conn(port)
        send(s, 0x08, {"proto": "1.0"})
        t, pl = frame(s)
        info = json.loads(pl)
        check("0x18 hello keys", t == 0x18 and info.get("server") == "dch"
              and info.get("proto") == "1.1" and info.get("hostname")
              and info.get("name") and info.get("os")
              and re.fullmatch(r"[0-9a-f]{64}", info.get("device_id", "")))
        check("ops lists create, create_group (and ctl, ctl-cancel, xray) "
              "with --allow-create", info.get("ops")
              == ["create", "create_group", "ctl", "ctl-block",
                  "ctl-block-act", "ctl-cancel",
                  "ctl-dirs", "ctl-files", "ctl-interrupt", "ctl-manage", "ctl-put",
                  "ctl-revive-model", "ctl-say-stdin", "ctl-stdin", "ctl-tail", "ctl-tell",
                  "watch", "xray", "xray-recent"])
        send(s, 0x08, {"proto": "2.0"})
        t, pl = frame(s)
        check("a newer proto major gets 0x13",
              t == 0x13 and "newer" in json.loads(pl)["message"])
        # an oversize control frame (over the 64 KiB guard) closes
        s.sendall(struct.pack(">BI", 0x03, 70000))
        got = b""
        try:
            while True:
                c = s.recv(65536)
                if not c:
                    break
                got += c
        except (ConnectionResetError, socket.timeout):
            pass
        check("an oversize control frame closes the connection",
              got.startswith(b"\x13") or got == b"")
        s.close()
        dev1 = info["device_id"]

        # --- ctl (#114): its own connection; a client close ends its dch --
        subprocess.run([DCH, "--spawn", "svc-ctl", "--size", "20x2", "--",
                        "/bin/cat"], env=env, capture_output=True, timeout=15)
        s = conn(port)
        send(s, 0x01, {"name": "svc-ctl", "cols": 20, "rows": 2})
        frame(s)
        send(s, 0x30, {"argv": ["--status", "svc-ctl"]})
        t, pl = frame_not(s)
        check("a 0x30 on an attached connection is a 0x13",
              t == 0x13 and json.loads(pl)["message"]
              == "ctl needs its own connection")
        s.close()
        if mirror:
            # --follow runs until stopped (the mirror's: lite has none)
            s = conn(port)
            send(s, 0x30, {"argv": ["--follow", "svc-ctl"]})
            t, _ = frame(s)
            s.close()
            gone, end = False, time.time() + 5
            while time.time() < end and not gone:
                m = re.search(r"ctl --follow svc-ctl \(pid (\d+)\)",
                              text(log))
                if m and "closed by the client; stopping its ctl" in \
                        text(log):
                    try:
                        os.kill(int(m.group(1)), 0)	# a probe only
                    except ProcessLookupError:
                        gone = True
                time.sleep(0.05)
            check("--follow streams; the client's close ends that dch",
                  t == 0x31 and gone)
            # #118: a 0x34, then the FIN at once: the 0x33 still comes
            s = conn(port)
            send(s, 0x30, {"argv": ["--follow", "svc-ctl"]})
            frame(s)
            send(s, 0x34)
            s.shutdown(socket.SHUT_WR)
            try:
                t, pl = frame_not(s, (0x10, 0x31))
            except (EOFError, OSError):
                t, pl = None, b""
            check("a 0x34 then the FIN: 0x33 why cancel, then the close",
                  t == 0x33 and json.loads(pl) == {"exit": 2, "why": "cancel"}
                  and s.recv(1) == b"")
            s.close()
        subprocess.run([DCH, "-k", "svc-ctl"], env=env, capture_output=True,
                       timeout=15)

        # --- #126: the real dch --run and --say, cut by the close or a 0x34
        # with their text in a fake Claude's composer (every Enter eaten,
        # so the gate is still re-Entering): the text is taken back out,
        # nothing is sent, and the dch ends at once, not 660 s later.
        if mirror:
            fb, fc = os.path.join(tmp, "fbin"), os.path.join(tmp, "fc")
            for d in (fb, fc, os.path.join(home, ".claude", "sessions")):
                os.makedirs(d, exist_ok=True)
            shutil.copy(os.path.join(HERE, "fake_claude.py"),
                        os.path.join(fb, "claude"))
            os.chmod(os.path.join(fb, "claude"), 0o755)
            cenv = dict(env, FAKE_CLAUDE_DIR=fc, DCH_AGENT_REENTER_MS="5000",
                        PATH="%s:%s" % (fb, env["PATH"]))
            p, cport, clog = serve(e=dict(benv, **{k: cenv[k] for k in (
                "FAKE_CLAUDE_DIR", "DCH_AGENT_REENTER_MS", "PATH")}))
            check("#126: a serve for the real --run/--say cut starts",
                  cport is not None)

            def screen(n):
                return subprocess.run([DCH, "--read", n], env=cenv,
                                      capture_output=True, text=True,
                                      timeout=15).stdout

            def composer(n, t):
                return any(l.startswith("\u276f") and
                           t in l.replace("\xa0", " ")
                           for l in screen(n).splitlines())

            def wait(fn, secs):
                end = time.time() + secs
                while time.time() < end and not fn():
                    time.sleep(0.1)
                return fn()

            def empty(n):
                return '\u276f Try "fix the tests"' in \
                    screen(n).replace("\xa0", " ")

            # #128: the last --say's first line is short, so "Hi," is all
            # that is left before the last Ctrl-Us; it must still go
            for k, (verb, cancel, msg) in enumerate(
                    (("run", False, None), ("run", True, None),
                     ("say", False, None), ("say", True, None),
                     ("say", False, "Hi,\n\nThanks! Please review the "
                      "change on the branch and tell me what breaks."))
                    if cport else ()):
                n = "svc-cl%d" % k
                with open(os.path.join(fc, n + ".ctl"), "w") as f:
                    json.dump({"eat_enters": 99}, f)
                subprocess.run([DCH, "--spawn", n, "--size", "100x30",
                                "claude"], env=cenv, capture_output=True,
                               timeout=15)
                up = wait(lambda: "auto mode on" in screen(n), 15)
                msg = msg or "cut %s %d" % (verb, k)
                argv = ["--run", n, "--"] + msg.split(" ") if verb == "run" \
                    else ["--say", n, "--json", "--"] + msg.split(" ")
                s = conn(cport)
                send(s, 0x30, {"argv": argv})
                held = wait(lambda: composer(n, msg.split("\n")[0]), 15)
                t0 = time.time()
                if cancel:
                    send(s, 0x34)
                    try:
                        s.settimeout(30)
                        t, pl = frame_not(s, (0x31, 0x32))
                    except (EOFError, OSError):
                        t, pl = None, b""
                    ended = t == 0x33 and json.loads(pl) == {
                        "exit": 2, "why": "cancel"}
                else:
                    done = r"ctl done after the close: dch exit 1"
                    before = len(re.findall(done, text(clog)))
                    s.close()
                    ended = wait(lambda: len(re.findall(done, text(clog)))
                                 > before, 30)
                secs = time.time() - t0
                if cancel:
                    s.close()
                gone = wait(lambda: empty(n), 5)
                lines = []
                try:
                    with open(os.path.join(fc, n + ".log")) as f:
                        lines = [json.loads(l) for l in f if l.strip()]
                except OSError:
                    pass
                sent = [e for e in lines if e["ev"] == "line"]
                check("#126: the real --%s%s cut by %s mid-gate: taken back "
                      "out of the composer, nothing sent, dch ended (%.1f s%s)"
                      % (verb, " (#128: a short first line)" if "\n" in msg
                         else "", "a 0x34" if cancel else "the close", secs,
                         "" if gone and not sent else
                         "; the composer still holds it" if not gone else
                         "; it was sent"),
                      up and held and ended and gone and not sent and
                      secs < 10)
                subprocess.run([DCH, "-k", n], env=cenv, capture_output=True,
                               timeout=15)
            stop(p)

        manage_checks(L, mirror)

        # --- #118: a warm ctl connection takes no attach, watch or kill --
        for t0, body in ((0x01, {"name": "svc-x", "cols": 20, "rows": 2}),
                         (0x2e, {}), (0x04, {"name": "svc-x"})):
            s = conn(port)
            send(s, 0x30, {"argv": ["--history", "--json"]})
            t = frame_not(s, (0x31, 0x32))[0]
            send(s, t0, body)
            try:
                t2, pl = frame(s)
                gone = s.recv(1) == b""
            except (EOFError, OSError):
                t2, pl, gone = None, b"", False
            check("a warm ctl connection refuses 0x%02x, then the close" % t0,
                  t == 0x33 and t2 == 0x13 and gone and
                  b"only ctl frames" in pl)
            s.close()

        # --- half-close: the reply still comes ---------------------------
        s = conn(port)
        send(s, 0x03)
        s.shutdown(socket.SHUT_WR)
        t, pl = frame(s)
        check("a half-closed client still gets its 0x11", t == 0x11
              and isinstance(json.loads(pl), list))
        check("then the FIN", s.recv(1) == b"")
        s.close()

        # --- with --allow-create, attach is attach-or-create --------------
        s = conn(port)
        send(s, 0x01, {"name": "svc-made", "cols": 80, "rows": 24})
        t, _ = frame(s)
        check("create on: attach to a new name starts it",
              t == 0x10 and "svc-made" in sessions())
        s.close()

        # --- INFO-2 (#120): no new session takes a session_id's shape ----
        for typ, nm in ((0x01, "m0123456789abcdef"),
                        (0x02, "m0123456789abcdef"),
                        (0x01, " m0123456789abcdef"),
                        (0x02, "m0123456789abcdef "),
                        # LOW-1 (QA 1.45.1): any case
                        (0x02, "M0123456789ABCDEF"),
                        (0x01, "m0123456789ABCdef")):
            s = conn(port)
            send(s, typ, {"name": nm, "cols": 80, "rows": 24})
            t, pl = frame_not(s)
            check("%s refuses a name shaped like a session_id (%r)"
                  % ("attach-or-create" if typ == 1 else "create", nm),
                  t == 0x13 and "looks like a session_id" in
                  json.loads(pl)["message"] and
                  nm not in sessions())
            s.close()
        for alias in ("m0123456789abcdef", " m0123456789abcdef\t",
                      "M0123456789ABCDEF"):
            s = conn(port)
            send(s, 0x06, {"name": "svc-made", "alias": alias})
            t, pl = frame_not(s)
            check("0x06 rename refuses an alias shaped like a session_id "
                  "(%r: padding trimmed)" % alias,
                  t == 0x13 and "looks like a session_id" in
                  json.loads(pl)["message"])
            s.close()

        # --- #972: 0x04 and 0x06 never leave this machine ----------------
        # "far" is a known host: a plain dch -k far:x dials it
        far = socket.create_server(("127.0.0.1", 0))
        far.settimeout(0.3)

        def dialled():
            try:
                far.accept()[0].close()
                return 1 + dialled()
            except socket.timeout:
                return 0

        with open(env["DCH_CONFIG"], "x") as f:   # none so far
            f.write("remote_hosts = far=127.0.0.1:%d\n"
                    % far.getsockname()[1])
        fenv = {k: v for k, v in env.items() if k != "DCH_NO_REMOTE"}
        p2 = subprocess.Popen([DCH, "-k", "far:x"], env=fenv,
                              stdout=subprocess.DEVNULL,
                              stderr=subprocess.DEVNULL)
        end = time.time() + 20
        n = 0
        while not n and time.time() < end:
            n = dialled()
        p2.wait(30)
        check("dch -k far:x itself goes to the host far", n > 0)
        dialled()
        for typ, rq in ((0x04, {"name": "far:x"}),
                        (0x06, {"name": "far:x", "alias": "z"})):
            s = conn(port)
            send(s, typ, rq)
            try:
                got = frame_not(s)
            except (EOFError, socket.timeout):
                got = None
            check("0x%02x of far:x, no such session here: nothing is sent "
                  "to far" % typ, got == (0x14, b"") and not dialled())
            s.close()
        subprocess.run([DCH, "--spawn", "far:here", "--size", "80x24", "sh"],
                       env=dict(env, DCH_NO_REMOTE="1"), capture_output=True,
                       timeout=30)
        s = conn(port)
        send(s, 0x06, {"name": "far:here", "alias": "z"})
        frame_not(s)
        r = subprocess.run([DCH, "--ls-json"], env=env, text=True,
                           capture_output=True, timeout=30)
        check("0x06 of a session here named far:here sets its alias",
              [x["alias"] for x in json.loads(r.stdout)
               if x["name"] == "far:here"] == ["z"])
        s.close()
        s = conn(port)
        send(s, 0x04, {"name": "far:here"})
        frame_not(s)
        check("0x04 of it ends it", "far:here" not in sessions() and
              not dialled())
        s.close()
        far.close()
        os.unlink(env["DCH_CONFIG"])

        # --- create with a command, exit code ----------------------------
        s = conn(port)
        send(s, 0x02, {"name": "svc-create", "cols": 80, "rows": 24,
                       "command": ["/bin/sh", "-c", "exit 3"]})
        try:
            t, pl = frame_not(s)
            code = json.loads(pl).get("code") if t == 0x12 else None
            # the code is the dch client's (as Prosper's), not the command's
            check("create runs its command; its end is 0x12 {code}",
                  isinstance(code, int))
            check("then the FIN", s.recv(1) == b"")
        except (EOFError, socket.timeout):
            check("create runs its command; its end is 0x12 {code}", False)
        s.close()

        # --- retire: the newest attach wins ------------------------------
        r = subprocess.run([DCH, "--spawn", "svc-ret", "--size", "80x24",
                            "sh"], env=env, capture_output=True, timeout=30)
        check("spawned a session to attach", r.returncode == 0)
        # A lite build has no mirror to replay, and an idle sh (dash) does
        # not repaint on its own: a newline makes it print a prompt.
        a = conn(port)
        send(a, 0x01, {"name": "svc-ret", "cols": 80, "rows": 24})
        send(a, 0x10, b"\n")
        t, _ = frame(a)
        check("attach streams 0x10", t == 0x10)
        b = conn(port)
        send(b, 0x01, {"name": "svc-ret", "cols": 80, "rows": 24})
        send(b, 0x10, b"\n")
        t, _ = frame(b)
        got = []
        try:
            while True:
                t, pl = frame(a)
                if t != 0x10:
                    got.append((t, pl))
        except (EOFError, ConnectionResetError):
            got.append("eof")
        except socket.timeout:
            got.append("timeout")
        # #102: the retired attach is told why, its own class: no retry
        ok = got == [(0x13, TAKEN), "eof"]
        check("a newer attach retires the older: one 0x13 \"taken\", then "
              "EOF, no 0x12", ok)
        if not ok:
            print("       %r" % got)

        # --- #230: 0x12 says "why":"detach" only while the session lives:
        # a SIGKILLed master leaves its socket file, and that is no detach.
        # #271: killed with the client's keys unread (stopped first), Linux
        # gives the client one ECONNRESET before the EOF: still the end, 0.
        for i, how in enumerate(("dch -d", "SIGKILL", "SIGKILL, keys unread")):
            nm = "svc-why-%d" % i
            r = subprocess.run([DCH, "--spawn", nm, "--size", "80x24", "sh"],
                               env=env, capture_output=True, timeout=30)
            a = conn(port)
            send(a, 0x01, {"name": nm, "cols": 80, "rows": 24})
            send(a, 0x10, b"\n")
            # up: the session's prompt came through the client. A first
            # 0x10 alone can be the pty's echo of the "\n" before the client
            # has connected (slow under ASan, #271): a kill then lands
            # before the attach, and this -n client starts a new session.
            out = b""
            while r.returncode == 0 and b"$" not in out:
                t, pl = frame(a)
                if t != 0x10:
                    break
                out += pl
            up = b"$" in out
            sock = "%s.sock" % nm
            ps = subprocess.run(["ps", "-eo", "pid,command"],
                                capture_output=True, text=True, errors="replace").stdout
            pids = [int(ln.split()[0]) for ln in ps.splitlines()
                    if "--master-of" in ln and tmp in ln and
                    "/%s -- " % sock in ln]
            if how == "dch -d":
                subprocess.run([DCH, "-d", nm], env=env, capture_output=True,
                               timeout=10)
            elif len(pids) == 1:
                if how.endswith("unread"):
                    os.kill(pids[0], signal.SIGSTOP)
                    send(a, 0x10, b"x")
                    time.sleep(0.5)	# the client pushes it, unread
                os.kill(pids[0], signal.SIGKILL)	# our session's master
            try:
                t, pl = frame_not(a)
                end = json.loads(pl) if t == 0x12 else (t, pl)
            except (EOFError, OSError) as e:
                end = repr(e)
            a.close()
            want = {"code": 0, "why": "detach"} if how == "dch -d" else \
                {"code": 0}
            check("#230: the attach ended by %s: 0x12 %s" % (how, want),
                  up and len(pids) == 1 and end == want)
            if end != want:
                print("       %r %r" % (pids, end))
            if how == "dch -d":
                subprocess.run([DCH, "-k", nm], env=env, capture_output=True,
                               timeout=10)

        # --- list rows: meta allowlisted and re-encoded -------------------
        meta = {"prs": {"merged": 2, "open": [
            {"url": "https://github.com/o/r/pull/5", "title": "T"},
            {"url": "https://evil.example/o/r/pull/6", "title": "X"},
            {"url": "https://github.com/o/r/pull/7/files", "title": "Y"},
            # #825: every status key valid
            {"url": "https://github.com/o/r/pull/8", "title": "S",
             "ci": "fail", "review": "changes_requested", "threads": 2,
             "threads_total": 5, "approvals": 1, "comments": 7,
             "approvers": ["al-1", "bad login!", "bo"], "draft": True,
             "mergeable": "conflict", "autoMerge": True, "extra": 1},
            # #825: every status key invalid
            {"url": "https://github.com/o/r/pull/9", "title": "N",
             "ci": "green", "review": "ok", "threads": -1,
             "threads_total": -2, "approvals": 1.5, "comments": "3",
             "approvers": [], "draft": False, "mergeable": "clean",
             "autoMerge": "yes"},
            {"url": "https://github.com/o/r/pull/10", "title": "M",
             "ci": "pass", "review": "required", "threads": 0,
             "approvers": ["u%d" % k for k in range(25)] + [7, "x" * 40],
             "mergeable": None, "autoMerge": False},
            {"url": "https://github.com/o/r/pull/11", "title": "E",
             "approvers": ["", "bad_login", 5], "ci": "pending",
             "review": "approved"}],
            "checked": 1700000000, "open_total": 6}}
        r = subprocess.run([DCH, "--meta", "svc-ret", json.dumps(meta)],
                           env=env, capture_output=True, timeout=10)
        # #714: group and group_manual on every row, null when none
        with open(env["DCH_CONFIG"], "a") as f:
            f.write("\ngroup = Ops = ^svc-nomatch$\n")
        rg = subprocess.run([DCH, "--group-set", "svc-ret", "ops"], env=env,
                            capture_output=True, timeout=10)
        c = conn(port)
        send(c, 0x03)
        t, pl = frame(c)
        c.close()
        rows = {x.get("name"): x for x in json.loads(pl)}
        row = rows.get("svc-ret", {})
        check("0x11 rows: meta keeps only github pull urls",
              r.returncode == 0 and row.get("meta", {}).get("prs", {}).get(
                  "open", [{}])[0] == {"num": 5, "repo": "o/r", "title": "T",
                                       "url": "https://github.com/o/r/pull/5"})
        want = {"prs": {"checked": 1700000000, "merged": 2, "open": [
            {"num": 5, "repo": "o/r", "title": "T",
             "url": "https://github.com/o/r/pull/5"},
            {"approvals": 1, "approvers": ["al-1", "bo"], "autoMerge": True,
             "ci": "fail", "comments": 7, "draft": True,
             "mergeable": "conflict", "num": 8, "repo": "o/r",
             "review": "changes_requested", "threads": 2, "threads_total": 5,
             "title": "S", "url": "https://github.com/o/r/pull/8"},
            {"num": 9, "repo": "o/r", "title": "N",
             "url": "https://github.com/o/r/pull/9"},
            {"approvers": ["u%d" % k for k in range(20)], "ci": "pass",
             "num": 10, "repo": "o/r", "review": "required", "threads": 0,
             "title": "M", "url": "https://github.com/o/r/pull/10"},
            {"ci": "pending", "num": 11, "repo": "o/r",
             "review": "approved", "title": "E",
             "url": "https://github.com/o/r/pull/11"}],
            "open_total": 6}}
        check("#825: 0x11 rows: meta keeps the PR status keys, validated",
              row.get("meta") == want, row.get("meta"))
        check("#714: 0x11 rows: group and group_manual, the manual Ops",
              rg.returncode == 0 and row.get("group") == "Ops" and
              row.get("group_manual") == "Ops", row)
        check("#714: 0x11 rows: a row with no group has both null",
              all(x.get("group", 1) is None and
                  x.get("group_manual", 1) is None
                  for n, x in rows.items() if n != "svc-ret") and
              len(rows) > 1, rows)
        # #766: a shell's pending schedules, 0, once its master's pass ran
        end = time.time() + 15
        while time.time() < end and rows.get("svc-ret", {}).get(
                "schedules") is None:
            time.sleep(0.3)
            c = conn(port)
            send(c, 0x03)
            t, pl = frame(c)
            c.close()
            rows = {x.get("name"): x for x in json.loads(pl)}
        check("#766: 0x11 rows: a shell's \"schedules\":0",
              rows.get("svc-ret", {}).get("schedules") == 0, rows)
        check("0x11 rows: keys sorted, compact",
              pl == json.dumps(json.loads(pl), sort_keys=True,
                               separators=(",", ":"),
                               ensure_ascii=False).encode())
        # #825: invalid checked / open_total are dropped; alone they keep
        # no meta (no open pull, no merged count)
        for bad, wantm in (
                ({"checked": 0, "open_total": -1, "merged": 1, "open": []},
                 {"prs": {"merged": 1, "open": []}}),
                ({"checked": 1.5, "open_total": "2", "merged": 0},
                 {"prs": {"merged": 0, "open": []}}),
                ({"checked": 5, "open_total": 3, "open": []}, None)):
            subprocess.run([DCH, "--meta", "svc-ret",
                            json.dumps({"prs": bad})], env=env,
                           capture_output=True, timeout=10)
            c = conn(port)
            send(c, 0x03)
            t, pl = frame(c)
            c.close()
            got = {x.get("name"): x for x in json.loads(pl)}.get(
                "svc-ret", {}).get("meta")
            check("#825: 0x11 rows: meta of %r is %r" % (bad, wantm),
                  got == wantm, got)

        # --- #722: "shells", the live background shells' count ------------
        # A "Claude" (a python the sessions record names) with 2 shells
        # whose stdout is <tmp>/claude-<uid>/<project>/<sid>/tasks/<id>.output
        shsid = "72272272-2272-4272-8272-722722722722"
        td = os.path.join(tmp, "claude-%d" % os.getuid(), "-tmp-proj", shsid,
                          "tasks")
        os.makedirs(td)
        subprocess.run([DCH, "--spawn", "svc-sh", "--size", "80x24",
                        sys.executable, "-c",
                        "import subprocess as sp,time\n"
                        "for i in (1, 2):\n"
                        " sp.Popen(['sleep','40'],stdin=sp.DEVNULL,"
                        "stdout=open('%s/s%%d.output'%%i,'ab'))\n"
                        "time.sleep(40)" % td], env=env,
                       capture_output=True, timeout=30)
        cmdj = subprocess.run([DCH, "--cmd", "svc-sh"], env=env,
                              capture_output=True, text=True, timeout=10)
        shpid = json.loads(cmdj.stdout)["pid"]
        st = subprocess.run(["/bin/ps", "-o", "lstart=", "-p", str(shpid)],
                            capture_output=True, text=True,
                            env={"LC_ALL": "C", "TZ": "UTC"}).stdout.strip()
        sd = os.path.join(home, ".claude", "sessions")
        os.makedirs(sd, exist_ok=True)
        with open(os.path.join(sd, "%d.json" % shpid), "w") as f:
            json.dump({"pid": shpid, "sessionId": shsid, "cwd": tmp,
                       "procStart": st, "version": "2.1.0",
                       "kind": "interactive", "status": "idle",
                       "statusUpdatedAt": 1}, f)

        def shrows(first):
            c = conn(port)
            send(c, *first)
            t, pl = frame(c)
            c.close()
            return {x.get("name"): x for x in json.loads(pl)}
        end = time.time() + 15
        while time.time() < end and shrows((0x03,)).get(
                "svc-sh", {}).get("shells") != 2:
            time.sleep(0.2)
        for what, first in (("0x11 list", (0x03,)),
                            ("0x2e watch push", (0x2e, {"device_id": "t722"}))):
            rows = shrows(first)
            check("#722: %s: a session with 2 live shells has \"shells\":2"
                  % what, rows.get("svc-sh", {}).get("shells") == 2, rows)
            check("#722: %s: a session with none has no shells key" % what,
                  "svc-ret" in rows and "shells" not in rows["svc-ret"], rows)

        # --- #961: claude_foreground and state_reason ---------------------
        # svc-sh's "Claude" waits, its reason over 200 characters with a
        # 4-byte one at the cut; svc-bg's is a background job of its shell
        bgpid = os.path.join(tmp, "bg961.pid")
        subprocess.run([DCH, "--spawn", "svc-bg", "--size", "80x24",
                        "/bin/sh", "-c", "set -m; sleep 60 & echo $! >%s.t; "
                        "mv %s.t %s; wait" % ((bgpid,) * 3)], env=env,
                       capture_output=True, timeout=30)
        end = time.time() + 10
        while time.time() < end and not os.path.exists(bgpid):
            time.sleep(0.05)
        with open(bgpid) as f:
            bgp = int(f.read())

        def rec961(pid, sid, status, **kw):
            st = subprocess.run(["/bin/ps", "-o", "lstart=", "-p", str(pid)],
                                capture_output=True, text=True,
                                env={"LC_ALL": "C", "TZ": "UTC"})
            p = os.path.join(sd, "%d.json" % pid)
            with open(p + ".t", "w", encoding="utf-8") as f:
                json.dump(dict({"pid": pid, "sessionId": sid, "cwd": tmp,
                                "procStart": st.stdout.strip(),
                                "version": "2.1.0", "kind": "interactive",
                                "status": status, "statusUpdatedAt": 2}, **kw),
                          f, ensure_ascii=False)
            os.rename(p + ".t", p)
        rec961(shpid, shsid, "waiting",
               waitingFor="x" * 199 + "\U0001f600" * 10)
        rec961(bgp, "96196196-1961-4961-8961-961961961961", "idle")
        end = time.time() + 15
        while time.time() < end:
            rows = shrows((0x03,))
            if "state_reason" in rows.get("svc-sh", {}) and \
                    "claude_foreground" in rows.get("svc-bg", {}):
                break
            time.sleep(0.2)
        for what, first in (("0x11 list", (0x03,)),
                            ("0x2e watch push", (0x2e, {"device_id": "t961"}))):
            rows = shrows(first)
            front, back, none = (rows.get(k, {}) for k in (
                "svc-sh", "svc-bg", "svc-ret"))
            check("#961: %s: a blocked Claude in front: claude_foreground "
                  "true, its reason's first 200 characters" % what,
                  front.get("state") == "blocked" and
                  front.get("claude_foreground") is True and
                  front.get("state_reason") == "x" * 199 + "\U0001f600", front)
            check("#961: %s: one in the background: false, no reason key"
                  % what, back.get("claude_foreground") is False and
                  "state_reason" not in back, back)
            check("#961: %s: a shell has neither key" % what, none and
                  not {"claude_foreground", "state_reason"} & set(none), none)
            check("#961: %s: keys sorted" % what,
                  all(list(x) == sorted(x) for x in rows.values()), rows)
        subprocess.run([DCH, "-k", "svc-bg"], env=env, capture_output=True,
                       timeout=10)
        subprocess.run([DCH, "-k", "svc-sh"], env=env, capture_output=True,
                       timeout=10)

        # --- #723: create in a config group (Ops above) -------------------
        def lsrow(nm):
            r = subprocess.run([DCH, "--ls-json"], env=env,
                               capture_output=True, text=True, timeout=10)
            try:
                return {x["name"]: x for x in json.loads(r.stdout)}.get(nm)
            except ValueError:
                return None

        def until(f, n=50):
            for _ in range(n):
                v = f()
                if v:
                    return v
                time.sleep(0.1)
            return f()

        def ctl_end(argv):
            s = conn(port)
            s.settimeout(30)    # a --spawn on a loaded machine (#950)
            send(s, 0x30, {"argv": argv})
            err = b""
            try:
                while True:
                    t, pl = frame(s)
                    if t == 0x32:
                        err += pl
                    elif t != 0x31:
                        break
            except EOFError:
                t, pl = None, b""
            s.close()
            return t, pl, err

        def gone_after(s):
            try:
                return s.recv(1) == b""
            except OSError:
                return True

        s = conn(port)
        send(s, 0x02, {"name": "svc-g1", "cols": 80, "rows": 24,
                       "group": "ops", "command": ["sleep", "600"]})
        row = until(lambda: lsrow("svc-g1"))
        check("#723: 0x02 with a config group (any case) creates the "
              "session in it: group and group_manual Ops",
              row and row.get("group") == "Ops" and
              row.get("group_manual") == "Ops", row)
        s.close()
        s = conn(port)
        send(s, 0x02, {"name": "svc-g2", "cols": 80, "rows": 24,
                       "group": "Nope", "command": ["sleep", "600"]})
        t, pl = frame_not(s)
        check("#723: 0x02 with no such group: a coded 0x13 no_group",
              t == 0x13 and json.loads(pl) == {
                  "code": "no_group",
                  "message": "no such group in the config"}, (t, pl))
        check("#723: then the connection closes", gone_after(s))
        s.close()
        time.sleep(0.5)
        check("#723: and no session started", lsrow("svc-g2") is None)
        for bad in (5, None, ["Ops"], {"n": "Ops"}, True):
            s = conn(port)
            send(s, 0x02, {"name": "svc-g3", "group": bad})
            t, pl = frame_not(s)
            check("#723: 0x02 group %r is a malformed request" % (bad,),
                  t == 0x13 and "malformed create request" in
                  json.loads(pl)["message"], (t, pl))
            s.close()
        # NIT-XI9 (#729): a group over 255 B is no group's name; a NUL stays
        # malformed
        s = conn(port)
        send(s, 0x02, {"name": "svc-g3", "group": "g" * 300})
        t, pl = frame_not(s)
        check("#729: 0x02 group over 255 B: the coded 0x13 no_group",
              t == 0x13 and json.loads(pl).get("code") == "no_group", (t, pl))
        s.close()
        s = conn(port)
        send(s, 0x02, {"name": "svc-g3", "group": "g" * 300 + "\u0000"})
        t, pl = frame_not(s)
        check("#729: 0x02 group with a NUL (long too): malformed",
              t == 0x13 and "malformed create request" in
              json.loads(pl)["message"], (t, pl))
        s.close()
        # the group goes between serve's check and the child's: a dch on
        # serve's PATH drops the config's group lines before the real child
        wd = os.path.join(tmp, "w729bin")
        os.makedirs(wd)
        with open(os.path.join(wd, "dch"), "w") as f:
            f.write('#!/bin/sh\nif [ "$1" = -E ]; then grep -v "^group" '
                    '"$DCH_CONFIG" > "$DCH_CONFIG.n"; '
                    'mv "$DCH_CONFIG.n" "$DCH_CONFIG"; fi\nexec "%s" "$@"\n'
                    % DCH)
        os.chmod(os.path.join(wd, "dch"), 0o755)
        with open(env["DCH_CONFIG"]) as f:
            cfg0 = f.read()
        wp, wport, _ = serve("--allow-create", argv0="dch",
                             e=dict(benv, PATH=wd + ":" + env["PATH"]))
        s = conn(wport)
        send(s, 0x02, {"name": "svc-g6", "cols": 80, "rows": 24,
                       "group": "Ops", "command": ["sleep", "600"]})
        t, pl = frame_not(s)
        check("#729: the group gone at the child's re-check: the coded "
              "0x13 no_group, not a 0x12", t == 0x13 and json.loads(pl) == {
                  "code": "no_group",
                  "message": "no such group in the config"}, (t, pl))
        check("#729: then the connection closes", gone_after(s))
        s.close()
        with open(env["DCH_CONFIG"], "w") as f:
            f.write(cfg0)
        stop(wp)
        # a child exiting 1 after serve's 10 s window (a stand-in dch that
        # sleeps; the group is gone by then) ends as a 0x12, not no_group
        with open(os.path.join(wd, "dch"), "w") as f:
            f.write('#!/bin/sh\nif [ "$1" = -E ]; then sleep 10.5; exit 1; '
                    'fi\nexec "%s" "$@"\n' % DCH)
        wp, wport, _ = serve("--allow-create", argv0="dch",
                             e=dict(benv, **{"PATH": wd + ":" + env["PATH"]}))
        s = conn(wport)
        send(s, 0x02, {"name": "svc-g7", "cols": 80, "rows": 24,
                       "group": "Ops", "command": ["sleep", "600"]})
        time.sleep(0.5)
        with open(env["DCH_CONFIG"], "w") as f:
            f.write("")
        s.settimeout(20)
        t, pl = frame_not(s)
        check("#729: a grouped child's exit 1 after the window is a 0x12, "
              "no no_group", t == 0x12, (t, pl))
        s.close()
        stop(wp)
        with open(env["DCH_CONFIG"], "w") as f:
            f.write(cfg0)
        r = subprocess.run([DCH, "--spawn", "svc-g4", "--size", "80x24",
                            "sleep", "600"], env=env, capture_output=True,
                           timeout=30)
        s = conn(port)
        send(s, 0x02, {"name": "svc-g4", "cols": 80, "rows": 24,
                       "group": "Ops"})
        time.sleep(1)
        row = lsrow("svc-g4")
        check("#723: 0x02 group on a name that attaches is ignored "
              "(no manual group)", r.returncode == 0 and row and
              row.get("group_manual") is None and row.get("group") is None,
              row)
        s.close()
        t, pl, err = ctl_end(["--spawn", "svc-g5", "--group", "OPS",
                              "--size", "20x2", "--", "sleep", "600"])
        row = until(lambda: lsrow("svc-g5"))
        check("#723: ctl --spawn --group: exit 0, session in Ops",
              t == 0x33 and json.loads(pl).get("exit") == 0 and row and
              row.get("group_manual") == "Ops", (t, pl, err, row))
        t, pl, err = ctl_end(["--spawn", "svc-g6", "--group", "nope",
                              "--", "sleep", "600"])
        check("#723: ctl --spawn --group of no group: the child's "
              "no_group line, exit 1, nothing started",
              t == 0x33 and json.loads(pl).get("exit") == 1 and
              err == b"dch: --group: no group nope in the config "
              b"(no_group)\n" and lsrow("svc-g6") is None, (t, pl, err))
        cenv = dict(env, DCH_NO_GITHUB="1")
        r = subprocess.run([DCH, "--hosts", "gh=127.0.0.1:%d" % port,
                            "--spawn", "gh:svc-g7", "--group", "Ops",
                            "--size", "20x2", "--", "sleep", "600"],
                           env=cenv, capture_output=True, text=True,
                           timeout=30)
        row = until(lambda: lsrow("svc-g7"))
        check("#723: dch --spawn host:name --group sends it over ctl",
              r.returncode == 0 and row and
              row.get("group_manual") == "Ops", (r, row))
        r = subprocess.run([DCH, "--hosts", "gh=127.0.0.1:%d" % port,
                            "--spawn", "gh:svc-g8", "--group", "nope",
                            "--", "sleep", "600"],
                           env=cenv, capture_output=True, text=True,
                           timeout=30)
        check("#723: remote --spawn --group of no group: the host's "
              "line and exit 1", r.returncode == 1 and
              "(no_group)" in r.stderr, r)
        for nm in ("svc-g1", "svc-g4", "svc-g5", "svc-g7"):
            subprocess.run([DCH, "-k", nm], env=env, capture_output=True,
                           timeout=10)

        # --- 0x09 from the VT mirror -------------------------------------
        send(b, 0x10, b"echo serve-snap-mark\n")
        time.sleep(0.6)
        send(b, 0x09)
        t, pl = frame_not(b)
        if mirror:
            check("0x09 answers the screen plus the caret",
                  t == 0x19 and b"serve-snap-mark" in pl
                  and re.search(rb"\x1b\[\d+;\d+H$", pl))
        else:
            check("0x09 is empty with no mirror (lite)", t == 0x19 and pl == b"")
        b.close()
        a.close()

        # --- #101: 0x01 "scrollback" reaches the spawned client ----------
        r = subprocess.run([DCH, "--spawn", "svc-sb", "--size", "40x10", "--",
                            "sh", "-c", "seq 1 39; echo END; exec sh"],
                           env=env, capture_output=True, timeout=30)
        check("spawned a session with history", r.returncode == 0)

        end = time.time() + 10
        while time.time() < end and "END" not in subprocess.run(
                [DCH, "--read", "svc-sb"], env=env, capture_output=True,
                text=True, timeout=10).stdout and mirror:
            time.sleep(0.1)

        def sb_attach(extra):
            """The 0x10 bytes an attach with these extra keys gets."""
            s = conn(port)
            send(s, 0x01, dict({"name": "svc-sb", "cols": 40, "rows": 10},
                               **extra))
            send(s, 0x10, b"echo SB-$((6*7))\n")  # lite: no replay
            out, end = b"", time.time() + 10
            try:
                while time.time() < end and b"SB-42\r\n" not in out:
                    t, pl = frame(s)
                    if t == 0x10:
                        out += pl
            except (EOFError, socket.timeout):
                pass
            s.close()
            time.sleep(0.3)  # the retired client's exit, before the next
            return out

        with5 = sb_attach({"scrollback": 5})
        plain = sb_attach({})
        junk = sb_attach({"scrollback": "lots"})
        if mirror:
            m = re.search(rb"\x1b\[H\x1b\[J" + rb"(\d+)\r\n" * 4 +
                          rb"(\d+)\x1b\[0m\x1b\[999H\n{5}\x1b\[H\x1b\[J", with5)
            n = [int(x) for x in m.groups()] if m else []
            check("0x01 scrollback 5: 5 history rows above the screen",
                  n and n == list(range(n[0], n[0] + 5)) and n[0] > 20
                  and b"END" in with5)
            check("0x01 without scrollback: the screen alone",
                  b"\x1b[999H" not in plain and b"END" in plain)
            check("0x01 scrollback not a number: ignored",
                  b"\x1b[999H" not in junk and b"END" in junk)
        else:
            check("0x01 scrollback on lite: attaches, input round-trips",
                  b"SB-42" in with5 and b"SB-42" in plain)
        subprocess.run([DCH, "-k", "svc-sb"], env=env, capture_output=True,
                       timeout=15)

        # --- SIGTERM: exit 0, the session lives on -----------------------
        time.sleep(0.3)
        check("SIGTERM exits 0", stop(p) == 0)
        check("sessions outlive the server", "svc-ret" in sessions())
        subprocess.run([DCH, "-k", "svc-ret"], env=env, capture_output=True,
                       timeout=15)

        # --- create off by default; device_id stable ---------------------
        p, port, log = serve()
        s = conn(port)
        send(s, 0x08)
        info = json.loads(frame(s)[1])
        check("no create, create_group in ops without --allow-create "
              "(ctl, xray are)",
              info.get("ops") == ["ctl", "ctl-block", "ctl-block-act",
                                      "ctl-cancel", "ctl-files",
                                      "ctl-interrupt", "ctl-manage",
                                      "ctl-put", "ctl-revive-model",
                                      "ctl-say-stdin", "ctl-stdin",
                                      "ctl-tail", "ctl-tell", "watch",
                                  "xray", "xray-recent"])
        check("device_id is stable across runs", info["device_id"] == dev1)
        send(s, 0x02, {"name": "svc-nope"})
        t, pl = frame(s)
        check("create refused without --allow-create",
              t == 0x13 and "--allow-create" in json.loads(pl)["message"])
        s.close()
        check("no session created", "svc-nope" not in sessions())
        # create off: attach only to a listed session, never start one
        s = conn(port)
        send(s, 0x01, {"name": "svc-new", "cols": 80, "rows": 24})
        try:
            t, pl = frame(s)
            msg = json.loads(pl).get("message", "") if t == 0x13 else ""
            check("create off: attach to an unknown name gets 0x13",
                  "no session named svc-new" in msg
                  and "does not allow create" in msg)
            check("create off: then the FIN", s.recv(1) == b"")
        except (EOFError, socket.timeout):
            check("create off: attach to an unknown name gets 0x13", False)
        s.close()
        check("create off: no session started by attach",
              "svc-new" not in sessions())
        r = subprocess.run([DCH, "--spawn", "svc-have", "--size", "80x24",
                            "sh"], env=env, capture_output=True, timeout=30)
        s = conn(port)
        send(s, 0x01, {"name": "svc-have", "cols": 80, "rows": 24})
        send(s, 0x10, b"\n")  # lite: no replay; make the idle sh print
        t, _ = frame(s)
        check("create off: attach to a listed session streams 0x10",
              r.returncode == 0 and t == 0x10)
        s.close()
        xray_checks(port, log)
        stop(p)
        follow_cap_checks()

        # --- the gate, per connection (whois runs per peer) --------------
        # A refusal on tailscaled's word is remembered by the parent for
        # 30 s, so each case runs against its own server.
        # Each refused peer gets one 0x13 {"code","message"} and the close
        # (#094), whether it sent its hello first or nothing at all.
        def gate_case(msg, why, code, *args, start=OWNER, **kw):
            ts(status=start)
            # ASan: a fake whois emitting 300 KiB can pass serve's 3 s call box
            p, port, log = serve(*args, e=dict(benv, DCH_TS_MS="15000")
                                 if os.environ.get("DCH_TEST_NO_BUDGET") else benv)
            if code == "whois_failed":
                whois_fail_ok.add(log)
            ts(**kw)
            got = [reply(port, hello) for hello in (True, False)]
            time.sleep(0.1)
            ok = re.search(r"refused: .*" + re.escape(why), text(log))
            check("refused: %s" % msg, ok)
            check("  told %s, exactly, then the close (#094)" % code,
                  got == [refusal(code)] * 2)
            if not ok or got != [refusal(code)] * 2:
                print(got, text(log)[-600:])
            stop(p)

        gate_case("another user's node", "another user's node", "not_owner",
                  who=whois(7, "other@example.com"))
        gate_case("a tagged host, a user not on --allow-user",
                  "not on --allow-user", "not_allowed", "--allow-user", "8",
                  start=TAGGED, status=TAGGED,
                  who=whois(7, "other@example.com"))
        gate_case("a tagged peer", "tagged node", "tagged_peer",
                  who=whois(42, tags=["tag:ci"]))
        gate_case("whois and status down (fail closed)", "fail closed",
                  "whois_unavailable", status=None, who=None)
        gate_case("this host's own node, by whois (F2)", "this host itself",
                  "self", who=whois(42, node="1001", nid=1001))
        # F1: --whois-optional relaxes only a tailscaled that is not answering
        gate_case("whois failing while status works, --whois-optional (F1)",
                  "status works", "whois_failed", "--whois-optional",
                  who=None)
        gate_case("a whois with a string UserProfile.ID, --whois-optional (F1)",
                  "unusable", "whois_failed", "--whois-optional",
                  who='{"UserProfile":{"ID":"42"},'
                      '"Node":{"ID":2002,"StableID":"2002"}}')
        gate_case("a whois over the 256 KiB cap, --whois-optional (F1)",
                  "status works", "whois_failed", "--whois-optional",
                  who=json.dumps(whois(42)) + " " * (300 << 10))
        ts()
        p, port, log = serve("--whois-optional")
        ts(status=None, who=None)
        check("accepted: whois and status down with --whois-optional (F1)",
              reply(port) == "accept")
        check("--whois-optional logs a warning",
              "tailscaled not answering, accepted" in text(log))
        stop(p)
        ts()
        p, port, log = serve()
        check("accepted: the owner's node, its hello answered as before",
              reply(port) == "accept")
        check("tailscale runs without the test env var (F7)",
              calls() and all(c.endswith(" unset") for c in calls()))
        stop(p)

        # --- F8: a refused peer is refused again before fork --------------
        ts()
        p, port, log = serve()
        ts(who=whois(7, "other@example.com"))
        cached = False
        for _ in range(40):
            refused(port)
            if "refused before fork" in text(log):
                cached = True
                break
            time.sleep(0.1)
        n0 = len([c for c in calls() if c.startswith("whois")])
        rs = [reply(port, i % 2 == 0) for i in range(6)]
        time.sleep(0.2)
        n1 = len([c for c in calls() if c.startswith("whois")])
        check("a refused peer is cached by the parent (F8)", cached)
        check("the cached refusal tells the same code, hello or not (#094)",
              rs == [refusal("not_owner")] * 6)
        check("its reconnects are refused with no fork and no whois (F8)",
              n1 == n0 and text(log).count(
                  "dch serve[%d]: 127.0.0.1: refused before fork" % p.pid)
              == 1)
        stop(p)

        # --- #378: a whois that timed out refuses that connection only ----
        # (fail closed), never cached: the next connection asks again
        ts()
        # serve's 3 s per tailscale call lowered to 1.5 s (DCH_TS_MS, tests only)
        p, port, log = serve(e=dict(benv, DCH_TS_MS=TS_KNOB))
        whois_fail_ok.add(log)
        put("whois.stall", "6")	# the compiled fake sleeps once, past 3 s
        r1 = reply(port)
        time.sleep(0.5)		# its handler gone and reaped by the parent
        r2 = reply(port)
        check("a whois past 3 s refuses that connection, whois_unavailable "
              "(#378, #388)", r1 == refusal("whois_unavailable"))
        check("  and the log says tailscaled is not answering, not 'not a "
              "node' (#388)", "tailscaled not answering" in text(log)
              and "not a node" not in text(log))
        check("  the next connection asks whois again and is let in, not "
              "refused for 30 s (#378)", r2 == "accept"
              and "refused before fork" not in text(log))
        check("  and serve's tailscale children never see DCH_TS_MS (NIT-TV2)",
              calls() and all(" ts_ms=unset " in c for c in calls()))
        if r1 != refusal("whois_unavailable") or r2 != "accept":
            print(r1, r2, text(log)[-600:])
        stop(p)

        # --- #095: past 16 per peer, a transient busy, never cached ------
        ts()
        p, port, log = serve()
        held = []
        for _ in range(16):
            s = conn(port)
            send(s, 0x08)
            if frame_not(s)[0] == 0x18:
                held.append(s)
            else:
                s.close()
        busy = json.dumps({"code": "busy", "message": "this host is at its "
                           "connection limit: try again shortly"},
                          separators=(",", ":")).encode()
        got = [reply(port, hello) for hello in (True, False)]
        check("16 connections from one peer are held", len(held) == 16)
        check("the 17th is told busy, exactly, then the close (#095)",
              got == [busy] * 2)
        if got != [busy] * 2:
            print(got, text(log)[-600:])
        check("the per-peer limit keeps its log line",
              "refused: too many connections from it" in text(log))
        for s in held:
            s.close()
        back = False
        for _ in range(50):
            r = reply(port)
            if r == "accept":
                back = True
                break
            time.sleep(0.1)
        check("busy is not cached: once they close, the peer is accepted "
              "(#095)", back and "refused before fork" not in text(log))
        stop(p)

        # --- #122: warm ctl connections idle out sooner at half the slots
        # (DCH_CTL_IDLE_MS 20 s here; under pressure a tenth, 2 s)
        def warm(port, src=None):
            s = conn(port, src)
            send(s, 0x30, {"argv": ["--history", "--json"]})
            return s if frame_not(s, (0x31, 0x32))[0] == 0x33 else None

        def gone(s):
            s.settimeout(0.1)
            try:
                return s.recv(1) == b""
            except socket.timeout:
                return False
            except OSError:
                return True

        def all_gone(w, secs):
            end = time.time() + secs
            while time.time() < end and not all(s and gone(s) for s in w):
                time.sleep(0.2)
            return all(s and gone(s) for s in w)

        def edge(srcs, what):
            # srcs[:-1] warm and idle past 2 s with none closed; the last
            # one tips it: all close after 2 s idle, not 20 s
            p, port, log = serve(e=dict(benv, DCH_CTL_IDLE_MS="20000"))
            w = [warm(port, a) for a in srcs[:-1]]
            time.sleep(3)
            check("at %d %s, warm ctl connections outlive the pressure "
                  "limit (2 s)" % (len(w), what),
                  all(w) and not any(gone(s) for s in w))
            w.append(warm(port, srcs[-1]))
            check("at %d %s, they close after 2 s idle, not 20 s (#122)"
                  % (len(w), what), all_gone(w, 6))
            for s in w:
                if s:
                    s.close()
            stop(p)

        # per peer: 7 of 16 is no pressure, the 8th is
        edge([None] * 8, "of the peer's 16 slots")
        # overall: 31 of 64 from five peers of at most 7 each is none, the
        # 32nd is; needs 127.0.0.2-6 (Linux has 127/8, macOS lo0 has
        # only 127.0.0.1 unless aliased)
        peers = ["127.0.0.%d" % i for i in range(2, 7)]
        try:
            for a in peers:
                with socket.socket() as t:
                    t.bind((a, 0))
        except OSError:
            print("skip at 32 of 64 slots overall (no 127.0.0.2-6 here)")
        else:
            edge([a for a in peers[:4] for _ in range(7)] + [peers[4]] * 4,
                 "of 64 slots overall")

        # --- F3: peer strings reach the log escaped ----------------------
        ts()
        p, port, log = serve()
        s = conn(port)
        send(s, 0x2e, {"device_id": "ph\u009bone\u202e\x1b]"})
        t, _ = frame(s)
        s.close()
        s = conn(port)
        send(s, 0x01, {"name": "bad\u009bname", "cols": 80, "rows": 24})
        t2, _ = frame(s)
        s.close()
        time.sleep(0.2)
        raw = open(log, "rb").read()
        check("a device id is logged with C1, bidi and ESC escaped (F3)",
              t == 0x11 and b"device ph\\u{009b}one\\u{202e}" in raw
              and b"\xc2\x9b" not in raw and b"\xe2\x80\xae" not in raw
              and b"\x1b" not in raw)
        check("a session name with a C1 control is refused (F3)", t2 == 0x13)
        stop(p)

        # --- no bypass: a loopback bind admits nobody (Q13) --------------
        ts()
        p, port, log = serve(e=env)
        check("without the bypass a loopback peer is refused, told nothing "
              "(not a tailnet peer, #094)",
              all(r == "closed" or r.startswith("reset")
                  for r in (reply(port, h) for h in (True, False))))
        check("a non-tailnet --bind warns that it admits nobody",
              "admits nobody" in text(log))
        check("an out-of-range peer is refused before fork (by the parent)",
              "dch serve[%d]: 127.0.0.1: refused: not an IPv4" % p.pid
              in text(log))
        stop(p)

        # --- --check-peer and --allow-user -------------------------------
        def peer(ip, *args, e=env):
            r = subprocess.run([DCH, "serve", "--check-peer", ip] + list(args),
                               env=e, capture_output=True, text=True,
                               timeout=20)
            return r.returncode, r.stdout

        check("--check-peer refuses a non-tailnet address, no code",
              peer("192.168.1.5") == (1, "refuse 192.168.1.5: not an IPv4 "
                                         "address in 100.64.0.0/10\n"))
        put("whois.stall", "6")
        out = peer("100.100.2.2", e=dict(env, DCH_TS_MS=TS_KNOB))
        check("--check-peer, whois past 3 s: refused as whois_unavailable "
              "(#388)", out[0] == 1 and "(whois_unavailable)" in out[1]
              and "tailscaled not answering" in out[1])
        put("whois.stall", None)
        check("--check-peer accepts the owner's node",
              peer("100.100.2.2")[0] == 0)
        # F2: this host itself, by address and by node id
        rc, out = peer("100.100.1.1")
        check("a peer on this host's tailnet address is refused (F2)",
              rc == 1 and "this host itself" in out and "(self)" in out)
        rc, out = peer("100.100.3.3", "--bind", "100.100.3.3")
        check("a peer on the bound address is refused (F2)",
              rc == 1 and "this host itself" in out)
        ts(who=whois(42, node="1001", nid=1001))
        rc, out = peer("100.100.2.2")
        check("a whois whose Node.StableID is this host's Self.ID is refused "
              "(F2)",
              rc == 1 and "this host itself" in out)
        # F5: odd but valid JSON fails closed
        nd = '"Node":{"ID":2002,"StableID":"2002"'
        for who, why, msg in (
                ('{"UserProfile":{"ID":42},' + nd + ',"Tags":"tag:x"}}',
                 "tagged node", "Tags that is not an array"),
                ('{"UserProfile":{"ID":42},' + nd + ',"Tags":[],'
                 '"Tags":["tag:x"]}}', "tagged node", "a duplicated Tags"),
                ('{"UserProfile":{"ID":42},' + nd + '},' + nd +
                 ',"Tags":["tag:x"]}}', "unusable", "a duplicated Node"),
                ('{"UserProfile":{"ID":42},"UserProfile":{"ID":7},' + nd +
                 '}}', "unusable", "a duplicated UserProfile"),
                ('{"UserProfile":{"ID":42.0},' + nd + '}}', "unusable",
                 "a float UserProfile.ID"),
                ('{"UserProfile":{"ID":42}}', "unusable", "no Node"),
                ('{"UserProfile":{"ID":42},"Node":{"ID":2002}}', "unusable",
                 "a Node with an ID but no StableID"),
                ('{"UserProfile":{"ID":42},"Node":{"ID":2002,'
                 '"StableID":2002}}', "unusable", "a numeric Node.StableID"),
                ('{"UserProfile":{"ID":42},"Node":{"ID":2002,'
                 '"StableID":"n\\u001bx"}}', "unusable",
                 "a control character in Node.StableID"),
                ('{"UserProfile":{"ID":42},"Node":{"ID":2002,'
                 '"StableID":"%s"}}' % ("n" * 64), "unusable",
                 "an over-long Node.StableID")):
            ts(who=who)
            rc, out = peer("100.100.2.2", "--whois-optional")
            check("whois with %s is refused (F5)" % msg,
                  rc == 1 and why in out)
        # Self.ID unknown: no node check, but a Node is still required
        ts(status={"Self": {"UserID": 42}},
           who='{"UserProfile":{"ID":42},"Node":{"ID":2002}}')
        check("with no Self.ID, a whois Node without StableID is accepted",
              peer("100.100.2.2")[0] == 0)
        ts(status={"Self": {"UserID": 42}}, who='{"UserProfile":{"ID":42}}')
        rc, out = peer("100.100.2.2")
        check("with no Self.ID, a whois with no Node is refused",
              rc == 1 and "unusable" in out)
        ts(status={"Self": {"ID": "n x", "UserID": 42}})
        rc, err = run_fail()
        check("a status with a junk Self.ID refuses to start",
              rc == 1 and "one Self" in err)

        # --- #088: tailscale.com-shaped ids ("n...CNTRL") -----------------
        saas_peer = whois(42, node="nPeer456CNTRL", nid=123456789)
        ts(status=SAAS_OWNER, who=saas_peer)
        p, port, log = serve()
        check("serve starts on a tailscale.com-shaped status (#088)",
              port is not None)
        check("accepted: the owner's other node, tailscale.com ids (#088)",
              port is not None and not refused(port))
        stop(p)
        check("--check-peer accepts it too (#088)",
              peer("100.100.2.2")[0] == 0)
        ts(status=SAAS_OWNER,
           who=whois(42, node="nXyZ123CNTRL", nid=123456789))
        rc, out = peer("100.100.2.2")
        check("a whois whose StableID is this host's Self.ID is refused as "
              "self, tailscale.com ids (#088)",
              rc == 1 and "this host itself" in out)
        for who, msg in (
                ('{"UserProfile":{"ID":42},"Node":{"ID":123456789}}',
                 "no StableID"),
                ('{"UserProfile":{"ID":42},"Node":{"ID":123456789,'
                 '"StableID":123456789}}', "a numeric StableID"),
                ('{"UserProfile":{"ID":42},"Node":{"ID":123456789,'
                 '"StableID":["nPeer456CNTRL"]}}', "an array StableID")):
            ts(status=SAAS_OWNER, who=who)
            rc, out = peer("100.100.2.2")
            check("a whois with %s is refused as unusable, tailscale.com "
                  "ids (#088)" % msg, rc == 1 and "unusable" in out)

        ts(status='{"Self":{"ID":"1001","UserID":42},"Self":{"UserID":7}}')
        rc, err = run_fail()
        check("a status with a duplicated Self refuses to start (F5)",
              rc == 1 and "one Self" in err)
        ts(status={"Self": {"ID": "1001", "UserID": 42, "Tags": "tag:x"},
                   "User": {}})
        rc, err = run_fail()
        check("a host whose Self.Tags is not an array counts as tagged (F5)",
              rc == 1 and "--allow-user" in err)
        ts()
        ts(status=TAGGED, who=whois(7, "Friend@Example.com"))
        rc, err = run_fail()
        check("a tagged host refuses to start without --allow-user",
              rc == 1 and "--allow-user" in err)
        check("--allow-user by id", peer("100.100.2.2", "--allow-user",
                                         "7")[0] == 0)
        rc, out = peer("100.100.2.2", "--allow-user", "8")
        check("--allow-user by another id refuses, the code printed (#094)",
              rc == 1 and out == "refuse 100.100.2.2: a user not on "
              "--allow-user (tagged host) (not_allowed)\n")
        check("--allow-user by login, case-insensitive (Q15)",
              peer("100.100.2.2", "--allow-user", "friend@example.COM")[0] == 0)
        check("--allow-user by another login refuses",
              peer("100.100.2.2", "--allow-user", "x@example.com")[0] == 1)
        ts(status=TAGGED, who=whois(7, tags=["tag:ci"]))
        check("--allow-user never admits a tagged peer",
              peer("100.100.2.2", "--allow-user", "7")[0] == 1)
        ts()
        rc, err = run_fail("--allow-user", "7")
        check("--allow-user on an untagged host refuses to start (Q14)",
              rc == 1 and "only for tagged hosts" in err)

        # --- startup refusals ---------------------------------------------
        ts(status=None)
        rc, err = run_fail()
        check("tailscale status failing refuses to start", rc == 1)
        rc, err = run_fail("--whois-optional")
        check("--whois-optional with status failing refuses to start",
              rc == 1 and "owner is unknown" in err)
        if not any(os.path.exists(x) for x in (
                "/usr/bin/tailscale", "/usr/local/bin/tailscale",
                "/opt/homebrew/bin/tailscale",
                "/Applications/Tailscale.app/Contents/MacOS/Tailscale")):
            rc, err = run_fail("--whois-optional",
                               e=dict(benv, PATH="/usr/bin:/bin"))
            check("no tailscale CLI refuses to start, --whois-optional or "
                  "not", rc == 1 and "not on PATH" in err)
        # F4: an empty or relative PATH entry is never searched
        ts()
        bad_ts = "#!/bin/sh\ntouch %s/planted-ran; exit 1\n" % tmp
        os.makedirs(os.path.join(tmp, "rel"))
        for d in (tmp, os.path.join(tmp, "rel")):
            with open(os.path.join(d, "tailscale"), "w") as f:
                f.write(bad_ts)
            os.chmod(os.path.join(d, "tailscale"), 0o755)
        p, port, log = serve(e=dict(benv, PATH="rel::%s:/usr/bin:/bin" % fake),
                             cwd=tmp)
        check("the tailscale CLI comes from an absolute PATH entry (F4)",
              port is not None and "tailscale CLI: %s/tailscale" % fake
              in text(log)
              and not os.path.exists(os.path.join(tmp, "planted-ran")))
        stop(p)
        ts(ip=None)
        rc, err = run_fail(bind=False)
        check("tailscale ip -4 failing refuses to start (Q11)",
              rc == 1 and "reported no address" in err)
        ts(ip="")
        rc, err = run_fail(bind=False)
        check("tailscale ip -4 printing nothing refuses to start (Q11)",
              rc == 1 and "reported no address" in err)
        ts()
        for bad in ("0.0.0.0", "224.0.0.1", "255.255.255.255"):
            p2 = subprocess.run([DCH, "serve", "--bind", bad, "--port", "0"],
                                env=benv, capture_output=True, text=True,
                                timeout=20)
            check("--bind %s refused (Q13)" % bad,
                  p2.returncode == 2 and "unicast" in p2.stderr)
        # --- #757: watch streams share one --ls-json run per poll ---------
        wd7 = os.path.join(tmp, "w757")
        os.makedirs(wd7)
        lsl = os.path.join(wd7, "runs")
        with open(os.path.join(wd7, "dch"), "w") as f:
            f.write('#!/bin/sh\n[ "$1" = --ls-json ] && echo x >> "%s"\n'
                    'exec "%s" "$@"\n' % (lsl, DCH))
        os.chmod(os.path.join(wd7, "dch"), 0o755)
        e7 = dict(benv, PATH=wd7 + ":" + env["PATH"])

        def watchers(port, n):
            ws = []
            for i in range(n):
                w = conn(port)
                w.settimeout(0.3)
                send(w, 0x2e, {"device_id": "t757-%d" % i})
                ws.append(w)
            return ws

        def got_list(w, wait):
            end = time.time() + wait
            while time.time() < end:
                try:
                    t, pl = frame(w)
                except (socket.timeout, EOFError):
                    continue
                if t == 0x11:
                    return pl
            return None
        p7, port7, _ = serve(argv0="dch", e=e7)
        ws = watchers(port7, 3)
        for w in ws:
            got_list(w, 3)
        time.sleep(6)
        runs = len(text(lsl).split())
        check("#757: 3 watch streams for ~6 s share one --ls-json run per "
              "poll (about 4 runs, not about 12)", 2 <= runs <= 6, runs)
        subprocess.run([DCH, "--spawn", "svc-757", "sleep", "600"], env=env,
                       capture_output=True, timeout=10)
        check("#757: a list change reaches every stream within one poll "
              "period", all(b"svc-757" in (got_list(w, 3.5) or b"")
                            for w in ws))
        for w in ws:
            w.close()
        stop(p7)
        subprocess.run([DCH, "-k", "svc-757"], env=env, capture_output=True,
                       timeout=10)
        sd7 = [os.path.dirname(os.path.join(r, n)) for r, _, fs in
               os.walk(tmp) for n in fs if n == ".serve-ls.lock"]
        check("#757: the cache sits in the runtime dir, mode 0600",
              len(sd7) == 1 and os.stat(os.path.join(
                  sd7[0], ".serve-ls.json")).st_mode & 0o777 == 0o600, sd7)
        if len(sd7) == 1:
            victim = os.path.join(wd7, "victim")
            open(victim, "w").close()
            os.unlink(os.path.join(sd7[0], ".serve-ls.json"))
            os.symlink(victim, os.path.join(sd7[0], ".serve-ls.json"))
            os.unlink(os.path.join(sd7[0], ".serve-ls.lock"))
            os.mkfifo(os.path.join(sd7[0], ".serve-ls.lock"))
            p7, port7, _ = serve(argv0="dch", e=e7)
            ws = watchers(port7, 1)
            check("#757: a planted symlink (cache) and FIFO (lock) are "
                  "ignored: the snapshot still comes, nothing written "
                  "through them", got_list(ws[0], 8) is not None and
                  os.path.getsize(victim) == 0)
            ws[0].close()
            stop(p7)
            # #769: a young cache that does not parse leads to a fresh run
            cf = os.path.join(sd7[0], ".serve-ls.json")
            for f in (cf, os.path.join(sd7[0], ".serve-ls.lock")):
                os.unlink(f)
            p7, port7, _ = serve(argv0="dch", e=e7)
            with open(cf, "w") as f:
                f.write("garbage, not JSON")
            n0 = len(text(lsl).split())
            ws = watchers(port7, 1)
            pl = got_list(ws[0], 3)
            try:
                ok = isinstance(json.loads(pl or b""), list)
                with open(cf) as f:
                    ok = ok and isinstance(json.load(f), list)
            except ValueError:
                ok = False
            check("#769: a fresh garbage cache is replaced by a fresh run: "
                  "the watch gets a valid snapshot", ok and
                  len(text(lsl).split()) > n0, pl)
            ws[0].close()
            # #769: a 0x03 list does not wait behind a stuck lock holder
            hk = subprocess.Popen(
                [sys.executable, "-c", "import fcntl, sys, time\n"
                 "f = open(sys.argv[1], 'a')\n"
                 "fcntl.flock(f, fcntl.LOCK_EX)\n"
                 "print('held', flush=True)\ntime.sleep(60)\n",
                 os.path.join(sd7[0], ".serve-ls.lock")],
                stdout=subprocess.PIPE)
            try:
                hk.stdout.readline()
                c = conn(port7)
                t0 = time.time()
                send(c, 0x03)
                try:
                    t, pl = frame(c)
                except (socket.timeout, EOFError):
                    t = None
                dt = time.time() - t0
                c.close()
                # the bound tells no wait from the holder's 60 s; one
                # unshared --ls-json run under ASan took 0.80-1.02 s on
                # macOS CI (#914)
                lim = 3.0 if os.environ.get("DCH_TEST_NO_BUDGET") else 0.8
                check("#769: a 0x03 list behind a held lock answers in "
                      "well under 1 s", t == 0x11 and dt < lim, dt)
            finally:
                hk.kill()
                hk.wait()
            stop(p7)
        hold = socket.socket()
        hold.bind(("127.0.0.1", 0))
        hold.listen(1)
        busy = hold.getsockname()[1]
        p2 = subprocess.run([DCH, "serve", "--bind", "127.0.0.1", "--port",
                             str(busy)], env=benv, capture_output=True,
                            text=True, timeout=20)
        hold.close()
        check("a port in use refuses to start, naming Prosper (Q12)",
              p2.returncode == 1 and "Prosper" in p2.stderr
              and "another dch serve" in p2.stderr)
    finally:
        lib.cleanup(L)
    lib.verdict(L)


if __name__ == "__main__":
    main()
