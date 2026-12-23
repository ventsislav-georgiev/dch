#!/usr/bin/env python3
"""dch serve keeps X-ray's test switches from its ctl children (QA 1.60.0
LOW-T8): a serve started with DCH_XRAY_NOCLOCK and DCH_XRAY_CAPS exported
runs every ctl (here the `--ls-json` behind a peer's list) without them, as
it does DCH_SERVE_TEST_LOOPBACK and DCH_CTL_*. The serve runs as `dch` found
on PATH, a wrapper there that logs the DCH_XRAY_ variables each ctl gets and
execs the real dch. Loopback only, a fake tailscale, temp HOME.
LOW-XN1 (QA 1.63.0): a peer's --search and --ref through serve answer as
the host's own dch does, and the text is never in the ctl child's argv
(the wrapper logs "$@", what the host's ps shows): "-" there, the text on
its stdin. #319: a peer's --tasks answers as the host's dch. #321: with a
tasks_command, the host's config and the host's command answer it; the
peer's own config, environment and cwd reach none of it; --memory with a
memory_command the same, and --questions with a questions_command (#652). #405: a peer's --ref the host's transcripts do not
define runs the host's define_command, never the peer's, with the ref as
the peer wrote it, and serve's log line records that ref (#411).

Run:  python3 tests/serve_xray_env_test.py        (uses ./dch)
"""
import isolate  # noqa: F401  first (#930)
import json, os, re, shutil, signal, subprocess, sys, tempfile, time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from remote_client_test import OWNER, WHOIS  # noqa: E402
from serve_lib import fake_ts  # noqa: E402

DCH = os.path.abspath(os.environ.get("DCH", os.path.join(HERE, "..", "dch")))


SECRET, REF = "Zq7SecretNeedle", "https://github.com/o/r/pull/41"


def xn1(senv, cenv, logs, check):
    """LOW-XN1: the host's session xa holds SECRET and REF; a peer's
    --search and --ref of them answer as the host's dch run there does,
    and no ctl child of serve's had either in its argv."""
    sid = "11111111-2222-4333-8444-5555555555f1"
    cfg = os.path.join(senv["HOME"], ".claude")
    pdir = os.path.join(cfg, "projects", "-home-demo-proj")
    os.makedirs(pdir)
    with open(os.path.join(pdir, sid + ".jsonl"), "w") as f:
        for who, t in (("user", "find %s in %s now"),
                       ("assistant", "found %s at %s")):
            c = t % (SECRET, REF)
            f.write(json.dumps({"type": who, "cwd": "/home/demo/proj",
                                "message": {"content": c if who == "user"
                                            else [{"type": "text",
                                                   "text": c}]}}) + "\n")
    sock = os.path.join(senv["XDG_RUNTIME_DIR"], "dch-%d" % os.getuid())
    hdir = os.path.join(senv["XDG_STATE_HOME"], "dch", "sessions",
                        sock.replace("/", "-"))
    os.makedirs(hdir, exist_ok=True)
    with open(os.path.join(hdir, "xa.json"), "w") as f:
        json.dump({"name": "xa", "cwd": "/home/demo/proj", "end": "exited",
                   "argv": ["claude"], "started": 1794299400,
                   "updated": 1794300000, "ended": 1794300000,
                   "sock_dir": sock,
                   "agent": {"session_id": sid, "cwd": "/home/demo/proj",
                             "config_dir": cfg}}, f)
    # the host's own run, with the environment serve gives its ctls
    henv = {k: v for k, v in senv.items() if not k.startswith("DCH_XRAY_")}
    clock = re.compile(rb'"elapsed_ms":\d+')
    for flag, val in (("--search", SECRET), ("--ref", REF)):
        loc = subprocess.run([DCH, "--xray", "xa", flag, val, "--json"],
                             env=henv, capture_output=True, timeout=30,
                             stdin=subprocess.DEVNULL)
        rem = subprocess.run([DCH, "--xray", "srv:xa", flag, val, "--json"],
                             env=cenv, capture_output=True, timeout=60,
                             stdin=subprocess.DEVNULL)
        check("a peer's %s answers as the host's own dch (%d bytes)"
              % (flag, len(loc.stdout)),
              loc.returncode == 0 and val.encode() in loc.stdout and
              (rem.returncode, clock.sub(b"", rem.stdout)) ==
              (0, clock.sub(b"", loc.stdout)),
              (loc.returncode, loc.stdout[:300], loc.stderr[:200],
               rem.returncode, rem.stdout[:300], rem.stderr[:300]))
    argvs = []
    for n in sorted(os.listdir(logs)):
        if n.startswith("argv."):
            with open(os.path.join(logs, n)) as f:
                argvs.append(f.read().split("\n")[:-1])
    ran = [a for a in argvs if "--search" in a or "--ref" in a]
    check("both ran as ctl children of serve's (%d)" % len(ran),
          len(ran) == 2, argvs)
    check("...with \"-\" for the text in their argv, never the text",
          ran and all(a[a.index(f) + 1] == "-" for a in ran
                      for f in ("--search", "--ref") if f in a) and
          not any(SECRET in x or "pull/41" in x for a in argvs for x in a),
          ran)


def tasks(senv, cenv, check):
    """#319: a peer's --tasks through serve answers as the host's own dch:
    the host's session xt, a Claude with one task."""
    sid = "11111111-2222-4333-8444-5555555555f2"
    cfg = os.path.join(senv["HOME"], ".claude")
    pdir = os.path.join(cfg, "projects", "-home-demo-proj")
    os.makedirs(pdir, exist_ok=True)
    with open(os.path.join(pdir, sid + ".jsonl"), "w") as f:
        for o in ({"type": "user", "cwd": "/home/demo/proj",
                   "timestamp": "2026-11-14T07:00:00Z",
                   "message": {"content": "plan it"}},
                  {"type": "assistant", "timestamp": "2026-11-14T07:00:01Z",
                   "message": {"content": [{
                       "type": "tool_use", "id": "toolu_1",
                       "name": "TaskCreate", "input": {
                           "subject": "Port the parser",
                           "description": "", "activeForm": "Porting"}}]}},
                  {"type": "user", "timestamp": "2026-11-14T07:00:02Z",
                   "toolUseResult": {"task": {"id": "1"}},
                   "message": {"content": [{"type": "tool_result",
                                            "tool_use_id": "toolu_1",
                                            "content": "ok"}]}}):
            f.write(json.dumps(o) + "\n")
    sock = os.path.join(senv["XDG_RUNTIME_DIR"], "dch-%d" % os.getuid())
    hdir = os.path.join(senv["XDG_STATE_HOME"], "dch", "sessions",
                        sock.replace("/", "-"))
    os.makedirs(hdir, exist_ok=True)
    with open(os.path.join(hdir, "xt.json"), "w") as f:
        json.dump({"name": "xt", "cwd": "/home/demo/proj", "end": "exited",
                   "argv": ["claude"], "started": 1794299400,
                   "updated": 1794300000, "ended": 1794300000,
                   "sock_dir": sock,
                   "agent": {"session_id": sid, "cwd": "/home/demo/proj",
                             "config_dir": cfg}}, f)
    henv = {k: v for k, v in senv.items() if not k.startswith("DCH_XRAY_")}
    loc = subprocess.run([DCH, "--xray", "xt", "--tasks", "--json"],
                         env=henv, capture_output=True, timeout=30,
                         stdin=subprocess.DEVNULL)
    rem = subprocess.run([DCH, "--xray", "srv:xt", "--tasks", "--json"],
                         env=cenv, capture_output=True, timeout=60,
                         stdin=subprocess.DEVNULL)
    ls = loc.stdout.splitlines()
    check("a peer's --tasks answers as the host's own dch: the header, "
          "the task, done",
          loc.returncode == 0 and len(ls) == 3 and
          b'"source":"claude"' in ls[0] and b'"Port the parser"' in ls[1] and
          ls[2] == b'{"done":true,"count":1,"dropped":0}' and
          (rem.returncode, rem.stdout) == (0, loc.stdout),
          (loc.returncode, loc.stdout[:300], loc.stderr[:200],
           rem.returncode, rem.stdout[:300], rem.stderr[:300]))


def tasks_command(senv, cenv, logs, check):
    """#321: session xc on the host (a History Claude whose cwd exists),
    the host's config naming a command, the peer's config naming another
    one. A peer's --tasks runs the host's, with the host's argv and the
    session's name and cwd; the peer's command never runs, its marked
    environment and its cwd never reach the command."""
    sid = "11111111-2222-4333-8444-5555555555f2"	# tasks()'s transcript
    hcwd = os.path.join(senv["HOME"], "xc proj")
    os.makedirs(hcwd)
    sock = os.path.join(senv["XDG_RUNTIME_DIR"], "dch-%d" % os.getuid())
    hdir = os.path.join(senv["XDG_STATE_HOME"], "dch", "sessions",
                        sock.replace("/", "-"))
    with open(os.path.join(hdir, "xc.json"), "w") as f:
        json.dump({"name": "xc", "cwd": hcwd, "end": "exited",
                   "argv": ["claude"], "started": 1794299400,
                   "updated": 1794300000, "ended": 1794300000,
                   "sock_dir": sock,
                   "agent": {"session_id": sid, "cwd": hcwd,
                             "config_dir": os.path.join(senv["HOME"],
                                                        ".claude")}}, f)
    host = os.path.join(senv["HOME"], "host-tasks")
    peer = os.path.join(cenv["HOME"], "peer-tasks")
    mark = os.path.join(cenv["HOME"], "peer-ran")
    with open(host, "w") as f:
        f.write("#!/bin/sh\necho '{\"title\":\"host list\"}'\n"
                "for v in \"$@\" \"$DCH_SESSION\" \"$DCH_SESSION_CWD\" "
                "\"$DCH_AGENT\" \"$DCH_AGENT_SESSION_ID\" \"$(pwd)\" "
                "\"${XC_PEER_MARK-unset}\"; do\n"
                "  printf '{\"title\":\"<%s>\"}\\n' \"$v\"\ndone\n")
    with open(peer, "w") as f:
        f.write("#!/bin/sh\ntouch '%s'\necho '{\"title\":\"peer\"}'\n"
                % mark)
    for p in (host, peer):
        os.chmod(p, 0o755)
    with open(senv["DCH_CONFIG"], "a") as f:
        f.write("tasks_command = %s host-arg\n" % host)
    with open(cenv["DCH_CONFIG"], "a") as f:
        f.write("tasks_command = %s\n" % peer)
    henv = {k: v for k, v in senv.items() if not k.startswith("DCH_XRAY_")}
    loc = subprocess.run([DCH, "--xray", "xc", "--tasks", "--json"],
                         env=henv, capture_output=True, timeout=30,
                         stdin=subprocess.DEVNULL)
    rem = subprocess.run([DCH, "--xray", "srv:xc", "--tasks", "--json"],
                         env=dict(cenv, XC_PEER_MARK="1"), cwd=cenv["HOME"],
                         capture_output=True, timeout=60,
                         stdin=subprocess.DEVNULL)
    try:
        ls = [json.loads(l) for l in rem.stdout.splitlines()]
    except ValueError:
        ls = []
    titles = [l["task"]["title"] for l in ls if "task" in l]
    check("tasks_command through serve: the host's command answers, as "
          "the host's own dch does",
          rem.returncode == 0 and rem.stdout == loc.stdout and ls and
          ls[0]["source"] == "command" and ls[0]["title"] == "host list",
          (rem.returncode, rem.stdout[:400], rem.stderr[:300],
           loc.stdout[:300]))
    check("...with the host's argv, the session's name and cwd, no peer "
          "environment",
          titles == ["<host-arg>", "<xc>", "<%s>" % hcwd, "<claude>",
                     "<%s>" % sid, "<%s>" % hcwd, "<unset>"], titles)
    check("...and the peer's own tasks_command never ran",
          not os.path.exists(mark))
    ctl = []
    for n in sorted(os.listdir(logs)):
        if n.startswith("argv."):
            with open(os.path.join(logs, n)) as f:
                a = f.read().split("\n")[:-1]
            if "--tasks" in a and "xc" in a:
                ctl.append(a)
    check("...its ctl child's argv is dch's own: --xray xc --tasks --json",
          ctl == [["--xray", "xc", "--tasks", "--json"]], ctl)
    # the host's command failing: the built-in source, its header's warn
    with open(host, "w") as f:
        f.write("#!/bin/sh\necho 'host ledger down' >&2\nexit 1\n")
    rem = subprocess.run([DCH, "--xray", "srv:xc", "--tasks", "--json"],
                         env=cenv, capture_output=True, timeout=60,
                         stdin=subprocess.DEVNULL)
    ls = rem.stdout.splitlines()
    check("tasks_command through serve, failing: the built-in rows, the "
          "header's warn",
          rem.returncode == 0 and len(ls) == 3 and
          b'"source":"claude"' in ls[0] and
          b'"warn":"tasks_command: exit 1: host ledger down"' in ls[0] and
          b'"Port the parser"' in ls[1], (rem.returncode, rem.stdout[:400],
                                         rem.stderr[:300]))


def memory_command(senv, cenv, check):
    """#321: a peer's --memory of session xc runs the host's
    memory_command (the host's temp config): source command, its rows,
    the session's name and cwd; the peer's own memory_command never runs."""
    hcwd = os.path.join(senv["HOME"], "xc proj")	# tasks_command()'s
    host = os.path.join(senv["HOME"], "host-memory")
    peer = os.path.join(cenv["HOME"], "peer-memory")
    mark = os.path.join(cenv["HOME"], "peer-mem-ran")
    with open(host, "w") as f:
        f.write("#!/bin/sh\necho '{\"title\":\"host notes\"}'\n"
                "echo '{\"memory\":{\"id\":\"m1\",\"title\":\"Note one\","
                "\"kind\":\"user\"}}'\n"
                "printf '{\"id\":\"env\",\"title\":\"<%s|%s>\"}\\n' "
                "\"$DCH_SESSION\" \"$(pwd)\"\n")
    with open(peer, "w") as f:
        f.write("#!/bin/sh\ntouch '%s'\necho '{\"title\":\"peer\"}'\n"
                % mark)
    for p in (host, peer):
        os.chmod(p, 0o755)
    with open(senv["DCH_CONFIG"], "a") as f:
        f.write("memory_command = %s\n" % host)
    with open(cenv["DCH_CONFIG"], "a") as f:
        f.write("memory_command = %s\n" % peer)
    henv = {k: v for k, v in senv.items() if not k.startswith("DCH_XRAY_")}
    loc = subprocess.run([DCH, "--xray", "xc", "--memory", "--json"],
                         env=henv, capture_output=True, timeout=30,
                         stdin=subprocess.DEVNULL)
    rem = subprocess.run([DCH, "--xray", "srv:xc", "--memory", "--json"],
                         env=cenv, cwd=cenv["HOME"], capture_output=True,
                         timeout=60, stdin=subprocess.DEVNULL)
    try:
        ls = [json.loads(l) for l in rem.stdout.splitlines()]
    except ValueError:
        ls = []
    m = [l["memory"] for l in ls if "memory" in l]
    check("memory_command through serve: source command, the host's "
          "command answers as the host's own dch does",
          rem.returncode == 0 and rem.stdout == loc.stdout and ls and
          ls[0] == {"schema": 1, "block": "memory", "source": "command",
                    "title": "host notes", "partial": False},
          (rem.returncode, rem.stdout[:400], rem.stderr[:300],
           loc.stdout[:300]))
    check("...its rows: the note, the session's name and cwd, then done",
          [x["title"] for x in m] == ["Note one", "<xc|%s>" % hcwd] and
          m[0]["kind"] == "user" and
          ls[-1] == {"done": True, "count": 2, "dropped": 0}, ls)
    check("...and the peer's own memory_command never ran",
          not os.path.exists(mark))


def questions_command(senv, cenv, check):
    """#652: a peer's --questions of session xc runs the host's
    questions_command: source command, its rows, as the host's own dch
    answers; the peer's own questions_command never runs."""
    hcwd = os.path.join(senv["HOME"], "xc proj")	# tasks_command()'s
    host = os.path.join(senv["HOME"], "host-questions")
    peer = os.path.join(cenv["HOME"], "peer-questions")
    mark = os.path.join(cenv["HOME"], "peer-q-ran")
    with open(host, "w") as f:
        f.write("#!/bin/sh\necho '{\"title\":\"host questions\"}'\n"
                "echo '{\"question\":{\"id\":\"OQ-1\",\"title\":\"Ship?\","
                "\"status\":\"pending\",\"label\":\"OPEN\"}}'\n"
                "printf '{\"id\":\"env\",\"title\":\"<%s|%s>\"}\\n' "
                "\"$DCH_SESSION\" \"$(pwd)\"\n")
    with open(peer, "w") as f:
        f.write("#!/bin/sh\ntouch '%s'\necho '{\"title\":\"peer\"}'\n"
                % mark)
    for p in (host, peer):
        os.chmod(p, 0o755)
    with open(senv["DCH_CONFIG"], "a") as f:
        f.write("questions_command = %s\n" % host)
    with open(cenv["DCH_CONFIG"], "a") as f:
        f.write("questions_command = %s\n" % peer)
    henv = {k: v for k, v in senv.items() if not k.startswith("DCH_XRAY_")}
    loc = subprocess.run([DCH, "--xray", "xc", "--questions", "--json"],
                         env=henv, capture_output=True, timeout=30,
                         stdin=subprocess.DEVNULL)
    rem = subprocess.run([DCH, "--xray", "srv:xc", "--questions", "--json"],
                         env=cenv, cwd=cenv["HOME"], capture_output=True,
                         timeout=60, stdin=subprocess.DEVNULL)
    try:
        ls = [json.loads(l) for l in rem.stdout.splitlines()]
    except ValueError:
        ls = []
    q = [l["question"] for l in ls if "question" in l]
    check("questions_command through serve: source command, the host's "
          "command answers as the host's own dch does",
          rem.returncode == 0 and rem.stdout == loc.stdout and ls and
          ls[0]["source"] == "command" and ls[0]["session"] == "xc" and
          ls[0]["title"] == "host questions",
          (rem.returncode, rem.stdout[:400], rem.stderr[:300],
           loc.stdout[:300]))
    check("...its rows: the question, the session's name and cwd, then done",
          [x["title"] for x in q] == ["Ship?", "<xc|%s>" % hcwd] and
          q[0]["label"] == "OPEN" and
          ls[-1] == {"done": True, "count": 2, "dropped": 0}, ls)
    check("...and the peer's own questions_command never ran",
          not os.path.exists(mark))


def define_command(senv, cenv, check, log):
    """#405: a peer's --ref OQ-97 of session xa (xn1's; no transcript
    defines it) runs the host's define_command: its definition, source
    command, the ref and session as the host's own dch gives them; the
    peer's own define_command never runs."""
    host = os.path.join(senv["HOME"], "host-define")
    peer = os.path.join(cenv["HOME"], "peer-define")
    mark = os.path.join(cenv["HOME"], "peer-define-ran")
    with open(host, "w") as f:
        f.write("#!/bin/sh\nprintf '{\"title\":\"<%s|%s|%s>\",\"status\":"
                "\"open\"}\\n' \"$1\" \"$DCH_REF_SHAPE\" \"$DCH_SESSION\"\n")
    with open(peer, "w") as f:
        f.write("#!/bin/sh\ntouch '%s'\necho peer\n" % mark)
    for p in (host, peer):
        os.chmod(p, 0o755)
    # a new file's first exec can wait about 3 s on endpoint security
    # clock (#405): run the host's once first (never the peer's: its mark)
    subprocess.run([host], stdin=subprocess.DEVNULL,
                   stdout=subprocess.DEVNULL, timeout=60)
    with open(senv["DCH_CONFIG"], "a") as f:
        f.write("define_command = %s\n" % host)
    with open(cenv["DCH_CONFIG"], "a") as f:
        f.write("define_command = %s\n" % peer)
    henv = {k: v for k, v in senv.items() if not k.startswith("DCH_XRAY_")}
    clock = re.compile(rb'"elapsed_ms":\d+')
    loc = subprocess.run([DCH, "--xray", "xa", "--ref", "OQ-97", "--json"],
                         env=henv, capture_output=True, timeout=30,
                         stdin=subprocess.DEVNULL)
    rem = subprocess.run([DCH, "--xray", "srv:xa", "--ref", "OQ-97",
                          "--json"], env=cenv, cwd=cenv["HOME"],
                         capture_output=True, timeout=60,
                         stdin=subprocess.DEVNULL)
    try:
        ds = [json.loads(l)["definition"] for l in rem.stdout.splitlines()
              if b'"definition"' in l]
    except ValueError:
        ds = []
    check("define_command through serve: the host's command defines "
          "OQ-97, as the host's own dch does",
          rem.returncode == 0 and clock.sub(b"", rem.stdout) ==
          clock.sub(b"", loc.stdout) and len(ds) == 1 and
          ds[0]["source"] == "command" and
          ds[0]["title"] == "<OQ-97|ticket|xa>" and
          ds[0]["status"] == "open",
          (rem.returncode, rem.stdout[-500:], rem.stderr[:300],
           loc.stdout[-300:]))
    check("...and the peer's own define_command never ran",
          not os.path.exists(mark))
    # #411: the peer chooses the ref; the host's command gets it as the
    # peer wrote it, and serve's log line records it
    url = "https://github.com/o/r/pull/41"
    rem = subprocess.run([DCH, "--xray", "srv:xa", "--ref", url, "--json"],
                         env=cenv, cwd=cenv["HOME"], capture_output=True,
                         timeout=60, stdin=subprocess.DEVNULL)
    try:
        ds = [json.loads(l)["definition"] for l in rem.stdout.splitlines()
              if b'"definition"' in l]
    except ValueError:
        ds = []
    check("...a peer's ref reaches the host's command as the peer wrote it",
          rem.returncode == 0 and len(ds) == 1 and
          ds[0]["title"] == "<%s|pull|xa>" % url,
          (rem.returncode, rem.stdout[-500:], rem.stderr[:300]))
    check("...and serve's log line for that ctl records the ref",
          re.search(r"ctl --xray xa --ref %s \(pid \d+\)" % re.escape(url),
                    open(log).read()), open(log).read()[-600:])


def remote_dash(cenv, check):
    """LOW-SI3: a remote-routed host:name's "-" is never read on the client:
    an open writer gets the /dev/null run's answer at once, not after the
    5 s stdin deadline."""
    for flag in ("--search", "--ref"):
        a = [DCH, "--xray", "srv:xa", flag, "-", "--json"]
        want = subprocess.run(a, env=cenv, capture_output=True, timeout=60,
                              stdin=subprocess.DEVNULL)
        p = subprocess.Popen(a, env=cenv, stdin=subprocess.PIPE,
                             stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        t0 = time.time()
        try:
            p.stdin.write(b"needle\n")
            p.stdin.flush()     # left open: a client that read would wait 5 s
        except BrokenPipeError:
            pass                # it already exited, never reading: the point
        try:
            rc = p.wait(timeout=30)
        except subprocess.TimeoutExpired:
            p.kill()
            rc = None
        dt = time.time() - t0
        got = (rc, p.stdout.read(), p.stderr.read())
        try:
            p.stdin.close()
        except BrokenPipeError:
            pass
        check("a peer's %s - with an open stdin is not read on the client "
              "(%.1f s)" % (flag, dt), dt < 4 and want.returncode == 2 and
              got == (want.returncode, want.stdout, want.stderr),
              (got, want.returncode, want.stderr, dt))


def define_ref_log(senv, cenv, check, log):
    """#417: serve's log line records a --ref flag's whole text (up to 256
    bytes, never cut inside a character), and never a --search value that
    reads --ref."""
    url = "https://example.co/" + "\u00e9" * 110 + "/x"
    rem = subprocess.run([DCH, "--xray", "srv:xa", "--ref", url, "--json"],
                         env=cenv, cwd=cenv["HOME"], capture_output=True,
                         timeout=60, stdin=subprocess.DEVNULL)
    text = open(log, encoding="utf-8", errors="replace").read()
    check("serve's log records a %d-byte ref whole" % len(url.encode()),
          rem.returncode == 0 and re.search(
              r"ctl --xray xa --ref %s \(pid \d+\)" % re.escape(url), text),
          (rem.returncode, rem.stderr[:300], text[-700:]))
    before = len(text)
    rem = subprocess.run([DCH, "--xray", "srv:xa", "--search", "--ref",
                          "--json"], env=cenv, cwd=cenv["HOME"],
                         capture_output=True, timeout=60,
                         stdin=subprocess.DEVNULL)
    new = open(log, encoding="utf-8", errors="replace").read()[before:]
    check("...a --search whose text is --ref: no ref in the log line",
          rem.returncode == 0 and re.search(r"ctl --xray xa \(pid \d+\)",
                                            new) and "--ref" not in new,
          (rem.returncode, rem.stderr[:300], new[-500:]))


def main():
    tmp = os.path.realpath(tempfile.mkdtemp(prefix="dchsxe", dir=os.environ.get("DCH_TEST_TMP", "/tmp")))
    fake, wrap, logs = (os.path.join(tmp, d) for d in ("fake", "wrap", "logs"))
    for d in (fake, wrap, logs):
        os.makedirs(d)
    fake_ts(fake)
    for name, obj in (("status.json", OWNER), ("whois.json", WHOIS)):
        with open(os.path.join(fake, name), "w") as f:
            json.dump(obj, f)
    with open(os.path.join(fake, "ip.txt"), "w") as f:
        f.write("100.100.1.1\n")
    with open(os.path.join(wrap, "dch"), "w") as f:
        # written aside, then renamed: a ctl.<pid> file is complete
        f.write("#!/bin/sh\nprintf '%%s\\n' \"$@\" > '%s/.argv.'$$\n"
                "/bin/mv '%s/.argv.'$$ '%s/argv.'$$\n"
                "/usr/bin/env | /usr/bin/grep '^DCH_XRAY_' "
                "> '%s/.ctl.'$$\n/bin/mv '%s/.ctl.'$$ '%s/ctl.'$$\n"
                "exec '%s' \"$@\"\n" % ((logs,) * 6 + (DCH,)))
    for p in (os.path.join(fake, "tailscale"), os.path.join(wrap, "dch")):
        os.chmod(p, 0o755)
    base = {k: v for k, v in os.environ.items()
            if not k.startswith(("DCH_", "MallocStackLogging"))}

    def side(name, **kw):
        d = os.path.join(tmp, name)
        os.makedirs(os.path.join(d, "home"))
        return dict(base, XDG_RUNTIME_DIR=d, XDG_STATE_HOME=d + "/st",
                    HOME=d + "/home", DCH_LOGIN_ENV="0",
                    DCH_CONFIG=d + "/config", SHELL="/bin/sh",
                    PATH=wrap + ":" + fake + ":/usr/bin:/bin", **kw)

    senv = side("srv", DCH_NO_REMOTE="1", DCH_SERVE_TEST_LOOPBACK="1",
                DCH_XRAY_NOCLOCK="1", DCH_XRAY_CAPS="1:1000",
                DCH_XRAY_MEVERY="1500", DCH_XRAY_STDIN_MS="1")
    # the list's 300 ms box (RM_BOX_MS) can end before serve has forked
    # its ctl on a loaded machine; the box is not what this test is about
    cenv = side("cli", DCH_REMOTE_BOX_MS="5000")
    log = os.path.join(tmp, "serve.log")
    fails = []

    def check(msg, cond, extra=""):
        print("  %s %s" % ("ok  " if cond else "FAIL", msg))
        if not cond:
            fails.append(msg)
            if extra:
                print("       " + str(extra)[:900])

    with open(log, "w") as lf:
        sp = subprocess.Popen(["dch", "serve", "--bind", "127.0.0.1",
                               "--port", "0"], executable=DCH, env=senv,
                              stdin=subprocess.DEVNULL,
                              stdout=subprocess.DEVNULL, stderr=lf)
    try:
        port, end = None, time.time() + 30
        while time.time() < end and port is None and sp.poll() is None:
            m = re.search(r"listening on 127\.0\.0\.1:(\d+)", open(log).read())
            port = int(m.group(1)) if m else None
            time.sleep(0.05)
        check("dch serve listens on a loopback test port", port is not None,
              open(log).read()[-600:])
        if port is not None:
            with open(cenv["DCH_CONFIG"], "w") as f:
                f.write("remote_hosts = srv=127.0.0.1:%d\n" % port)
            # ask again until a ctl's log is complete, 30 s in all
            got, end, r = {}, time.time() + 30, None
            while not got and time.time() < end:
                try:
                    r = subprocess.run([DCH, "--ls-json", "--remote"],
                                       env=cenv, capture_output=True,
                                       timeout=max(1, end - time.time()),
                                       text=True, stdin=subprocess.DEVNULL)
                except subprocess.TimeoutExpired:
                    pass
                for n in sorted(os.listdir(logs)):
                    if n.startswith("ctl."):
                        with open(os.path.join(logs, n)) as f:
                            got[n] = f.read()
            check("a peer's list ran a ctl child of serve's",
                  len(got) > 0, (r and (r.returncode, r.stdout, r.stderr),
                                 open(log).read()[-600:]))
            check("...without DCH_XRAY_NOCLOCK, DCH_XRAY_CAPS, "
                  "DCH_XRAY_MEVERY or DCH_XRAY_STDIN_MS in its environment",
                  got and not any(got.values()), got)
            xn1(senv, cenv, logs, check)
            remote_dash(cenv, check)
            tasks(senv, cenv, check)
            tasks_command(senv, cenv, logs, check)
            memory_command(senv, cenv, check)
            questions_command(senv, cenv, check)
            define_command(senv, cenv, check, log)
            define_ref_log(senv, cenv, check, log)
    finally:
        if sp.poll() is None:
            sp.send_signal(signal.SIGTERM)
            try:
                sp.wait(10)
            except subprocess.TimeoutExpired:
                sp.kill()
                sp.wait(10)
        shutil.rmtree(tmp, ignore_errors=True)
    print("all ok" if not fails else "%d FAILED" % len(fails))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
