"""dch --tail <session> --shell <id> --json and --agent <id> --json (#969):
the end of what a Claude's shell or Monitor wrote and of a subagent's
transcript, here and over a loopback dch serve.

The "Claude" is a python that starts what a control folder names, as in
transcript_test.py; the transcripts are written here. The last 64 KiB and
where they begin; bytes that are no text; an id that is not listed, has ended
or is another session's; links, a second name and another file in the place
of each of the three files, also swapped in between the check and the open
(DCH_TEST_READ_STOP stops dch there). Then ctl: the same answers, the refused
requests, the log, and the client with an older host.

Run:  python3 tests/tail_test.py        (uses ./dch)
"""
import isolate  # noqa: F401  first (#930)
import shlex
import statistics
import serve_lib as lib
from serve_lib import *
from remote_client_test import Fake

KIB64 = 65536
FFFD = "\ufffd"
SIDA = "96996996-9969-4969-8969-969969969969"
SIDB = "96996996-9969-4969-8969-969969969970"
SIDC = "96996996-9969-4969-8969-969969969971"
SIDD = "96996996-9969-4969-8969-969969969972"
# "@": the session
BAD = [["@"], ["@", "--json"], ["@", "--shell", "--json"],
       ["@", "--shell", "bsh1"], ["@", "--agent", "aRUN"],
       ["@", "--shell", "--agent", "--json"], ["@", "bsh1", "--json"],
       ["@", "--json", "--shell"],
       ["@", "--shell", "bsh1", "--agent", "aRUN", "--json"],
       ["@", "--shell", "bsh1", "--shell", "bsh1", "--json"],
       ["@", "--agent", "aRUN", "--agent", "aRUN", "--json"],
       ["@", "--shell", "bsh1", "--json", "--json"],
       ["@", "--json", "--shell", "bsh1", "--json"],
       ["@", "--shell", "bsh1", "x", "--json"],
       ["@", "--shell", "bsh1", "--all", "--json"],
       ["@", "--shell", "bsh1", "-f", "--json"],
       ["@", "--", "--shell", "bsh1", "--json"],
       ["--shell", "bsh1", "@", "--json"]] + [
       ["@", v, x, "--json"] for v in ("--shell", "--agent") for x in (
           "", "-bsh1", "a/b", "../bsh1", "/etc/passwd", "a:b", "a b", "a\tb",
           "\u20ac", "x" * 64)]


def main():
    L = lib.setup()
    tmp, env, benv, check, ts, serve, stop, text, ctl1 = (
        L[k] for k in ("tmp", "env", "benv", "check", "ts", "serve", "stop",
                       "text", "ctl1"))
    home = env["HOME"]
    # a link, as /tmp is one on a Mac: this one of the path is followed
    cdir, clink = os.path.join(tmp, "cc"), os.path.join(tmp, "cclink")
    os.mkdir(cdir)
    os.symlink(cdir, clink)
    cenv = dict(env, CLAUDE_CODE_TMPDIR=clink)
    projects = os.path.join(home, ".claude", "projects")
    sessd = os.path.join(home, ".claude", "sessions")
    for d in (projects, sessd):
        os.makedirs(d)
    mlog = os.path.join(tmp, "mon.log")
    now = int(time.time())
    pids = []

    def dch(*a, e=env, timeout=30):
        return subprocess.run([DCH] + list(a), env=e, text=True,
                              capture_output=True, timeout=timeout)

    def until(fn, secs=20):
        end = time.time() + secs
        while time.time() < end and not fn():
            time.sleep(0.05)
        return fn()

    def answer(r):
        try:
            o = json.loads(r.stdout)
        except ValueError:
            return {"bad": (r.returncode, r.stdout[:200], r.stderr)}
        if r.stdout.count("\n") != 1 or r.stderr or \
                r.returncode != (0 if o.get("ok") else 1):
            return {"bad": (r.returncode, o, r.stderr)}
        return o

    def get(kind, i, s="tl"):
        return answer(dch("--tail", s, "--" + kind, i, "--json"))

    def ok(what, kind, i, want, cut=False, path=None, s="tl"):
        o = get(kind, i, s)
        check("%s: its text, cut %s" % (what, cut), o.get("ok") is True and
              o["text"] == want and o["cut"] is cut and
              (path is None or o["path"] == path), repr(o)[:400])
        return o

    msgs = set()

    def no(what, kind, i, code="not_found", s="tl"):
        o = get(kind, i, s)
        check("%s: %s" % (what, code), sorted(o) ==
              ["code", "message", "ok", "schema"] and o["schema"] == 1 and
              o["ok"] is False and o["code"] == code and o["message"],
              repr(o)[:400])
        if code == "not_found":
            msgs.add(o.get("message"))
        return o

    def iso(t):
        return time.strftime("%Y-%m-%dT%H:%M:%S.000Z", time.gmtime(t))

    def jl(o):
        return json.dumps(o, separators=(",", ":")) + "\n"

    def pstart(pid):
        return subprocess.run(
            ["/bin/ps", "-o", "lstart=", "-p", str(pid)], text=True,
            capture_output=True, env={"LC_ALL": "C", "TZ": "UTC"}
        ).stdout.strip()

    def row(s="tl"):
        try:
            return {r["name"]: r for r in json.loads(
                dch("--ls-json").stdout)}.get(s, {})
        except ValueError:
            return {}

    def listed(key, s="tl"):
        return [x["id"] for x in row(s).get(key) or []]

    class Claude:
        def __init__(self, name, sid, start=None):
            self.name, self.sid = name, sid
            self.ctl = os.path.join(tmp, name + ".ctl")
            os.mkdir(self.ctl)
            dch("--spawn", name, "--size", "100x30", "--", sys.executable,
                "-c",
                "import json,os,subprocess as sp,sys,time\n"
                "c,seen=sys.argv[1],set()\n"
                "while True:\n"
                "    for f in sorted(os.listdir(c)):\n"
                "        if f.endswith('.json') and f not in seen:\n"
                "            seen.add(f); j=json.load(open(c+'/'+f))\n"
                "            p=sp.Popen(j['argv'],stdout=open(j['out'],'ab'),"
                "stdin=sp.DEVNULL,stderr=sp.DEVNULL)\n"
                "            open(c+'/'+f[:-5]+'.t','w').write(str(p.pid))\n"
                "            os.rename(c+'/'+f[:-5]+'.t',c+'/'+f[:-5]+'.pid')\n"
                "    time.sleep(0.05)\n", self.ctl, e=cenv)
            pid = json.loads(dch("--cmd", name).stdout)["pid"]
            with open(os.path.join(sessd, "%d.json" % pid), "w") as f:
                json.dump({"pid": pid, "sessionId": sid, "cwd": tmp,
                           "procStart": pstart(pid), "version": "2.1.0",
                           "kind": "interactive", "status": "idle",
                           "statusUpdatedAt": 1}, f)
            self.tasks = os.path.join(cdir, "claude-%d" % os.getuid(),
                                      "-tmp-proj", start or sid, "tasks")
            self.tp = os.path.join(projects, "-tmp-proj", sid + ".jsonl")
            self.sub = os.path.join(projects, "-tmp-proj", sid, "subagents")
            os.makedirs(self.tasks)
            os.makedirs(self.sub)
            open(self.tp, "w").close()

        def out(self, i):
            return os.path.join(self.tasks, i + ".output")

        def shell(self, i, cmd="sleep 600", out=None):
            """Claude Code's wrapper, fd 1 on the .output (or out)."""
            p = os.path.join(self.ctl, i)
            with open(p + ".tmp", "w") as f:
                json.dump({"out": out or self.out(i), "argv": [
                    "/bin/sh", "-c", "true && eval " + shlex.quote(cmd) +
                    " < /dev/null && pwd -P >| /dev/null"]}, f)
            os.rename(p + ".tmp", p + ".json")
            until(lambda: os.path.exists(p + ".pid"))
            with open(p + ".pid") as f:
                pid = int(f.read())
            until(lambda: subprocess.run(["/usr/bin/pgrep", "-P", str(pid)],
                                         capture_output=True).stdout)
            pids.append(pid)
            return pid

        def monitor(self, i, cmd, shown=True):
            """A child in the wrapper whose stdout is no .output, and the
            call and result in the transcript that name it."""
            pid = self.shell("m" + i, cmd, out=mlog)
            t = calendar.timegm(time.strptime(pstart(pid),
                                              "%a %b %d %H:%M:%S %Y"))
            with open(self.tp, "a") as f:
                f.write(jl({"type": "assistant", "timestamp": iso(t),
                            "message": {"role": "assistant", "content": [
                                {"type": "tool_use", "id": "toolu_" + i,
                                 "name": "Monitor",
                                 "input": {"command": cmd}}]}}))
                f.write(jl({"type": "user", "timestamp": iso(t),
                            "message": {"role": "user", "content": [
                                {"type": "tool_result",
                                 "tool_use_id": "toolu_" + i, "content":
                                 "Monitor started (task %s, timeout "
                                 "300000ms)." % i}]}}))
            if shown:
                put(self.out(i), b"mon " + i.encode() + b"\n")

        def agent(self, i, data=None, fin=None):
            """A subagent's meta and transcript: running, or ended at fin."""
            mp = os.path.join(self.sub, "agent-%s.meta.json" % i)
            m = {"agentType": "Explore", "description": "d " + i,
                 "toolUseId": "toolu_" + i}
            if fin:
                m["finished"] = True
            with open(mp, "w") as f:
                json.dump(m, f)
            if fin:
                os.utime(mp, (fin, fin))
            return put(self.jsonl(i), first(i) if data is None else data)

        def jsonl(self, i):
            return os.path.join(self.sub, "agent-%s.jsonl" % i)

    def first(i):
        return jl({"type": "user", "isSidechain": True, "agentId": i,
                   "timestamp": iso(now)}).encode()

    def put(p, data):
        """data in the file p, the same file if it is there."""
        os.makedirs(os.path.dirname(p), exist_ok=True)
        with open(p, "wb") as f:
            f.write(data)
        return p

    try:
        a, b = Claude("tl", SIDA), Claude("tl2", SIDB)
        a.shell("bsh1")
        b.shell("bshB")
        a.monitor("bmon1", "sleep 600; echo one")
        a.agent("aRUN")
        b.agent("aOTHER")
        a.agent("aOLD", fin=now - 1800)
        a.agent("aDONE", fin=now - 30)
        a.agent("aBG", first("aBG") + jl({
            "type": "user", "isSidechain": True, "agentId": "aBG",
            "timestamp": iso(now + 2), "message": {
                "role": "user", "content": [{
                    "type": "tool_result", "tool_use_id": "toolu_b",
                    "content": "running"}]},
            "toolUseResult": {"backgroundTaskId": "bsh1"}}).encode(),
            fin=now - 1800)
        sh, ag = sorted(listed("shells")), sorted(listed("subagents"))
        check("the fakes are listed", sh == ["bmon1", "bsh1"] and
              ag == ["aBG", "aDONE", "aRUN"] and
              listed("shells", "tl2") == ["bshB"] and
              listed("subagents", "tl2") == ["aOTHER"], (sh, ag, row("tl2")))

        # --- the three kinds of file ---------------------------------------
        put(a.out("bsh1"), b"one\ntwo\n")
        o = ok("a shell", "shell", "bsh1", "one\ntwo\n", path=a.out("bsh1"))
        st = os.stat(a.out("bsh1"))
        check("the answer's keys, size and mtime", list(o) == [
            "schema", "ok", "path", "size", "mtime", "cut", "text"] and
            (o["schema"], o["size"], o["mtime"]) ==
            (1, 8, int(st.st_mtime)), o)
        check("--json before --shell", answer(dch(
            "--tail", "tl", "--json", "--shell", "bsh1")).get("ok") is True)
        ok("a Monitor", "shell", "bmon1", "mon bmon1\n",
           path=a.out("bmon1"))
        ok("a subagent", "agent", "aRUN", first("aRUN").decode(),
           path=a.jsonl("aRUN"))
        ok("a subagent that ended just now", "agent", "aDONE",
           first("aDONE").decode())
        check("a subagent that ended long ago and owns a live shell",
              get("agent", "aBG").get("ok") is True, get("agent", "aBG"))
        ok("another session's shell, from there", "shell", "bshB", "",
           s="tl2")

        # --- the last 64 KiB ------------------------------------------------
        line = b"0123456789abcde\n"
        full = line * (KIB64 // 16)
        eur = "\u20ac".encode()

        def ends(what, data, want, cut=False):
            for kind, i, p in (("shell", "bsh1", a.out("bsh1")),
                               ("shell", "bmon1", a.out("bmon1")),
                               ("agent", "aRUN", a.jsonl("aRUN"))):
                put(p, data)
                o = get(kind, i)
                check("%s, %s: %d characters, cut %s" % (i, what, len(want),
                                                         cut),
                      o.get("ok") is True and o["text"] == want and
                      o["cut"] is cut and o["size"] == len(data),
                      repr(o)[:300])
        ends("empty", b"", "")
        ends("an unfinished last line", b"a\nb", "a\nb")
        ends("64 KiB", full, full.decode())
        ends("64 KiB without a line end", b"x" * KIB64, "x" * KIB64)
        ends("one byte more", b"y" + full, full[16:].decode(), True)
        ends("more, an unfinished last line", b"y" * 9 + full + b"z",
             full[16:].decode() + "z", True)
        ends("one long line", b"y" * 9 + b"x" * KIB64, "x" * KIB64, True)
        ends("one long line and its end", b"y" * 9 + b"x" * (KIB64 - 1) +
             b"\n", "x" * (KIB64 - 1) + "\n", True)
        for c in ("\u00e9", "\u20ac", "\U0001f600"):
            u = c.encode()
            for k in range(1, len(u)):
                ends("a character of %d bytes, %d of them before the 64 KiB"
                     % (len(u), k), b"y" + u + b"x" * (KIB64 - len(u) + k),
                     "x" * (KIB64 - len(u) + k), True)
        ends("a whole character first", b"y" + eur + b"x" * (KIB64 - 3),
             "\u20ac" + "x" * (KIB64 - 3), True)
        ends("a character cut at the end", b"ab" + eur[:2], "ab" + 2 * FFFD)
        ends("no UTF-8", b"a\xff\xc3(\xed\xa0\x80\xe2\x82\xacz",
             "a" + FFFD * 2 + "(" + FFFD * 3 + "\u20acz")
        ends("a NUL", b"a\0\0b\n", "a" + FFFD * 2 + "b\n")
        ends("64 KiB of NUL", b"\0" * KIB64, FFFD * KIB64)
        ends("more bad bytes", b"\x80" * (KIB64 + 1), FFFD * (KIB64 - 3),
             True)
        ends("escapes", b"\x1b[31m\"\\\r\n", "\x1b[31m\"\\\r\n")
        put(a.out("bsh1"), b"\x1b]0;t\x07\xc2\x9bx")
        r = dch("--tail", "tl", "--shell", "bsh1", "--json").stdout
        check("escape sequences come as \\u001b", '"\\u001b]0;t\\u0007'
              '\\u009bx"' in r and "\x1b" not in r, r)
        put(a.out("bsh1"), b"a\n")
        ok("before it grows", "shell", "bsh1", "a\n")
        with open(a.out("bsh1"), "ab") as f:
            f.write(b"b\n")
        ok("...and after", "shell", "bsh1", "a\nb\n")
        put(a.jsonl("aRUN"), first("aRUN"))

        # --- ids ------------------------------------------------------------
        put(a.out("nolist"), b"secret\n")
        no("a file no shell writes to", "shell", "nolist")
        no("another session's shell", "shell", "bshB")
        no("another session's subagent", "agent", "aOTHER")
        no("a subagent as a shell", "shell", "aRUN")
        no("a shell as a subagent", "agent", "bsh1")
        no("a subagent that ended long ago", "agent", "aOLD")
        put(a.jsonl("aNOMETA"), b"{}\n")
        no("a transcript without its meta", "agent", "aNOMETA")
        no("..", "shell", "..")
        no("...of a subagent", "agent", "..")
        no("63 characters", "shell", "x" * 63)
        no("a Monitor whose .output is not there", "shell", "bmonN")
        a.monitor("bmonN", "sleep 600; echo none", shown=False)
        check("...which is listed", "bmonN" in listed("shells"))
        no("...it still says the same", "shell", "bmonN")
        pid = a.shell("bshE")
        put(a.out("bshE"), b"end\n")
        ok("a shell before its end", "shell", "bshE", "end\n")
        dch("--stop-shell", "tl", "bshE", "--json")
        until(lambda: "bshE" not in listed("shells"))
        no("...and after", "shell", "bshE")
        a.shell("bshD")
        os.unlink(a.out("bshD"))
        no("a shell whose output is deleted", "shell", "bshD")

        # --- no other file --------------------------------------------------
        secret = put(os.path.join(tmp, "secret"), b"secret\n")
        # one whose name ends as a Monitor's does
        far = put(os.path.join(tmp, "far", SIDA, "tasks", "bmon1.output"),
                  b"secret\n")
        fars = put(os.path.join(tmp, "far", SIDA, "subagents",
                                "agent-aRUN.jsonl"), b"secret\n")

        class Aside:
            """The path p moved away, back at the end."""
            def __init__(self, p):
                self.p = p

            def __enter__(self):
                os.rename(self.p, self.p + ".was")
                return self.p

            def __exit__(self, *_):
                if os.path.lexists(self.p):
                    os.unlink(self.p)
                os.rename(self.p + ".was", self.p)

        files = (("a shell's output", "shell", "bsh1", a.out("bsh1")),
                 ("a Monitor's output", "shell", "bmon1", a.out("bmon1")),
                 ("a subagent's transcript", "agent", "aRUN",
                  a.jsonl("aRUN")))
        # a Mac's kernel may name an open file by its newest link: one that
        # ends the same way keeps the shell listed. Once that link is gone
        # macOS 26 names it no more, 27 does: so a shell of its own
        a.shell("bshL")
        put(a.out("bshL"), b"links\n")
        for what, kind, i, p in (("a shell's output", "shell", "bshL",
                                  a.out("bshL")),) + files[1:]:
            two = os.path.join(tmp, "two", SIDA, "tasks", os.path.basename(p))
            os.makedirs(os.path.dirname(two), exist_ok=True)
            os.link(p, two)
            no("%s with two links" % what, kind, i, "not_regular")
            os.unlink(two)
            j = get(kind, i)
            check("...one again: its text", j.get("ok") is True or
                  (i == "bshL" and sys.platform == "darwin" and
                   j.get("code") == "not_found"), j)
        dch("--stop-shell", "tl", "bshL", "--json")
        until(lambda: "bshL" not in listed("shells"))
        # --- a Claude that switched its conversation (#988): its files stay
        # in the folder of the one it started as
        c = Claude("tl3", SIDC, start=SIDD)
        c.monitor("bmonC", "sleep 600; echo sw")
        ok("switched, a Monitor alone", "shell", "bmonC", "mon bmonC\n",
           path=c.out("bmonC"), s="tl3")
        c.shell("bshC")
        put(c.out("bshC"), b"sw\n")
        ok("switched, a shell", "shell", "bshC", "sw\n",
           path=c.out("bshC"), s="tl3")
        ok("switched, a Monitor beside it", "shell", "bmonC", "mon bmonC\n",
           path=c.out("bmonC"), s="tl3")
        put(c.out("nolist"), b"secret\n")
        no("switched, a file no shell writes to", "shell", "nolist", s="tl3")
        c.agent("aBGC", first("aBGC") + jl({
            "type": "user", "isSidechain": True, "agentId": "aBGC",
            "timestamp": iso(now + 2), "message": {
                "role": "user", "content": [{
                    "type": "tool_result", "tool_use_id": "toolu_b",
                    "content": "running"}]},
            "toolUseResult": {"backgroundTaskId": "bshC"}}).encode(),
            fin=now - 1800)
        check("switched, a subagent that ended long ago and owns the shell",
              get("agent", "aBGC", "tl3").get("ok") is True,
              get("agent", "aBGC", "tl3"))
        with Aside(c.out("bmonC")) as p:
            os.symlink(secret, p)
            no("switched, a Monitor's output, a link", "shell", "bmonC",
               "not_regular", s="tl3")
            os.unlink(p)
        dch("-k", "tl3")

        with Aside(a.out("bmon1")) as p:
            os.symlink(secret, p)
            no("a Monitor's output, a link", "shell", "bmon1", "not_regular")
            os.unlink(p)
            os.symlink(far, p)
            no("...to a file of the same last names", "shell", "bmon1",
               "not_regular")
            os.unlink(p)
            os.symlink(a.out("bsh1"), p)
            no("...to another shell's", "shell", "bmon1", "not_regular")
            os.unlink(p)
            os.symlink("/none", p)
            no("...to nothing", "shell", "bmon1", "not_regular")
            os.unlink(p)
            os.mkfifo(p)
            no("a Monitor's output, a fifo", "shell", "bmon1", "not_regular")
        with Aside(a.jsonl("aRUN")) as p:
            os.symlink(secret, p)
            no("a subagent's transcript, a link", "agent", "aRUN",
               "not_regular")
            os.unlink(p)
            os.symlink(fars, p)
            no("...to a file of the same last names", "agent", "aRUN",
               "not_regular")
        with Aside(a.sub) as p:
            os.symlink(os.path.dirname(fars), p)
            shutil.copy(os.path.join(p + ".was", "agent-aRUN.meta.json"),
                        os.path.dirname(fars))
            check("the subagents folder, a link: listed",
                  "aRUN" in listed("subagents"))
            no("...and not shown", "agent", "aRUN", "not_regular")
        with Aside(a.tasks) as p:
            os.symlink(os.path.dirname(far), p)
            no("a Monitor's folder, a link to one of the same last names",
               "shell", "bmon1", "not_regular")
        if os.getuid():
            os.chmod(a.jsonl("aRUN"), 0)
            no("a transcript one may not read", "agent", "aRUN",
               "no_permission")
            os.chmod(a.jsonl("aRUN"), 0o600)

        # --- swapped between the check and the open --------------------------
        def swapped(what, fn, code, kind, i, p):
            q = subprocess.Popen([DCH, "--tail", "tl", "--" + kind, i,
                                  "--json"], text=True,
                                 env=dict(env, DCH_TEST_READ_STOP="1"),
                                 stdout=subprocess.PIPE,
                                 stderr=subprocess.PIPE)
            _, s = os.waitpid(q.pid, os.WUNTRACED)
            stopped = os.WIFSTOPPED(s)
            if stopped:
                os.rename(p, p + ".was")
                fn(p)
                os.kill(q.pid, signal.SIGCONT)
            try:
                o, e = q.communicate(timeout=10)
            except subprocess.TimeoutExpired:
                q.kill()
                o, e = "", "it waits"
                q.communicate()
            if stopped:
                if os.path.lexists(p):
                    (shutil.rmtree if os.path.isdir(p) and
                     not os.path.islink(p) else os.unlink)(p)
                os.rename(p + ".was", p)
            j = json.loads(o or "{}")
            check("swapped, %s: %s" % (what, code), stopped and
                  j.get("code") == code and "secret" not in o,
                  (stopped, o[:300], e))
        for what, kind, i, p in files:
            swapped("%s for a link" % what, lambda p: os.symlink(secret, p),
                    "not_regular", kind, i, p)
            swapped("%s for a link to itself" % what,
                    lambda p: os.symlink(p + ".was", p), "not_regular", kind,
                    i, p)
            swapped("%s for a second name" % what,
                    lambda p: os.link(secret, p), "not_regular", kind, i, p)
            swapped("%s for a fifo" % what, os.mkfifo, "not_regular", kind,
                    i, p)
            swapped("%s gone" % what, lambda p: None, "not_found", kind, i, p)
        swapped("a shell's output for another file",
                lambda p: put(p, b"secret\n"), "not_regular", "shell",
                "bsh1", a.out("bsh1"))
        fb = put(os.path.join(os.path.dirname(far), "bsh1.output"),
                 b"secret\n")
        check("(the folder it is swapped for)", os.path.exists(fb))
        for what, kind, i, d, to in (
                ("a shell's", "shell", "bsh1", a.tasks, far),
                ("a Monitor's", "shell", "bmon1", a.tasks, far),
                ("a subagent's", "agent", "aRUN", a.sub, fars)):
            swapped("%s folder for a link" % what,
                    lambda p, to=to: os.symlink(os.path.dirname(to), p),
                    "not_regular", kind, i, d)
        for what, kind, i, p in files:
            check("%s, all put back: its text" % what,
                  get(kind, i).get("ok") is True, get(kind, i))

        # --- more subagents than the 64 that are listed ---------------------
        many = ["aM%02d" % k for k in range(70)]
        for i in many:
            b.agent(i)
        li = listed("subagents", "tl2")
        codes = {i: get("agent", i, "tl2").get("code", "ok") for i in many}
        check("of 71 subagents the 64 listed open, the others: not_found",
              len(li) == 64 and codes == {
                  i: "ok" if i in li else "not_found" for i in many},
              (len(li), codes))

        # --- sessions without a Claude --------------------------------------
        no("no such session", "shell", "bsh1", "no_session", "gone")
        no("...for a subagent", "agent", "aRUN", "no_session", "gone")
        r = dch("--tail", "zz:gone", "--shell", "bsh1", "--json")
        check("a host nobody knows: no_session, as --read-file",
              r.returncode == 1 and
              json.loads(r.stdout or "{}").get("code") == "no_session", r)
        dch("--spawn", "pl", "--size", "100x30", "--", "sleep", "600")
        no("a plain session: a shell", "shell", "bsh1", s="pl")
        no("...a subagent", "agent", "aRUN", s="pl")
        fbin = os.path.join(tmp, "bin")
        os.makedirs(fbin)
        c = subprocess.run(["cc", "-o", os.path.join(fbin, "codex"),
                            os.path.join(HERE, "fake_codex.c")],
                           capture_output=True, text=True)
        check("the fake Codex builds", c.returncode == 0, c.stderr)
        xenv = dict(env, PATH=fbin + ":" + env["PATH"], FAKE_CODEX_TUI="",
                    CODEX_HOME=os.path.join(home, ".codex"))
        dch("--spawn", "cx", "--size", "100x30", "--", "codex", e=xenv)
        no("a Codex session: a shell", "shell", "bsh1", s="cx")
        no("...a subagent", "agent", "aRUN", s="cx")
        check("not_found says one thing, whatever the reason",
              len(msgs) == 1, msgs)

        # --- wrong words -----------------------------------------------------
        for w in BAD:
            r = dch("--tail", *[x.replace("@", "tl") for x in w])
            check("usage: %s" % " ".join(map(repr, w))[:60],
                  r.returncode == 1 and not r.stdout and
                  r.stderr == "dch: usage: dch --tail <session> --shell <id> "
                  "| --agent <id> --json\n", r)

        # --- the time of one call --------------------------------------------
        for what, kind, i in (("a shell", "shell", "bsh1"),
                              ("a Monitor", "shell", "bmon1"),
                              ("a subagent", "agent", "aRUN")):
            ms = []
            for _ in range(20):
                t = time.perf_counter()
                get(kind, i)
                ms.append((time.perf_counter() - t) * 1000)
            print("  time %s: median %.1f ms" % (what, statistics.median(ms)))

        # --- over ctl --------------------------------------------------------
        ts()
        p, port, log = serve(e=dict(benv, DCH_TEST_READ_STOP="1"))
        check("the first log line lists ctl-tail", "ctl-say-stdin, ctl-stdin, ctl-tail, "
              "ctl-tell, watch" in text(log), text(log))

        def wire(*w):
            return ctl1(port, ["--tail"] + list(w))
        put(a.out("bsh1"), b"hello\x1b\n")
        put(a.jsonl("aRUN"), first("aRUN") + b"hello\n")
        for kind, i, want in (("--shell", "bsh1", "hello\x1b\n"),
                              ("--shell", "bmon1", None),
                              ("--agent", "aRUN",
                               first("aRUN").decode() + "hello\n")):
            got = wire("tl", kind, i, "--json")
            j = json.loads(got[3]) if got[0] == "ran" else {}
            check("ctl: %s %s, without --allow-create" % (kind, i), got[:3] ==
                  ("ran", 0, None) and j["ok"] is True and
                  want in (None, j["text"]), got)
        for w, code in ((("tl", "--shell", "none"), "not_found"),
                        (("tl", "--agent", "bsh1"), "not_found"),
                        (("gone", "--agent", "aRUN"), "no_session")):
            got = wire(*w, "--json")
            check("ctl: %s: %s, exit 1" % (" ".join(w), code), got[:3] ==
                  ("ran", 1, None) and json.loads(got[3])["code"] == code,
                  got)
        ran = text(log).count("(pid")
        for w in BAD + [["q:tl", "--shell", "bsh1", "--json"],
                        ["127.0.0.1:tl", "--agent", "aRUN", "--json"]]:
            w = [x.replace("@", "tl") for x in w]
            got = wire(*w)
            check("ctl refuses %s" % " ".join(map(repr, w))[:60],
                  got[0] == "refused" and
                  got[1] != "--tail is not allowed", got)
        check("...and none of them ran", text(log).count("(pid") == ran,
              text(log)[-500:])
        check("the log has no text and no path", "hello" not in text(log) and
              ".output" not in text(log) and ".jsonl" not in text(log),
              text(log)[-800:])

        # --- the client ------------------------------------------------------
        H = ["--hosts", "q=127.0.0.1:%d" % port]
        for how, w in (("--host", ["--host", "q", "--tail", "tl"]),
                       ("host:name", ["--tail", "q:tl"])):
            o = answer(dch(*H, *w, "--shell", "bsh1", "--json"))
            check("client by %s: the shell" % how,
                  o.get("text") == "hello\x1b\n", o)
            o = answer(dch(*H, *w, "--json", "--agent", "aRUN"))
            check("client by %s: the subagent" % how, o.get("ok") is True, o)
            o = answer(dch(*H, *w, "--agent", "none", "--json"))
            check("client by %s: a refusal, exit 1" % how,
                  o.get("code") == "not_found", o)
        check("--hosts and a local name: this host's", answer(dch(
            *H, "--tail", "tl", "--shell", "bsh1", "--json")).get("ok")
            is True)
        stop(p)
        ops = ["ctl", "ctl-cancel", "ctl-files", "ctl-interrupt",
               "ctl-manage", "ctl-put", "ctl-revive-model", "ctl-say-stdin",
               "ctl-stdin", "ctl-tail",
               "ctl-tell", "watch", "xray", "xray-recent"]
        f = Fake("ctllist", ops=ops)
        H = ["--hosts", "q=127.0.0.1:%d" % f.port]
        dch(*H, "--tail", "q:x", "--shell", "b1", "--json")
        check("client: sent as typed, the host off",
              [json.loads(x) for x in f.bodies] ==
              [{"argv": ["--tail", "x", "--shell", "b1", "--json"]}],
              f.bodies)
        f.bodies.clear()
        r = dch(*H, "--host", "q", "--tail", "x", "--shell", "a/b", "--json")
        check("client: a bad id is refused here, nothing sent",
              r.returncode == 1 and r.stderr and not f.bodies, (r, f.bodies))
        f.close()
        # 1.309.0 has ctl-files and no --tail
        f = Fake("ctllist", ops=[x for x in ops if x != "ctl-tail"])
        H = ["--hosts", "q=127.0.0.1:%d" % f.port]
        for w in (["--host", "q", "--tail", "x"], ["--tail", "q:x"]):
            r = dch(*H, *w, "--agent", "a1", "--json")
            check("client: an older host: exit 6, nothing sent (%s)" % w[0],
                  r.returncode == 6 and not f.bodies and not r.stdout and
                  r.stderr == "dch: q: does not support --tail (needs "
                  "dch serve 1.310.0+)\n", (r, f.bodies))
        f.close()
    finally:
        for pid in pids:
            for q in subprocess.run(["/usr/bin/pgrep", "-P", str(pid)],
                                    capture_output=True, text=True
                                    ).stdout.split() + [pid]:
                try:
                    os.kill(int(q), signal.SIGKILL)
                except OSError:
                    pass
        lib.cleanup(L)
    lib.verdict(L)


if __name__ == "__main__":
    main()
