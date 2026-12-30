"""--ls-json "claude_session_id" and "transcript_path" per row (#079).

Both come from Claude Code's own record <config>/sessions/<pid>.json of the
one live interactive Claude under the session's child (procStart verified),
read fresh on every call; the transcript is the one regular
<config>/projects/*/<sessionId>.jsonl. Anything less certain is null.

Drives tests/fake_claude.py as one session's command, and hand-written
records for plain `sleep` children elsewhere, with HOME, the runtime dir
and the state dir all temporary. Covers: id and path for a session running
one Claude; the id following a rewritten record (/clear, resume); a missing
.jsonl; two .jsonl under different project dirs; a session with no Claude;
two Claudes in one session, the --xray --json answer's "claudes" count
saying so, 0 for a client that cannot see their records (#256); a Claude
with Claudes below it (the ancestor
joins, --xray --json agreeing, #253); a record read while it is rewritten
in place, and no wait for an empty one left by a dead Claude (#253),
nor once its pid is reused (#274); a
record whose procStart does not match; a
sessionId that is no UUID; CLAUDE_CONFIG_DIR honoured; null once the
program exits (its record removed, or left behind under a held session).
"shells" (#481): the Claude's children with fd 1 on its own
.../<sessionId>/tasks/<id>.output, newest first, the eval'd command
unquoted and cut on a UTF-8 boundary; another session's or other stdout
not listed; the key absent with no Claude. Each shell's owner (#482) from
fixture transcripts: main's (agent null) found by a binary search in a
file past one read window, a subagent's (agentId, its meta description),
descriptions cut on a UTF-8 boundary, and agent/description/background
left out for a shell named only by a malformed or unfinished line.
#487: C1 controls as spaces (a byte each); a sidechain line in the main
file without "agent"; a subagent file older than the shell, or whose
complete last line has no newline yet, not taken; FIFOs as a subagent file
or meta skipped at once; 32 unnamed shells x 250 x 1.2 MB subagent files
under 2 s (the per-call read budget). #711: each shell's "output" and
"pgid"; --stop-shell ends a shell and its child, not the Claude or a
sibling shell; no_shell, not_claude, no_session, --json, usage exit 2.
#712 "subagents": running (also one started 2000 s ago), done (tool_result,
or meta finished:true alone), failed (is_error, with finished:true too),
a background agent done or killed by its <task-notification>; ended
before the 10-minute window, a day silent, no meta: left out. "row" off a
fake "<glyph> <agentType>  <activity>" panel: the running ones by launch
order, a lingering ended run aligned by type; a type mismatch, two
offsets or a same-ms same-type tie give null; key order. #719: is_error
in Claude Code's key order (before tool_use_id) and on a two-result line
bound to its own block; meta stoppedByUser:true is failed; "ended" for
ended ones; X Y X in one ms nulls both X; an agent with no end last
written before its Claude started is left out; a panel cut at det_panel's
4096 bytes gives null rows. #758: an ended agent (finished, also 30 min ago, or stoppedByUser) owning
a live shell is "background" with "ended", aligned to the panel like a
running one; once the shell exits it is done or dropped; a running owner
stays running. #725: a Monitor task (a direct child in the
wrapper whose command a Monitor tool_use names) in "shells" with its task
id, output, description and "monitor":true, newest first beside a Bash
shell; a child no call fits left out; two of one command paired by start
order; an ambiguous one with id null; --stop-shell by a monitor's id.
#759: a subagent's Monitor with its agent and agent_description, which
makes that ended agent "background"; a main one unchanged. #762: a
subagent monitor's and a shell owner's file last in readdir order after
12 / 17 1.2 MB files of later subagents (or of ones with one line before
it): still found, the agent background. #768: "agents" counts the
running and background subagents (running only, both, background only
off the panel, none with an ended one on it), not the panel's rows.

Run:  python3 tests/transcript_test.py        (uses ./dch)
"""
import isolate  # noqa: F401  first (#930)
import calendar
import json, shlex, os, shutil, signal, stat, subprocess, sys, tempfile, time

HERE = os.path.dirname(os.path.abspath(__file__))
DCH = os.path.abspath(os.environ.get("DCH", os.path.join(HERE, "..", "dch")))
MISSING = "<no such field>"


def run(*args, env=None):
    return subprocess.run([DCH] + list(args), capture_output=True, text=True,
                          timeout=60, env=env)


def until(fn, timeout=15.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        v = fn()
        if v:
            return v
        time.sleep(0.05)
    return fn()


def proc_start(pid):
    return subprocess.run(
        ["/bin/ps", "-o", "lstart=", "-p", str(pid)], capture_output=True,
        text=True, env={"LC_ALL": "C", "TZ": "UTC"}).stdout.strip()


def main():
    if not os.access(DCH, os.X_OK):
        print("FAIL: dch not executable at", DCH)
        return 1
    tmp = os.path.realpath(tempfile.mkdtemp(prefix="dchv", dir=os.environ.get("DCH_TEST_TMP", "/tmp")))
    home, fc, bindir = (os.path.join(tmp, d) for d in ("home", "fc", "bin"))
    cfg = os.path.join(home, ".claude")
    sessdir, projects = os.path.join(cfg, "sessions"), os.path.join(cfg,
                                                                   "projects")
    for d in (fc, bindir, sessdir, projects):
        os.makedirs(d)
    shutil.copy(os.path.join(HERE, "fake_claude.py"),
                os.path.join(bindir, "claude"))
    p = os.path.join(bindir, "claude")
    os.chmod(p, os.stat(p).st_mode | stat.S_IXUSR)
    no_budget = os.environ.get("DCH_TEST_NO_BUDGET")  # before the scrub
    for k in list(os.environ):
        if k.startswith("CLAUDE") or k.startswith("DCH_"):
            del os.environ[k]
    # no --questions pass of a master in between: it writes .subdirs3 too, and
    # one within 2 s of a change to an agents dir drops that dir (#909)
    os.environ["DCH_QUESTIONS_TICK_MS"] = "600000"
    os.environ.update(HOME=home, XDG_RUNTIME_DIR=tmp, CLAUDE_CODE_TMPDIR=tmp,
                      XDG_STATE_HOME=os.path.join(tmp, "state"),
                      FAKE_CLAUDE_DIR=fc, DCH_LOGIN_ENV="0",
                      DCH_CONFIG=os.path.join(tmp, "config"),
                      PATH=bindir + os.pathsep + os.environ["PATH"])
    names = []
    fails = [0]

    def check(msg, cond):
        print("  %s %s" % ("ok  " if cond else "FAIL", msg))
        if not cond:
            fails[0] += 1

    def rows(env=None):
        out = run("--ls-json", env=env).stdout
        try:
            return {r["name"]: r for r in json.loads(out)}
        except ValueError:
            return {}

    def field(name, key, env=None):
        return rows(env).get(name, {}).get(key, MISSING)

    def spawn(name, *cmd, env=None):
        names.append(name)
        run("--spawn", name, *cmd, env=env)
        return until(lambda: child(name))

    def child(name):
        try:
            return json.loads(run("--cmd", name).stdout)["pid"]
        except (ValueError, KeyError, TypeError):
            return None

    def xray_sid(name):
        # the sid --xray --json joins, None for any corpus but a Claude's
        try:
            o = json.loads(run("--xray", name, "--json").stdout)
        except ValueError:
            return None
        return o.get("session_id") if o.get("corpus") == "claude" else None

    def xray_json(name, env=None):
        try:
            return json.loads(run("--xray", name, "--json", env=env).stdout)
        except ValueError:
            return {}

    def record(pid, sid, start=None, where=sessdir):
        rec = {"pid": pid, "sessionId": sid, "cwd": tmp,
               "procStart": proc_start(pid) if start is None else start,
               "version": "2.1.0", "kind": "interactive", "status": "idle",
               "statusUpdatedAt": 1}
        path = os.path.join(where, "%d.json" % pid)
        with open(path + ".tmp", "w") as f:
            json.dump(rec, f)
        os.rename(path + ".tmp", path)

    def transcript(sid, slug="-tmp-proj", top=projects):
        d = os.path.join(top, slug)
        os.makedirs(d, exist_ok=True)
        path = os.path.join(d, sid + ".jsonl")
        open(path, "w").close()
        return path

    try:
        # --- one Claude as the session's command (the fake) --------------
        fake = "tt-fake"
        spawn(fake, "claude")
        sid = until(lambda: (field(fake, "claude_session_id") or None)
                    if field(fake, "claude_session_id") != MISSING else None)
        recs = [json.load(open(os.path.join(sessdir, f)))
                for f in os.listdir(sessdir)]
        check("one claude: claude_session_id is its record's sessionId",
              sid is not None and [r["sessionId"] for r in recs] == [sid])
        check("one claude, no .jsonl yet: transcript_path null",
              field(fake, "transcript_path") is None)
        tp = transcript(sid) if sid else None
        check("one claude: transcript_path is the one .jsonl (absolute)",
              tp and field(fake, "transcript_path") == tp
              and os.path.isabs(tp))
        tp2 = transcript(sid, "-other-proj") if sid else None
        check("two .jsonl under different project dirs: path null, id kept",
              field(fake, "transcript_path") is None
              and field(fake, "claude_session_id") == sid)
        if tp2:
            os.unlink(tp2)
        check("the second .jsonl gone: path back",
              tp and field(fake, "transcript_path") == tp)

        # exit: the fake removes its record; a hold keeps the row
        run("--respawn", fake)
        # --run into Claude goes through the composer gate (#112), which
        # never waits: let the fake draw its composer first
        until(lambda: "auto mode on" in run("--read", fake).stdout)
        run("--run", fake, "/exit")
        until(lambda: rows().get(fake, {}).get("state") is not None and
              field(fake, "claude_session_id") is None, 15)
        r = rows().get(fake, {})
        check("program exited (held row): both null",
              fake in rows() and r.get("claude_session_id", MISSING) is None
              and r.get("transcript_path", MISSING) is None)

        # --- hand-written records on a plain child ------------------------
        a = "tt-rec"
        # 600 s: it must outlive every row up to the exit one near the end
        # (#786's 131072 files took a loaded run past 120 s)
        pa = spawn(a, "/bin/sleep", "600")
        s1 = "11111111-2222-3333-4444-555555555555"
        s2 = "66666666-7777-8888-9999-aaaaaaaaaaaa"
        record(pa, s1)
        t1, t2 = transcript(s1), transcript(s2)
        check("record on the child: id and path",
              field(a, "claude_session_id") == s1
              and field(a, "transcript_path") == t1)
        record(pa, s2)	# /clear and resume rewrite the record's sessionId
        check("rotation: the next --ls-json follows the new sessionId",
              field(a, "claude_session_id") == s2
              and field(a, "transcript_path") == t2)
        def shifted(sec):
            t = calendar.timegm(time.strptime(proc_start(pa),
                                              "%a %b %d %H:%M:%S %Y"))
            return time.strftime("%a %b %e %H:%M:%S %Y",
                                 time.gmtime(t + sec))
        record(pa, s1, start=shifted(1))
        check("procStart 1 s off the process's (#868): accepted",
              field(a, "claude_session_id") == s1
              and field(a, "transcript_path") == t1)
        record(pa, s1, start=shifted(3))
        check("procStart 3 s off the process's: both null",
              field(a, "claude_session_id") is None
              and field(a, "transcript_path") is None)
        record(pa, s1, start="Thu Jan  1 00:00:00 1970")
        check("procStart mismatch: both null",
              field(a, "claude_session_id") is None
              and field(a, "transcript_path") is None)
        record(pa, "../../../../etc/passwd")
        check("a sessionId that is no UUID: both null",
              field(a, "claude_session_id") is None
              and field(a, "transcript_path") is None)
        record(pa, s1)
        check("record restored: id back", field(a, "claude_session_id") == s1)

        # --- a session with no Claude -------------------------------------
        b = "tt-none"
        spawn(b, "/bin/sleep", "600")
        check("non-claude session: both null",
              field(b, "claude_session_id") is None
              and field(b, "transcript_path") is None)
        check("non-claude session: no shells key",
              field(b, "shells") == MISSING)
        check("a Claude with no shells: shells []", field(a, "shells") == [])

        # --- "shells" (#481): its Bash tool shells, from the kernel -------
        # The "Claude" here starts each shell Claude Code's way: fd 1 on
        # <tmp>/claude-<uid>/<project>/<sessionId>/tasks/<id>.output
        h = "tt-sh"
        ctl = os.path.join(tmp, "shctl")
        os.mkdir(ctl)
        loop = ("import json,os,subprocess as sp,sys,time\n"
                "c,seen=sys.argv[1],set()\n"
                "while True:\n"
                "    for f in sorted(os.listdir(c)):\n"
                "        if f.endswith('.json') and f not in seen:\n"
                "            seen.add(f); j=json.load(open(c+'/'+f))\n"
                "            p=sp.Popen(j['argv'],stdout=j['out'] and "
                "open(j['out'],'ab'),stdin=sp.DEVNULL,"
                "stderr=open(j.get('err') or os.devnull,'ab'),"
                "start_new_session=bool(j.get('new')))\n"
                "            open(c+'/'+f[:-5]+'.pid','w').write(str(p.pid))\n"
                "    time.sleep(0.05)\n")
        hp = spawn(h, sys.executable, "-c", loop, ctl)
        sh_sid = "48148148-1481-4814-8148-148148148148"
        record(hp, sh_sid)
        shpids = []

        def shell(key, cmd, sid=sh_sid, out=None, new=False):
            d = os.path.join(tmp, "claude-%d" % os.getuid(), "-tmp-proj", sid,
                             "tasks")
            os.makedirs(d, exist_ok=True)
            with open(os.path.join(ctl, key + ".tmp"), "w") as f:
                json.dump({"out": out or os.path.join(d, key + ".output"),
                           "new": new,
                           "argv": ["/bin/sh", "-c", "true && eval " + cmd +
                                    " < /dev/null && pwd -P >| /dev/null"]},
                          f)
            os.rename(os.path.join(ctl, key + ".tmp"),
                      os.path.join(ctl, key + ".json"))
            pid = until(lambda: open(os.path.join(ctl, key + ".pid")).read()
                        if os.path.exists(os.path.join(ctl, key + ".pid"))
                        else None)
            shpids.append(int(pid))
            # its own child (sleep) holds the same fd 1: listed once
            until(lambda: subprocess.run(["/usr/bin/pgrep", "-P", pid],
                                         capture_output=True).stdout)
            return int(pid)

        def outp(key):
            return os.path.join(tmp, "claude-%d" % os.getuid(), "-tmp-proj",
                                sh_sid, "tasks", key + ".output")

        def ox(key, pid):
            return {"output": outp(key), "pgid": os.getpgid(pid)}

        def alive(pid):
            try:
                os.kill(pid, 0)
            except OSError:
                return False
            st = subprocess.run(["/bin/ps", "-o", "stat=", "-p", str(pid)],
                                capture_output=True, text=True).stdout
            return not st.startswith("Z")

        def started(pid):
            return calendar.timegm(time.strptime(proc_start(pid),
                                                 "%a %b %d %H:%M:%S %Y"))
        try:
            # bash's quoting of ' in the eval argument ('\'')
            p1 = shell("bsh1one", "'sleep 120 ; echo '\\''hi'\\'''")
            want1 = {"id": "bsh1one", "pid": p1, "started": started(p1),
                     "command": "sleep 120 ; echo 'hi'",
                     **ox("bsh1one", p1)}
            got = field(h, "shells")
            check("one shell: its id, pid, start, command, output and pgid (%s)" % got,
                  got == [want1])
            time.sleep(1.1)	# a later start second: the order is by start
            # zsh's ('"'"')
            p2 = shell("bsh2two", "'sleep 120; echo '\"'\"'x y'\"'\"''")
            want2 = {"id": "bsh2two", "pid": p2, "started": started(p2),
                     "command": "sleep 120; echo 'x y'",
                     **ox("bsh2two", p2)}
            got = field(h, "shells")
            check("two shells: newest first (%s)" % got, got == [want2, want1])
            shell("bsh3oth", "'sleep 120; true'",
                  sid="99999999-9999-9999-9999-999999999999")
            shell("bsh4else", "'sleep 120; true'",
                  out=os.path.join(tmp, "elsewhere.output"))
            check("another session's tasks file, or stdout elsewhere: not "
                  "listed", field(h, "shells") == [want2, want1])
            # a 2-byte é across the 200-byte cut; a tab as a space
            lead = "sleep 120;\techo " + "a" * 183
            time.sleep(1.1)
            p5 = shell("bsh5utf", "'" + lead + "ézz'")
            got = field(h, "shells")
            c5 = got[0].get("command") if isinstance(got, list) and got \
                and got[0].get("pid") == p5 else None
            check("command cut at 200 bytes between UTF-8 scalars, control "
                  "bytes as spaces (%r)" % c5,
                  c5 == lead.replace("\t", " ") and
                  len(c5.encode()) == 199)

            # --- who started each shell (#482), from the transcripts ------
            # Fixtures only in the shapes Claude Code writes (compact JSON,
            # one object a line): the main conversation's background Bash
            # call 3 MB into a 5 MB file (past any one window: the binary
            # search by "timestamp" finds it), a subagent's in its own file
            # with a meta, and a shell no transcript names.
            p6 = shell("bsh6main", "'sleep 120'")
            p7 = shell("bsh7sub", "'sleep 120'")
            p8 = shell("bsh8none", "'sleep 120'")
            t6 = started(p6)

            def iso(t):
                return time.strftime("%Y-%m-%dT%H:%M:%S.000Z", time.gmtime(t))

            def jl(o):
                return json.dumps(o, separators=(",", ":"),
                                  ensure_ascii=False) + "\n"

            def call(tu, t, desc, agent=None):
                side = {"agentId": agent, "isSidechain": True} if agent \
                    else {"isSidechain": False}
                inp = {"command": "sleep 120", "run_in_background": True}
                if desc is not None:
                    inp["description"] = desc
                return jl(dict(side, type="assistant", timestamp=iso(t - 1),
                               message={"role": "assistant", "content": [
                                   {"type": "tool_use", "id": tu,
                                    "name": "Bash", "input": inp}]}))

            def result(tu, sid_, t, agent=None):
                side = {"agentId": agent, "isSidechain": True} if agent \
                    else {"isSidechain": False}
                return jl(dict(side, type="user", timestamp=iso(t),
                               message={"role": "user", "content": [
                                   {"type": "tool_result", "tool_use_id": tu,
                                    "content": "running"}]},
                               toolUseResult={"backgroundTaskId": sid_,
                                              "interrupted": False,
                                              "isImage": False,
                                              "noOutputExpected": False,
                                              "stderr": "", "stdout": ""}))

            def filler(t, n):
                return jl({"type": "assistant", "timestamp": iso(t),
                           "message": {"content": [{"type": "text",
                                                    "text": "x" * 1000}]}}) * n

            stp = transcript(sh_sid)
            with open(stp, "w") as f:
                f.write(filler(t6 - 3600, 3000))
                f.write(call("toolu_m6", t6, "Run the main build"))
                f.write(result("toolu_m6", "bsh6main", t6))
                f.write(filler(t6 + 30, 2000))
            check("main transcript past one window (%d bytes)"
                  % os.path.getsize(stp), os.path.getsize(stp) > 4 << 20)
            sub = os.path.join(os.path.dirname(stp), sh_sid, "subagents")
            os.makedirs(sub)
            d7 = "d" * 199 + "é tail"	# the 2-byte é across the 200-byte cut
            with open(os.path.join(sub, "agent-aSUB1.meta.json"), "w") as f:
                json.dump({"agentType": "Explore",
                           "description": "Explore\tthe tests",
                           "finished": False, "isBuiltIn": True,
                           "toolUseId": "toolu_agent"}, f)
            with open(os.path.join(sub, "agent-aSUB1.jsonl"), "w") as f:
                f.write(call("toolu_s7", t6, d7, "aSUB1"))
                f.write(result("toolu_s7", "bsh7sub", t6, "aSUB1"))
                # bsh8none only in a malformed line and an unfinished last one
                f.write('{"type":"user","toolUseResult":{"backgroundTaskId":'
                        '"bsh8none"},oops}\n')
                f.write('{"type":"user","toolUseResult":{"backgroundTaskId":'
                        '"bsh8none","stdout":"')
            with open(os.path.join(sub, "agent-aOLD2.jsonl"), "w") as f:
                f.write(filler(t6 - 3600, 3))	# a finished agent's
            got = {s.get("id"): s for s in (field(h, "shells") or [])
                   if isinstance(s, dict)}
            check("main's background shell: agent null, its description, "
                  "background (%s)" % got.get("bsh6main"),
                  got.get("bsh6main") == {
                      "id": "bsh6main", "pid": p6, "started": t6,
                      "command": "sleep 120", **ox("bsh6main", p6),
                      "agent": None, "description": "Run the main build",
                      "background": True})
            check("a subagent's shell: its agentId and description, the "
                  "call's description cut at 200 bytes between UTF-8 "
                  "scalars (%s)" % got.get("bsh7sub"),
                  got.get("bsh7sub") == {
                      "id": "bsh7sub", "pid": p7, "started": started(p7),
                      "command": "sleep 120", **ox("bsh7sub", p7),
                      "agent": "aSUB1",
                      "agent_description": "Explore the tests",
                      "description": "d" * 199, "background": True})
            check("a shell in no complete line: no agent, description or "
                  "background (%s)" % got.get("bsh8none"),
                  got.get("bsh8none") == {
                      "id": "bsh8none", "pid": p8, "started": started(p8),
                      "command": "sleep 120", **ox("bsh8none", p8)})
            keys = []
            out = run("--ls-json").stdout
            for r in json.loads(out, object_pairs_hook=lambda kv: kv):
                for s in dict(r).get("shells", []):
                    if dict(s).get("id") == "bsh7sub":
                        keys = [k for k, _ in s]
            check("keys in order after command (%s)" % keys, keys == [
                "id", "pid", "started", "command", "output", "pgid", "agent",
                "agent_description", "description", "background"])

            # --- #758: an ended agent owning a live shell: "background" ---
            def bgown(aid, key, fin, stop=False):
                p = shell(key, "'sleep 120'")
                t = started(p)
                mp = os.path.join(sub, "agent-%s.meta.json" % aid)
                with open(mp, "w") as f:
                    json.dump({"agentType": "Explore", "description": aid,
                               "finished": True, "stoppedByUser": stop,
                               "isBuiltIn": True,
                               "toolUseId": "toolu_" + aid}, f)
                os.utime(mp, (fin, fin))
                with open(os.path.join(sub, "agent-%s.jsonl" % aid),
                          "w") as f:
                    f.write(call("toolu_" + key, t, "bg", aid))
                    f.write(result("toolu_" + key, key, t, aid))
                return p

            def subs():
                g = field(h, "subagents")
                return {s["id"]: s for s in g} if isinstance(g, list) else {}

            def stof(g, aid):
                s = g.get(aid)
                return s and (s.get("state"), s.get("ended"))
            tn = int(time.time())
            pb1 = bgown("aBGOLD", "bsh7bg1", tn - 1800)
            pb2 = bgown("aBGNEW", "bsh7bg2", tn - 60)
            bgown("aBGERR", "bsh7bg3", tn - 1800, stop=True)
            g = subs()
            check("#758: finished 30 min ago, owns a live shell: background, "
                  "ended kept (%s)" % g.get("aBGOLD"),
                  stof(g, "aBGOLD") == ("background", tn - 1800))
            check("#758: finished a minute ago, owns a live shell: "
                  "background (%s)" % g.get("aBGNEW"),
                  stof(g, "aBGNEW") == ("background", tn - 60))
            check("#758: failed (stoppedByUser), owns a live shell: "
                  "background (%s)" % g.get("aBGERR"),
                  stof(g, "aBGERR") == ("background", tn - 1800))
            check("#758: running with a live shell stays running (%s)"
                  % g.get("aSUB1"), stof(g, "aSUB1") == ("running", None))
            for p in (pb1, pb2):
                kids = subprocess.run(["/usr/bin/pgrep", "-P", str(p)],
                                      capture_output=True, text=True).stdout
                for q in [p] + [int(k) for k in kids.split()]:
                    try:
                        os.kill(q, signal.SIGKILL)
                    except OSError:
                        pass
            until(lambda: not {"bsh7bg1", "bsh7bg2"} &
                  {s.get("id") for s in field(h, "shells") or []})
            g = subs()
            check("#758: its shell gone, finished 30 min ago: dropped (%s)"
                  % sorted(g), "aBGOLD" not in g)
            check("#758: its shell gone, finished a minute ago: done (%s)"
                  % g.get("aBGNEW"),
                  stof(g, "aBGNEW") == ("done", tn - 60))
            check("#758: another's shell still live: still background (%s)"
                  % g.get("aBGERR"),
                  stof(g, "aBGERR") == ("background", tn - 1800))
            for aid in ("aBGOLD", "aBGNEW", "aBGERR"):
                for ext in (".meta.json", ".jsonl"):
                    os.unlink(os.path.join(sub, "agent-" + aid + ext))
            # --- #762: the owner's file last in readdir order after 17
            # 1.2 MB files of later subagents (a window each, ~1.06 MB, took
            # the 16 MB budget): skipped after their first line, or (one
            # line before the shell, then later ones) after a 64 KB step
            for shape, pre in (("later", 0), ("one line before", 1)):
                tn = int(time.time())
                src = os.path.join(tmp, "late.jsonl")
                with open(src, "w") as f:
                    f.write(filler(tn - 5, pre) + filler(tn + 100, 1200))
                agent_files = ["agent-aL62%02d.jsonl" % k for k in range(18)]
                for nm in agent_files:
                    shutil.copyfile(src, os.path.join(sub, nm))
                order = [n for n in os.listdir(sub) if n in agent_files]
                a62 = order[-1][6:-6]
                k62 = "bsh762x%d" % pre
                p62 = bgown(a62, k62, tn - 1800)	# same inode
                for nm in order[:-1]:	# written after the shell started
                    os.utime(os.path.join(sub, nm), (tn + 60, tn + 60))
                check("#762 fixture (%s): the owner's file last in readdir "
                      "order" % shape,
                      [n for n in os.listdir(sub) if n in agent_files] == order)
                got = {s.get("id"): s for s in field(h, "shells") or []}
                check("#762 (%s): owner's file after 17 1.2 MB files: agent "
                      "found (%s)" % (shape, got.get(k62)),
                      got.get(k62, {}).get("agent") == a62)
                g = subs()
                check("#762 (%s): and that ended agent is background (%s)"
                      % (shape, g.get(a62)),
                      stof(g, a62) == ("background", tn - 1800))
                for q in [p62] + [int(k) for k in subprocess.run(
                        ["/usr/bin/pgrep", "-P", str(p62)],
                        capture_output=True, text=True).stdout.split()]:
                    os.kill(q, signal.SIGKILL)
                until(lambda: k62 not in
                      {s.get("id") for s in field(h, "shells") or []})
                os.unlink(os.path.join(sub, "agent-%s.meta.json" % a62))
                for nm in agent_files:
                    os.unlink(os.path.join(sub, nm))

            # --- #487: C1 controls, edge rows, FIFOs, a bounded cost ------
            # C1 controls (U+0085, U+009B) as spaces, one per byte as X-ray
            p9 = shell("bsh9c1", "'echo \u0085x\u009by; sleep 120'")
            p10 = shell("bsh10side", "'sleep 120'")
            p11 = shell("bsh11old", "'sleep 120'")
            p12 = shell("bsh12part", "'sleep 120'")
            p13 = shell("bsh13fifo", "'sleep 120'")
            p14 = shell("bsh14meta", "'sleep 120'")
            t9, t10, t11, t12, t14 = (started(p) for p in
                                      (p9, p10, p11, p12, p14))
            with open(stp, "w") as f:	# the new results before the tail
                f.write(filler(t6 - 3600, 3000))
                f.write(call("toolu_m6", t6, "Run the main build"))
                f.write(result("toolu_m6", "bsh6main", t6))
                f.write(call("toolu_c9", t9, "c\u0085d\u009be"))
                f.write(result("toolu_c9", "bsh9c1", t9))
                # a sidechain line in the main file: no agent key (mside)
                f.write(call("toolu_s10", t10, "Side", "aSIDE"))
                f.write(result("toolu_s10", "bsh10side", t10, "aSIDE"))
                f.write(filler(t14 + 30, 2000))
            # its result in a file last written before it started (mmtime)
            old = os.path.join(sub, "agent-aOLD3.jsonl")
            with open(old, "w") as f:
                f.write(call("toolu_o11", t11, "Old", "aOLD3"))
                f.write(result("toolu_o11", "bsh11old", t11, "aOLD3"))
            os.utime(old, (t11 - 1, t11 - 1))
            # a complete JSON last line with no newline yet (mpartial)
            with open(os.path.join(sub, "agent-aPART.jsonl"), "w") as f:
                f.write(call("toolu_p12", t12, "Part", "aPART"))
                f.write(result("toolu_p12", "bsh12part", t12,
                               "aPART").rstrip("\n"))
            # FIFOs as a subagent file and as a meta (only the user can)
            with open(os.path.join(sub, "agent-aMF.jsonl"), "w") as f:
                f.write(call("toolu_f14", t14, "Meta fifo", "aMF"))
                f.write(result("toolu_f14", "bsh14meta", t14, "aMF"))
            fifos = [os.path.join(sub, "agent-aFIFO.jsonl"),
                     os.path.join(sub, "agent-aMF.meta.json")]
            for q in fifos:
                os.mkfifo(q)
            t0 = time.time()
            try:
                out = subprocess.run([DCH, "--ls-json"], capture_output=True,
                                     text=True, timeout=10).stdout
            except subprocess.TimeoutExpired:
                out = "[]"
            took = time.time() - t0
            for q in fifos:	# a hung base binary must not hang the rest
                os.unlink(q)
            got = {}
            for r in json.loads(out or "[]"):
                if r.get("name") == h:
                    got = {s["id"]: s for s in r.get("shells", [])}
            base = {s: {"id": s, "pid": p, "started": started(p),
                        "command": "sleep 120", **ox(s, p)} for s, p in
                    (("bsh10side", p10), ("bsh11old", p11),
                     ("bsh12part", p12), ("bsh13fifo", p13),
                     ("bsh14meta", p14))}
            check("FIFOs named agent-<id>.jsonl and .meta.json: --ls-json "
                  "returns at once (%.2f s)" % took, took < 5)
            check("C1 controls as spaces, one per byte, in command and "
                  "description (%s)" % got.get("bsh9c1"),
                  got.get("bsh9c1") == {
                      "id": "bsh9c1", "pid": p9, "started": t9,
                      "command": "echo   x  y; sleep 120",
                      **ox("bsh9c1", p9), "agent": None,
                      "description": "c  d  e", "background": True})
            check("a sidechain line in the main file: no agent key (%s)"
                  % got.get("bsh10side"),
                  got.get("bsh10side") == dict(base["bsh10side"],
                                               description="Side",
                                               background=True))
            check("a subagent file older than the shell: not searched (%s)"
                  % got.get("bsh11old"),
                  got.get("bsh11old") == base["bsh11old"])
            check("a complete last line with no newline yet: not taken (%s)"
                  % got.get("bsh12part"),
                  got.get("bsh12part") == base["bsh12part"])
            check("a FIFO subagent file: no keys (%s)" % got.get("bsh13fifo"),
                  got.get("bsh13fifo") == base["bsh13fifo"])
            check("a FIFO meta: agent and description, no agent_description "
                  "(%s)" % got.get("bsh14meta"),
                  got.get("bsh14meta") == dict(base["bsh14meta"],
                                               agent="aMF",
                                               description="Meta fifo",
                                               background=True))

            # the read budget by bytes (#491), no timing: a window reads
            # ~1.07 MB of a 1.2 MB filler, so 16 MB is gone after 16 of them.
            # Subagent files are read in readdir order: bbud's result file is
            # made the last one (20 fillers before it), bctl's the 5th.
            pb = shell("bbud", "'sleep 120'")
            pc = shell("bctl", "'sleep 120'")
            tb, tc = started(pb), started(pc)
            src = os.path.join(tmp, "bud.jsonl")
            with open(src, "w") as f:
                f.write(filler(max(tb, tc) + 5, 1200))
            agent_files = ["agent-aBUD%02d.jsonl" % k for k in range(22)]
            for nm in agent_files:
                shutil.copyfile(src, os.path.join(sub, nm))
            order = [n for n in os.listdir(sub) if n in agent_files]
            for nm, sid_, t_ in ((order[4], "bctl", tc),
                                 (order[-1], "bbud", tb)):
                with open(os.path.join(sub, nm), "r+") as f:	# same inode
                    f.truncate(0)
                    f.write(result("toolu_" + sid_, sid_, t_, nm[6:-6]))
            check("budget fixture: result files at readdir positions 4, 21",
                  [n for n in os.listdir(sub) if n in agent_files] == order)
            got = {s.get("id"): s for s in (field(h, "shells") or [])
                   if isinstance(s, dict)}
            check("5th subagent file: shell found (%s)" % got.get("bctl"),
                  got.get("bctl", {}).get("agent") == order[4][6:-6])
            check("result past 16 MB of subagent reads: id, pid, started, "
                  "command only (%s)" % got.get("bbud"),
                  got.get("bbud") == {"id": "bbud", "pid": pb, "started": tb,
                                      "command": "sleep 120",
                                      **ox("bbud", pb)})
            for nm in agent_files:
                os.unlink(os.path.join(sub, nm))

            # cost bounded per call (#487): 32 shells no transcript names x
            # 250 subagent files of 1.2 MB, every line since they started
            # (hard links: one file on disk). 1.102.0 read ~1 MB a pair.
            big = [shell("bsz%02d" % k, "'sleep 120'") for k in range(32)]
            src = os.path.join(tmp, "big.jsonl")
            with open(src, "w") as f:
                f.write(filler(started(big[-1]), 1200))
            for k in range(250):
                os.link(src, os.path.join(sub, "agent-aBIG%03d.jsonl" % k))
            run("--ls-json")	# warm the page cache
            t0 = time.time()
            out = run("--ls-json").stdout
            took = time.time() - t0
            got = {}
            for r in json.loads(out or "[]"):
                if r.get("name") == h:
                    got = {s["id"]: s for s in r.get("shells", [])}
            # ASan (the nightly) runs slower; 1.102.0 took 8 s unsanitized
            lim = 6 if "ASAN_OPTIONS" in os.environ else 2
            check("32 unnamed shells x 250 subagent files: --ls-json in "
                  "%.2f s (< %d s), main's shell still found" % (took, lim),
                  took < lim and got.get("bsh6main", {}).get("agent",
                                                           MISSING) is None
                  and len(got) >= 38)
            # --- --stop-shell (#711): the shell's tree, nothing else -----
            p20 = shell("bsh20stop", "'sleep 120; true'")
            k20 = [int(k) for k in subprocess.run(
                ["/usr/bin/pgrep", "-P", str(p20)], capture_output=True,
                text=True).stdout.split()]
            r = run("--stop-shell", h, "bsh20stop")
            check("--stop-shell: exit 0, '<s>: stopped <id>' (%r)" % r.stdout,
                  r.returncode == 0 and r.stdout == h + ": stopped bsh20stop\n")
            check("--stop-shell: the shell and its sleep are gone, the Claude "
                  "and a sibling shell live",
                  k20 and until(lambda: not any(alive(q) for q in [p20] + k20),
                               5) and alive(hp) and alive(p1) and
                  "bsh20stop" not in {x.get("id") for x in
                                     field(h, "shells") or []})
            r = run("--stop-shell", h, "nosuch", "--json")
            try:
                j = json.loads(r.stdout)
            except ValueError:
                j = None
            check("--stop-shell --json unknown id: one line, no_shell, exit 1 "
                  "(%r)" % r.stdout, r.returncode == 1 and j == {
                      "name": h, "id": "nosuch", "result": "failed",
                      "reason": "no_shell"} and r.stdout.count("\n") == 1)
            r = run("--stop-shell", h, "nosuch")
            check("--stop-shell unknown id: '<s>: failed — no_shell'",
                  r.returncode == 1 and r.stdout == h +
                  ": failed — no_shell\n")
            check("--stop-shell: no Claude, no session",
                  json.loads(run("--stop-shell", b, "x", "--json").stdout
                             or "{}").get("reason") == "not_claude" and
                  json.loads(run("--stop-shell", "tt-nope", "x", "--json")
                             .stdout or "{}").get("reason") == "no_session")
            check("--stop-shell usage: exit 2 (missing id, extra arg, flag)",
                  run("--stop-shell", h).returncode == 2 and
                  run("--stop-shell", h, "a", "b").returncode == 2 and
                  run("--stop-shell", h, "a", "-x").returncode == 2)
            check("--stop-shell usage: -x a and 4 positionals are exit 2 (#718)",
                  run("--stop-shell", h, "-x", "a").returncode == 2 and
                  run("--stop-shell", h, "a", "b", "c", "d").returncode == 2)
            # run inside the shell it stops: not signalled itself, prints (#718)
            ff = os.path.join(tmp, "self.json")
            ps = shell("bsh21self", shlex.quote(
                "trap '' TERM; (trap '' TERM; sleep 120.0718) & sleep 1; "
                "%s --stop-shell %s bsh21self --json > %s; sleep 120.0718"
                % (shlex.quote(DCH), h, shlex.quote(ff))))
            kk = [int(k) for k in subprocess.run(
                ["/usr/bin/pgrep", "-P", str(ps)], capture_output=True,
                text=True).stdout.split()]
            until(lambda: os.path.exists(ff) and os.path.getsize(ff), 10)
            try:
                j = json.load(open(ff))
            except (OSError, ValueError):
                j = None
            check("--stop-shell run inside the shell it stops still prints "
                  "its result (%r)" % j, j == {
                      "name": h, "id": "bsh21self", "result": "ok",
                      "reason": ""})
            check("  ... and that shell is gone", until(
                lambda: not any(alive(q) for q in [ps] + kk), 5))
            # a shell with its own fd 1 moved for the while (bash's `{ …; } >
            # f`, dash's `cmd > f`): only its earlier child shows the
            # .output, yet the shell is listed and stopped (#718)
            pm = shell("bsh21moved", shlex.quote(
                "sleep 120.0718 & { sleep 120.0718; } > /dev/null"))
            km = [int(k) for k in subprocess.run(
                ["/usr/bin/pgrep", "-P", str(pm)], capture_output=True,
                text=True).stdout.split()]
            check("a shell running '{ ...; } > f' is listed as itself, not "
                  "its child (#718)", until(lambda: [
                      x.get("pid") for x in field(h, "shells") or []
                      if x.get("id") == "bsh21moved"] == [pm], 5))
            r = run("--stop-shell", h, "bsh21moved", "--json")
            check("  ... and --stop-shell ends it and its children (%r)"
                  % r.stdout, json.loads(r.stdout or "{}").get("result") ==
                  "ok" and until(lambda: not any(alive(q)
                                                 for q in [pm] + km), 5))
            # a TERM-ignoring shell that keeps starting sleeps: none left (#718)
            pl = shell("bsh22loop", shlex.quote(
                "trap '' TERM; while :; do sleep 100.0718 & sleep 0.2; done"),
                       new=True)
            pg = os.getpgid(pl)
            r = run("--stop-shell", h, "bsh22loop", "--json")
            left = subprocess.run(["/usr/bin/pgrep", "-g", str(pg)],
                                  capture_output=True, text=True).stdout.split()
            left = [q for q in left if alive(int(q))]
            for q in left:
                os.kill(int(q), 9)
            check("--stop-shell: nothing the shell started meanwhile "
                  "survives, ok (%r, left %r)" % (r.stdout, left),
                  '"result":"ok"' in r.stdout and not left)
            # --- Monitor tasks (#725): direct children in the same wrapper,
            # stdout not on a tasks file, named by a Monitor tool_use whose
            # command is the eval'd one and whose result names the task id
            mlog = os.path.join(tmp, "mon.log")

            def mcall(tu, t, cmd, desc, ms=0):
                return jl({"type": "assistant", "isSidechain": False,
                           "timestamp": iso(t).replace(".000Z",
                                                       ".%03dZ" % ms),
                           "message": {"role": "assistant", "content": [
                               {"type": "tool_use", "id": tu,
                                "name": "Monitor", "input": {
                                    "command": cmd, "description": desc,
                                    "timeout_ms": 300000}}]}})

            def mres(tu, t, task, arr=False):
                txt = ("Monitor started (task %s, timeout 300000ms). You will "
                       "be notified on each event." % task)
                return jl({"type": "user", "isSidechain": False,
                           "timestamp": iso(t), "message": {
                               "role": "user", "content": [
                                   {"type": "tool_result", "tool_use_id": tu,
                                    "content": [{"type": "text", "text": txt}]
                                    if arr else txt}]},
                           "toolUseResult": {"taskId": task,
                                             "timeoutMs": 300000,
                                             "persistent": False}})

            def mons(pids):
                return {x.get("pid"): x for x in field(h, "shells") or []
                        if x.get("pid") in pids}

            c1 = "sleep 120.0725; echo 'm1'"
            pm1 = shell("mon1", shlex.quote(c1), out=mlog)
            tm1 = started(pm1)
            open(outp("bmon1"), "w").close()	# Claude Code writes it
            time.sleep(1.1)
            pb30 = shell("bsh30bg", "'sleep 120'")
            tb30 = started(pb30)
            cf = "sleep 120.0725; echo fg"
            pfg = shell("fgx", shlex.quote(cf), out=mlog)
            tfg = started(pfg)
            ctw = "sleep 120.0725; echo twin"
            pta = shell("twinA", shlex.quote(ctw), out=mlog)
            time.sleep(1.1)
            ptb = shell("twinB", shlex.quote(ctw), out=mlog)
            tta, ttb = started(pta), started(ptb)
            cam = "sleep 120.0725; echo amb"
            pam = shell("amb", shlex.quote(cam), out=mlog)
            tam = started(pam)
            with open(stp, "w") as f:
                f.write(filler(tm1 - 3600, 200))
                f.write(mcall("toolu_mon1", tm1, c1, "Watch\tm1"))
                f.write(mres("toolu_mon1", tm1, "bmon1"))
                f.write(call("toolu_b30", tb30, "Bg build"))
                f.write(result("toolu_b30", "bsh30bg", tb30))
                f.write(mcall("toolu_ta", tta, ctw, "Twin A"))
                f.write(mres("toolu_ta", tta, "btwinA"))
                f.write(mcall("toolu_tb", ttb, ctw, "Twin B"))
                f.write(mres("toolu_tb", ttb, "btwinB", arr=True))
                # two calls of one command, one child alive: no id guessed
                f.write(mcall("toolu_am1", tam, cam, "Amb 1", 100))
                f.write(mcall("toolu_am2", tam, cam, "Amb 2", 200))
                f.write(mres("toolu_am1", tam, "bamb1"))
                f.write(mres("toolu_am2", tam, "bamb2"))
                # the fg child's command, called after it started: not it
                f.write(mcall("toolu_fg", tfg + 2, cf, "Later"))
                f.write(mres("toolu_fg", tfg + 2, "bfg"))
                f.write(filler(tam + 30, 20))
            allsh = field(h, "shells") or []
            got = mons([pm1, pb30, pfg, pta, ptb, pam])
            check("a monitor: id, command, output, pgid, description, "
                  "monitor:true (%s)" % got.get(pm1), got.get(pm1) == {
                      "id": "bmon1", "pid": pm1, "started": tm1,
                      "command": c1, **ox("bmon1", pm1),
                      "description": "Watch m1", "monitor": True})
            keys = []
            for r in json.loads(run("--ls-json").stdout,
                                object_pairs_hook=lambda kv: kv):
                for x in dict(r).get("shells", []):
                    if dict(x).get("pid") == pm1:
                        keys = [k for k, _ in x]
            check("monitor keys in order (%s)" % keys, keys == [
                "id", "pid", "started", "command", "output", "pgid",
                "description", "monitor"])
            order = [(x.get("started"), x.get("pid")) for x in allsh]
            check("a monitor next to a newer background Bash shell: both "
                  "listed, newest first (%s)" % got.get(pb30),
                  pm1 in got and got.get(pb30, {}).get("background") is True
                  and "monitor" not in got.get(pb30, {}) and
                  order == sorted(order, reverse=True) and
                  order.index((tb30, pb30)) < order.index((tm1, pm1)))
            check("a direct child matching no Monitor call (one of its "
                  "command made after it started): not listed",
                  pfg not in got)
            check("two monitors of one command: paired by start order (%s, "
                  "%s)" % (got.get(pta), got.get(ptb)),
                  got.get(pta, {}).get("id") == "btwinA" and
                  got.get(ptb, {}).get("id") == "btwinB" and
                  got.get(pta, {}).get("description") == "Twin A" and
                  got.get(ptb, {}).get("description") == "Twin B" and
                  "output" not in got.get(pta, {}))
            check("ambiguous pairing: id null, monitor:true, no description "
                  "(%s)" % got.get(pam), got.get(pam) == {
                      "id": None, "pid": pam, "started": tam, "command": cam,
                      "pgid": os.getpgid(pam), "monitor": True})
            check("Bash shells carry no monitor key",
                  all("monitor" not in x for x in allsh
                      if x.get("pid") not in (pm1, pta, ptb, pam)))
            km1 = [int(k) for k in subprocess.run(
                ["/usr/bin/pgrep", "-P", str(pm1)], capture_output=True,
                text=True).stdout.split()]
            r = run("--stop-shell", h, "bmon1", "--json")
            check("--stop-shell a monitor by its id: ok, it and its child "
                  "gone, a sibling monitor live (%r)" % r.stdout,
                  json.loads(r.stdout or "{}").get("result") == "ok" and
                  until(lambda: not any(alive(q) for q in [pm1] + km1), 5)
                  and alive(pta) and alive(hp))
            # --- #730: Monitor calls of other commands take no slot. 70 of
            # them in one second before the call of a monitor, then a monitor
            # A, 70 more 2.7 KB apart, and a monitor B two seconds on
            z7c = "sleep 120.0730; echo c"
            x7c = shell("mon730c", shlex.quote(z7c), out=mlog)
            y7c = started(x7c)
            with open(stp, "w") as f:
                f.write(filler(y7c - 3600, 20))
                for i in range(70):
                    f.write(mcall("toolu_o%d" % i, y7c, "sleep %d.0730" % i,
                                  "Other", i))
                f.write(mcall("toolu_c", y7c, z7c, "Watch c", 900))
                f.write(mres("toolu_c", y7c, "b730c"))
            got = mons([x7c])
            check("a monitor after 70 other Monitor calls in its second: "
                  "listed with its id (%s)" % got.get(x7c),
                  got.get(x7c, {}).get("id") == "b730c")
            x7a, x7b = "sleep 120.07301; echo a", "sleep 120.07302; echo b"
            p7a = shell("mon730a", shlex.quote(x7a), out=mlog)
            t7a = started(p7a)
            time.sleep(2.1)
            p7b = shell("mon730b", shlex.quote(x7b), out=mlog)
            t7b = started(p7b)
            with open(stp, "w") as f:
                f.write(filler(t7a - 3600, 20))
                f.write(mcall("toolu_a", t7a, x7a, "Watch a"))
                f.write(mres("toolu_a", t7a, "b730a"))
                for i in range(70):
                    f.write(mcall("toolu_p%d" % i, t7a + 1,
                                  "sleep %d.07301" % i, "x" * 2700, i))
                f.write(mcall("toolu_b", t7b, x7b, "Watch b"))
                f.write(mres("toolu_b", t7b, "b730b"))
            got = mons([p7a, p7b])
            check("a monitor after 70 other Monitor calls in an earlier "
                  "window: both listed (%s)" % got,
                  got.get(p7a, {}).get("id") == "b730a" and
                  got.get(p7b, {}).get("id") == "b730b")
            # --- #737: A's call, 1.2 MB on its result (in B's window only),
            # then B: the windows run in ascending start, A's first
            with open(stp, "w") as f:
                f.write(filler(t7a - 3600, 20))
                f.write(mcall("toolu_a", t7a - 10, x7a, "Watch a"))
                f.write(filler(t7a - 10, 1150))
                f.write(mres("toolu_a", t7a - 7, "b737a"))
                f.write(mcall("toolu_b", t7b, x7b, "Watch b"))
                f.write(mres("toolu_b", t7b, "b737b"))
            got = mons([p7a, p7b])
            check("a result 1.2 MB after its call, read in a later window: "
                  "both listed (%s)" % got,
                  got.get(p7a, {}).get("id") == "b737a" and
                  got.get(p7b, {}).get("id") == "b737b")
            # more than 1 MB between the window start and the call: read on
            # in steps, a line longer than the buffer skipped
            big = jl({"type": "user", "isSidechain": False,
                      "timestamp": iso(t7b - 2), "message": {
                          "role": "user", "content": [{
                              "type": "image", "source": {
                                  "type": "base64", "media_type": "image/png",
                                  "data": "A" * 1300000}}]}})
            for what, pre in (("1.2 MB of lines", filler(t7b - 2, 1150)),
                              ("one 1.3 MB image line", big)):
                with open(stp, "w") as f:
                    f.write(filler(t7b - 3600, 20) + pre)
                    f.write(mcall("toolu_b", t7b, x7b, "Watch b"))
                    f.write(mres("toolu_b", t7b, "b737b"))
                got = mons([p7b])
                check("%s in the 2 s before a monitor's call: listed (%s)" %
                      (what, got.get(p7b)),
                      got.get(p7b, {}).get("id") == "b737b")
            # 64 calls of the live command fill the cap (63 old, one whose
            # child is gone), then the live one's: null, never the dead id
            with open(stp, "w") as f:
                f.write(filler(t7b - 3600, 20))
                for i in range(63):
                    f.write(mcall("toolu_o%d" % i, t7b - 60, x7b, "Old", i))
                    f.write(mres("toolu_o%d" % i, t7b - 60, "bo%d" % i))
                f.write(mcall("toolu_old", t7b - 5, x7b, "Bold"))
                f.write(mres("toolu_old", t7b - 5, "bold"))
                f.write(mcall("toolu_b", t7b, x7b, "Live"))
                f.write(mres("toolu_b", t7b, "blive"))
            got = mons([p7b])
            check("a full cap of one command's calls: its monitor listed "
                  "with id null (%s)" % got.get(p7b),
                  p7b in got and got[p7b].get("id") is None)
            # --- #759: a subagent's Monitor: its agent, and "background" --
            for nm in os.listdir(sub):	# #487's 250 busy files: not here
                if nm.startswith("agent-aBIG"):
                    os.unlink(os.path.join(sub, nm))
            def side(line, aid):
                return line.replace('"isSidechain":false',
                                    '"isSidechain":true,"agentId":"%s"' % aid)

            def magent(aid, fin, lines):
                mp = os.path.join(sub, "agent-%s.meta.json" % aid)
                with open(mp, "w") as f:
                    json.dump({"agentType": "worker", "description":
                               "PR watch " + aid, "finished": True,
                               "isBuiltIn": False,
                               "toolUseId": "toolu_" + aid}, f)
                os.utime(mp, (fin, fin))
                with open(os.path.join(sub, "agent-%s.jsonl" % aid),
                          "w") as f:
                    f.write("".join(side(x, aid) for x in lines))
            c9s = "sleep 120.0759; echo sub"
            c9m = "sleep 120.0759; echo main"
            c9d = "sleep 120.0759; echo dup"
            p9s = shell("mon759s", shlex.quote(c9s), out=mlog)
            p9m = shell("mon759m", shlex.quote(c9m), out=mlog)
            p9d1 = shell("mon759d1", shlex.quote(c9d), out=mlog)
            time.sleep(1.1)
            p9d2 = shell("mon759d2", shlex.quote(c9d), out=mlog)
            t9s, t9m, t9d1, t9d2 = (started(p) for p in
                                    (p9s, p9m, p9d1, p9d2))
            tn = int(time.time())
            with open(stp, "w") as f:
                f.write(filler(t9s - 3600, 20))
                f.write(mcall("toolu_9m", t9m, c9m, "Main watch"))
                f.write(mres("toolu_9m", t9m, "b759m"))
                f.write(mcall("toolu_9d1", t9d1, c9d, "Dup main"))
                f.write(mres("toolu_9d1", t9d1, "b759d1"))
            magent("aMON1", tn - 900, [
                mcall("toolu_9s", t9s, c9s, "Watch\tPR"),
                mres("toolu_9s", t9s, "b759s", arr=True)])
            magent("aMON2", tn - 900, [
                mcall("toolu_9d2", t9d2, c9d, "Dup sub"),
                mres("toolu_9d2", t9d2, "b759d2")])
            got = mons([p9s, p9m, p9d1, p9d2])
            check("#759: a subagent's monitor: its id, agent, "
                  "agent_description, description (%s)" % got.get(p9s),
                  got.get(p9s) == {
                      "id": "b759s", "pid": p9s, "started": t9s,
                      "command": c9s, "pgid": os.getpgid(p9s),
                      "agent": "aMON1", "agent_description": "PR watch aMON1",
                      "description": "Watch PR", "monitor": True})
            keys = []
            for r in json.loads(run("--ls-json").stdout,
                                object_pairs_hook=lambda kv: kv):
                for x in dict(r).get("shells", []):
                    if dict(x).get("pid") == p9s:
                        keys = [k for k, _ in x]
            check("#759: keys in order (%s)" % keys, keys == [
                "id", "pid", "started", "command", "pgid", "agent",
                "agent_description", "description", "monitor"])
            check("#759: a main monitor: unchanged, no agent (%s)"
                  % got.get(p9m), got.get(p9m) == {
                      "id": "b759m", "pid": p9m, "started": t9m,
                      "command": c9m, "pgid": os.getpgid(p9m),
                      "description": "Main watch", "monitor": True})
            d1, d2 = got.get(p9d1, {}), got.get(p9d2, {})
            check("#759: one command by main and a subagent: each id null "
                  "or its own, never the other's agent (%s, %s)" % (d1, d2),
                  p9d1 in got and p9d2 in got and
                  (d1.get("id"), d1.get("agent")) in ((None, None),
                                                      ("b759d1", None)) and
                  (d2.get("id"), d2.get("agent")) in ((None, None),
                                                      ("b759d2", "aMON2")))
            g = subs()
            check("#759: ended 15 min ago, its Monitor live: background "
                  "(%s)" % g.get("aMON1"),
                  stof(g, "aMON1") == ("background", tn - 900))
            for q in [p9s] + [int(k) for k in subprocess.run(
                    ["/usr/bin/pgrep", "-P", str(p9s)], capture_output=True,
                    text=True).stdout.split()]:
                os.kill(q, signal.SIGKILL)
            until(lambda: p9s not in mons([p9s]))
            g = subs()
            check("#759: its Monitor gone: dropped (%s)" % sorted(g),
                  "aMON1" not in g)
            # --- #762: QA's P3: the monitor's file last in readdir order
            # after 12 1.2 MB files of later subagents (a window each took
            # the 8 MB half budget): skipped after their first line, or (one
            # line before the child, then later ones) at the first later line
            for shape, pre in (("later", 0), ("one line before", 1)):
                c62 = "sleep 120.0762; echo %d" % pre
                p62 = shell("mon762x%d" % pre, shlex.quote(c62), out=mlog)
                t62 = started(p62)
                src = os.path.join(tmp, "late.jsonl")
                with open(src, "w") as f:
                    f.write(filler(t62 - 5, pre) + filler(t62 + 100, 1200))
                agent_files = ["agent-aM62%02d.jsonl" % k for k in range(13)]
                for nm in agent_files:
                    shutil.copyfile(src, os.path.join(sub, nm))
                order = [n for n in os.listdir(sub) if n in agent_files]
                a62 = order[-1][6:-6]
                tn = int(time.time())
                magent(a62, tn - 900, [	# "w": the same inode
                    mcall("toolu_762", t62, c62, "PR watch"),
                    mres("toolu_762", t62, "b762")])
                check("#762 fixture (%s): the monitor's file last in readdir "
                      "order" % shape,
                      [n for n in os.listdir(sub) if n in agent_files] == order)
                got = mons([p62]).get(p62, {})
                check("#762 (%s): monitor's file after 12 1.2 MB files: id "
                      "and agent (%s)" % (shape, got),
                      (got.get("id"), got.get("agent")) == ("b762", a62))
                g = subs()
                check("#762 (%s): and that ended agent is background (%s)"
                      % (shape, g.get(a62)),
                      stof(g, a62) == ("background", tn - 900))
                for q in [p62] + [int(k) for k in subprocess.run(
                        ["/usr/bin/pgrep", "-P", str(p62)],
                        capture_output=True, text=True).stdout.split()]:
                    os.kill(q, signal.SIGKILL)
                until(lambda: p62 not in mons([p62]))
                os.unlink(os.path.join(sub, "agent-%s.meta.json" % a62))
                for nm in agent_files:
                    os.unlink(os.path.join(sub, nm))
            os.unlink(os.path.join(sessdir, "%d.json" % hp))
            check("its record gone: no shells key", field(h, "shells") ==
                  MISSING)
        finally:
            run("-k", h)
            for p in shpids:	# each shell and its sleep
                kids = subprocess.run(["/usr/bin/pgrep", "-P", str(p)],
                                      capture_output=True, text=True).stdout
                for q in [p] + [int(k) for k in kids.split()]:
                    try:
                        os.kill(q, signal.SIGKILL)
                    except OSError:
                        pass

        # --- #988: a Claude that switched its conversation (/resume) ------
        # Started as A, now B by its record and transcript: its tasks files
        # stay in A's folder, here of another project than B's transcript.
        # N: a nested Claude's folder, O: that of a Claude around it
        w = "tt-sw"
        sA, sB, sN, sO = ("98898898-8988-4988-8988-98898898898%d" % k
                          for k in range(4))
        wctl = os.path.join(tmp, "swctl")
        os.mkdir(wctl)
        wp = spawn(w, sys.executable, "-c", loop, wctl)
        record(wp, sB)
        wtp = transcript(sB)
        wsub = os.path.join(os.path.dirname(wtp), sB, "subagents")
        os.makedirs(wsub)
        wpids = []

        def tout(sid, key):
            d = os.path.join(tmp, "claude-%d" % os.getuid(), "-tmp-start",
                             sid, "tasks")
            os.makedirs(d, exist_ok=True)
            return os.path.join(d, key + ".output")

        def sw(key, cmd, out, err=None, box=wctl):
            p = os.path.join(box, key)
            with open(p + ".tmp", "w") as f:
                json.dump({"out": out, "err": err, "argv": [
                    "/bin/sh", "-c", "true && eval " + shlex.quote(cmd) +
                    " < /dev/null && pwd -P >| /dev/null"]}, f)
            os.rename(p + ".tmp", p + ".json")
            pid = int(until(lambda: os.path.exists(p + ".pid") and
                            open(p + ".pid").read()))
            wpids.append(pid)
            until(lambda: subprocess.run(["/usr/bin/pgrep", "-P", str(pid)],
                                         capture_output=True).stdout)
            return pid

        def wsh(s=w):
            return {x.get("id"): x for x in field(s, "shells") or []}

        def wago(aid, lines):
            mp = os.path.join(wsub, "agent-%s.meta.json" % aid)
            with open(mp, "w") as f:
                json.dump({"agentType": "Explore", "description": aid,
                           "finished": True, "toolUseId": "toolu_" + aid}, f)
            os.utime(mp, (now9 - 1800, now9 - 1800))
            with open(os.path.join(wsub, "agent-%s.jsonl" % aid), "w") as f:
                f.write("".join(lines))
        now9 = int(time.time())
        try:
            # a Bash shell with a nested Claude in it, which starts a shell
            # of its own
            nest = os.path.join(tmp, "nest.py")
            with open(nest, "w") as f:
                f.write("import subprocess as sp,time\n"
                        "sp.Popen(['/bin/sh','-c','sleep 120; true'],"
                        "stdin=sp.DEVNULL,stdout=open(%r,'ab'))\n"
                        "time.sleep(120)\n" % tout(sN, "bnest"))
            cmA, csA = "sleep 120.0988; echo m", "sleep 120.0988; echo s"
            pn = sw("bswmain", "%s %s" % (sys.executable, nest),
                    tout(sA, "bswmain"))
            ps9 = sw("bswsub", "sleep 120", tout(sA, "bswsub"))
            pmm = sw("mm", cmA, mlog)
            pms = sw("ms", csA, mlog)
            for k in ("bmonm", "bmons"):
                open(tout(sA, k), "w").close()
            # no tasks folders of a conversation: an id that is none, and a
            # folder of another user's name; a child on each, too
            odd = tout("x" * 36, "bmonm")
            for k in ("bmonm", "bmons"):	# whichever is looked for first
                open(tout("x" * 36, k), "w").close()
            sw("odd", "sleep 120", odd)
            far = tout(sO, "bfar").replace("claude-%d" % os.getuid(),
                                           "claude-x")
            os.makedirs(os.path.dirname(far))
            sw("far", "sleep 120", far)
            tn9, ts9, tmm, tms = (started(p) for p in (pn, ps9, pmm, pms))
            with open(wtp, "w") as f:
                f.write(call("toolu_w1", tn9, "Nested"))
                f.write(result("toolu_w1", "bswmain", tn9))
                f.write(mcall("toolu_w2", tmm, cmA, "Watch m"))
                f.write(mres("toolu_w2", tmm, "bmonm"))
            wago("aSWSH", [call("toolu_w3", ts9, "sub", "aSWSH"),
                           result("toolu_w3", "bswsub", ts9, "aSWSH")])
            wago("aSWMON", [side(mcall("toolu_w4", tms, csA, "Watch s"),
                                 "aSWMON"),
                            side(mres("toolu_w4", tms, "bmons"), "aSWMON")])
            until(lambda: os.path.exists(tout(sN, "bnest")))
            four = ["bmonm", "bmons", "bswmain", "bswsub"]

            def outs(g):
                return {k: x.get("output") for k, x in g.items()}
            g = wsh()
            check("#988: a switched Claude: its shells and monitors in the "
                  "folder of its start, the nested Claude's shell not (%s)"
                  % outs(g), outs(g) == {k: tout(sA, k) for k in four})
            check("#988: their owners and pids (%s)" % g, [
                (g.get(k, {}).get("pid"), g.get(k, {}).get("agent", MISSING))
                for k in four] == [(pmm, MISSING), (pms, "aSWMON"),
                                   (pn, None), (ps9, "aSWSH")] and
                g["bswmain"].get("background") is True)
            st = {x["id"]: x.get("state") for x in field(w, "subagents")}
            check("#988: its ended subagents with a live shell or monitor: "
                  "background, both in agents (%s, %s)"
                  % (st, field(w, "agents")),
                  st == {"aSWSH": "background", "aSWMON": "background"} and
                  field(w, "agents") == 2)
            record(wp, sA)	# and back
            g = wsh()
            check("#988: switched back to its first: its shells, the nested "
                  "one not (%s)" % sorted(g), {"bswmain", "bswsub"} <= set(g)
                  and "bnest" not in g)
            record(wp, sB)
            # a shell whose fd 1 is moved to a nested Claude's file for the
            # while, fd 2 still its own
            pmv = sw("bswmv", "sleep 120", tout(sN, "bother"),
                     err=tout(sA, "bswmv"))
            g = wsh()
            check("#988: a child with fd 1 on a nested Claude's file and fd "
                  "2 on its own: no other folder taken (%s)" % sorted(g),
                  sorted(g) == four)
            r = run("--stop-shell", w, "bnest", "--json")
            check("#988: --stop-shell of the nested one: no_shell (%r)"
                  % r.stdout, json.loads(r.stdout or "{}").get("reason") ==
                  "no_shell")
            for k, p in (("bswsub", ps9), ("bswmain", pn)):
                r = run("--stop-shell", w, k, "--json")
                check("#988: --stop-shell %s: ok, gone (%r)" % (k, r.stdout),
                      json.loads(r.stdout or "{}").get("result") == "ok" and
                      until(lambda: not alive(p), 5) and alive(wp))
            os.kill(pmv, signal.SIGKILL)
            until(lambda: not alive(pmv))
            # monitors alone: no child shows the folder
            g = wsh()
            check("#988: only monitors left: their output still (%s)"
                  % outs(g), outs(g) == {k: tout(sA, k) for k in four[:2]})
            open(tout(sO, "bmonm"), "w").close()
            open(tout(sO, "bmons"), "w").close()
            g = wsh()
            check("#988: a file of that id in two folders: no output (%s)"
                  % outs(g), outs(g) == {"bmonm": None, "bmons": None})
            sw("btwo1", "sleep 120", tout(sA, "btwo1"))
            g = wsh()
            check("#988: then a shell in one of them: that one's (%s)"
                  % outs(g), outs(g) == {k: tout(sA, k) for k in
                                         four[:2] + ["btwo1"]})
            # two children on two folders: neither is told to be its own
            sw("btwo2", "sleep 120", tout(sO, "btwo2"))
            g = wsh()
            check("#988: two children, two folders: neither (%s)" % outs(g),
                  outs(g) == {"bmonm": None, "bmons": None})
            # a Claude in a shell of Claude O: its own fd 1 is O's file, and
            # a child that inherits it is no shell
            v = "tt-swo"
            vctl = os.path.join(tmp, "swoctl")
            os.mkdir(vctl)
            vp = spawn(v, "/bin/sh", "-c", 'exec "$0" -c "$1" "$2" >>"$3"',
                       sys.executable, loop, vctl, tout(sO, "bout"))
            record(vp, sB)
            sw("inh", "sleep 120", None, box=vctl)
            check("#988: a child on the Claude's own stdout, an outer "
                  "Claude's file: not listed", wsh(v) == {})
            sw("bswin", "sleep 120", tout(sA, "bswin"), box=vctl)
            check("#988: and its real shell is (%s)" % sorted(wsh(v)),
                  outs(wsh(v)) == {"bswin": tout(sA, "bswin")})
        finally:
            for q in wpids:
                for k in subprocess.run(
                        ["/usr/bin/pgrep", "-P", str(q)], capture_output=True,
                        text=True).stdout.split() + [q]:
                    try:
                        os.kill(int(k), signal.SIGKILL)
                    except OSError:
                        pass
            run("-k", w)
            run("-k", "tt-swo")

        # --- "subagents" (#712): from <sid>/subagents/ and the main ------
        # transcript; "row" off a fake agent panel in Claude Code's format,
        # "<glyph> <agentType>  <activity>", reprinted per case from a file
        # (taken by mv first: an rm after the cat could take the next one)
        sa = "tt-sa"
        sapf = os.path.join(tmp, "sa-panel")
        # <sapf>.sh names a .output: a background shell on it (#758)
        sap = spawn(sa, "--size", "300x40", "/bin/sh", "-c",
                    "while :; do if mv -f %s %s.now 2>/dev/null; then "
                    "printf '\\033[2J\\033[H'; cat %s.now; fi; if [ -f %s.sh ]; then "
                    "o=$(cat %s.sh); rm -f %s.sh; sleep 120 > \"$o\" & fi; "
                    "sleep 0.2; done" % ((sapf,) * 6))
        sa_sid = "71271271-2712-7127-1271-271271271271"
        now = int(time.time())

        def iso2(t):
            return time.strftime("%Y-%m-%dT%H:%M:%S.000Z", time.gmtime(t))

        def jl2(o):
            return json.dumps(o, separators=(",", ":")) + "\n"

        def tblock(tu, err=False):
            # Claude Code's key orders: ok results put tool_use_id first,
            # error ones last (after is_error)
            if err:
                return {"type": "tool_result", "content": "[Request "
                        "interrupted by user for tool use]",
                        "is_error": True, "tool_use_id": tu}
            return {"tool_use_id": tu, "type": "tool_result",
                    "content": [{"type": "text", "text": "ok"}]}

        def tres(tu, t, err=False, bg=False, more=()):
            return jl2({"type": "user", "timestamp": iso2(t),
                        "message": {"role": "user", "content":
                                    [tblock(tu, err)] + list(more)},
                        "toolUseResult": {"status": "async_launched",
                                          "isAsync": True} if bg
                        else {"status": "completed"}})

        def note(aid, tu, t, status):
            return jl2({"type": "queue-operation", "operation": "enqueue",
                        "timestamp": iso2(t), "sessionId": sa_sid,
                        "content": "<task-notification>\n<task-id>%s"
                        "</task-id>\n<tool-use-id>%s</tool-use-id>\n"
                        "<status>%s</status>\n<summary>s</summary>\n"
                        "</task-notification>" % (aid, tu, status)})

        satp = transcript(sa_sid)
        sad = os.path.join(os.path.dirname(satp), sa_sid, "subagents")
        os.makedirs(sad)

        def agent(aid, typ, desc, start, mt, meta=True, fin=None,
                  stop=False):
            # fin: the meta says "finished":true, rewritten at that time
            if meta:
                mp = os.path.join(sad, "agent-%s.meta.json" % aid)
                m = {"agentType": typ, "description": desc,
                     "isBuiltIn": True, "spawnDepth": 1,
                     "toolUseId": "toolu_" + aid}
                if fin:
                    m["finished"] = True
                if stop:
                    m["stoppedByUser"] = True
                with open(mp, "w") as f:
                    json.dump(m, f)
                if fin:
                    os.utime(mp, (fin, fin))
            p = os.path.join(sad, "agent-%s.jsonl" % aid)
            with open(p, "w") as f:
                f.write(jl2({"type": "user", "isSidechain": True,
                             "agentId": aid,
                             "timestamp": start if isinstance(start, str)
                             else iso2(start)}) if start else "{}\n")
            os.utime(p, (mt, mt))

        lite = run("--read", sa).returncode == 3

        def onscreen(types, act):
            o = run("--read", sa).stdout
            return "⏺ main" in o and act[:9] in o and [
                ln.split("◯ ", 1)[1].split("  ")[0] for ln in o.splitlines()
                if ln.lstrip().startswith("◯ ")] == list(types)

        lastag = [None]	# the "agents" read with panel()'s "subagents"

        def panel(*types, act="Waiting …"):
            with open(sapf + ".tmp", "w") as f:
                f.write("⏺ main\n" + "".join(
                    "◯ %s  %s\n" % (t, act) for t in types))
            os.rename(sapf + ".tmp", sapf)
            # "agents" counts the transcript's live subagents (#768), so
            # the screen is waited on by its text
            until(lambda: lite or onscreen(types, act))
            r = rows().get(sa, {})
            got = r.get("subagents", MISSING)
            lastag[0] = r.get("agents", MISSING)
            return {s["id"]: s for s in got} if isinstance(got, list) \
                else {}, got

        def rowsof(g, *ids):
            return [g.get(i, {}).get("row", "-") for i in ids]

        def nul(*r):
            return [None] * len(r) if lite else list(r)

        # its file written since its Claude started (#719: else a leftover)
        agent("aSLOW", "slow-worker", "Long build", now - 2000, now)
        agent("aKILL", "Explore", "Killed job", now - 210, now - 25)
        agent("aBG", "Explore", "Background job", now - 200, now - 25)
        agent("aDONE", "general-purpose", "Fix the flaky tests", now - 120,
              now - 40)
        agent("aFIN", "Plan", "Plan it", now - 100, now - 50, fin=now - 50)
        agent("aFERR", "Plan", "Plan badly", now - 90, now - 45,
              fin=now - 45)
        agent("aRUN", "Explore", "Read the docs", now - 60, now)
        agent("aERR", "Explore", "Break it", None, now - 40)
        agent("aOLD", "Explore", "Read the docs", now - 4000, now - 3600)
        agent("aOLDFIN", "Explore", "Old", now - 4000, now - 3600,
              fin=now - 3600)
        agent("aSTALE", "Explore", "Day old", now - 90000, now - 90000)
        agent("aNOMETA", "Explore", "x", now - 50, now, meta=False)
        with open(satp, "w") as f:
            f.write(tres("toolu_aOLD", now - 3590))
            f.write(tres("toolu_aBG", now - 200, bg=True))
            f.write(tres("toolu_aKILL", now - 210, bg=True))
            f.write(tres("toolu_aDONE", now - 30))
            f.write(tres("toolu_aERR", now - 30, err=True))
            f.write(tres("toolu_aFERR", now - 44, err=True))
            f.write(note("aBG", "toolu_aBG", now - 20, "completed"))
            f.write(note("aKILL", "toolu_aKILL", now - 20, "killed"))
        record(sap, sa_sid)
        # a lingering ended run: every listed one, in launch order, by type
        g, got = panel("slow-worker", "Explore", "Explore", "general-purpose",
                       "Plan", "Plan", "Explore")
        ids = [s.get("id") for s in got] if isinstance(got, list) else got
        check("subagents: running ones (one silent 30 min) and those ended "
              "in 10 min, newest first; ended earlier, a day silent, no "
              "meta left out (%s)" % ids,
              ids == ["aERR", "aRUN", "aFERR", "aFIN", "aDONE", "aBG",
                      "aKILL", "aSLOW"])
        nlive = sum(s.get("state") in ("running", "background")
                    for s in got) if isinstance(got, list) else -1
        check("#768: agents counts the running subagents, not the 7 panel "
              "rows (%s, %d live)" % (lastag[0], nlive),
              lastag[0] == 2 and nlive == 2)

        def want(aid, typ, desc, start, state, row, ended=None, rb=None):
            w = {"id": aid, "type": typ, "description": desc,
                 "started": start, "state": state}
            if ended is not None:
                w["ended"] = ended
            if rb is not None:
                w["run_in_background"] = rb
            w["row"] = None if lite else row
            return w
        check("running: no end line, no finished (%s)" % g.get("aRUN"),
              g.get("aRUN") == want("aRUN", "Explore", "Read the docs",
                                    now - 60, "running", 6))
        check("running: started 2000 s ago, still listed (%s)"
              % g.get("aSLOW"),
              g.get("aSLOW") == want("aSLOW", "slow-worker", "Long build",
                                     now - 2000, "running", 0))
        check("done: its tool_result (%s)" % g.get("aDONE"),
              g.get("aDONE") == want("aDONE", "general-purpose",
                                     "Fix the flaky tests", now - 120,
                                     "done", 3, now - 30))
        check("done: meta finished:true with no end line (%s)"
              % g.get("aFIN"),
              g.get("aFIN") == want("aFIN", "Plan", "Plan it", now - 100,
                                    "done", 4, now - 50))
        check("failed: meta finished:true and an is_error end (%s)"
              % g.get("aFERR"),
              g.get("aFERR") == want("aFERR", "Plan", "Plan badly", now - 90,
                                     "failed", 5, now - 44))
        fs = g.get("aERR", {}).get("started")
        check("failed: is_error; no first-line timestamp: started from the "
              "file; past the panel: row null (%s)" % g.get("aERR"),
              isinstance(fs, int) and abs(fs - now) < 60 and
              dict(g.get("aERR", {}), started=0) ==
              want("aERR", "Explore", "Break it", 0, "failed", None,
                   now - 30))
        check("background: done by its <task-notification>, the launch "
              "result no end (%s)" % g.get("aBG"),
              g.get("aBG") == want("aBG", "Explore", "Background job",
                                   now - 200, "done", 2, now - 20, True))
        check("background killed: failed (%s)" % g.get("aKILL"),
              g.get("aKILL") == want("aKILL", "Explore", "Killed job",
                                     now - 210, "failed", 1, now - 20, True))
        g, _ = panel("slow-worker", "Explore")
        r = rowsof(g, "aSLOW", "aRUN", "aDONE", "aERR")
        check("panel of the running ones: their rows by launch order, the "
              "rest null (%s)" % r, r == nul(0, 1, None, None))
        g, _ = panel("Explore", "slow-worker", "Plan")
        r = rowsof(g, "aSLOW", "aRUN", "aFIN", "aFERR")
        check("panel types match no run: rows null (%s)" % r,
              r == [None] * 4)
        keys = []
        for rr in json.loads(run("--ls-json").stdout,
                             object_pairs_hook=lambda kv: kv):
            if dict(rr).get("name") == sa:
                rk = [k for k, _ in rr]
                sub = [s for s in dict(rr).get("subagents") or []
                       if dict(s).get("id") == "aBG"] or [[]]
                keys = rk[rk.index("shells"):rk.index("shells") + 2] + \
                    [k for k, _ in sub[0]]
        check("keys: subagents right after shells; id, type, description, "
              "started, state, ended (an ended one), run_in_background "
              "(#792), row (%s)" % keys,
              keys == ["shells", "subagents", "id", "type", "description",
                       "started", "state", "ended", "run_in_background",
                       "row"])
        # #771: <sock dir>/.subdirs3 (#892, #909) keeps each subagents dir's agent file
        # names, keyed on the dir's dev, inode, mtime and ctime (a dir
        # changed in the last 2 s is not kept); every file is still stat'ed
        sdc = os.path.join(tmp, "dch-%d" % os.getuid(), ".subdirs3")

        def cached():
            # {dir: (key line, [ids])} of a well-formed cache, else None
            try:
                with open(sdc, "rb") as f:
                    b = f.read().decode()
            except (OSError, UnicodeDecodeError):
                return None
            ls, out = b.split("\n"), {}
            if ls[0] != "dch-subdirs 3" or ls[-1] != "":
                return None
            i = 1
            try:
                while i < len(ls) - 1:
                    h = ls[i].split(" ", 7)
                    n = int(h[6])
                    if i + 1 + n > len(ls) - 1:
                        return None	# truncated
                    out[h[7]] = (" ".join(h[:6]), ls[i + 1:i + 1 + n])
                    i += 1 + n
            except (IndexError, ValueError):
                return None
            return out

        def sids():
            return {s["id"]: s["state"] for s in
                    (rows().get(sa, {}).get("subagents") or [])}

        time.sleep(3.1)	# the fixture's dir changes 2 s old in whole seconds
        base = sids()
        c0 = cached() or {}
        agent("aNEW", "Explore", "New one", now - 5, int(time.time()))
        g1 = sids()
        check("#771: a new agent file after a cached listing of its dir is "
              "listed (%s; cached %s)" % (g1.get("aNEW"), sad in c0),
              sad in c0 and "aSTALE" in c0[sad][1] and
              "aNEW" not in c0[sad][1] and g1.get("aNEW") == "running")
        time.sleep(3.1)
        g1 = sids()
        c1, d0 = cached() or {}, os.stat(sad).st_mtime_ns
        with open(os.path.join(sad, "agent-aSTALE.jsonl"), "a") as f:
            f.write(jl2({"type": "user", "isSidechain": True,
                         "agentId": "aSTALE", "timestamp": iso2(time.time())}))
        g2 = sids()
        check("#771: an old agent file appended (its dir's times as cached) "
              "turns running (%s -> %s)" % (g1.get("aSTALE"),
                                            g2.get("aSTALE")),
              sad in c1 and "aNEW" in c1[sad][1] and
              os.stat(sad).st_mtime_ns == d0 and (cached() or {}).get(
                  sad, (0,))[0] == c1[sad][0] and
              "aSTALE" not in g1 and g2.get("aSTALE") == "running")
        with open(sdc, "wb") as f:
            f.write(b"\x00garbage\n1 2 3\xff")
        g3 = sids()
        check("#771: a garbage cache: the same list, rewritten whole (%s)"
              % sorted(g3), g3 == g2 and sad in (cached() or {}))
        key = c1.get(sad, ("",))[0]
        forged = "dch-subdirs 3\n%s 1 %s\naRUN\n" % (key, sad)
        with open(sdc, "w") as f:	# a truncated one: 9 names, 1 there
            f.write(forged.replace(" 1 /", " 9 /"))
        g3 = sids()
        check("#771: a truncated cache is dropped whole (%s)" % sorted(g3),
              g3 == g2 and len((cached() or {}).get(sad, ("", []))[1]) > 1)
        sdd = os.path.dirname(sdc)
        # #775: a count past int (2^32 + 1 read as 1 before), and one past
        # SD_NAMES (8 MB / 32) with the bytes to back it: a full rescan
        for what, n, tail in (("a wrapped count", 4294967297, "aRUN\n"),
                              ("an over-cap count", 262145, "a\n" * 262145)):
            with open(sdc, "w") as f:
                f.write("dch-subdirs 3\n%s %d %s\n%s" % (key, n, sad, tail))
            g3 = sids()
            tmps = [x for x in os.listdir(sdd) if x.endswith(".tmp")]
            check("#775: a cache with %s is dropped whole (%s; tmp %s)"
                  % (what, sorted(g3), tmps),
                  g3 == g2 and not tmps and
                  len((cached() or {}).get(sad, ("", []))[1]) > 1)
        with open(sdc, "w") as f:	# control: one of ours is trusted
            f.write(forged)
        g3 = sids()
        fp = os.path.join(tmp, "forged-subdirs")
        with open(fp, "w") as f:
            f.write(forged)
        os.unlink(sdc)
        os.symlink(fp, sdc)
        g4 = sids()
        check("#771: a cache that is a symlink is ignored and replaced, "
              "its target untouched (trusted file %s; symlink %s)"
              % (sorted(g3), sorted(g4)),
              list(g3) == ["aRUN"] and g4 == g2 and
              not os.path.islink(sdc) and open(fp).read() == forged)
        # #892: a finished agent last written over 11 min ago is cold: its
        # facts are kept in .subdirs3 and it is not stat'ed again while its
        # dir is unchanged; revived (meta rewritten by rename, then a
        # write) it is listed again
        old = int(time.time()) - 2000
        agent("aCOLD", "Explore", "Cold one", old - 60, old, fin=old)
        time.sleep(3.1)
        g5 = sids()
        c5 = (cached() or {}).get(sad, ("", []))
        cl = [x.split() for x in c5[1] if x.split()[0] == "aCOLD"]
        check("#892: a finished old agent is kept cold (%s), not listed (%s)"
              % (cl, g5.get("aCOLD")),
              len(cl) == 1 and len(cl[0]) == 6 and "aCOLD" not in g5)
        # a hit: a forged cold line is trusted while the dir is unchanged
        # (aRUN is running; forged last written a day and more ago)
        sd_rows = [("aRUN %d %d 1 1 %d" % (old - 90000, old - 90000, old)
                  if x.split()[0] == "aRUN" else x) for x in c5[1]]
        with open(sdc, "w") as f:
            f.write("dch-subdirs 3\n%s %d %s\n%s\n"
                    % (c5[0], len(sd_rows), sad, "\n".join(sd_rows)))
        g7 = sids()
        os.unlink(sdc)
        check("#892: a cold line is trusted while its dir is unchanged "
              "(aRUN %s -> %s, back %s)" % (g5.get("aRUN"), g7.get("aRUN"),
                                            sids().get("aRUN")),
              any(x.startswith("aRUN ") for x in sd_rows) and
              g5.get("aRUN") == "running" and "aRUN" not in g7 and
              sids().get("aRUN") == "running")
        time.sleep(3.1)
        sids()	# cold again, in a kept file
        mp = os.path.join(sad, "agent-aCOLD.meta.json")
        with open(mp + ".tmp", "w") as f:
            json.dump({"agentType": "Explore", "description": "Cold one",
                       "toolUseId": "toolu_aCOLD",
                       "revivedAt": int(time.time() * 1000)}, f)
        os.rename(mp + ".tmp", mp)
        with open(os.path.join(sad, "agent-aCOLD.jsonl"), "a") as f:
            f.write(jl2({"type": "user", "isSidechain": True,
                         "agentId": "aCOLD", "timestamp": iso2(time.time())}))
        g6 = sids()
        check("#892: a cold agent revived is listed running (%s; was cold "
              "%s)" % (g6.get("aCOLD"), [x for x in (cached() or {}).get(
                  sad, ("", []))[1] if x.startswith("aCOLD")]),
              g6.get("aCOLD") == "running")
        # #786: a second session's dir past SD_MAX (131072 names of 63
        # bytes, 8 MB with their newlines) is left out, and is no change:
        # the file is not rewritten while the in-cap one stays kept
        sb_sid = "78678678-6786-7867-8678-678678678678"
        sbd = os.path.join(os.path.dirname(transcript(sb_sid)), sb_sid,
                           "subagents")
        os.makedirs(sbd)
        for k in range(131072):
            open(os.path.join(sbd, "agent-%063d.jsonl" % k), "w").close()
        p786 = spawn("tt-sb786", "/bin/sh", "-c", "sleep 600")
        record(p786, sb_sid)
        time.sleep(3.1)	# the dir's last change 2 s old
        rows()
        st1 = os.stat(sdc)
        rows()
        st2, c2 = os.stat(sdc), cached() or {}
        check("#786: a dir past the caps: .subdirs not rewritten (ino %d -> "
              "%d, mtime %d -> %d), the in-cap dir kept, the big one not "
              "(%s)" % (st1.st_ino, st2.st_ino, st1.st_mtime_ns,
                        st2.st_mtime_ns, sorted(c2)),
              (st1.st_ino, st1.st_mtime_ns) ==
              (st2.st_ino, st2.st_mtime_ns) and sad in c2 and sbd not in c2)
        run("-k", "tt-sb786")
        for fn in os.listdir(sbd):
            os.unlink(os.path.join(sbd, fn))
        os.unlink(os.path.join(sessdir, "%d.json" % p786))
        os.rmdir(sbd)
        os.rmdir(os.path.dirname(sbd))
        os.unlink(transcript(sb_sid))
        for fn in os.listdir(sad):
            os.unlink(os.path.join(sad, fn))
        # #758: a background one is aligned like a running one
        sat = os.path.join(tmp, "claude-%d" % os.getuid(), "-tmp-proj",
                           sa_sid, "tasks")
        os.makedirs(sat, exist_ok=True)
        with open(sapf + ".sh.tmp", "w") as f:	# whole when the loop reads it
            f.write(os.path.join(sat, "bsa758.output"))
        os.rename(sapf + ".sh.tmp", sapf + ".sh")
        until(lambda: any(s.get("id") == "bsa758"
                          for s in field(sa, "shells") or []))
        sbp = [s["pid"] for s in field(sa, "shells") if s["id"] == "bsa758"]
        tn = int(time.time())
        agent("aR758", "Plan", "run", tn - 100, tn)
        agent("aB758", "Explore", "bg", tn - 200, tn, fin=tn - 1800)
        with open(os.path.join(sad, "agent-aB758.jsonl"), "a") as f:
            f.write(jl2({"type": "user", "isSidechain": True,
                         "agentId": "aB758", "timestamp": iso2(tn),
                         "message": {"role": "user", "content": [
                             {"type": "tool_result", "tool_use_id": "toolu_b",
                              "content": "running"}]},
                         "toolUseResult": {"backgroundTaskId": "bsa758"}}))
        g, _ = panel("Explore", "Plan")
        r = rowsof(g, "aB758", "aR758")
        check("#758: background then running on the panel: both aligned "
              "(%s, %s)" % (g.get("aB758", {}).get("state"), r),
              g.get("aB758", {}).get("state") == "background" and
              r == nul(0, 1))
        check("#768: agents counts running and background (%s)" % lastag[0],
              lastag[0] == 2)
        for fn in ("agent-aR758.jsonl", "agent-aR758.meta.json"):
            os.unlink(os.path.join(sad, fn))
        g, _ = panel()
        check("#768: agents counts a background one off the panel (%s, %s)"
              % (lastag[0], g.get("aB758", {}).get("state")),
              lastag[0] == 1 and
              g.get("aB758", {}).get("state") == "background")
        for q in sbp:
            try:
                os.kill(q, signal.SIGKILL)
            except OSError:
                pass
        g, _ = panel("Explore")	# the ended one lingering on the panel
        z = until(lambda: field(sa, "agents") == 0)
        check("#768: none live, one ended on the panel: agents 0 (%s)"
              % field(sa, "agents"), z)
        for fn in os.listdir(sad):
            os.unlink(os.path.join(sad, fn))
        open(satp, "w").close()
        # two of one type started in the same ms: no order between them
        agent("aT1", "Explore", "t1", "2026-01-01T00:00:00.123Z", now)
        agent("aT2", "Explore", "t2", "2026-01-01T00:00:00.123Z", now)
        g, _ = panel("Explore", "Explore")
        r = rowsof(g, "aT1", "aT2")
        check("same type, same start ms: rows null (%s)" % r,
              r == [None, None])
        # #719: X Y X in one ms: Y between hides no tie (these names read
        # back in that order on APFS, as in QA's probe)
        for fn in os.listdir(sad):
            os.unlink(os.path.join(sad, fn))
        for aid, typ in (("aT5", "Explore"), ("aT3", "Plan"),
                         ("aT1", "Explore")):
            agent(aid, typ, "t", "2026-01-01T00:00:00.123Z", now)
        g, _ = panel("Explore", "Plan", "Explore")
        r = rowsof(g, "aT5", "aT1")
        check("X Y X in one ms: both X rows null (%s)" % r,
              r == [None, None])
        for fn in os.listdir(sad):
            os.unlink(os.path.join(sad, fn))
        # #719: is_error bound to its own result block, both key orders
        agent("aOKA", "Explore", "a", now - 50, now - 30)
        agent("aBADB", "Plan", "b", now - 49, now - 30)
        agent("aSTOP", "Explore", "s", now - 48, now - 35, fin=now - 35,
              stop=True)
        with open(satp, "w") as f:
            f.write(tres("toolu_aOKA", now - 29,
                         more=[tblock("toolu_aBADB", err=True)]))
        g, _ = panel("Explore")
        st = [(g.get(i, {}).get("state"), g.get(i, {}).get("ended"))
              for i in ("aOKA", "aBADB", "aSTOP")]
        check("two results on one line, ok A then error B (is_error before "
              "its tool_use_id): A done, B failed; meta stoppedByUser: "
              "failed (%s)" % st,
              st == [("done", now - 29), ("failed", now - 29),
                     ("failed", now - 35)])
        for fn in os.listdir(sad):
            os.unlink(os.path.join(sad, fn))
        open(satp, "w").close()
        # #719: no end, last written before its Claude started: a dead
        # Claude's leftover, left out; the live one gets its row
        agent("aGHOST", "Explore", "g", now - 700, now - 600)
        agent("aLIVE", "Explore", "l", now - 5, now)
        # another text than the panel before: else that one is taken for it
        g, _ = panel("Explore", act="Reading …")
        check("an agent with no end written before its Claude started: "
              "left out; the live one's exact row (%s)" % sorted(g),
              "aGHOST" not in g and g.get("aLIVE") ==
              want("aLIVE", "Explore", "l", now - 5, "running", 0))
        for fn in os.listdir(sad):
            os.unlink(os.path.join(sad, fn))
        # #719: 2 lingering ended + 16 running, rows of 245 bytes: the
        # panel copy keeps 16 rows of 18; matched as whole it would read
        # rows 0..15 for the running ones (truly 2..17)
        for i in range(18):
            agent("aC%02d" % i, "Explore", "c", now - 100 + i,
                  now - 30 if i < 2 else now,
                  fin=now - 30 if i < 2 else None)
        g, _ = panel(*["Explore"] * 18, act="x" * 236)
        r = rowsof(g, *["aC%02d" % i for i in range(18)])
        check("a panel cut at 4096 bytes: every row null (%s)" % r,
              r == [None] * 18 and len(g) == 18)
        for fn in os.listdir(sad):
            os.unlink(os.path.join(sad, fn))
        for i in range(4):
            agent("aA%d" % i, "Explore", "a", now - 100 + i, now - 30,
                  fin=now - 30)
        g, _ = panel("Explore", "Explore", "Explore")
        r = rowsof(g, "aA0", "aA1", "aA2", "aA3")
        check("ended ones: the panel fits at two offsets: rows null (%s)"
              % r, r == [None] * 4 and g.get("aA0", {}).get("state") ==
              "done")
        for fn in os.listdir(sad):
            os.unlink(os.path.join(sad, fn))
        # #748: an end line more than the 4 MB window back from the end is
        # found at the agent's last write; one with no end stays running
        t7 = int(time.time())
        agent("aGONE", "Plan", "g", t7 - 5, t7)
        agent("aQUIET", "Explore", "q", t7 - 4, t7)
        with open(satp, "w") as f:
            f.write(tres("toolu_aGONE", t7))
            pad = jl2({"type": "progress", "timestamp": iso2(t7),
                       "pad": "x" * 1000})
            f.write(pad * 4700)
        g, _ = panel("Explore")
        st = [(g.get(i, {}).get("state"), g.get(i, {}).get("ended"))
              for i in ("aGONE", "aQUIET")]
        check("an end line before the 4 MB window: done, not running; a "
              "quiet one with no end: running (%s)" % st,
              st == [("done", t7), ("running", None)])
        for fn in os.listdir(sad):
            os.unlink(os.path.join(sad, fn))
        # #750: 5 agents 4 s apart, 1.5 MB in the 10 s before the first
        # one's last write, 600 KB after each, its end line 1 s after it,
        # then 4.7 MB (all before the 4 MB window): all done (base: the
        # 1 MB from mt - 10 s missed all); one with no end stays running
        t8 = int(time.time()) - 20
        pad8 = lambda t: jl2({"type": "progress", "timestamp": iso2(t),
                              "pad": "x" * 1000})
        for i in range(5):
            agent("aB%d" % i, "Explore", "b", t8 - 60 + i, t8 + 4 * i)
        agent("aSTILL", "Explore", "s", t8 - 50, t8 + 20)
        with open(satp, "w") as f:
            for k in range(1500):
                f.write(pad8(t8 - 9 + k * 9 // 1500))
            for i in range(5):
                f.write(pad8(t8 + 4 * i) * 600)
                f.write(tres("toolu_aB%d" % i, t8 + 4 * i + 1))
            f.write(pad8(t8 + 30) * 4700)
        g, _ = panel()
        st = [(g.get("aB%d" % i, {}).get("state"),
               g.get("aB%d" % i, {}).get("ended")) for i in range(5)]
        check("5 agents after a busy 10 s, ends past 1 MB from mt - 10 s: "
              "all done (%s); one with no end: running (%s)"
              % (st, g.get("aSTILL", {}).get("state")),
              st == [("done", t8 + 4 * i + 1) for i in range(5)] and
              g.get("aSTILL", {}).get("state") == "running")
        for fn in os.listdir(sad):
            os.unlink(os.path.join(sad, fn))
        # #750: 11 agents 30 s apart, each after 1.5 MB stamped before its
        # last write - 10 s, its end line 1 s after it, then 4.7 MB: each
        # second look reads about 1 MB (1.2 with its binary searches), so
        # all 11 fit the budget (a fixed 4 MB per look fits 3)
        t9 = int(time.time()) - 400
        for i in range(11):
            agent("aS%02d" % i, "Explore", "s", t9 - 60 + i, t9 + 30 * i)
        with open(satp, "w") as f:
            for i in range(11):
                f.write(pad8(t9 + 30 * i - 15) * 1500)
                f.write(tres("toolu_aS%02d" % i, t9 + 30 * i + 1))
            f.write(pad8(t9 + 330) * 4700)
        g, _ = panel()
        st = [g.get("aS%02d" % i, {}).get("state") for i in range(11)]
        check("11 scattered agents before the 4 MB window: all done (%s)"
              % st, st == ["done"] * 11)
        for fn in os.listdir(sad):
            os.unlink(os.path.join(sad, fn))
        # #753 (XI29): its end line at mt + 15 s after 400 KB stamped
        # mt + 10..14, then 4.7 MB: done (base: the look ended 256 KB past
        # the line before mt + 10 s)
        t10 = int(time.time()) - 60
        agent("aLATE", "Explore", "l", t10 - 30, t10)
        with open(satp, "w") as f:
            f.write(pad8(t10))
            for k in range(400):
                f.write(pad8(t10 + 10 + k // 100))
            f.write(tres("toolu_aLATE", t10 + 15))
            f.write(pad8(t10 + 30) * 4700)
        g, _ = panel()
        st = (g.get("aLATE", {}).get("state"), g.get("aLATE", {}).get("ended"))
        check("an end line at mt + 15 s, 400 KB past mt + 10 s: done (%s)"
              % (st,), st == ("done", t10 + 15))
        # #753 (XI28): 10 agents 4 s apart, 1.5 MB in the 10 s before the
        # first, each end at mt + 1 then 600 KB, with and without 4.2 MB
        # written 6-9 s after the newest's last write, then 4.7 MB: all
        # done (base: each look read to the 4 MB cap, 4-6 done)
        for burst in (0, 4200):
            for fn in os.listdir(sad):
                os.unlink(os.path.join(sad, fn))
            tb = int(time.time()) - 200
            for i in range(10):
                agent("aD%d" % i, "Plan", "d", tb - 60 + i, tb + 4 * i)
            with open(satp, "w") as f:
                for k in range(1500):
                    f.write(pad8(tb - 9 + k * 9 // 1500))
                for i in range(10):
                    f.write(tres("toolu_aD%d" % i, tb + 4 * i + 1))
                    for k in range(600):
                        f.write(pad8(tb + 4 * i + 2 + k // 300))
                for k in range(burst):
                    f.write(pad8(tb + 42 + k * 3 // burst))
                f.write(pad8(tb + 80) * 4700)
            g, _ = panel()
            st = [g.get("aD%d" % i, {}).get("state") for i in range(10)]
            check("10 agents 4 s apart, %d KB 6-9 s after the newest: all "
                  "done (%s)" % (burst, st), st == ["done"] * 10)
        # #908: TaskStop'd agents (meta without "finished"), their killed
        # and failed notifications in a queue-operation enqueue, a
        # queued_command attachment, no-timestamp blob lines and a remove
        # 5 s later, after 6 lines of 1.3 MB stamped at their end, then
        # 4.7 MB: both end (base: a probe inside a big line saw no
        # timestamp and the binary search halved down, far before mt)
        for fn in os.listdir(sad):
            os.unlink(os.path.join(sad, fn))
        tk = int(time.time()) - 120
        agent("aTSK", "Explore", "k", tk - 60, tk)
        agent("aTSF", "Plan", "f", tk - 59, tk - 4)
        blob = jl2({"type": "api-request-blob", "pad": "b" * 300})
        with open(satp, "w") as f:
            f.write(pad8(tk - 100) * 2000)
            for k in range(6):
                f.write('{"type":"user","message":{"content":"%s"},'
                        '"timestamp":"%s"}\n'
                        % ("u" * (1300 << 10), iso2(tk - 50 + k)))
            for aid, ta, stt in (("aTSF", tk - 4, "failed"),
                                 ("aTSK", tk, "killed")):
                n = note(aid, "toolu_" + aid, ta, stt)
                f.write(n)
                f.write(jl2({"type": "attachment", "timestamp": iso2(ta),
                             "attachment": {"type": "queued_command",
                                            "prompt": json.loads(n)
                                            ["content"]}}))
                f.write(blob)
                f.write(pad8(ta))
                f.write(jl2({"type": "queue-operation",
                             "operation": "remove",
                             "timestamp": iso2(ta + 5)}))
                f.write(blob)
            f.write(pad8(tk + 30) * 4700)
        g, _ = panel()
        st = [(g.get(i, {}).get("state"), g.get(i, {}).get("ended"))
              for i in ("aTSK", "aTSF")]
        check("TaskStop'd agents after 1.3 MB lines, 4.7 MB before the "
              "end: killed and failed both end, with their times (%s)"
              % st, st == [("failed", tk), ("failed", tk - 4)])
        # #909: an end a second look found is kept in .subdirs3 with the
        # agent file's mtime and size and not looked for again (found
        # with its end line since overwritten in place); a new mtime, or
        # a new size at the same mtime, looks again
        for fn in os.listdir(sad):
            os.unlink(os.path.join(sad, fn))
        te = int(time.time()) - 120
        agent("aEND", "Explore", "e", te - 60, te)
        ap = os.path.join(sad, "agent-aEND.jsonl")
        asz = os.path.getsize(ap)
        time.sleep(3.1)	# its dir kept: changed over 2 s ago

        def st909():
            g, _ = panel()
            return (g.get("aEND", {}).get("state"),
                    g.get("aEND", {}).get("ended"))
        open(satp, "w").close()
        e90 = st909()	# no end yet: its dir kept without one
        with open(satp, "w") as f:	# then found with the dir unchanged
            f.write(pad8(te - 5) * 100)
            f.write(tres("toolu_aEND", te + 1))
            f.write(pad8(te + 30) * 4700)
        e91 = st909()
        kept = [x.split() for x in (cached() or {}).get(sad, ("", []))[1]
                if x.split()[0] == "aEND"]
        with open(satp, "r+b") as f:
            f.seek(f.read().index(b'"toolu_aEND"'))
            f.write(b'"toolu_aXXX"')
        e92 = st909()
        open(os.path.join(sad, "x"), "w").close()	# its dir rescanned
        time.sleep(3.1)	# and kept
        e92b = st909()
        os.utime(ap, (te + 1, te + 1))	# a new mtime, the same size
        e93 = st909()
        os.utime(ap, (te, te))	# back: the kept end holds again
        e94 = st909()
        with open(ap, "a") as f:
            f.write("{}\n")
        os.utime(ap, (te, te))	# the same mtime, a new size
        e95 = st909()
        c9 = (cached() or {}).get(sad, ("", []))
        a9 = os.stat(ap)
        nm = [x for x in c9[1] if x.split()[0] != "aEND"] + [
            "aEND =-1 %d %d %d" % (te + 1, a9.st_mtime, a9.st_size)]
        with open(sdc, "w") as f:	# a state no look gives: dropped whole
            f.write("dch-subdirs 3\n%s %d %s\n%s\n"
                    % (c9[0], len(nm), sad, "\n".join(nm)))
        e96 = st909()
        check("#909: a found end kept (%s), trusted with its end line gone "
              "(%s), its dir rescanned (%s), looked for again on a new "
              "mtime (%s), back (%s), a new size (%s); a kept state -1 is "
              "dropped (%s)" % (kept, e92, e92b, e93, e94, e95, e96),
              e90[0] != "done" and e91 == ("done", te + 1) and e92b == e91 and e96 == e95 and
              kept == [["aEND", "=1", str(te + 1), str(te), str(asz)]] and
              e92 == e91 and e93[0] != "done" and e94 == e91 and
              e95[0] != "done")
        # #792: "run_in_background", the rule --view-agent refuses by: true
        # by the Agent call's input or its async_launched result alone,
        # false for a blocking call, no key with no tool_use; a blocking
        # one launched before the window (past 300 KB of later lines) is
        # read by one look at its start
        for fn in os.listdir(sad):
            os.unlink(os.path.join(sad, fn))
        tb = int(time.time())

        def tblk(tu, bg, kb=0):
            # kb: a prompt of kb KB, written before the key as Claude
            # Code does
            inp = {"description": "d", "prompt": "p" * (kb * 1024 or 1)}
            if bg:
                inp["run_in_background"] = True
            return {"type": "tool_use", "id": tu, "name": "Agent",
                    "input": inp}

        def tuse(tu, t, bg, kb=0, more=()):
            return jl2({"type": "assistant", "timestamp": iso2(t),
                        "message": {"role": "assistant", "content": [
                            tblk(tu, bg, kb)] + list(more)}})
        for aid, st in (("aRIB", 60), ("aASY", 50), ("aBLK", 40),
                        ("aUNK", 30), ("aOLDB", 1500), ("aMID", 1520),
                        ("aBIG", 1450), ("aTW1", 35), ("aTW2", 35),
                        ("aTR1", 33), ("aTR2", 33)):
            agent(aid, "Explore", aid, tb - st, tb)
        with open(satp, "w") as f:
            # NIT-XI53: a 240 KB backgrounded line launched before the
            # window still reads true; a 300 KB one, cut by the 256 KB
            # look before its key, reads unknown, not false
            f.write(tuse("toolu_aMID", tb - 1520, True, kb=240))
            f.write(pad8(tb - 1510))
            f.write(tuse("toolu_aOLDB", tb - 1500, False))
            for k in range(20):
                f.write(pad8(tb - 1490 + k))
            f.write(tuse("toolu_aBIG", tb - 1450, True, kb=300))
            for k in range(300):
                f.write(pad8(tb - 1400 + k * 2))
            f.write(tuse("toolu_aRIB", tb - 60, True))
            f.write(tuse("toolu_aBLK", tb - 40, False))
            f.write(tres("toolu_aASY", tb - 50, bg=True))
            # NIT-XI53: two calls on one line read each its own block; a
            # line with two results saying async_launched is no fact for
            # either (aTR2's tool_use says blocking)
            f.write(tuse("toolu_aTW1", tb - 35, True,
                         more=[tblk("toolu_aTW2", False)]))
            f.write(tuse("toolu_aTR1", tb - 34, True,
                         more=[tblk("toolu_aTR2", False)]))
            f.write(tres("toolu_aTR1", tb - 33, bg=True,
                         more=[tblock("toolu_aTR2")]))
        g, _ = panel()
        ids = ("aRIB", "aASY", "aBLK", "aUNK", "aOLDB", "aMID", "aBIG",
               "aTW1", "aTW2", "aTR1", "aTR2")
        rb = {i: g.get(i, {}).get("run_in_background", "-") for i in ids}
        st = [g.get(i, {}).get("state") for i in rb]
        check("#792: run_in_background true (input), true (async_launched "
              "only), false (blocking), no key (no tool_use), false "
              "(blocking, launched before the window); all running (%s, %s)"
              % (rb, st),
              {i: rb[i] for i in ids[:5]} ==
              {"aRIB": True, "aASY": True, "aBLK": False, "aUNK": "-",
               "aOLDB": False} and st == ["running"] * len(ids))
        check("NIT-XI53: launched before the window, a 240 KB backgrounded "
              "line true, a 300 KB one cut by the look no key (%s, %s)"
              % (rb["aMID"], rb["aBIG"]),
              rb["aMID"] is True and rb["aBIG"] == "-")
        check("NIT-XI53: two Agent calls on one line, each its own (%s, "
              "%s); two results on an async_launched line: true by input, "
              "false by input (%s, %s)"
              % (rb["aTW1"], rb["aTW2"], rb["aTR1"], rb["aTR2"]),
              rb["aTW1"] is True and rb["aTW2"] is False and
              rb["aTR1"] is True and rb["aTR2"] is False)
        check("a non-Claude row: no subagents key",
              field(b, "subagents") == MISSING)
        os.unlink(os.path.join(sessdir, "%d.json" % sap))
        check("its record gone: no subagents key",
              field(sa, "subagents") == MISSING)

        # --- two Claudes under one session --------------------------------
        c = "tt-two"
        # under a HOME without their records: a client follows a Claude's
        # own HOME (#062), and Linux lets it read any env of its uid
        sh = spawn(c, "/usr/bin/env", "HOME=" + tmp, "/bin/sh", "-c",
                   "/bin/sleep 120 & /bin/sleep 120 & wait")
        kids = until(lambda: (lambda k: k if len(k) == 2 else None)(
            subprocess.run(["/usr/bin/pgrep", "-P", str(sh)],
                           capture_output=True, text=True).stdout.split()))
        for i, k in enumerate(kids or []):
            record(int(k), "%08d-0000-0000-0000-000000000000" % i)
        check("two claudes in one session: both null",
              kids and field(c, "claude_session_id") is None
              and field(c, "transcript_path") is None)
        check("the other sessions keep theirs",
              field(a, "claude_session_id") == s1)
        check("two claudes: --xray --json joins no Claude either",
              xray_sid(c) is None)
        # #274: one's record kept empty past the re-reads: still two, no
        # id (base: the other's); a reused pid's stale empty one is no
        # Claude: the other joins
        if kids:
            kp = os.path.join(sessdir, "%s.json" % kids[0])
            open(kp, "w").close()
            check("one of two claudes' record empty: still null",
                  field(c, "claude_session_id") is None)
            old = time.time() - 600
            os.utime(kp, (old, old))
            check("...its record a stale one instead: the other joins",
                  field(c, "claude_session_id") ==
                  "%08d-0000-0000-0000-000000000000" % 1)
            record(int(kids[0]), "%08d-0000-0000-0000-000000000000" % 0)
        # #256: the answer says why: how many Claudes it found there
        o = xray_json(c)
        check("two claudes: --xray --json says corpus none, claudes 2",
              o.get("corpus") == "none" and o.get("claudes") == 2)
        # a client whose HOME holds no record finds none (the master did)
        o = xray_json(c, dict(os.environ, HOME=tmp))
        check("two claudes, records out of the client's sight: claudes 0",
              o.get("corpus") == "none" and o.get("claudes") == 0)
        check("a shell with no agent: no claudes field",
              "claudes" not in xray_json(b))

        # --- a Claude with another Claude below it (#253) -----------------
        # a subagent's test suite runs a fake Claude, under its own temp
        # HOME, inside the session's tree: the ancestor is still the answer
        n = "tt-nest"
        nhome = os.path.join(tmp, "nesthome")
        os.makedirs(os.path.join(nhome, ".claude", "sessions"))
        # not /bin/sh or /bin/sleep: macOS hides a platform binary's env,
        # and HOME there is what leads the scan to the nested records
        # its master probes every 300ms: the history record's agent (#274)
        sn = spawn(n, "/bin/sh", "-c",
                   "HOME=%s '%s' -c 'import os,time; os.fork() or "
                   "time.sleep(120); time.sleep(120)' & wait"
                   % (nhome, sys.executable),
                   env=dict(os.environ, DCH_RECORD_MS="300"))
        sub = until(lambda: (lambda k: k if len(k) == 1 else None)(
            subprocess.run(["/usr/bin/pgrep", "-P", str(sn)],
                           capture_output=True, text=True).stdout.split()))
        leaf = sub and until(lambda: (lambda k: k if len(k) == 1 else None)(
            subprocess.run(["/usr/bin/pgrep", "-P", sub[0]],
                           capture_output=True, text=True).stdout.split()))
        s4 = "44444444-4444-4444-4444-444444444444"
        s5 = "55555555-5555-5555-5555-555555555555"
        transcript(s4)
        record(sn, s4)
        if leaf:
            record(int(leaf[0]), s5,
                   where=os.path.join(nhome, ".claude", "sessions"))
            record(int(sub[0]), "%s-0000-0000-0000-000000000000" % ("7" * 8),
                   where=os.path.join(nhome, ".claude", "sessions"))
        check("nested claudes: --ls-json joins the ancestor",
              leaf and field(n, "claude_session_id") == s4)
        check("nested claudes: --xray --json agrees",
              leaf and xray_sid(n) == s4)
        # the ancestor gone: two Claudes left, one under the other
        os.unlink(os.path.join(sessdir, "%d.json" % sn))
        check("ancestor's record gone: the next one down joins",
              field(n, "claude_session_id") == "7" * 8 +
              "-0000-0000-0000-000000000000")
        # the middle one gone instead: the ancestor two generations up
        record(sn, s4)
        if leaf:
            os.unlink(os.path.join(nhome, ".claude", "sessions",
                                   "%s.json" % sub[0]))
        check("nested through a non-Claude process: the ancestor joins",
              field(n, "claude_session_id") == s4
              and xray_sid(n) == s4)
        # #274 (QA 1.60.0 LOW-X13): the ancestor's record kept empty past
        # the re-reads (a stalled rewrite) is its Claude, id unknown: no
        # id, never the one below's (base: s5 in all three)
        hrec = os.path.join(tmp, "state", "dch", "sessions",
                            os.path.join(tmp, "dch-%d" % os.getuid())
                            .replace("/", "-"), n + ".json")

        def hsid():
            try:
                return json.load(open(hrec))["agent"]["session_id"]
            except (OSError, ValueError, KeyError, TypeError):
                return None
        until(lambda: hsid() == s4)
        transcript(s5, top=os.path.join(nhome, ".claude", "projects"))
        open(os.path.join(sessdir, "%d.json" % sn), "w").close()
        check("ancestor's record empty: --ls-json gives no id, not the "
              "one below's", field(n, "claude_session_id") is None)
        check("...--xray --json joins none either", xray_sid(n) is None)
        time.sleep(1.5)		# 5 record ticks
        check("...the history record keeps the id it had (%s)"
              % (hsid() or "")[:8], hsid() == s4)
        record(sn, s4)

        # the ancestor's record read last: its config dir is the root's
        # own, ours (read first) holds two sibling Claudes below it
        m = "tt-nest2"
        mhome = os.path.join(tmp, "nesthome2")
        os.makedirs(os.path.join(mhome, ".claude", "sessions"))
        sm = spawn(m, "/usr/bin/env", "HOME=" + mhome, sys.executable, "-c",
                   "import os,time\n"
                   "for _ in (1, 2):\n"
                   "    os.fork() or time.sleep(120)\n"
                   "time.sleep(120)\n")
        twins = until(lambda: (lambda k: k if len(k) == 2 else None)(
            subprocess.run(["/usr/bin/pgrep", "-P", str(sm)],
                           capture_output=True, text=True).stdout.split()))
        s6 = "66666666-0000-0000-0000-000000000006"
        record(sm, s6, where=os.path.join(mhome, ".claude", "sessions"))
        for i, k in enumerate(twins or []):
            record(int(k), "%08d-1111-1111-1111-111111111111" % i)
        check("siblings below a Claude read before it: the ancestor joins",
              twins and field(m, "claude_session_id") == s6)
        os.unlink(os.path.join(mhome, ".claude", "sessions", "%d.json" % sm))
        check("the same siblings without it: none",
              twins and field(m, "claude_session_id") is None)
        # done with: their four live records would cost every later
        # --ls-json four procStart reads (a forked ps each, a /proc walk
        # on Linux), over the budget's own records below (#261)
        run("-k", n)
        run("-k", m)

        # --- a record read while Claude rewrites it in place (#253) -------
        # Claude Code updates its record with fs.writeFile: O_TRUNC, then
        # the write, so a read in between sees an empty file. Empty 5ms of
        # every 30, not 3 of 10: on a slow runner a re-read stretched to the
        # writer's own period kept landing in its empty phase (#261). A
        # rewrite the writer took over 45ms to finish (a runner that did
        # not schedule it) outlasts the reader's 10 waits of 5ms: only a
        # sample such a stall overlaps may miss. Timed from before the
        # truncate to after the write, the whole empty span; and the writer
        # is stopped between rewrites, not killed, so a stall still under
        # way at the last sample is logged too (#270).
        rp = os.path.join(sessdir, "%d.json" % pa)
        body = open(rp).read()
        stalls = os.path.join(tmp, "stalls")
        w = subprocess.Popen([sys.executable, "-c",
            "import os,sys,time\n"
            "p,b,s=sys.argv[1],sys.argv[2].encode(),sys.argv[3]\n"
            "while not os.path.exists(s+'.stop'):\n"
            "    t=time.monotonic(); fd=os.open(p,os.O_WRONLY|os.O_TRUNC)\n"
            "    time.sleep(0.005)\n"
            "    os.write(fd,b); u=time.monotonic(); os.close(fd)\n"
            "    if u-t>0.045: open(s,'a').write('%f %f\\n'%(t,u))\n"
            "    time.sleep(0.025)\n", rp, body, stalls])
        trace = os.path.join(tmp, "trace")
        dbg = dict(os.environ, DCH_DEBUG=trace)
        got = []
        try:
            for _ in range(60):
                t0 = time.monotonic()
                g = field(a, "claude_session_id", dbg)
                got.append((g, t0, time.monotonic()))
        finally:
            open(stalls + ".stop", "w").close()
            try:
                w.wait(timeout=30)
            except subprocess.TimeoutExpired:
                w.kill()
                w.wait()
            record(pa, s1)	# killed mid-write, it may have left it empty
        try:
            st = [tuple(map(float, l.split())) for l in open(stalls)]
        except OSError:
            st = []
        miss = [(t0, t1) for g, t0, t1 in got if g != s1]
        stalled = [any(t < t1 and u > t0 for t, u in st) for t0, t1 in miss]
        check("record rewritten in place: no sample misses (%d of 60, %d "
              "beside a writer stalled past the re-reads)"
              % (len(miss), sum(stalled)), all(stalled))
        def traced(what):
            try:
                return open(trace).read().count(what)
            except OSError:
                return 0
        rereads = traced("empty, read again")
        check("a live pid's empty record is read again (%d times)" % rereads,
              rereads > 0)

        # --- an empty record that stays empty (#253) ----------------------
        # a Claude killed between its truncate and its write: no wait for
        # it, or every scan of the dir pays it for ever (10 waits of 5ms per
        # dir scan, two scans per --ls-json: 100ms; the bound leaves room
        # for load)
        # ... nor once its pid is reused: the live process started after
        # the record's last write is not its Claude (#274, QA 1.60.0
        # LOW-X14; base: 20 re-reads, +100ms)
        dead = subprocess.Popen(["/usr/bin/true"])
        dead.wait()
        reused = subprocess.Popen(["/bin/sleep", "60"])
        stale = [os.path.join(sessdir, "%d.json" % dead.pid),
                 os.path.join(sessdir, "stale.json"),
                 os.path.join(sessdir, "%d.json" % reused.pid)]

        def fastest():
            best = None
            for _ in range(10):
                t0 = time.perf_counter()
                rows(dbg)
                t = time.perf_counter() - t0
                best = t if best is None else min(best, t)
            return best
        clean = fastest()
        for f in stale:
            open(f, "w").close()
        old = time.time() - 600
        os.utime(stale[2], (old, old))
        open(trace, "w").close()
        slow = fastest()
        waited = traced("read again")
        for f in stale:
            os.unlink(f)
        reused.kill()
        reused.wait()
        check("empty dead-pid, non-pid and reused-pid records: no re-read "
              "(%d)" % waited, waited == 0)
        # the wait is 100ms of sleeps; ASan's noise is as large, so there the
        # "read again" count above (0 vs 20 on the base) is the proof
        check("... and no wait: fastest of 10 %.0fms vs %.0fms clean"
              % (slow * 1000, clean * 1000),
              bool(no_budget) or slow - clean < 0.06)

        # --- CLAUDE_CONFIG_DIR is honoured --------------------------------
        e = "tt-cfg"
        alt = os.path.join(tmp, "altcfg")
        os.makedirs(os.path.join(alt, "sessions"))
        pe = spawn(e, "/bin/sleep", "120")
        s3 = "bbbbbbbb-cccc-dddd-eeee-ffffffffffff"
        record(pe, s3, where=os.path.join(alt, "sessions"))
        t3 = transcript(s3, top=os.path.join(alt, "projects"))
        env = dict(os.environ, CLAUDE_CONFIG_DIR=alt)
        check("CLAUDE_CONFIG_DIR: record and transcript under it",
              field(e, "claude_session_id", env) == s3
              and field(e, "transcript_path", env) == t3)

        # --- exit with the record left behind (a SIGKILLed Claude) --------
        run("--respawn", a)
        os.kill(pa, signal.SIGKILL)
        until(lambda: rows().get(a, {}).get("state") is not None and
              child(a) is None)
        check("program exited, its record left behind: both null",
              os.path.exists(os.path.join(sessdir, "%d.json" % pa))
              and a in rows()
              and field(a, "claude_session_id") is None
              and field(a, "transcript_path") is None)

        # --- budget: the scan stays cheap ---------------------------------
        if not no_budget:
            # fastest of 20: a sleep slows every call, load only some (#154)
            def took():
                t0 = time.perf_counter()
                rows()
                return time.perf_counter() - t0
            check("--ls-json with records: fastest of 20 calls < 100ms",
                  min(took() for _ in range(20)) < 0.1)
    finally:
        for n in names:
            run("-k", n)
        shutil.rmtree(tmp, ignore_errors=True)
    return 1 if fails[0] else 0


if __name__ == "__main__":
    sys.exit(main())
