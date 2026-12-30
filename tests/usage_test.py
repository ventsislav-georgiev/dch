#!/usr/bin/env python3
"""--ls-json "usage" (#965): a session's tokens of the last 24 h, by model.
The session master's pass (DCH_LIST_PASS, as #755's and #766's) adds what the
transcript grew by to <sock>.usage; --ls-json shows its sums and reads no
transcript. Each row here runs one pass by hand (a master with a long tick),
one goes through the master's own tick.

Covered: Claude (once per message id, models, subagents, what is no usage,
the window, a first fill deep in a file and past one pass's bytes, a file cut
or replaced, /clear, a fork, the agent gone), Codex (the running total), the
side file (stale, broken, killed, revived, renamed), and the key over dch
serve (list, watch, --remote, --host). Synthetic transcripts, temp HOME.

Run:  python3 tests/usage_test.py        (uses ./dch; run.sh isolates)
"""
import isolate  # noqa: F401  first (#930)
import glob, json, os, re, shutil, signal, socket, struct, subprocess, sys, time

from xray_cli_lib import *  # noqa: E402,F401,F403
from serve_lib import fake_ts, OWNER, whois  # noqa: E402

NOW = int(time.time())
LONG = dict(ENV, DCH_QUESTIONS_TICK_MS="600000")
M1, M2 = "claude-opus-5-6", "claude-haiku-5"
KEYS = ("input", "output", "cache_read", "cache_write_5m", "cache_write_1h")


def ts(t):
    return time.strftime("%Y-%m-%dT%H:%M:%S.000Z", time.gmtime(t))


def js(o):
    return json.dumps(o, separators=(",", ":")) + "\n"


def msg(i, n, t=None, model=M1, pad=0, **extra):
    """An assistant line: n = (input, output, read, 5m, 1h)."""
    u = {"input_tokens": n[0], "output_tokens": n[1],
         "cache_read_input_tokens": n[2],
         "cache_creation_input_tokens": n[3] + n[4],
         "cache_creation": {"ephemeral_5m_input_tokens": n[3],
                            "ephemeral_1h_input_tokens": n[4]}}
    u.update(extra)
    u = {k: v for k, v in u.items() if v != "drop"}
    return js({"type": "assistant", "message": {
        "id": i, "model": model, "role": "assistant",
        "content": [{"type": "text", "text": "x" * pad}], "usage": u},
        "timestamp": ts(NOW - 60 if t is None else t)})


def user(text="hi", t=None, **top):
    return js(dict({"type": "user", "message": {"role": "user",
                                                "content": text},
                    "timestamp": ts(NOW - 60 if t is None else t)}, **top))


def want(source, **models):
    return {"window_s": 86400, "source": source, "models": models}


def models(*rows):
    """[(model, five counts)] as the key's list."""
    return [dict({"model": m}, **dict(zip(KEYS, n))) for m, n in rows]


def sock(n):
    return os.path.join(SOCKS, n + ".sock")


def onepass(n):
    r = dch("--xray", n, "--questions", "--json",
            env=dict(LONG, DCH_LIST_PASS="1", DCH_SOCKET_DIR=SOCKS))
    return r.returncode


def rows(*a, env=None):
    r = dch("--ls-json", *a, env=env)
    try:
        return {x["name"]: x for x in json.loads(r.stdout)}
    except ValueError:
        return {"bad": r.stdout + r.stderr}


def usage(n):
    return rows().get(n, {}).get("usage")


def got(n):
    onepass(n)
    u = usage(n)
    return u and u["models"]


class Claude:
    """A live fake Claude whose record names the conversation we choose."""

    def __init__(self, n):
        self.n, self.k = n, 0
        bindir, fdir, proj = (os.path.join(T, d)
                              for d in ("bin", "fake", "proj"))
        for d in (bindir, fdir, proj):
            os.makedirs(d, exist_ok=True)
        shutil.copy(os.path.join(HERE, "fake_claude.py"),
                    os.path.join(bindir, "claude"))
        os.chmod(os.path.join(bindir, "claude"), 0o755)
        r = dch("--spawn", n, "--size", "80x24", "--cwd", proj, "claude",
                env=dict(LONG, FAKE_CLAUDE_DIR=fdir,
                         PATH=bindir + ":" + ENV.get("PATH", "/usr/bin:/bin")))
        sdir = os.path.join(HOME, ".claude", "sessions")
        rec = wait_for(lambda: glob.glob(sdir + "/*.json"), 10)
        check("fake claude runs", r.returncode == 0 and rec, r.stderr)
        self.rec = rec[0]
        self.body = json.load(open(self.rec))
        self.dir = os.path.join(HOME, ".claude", "projects", key(proj))
        os.makedirs(self.dir, exist_ok=True)

    def talk(self, body="", fresh=True):
        """A new conversation holding body; fresh: nothing kept before it."""
        self.k += 1
        sid = "11111111-2222-4333-8444-%012d" % self.k
        self.path = os.path.join(self.dir, sid + ".jsonl")
        if body is not None:
            self.put(body)
        with open(self.rec + ".t", "w") as f:
            json.dump(dict(self.body, sessionId=sid), f)
        os.chmod(self.rec + ".t", 0o600)
        os.rename(self.rec + ".t", self.rec)
        if fresh and os.path.exists(sock(self.n) + ".usage"):
            os.unlink(sock(self.n) + ".usage")
        return self.path

    def put(self, body, mode="w"):
        with open(self.path, mode) as f:
            f.write(body)

    def agent(self, i, body, mode="w"):
        d = os.path.join(self.path[:-6], "subagents")
        os.makedirs(d, exist_ok=True)
        with open(os.path.join(d, "agent-%s.jsonl" % i), mode) as f:
            f.write(body)
        with open(os.path.join(d, "agent-%s.meta.json" % i), "w") as f:
            f.write('{"agentType":"x","description":"d","toolUseId":"t"}')


def claude(c):
    n = c.n
    a, b = (3, 40, 500, 6000, 70000), (1, 2, 3, 4, 5)
    c.talk(user() + msg("m1", a))
    check("never read: no key", usage(n) is None, usage(n))
    t0 = int(time.time())
    onepass(n)
    u = usage(n) or {}
    check("one message: the whole key, by hand",
          {k: v for k, v in u.items() if k != "at"} ==
          want("claude", models=0) | {"models": models((M1, a))} and
          list(u) == ["window_s", "at", "source", "models"] and
          list(u["models"][0]) == ["model"] + list(KEYS), u)
    check("at: when the pass looked", t0 <= u.get("at", 0) <= time.time(), u)

    # three lines of one message, others between, a pass between two of them
    c.talk(msg("m1", a) + user("between") + msg("m1", a))
    r = [got(n)]
    c.put(user("again") + msg("m1", a), "a")
    r.append(got(n))
    c.put(msg("m2", b), "a")
    r.append(got(n))
    check("a message on three lines counts once, a pass between or not",
          r == [models((M1, a))] * 2 +
          [models((M1, tuple(x + y for x, y in zip(a, b))))], r)

    c.talk(msg("m1", a) + msg("m2", b, model=M2) +
           msg("m3", b, model="<synthetic>"))
    c.agent("a01", msg("s1", b, model="claude-sonnet-5"))
    r = got(n)
    check("two models, a subagent's third, no <synthetic>",
          r == models((M1, a), (M2, b), ("claude-sonnet-5", b)), r)
    c.agent("a01", msg("s2", a, model="claude-sonnet-5"), "a")
    c.agent("a02", msg("s3", a, t=time.time() + 1, model=M2))
    r = got(n)
    ab = tuple(x + y for x, y in zip(a, b))
    check("a subagent goes on, another begins: only what is new is added",
          r == models((M1, a), (M2, ab), ("claude-sonnet-5", ab)), r)

    # the pass writes the folder list too, the other folders stay in it
    fl, r = os.path.join(SOCKS, ".subdirs3"), []
    if os.path.exists(fl):
        os.unlink(fl)
    for _ in range(2):
        c.talk(msg("m1", a))
        c.agent("a01", msg("s1", b))
        time.sleep(3.2)
        onepass(n)
        r.append((c.path[:-6],
                  open(fl).read() if os.path.exists(fl) else ""))
    check("the pass keeps the folder list, other folders in it stay",
          r[0][0] in r[0][1] and r[0][0] in r[1][1] and r[1][0] in r[1][1], r)

    # cache_creation missing: one cache_write, the told ones added in
    c.talk(msg("m1", a) + msg("m2", b, cache_creation="drop"))
    r = got(n)
    check("no cache_creation: one cache_write in place of the two",
          r == [{"model": M1, "input": 4, "output": 42, "cache_read": 503,
                 "cache_write": 76009}], r)

    big = msg("m5", b, pad=200000)
    c.talk(js({"type": "assistant", "timestamp": ts(NOW), "message": {
               "id": "m0", "model": M1, "content": []}}) +
           '{"type":"assistant","message":{"id":"m1","usage":{"input_t\n' +
           msg("m2", b, input_tokens="7") + msg("m3", b, output_tokens=-1) +
           msg("m4", b, output_tokens=1.5) +
           msg("m8", b, output_tokens=10 ** 13) +
           user([{"type": "tool_result", "content": msg("m6", a)}]) +
           user("t", toolUseResult={"type": "assistant", "usage": {
               "input_tokens": 9, "output_tokens": 9}, "message": json.loads(
                   msg("m7", a))["message"]}) +
           msg("m9", a).replace('"type":"assistant"', '"type":"other"', 1) +
           big)
    r = got(n)
    check("no usage, a broken line, wrong numbers, usage in a tool result "
          "or another type of line: not counted; at the end of a 200 KB line: counted",
          big.index('"usage"') > 65536 and r == models((M1, b)), r)

    line = msg("m1", a)
    c.talk(msg("m0", b) + line[:300])
    r = [got(n)]
    c.put(line[300:-1], "a")
    r.append(got(n))
    c.put("\n", "a")
    r += [got(n), got(n)]
    check("a line not yet whole waits for its end, then counts once",
          r == [models((M1, b))] * 2 + [models((M1, ab))] * 2, r)

    c.talk(msg("m1", b, model="m" * 70 + "\u001b") +
           "".join(msg("k%d" % i, b, model="k%02d" % i) for i in range(20)))
    r = got(n) or []
    check("a model's name cut to 64 bytes, 16 models at most",
          [x["model"] for x in r] ==
          ["m" * 64] + ["k%02d" % i for i in range(15)], r)

    huge = '{"type":"assistant","x":"%s","usage":1}\n' % ("y" * (66 << 20))
    c.talk(msg("m1", a) + huge + msg("m2", b))
    r = got(n)
    check("a line over 64 MB is passed over", r == models((M1, ab)), r)
    c.put("")


def window(c):
    n = c.n
    a, b = (3, 40, 500, 6000, 70000), (1, 2, 3, 4, 5)
    c.talk(msg("m1", a, NOW - 25 * 3600) + msg("m2", b, NOW - 23 * 3600))
    r = got(n)
    check("25 h old: out, 23 h: in", r == models((M1, b)), r)

    # a slot falls out: the next pass sees it, with nothing new to read
    p = sock(n) + ".usage"
    s = open(p).read()
    m = re.search(r"^s (\d+) ", s, re.M)
    with open(p, "w") as f:
        f.write(s.replace(m.group(0), "s %d " % (NOW // 600 - 146)))
    r = [usage(n)["models"], got(n)]
    check("a slot older than the window: out with the next pass, []",
          r == [models((M1, b)), []], r)

    c.talk(msg("m1", a, NOW + 5400) + msg("m2", (0, 10 ** 12 - 1, 0, 0, 0)) +
           msg("m3", (0, 10 ** 12 - 1, 0, 0, 0)))
    r = [got(n), got(n)]
    check("a line ahead of the clock counts as now, a sum stops at 10^12",
          # 40 more when a 10 minutes began since NOW - 60
          r[0] == r[1] and r[0] in [models((M1, (3, o, 500, 6000, 70000)))
                                    for o in (10 ** 12, 10 ** 12 + 40)], r)
    # the clock set back: slots ahead of it are one, their counts added up
    c.talk(msg("m1", a))
    got(n)
    s = open(p).read()
    m = re.search(r"^s \d+ (0 .*\n)", s, re.M)
    r = []
    for rest in (m.group(1), "0 0 900000000000 0 0 0 0\n"):
        with open(p, "w") as f:
            f.write(s.replace(m.group(0), "".join(
                "s %d %s" % (NOW // 600 + k, rest) for k in (50, 51, 52))))
        r.append(got(n))
    check("three slots ahead of a clock set back: their sum, at most 10^12",
          r == [models((M1, tuple(3 * x for x in a))),
                models((M1, (0, 10 ** 12, 0, 0, 0)))], r)


    c.talk(user())
    r = got(n)
    check("known, nothing used: []", r == [], r)
    c.talk(msg("m1", a, NOW - 30 * 3600))
    os.utime(c.path, (NOW - 30 * 3600,) * 2)
    r = got(n)
    check("a transcript idle for 30 h: []", r == [], r)

    # the window starts deep in the file: past one pass's bytes, so a read
    # from its head would give no key yet
    old = msg("old", a, NOW - 40 * 3600, pad=3000)
    c.talk(old * 90000 + "".join(msg("n%d" % i, b, NOW - 3600 + i, pad=3000)
                                for i in range(100)))
    r = got(n)
    off = os.path.getsize(c.path)
    f = re.search(r"^f \d+ \d+ (\d+) ", open(p).read(), re.M)
    check("a first fill deep in a 300 MB file: the window's lines only",
          r == models((M1, tuple(100 * x for x in b))) and f and
          int(f.group(1)) == off, (r, off))

    # over one pass's 256 MB: no key until all is read, then all of it
    c.talk("".join(msg("n%d" % i, b, NOW - 3600 + i) +
                   user("z" * (3 << 20)) for i in range(100)))
    first, second = got(n), None
    for _ in range(3):
        second = second or got(n)
    check("300 MB in the window: no key after one pass, then every message",
          first is None and second == models((M1, tuple(100 * x for x in b))),
          (first, second))
    c.put("")


def files(c):
    n, p = c.n, sock(c.n) + ".usage"
    a, b = (3, 40, 500, 6000, 70000), (1, 2, 3, 4, 5)
    ab = tuple(x + y for x, y in zip(a, b))
    c.talk(msg("m1", a) + msg("m2", a))
    c.agent("same", msg("s1", a))
    r = [got(n)]
    a3, new = tuple(3 * x for x in a), time.time() + 1
    c.talk(msg("n1", b, t=new) + msg("n2", b, t=new), fresh=False)
    c.agent("same", msg("s1", b, t=new))
    os.utime(c.path, (new,) * 2)
    r.append(got(n))
    x3 = tuple(x + 3 * y for x, y in zip(a3, b))
    check("a subagent of the same name in the next conversation: added",
          r == [models((M1, a3)), models((M1, x3))], r)

    def put(body, k):
        """Lines stamped new + k, the file's last write then too."""
        c.put(body, "a")
        os.utime(c.path, (new + k,) * 2)
    # only cut shorter, in a line: what was read stays, and both conversations
    os.truncate(c.path, os.path.getsize(c.path) - 40)
    r = [got(n), got(n)]
    put("\n" + msg("n3", b, t=new + 1), 1)
    r += [got(n), got(n)]
    x4 = tuple(x + y for x, y in zip(x3, b))
    check("a file cut shorter: the counts stay, what comes after is added",
          r == [models((M1, x3))] * 2 + [models((M1, x4))] * 2, r)
    # a last line longer than one read back, and a cut to nothing
    put(user("w" * 150000) + msg("n4", b, t=new + 2), 2)
    r = [got(n)]
    os.truncate(c.path, os.path.getsize(c.path) - len(msg("n4", b)) - 9)
    r.append(got(n))
    # n5 is the end of the line cut: no JSON
    put(msg("n5", b, t=new + 3) + msg("n6", b, t=new + 3), 3)
    r.append(got(n))
    os.truncate(c.path, 0)
    r.append(got(n))
    put(msg("n7", b, t=new + 4), 4)
    r.append(got(n))
    x5, x6, x7 = (tuple(x + k * y for x, y in zip(x4, b)) for k in (1, 2, 3))
    check("cut in a long line, then to nothing: the same",
          r == [models((M1, x)) for x in (x5, x5, x6, x6, x7)], r)
    # written after a cut, before the next look (#976); m1's second line, too
    c.talk(msg("m1", a) + msg("m2", a) + user("w" * 3000))
    r, new = [got(n)], time.time() + 2
    os.truncate(c.path, len(msg("m1", a)))
    c.put(msg("m1", a, t=new) + msg("m3", b, t=new), "a")
    r.append(got(n))
    c.put(msg("m4", b, t=new), "a")
    r.append(got(n))
    e = [tuple(2 * x + k * y for x, y in zip(a, b)) for k in range(3)]
    check("a message written between a cut and the look: counted, once",
          r == [models((M1, x)) for x in e], r)
    c.talk(msg("m1", a) + msg("m2", b))
    r = [got(n)]
    os.truncate(c.path, len(msg("m1", a)) - 1)
    r.append(got(n))
    c.put("\n", "a")
    r.append(got(n))
    check("a cut that takes only a line's end, written again: not twice",
          r == [models((M1, ab))] * 3, r)
    c.talk(msg("m1", a) + msg("m2", a))
    got(n)
    with open(c.path, "r+") as f:       # cut and grown between two looks
        f.write(msg("m4", a) + msg("m5", b) + user() + user("w" * 2000))
    r = got(n)
    check("cut and grown past the last look, no line starts there: all anew",
          r == models((M1, ab)), r)
    # a line ends where the last look did, too: only the inode tells
    pad = os.path.getsize(c.path) - len(msg("m6", b) + user(""))
    with open(c.path + ".t", "w") as f:
        f.write(msg("m6", b) + user("w" * pad) + user())
    os.rename(c.path + ".t", c.path)
    r = got(n)
    check("another file under the same name: all anew", r == models((M1, b)),
          r)

    # /clear: the old one's last lines, written after the last look, count
    c.talk(msg("m1", a))
    r = [got(n)]
    c.put(msg("m2", b), "a")
    old = c.path
    c.talk(msg("n1", b, model=M2, t=time.time() + 1), fresh=False)
    r.append(got(n))
    check("/clear: the counts stay, the old file's last lines and the new "
          "file are added", r == [models((M1, a)), models((M1, ab), (M2, b))],
          r)
    with open(old, "a") as f:
        f.write(msg("m3", a))
    r = got(n)
    check("the old conversation is not followed on", r ==
          models((M1, ab), (M2, b)), r)

    # a background subagent outlives the /clear, until it is quiet; a line
    # the main transcript never ended is no growth
    c.talk(msg("m1", a) + '{"type":')
    c.agent("abg", msg("s1", a))
    old, r = c.path, [got(n)]
    c.talk(msg("n1", b, t=time.time() + 1), fresh=False)
    r.append(got(n))
    sub = os.path.join(old[:-6], "subagents", "agent-abg.jsonl")

    def more(i):
        with open(sub, "a") as f:
            f.write(msg(i, b, t=time.time() + 1))
    more("s2")
    r += [got(n), got(n)]
    more("s3")
    r.append(got(n))
    e = [tuple(2 * x + k * y for x, y in zip(a, b)) for k in range(4)]
    check("a subagent of the conversation before /clear goes on: counted",
          r == [models((M1, e[k])) for k in (0, 1, 2, 2, 3)], r)
    s = [open(p).read()]
    os.utime(sub, (time.time() - 1900,) * 2)
    r = [got(n)]
    s.append(open(p).read())
    more("s4")
    r.append(got(n))
    check("quiet for 30 minutes: no longer looked at",
          "\no " + old + "\n" in s[0] and "\no " not in s[1] and
          r == [models((M1, e[3]))] * 2, (r, s))

    # another session resumes it: its subagents are that one's now (#976).
    # Only touched it is still ours; idle: its last write before the window
    for idle in (0, 1):
        t = NOW - 30 * 3600 if idle else NOW - 60
        c.talk(msg("m1", a, t=t))
        os.utime(c.path, (t, t))
        c.agent("abg", msg("s1", a))
        old, r = c.path, [got(n)]
        sub = os.path.join(old[:-6], "subagents", "agent-abg.jsonl")
        c.talk(msg("n1", b, t=time.time() + 1), fresh=False)
        r.append(got(n))
        if not idle:
            os.utime(old)
        more("s2")
        r.append(got(n))
        with open(old, "a") as f:
            f.write(msg("m2", b, t=time.time() + 1))
        more("s3")
        r.append(got(n))
        s = open(p).read()
        more("s4")
        r.append(got(n))
        w = [tuple((2 - idle) * x + k * y for x, y in zip(a, b))
             for k in range(3)]
        check("the conversation before /clear%s resumed elsewhere: its "
              "subagents no longer count" % (", idle for 30 h," * idle),
              r == [models((M1, w[k])) for k in (0, 1, 2, 2, 2)] and
              "\no " not in s, (r, s))

    # the agent gone while one still wrote: the key stays; the same back again
    c.talk(msg("m1", a))
    c.agent("abg", msg("s1", a))
    got(n)
    os.rename(c.rec, c.rec + ".away")
    r, s = [got(n)], open(p).read()
    os.rename(c.rec + ".away", c.rec)
    r.append(got(n))
    check("the agent gone, a subagent's file new: the key stays, and back",
          r == [models((M1, e[0]))] * 2 and "\no " in s and
          "\np " not in s and "\no " not in open(p).read(), (r, s))

    # a fork: a new file holding copies of old lines (birth time: macOS)
    c.talk(msg("m1", a))
    got(n)
    c.talk(msg("m1", a) + msg("m9", b, t=time.time() + 1), fresh=False)
    r = got(n)
    twice = tuple(2 * x + y for x, y in zip(a, b))
    check("a fork's copied lines are not counted again",
          r == models((M1, ab if sys.platform == "darwin" else twice)), r)
    c.talk(msg("m1", a) + msg("m9", b, t=time.time() + 1))
    r = got(n)
    check("the first look counts a fork's copied lines", r ==
          models((M1, ab)), r)

    # nothing new: the same file, a newer time; stale: no key
    ino = os.stat(p).st_ino
    t0 = int(time.time())
    os.utime(p, (t0 - 590, t0 - 590))
    r = usage(n)
    check("read 590 s ago: still there, at says so",
          r and r["at"] == t0 - 590, r)
    os.utime(p, (NOW - 700, NOW - 700))
    r = [usage(n)]
    r.append(got(n))
    check("read 700 s ago: no key; the next pass brings it back, not written "
          "again", r == [None, models((M1, ab))] and
          os.stat(p).st_ino == ino and usage(n)["at"] >= NOW, r)

    # whatever is no whole, well formed file: no key, then filled anew
    good = open(p).read()
    f = re.search(r"^f .*$", good, re.M).group(0)
    bad = {
        "empty": "", "cut": good[:len(good) // 2], "no end": good[:-2],
        "past the end": good + "e\n", "version": good.replace("e 1 ", "e 2 "),
        "source": good.replace("dch-usage 1 0", "dch-usage 1 2"),
        "marked part": good.replace("usage 1 0 0", "usage 1 0 1"),
        "a NUL": good.replace("p /", "p \0"), "a line": "x 1\n".join(
            good.split("m ", 1)), "word": good.replace("\ns ", "\ns x"),
        "too big": re.sub(r"(\ns \d+ 0 )\d+", r"\g<1>1000000000001", good),
        "overflow": re.sub(r"(\ns \d+ 0 )\d+", r"\g<1>18446744073709551619",
                           good),
        "short": re.sub(r"(\ns .*) \d+\n", r"\1\n", good),
        "no model": re.sub(r"\ns (\d+) 0 ", r"\ns \1 1 ", good),
        "control": good.replace(" claude", " \x1bclaude"),
        "17 models": good.replace("\nm ", "\nm 0 0 0 0 0 0 a" * 16 + "\nm "),
        "a sum too big": re.sub(r"(\nm )\d+", r"\g<1>145000000000001", good),
        "a short sum": re.sub(r"(\nm )\d+ ", r"\1", good),
        "only sums": good[:good.index("\np ") + 1],
        "file line": good.replace(f, f.rsplit(" ", 1)[0]),
        "file's model": good.replace(f, re.sub(r" 0 (\S+)$", r" 9 \1", f)),
    }
    for how, s in bad.items():
        with open(p, "w") as o:
            o.write(s)
        # a list reads no further than the sums: damage behind them, which
        # no rename leaves, is the next pass's to find
        far = how in ("cut", "no end", "past the end", "a NUL", "word",
                      "too big", "overflow", "short", "no model", "file line",
                      "file's model")
        r = [usage(n), got(n)]
        check("a broken side file (%s): %s, then filled anew" % (
              how, "the sums" if far else "no key"),
              s != good and (r[0] and r[0]["models"]) == (
                  models((M1, ab)) if far else None) and
              r[1] == models((M1, ab)), r)
    os.unlink(p)
    os.symlink("/dev/null", p)
    check("a symlink there: no key", usage(n) is None)
    os.unlink(p)

    # the transcript away: nothing looked at, the last look's time stays
    got(n)
    os.utime(p, (NOW - 300, NOW - 300))
    mine = c.path
    c.put(user(), "a")
    os.chmod(mine, 0)
    r = got(n)
    check("the transcript cannot be read: at does not move",
          os.getuid() == 0 or (r and usage(n)["at"] == NOW - 300), usage(n))
    os.chmod(mine, 0o600)

    # back to the shell: what it wrote last counts, the counts stay
    c.put(msg("m10", b, t=time.time() + 1), "a")
    os.rename(c.rec, c.rec + ".away")
    r = [got(n)]
    check("the agent gone: its last lines are read, the key stays",
          r[0] == models((M1, tuple(x + y for x, y in zip(ab, b)))), r)
    s = re.sub(r"\ns \d+ ", "\ns %d " % (NOW // 600 - 146), open(p).read())
    with open(p, "w") as o:
        o.write(s)
    r = got(n)
    check("the agent gone and the window empty: no key, no file",
          r is None and not os.path.exists(p), r)
    os.rename(c.rec + ".away", c.rec)


def codex():
    tid = "019a2222-3333-7444-8555-666677778801"
    home = os.path.join(HOME, ".codex")
    day = os.path.join(home, "sessions", "2026", "11", "10")
    snaps = os.path.join(home, "shell_snapshots")
    fake = os.path.join(T, "cbin", "codex")
    for d in (home, day, snaps, os.path.dirname(fake)):
        os.makedirs(d, mode=0o700, exist_ok=True)
    r = subprocess.run(os.environ.get("CC", "cc").split() + [
        "-O1", "-o", fake, os.path.join(HERE, "fake_codex.c")],
        capture_output=True, text=True)
    log = os.path.join(T, "ux.log")
    q = dch("--spawn", "ux", "--size", "80x24", "--cwd", T, fake,
            env=dict(LONG, FAKE_CODEX_LOG=log))
    g = wait_for(lambda: os.path.exists(log) and
                 open(log).read().endswith("\n") and open(log).read().split())
    check("fake codex runs", q.returncode == 0 and g, r.stderr + q.stderr)
    with open(os.path.join(snaps, tid + ".1.sh"), "w") as f:
        f.write("# Snapshot file\nexport DCH_SESSION=ux\n"
                "export DCH_NATIVE_BRIDGE_ID=%s\n" % g[1])
    os.chmod(f.name, 0o600)
    path = os.path.join(day, "rollout-2026-11-10T10-00-00-%s.jsonl" % tid)

    def line(typ, payload, t=NOW - 60):
        return js({"timestamp": ts(t), "type": typ, "payload": payload})

    def ctx(m):
        return line("turn_context", {"cwd": T, "model": m})

    def tok(i, cached, o, t=NOW - 60, last=None):
        u = {"input_tokens": i, "cached_input_tokens": cached,
             "output_tokens": o, "reasoning_output_tokens": 1,
             "total_tokens": i + o}
        return line("event_msg", {"type": "token_count", "info": {
            "total_token_usage": u, "last_token_usage": dict(
                u, **dict(zip(("input_tokens", "cached_input_tokens",
                               "output_tokens"), last or (i, cached, o))))}},
            t)

    def put(body, mode="a"):
        with open(path, mode) as f:
            f.write(body)
        return got("ux")

    def cx(*v):
        return [dict(zip(("model", "input", "output", "cache_read"), x))
                for x in v]

    null = line("event_msg", {"type": "token_count", "info": None})
    r = put(line("session_meta", {"id": tid, "cwd": T}) + ctx("gpt-a") +
            null + tok(1000, 600, 50, NOW - 30 * 3600) +
            tok(1500, 700, 80) + tok(1500, 700, 80), "w")
    check("codex: the total's growth since before the window, a repeat "
          "nothing, input without the cached", r ==
          cx(("gpt-a", 400, 30, 100)) and usage("ux")["source"] == "codex",
          usage("ux"))
    r = put(tok(1500, 700, 80))
    check("codex: the same total again, in a later pass: nothing", r ==
          cx(("gpt-a", 400, 30, 100)), r)
    r = put(tok(1510, 700, 81) + ctx("gpt-b"))
    r = [r, put(tok(1610, 750, 91))]
    check("codex: the model changes between turns, and passes", r ==
          [cx(("gpt-a", 410, 31, 100)),
           cx(("gpt-a", 410, 31, 100), ("gpt-b", 50, 10, 50))], r)
    r = put(tok(200, 150, 5) + tok(210, 190, 6))
    check("codex: a total that falls starts anew, cached over input is 0",
          r == cx(("gpt-a", 410, 31, 100), ("gpt-b", 100, 16, 240)), r)
    # a fork: the parent's lines copied in, stamped anew all at once; or not
    # copied, its first total holding the parent's
    keep, was = open(path).read(), open(sock("ux") + ".usage").read()
    fork = line("session_meta", {"id": tid, "cwd": T, "forked_from_id": tid},
                NOW - 60) + ctx("gpt-a")
    r = []
    for body in (tok(5000, 0, 50, NOW - 60) + tok(9000, 0, 90, NOW - 59,
                                                  (4000, 0, 40)), ""):
        os.unlink(sock("ux") + ".usage")
        r.append(put(fork + body + tok(9100, 60, 97, NOW - 30, (100, 60, 7)),
                     "w"))
    check("codex: a fork's copied counts and its parent's total: not counted",
          r == [cx(("gpt-a", 40, 7, 60))] * 2, r)
    # cut: resumed from there its total is lower, only its last call is new;
    # a Codex that still runs goes on from the total it had
    r, base = [], ctx("gpt-a") + tok(1000, 0, 100, last=(200, 0, 20))
    for t in ((1200, 0, 110), (1700, 0, 160)):
        os.unlink(sock("ux") + ".usage")
        put(base + tok(1600, 0, 150, last=(600, 0, 50)), "w")
        os.truncate(path, len(base))
        r.append(put(""))
        r.append(put(tok(*t, last=(200 if t[0] == 1200 else 100, 0, 10))))
    check("codex: a rollout cut shorter: the counts stay, the next call adds",
          r == [cx(("gpt-a", i, o, 0)) for i, o in (
              (800, 70), (1000, 80), (800, 70), (900, 80))], r)
    with open(path, "w") as f:
        f.write(keep)
    with open(sock("ux") + ".usage", "w") as f:
        f.write(was)

    # the session's agent is a Codex now: a Claude's counts go
    p = sock("ux") + ".usage"
    s = open(p).read()
    with open(p, "w") as f:
        f.write(s.replace("dch-usage 1 1", "dch-usage 1 0"))
    r = got("ux")
    check("another agent in the session: only its own counts",
          usage("ux")["source"] == "codex" and
          r == cx(("gpt-a", 410, 31, 100), ("gpt-b", 100, 16, 240)), r)


def side(c):
    """The master's own tick; rename, kill, revive."""
    b = (1, 2, 3, 4, 5)
    fast = dict(ENV, DCH_QUESTIONS_TICK_MS="300")
    r = dch("--spawn", "us", "sh", "-c", "sleep 300", env=fast)
    time.sleep(1.5)
    check("a shell: no key", r.returncode == 0 and usage("us") is None and
          not os.path.exists(sock("us") + ".usage"), r.stderr)
    text = ("dch-usage 1 0 0\nm 1 2 3 4 5 0 %s\ns %d 0 1 2 3 4 5 0\ne\n"
            % (M1, NOW // 600))

    def put():
        with open(sock("us") + ".usage.t", "w") as f:
            f.write(text)
        os.rename(f.name, sock("us") + ".usage")
        os.utime(sock("us") + ".usage", (NOW - 700, NOW - 700))
    put()
    r = wait_for(lambda: usage("us"), 10)
    check("the master's own pass keeps it fresh", r and
          r["models"] == models((M1, b)), r)
    dch("-m", "us", "other")
    r = rows().get("us", {})
    check("renamed: the key stays", r.get("alias") == "other" and
          r.get("usage", {}).get("models") == models((M1, b)), r)
    dch("-k", "us")
    left = glob.glob(sock("us") + ".usage*")
    check("killed: the side file goes", not left, left)
    # a file an earlier master of the name left
    with open(sock("us") + ".usage", "w") as f:
        f.write(text)
    dch("--spawn", "us", "sh", "-c", "sleep 300", env=LONG)
    r = rows().get("us", {"none": 1})
    check("a new session of the name: no key from the one before",
          r.get("name") == "us" and "usage" not in r, r)
    # a master that got SIGKILL leaves it, dch -k takes it
    m = subprocess.run(["pgrep", "-f", "--", "--master-of " + sock("us")],
                       capture_output=True, text=True).stdout.split()
    with open(sock("us") + ".usage", "w") as f:
        f.write(text)
    if len(m) == 1:
        os.kill(int(m[0]), signal.SIGKILL)
        time.sleep(0.5)
    left = os.path.exists(sock("us") + ".usage")
    dch("-k", "us")
    check("its master killed hard: dch -k takes the file", len(m) == 1 and
          left and not os.path.exists(sock("us") + ".usage"), m)
    # the program ends by itself: the master takes it
    dch("--spawn", "ue", "sh", "-c", "read x", env=LONG)
    with open(sock("ue") + ".usage", "w") as f:
        f.write(text)
    dch("--send", "ue", "x\r")
    check("the program ended: the side file goes", wait_for(
        lambda: not os.path.exists(sock("ue")) and
        not os.path.exists(sock("ue") + ".usage")), glob.glob(sock("ue") + "*"))


def remote(c):
    n = c.n
    fake = os.path.join(T, "fakets")
    os.makedirs(fake)
    fake_ts(fake)
    for name, o in (("status.json", OWNER), ("whois.json", whois(42))):
        with open(os.path.join(fake, name), "w") as f:
            json.dump(o, f)
    log = os.path.join(T, "serve.log")
    env = dict(LONG, PATH=fake + ":/usr/bin:/bin", DCH_SERVE_TEST_LOOPBACK="1",
               DCH_SERVE_TEST_USAGE_MS="25000")
    a, b = (3, 40, 500, 6000, 70000), (1, 2, 3, 4, 5)
    c.talk(msg("m1", a) + msg("m2", b, model=M2, cache_creation="drop"))
    onepass(n)
    here = usage(n)
    with open(log, "w") as f:
        sp = subprocess.Popen([DCH, "serve", "--bind", "127.0.0.1", "--port",
                               "0"], env=env, stdin=subprocess.DEVNULL,
                              stdout=subprocess.DEVNULL, stderr=f)
    try:
        m = wait_for(lambda: re.search(r"listening on 127\.0\.0\.1:(\d+)",
                                       open(log).read()), 30)
        check("dch serve listens", bool(m), open(log).read())
        if not m:
            return
        port = int(m.group(1))
        cli = os.path.join(T, "cli")
        os.makedirs(cli)
        ce = dict(ENV, XDG_RUNTIME_DIR=cli, DCH_REMOTE_BOX_MS="8000",
                  PATH=env["PATH"])
        H = ("--hosts", "srv=127.0.0.1:%d" % port)
        r = rows("--remote", *H, env=ce).get(n, {})
        check("--ls-json --remote: the row has the host's key, whole",
              here and r.get("usage") == here and list(r)[-1] == "cwd", r)
        r = dch("--host", "srv", "--ls-json", *H, env=ce)
        x = [x for x in json.loads(r.stdout or "[]") if x["name"] == n]
        check("--host srv --ls-json: the same key",
              x and x[0].get("usage") == here, (r.stdout[-600:], r.stderr))

        # a watch: a later look alone is no news, but goes along with some
        s = socket.create_connection(("127.0.0.1", port), 10)

        def send(t, o):
            d = json.dumps(o).encode()
            s.sendall(struct.pack(">BI", t, len(d)) + d)

        def frame(secs):
            s.settimeout(secs)
            try:
                d = b""
                while len(d) < 5 or len(d) < 5 + struct.unpack(
                        ">BI", d[:5])[1]:
                    k = s.recv(5 - len(d) if len(d) < 5 else 5 + struct.unpack(
                        ">BI", d[:5])[1] - len(d))
                    if not k:
                        return None
                    d += k
                return {x["name"]: x for x in json.loads(d[5:])}
            except socket.timeout:
                return None
        send(0x2e, {"device_id": "u965"})
        r = frame(10)
        check("watch: the first list has the key",
              r and r.get(n, {}).get("usage") == here, r)
        c.put(msg("m3", a, t=time.time()), "a")
        # the fake's title and state settle first: drain, then change usage
        while frame(5):
            pass
        time.sleep(1.1)
        onepass(n)
        now = usage(n)
        r = frame(6)
        check("watch: only the usage moved: no push", now != here and
              r is None, r)
        dch("-m", n, "news")
        r = last = frame(10)
        check("watch: other news brings the usage along",
              r and r.get(n, {}).get("alias") == "news" and
              r[n].get("usage") == now, r)
        while r := frame(5):
            last = r
        time.sleep(1.1)
        onepass(n)
        now = usage(n)
        t0 = time.time()
        while not (r := frame(40)) and time.time() - t0 < 60:
            pass            # {}: a heartbeat
        r, t0 = r or {}, time.time() - t0
        check("watch: the usage alone goes after a while (%d s)" % t0,
              r.get(n, {}).get("usage") == now and t0 > 5 and
              r == {k: dict(v, usage=now) if k == n else v
                    for k, v in last.items()}, (r, now, last))
        s.close()
    finally:
        sp.terminate()
        sp.wait(10)


def main():
    global SOCKS
    dch("--spawn", "u0", "sh", "-c", "sleep 600", env=LONG)
    SOCKS = next(d for d, _, _ in os.walk(T)
                 if os.path.exists(os.path.join(d, "u0.sock")))
    c = Claude("uc")
    claude(c)
    window(c)
    files(c)
    codex()
    side(c)
    remote(c)
    kill_all()
    print("%s: %d failure(s)" % (os.path.basename(__file__), fails[0]))
    return 1 if fails[0] else 0


if __name__ == "__main__":
    try:
        rc = main()
    finally:
        kill_all()
        shutil.rmtree(T, ignore_errors=True)
    sys.exit(rc)
