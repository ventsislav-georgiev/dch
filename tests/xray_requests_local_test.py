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
    rewrite or a replaced file: a fresh read, the one-shot's answer
  - a bad ask: refused with its id, the loop goes on
  - end of stdin: exit 0

Run:  python3 tests/xray_requests_local_test.py   (uses ./dch; run.sh isolates)
"""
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
                check("%s %s: the one-shot's stdout, byte for byte, exit 0"
                      % (" ".join(fm) or "snapshot", rnd),
                      out == one.stdout.splitlines() and not err and
                      end == {"req": req, "exit": one.returncode,
                              "why": None} and one.returncode == 0,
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
    finally:
        if rd:
            rd.p.kill()
            rd.p.wait()
        dch("-k", n)


def main():
    print("xray_requests_local_test: %s" % DCH)
    try:
        test_requests()
    finally:
        kill_all()
        shutil.rmtree(T, ignore_errors=True)
    if fails[0]:
        print("%d failed" % fails[0])
        sys.exit(1)


if __name__ == "__main__":
    main()
