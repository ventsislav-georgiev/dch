#!/usr/bin/env python3
"""`dch --xray --requests --json` on this host (#852): one resident reader,
asks on stdin, answers on stdout, on a fake Claude and a fixture transcript.

  - each answer is the one-shot's stdout, line for line, byte for byte,
    wrapped as {"req":N,"line":...}, then {"req":N,"exit":0,"why":null}:
    the snapshot, --tasks, --memory, --schedules, --questions
  - a warm ask (kept answer, no fork) within 3 ms times a slack (as
    xray_perf_test.py's), --perf's line on it
  - an append to the transcript: the next answer is the new one-shot's
  - #869: --schedules after appends reads the new tail in the reader (well
    under a cold ask's ms), the one-shot's answer; a truncation, an in-place
    rewrite or a replaced file: a fresh read, the one-shot's answer;
    #877 (NIT-XI110): a truncate past the 4 KiB head regrown past the kept
    offset too, and an append after it still read in the reader
  - XI106: --schedules follows the clock (a cron expiring while warm) and
    the durable file (rewritten, lastFiredAt) as the one-shot does
  - XI107: a kept snapshot's other_projects after its 10 s
  - XI108: a same-size rewrite in the same second (ns mtime)
  - a bad ask: refused with its id, the loop goes on
  - end of stdin: exit 0

Run:  python3 tests/xray_requests_local_test.py   (uses ./dch; run.sh isolates)
"""
import isolate  # noqa: F401  first (#930)
import json, os, select, shutil, subprocess, sys, time

from xray_cli_lib import *  # noqa: E402,F401,F403
from xray_perf_test import slack, ts  # noqa: E402

NOW = int(time.time())


class Reader:
    def __init__(self):
        self.p = subprocess.Popen([DCH, "--xray", "--requests", "--json"],
                                  stdin=subprocess.PIPE,
                                  stdout=subprocess.PIPE, env=ENV)
        self.buf = b""
        self.ready = self.line(10)

    def line(self, secs=20):
        end = time.time() + secs
        while b"\n" not in self.buf and time.time() < end:
            r, _, _ = select.select([self.p.stdout], [], [], 0.5)
            if r:
                d = os.read(self.p.stdout.fileno(), 1 << 20)
                if not d:
                    break
                self.buf += d
        if b"\n" not in self.buf:
            return None
        l, self.buf = self.buf.split(b"\n", 1)
        return l.decode()

    def ask(self, req, argv, raw=None):
        """(raw answer lines, stderr lines, the end object, ms)"""
        t0 = time.perf_counter()
        self.p.stdin.write((raw or json.dumps({"req": req, "argv": argv}))
                           .encode() + b"\n")
        self.p.stdin.flush()
        out, err, pre = [], [], '{"req":%s,"line":' % (req or "null")
        while True:
            l = self.line()
            if l is None:
                return out, err, None, 0
            o = json.loads(l)
            if "exit" in o:
                return out, err, o, (time.perf_counter() - t0) * 1000
            if "line" in o:
                check("line wrapper", l.startswith(pre) and l.endswith("}"), l)
                out.append(l[len(pre):-1])
            else:
                err.append(o["stderr"])


def test_requests():
    n = "xrq"
    bindir, fdir = os.path.join(T, "bin"), os.path.join(T, "fake")
    proj = os.path.realpath(os.path.join(T, "proj"))
    for d in (bindir, fdir, proj):
        os.makedirs(d, exist_ok=True)
    shutil.copy(os.path.join(HERE, "fake_claude.py"),
                os.path.join(bindir, "claude"))
    os.chmod(os.path.join(bindir, "claude"), 0o755)
    env = dict(ENV, PATH=bindir + ":" + ENV.get("PATH", "/usr/bin:/bin"),
               FAKE_CLAUDE_DIR=fdir)
    sdir = os.path.join(HOME, ".claude", "sessions")
    had = set(os.listdir(sdir)) if os.path.isdir(sdir) else set()
    r = subprocess.run([DCH, "--spawn", n, "--size", "80x24", "--cwd", proj,
                        "claude"], capture_output=True, text=True, timeout=30,
                       env=env)
    check("claude spawned", r.returncode == 0, r.stderr)
    rd = None
    try:
        rec = wait_for(lambda: [f for f in os.listdir(sdir)
                                if f.endswith(".json") and f not in had]
                       if os.path.isdir(sdir) else None, 10)
        sid = json.load(open(os.path.join(sdir, rec[0])))["sessionId"]
        pdir = os.path.join(HOME, ".claude", "projects", key(proj))
        os.makedirs(pdir, exist_ok=True)
        tp = os.path.join(pdir, sid + ".jsonl")

        def cron(i):
            return [{"type": "assistant", "timestamp": ts(NOW), "message": {
                        "content": [{"type": "tool_use", "id": "tu%d" % i,
                                     "name": "CronCreate",
                                     "input": {"cron": "*/10 * * * *",
                                               "prompt": "job %d" % i,
                                               "recurring": True}}]}},
                    {"type": "user", "timestamp": ts(NOW),
                     "toolUseResult": {"id": "eeee000%d" % i,
                                       "humanSchedule": "every 10 minutes",
                                       "recurring": True, "durable": False,
                                       "nextFireAt": (NOW + 600) * 1000},
                     "message": {"content": [{"type": "tool_result",
                                              "tool_use_id": "tu%d" % i,
                                              "content": "ok"}]}}]
        objs = [{"type": "user", "cwd": proj, "timestamp": ts(NOW),
                 "message": {"content": "jobs"}}] + cron(1)
        objs += [{"type": "user", "cwd": proj, "timestamp": ts(NOW),
                  "message": {"content": "line %d of the fixture" % i}}
                 for i in range(50)]
        with open(tp, "w") as f:
            f.write("".join(json.dumps(o) + "\n" for o in objs))
        wait_for(lambda: (xray(n, "--json")[1] or {}).get("corpus") ==
                 "claude", 10)
        M, floor = slack()

        rd = Reader()
        check("ready line", rd.ready == '{"schema":1,"ready":{"local":true}}',
              rd.ready)
        forms = [[], ["--schedules"], ["--tasks"], ["--memory"],
                 ["--questions"]]
        req = 0
        cold = {}
        for fm in forms:
            one = dch("--xray", n, *fm, "--json")
            for rnd in ("cold", "warm"):
                req += 1
                out, err, end, ms = rd.ask(req, [n] + fm + ["--json"])
                cold.setdefault(" ".join(fm) or "snapshot", ms)
                # #886: a kept answer (the warm snapshot, --tasks, --memory)
                # carries kept_ms, 0..10000; fresh ones and --schedules
                # (printed again each ask) and --questions never do
                kept = rnd == "warm" and fm in ([], ["--tasks"],
                                                ["--memory"])
                km = (end or {}).get("kept_ms")
                check("%s %s: kept_ms %s" % (" ".join(fm) or "snapshot", rnd,
                      "present, 0..10000" if kept else "absent"),
                      (type(km) is int and 0 <= km <= 10000) if kept
                      else "kept_ms" not in (end or {}), end)
                check("%s %s: the one-shot's stdout, byte for byte, exit 0"
                      % (" ".join(fm) or "snapshot", rnd),
                      out == one.stdout.splitlines() and not err and
                      end is not None and
                      {k: v for k, v in end.items() if k != "kept_ms"} ==
                      {"req": req, "exit": one.returncode, "why": None}
                      and one.returncode == 0,
                      (out, one.stdout, err, end))
        print("  cold ms: %s" % {k: round(v, 2) for k, v in cold.items()})

        # warm: the kept answer, no fork
        best = {}
        for fm in ([], ["--schedules"]):
            k = " ".join(fm) or "snapshot"
            for _ in range(5):
                req += 1
                out, err, end, ms = rd.ask(req, [n] + fm + ["--json"])
                best[k] = min(best.get(k, 1e9), ms)
        print("  warm best ms: %s (slack %.2f)" %
              ({k: round(v, 3) for k, v in best.items()}, M))
        check("warm asks within %.1f ms" % (3 * M),
              max(best.values()) <= 3 * M, best)
        req += 1
        out, err, end, ms = rd.ask(req, [n, "--schedules", "--json",
                                         "--perf"])
        p = json.loads(out[-1]).get("perf", {}) if out else {}
        check("--perf on a warm ask: the answer, then the perf line",
              out[:-1] == dch("--xray", n, "--schedules", "--json")
              .stdout.splitlines() and "schedules" in p.get("blocks", {}),
              out)

        # invalidation: an append is a new answer
        before = dch("--xray", n, "--schedules", "--json").stdout
        with open(tp, "a") as f:
            f.write("".join(json.dumps(o) + "\n" for o in cron(2)))
        after = dch("--xray", n, "--schedules", "--json").stdout
        for fm in (["--schedules"], []):
            req += 1
            out, err, end, ms = rd.ask(req, [n] + fm + ["--json"])
            want = after if fm else dch("--xray", n, "--json").stdout
            check("after an append, %s: the new one-shot's"
                  % (" ".join(fm) or "snapshot"),
                  out == want.splitlines() and end["exit"] == 0, (out, want))
            check("after an append, %s: fresh, no kept_ms"
                  % (" ".join(fm) or "snapshot"), "kept_ms" not in end, end)
        check("the append changed the schedules", before != after)

        # #869: a grown transcript: the reader's kept schedules decode reads
        # only the appended bytes, in process; the answer is the one-shot's
        # (and the unfiltered, stateless decode's)
        nopf = dict(ENV, DCH_XRAY_NOPF="1")

        def sched_same(what):
            nonlocal req
            req += 1
            out, err, end, ms = rd.ask(req, [n, "--schedules", "--json"])
            one = dch("--xray", n, "--schedules", "--json").stdout
            raw = dch("--xray", n, "--schedules", "--json", env=nopf).stdout
            check("%s: the one-shot's schedules" % what,
                  out == one.splitlines() == raw.splitlines() and not err
                  and end["exit"] == 0, (out, one, raw, err, end))
            return ms

        grown = [sched_same("grown by cron %d" % i) for i in range(3, 9)
                 if open(tp, "a").write("".join(json.dumps(o) + "\n"
                                                 for o in cron(i)))]
        # cold: the fork's one-shot (--no-github: never kept, always forks)
        fork = []
        for _ in range(3):
            req += 1
            fork.append(rd.ask(req, [n, "--schedules", "--json",
                                     "--no-github"])[3])
        print("  schedules: cold (fork) best %.2f ms, grown warm best %.3f ms"
              % (min(fork), min(grown)))
        # in process, not a fork: the reader's own perf line has no
        # resolve_ms (a fork's one-shot always has one); a timing ratio is
        # noise where a fork costs ~0.3 ms (Linux CI)
        open(tp, "a").write("".join(json.dumps(o) + "\n" for o in cron(9)))
        req += 1
        out, err, end, _ = rd.ask(req, [n, "--schedules", "--json", "--perf"])
        pf = [json.loads(l)["perf"] for l in out if '"perf"' in l]
        check("a grown ask is answered in the reader, no fork",
              len(pf) == 1 and "resolve_ms" not in pf[0] and
              "schedules" in pf[0].get("blocks", {}) and
              end["exit"] == 0, (out, err, end))

        # truncated in place (shorter, then longer with another head), or
        # replaced (another inode): a fresh read, the one-shot's answer
        def write(path, o):
            with open(path, "w") as f:
                f.write("".join(json.dumps(x) + "\n" for x in o))
        write(tp, objs[:1] + cron(4))
        sched_same("truncated in place")
        write(tp, [{"type": "user", "cwd": proj, "timestamp": ts(NOW),
                    "message": {"content": "another head"}}] + cron(5) +
              objs[3:] + cron(6))
        sched_same("rewritten in place, longer, another head")
        write(tp + ".new", objs + cron(7))
        os.replace(tp + ".new", tp)
        sched_same("replaced (another inode)")
        with open(tp, "a") as f:
            f.write("".join(json.dumps(o) + "\n" for o in cron(8)))
        sched_same("the replacement grown")

        # #877 (NIT-XI110): truncated past the head's 4 KiB, regrown past
        # the kept offset with other rows: a fresh read, not the kept one
        def sched_ids(what):
            nonlocal req
            req += 1
            out, err, end, _ = rd.ask(req, [n, "--schedules", "--json",
                                            "--perf"])
            pf = [json.loads(l)["perf"] for l in out if '"perf"' in l]
            return [json.loads(l)["schedule"]["id"] for l in out
                    if '"schedule"' in l], pf[0] if pf else {}

        head = [{"type": "user", "cwd": proj, "timestamp": ts(NOW),
                 "message": {"content": "h" * 6000}}]
        write(tp, head + cron(10))
        keep = os.path.getsize(tp)
        sched_same("#877 a long head")
        with open(tp, "a") as f:
            f.write("".join(json.dumps(o) + "\n"
                            for i in (11, 12, 13) for o in cron(i)))
        sched_same("#877 grown, the kept decode")
        size0 = os.path.getsize(tp)
        with open(tp, "r+b") as f:
            f.truncate(keep)
        with open(tp, "a") as f:
            k = 20
            while os.path.getsize(tp) <= size0:
                f.write("".join(json.dumps(o) + "\n" for o in cron(k)))
                f.flush()
                k += 1
        got, _ = sched_ids("#877 regrown")
        sched_same("#877 truncated past the head, regrown past the offset")
        check("#877: the reader's rows are the regrown file's",
              got == ["eeee00010"] + ["eeee000%d" % i
                                      for i in range(20, k)], got)
        # a pure append still reads in the reader (no fork: no resolve_ms)
        with open(tp, "a") as f:
            f.write("".join(json.dumps(o) + "\n" for o in cron(40)))
        got, pf = sched_ids("#877 appended")
        check("#877: an append after it resumes in the reader",
              pf and "resolve_ms" not in pf and "eeee00040" in got,
              (pf, got))
        sched_same("#877 appended")
        write(tp + ".new", objs + cron(7) + cron(8))	# the file before #877's
        os.replace(tp + ".new", tp)
        sched_same("#877 the earlier file back")

        # XI106: --schedules is printed again on each ask, so a kept one
        # follows the clock and <cwd>/.claude/scheduled_tasks.json as the
        # one-shot does. A recurring cron that expires 8 s from now
        # (created 7 d before that) and a durable one the file lists. 8 s:
        # the spawn below lands well before it on a slow runner (XI116),
        # and the 10 s TTL wait after it is the longer one anyway.
        exp = int(time.time()) + 8
        with open(tp, "a") as f:
            f.write("".join(json.dumps(o) + "\n" for o in [
                {"type": "assistant", "timestamp": ts(exp - 7 * 86400),
                 "message": {"content": [{"type": "tool_use", "id": "tx1",
                             "name": "CronCreate", "input": {
                                 "cron": "*/7 * * * *", "prompt": "ages",
                                 "recurring": True}}]}},
                {"type": "user", "timestamp": ts(exp - 7 * 86400),
                 "toolUseResult": {"id": "abcd0001", "humanSchedule": "x",
                                   "recurring": True, "durable": False},
                 "message": {"content": [{"type": "tool_result",
                                          "tool_use_id": "tx1",
                                          "content": "ok"}]}},
                {"type": "assistant", "timestamp": ts(NOW - 60),
                 "message": {"content": [{"type": "tool_use", "id": "td1",
                             "name": "CronCreate", "input": {
                                 "cron": "*/10 * * * *", "prompt": "durable",
                                 "recurring": True, "durable": True}}]}},
                {"type": "user", "timestamp": ts(NOW - 60),
                 "toolUseResult": {"id": "dddd0001", "humanSchedule": "x",
                                   "recurring": True, "durable": True},
                 "message": {"content": [{"type": "tool_result",
                                          "tool_use_id": "td1",
                                          "content": "ok"}]}}]))
        os.makedirs(os.path.join(proj, ".claude"), exist_ok=True)
        dfile = os.path.join(proj, ".claude", "scheduled_tasks.json")
        task = {"id": "dddd0001", "cron": "*/10 * * * *", "prompt": "durable",
                "createdAt": (NOW - 60) * 1000, "recurring": True}

        def durable(tasks):
            with open(dfile, "w") as f:
                f.write(json.dumps({"tasks": tasks}))

        def rows(what):
            """the reader's schedules == the one-shot's: {id: row}"""
            nonlocal req
            req += 1
            out, err, end, _ = rd.ask(req, [n, "--schedules", "--json"])
            one = dch("--xray", n, "--schedules", "--json").stdout
            check("%s: the one-shot's schedules" % what,
                  out == one.splitlines() and not err and end["exit"] == 0,
                  (out, one, err, end))
            return {o["schedule"]["id"]: o["schedule"] for o in
                    map(json.loads, out) if "schedule" in o}

        durable([task])

        # XI107: the kept snapshot lives 10 s at most (other_projects counts
        # other sessions): kept now, another project's session started, then
        # (after the schedules rows) asked past the 10 s
        req += 1
        out0 = rd.ask(req, [n, "--json"])[0]
        kept_at = time.time()
        oth0 = json.loads(out0[0]).get("other_projects")
        proj2 = os.path.realpath(os.path.join(T, "proj2"))
        os.makedirs(proj2, exist_ok=True)
        had2 = set(os.listdir(sdir))
        r = subprocess.run([DCH, "--spawn", n + "2", "--size", "80x24",
                            "--cwd", proj2, "claude"], capture_output=True,
                           text=True, timeout=30, env=env)
        check("another project's claude spawned", r.returncode == 0, r.stderr)
        rec2 = wait_for(lambda: [f for f in os.listdir(sdir)
                                 if f.endswith(".json") and f not in had2], 10)
        sid2 = json.load(open(os.path.join(sdir, rec2[0])))["sessionId"]
        pdir2 = os.path.join(HOME, ".claude", "projects", key(proj2))
        os.makedirs(pdir2, exist_ok=True)
        with open(os.path.join(pdir2, sid2 + ".jsonl"), "w") as f:
            f.write(json.dumps(objs[0]).replace(proj, proj2) + "\n")

        v = [rows("warm, the durable cron listed") for _ in range(2)][1]
        check("both crons pending while warm",
              v.get("abcd0001", {}).get("status") == "pending" and
              v.get("dddd0001", {}).get("status") == "pending", v)
        durable([])
        v = rows("the durable file rewritten without it")
        check("the durable cron the file dropped: ended",
              v.get("dddd0001", {}).get("status") == "ended", v)
        durable([dict(task, lastFiredAt=(int(time.time()) - 5) * 1000)])
        v = rows("the durable file's lastFiredAt written")
        check("its last_fired: the file's",
              v.get("dddd0001", {}).get("last_fired") not in (None, ""), v)
        time.sleep(max(0, exp + 0.3 - time.time()))
        v = rows("a cron past its 7 days while warm")
        check("the aged cron: expired",
              v.get("abcd0001", {}).get("status") == "expired", v)

        time.sleep(max(0, kept_at + 10.3 - time.time()))
        req += 1
        out, _, end, _ = rd.ask(req, [n, "--json"])
        one = dch("--xray", n, "--json").stdout
        check("other_projects past the 10 s: the one-shot's snapshot",
              out == one.splitlines(), (out, one))
        check("past the 10 s TTL: fresh, no kept_ms",
              end and "kept_ms" not in end, end)
        check("another project's session counted",
              json.loads(out[0]).get("other_projects") == (oth0 or 0) + 1,
              (oth0, out[0][:300]))

        # XI108: a same-size rewrite within the same second (ns mtime)
        b0 = open(tp, "rb").read()
        sec = int(time.time()) * 10 ** 9
        outs = []
        for i, (title, cr) in enumerate(((b"jobX", b"*/12"),
                                         (b"jobY", b"*/13"))):
            with open(tp, "r+b") as f:
                f.write(b0.replace(b'"content": "jobs"', b'"content": "' +
                                   title + b'"', 1)
                        .replace(b"*/10", cr, 1))
            os.utime(tp, ns=(sec + 1000 * (i + 1), sec + 1000 * (i + 1)))
            for fm in ([], ["--schedules"]):
                req += 1
                out = rd.ask(req, [n] + fm + ["--json"])[0]
                one = dch("--xray", n, *fm, "--json").stdout
                outs.append(out)
                check("same size, same second, write %d, %s: the one-shot's"
                      % (i + 1, " ".join(fm) or "snapshot"),
                      out == one.splitlines(), (out, one))
        check("the two writes answer differently", outs[0] != outs[2] and
              outs[1] != outs[3], outs)

        # bad asks: refused with the id, the loop goes on
        for raw, rq in (('{"req":%d,"argv":"x"}', 1),
                        ('{"req":%d,"argv":["%s","--follow","--json"]}', 2),
                        ('{"req":%d,"argv":["%s"]}', 2),
                        ("not json %d", 0)):
            req += 1
            line = raw % ((req, n) if rq == 2 else (req,))
            out, err, end, ms = rd.ask(req if rq else None, None, raw=line)
            check("bad ask %r: refused, its id" % line,
                  not out and err and end == {"req": req if rq else None,
                                              "exit": 2, "why": "refused"},
                  (out, err, end))
        # XI109: asks the one-shot refuses: the reader answers as it does,
        # cold (first) and warm (after the session is kept)
        for rnd in ("cold", "warm"):
            if rnd == "warm":
                req += 1
                rd.ask(req, [n, "--schedules", "--json"])
            for av in (["./r2", "--schedules", "--json"],
                       ["./r2", "--json"], ["a/b", "--tasks", "--json"],
                       [n, "--json", "--json"], [n, "--json", "--perf",
                                                 "--perf"],
                       [n, "--schedules", "--schedules", "--json"],
                       [n, "--tasks", "--tasks", "--json"]):
                req += 1
                out, err, end, ms = rd.ask(req, av)
                one = dch("--xray", *av)
                check("XI109 %s %s: the one-shot's stdout, stderr, exit"
                      % (rnd, av),
                      out == one.stdout.splitlines() and
                      err == one.stderr.splitlines() and
                      end and end["exit"] == one.returncode,
                      (out, err, end, one.stdout, one.stderr,
                       one.returncode))

        req += 1
        out, err, end, ms = rd.ask(req, ["nosuch", "--json"])
        check("no such session: the one-shot's stderr and exit 1",
              err == ["dch: no such session"] and end["exit"] == 1,
              (err, end))
        req += 1
        out, err, end, ms = rd.ask(req, [n, "--schedules", "--json"])
        check("the loop goes on", end and end["exit"] == 0 and out, end)

        # end of stdin: exit 0
        rd.p.stdin.close()
        rc = rd.p.wait(timeout=10)
        check("EOF on stdin: exit 0", rc == 0, rc)
        rd = None

        # XI111: an unterminated last line is one more ask
        for what, ask, code in (("valid", {"req": 901, "argv": [n,
                                 "--schedules", "--json"]}, 0),
                                ("bad", {"req": 902, "argv": 5}, 2)):
            rd = Reader()
            rd.p.stdin.write(json.dumps(ask).encode())
            rd.p.stdin.close()
            ls = []
            while True:
                l = rd.line()
                if l is None:
                    break
                ls.append(json.loads(l))
                if "exit" in ls[-1]:
                    break
            end = ls[-1] if ls else {}
            check("no trailing newline, %s ask: answered, exit %d" %
                  (what, code), end.get("exit") == code and
                  end.get("req") == ask["req"], ls)
            check("no trailing newline, %s ask: reader exits 0" % what,
                  rd.p.wait(timeout=10) == 0)
            rd = None
    finally:
        if rd:
            rd.p.kill()
            rd.p.wait()
        dch("-k", n)
        dch("-k", n + "2")


def main():
    print("xray_requests_local_test: %s" % DCH)
    try:
        # #959: with --host never this host's reader
        r = subprocess.run([DCH, "--host", "h", "--xray", "--requests",
                            "--json"], env=ENV, stdin=subprocess.DEVNULL,
                           capture_output=True, text=True, timeout=30)
        check("--host h --xray --requests with no name: a usage error, exit "
              "2, no local reader", (r.returncode, r.stdout, r.stderr) ==
              (2, "", "dch: bad usage: --host <h> --xray --requests takes a "
               "session name and --json\n"), r)
        test_requests()
    finally:
        kill_all()
        shutil.rmtree(T, ignore_errors=True)
    if fails[0]:
        print("%d failed" % fails[0])
        sys.exit(1)


if __name__ == "__main__":
    main()
