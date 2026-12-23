#!/usr/bin/env python3
"""`dch --xray <n> --tasks --json` with a tasks_command, and `--memory` with
a memory_command (#321): the user's command answers first, the built-in
source only when it gives no row.

An ended Claude session (a history record and a synthetic transcript with
one task) and a live shell session. Covered: rows -> source command with
the command's title, the header at the first row (before the command
ends), the done line; no row and exit 0 -> the built-in answer byte for
byte; exit 1 with no row -> the built-in rows and a header warn; a missing
program -> the same; rows then a hang -> the rows and a done warn inside
the 5 s limit; a shell session -> source command too; the command's
environment and cwd per session kind. --memory: rows -> source command, a
body cut at 16 KB; no row -> the built-in answer byte for byte; exit 1 ->
the built-in rows and a header warn; rows then a hang -> a done warn.
The done line's dropped (invalid, over 64 KB, past the row cap); a
session with no corpus: a failed command still says its warn.
Temp HOME, DCH_CONFIG, runtime dir.

Run:  python3 tests/xcmd_tasks_test.py        (uses ./dch; run.sh isolates)
"""
import isolate  # noqa: F401  first (#930)
import json, os, shutil, subprocess, sys, tempfile, time

HERE = os.path.dirname(os.path.abspath(__file__))
DCH = os.path.abspath(os.environ.get("DCH", os.path.join(HERE, "..", "dch")))
fails = [0]


def check(msg, cond, detail=""):
    print("  %s %s" % ("ok  " if cond else "FAIL", msg))
    if not cond:
        fails[0] += 1
        if detail:
            print("       " + str(detail)[:900])


T = os.path.realpath(tempfile.mkdtemp(prefix="xct",
                                      dir=os.environ.get("DCH_TEST_TMP")))
HOME = os.path.join(T, "home")
PROJ = os.path.join(T, "proj dir")
os.makedirs(HOME)
os.makedirs(PROJ)
CONFIG = os.path.join(T, "config")
ENV = {k: v for k, v in os.environ.items()
       if not k.startswith(("DCH_SESSION", "DCH_SOCKET_DIR", "DCH_DEBUG",
                            "CLAUDE", "Malloc"))}
ENV.update(XDG_RUNTIME_DIR=T, XDG_STATE_HOME=os.path.join(T, "state"),
           HOME=HOME, DCH_CONFIG=CONFIG, DCH_LOGIN_ENV="0", DCH_NO_REMOTE="1")
SID = "11111111-2222-4333-8444-5555555555d1"
PY = sys.executable


def dch(*a, timeout=30):
    return subprocess.run([DCH] + list(a), capture_output=True, text=True,
                          timeout=timeout, env=ENV, stdin=subprocess.DEVNULL)


def tasks(n, what="--tasks"):
    """(rc, raw stdout, [parsed lines], stderr)"""
    r = dch("--xray", n, what, "--json")
    try:
        ls = [json.loads(l) for l in r.stdout.splitlines()]
    except ValueError:
        ls = []
    return r.returncode, r.stdout, ls, r.stderr


def config(cmd, key="tasks_command"):
    with open(CONFIG, "w") as f:
        if cmd is not None:
            f.write("%s = %s\n" % (key, cmd))


def script(name, body, py=False):
    p = os.path.join(T, name)
    with open(p, "w") as f:
        f.write(("#!%s\n" % PY if py else "#!/bin/sh\n") + body)
    os.chmod(p, 0o755)
    return p


def ended_claude():
    """xt-ended: a History Claude whose transcript made one task"""
    cfg = os.path.join(HOME, ".claude")
    pdir = os.path.join(cfg, "projects", "-proj")
    os.makedirs(pdir, exist_ok=True)
    with open(os.path.join(pdir, SID + ".jsonl"), "w") as f:
        for o in ({"type": "user", "cwd": PROJ,
                   "timestamp": "2026-11-14T07:00:00Z",
                   "message": {"content": "plan it"}},
                  {"type": "assistant", "timestamp": "2026-11-14T07:00:01Z",
                   "message": {"content": [{
                       "type": "tool_use", "id": "toolu_1",
                       "name": "TaskCreate", "input": {
                           "subject": "Built-in task", "description": "",
                           "activeForm": "Building"}}]}},
                  {"type": "user", "timestamp": "2026-11-14T07:00:02Z",
                   "toolUseResult": {"task": {"id": "1"}},
                   "message": {"content": [{"type": "tool_result",
                                            "tool_use_id": "toolu_1",
                                            "content": "ok"}]}}):
            f.write(json.dumps(o) + "\n")
    mdir = os.path.join(pdir, "memory")	# the built-in --memory's one row
    os.makedirs(mdir, exist_ok=True)
    with open(os.path.join(mdir, "note.md"), "w") as f:
        f.write("Built-in memory\n")
    sock = os.path.join(T, "dch-%d" % os.getuid())
    hdir = os.path.join(T, "state", "dch", "sessions", sock.replace("/", "-"))
    os.makedirs(hdir, exist_ok=True)
    with open(os.path.join(hdir, "xt-ended.json"), "w") as f:
        json.dump({"name": "xt-ended", "cwd": PROJ, "end": "exited",
                   "argv": ["claude"], "started": 1794299400,
                   "updated": 1794300000, "ended": 1794300000,
                   "sock_dir": sock,
                   "agent": {"session_id": SID, "cwd": PROJ,
                             "config_dir": cfg}}, f)


# rows naming what the command saw: its env, cwd and argv
ENVS = script("envs.py", r'''
import json, os, sys
print(json.dumps({"title": "Env list"}))
for k in ("DCH_SESSION", "DCH_SESSION_CWD", "DCH_AGENT",
          "DCH_AGENT_SESSION_ID", "DCH_ROWS_MAX", "DCH_SESSION_HARNESS",
          "DCH_SESSION_ALIAS"):
    print(json.dumps({"id": k, "title": "<%s>" % os.environ.get(k, "UNSET"),
                      "status": "in_progress"}))
print(json.dumps({"id": "cwd", "title": "<%s>" % os.getcwd()}))
print(json.dumps({"id": "argv", "title": "<%s>" % " ".join(sys.argv[1:])}))
''', py=True)


def seen(ls):
    return {l["task"]["id"]: l["task"]["title"] for l in ls if "task" in l}


def memory():
    """--memory with a memory_command: the same rule as --tasks"""
    config(None)
    rc, base, bls, err = tasks("xt-ended", "--memory")
    ids = [l["memory"]["id"] for l in bls if "memory" in l]
    check("memory, no command: the built-in answer (source claude, note.md)",
          rc == 0 and bls and bls[0]["source"] == "claude" and "note" in ids
          and "warn" not in bls[0], (rc, base, err))
    config(script("mem.py", r'''
import json, os
print(json.dumps({"title": "My notes"}))
print(json.dumps({"memory": {"id": "a", "title": "Note A", "kind": "user",
                             "body": "x" * 20000}}))
print(json.dumps({"id": "env", "title": "<%s|%s|%s>" % (
    os.environ.get("DCH_SESSION"), os.environ.get("DCH_AGENT"),
    os.getcwd())}))
''', py=True), "memory_command")
    rc, out, ls, err = tasks("xt-ended", "--memory")
    m = [l["memory"] for l in ls if "memory" in l]
    check("memory rows: source command, the title, no session keys",
          rc == 0 and ls and ls[0] == {"schema": 1, "block": "memory",
                                       "source": "command",
                                       "title": "My notes", "partial": False},
          (out[:400], err))
    check("memory rows: only the command's, the body cut at 16 KB, done",
          len(m) == 2 and "Built-in memory" not in out and
          m[0]["title"] == "Note A" and len(m[0]["body"]) == 16384 and
          m[0].get("cut") is True and
          m[1]["title"] == "<xt-ended|claude|%s>" % PROJ and
          ls[-1] == {"done": True, "count": 2, "dropped": 0},
          (out[-400:], err))
    # the command's own "cut": true is kept, false gives none (#350)
    config(script("mcut.py", r'''
import json
print(json.dumps({"id": "c", "title": "C", "body": "short", "cut": True}))
print(json.dumps({"id": "d", "title": "D", "body": "short", "cut": False}))
print(json.dumps({"id": "e", "title": "E", "cut": True}))
''', py=True), "memory_command")
    rc, out, ls, err = tasks("xt-ended", "--memory")
    m = [l["memory"] for l in ls if "memory" in l]
    check("memory rows: a row's own cut:true kept, cut:false none",
          len(m) == 3 and m[0]["body"] == "short" and
          m[0].get("cut") is True and "cut" not in m[1], (out, err))
    # no body, nothing cut: no "cut" (#355, NIT-V13)
    check("memory rows: cut:true with no body gives no cut",
          len(m) == 3 and m[2]["body"] is None and "cut" not in m[2],
          (out, err))
    config(script("mempty.sh", "exit 0\n"), "memory_command")
    rc, out, ls, err = tasks("xt-ended", "--memory")
    check("memory, an empty answer: the built-in answer byte for byte",
          rc == 0 and out == base, (out, base))
    config(script("mfail.sh", "echo 'notes down' >&2\nexit 1\n"),
           "memory_command")
    rc, out, ls, err = tasks("xt-ended", "--memory")
    check("memory, exit 1 with no row: the built-in rows, the header's warn",
          rc == 0 and ls and
          ls[0].get("warn") == "memory_command: exit 1: notes down" and
          {k: v for k, v in ls[0].items() if k != "warn"} == bls[0] and
          ls[1:] == bls[1:], (out, err))
    config(script("mhang.sh", "echo '{\"id\":\"h\",\"title\":\"before the hang\"}'\n"
                  "exec sleep 30\n"), "memory_command")
    t0 = time.monotonic()
    rc, out, ls, err = tasks("xt-ended", "--memory")
    wall = time.monotonic() - t0
    check("memory rows then a hang: the rows, done carries the warn (%.1f s)"
          % wall,
          rc == 0 and len(ls) == 3 and ls[0]["source"] == "command" and
          ls[1]["memory"]["title"] == "before the hang" and
          ls[2] == {"done": True, "count": 1, "dropped": 0,
                    "warn": "memory_command: stopped early after 5 s"} and
          wall < 7, (out, err))
    config("%s" % ENVS, "memory_command")
    rc, out, ls, err = tasks("xt-ended")
    check("a memory_command does not answer --tasks",
          rc == 0 and ls and ls[0]["source"] == "claude", out[:300])


def descriptions():
    """a row's description passes through like a memory body (#754)"""
    config(script("tdesc.py", r'''
import json
print(json.dumps({"id": "a", "title": "A", "note": "n",
                  "description": "whole\nline two \u00e9"}))
print(json.dumps({"id": "b", "title": "B", "description": "\u00e9" * 10000}))
print(json.dumps({"id": "c", "title": "C", "description": "short",
                  "cut": True}))
print(json.dumps({"id": "d", "title": "D", "description": "short",
                  "cut": False}))
print(json.dumps({"id": "e", "title": "E", "cut": True}))
print(json.dumps({"id": "f", "title": "F", "description": "  \n "}))
print(json.dumps({"id": "g", "title": "G", "description": 5}))
''', py=True))
    rc, out, ls, err = tasks("xt-ended")
    t = {l["task"]["id"]: l["task"] for l in ls if "task" in l}
    raw = {l["task"]["id"]: list(l["task"]) for l in ls if "task" in l}
    check("task description: passed whole, key order note, description",
          len(t) == 7 and t["a"].get("description", "MISSING") == "whole\nline two \u00e9" and
          "cut" not in t["a"] and
          raw["a"][raw["a"].index("note") + 1] == "description", (out, err))
    check("task description: over 16 KB cut on a UTF-8 boundary, then cut",
          len(t["b"].get("description", "MISSING").encode()) == 16384 and
          set(t["b"].get("description", "MISSING")) == {"\u00e9"} and
          raw["b"][raw["b"].index("description") + 1] == "cut" and
          t["b"].get("cut") is True, (out[:300], err))
    check("task description: the command's own cut:true kept, false none",
          t["c"].get("cut") is True and "cut" not in t["d"] and
          raw["c"][raw["c"].index("description") + 1] == "cut", (out, err))
    check("task description: absent, blank or not text -> null, no cut",
          all(t[k].get("description", "MISSING") is None and "cut" not in t[k]
              for k in "efg"), (out, err))


def main():
    ended_claude()
    config(None)
    rc, base, bls, err = tasks("xt-ended")
    check("no tasks_command: the built-in answer (source claude, 1 task)",
          rc == 0 and len(bls) == 3 and bls[0]["source"] == "claude" and
          bls[1]["task"]["title"] == "Built-in task" and
          bls[2] == {"done": True, "count": 1, "dropped": 0}, (rc, base, err))

    descriptions()

    # --- rows: the command is the source ----------------------------------
    config("%s 'one arg' two" % ENVS)
    rc, out, ls, err = tasks("xt-ended")
    got = seen(ls)
    check("rows: source command, the command's title, the header's keys",
          rc == 0 and ls and list(ls[0]) == ["schema", "block", "session",
                                             "session_id", "source", "title",
                                             "partial"] and
          ls[0]["source"] == "command" and ls[0]["title"] == "Env list" and
          ls[0]["session"] == "xt-ended" and ls[0]["session_id"] == SID and
          ls[0]["partial"] is False, (rc, out[:600], err))
    check("rows: only the command's rows, canonical, then done, no warn",
          len(ls) == 11 and "Built-in task" not in out and
          ls[1]["task"]["status"] == "active" and
          ls[1]["task"]["label"] == "in_progress" and
          ls[-1] == {"done": True, "count": 9, "dropped": 0}, out[-600:])
    check("rows: an ended Claude's environment (session, agent, its id)",
          got.get("DCH_SESSION") == "<xt-ended>" and
          got.get("DCH_AGENT") == "<claude>" and
          got.get("DCH_AGENT_SESSION_ID") == "<%s>" % SID and
          got.get("DCH_ROWS_MAX") == "<50000>", got)
    check("rows: cwd is the session's (the agent's cwd, a space in it)",
          got.get("DCH_SESSION_CWD") == "<%s>" % PROJ and
          got.get("cwd") == "<%s>" % PROJ, got)
    check("rows: argv as the config line splits it, no shell",
          got.get("argv") == "<one arg two>", got)

    # --- DCH_SESSION_HARNESS / DCH_SESSION_ALIAS: always set -----------------
    ENV["DCH_SESSION_HARNESS"] = "bogus-h"	# inherited, must not leak
    ENV["DCH_SESSION_ALIAS"] = "bogus-a"
    rc, out, ls, err = tasks("xt-ended")
    g = seen(ls)
    check("names: none known -> both set and empty, the caller's replaced",
          g.get("DCH_SESSION_HARNESS") == "<>" and
          g.get("DCH_SESSION_ALIAS") == "<>" and "bogus" not in out, g)
    sock = os.path.join(T, "dch-%d" % os.getuid())
    with open(os.path.join(sock, "xt-ended.sock.alias"), "w") as f:
        f.write("my alias\n")
    sdir = os.path.join(HOME, ".claude", "sessions")
    os.makedirs(sdir, exist_ok=True)
    penv = dict(os.environ, DCH_SESSION="xt-ended")
    # not a platform binary: macOS hides its env from other processes
    proc = subprocess.Popen([PY, "-c", "import time; time.sleep(60)"],
                            env=penv,
                            stdout=subprocess.DEVNULL,
                            stderr=subprocess.DEVNULL)
    try:
        with open(os.path.join(sdir, "%d.json" % proc.pid), "w") as f:
            json.dump({"pid": proc.pid, "sessionId": "x", "cwd": "/",
                       "name": "perf-1"}, f, separators=(",", ":"))
        time.sleep(0.5)
        rc, out, ls, err = tasks("xt-ended")
        g = seen(ls)
        check("names: alias sidecar and harness record -> both values",
              g.get("DCH_SESSION_HARNESS") == "<perf-1>" and
              g.get("DCH_SESSION_ALIAS") == "<my alias>" and
              "bogus" not in out, ({k: v for k, v in g.items() if "NAME" in k or "HARN" in k or "ALIAS" in k}, err))
        # #661: decoded name, spaced form
        for raw, want in (
                (r'{"pid":%d,"name":"caf\u00e9 \"q\""}', 'caf\u00e9 "q"'),
                ('{"pid":%d, "name" : "spaced x" }', "spaced x"),
                (r'{"pid":%d,"name":"t\u001b]0;p\u0007x"}', "t ]0;p x")):
            with open(os.path.join(sdir, "%d.json" % proc.pid), "w") as f:
                f.write(raw % proc.pid)
            rc, out, ls, err = tasks("xt-ended")
            g = seen(ls)
            check("names: JSON-decoded harness record %r" % want,
                  g.get("DCH_SESSION_HARNESS") == "<%s>" % want, g.get("DCH_SESSION_HARNESS"))
    finally:
        proc.kill()
        proc.wait()
        os.unlink(os.path.join(sdir, "%d.json" % proc.pid))
        os.unlink(os.path.join(sock, "xt-ended.sock.alias"))
        del ENV["DCH_SESSION_HARNESS"], ENV["DCH_SESSION_ALIAS"]

    # --- the header comes at the first row, before the command ends ------
    slow = script("slow.sh", "echo '{\"title\":\"Slow\"}'\n"
                  "echo '{\"id\":1,\"title\":\"first\"}'\nsleep 2\n"
                  "echo '{\"id\":2,\"title\":\"second\"}'\n")
    config(slow)
    t0 = time.monotonic()
    p = subprocess.Popen([DCH, "--xray", "xt-ended", "--tasks", "--json"],
                         stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                         env=ENV, stdin=subprocess.DEVNULL)
    h, r1 = p.stdout.readline(), p.stdout.readline()
    t1 = time.monotonic() - t0
    rest = p.stdout.read()
    p.wait(15)
    check("streaming: the header and the first row arrive while the "
          "command still runs (%.2f s)" % t1,
          t1 < 1.8 and b'"source":"command"' in h and b'"first"' in r1 and
          b'"second"' in rest and
          rest.endswith(b'{"done":true,"count":2,"dropped":0}\n'),
          (t1, h, r1, rest))
    p.stdout.close()
    p.stderr.close()

    # --- no row: the built-in source, exactly ------------------------------
    config(script("empty.sh", "exit 0\n"))
    rc, out, ls, err = tasks("xt-ended")
    check("an empty answer, exit 0: the built-in answer byte for byte",
          rc == 0 and out == base, (out, base))
    config(script("fail.sh", "echo 'no ledger here' >&2\nexit 1\n"))
    rc, out, ls, err = tasks("xt-ended")
    check("exit 1, no row: the built-in rows, the header's warn",
          rc == 0 and ls and ls[0].get("warn") ==
          "tasks_command: exit 1: no ledger here" and
          ls[0]["source"] == "claude" and
          {k: v for k, v in ls[0].items() if k != "warn"} == bls[0] and
          ls[1:] == bls[1:], (out, err))
    config(os.path.join(T, "no-such-program"))
    rc, out, ls, err = tasks("xt-ended")
    check("a missing program: the built-in rows, the header's warn",
          rc == 0 and ls and "cannot run" in ls[0].get("warn", "") and
          ls[1:] == bls[1:], out)
    config(script("junk.sh", "echo not json\n"))
    rc, out, ls, err = tasks("xt-ended")
    check("only lines that are no row: the built-in rows, a warn",
          rc == 0 and ls and ls[0].get("warn") ==
          "tasks_command: no valid row (1 lines skipped)" and
          ls[1:] == bls[1:], out)
    # a hand-edited line past the reader's 1023 bytes: refused, never cut
    # and run (#344)
    long = script("long.sh", "echo '{\"id\":1,\"title\":\"ran\"}'\n")
    for key, what in (("tasks_command", "--tasks"),
                      ("memory_command", "--memory")):
        config("%s --x=%s-END" % (long, "A" * 1100), key)
        rc, out, ls, err = tasks("xt-ended", what)
        check("%s over 1023 bytes: no run, the built-in rows, a warn" % key,
              rc == 0 and ls and ls[0].get("warn") == key +
              ": not a command line (the config line is over 1023 bytes)"
              and ls[0]["source"] != "command" and '"ran"' not in out, out)
    # a NUL byte only ends its own line's text: the next line is still
    # read; a 1022- or 1023-byte line is whole (#350)
    a = script("a.sh", "echo '{\"id\":1,\"title\":\"ran A\"}'\n")
    b = script("b.sh", "echo '{\"id\":1,\"title\":\"ran B\"}'\n")
    for name, raw in (
            ("x<NUL>y between A and B", "tasks_command = %s\nx\0y\n"
             "tasks_command = %s\n" % (a, b)),
            ("#<NUL> before B", "#\0\ntasks_command = %s\n" % b),
            ("1022- and 1023-byte comments before B", "#%s\n#%s\n"
             "tasks_command = %s\n" % ("c" * 1021, "c" * 1022, b))):
        with open(CONFIG, "wb") as f:
            f.write(raw.encode())
        rc, out, ls, err = tasks("xt-ended")
        check("config %s: B runs, no warn" % name,
              rc == 0 and ls and ls[0]["source"] == "command" and
              "warn" not in ls[0] and seen(ls) == {"1": "ran B"}, out)

    # --- rows, then the clock ----------------------------------------------
    config(script("hang.sh", "echo '{\"id\":1,\"title\":\"before the hang\"}'"
                  "\nexec sleep 30\n"))
    t0 = time.monotonic()
    rc, out, ls, err = tasks("xt-ended")
    wall = time.monotonic() - t0
    check("rows then a hang: the rows stay, done carries the warn (%.1f s)"
          % wall,
          rc == 0 and len(ls) == 3 and ls[0]["source"] == "command" and
          "warn" not in ls[0] and ls[1]["task"]["title"] == "before the hang"
          and ls[2] == {"done": True, "count": 1, "dropped": 0,
                        "warn": "tasks_command: stopped early after 5 s"} and
          wall < 7, (out, err))
    config(script("exit3.sh", "echo '{\"id\":1,\"title\":\"a row\"}'\n"
                  "echo 'half done' >&2\nexit 3\n"))
    rc, out, ls, err = tasks("xt-ended")
    check("rows then exit 3: the rows, done carries the warn",
          rc == 0 and len(ls) == 3 and ls[0]["source"] == "command" and
          ls[2].get("warn") == "tasks_command: exit 3: half done", out)

    # --- dropped: lines left out (#321 fix round) ------------------------
    config(script("drop.py", r'''
import json
print("not json")
print("{" + " " * 70000 + "}")
for k in range(50001):
    print(json.dumps({"id": k, "title": "r%d" % k}))
''', py=True))
    rc, out, ls, err = tasks("xt-ended")
    check("dropped: an invalid line, a line over 64 KB and the one row "
          "past the 50000 cap (count 50000, dropped 3)",
          rc == 0 and ls and ls[0]["source"] == "command" and
          len(ls) == 50002 and
          ls[-1] == {"done": True, "count": 50000, "dropped": 3,
                     "warn": "tasks_command: stopped early at 50000 rows"},
          (rc, ls[-1:] if ls else out[-300:], err))
    config(script("drop2.sh", "echo junk\necho '{\"id\":1,\"title\":\"a\"}'\n"))
    rc, out, ls, err = tasks("xt-ended")
    check("dropped: an invalid line beside a row, no warn",
          rc == 0 and ls and
          ls[-1] == {"done": True, "count": 1, "dropped": 1}, out)

    # --- no corpus: a failed command is still said ------------------------
    sock = os.path.join(T, "dch-%d" % os.getuid())
    hdir = os.path.join(T, "state", "dch", "sessions", sock.replace("/", "-"))
    with open(os.path.join(hdir, "xt-gone.json"), "w") as f:
        json.dump({"name": "xt-gone", "cwd": PROJ, "end": "exited",
                   "argv": ["claude"], "started": 1794299400,
                   "updated": 1794300000, "ended": 1794300000,
                   "sock_dir": sock,
                   "agent": {"session_id": SID[:-2] + "ff", "cwd": PROJ,
                             "config_dir": os.path.join(HOME, ".claude")}},
                  f)
    config(None)
    r0 = dch("--xray", "xt-gone", "--tasks", "--json")
    check("no corpus, no command: exit 1, the stderr message, no stdout",
          r0.returncode == 1 and r0.stdout == "" and
          r0.stderr == "dch: no x-ray corpus\n", (r0.returncode, r0.stdout,
                                                  r0.stderr))
    config(script("empty3.sh", "exit 0\n"))
    r = dch("--xray", "xt-gone", "--tasks", "--json")
    check("no corpus, an empty answer: the same, byte for byte",
          (r.returncode, r.stdout, r.stderr) ==
          (r0.returncode, r0.stdout, r0.stderr), (r.returncode, r.stdout,
                                                  r.stderr))
    config(script("fail3.sh", "echo 'ledger gone' >&2\nexit 1\n"))
    rc, out, ls, err = tasks("xt-gone")
    check("no corpus, the command failed: source none, the header's warn, "
          "done, exit 0",
          rc == 0 and len(ls) == 2 and ls[0]["source"] == "none" and
          ls[0]["session"] == "xt-gone" and
          ls[0].get("warn") == "tasks_command: exit 1: ledger gone" and
          ls[1] == {"done": True, "count": 0, "dropped": 0}, (rc, out, err))

    memory()

    # --- a live shell session ---------------------------------------------
    shcwd = os.path.join(T, "shell cwd")
    os.makedirs(shcwd)
    config(None)
    r = dch("--spawn", "xt-sh", "--cwd", shcwd, "sh", "-c", "sleep 120")
    check("shell: spawned", r.returncode == 0, r.stderr)
    try:
        rc, sbase, sls, err = tasks("xt-sh")
        check("shell, no command: source none, no task",
              rc == 0 and len(sls) == 2 and sls[0]["source"] == "none" and
              sls[1] == {"done": True, "count": 0, "dropped": 0},
              (rc, sbase, err))
        config(ENVS)
        rc, out, ls, err = tasks("xt-sh")
        got = seen(ls)
        check("shell with a command: source command, its rows",
              rc == 0 and ls and ls[0]["source"] == "command" and
              ls[0]["session_id"] == sls[0]["session_id"] and
              ls[-1]["count"] == 9, (out[:500], err))
        check("shell: no agent, the session's cwd",
              got.get("DCH_AGENT") == "<>" and
              got.get("DCH_AGENT_SESSION_ID") == "<>" and
              got.get("DCH_SESSION") == "<xt-sh>" and
              got.get("DCH_SESSION_CWD") == "<%s>" % shcwd and
              got.get("cwd") == "<%s>" % shcwd, got)
        config(script("empty2.sh", "exit 0\n"))
        rc, out, ls, err = tasks("xt-sh")
        check("shell, an empty answer: source none, byte for byte",
              rc == 0 and out == sbase, (out, sbase))
    finally:
        dch("-k", "xt-sh")
    return 1 if fails[0] else 0


if __name__ == "__main__":
    try:
        rc = main()
    finally:
        shutil.rmtree(T, ignore_errors=True)
    print("all ok" if not rc else "%d FAILED" % fails[0])
    sys.exit(rc)
