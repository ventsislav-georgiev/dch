"""dch --path-use --json [--timeout <ms>] <folder>...: which sessions still
use a folder (#944, for Prosper #2901). Read only.

Synthetic transcripts, planted history records and stand-in programs alone;
no real Claude or Codex. Covers: how a transcript writes a path (both /tmp
forms, ~/, $HOME/, JSON escapes, JSON in JSON) and what is another path; a
name across a read block's border; `last` over a session's files, a line
with no timestamp; subagents with no meta file or ended long ago; each how
(cwd, process, shell with its subagent, mentioned) of a live session, two of
one session; ended sessions --revive would start or refuse; a Codex's
rollouts, plain, compressed, and those of the threads it started; what
cannot be read is unknown, never none_seen; what an agent or a person named
apart from what only a tool's output listed (#945); the conversations no session
has, a plain claude's or codex's (#946); the time limit, signals, a closed
stdout, the one-at-a-time lock; nothing written; the usage errors; a folder
newer than a transcript.

Run:  python3 tests/path_use_test.py        (uses ./dch)
"""
import isolate  # noqa: F401  first (#930)
import calendar, fcntl, json, os, resource, shutil, signal, subprocess, sys
import tempfile, time, uuid

HERE = os.path.dirname(os.path.abspath(__file__))
DCH = os.path.abspath(os.environ.get("DCH", os.path.join(HERE, "..", "dch")))
SLACK = 3.0 if os.environ.get("DCH_TEST_NO_BUDGET") else 0.5
BLOCK = 1 << 20     # pathuse.c's
fails = 0
T = tempfile.mkdtemp(prefix="dchpu", dir="/tmp")    # /tmp/..., not its real path
REAL = os.path.realpath(T)
HOME = os.path.join(REAL, "home")
W = os.path.join(T, "w")
SOCK = os.path.join(REAL, "dch-%d" % os.getuid())
STATE = os.path.join(REAL, "state")
REC = os.path.join(STATE, "dch", "sessions", SOCK.replace("/", "-"))
PROJ = os.path.join(HOME, ".claude", "projects", "-p")
SESS = os.path.join(HOME, ".claude", "sessions")
CODEX = os.path.join(HOME, ".codex")
DAY = os.path.join(CODEX, "sessions", "2026", "11", "10")
GO = os.path.join(REAL, "go")
OK = os.path.join(REAL, "okdir")
for _d in (HOME, W, SOCK, REC, PROJ, SESS, DAY, GO, OK):
    os.makedirs(_d, mode=0o700)
ENV = {k: v for k, v in os.environ.items()
       if not k.startswith(("DCH_", "CLAUDE", "CODEX", "Malloc"))}
ENV.update(HOME=HOME, XDG_RUNTIME_DIR=REAL, XDG_STATE_HOME=STATE, TMPDIR=REAL,
           DCH_CONFIG=os.path.join(REAL, "config"), DCH_LOGIN_ENV="0",
           DCH_NO_REMOTE="1", DCH_RECORD_MS="3600000", DCH_PERF_MS="3600000",
           SHELL="/bin/sh")
names = []


def check(msg, cond, extra=""):
    global fails
    print("  %s %s%s" % ("ok  " if cond else "FAIL", msg,
                         "" if cond else " (%s)" % (extra,)))
    if not cond:
        fails += 1


def until(fn, secs=15.0):
    end = time.time() + secs
    while time.time() < end:
        v = fn()
        if v:
            return v
        time.sleep(0.05)
    return fn()


def dch(*a, cwd=None):
    return subprocess.run([DCH] + list(a), capture_output=True, text=True,
                          timeout=90, env=ENV, cwd=cwd or REAL)


def use(*folders, ms=None):
    r = dch("--path-use", "--json", *(["--timeout", str(ms)] if ms else []),
            *folders)
    try:
        v = json.loads(r.stdout)
        assert r.returncode == 0 and [x["path"] for x in v] == list(folders)
        return v
    except (ValueError, AssertionError):
        check("an answer for %d folders" % len(folders), False,
              (r.returncode, r.stdout[:300], r.stderr[:300]))
        return [{"path": f, "use": None, "by": [], "complete": None}
                for f in folders]


def iso(t):
    return time.strftime("%Y-%m-%dT%H:%M:%S.250Z", time.gmtime(t))


def line(text, t=None, **kw):
    """A transcript line whose string holds text as it is (already JSON)"""
    d = json.dumps(dict(dict(type="user", cwd=OK), **kw))[:-1] + ',"t":"%s"' % text
    return d + (',"timestamp":"%s"}\n' % iso(t) if t else "}\n")


def write(p, text, mt=None):
    os.makedirs(os.path.dirname(p), exist_ok=True)
    with open(p, "wb") as f:
        f.write(text if isinstance(text, bytes) else text.encode())
    if mt:
        os.utime(p, (mt, mt))
    return p


def main_file(sid, text, mt=None):
    return write(os.path.join(PROJ, sid + ".jsonl"), text, mt)


def sub_file(sid, name, text, mt=None):
    return write(os.path.join(PROJ, sid, "subagents", name), text, mt)


def plant(name, cwd=OK, sid=None, codex=None, ended=None, file=None,
          home=CODEX, **kw):
    """An ended session's record"""
    now = int(time.time())
    r = dict(name=name, sock_dir=SOCK, alias="", cwd=cwd, argv=["claude"],
             started=now - 9000, updated=ended or now, end="signal 9",
             ended=ended or now)
    if sid:
        r["agent"] = dict(kind="claude", session_id=sid, name="", cwd=cwd,
                          launch=["claude"])
    if codex:
        r["codex"] = dict(thread_id=codex, home=home)
    r.update(kw)
    p = os.path.join(REC, (file or name) + ".json")
    fd = os.open(p, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    with os.fdopen(fd, "w") as f:
        f.write(json.dumps(r, separators=(",", ":")) + "\n")
    return p


def kill(name):
    """End a session, and wait for its record: the master renames the ended
    one into place, maybe after its socket is gone"""
    dch("-k", name)
    until(lambda: not os.path.exists("%s/%s.sock" % (SOCK, name)) and
          all(x.endswith(".json") and
              json.load(open(os.path.join(REC, x))).get("ended")
              for x in os.listdir(REC)))


def gone(*paths):
    """Remove them. A folder again for a while: a session's bridge that still
    starts when the session ends makes <home>/sessions anew"""
    for p in paths:
        if not os.path.isdir(p):
            os.unlink(p)
            continue
        until(lambda: not (shutil.rmtree(p, ignore_errors=True) or
                           os.path.exists(p)))
        if os.path.exists(p):
            shutil.rmtree(p)


def new():
    return str(uuid.uuid4())


def hows(x):
    return sorted((b["name"], b["session"], b["how"]) for b in x["by"])


def zst(data):
    """A zstd frame of raw blocks (RFC 8878), window 8 MB; one of the same byte
    all over is written as that byte"""
    out, k = b"\x28\xb5\x2f\xfd\x00\x68", 0
    while True:
        b = data[k:k + 65536]
        k += 65536
        last = k >= len(data)
        rle = len(b) > 1 and b == b[:1] * len(b)
        out += (len(b) << 3 | rle << 1 | last).to_bytes(3, "little") + (
            b[:1] if rle else b)
        if last:
            return out


def tree(*dirs):
    """Every name below, with what a write changes"""
    v = {}
    for d in dirs:
        for r, ds, fs in os.walk(d):
            for f in ds + fs:
                if f.endswith(".act"):
                    continue    # a live master's stamp of its output
                s = os.lstat(os.path.join(r, f))
                v[os.path.join(r, f)] = (s.st_size, s.st_mtime_ns, s.st_ino)
    return v


def matching():
    """One ended session; case by case a folder and a text that names it"""
    sid, now = new(), int(time.time())
    p = W + "/"         # /tmp/dchpuX/w/
    r = REAL + "/w/"
    t = r[len(os.path.realpath("/tmp")):]       # /dchpuX/w/
    q = p.replace("/", "\\/")
    h = HOME + "/"
    big = "\U0001F600"
    yes = [
        (p + "plain", "see " + p + "plain now"),
        (p + "asreal", "see " + os.path.realpath("/tmp") + t + "asreal"),
        (r + "astmp", "see /tmp" + t + "astmp"),
        ("/var/zz" + t + "v1", "in /private/var/zz" + t + "v1 now"),
        ("/private/var/zz" + t + "v2", "in /var/zz" + t + "v2 now"),
        (p + "inside", "cat " + p + "inside/a/b.c"),
        (p + "dot", "it is in " + p + "dot."),
        (p + "dotnl", "it is in " + p + "dotnl.\\nThen"),
        (p + "comma", "in " + p + "comma, and"),
        (p + "colon", p + "colon:12: error"),
        (p + "quote", "cd \\\"" + p + "quote\\\" ok"),
        (p + "newline", "a\\n" + p + "newline\\nb"),
        (p + "tab", "a\\t" + p + "tab\\tb"),
        (p + "nested", "{\\\"a\\\":\\\"x\\\\n" + p + "nested\\\\n\\\"}"),
        (p + "slashes", "in " + q + "slashes\\/f"),
        (p + "slashes2", "in " + p.replace("/", "\\\\\\/") + "slashes2"),
        (p + "caf\u00e9-u", "in " + p + "caf\\u00e9-u end"),
        (p + "caf\u00e9-r", "in " + p + "caf\u00e9-r end"),
        (p + "caf\u00e9/kid", "in " + p + "caf\\u00E9/kid end"),
        (p + big + "smile", "in " + p + "\\ud83d\\ude00smile end"),
        (p + "end" + big, "in " + p + "end\\ud83d\\ude00/f"),
        (p + 'qu"ote', "in " + p + 'qu\\"ote end'),
        (p + "back\\slash", "in " + p + "back\\\\slash end"),
        (p + "sp ace", "cd " + p + "sp\\\\ ace"),
        (p + "sp ace2", "cd " + p + "sp ace2"),
        (h + "tilde1", "cd ~/tilde1 now"),
        (h + "homev1", "cd $HOME/homev1/x"),
        (h + "homev2", "cd \\\"${HOME}/homev2\\\""),
        (h + "homea", "cd " + h + "homea"),
        (p + "url", "file://" + p + "url"),
        (p + "flag", "cc -I" + p + "flag x.c"),
        (p + "diff", "diff --git a" + p + "diff/f b/x"),
        (p + "at", "read @" + p + "at"),
        (p + "colour", "\\u001b[1;36m" + p + "colour\\u001b[0m"),
        (p + "bell", "x\\u0007" + p + "bell"),
        (p + "md", "**" + p + "md** or _" + p + "md_"),
        (p + "arrow", "\u2192" + p + "arrow\u2026"),
        (p + "redir", "x 2>" + p + "redir"),
        (p + "x", "a one letter name " + p + "x"),
        (p + "\u00e9", "no plain letters " + p + "\\u00e9"),
        (p + "norm/a/../b//", "in " + p + "norm/b"),
        (p + "keys/", '","cwd":"' + p + 'keys","z":"'),
        # a run of "/" and "/./" is one "/"
        (p + "run1", "ls: " + p[:-1] + "//run1: x"),
        (p + "run2", "in /tmp//" + p[5:] + "run2/f"),
        (p + "run3", "in " + p + "./run3/f"),
        (p + "run4", "in " + q + "\\/.\\/run4"),
        (p + "run5/in", "in " + p + "run5//./in"),
        (p + "run6/in", "in " + p + "run6\\u002f\\/in"),
        (p + "run7", "in /tmp\\u002F/" + p[5:] + "run7"),
        (p + "r2", "in " + p[:-1] + "\\u002Fr2"),
        (p + "run8", "in /." + p + "run8 now"),
        (p + "run9", "in \\/\\/." + p + "run9 now"),
        (h + "run10", "cd ~//run10"),
        (p + "r1", "in " + p[:-1] + "//r1/a"),
        # ... after the part that is looked for, too: the last is too short
        (p + "fwd1/x", "in " + p + "fwd1//./x now"),
        (p + "fwd2/'x", "in " + p + "fwd2/'x now"),
        # a quote inside the path
        (h + "qh1", "cd \\\"$HOME\\\"/qh1 && ls"),
        (h + "qh2", "cd \"${HOME}\"/qh2 && ls".replace('"', '\\"')),
        (h + "qh3", "ls ~/'qh3'"),
        (p + "qh4 dir", "cd " + p + "\\\"qh4 dir\\\""),
        (p + "qh5/in", "cd " + p + "'qh5'/in"),
        (p + "qh6/in", "cd \\\"" + p + "qh6/\\\"in"),
        (p + "q7", "cd " + p + "'q7'"),
        (p + "q8", "cd " + p + "\\\"q8\\\""),
        (p + "'own1", "in " + p + "'own1 now"),
        (p + "own2'/in", "in " + p + "own2'/in now"),
        # a terminal sequence's end before it
        (p + "csi1", "\\u001b[35m\\u001b[K" + p + "csi1\\u001b[m"),
        (p + "csi2", "\\r\\u001b[2K" + p + "csi2/f"),
        (p + "csi3", "\\u001b[200~" + p + "csi3"),
        (p + "csi4", "\\u001b[?25h" + p + "csi4"),
        # text of a script with no spaces
        (p + "cjk1", "see " + p + "cjk1\u306b\u3042\u308b"),
        (p + "cjk2", "\u8bf7\u770b" + p + "cjk2 "),
        (p + "cjk3", "see " + p + "cjk3\\u306b"),
        (p + "cjk4", "see " + p + "cjk4.\u8bf7"),
        (p + "cyr1", "in " + p + "cyr1\u044f"),
        # a local URL
        (p + "url1", "file://localhost" + p + "url1/f"),
        (p + "url2", "vscode://file" + p + "url2:12"),
        (p + "url3", "file://some-mac.local" + p + "url3"),
        (p + "url4", "file:\\/\\/localhost" + q + "url4"),
        (p + "url5", "sftp://some.host/" + p + "url5"),
    ]
    no = [
        (p + "nx", "in " + p + "nxy and " + p + "nx2"),
        (p + "ndash", "in " + p + "ndash-2"),
        (p + "ndot", "in " + p + "ndot.old and " + p + "ndot.."
                     "x and " + p + "ndot_b"),
        (p + "nin", "in /foo" + p + "nin and /a" + p + "nin/b"),
        (p + "nrel", "in foo" + p + "nrel, ." + p + "nrel, .." + p + "nrel"),
        (p + "nrel2", "a\\nfoo" + p + "nrel2 and ~" + p + "nrel2"),
        (p + "nvar", "in $ROOT" + p + "nvar"),
        (p + "nup", "in " + p[:-1]),
        (h + "ntil", "cd ~/ntilx and x~/ntil and $HOME/ntil-2"),
        (p + "ncase", "in " + p + "Ncase"),
        (p + "none", "nothing"),
        (p + "nrun", "in /foo/" + p + "nrun and /foo/." + p + "nrun"),
        (p + "nweb", "in https://some.host" + p + "nweb"),
        (p + "nhigh", "in /foo/\u770b" + p + "nhigh and " + p + "nhigh-\u044f"),
        (p + "nsemi", "a;c" + p + "nsemi and [~" + p + "nsemi"),
        (p + "nquo", "in " + p + "'nquoz' and " + p + "a'nquo'"),
    ]
    main_file(sid, "".join(line(x, now - 50) for _, x in yes + no))
    rec = plant("match", sid=sid)
    fs = [f for f, _ in yes + no]
    res = use(*fs[:64]) + use(*fs[64:])
    for (f, x), a in zip(yes, res):
        check("names %s: %s" % (f, x), hows(a) == [
            ("match", "revivable", "named")] and a["complete"] and
            a["use"] == "revivable" and a["by"][0].get("last") == now - 50 and
            a["by"][0].get("id") == sid, a)
    for (f, x), a in zip(no, res[len(yes):]):
        check("does not name %s: %s" % (f, x), a["use"] == "none_seen" and
              a["by"] == [] and a["complete"], a)

    # one folder a call: alone in the table as among 53
    for f, x, want in [(yes[0] + (1,)), (yes[37] + (1,)), (yes[38] + (1,)),
                       (no[0] + (0,))]:
        check("alone: %s" % x, bool(use(f)[0]["by"]) == bool(want))

    # names with no three plain letters in a row, in no other call: they
    # are looked for another way
    main_file(sid, line("cd /q now, /\\u00e9/z; /qq /x/q", now - 50))
    r = use("/q", "/\u00e9", "/\u00e9/z", "/q/z", "/x/z")
    check("short names", [len(x["by"]) for x in r] == [1, 1, 1, 0, 0], r)
    main_file(sid, line("cd //q now, '/a'/./\\\"b\\\"", now - 50))
    r = use("/q", "/a/b", "/c")
    check("short names, a slash run and quotes", [len(x["by"]) for x in r] ==
          [1, 1, 0], r)

    # names of two letters are looked for by themselves, not by the "/tmp"
    # before them: 64 cost about what one does
    main_file(sid, line("/tmp/zz9 " * 11000, now - 50) * 320)     # 32 MB

    def cpu(*fs):
        a = resource.getrusage(resource.RUSAGE_CHILDREN)
        r = use(*fs)
        b = resource.getrusage(resource.RUSAGE_CHILDREN)
        check("%d short names: none" % len(fs),
              all(x["use"] == "none_seen" for x in r), r[0])
        return b.ru_utime - a.ru_utime
    one, all_ = cpu("/tmp/w0"), cpu(*["/tmp/" + a + b for a in "stuvwxyq"
                                      for b in "01234567"])
    check("64 short names cost what one does (%.2f s, %.2f s)" % (one, all_),
          all_ < 3 * one + 0.1 or SLACK > 1)

    # a name on each border of two read blocks, at any place in it
    size, fs, body = 9 * BLOCK + 12345, [], None
    one = line("z" * 99900, now - 50)
    body = bytearray((one * (size // len(one) + 1)).encode()[:size])
    for k, cut in enumerate((1, 8, 20, 24, 30, 33, 36, 40)):
        name = "border%d\u00e9" % k
        txt = (" " + q + "border%d\\u00e9 " % k).encode()
        at = size - (k + 1) * BLOCK - min(cut, len(txt) - 1)
        if b"\n" in body[at - 200:at + 300]:
            check("border fixture %d" % k, False)
        body[at:at + len(txt)] = txt
        fs.append(p + name)
    main_file(sid, bytes(body))
    for f, a in zip(fs, use(*fs)):
        check("across a block border: " + f, len(a["by"]) == 1 and
              a["by"][0].get("last") == now - 50, a)
    gone(rec, os.path.join(PROJ, sid + ".jsonl"))


def newest():
    """`last`, over a session's files"""
    sid, now = new(), int(time.time())
    a, b, c, d, e = (W + "/" + x for x in ("la", "lb", "lc", "ld", "le"))
    main_file(sid, line(a, now - 900) + line(a, now - 800) +
              line(b, now - 700) + line("x", now - 60) +
              '{"snapshot":{"timestamp":"%s","f":"%s"}}\n' % (iso(now), c) +
              line(d, now - 650) + line(d) + line("x", now - 50),
              now - 50)
    # no meta file, and one that ended long ago; a folder below, too
    sub_file(sid, "agent-aNOMETA.jsonl", line(a, now - 600) +
             line(a, now - 500) + line("x", now - 400), now - 400)
    sub_file(sid, "agent-aOLD.jsonl", line(b, now - 90000) +
             line(e, now - 90000), now - 90000)
    sub_file(sid, "agent-aOLD.meta.json", '{"finished":true}', now - 90000)
    # written after what the main one says of b, its own word is older
    sub_file(sid, "agent-aMID.jsonl", line(b, now - 5000), now - 600)
    sub_file(sid, "wf/one/agent-aDEEP.jsonl", line(W + "/lf", now - 300))
    rec = plant("last", sid=sid)
    r = use(a, b, c, d, e, W + "/lf")
    check("last: the newest line over all files, its subagent",
          [(x["how"], x.get("agent"), x.get("last")) for x in r[0]["by"]] ==
          [("named", "aNOMETA", now - 500)], r[0])
    check("last: the main transcript's is newer than an old subagent's",
          [(x.get("agent"), x.get("last")) for x in r[1]["by"]] ==
          [(None, now - 700)], r[1])
    check("a line whose only timestamp is nested has no last",
          len(r[2]["by"]) == 1 and "last" not in r[2]["by"][0], r[2])
    check("the newest line has no timestamp: no last, not an older one's",
          len(r[3]["by"]) == 1 and "last" not in r[3]["by"][0], r[3])
    check("a subagent that ended long ago",
          [(x.get("agent"), x.get("last")) for x in r[4]["by"]] ==
          [("aOLD", now - 90000)], r[4])
    check("a subagent in a folder below", [x.get("agent") for x in
                                           r[5]["by"]] == ["aDEEP"], r[5])
    # two blocks name it: the later one's
    main_file(sid, line(a, now - 30) + line("y" * (2 * BLOCK), now - 25) +
              line(a, now - 20) + line("x", now - 9))
    r = use(a)[0]
    check("named in two blocks", [x.get("last") for x in r["by"]] ==
          [now - 20], r)
    # a line longer than a block, its timestamp after the text
    main_file(sid, line("y" * BLOCK + a + "y " + a + " " + "y" * (3 * BLOCK),
                        now - 10) + line("x", now - 9))
    r = use(a)[0]
    check("a line of 4 MB: its own timestamp",
          [x.get("last") for x in r["by"]] == [now - 10], r)
    gone(rec, os.path.join(PROJ, sid + ".jsonl"), os.path.join(PROJ, sid))


def js(typ, t=None, **kw):
    """A line as Claude and Codex write it"""
    d = dict({"type": typ}, **kw)
    if t:
        d["timestamp"] = iso(t)
    return json.dumps(d, separators=(",", ":"), ensure_ascii=False) + "\n"


def result(text, t=None, **kw):
    """A user line with a tool's output: a shell command's, unless told"""
    kw.setdefault("toolUseResult", {"stdout": "", "stderr": ""})
    if kw["toolUseResult"] is None:
        del kw["toolUseResult"]
    return js("user", t, message={"role": "user", "content": [
        {"type": "tool_result", "tool_use_id": "toolu_1", "content": text}]},
        **kw)


ERR = {"toolUseResult": "Error: x"}


def said_by(role, t=None, **block):
    return js(role, t, message={"role": role, "content": [block]})


def att(t=None, **a):
    return js("attachment", t, attachment=a, cwd=OK)


def cx(typ, t=None, **payload):
    return js(typ, t, payload=payload)


def item(t=None, **i):
    return cx("event_msg", t, type="item_completed", item=i)


def ways(what, cases, put):
    """cases: (what holds it, "named" or "listed", its text by the folder);
    each a folder of its own, all in one session, put(text) its transcript"""
    fs = [W + "/way%s%d" % (what, k) for k in range(len(cases))]
    now = int(time.time())
    rec = put("".join(c[2](f, now - 1000 + k)
                      for k, (f, c) in enumerate(zip(fs, cases))))
    got = use(*fs[:64]) + (use(*fs[64:]) if fs[64:] else [])
    for k, (f, c, a) in enumerate(zip(fs, cases, got)):
        how, last = c[1], c[3] if len(c) > 3 else now - 1000 + k
        check("%s, %s: %s" % (what, c[0], how),
              [(b["how"], b.get("last")) for b in a["by"]] == [(how, last)] and
              a["use"] == ("revivable" if how == "named" else "listed") and
              a["complete"], (last, a))
    gone(*rec)


def named():
    """What an agent did or somebody said, apart from what a tool printed
    (#945)"""
    N, L, now = "named", "listed", int(time.time())
    sid = new()

    def claude(text):
        return [plant("way", sid=sid), main_file(sid, text)]
    sub = {"type": "tool_use", "id": "toolu_1", "name": "Agent"}
    bak = {"backupFileName": None, "version": 1, "realParentDir": "/x"}
    ways("Claude", [
        ("a tool's output", L, lambda f, t: result("a\n" + f + "\n", t)),
        ("... in blocks", L, lambda f, t: result(
            [{"type": "text", "text": "x"}, {"type": "text", "text": f}], t)),
        ("... its copy", L, lambda f, t: result(
            "x", t, toolUseResult={"stdout": f, "stderr": ""})),
        ("... its copy as one string", L, lambda f, t: result(
            "x", t, toolUseResult="Error: Exit code 1\nin " + f)),
        ("... a file's text", L, lambda f, t: result(
            f, t, toolUseResult={"type": "text", "file": {"content": f}})),
        ("... a search's", L, lambda f, t: result(
            f, t, toolUseResult={"numFiles": 1, "filenames": [f + "/a"]})),
        ("another error", N, lambda f, t: result(
            f, t, toolUseResult="Error: " + f)),
        ("a result with no copy", N, lambda f, t: result(
            f, t, toolUseResult=None)),
        ("... of an unknown tool", N, lambda f, t: result(
            f, t, toolUseResult={"message": f})),
        ("... of an MCP server", N, lambda f, t: result(
            f, t, toolUseResult=[{"type": "text", "text": f}])),
        ("two results in a line", N, lambda f, t: js(
            "user", t, toolUseResult={"stdout": ""}, message={"content": [
                {"type": "tool_result", "content": "x"},
                {"type": "tool_result", "content": f}]})),
        ("the person's words in output", N, lambda f, t: result(
            "Exit code 1\nThe user said: use " + f, t)),
        ("a command the person edited", N, lambda f, t: result(
            "The user edited the command of the tool call: cd " + f, t)),
        ("the cwd of a line with output", N, lambda f, t: result(
            "x", t, cwd=f)),
        ("output and cwd", N, lambda f, t: result(f, t, cwd=f + "/in")),
        ("a call's input", N, lambda f, t: said_by(
            "assistant", t, type="tool_use", id="t", name="Bash",
            input={"command": "ls " + f})),
        ("... deep in it, a key", N, lambda f, t: said_by(
            "assistant", t, type="tool_use", id="t", name="New",
            input={"a": [{f: 1}]})),
        ("a prompt to a subagent", N, lambda f, t: said_by(
            "assistant", t, input={"prompt": "work in " + f}, **sub)),
        ("the agent's text", N, lambda f, t: said_by(
            "assistant", t, type="text", text="in " + f)),
        ("its thinking", N, lambda f, t: said_by(
            "assistant", t, type="thinking", thinking="in " + f)),
        ("the person's text", N, lambda f, t: js(
            "user", t, message={"role": "user", "content": "in " + f})),
        ("... in a block beside output", N, lambda f, t: js(
            "user", t, message={"role": "user", "content": [
                {"type": "tool_result", "content": f},
                {"type": "text", "text": "in " + f}]})),
        ("output, after a text block", L, lambda f, t: js(
            "user", t, toolUseResult={"stdout": f}, message={"role": "user", "content": [
                {"type": "text", "text": "x"},
                {"type": "tool_result", "content": f}]})),
        ("a toolUseResult without a result", N, lambda f, t: js(
            "user", t, message={"role": "user", "content": [
                {"type": "text", "text": "x"}]},
            toolUseResult={"stdout": f})),
        ("an answer in the copy", N, lambda f, t: result(
            "x", t, toolUseResult={"questions": [], "answers": {"q?": f}})),
        ("a note to an answer", N, lambda f, t: result(
            "x", t, toolUseResult={"annotations": {"q?": {"notes": f}}})),
        ("an approved plan", N, lambda f, t: result(
            "x", t, toolUseResult={"plan": "in " + f})),
        ("... in their own words", N, lambda f, t: result(
            "The user responded: use " + f, t, toolUseResult={
                "questions": [], "answers": {}, "response": "use " + f})),
        ("an answer in the output", N, lambda f, t: result(
            'Your questions have been answered: "q?"="%s"' % f, t, **ERR)),
        ("... in older words", N, lambda f, t: result(
            'User has answered your questions: "q?"="%s"' % f, t, **ERR)),
        ("... in a block", N, lambda f, t: result([
            {"type": "text", "text": "Your questions have been answered: " +
             f}], t, **ERR)),
        ("why a call was refused", N, lambda f, t: result(
            "The user doesn't want to proceed with this tool use. the user "
            "said:\nuse " + f, t, **ERR)),
        ("... its copy", N, lambda f, t: result(
            "x", t, toolUseResult="Error: The user doesn't want to proceed. "
            "the user said:\nuse " + f)),
        ("why a subagent's was", N, lambda f, t: result(
            "Permission for this tool use was denied. The tool use was "
            "rejected (eg. if it was a file edit, the new_string was NOT "
            "written to the file). The user said:\nuse " + f, t, **ERR)),
        ("... in a block", N, lambda f, t: result([
            {"type": "text", "text": "Permission for this tool use was "
             "denied. The user said:\nuse " + f}], t, **ERR, is_error=True)),
        ("... its copy", N, lambda f, t: result(
            "x", t, toolUseResult="Error: Permission for this tool use was "
            "denied. The user said:\nuse " + f)),
        ("a subagent's plan", N, lambda f, t: result(
            "User has approved the plan. Your caller has not seen it: " + f,
            t, **ERR)),
        ("a plan the person edited", N, lambda f, t: result(
            "Go. The plan as the user edited it:\n" + f, t, **ERR)),
        ("... marked so", N, lambda f, t: result(
            "## Approved Plan (edited by user):\n" + f, t, **ERR)),
        ("an answer and a note", N, lambda f, t: result(
            'The user answered: "a". They also wrote: "%s"' % f, t, **ERR)),
        ("an edit the person changed", N, lambda f, t: result(
            "x", t, toolUseResult={
                "userModified": True, "structuredPatch": [], "newString": f})),
        ("... did not change", L, lambda f, t: result(
            "x", t, toolUseResult={
                "userModified": False, "structuredPatch": [], "newString": f})),
        ("a plan as approved", N, lambda f, t: result(
            "User has approved your plan. ## Approved Plan:\n" + f, t, **ERR)),
        ("a prompt in the queue", N, lambda f, t: js(
            "queue-operation", t, operation="enqueue", content="in " + f)),
        ("a queued prompt taken", N, lambda f, t: att(
            t, type="queued_command", prompt="in " + f)),
        ("a file the person gave", N, lambda f, t: att(
            t, type="file", filename=f + "/a", content={"file": {}})),
        ("... its text", L, lambda f, t: att(
            t, type="file", filename="/a", content={"file": {"content": f}})),
        ("a file that changed", N, lambda f, t: att(
            t, type="edited_text_file", filename=f + "/a", snippet="x")),
        ("... its text", L, lambda f, t: att(
            t, type="edited_text_file", filename="/a", snippet=f)),
        ("the cwd of an attachment's line", N, lambda f, t: js(
            "attachment", t, cwd=f, attachment={"type": "hook_success",
                                                "stdout": f})),
        ("a call as the model wrote it", N, lambda f, t: att(
            t, type="deferred_tools_record", entries=[],
            toolInputCopies=[{"id": "t", "copy": "cd " + f}])),
        ("the session's folders", N, lambda f, t: att(
            t, type="environment",
            snapshot={"additionalWorkingDirectories": [f]}))] + [
        ("attachment " + k, L, lambda f, t, k=k: att(t, type=k, x=[{"y": f}]))
        for k in ("hook_success", "hook_additional_context", "hook_cancelled",
                  "hook_non_blocking_error", "async_hook_response",
                  "invoked_skills", "skill_listing", "agent_listing_delta",
                  "deferred_tools_delta", "mcp_instructions_delta")] + [
        # what the person wrote down for good: CLAUDE.md, their rules
        ("attachment " + k, N, lambda f, t, k=k: att(t, type=k, x=[{"y": f}]))
        for k in ("instructions", "nested_memory", "auto_mode_rules")] + [
        ("an unknown attachment", N, lambda f, t: att(t, type="new", x=f)),
        ("a request's copy", L, lambda f, t: js(
            "api-request-blob", message={"role": "assistant", "content": [
                {"type": "tool_use", "input": {"command": f}}]}), None),
        ("a call that started", N, lambda f, t: js(
            "call-started", t, name="Bash", input={"command": f})),
        ("a file tracked", N, lambda f, t: js(
            "file-history-delta", t, trackingPath=f + "/a", backup=bak)),
        ("a file in a snapshot, its backup's time", N, lambda f, t: js(
            "file-history-snapshot", snapshot={
                "timestamp": iso(now), "trackedFileBackups": {
                    "/x/y": dict(bak, backupTime=iso(now)),
                    f + "/a": dict(bak, backupTime=iso(t))}})),
        ("... by its real folder", N, lambda f, t: js(
            "file-history-snapshot", snapshot={"trackedFileBackups": {
                "a": dict(bak, realParentDir=f, backupTime=iso(t))}})),
        ("... with no time", N, lambda f, t: js(
            "file-history-snapshot", snapshot={"trackedFileBackups": {
                f + "/a": bak}}), None),
        ("... two files, the newer one's", N, lambda f, t: js(
            "file-history-snapshot", snapshot={"trackedFileBackups": {
                f + "/b": dict(bak, backupTime=iso(t - 500)),
                f + "/a": dict(bak, backupTime=iso(t)),
                f + "/c": dict(bak, backupTime=iso(t - 600))}})),
        ("a line of an unknown type", N, lambda f, t: js(
            "news", t, message={"content": [{"type": "tool_result",
                                             "content": f}]})),
        ("an unknown block", N, lambda f, t: said_by(
            "user", t, type="new_result", content=f)),
    ], claude)
    deep = '{"type":"user","message":{"content":[{"type":"tool_result",' \
           '"content":"%s"}]},%s"timestamp":"%s"}\n'
    ways("odd", [
        ("a line with two types", N, lambda f, t: deep % (
            f, '"type":"user",', iso(t))),
        ("output of 3 MB", L, lambda f, t: result("y" * (3 << 20) + " " + f, t,
                                                  z="z" * BLOCK)),
        ("a line over the tokenizer's limits", N, lambda f, t: result(
            f + " " + "y" * (17 << 20), t)),
        ("one nested too deep", N, lambda f, t: deep % (
            f, '"z":' + "[" * 1100 + "]" * 1100 + ",", iso(t))),
        ("one that is no JSON", N, lambda f, t: deep % (f, "z,", iso(t))),
        ("one with a NUL after it", N, lambda f, t: result(
            f, t)[:-1] + "\0x\n"),
        ("output, a line on", L, lambda f, t: result(f, t)),
        ("a cut line", N, lambda f, t: result(f, t)[:-40], None),
    ], claude)

    # one session, several lines and files
    a, b, c, d, e = (W + "/nm" + x for x in "abcde")
    ago = said_by("assistant", now - 700, type="text", text=" ".join((a, b, e)))
    main_file(sid, ago + result(a, now - 600) + result(d, now - 500) +
              js("file-history-snapshot", snapshot={"trackedFileBackups": {
                  b: dict(bak, backupTime=iso(now - 900)),
                  e: dict(bak, backupTime=iso(now - 650))}}) +
              result(d + " " + c, now - 400) + result(c, now - 300), now - 300)
    sub_file(sid, "agent-aP.jsonl", js(
        "user", now - 5000, isSidechain=True, agentId="aP",
        message={"role": "user", "content": "work in " + c}), now - 4000)
    sub_file(sid, "agent-aQ.jsonl", result(d, now - 200), now - 100)
    rec = plant("way", sid=sid)
    r = use(a, b, c, d, e)
    got = [[(x["how"], x.get("agent"), x.get("last")) for x in y["by"]]
           for y in r]
    check("listed after it was named: named, at that time", got[0] ==
          [(N, None, now - 700)] and r[0]["use"] == "revivable", r[0])
    check("a snapshot older than the name: the name's time", got[1] ==
          [(N, None, now - 700)], r[1])
    check("a snapshot newer than the name: its time", got[4] ==
          [(N, None, now - 650)], r[4])
    check("listed in the main one, named in an older subagent's prompt",
          got[2] == [(N, "aP", now - 5000)], r[2])
    check("only listed: the newest line's file and time", got[3] ==
          [(L, "aQ", now - 200)] and r[3]["use"] == L and r[3]["complete"],
          r[3])
    s2 = new()
    main_file(s2, said_by("user", now - 9000, type="text", text=d))
    rec2 = plant("way2", sid=s2)
    r = use(d)[0]
    check("listed by one session, named by another: both, each its time",
          sorted((x["name"], x["how"], x.get("last")) for x in r["by"]) ==
          [("way", L, now - 200), ("way2", N, now - 9000)] and
          r["use"] == "revivable", r)
    gone(rec, rec2, os.path.join(PROJ, sid), os.path.join(PROJ, sid + ".jsonl"),
         os.path.join(PROJ, s2 + ".jsonl"))

    tid = new()
    call = {"type": "CommandExecution", "command": ["sh", "-c", "x"],
            "cwd": "/x", "aggregated_output": "x"}
    cases = [
        ("a call", N, lambda f, t: cx(
            "response_item", t, type="function_call", name="exec_command",
            arguments=json.dumps({"cmd": "ls", "workdir": f}))),
        ("its output", L, lambda f, t: cx(
            "response_item", t, type="function_call_output",
            output="Output:\n" + f)),
        ("... in blocks", L, lambda f, t: cx(
            "response_item", t, type="function_call_output",
            output=[{"type": "input_text", "text": f}])),
        ("an answer to a question", N, lambda f, t: cx(
            "response_item", t, type="function_call_output",
            output=json.dumps({"answers": {"q": {"answers": [f]}}},
                              separators=(",", ":")))),
        ("a patch", N, lambda f, t: cx(
            "response_item", t, type="custom_tool_call", name="apply_patch",
            input="*** Add File: " + f + "/a")),
        ("a custom call's output", L, lambda f, t: cx(
            "response_item", t, type="custom_tool_call_output", output=f)),
        ("a message", N, lambda f, t: cx(
            "response_item", t, type="message", role="user",
            content=[{"type": "input_text", "text": "in " + f}])),
        ("a turn's context", N, lambda f, t: cx("turn_context", t, cwd=f)),
        ("the session's folder", N, lambda f, t: cx(
            "session_meta", t, id=tid, cwd=f)),
        ("a finished command", N, lambda f, t: item(t, **dict(
            call, command=["ls", f]))),
        ("... its folder, printed too", N, lambda f, t: item(t, **dict(
            call, cwd=f, aggregated_output=f))),
        ("... what it printed", L, lambda f, t: item(t, **dict(
            call, aggregated_output=f))),
        ("a changed file", N, lambda f, t: item(
            t, type="FileChange", changes={f + "/a": {}}, stdout=f)),
        ("... its stdout", L, lambda f, t: item(
            t, type="FileChange", changes={}, stdout=f)),
        ("... its stderr", L, lambda f, t: item(
            t, type="FileChange", changes={}, stderr=f)),
        ("an MCP call", N, lambda f, t: item(
            t, type="McpToolCall", arguments={"a": f}, result=None)),
        ("... its result", L, lambda f, t: item(
            t, type="McpToolCall", result={"content": [{"text": f}]})),
        ("... its error", L, lambda f, t: item(
            t, type="McpToolCall", error={"message": f})),
        ("an unknown item", N, lambda f, t: item(t, type="New", output=f)),
        ("an unknown payload", N, lambda f, t: cx(
            "response_item", t, type="new_output", output=f)),
        ("output on a line of 3 MB", L, lambda f, t: cx(
            "response_item", t, type="function_call_output",
            output="y" * (3 << 20) + f.join("  "))),
        ("output on one over the limits", N, lambda f, t: cx(
            "response_item", None, type="function_call_output",
            output="y" * (20 << 20) + f.join("  ") + "y" * (18 << 20)).replace(
                "{", '{"timestamp":"%s",' % iso(t), 1)),
        ("output on one just over them", N, lambda f, t: cx(
            "response_item", t, type="function_call_output",
            output=f + " " + "y" * (16 << 20))),
        ("output, a line on", L, lambda f, t: cx(
            "response_item", t, type="function_call_output", output=f)),
    ]

    def codex_file(z):
        def put(text):
            text = cx("session_meta", now - 9999, id=tid) + text
            return [plant("wayx", codex=tid, argv=["codex"]), write(
                os.path.join(DAY, "rollout-2026-11-10T10-00-00-%s.jsonl%s" %
                             (tid, z)), zst(text.encode()) if z else text)]
        return put
    ways("Codex", cases, codex_file(""))
    ways("Codex.zst", cases, codex_file(".zst"))
    # read forward: the last line of each way, over several windows
    pad = cx("event_msg", now, type="x", m="w" * 2000) * 1300

    def out(f, t):
        return cx("response_item", t, type="function_call_output", output=f)
    gone_ = codex_file(".zst")(
        out(a, now - 90) + cx("turn_context", now - 80, cwd=b) + pad +
        out(a, now - 70) + out(a + " " + b, now - 60) + pad +
        out(b, now - 50) + pad + out(c, now - 40)[:-1])
    r = use(a, b, c)
    check("a compressed one: the newest line that lists it",
          [(x["how"], x.get("last")) for x in r[0]["by"]] ==
          [(L, now - 60)] and r[0]["use"] == L, r[0])
    check("... named before it was listed", [(x["how"], x.get("last"))
          for x in r[1]["by"]] == [(N, now - 80)], r[1])
    check("... on its last line, one with no newline", [(x["how"],
          x.get("last")) for x in r[2]["by"]] == [(L, now - 40)], r[2])
    gone(*gone_)


def ended():
    here, lost = W + "/here", W + "/lost"
    os.mkdir(here)
    os.mkdir(here + "/\ufffd")  # a name that was not valid text, and there
    os.symlink(here, W + "/link")
    s1, s2, now = new(), new(), int(time.time())
    main_file(s1, line(W + "/e1 " + W + "/e2", now - 5))
    main_file(s2, line(W + "/e1 " + W + "/e3", now - 7))
    recs = [plant("rev1", cwd=os.path.realpath(here), sid=s1),
            plant("rev2", cwd=lost, sid=s2),
            plant("plain", cwd=os.path.realpath(here), argv=["sh"]),
            plant("odd", cwd=os.path.realpath(here) + "/\ufffd")]
    r = use(here, W + "/link", lost, W + "/e1", W + "/e2", W + "/e3",
            W + "/here/../here/sub", W, W + "/her")
    want = [("plain", "revivable", "cwd"), ("rev1", "revivable", "cwd")]
    check("ended ones --revive starts, by their folder", hows(r[0]) == want
          and r[0]["use"] == "revivable" and r[0]["complete"], r[0])
    check("the same through a link", hows(r[1]) == want, r[1])
    check("one whose folder is gone is not revivable", r[2]["use"] ==
          "none_seen" and r[2]["complete"], r[2])
    check("two ended ones name it, one can come back", hows(r[3]) ==
          [("rev1", "revivable", "named")], r[3])
    check("named by the one that can", hows(r[4]) ==
          [("rev1", "revivable", "named")], r[4])
    check("named by the one that cannot", r[5]["use"] == "none_seen", r[5])
    check("nor one whose name only starts its folder's", r[8]["use"] ==
          "none_seen", r[8])
    check("a folder below its folder is not in use", r[6]["use"] ==
          "none_seen", r[6])
    check("the folder above is: two entries of one session",
          [x for x in hows(r[7]) if x[0] == "rev1"] ==
          [("rev1", "revivable", "cwd"), ("rev1", "revivable", "named")],
          r[7])

    # what cannot be read
    p = os.path.join(PROJ, s1 + ".jsonl")
    if os.getuid():
        os.chmod(p, 0)
        r = use(W + "/e2", here)
        check("an unreadable transcript: unknown, not complete",
              r[0]["use"] == "unknown" and not r[0]["complete"], r[0])
        check("... and a trace still counts", r[1]["use"] == "revivable" and
              not r[1]["complete"], r[1])
        os.chmod(p, 0o600)
        sub_file(s1, "agent-aX.jsonl", line("x", now))
        os.chmod(os.path.join(PROJ, s1, "subagents"), 0)
        r = use(W + "/e9")[0]
        check("an unreadable folder of subagents: unknown", r["use"] ==
              "unknown" and not r["complete"], r)
        os.chmod(os.path.join(PROJ, s1, "subagents"), 0o700)
        gone(os.path.join(PROJ, s1))
        shut = os.path.join(HOME, ".claude", "projects", "-shut")
        os.mkdir(shut, 0)
        r = use(W + "/e9")[0]
        check("an unreadable project folder: unknown", r["use"] == "unknown" and
              not r["complete"], r)
        os.rmdir(shut)
        os.chmod(recs[2], 0)
        r = use(W + "/e9")[0]
        check("an unreadable record: unknown", r["use"] == "unknown", r)
        os.chmod(recs[2], 0o600)
    os.rename(p, p + ".x")
    r = use(W + "/e9")[0]
    check("a missing transcript: unknown, not complete", r["use"] ==
          "unknown" and not r["complete"], r)
    os.rename(p + ".x", p)
    r = use(W + "/e9")[0]
    check("all there again: none_seen", r["use"] == "none_seen" and
          r["complete"], r)

    # a folder newer than the file
    if hasattr(os.stat(here), "st_birthtime"):
        young = W + "/young"
        os.mkdir(young)
        main_file(s1, line(young, now - 4000), now - 4000)
        r = use(young, W + "/e9")
        check("a transcript older than the folder cannot name it",
              r[0]["use"] == "none_seen" and r[0]["complete"], r[0])
        if os.getuid():
            os.chmod(p, 0)
            r = use(young, W + "/e9")
            check("... one that cannot be read may have worked there "
                  "before the folder was made again (#946)",
                  [x["complete"] for x in r] == [False, False], r)
            os.chmod(p, 0o600)
        os.utime(p, (now - 30, now - 30))
        r = use(young)[0]
        check("one written within the slack is read", hows(r) ==
              [("rev1", "revivable", "named")], r)
        os.utime(p, (now - 4000, now - 4000))
        os.rmdir(young)
        r = use(young)[0]
        check("a folder that is not there: no such skip", hows(r) ==
              [("rev1", "revivable", "named")], r)
    gone(p, os.path.join(PROJ, s2 + ".jsonl"), *recs)

    # one conversation id in two config homes: two texts
    main_file(s1, line("x", now - 50))
    h2, h3 = os.path.join(HOME, ".claude-b"), os.path.join(HOME, ".claude-c")
    p2 = write(os.path.join(h2, "projects", "-p", s1 + ".jsonl"),
               line(W + "/hb", now - 40))
    os.symlink(os.path.join(HOME, ".claude"), h3)
    recs = [plant("ha", sid=s1)]
    for k, (n, h) in enumerate((("hb", h2), ("hc", h3))):
        recs.append(plant(n, ended=now - 60 - k, agent=dict(
            kind="claude", session_id=s1, name="", cwd=OK, launch=["claude"],
            config_dir=h)))
    r = use(W + "/hb")[0]
    check("one id in two homes: both are read", hows(r) ==
          [("hb", "revivable", "named")] and r["complete"], r)
    main_file(s1, line(W + "/hx", now - 50))
    r = use(W + "/hx")[0]
    check("... one home by two names: read once", hows(r) ==
          [("ha", "revivable", "named")], r)
    os.unlink(p2)
    r = use(W + "/hb")[0]
    check("... no transcript in the second: unknown", r["use"] == "unknown", r)
    os.unlink(h3)
    gone(h2, p, *recs)


# A stand-in agent: leaves its start folder for argv[2] and runs, once each,
# what is put in argv[1]: {"argv","cwd","out"}
AGENT = """import json,os,subprocess as sp,sys,time
c,seen=sys.argv[1],set()
os.chdir(sys.argv[2])
while True:
    for f in sorted(os.listdir(c)):
        if f.endswith('.json') and f not in seen:
            seen.add(f); j=json.load(open(c+'/'+f))
            sp.Popen(j['argv'],cwd=j['cwd'],stdout=open(j['out'],'ab'),
                     stdin=sp.DEVNULL,stderr=sp.DEVNULL)
            open(c+'/'+f[:-5]+'.done','w').close()
    time.sleep(0.05)
"""


def spawn(name, cwd, *cmd):
    names.append(name)
    r = dch("--cwd", cwd, "--spawn", name, "--", *cmd)
    check("%s spawned" % name, r.returncode == 0, r.stderr)

    def pid():
        try:
            return json.loads(dch("--cmd", name).stdout)["pid"]
        except (ValueError, KeyError):
            return None
    return until(pid)


def live():
    f = {k: W + "/live-" + k for k in ("start", "now", "proc", "sh", "said",
                                       "kid", "claude")}
    for k in f:
        os.mkdir(f[k])
    ctl = os.path.join(REAL, "ctl")
    os.mkdir(ctl)
    pid = spawn("liv", f["start"], sys.executable, "-c", AGENT, ctl, f["now"])
    sid, now = new(), int(time.time())
    start = subprocess.run(["/bin/ps", "-o", "lstart=", "-p", str(pid)],
                           capture_output=True, text=True,
                           env={"LC_ALL": "C", "TZ": "UTC"}).stdout.strip()
    write(os.path.join(SESS, "%d.json" % pid), json.dumps(
        {"pid": pid, "sessionId": sid, "cwd": f["claude"], "procStart": start,
         "version": "2.1.0", "kind": "interactive", "status": "idle",
         "updatedAt": now * 1000, "statusUpdatedAt": now * 1000}))
    os.chmod(os.path.join(SESS, "%d.json" % pid), 0o600)
    r = use(f["said"])[0]
    check("a live Claude whose transcript is missing: unknown",
          r["use"] == "unknown" and not r["complete"], r)
    main_file(sid, line(f["said"], now - 3))

    def child(key, argv, cwd, out):
        write(os.path.join(ctl, key + ".tmp"), json.dumps(
            {"argv": argv, "cwd": cwd, "out": out}))
        os.rename(os.path.join(ctl, key + ".tmp"),
                  os.path.join(ctl, key + ".json"))
        until(lambda: os.path.exists(os.path.join(ctl, key + ".done")))

    child("p", ["sleep", "300"], f["proc"], "/dev/null")
    tasks = os.path.join(REAL, "claude-%d" % os.getuid(), "-p", sid, "tasks")
    os.makedirs(tasks)
    cmd = "true && eval 'sleep 300; echo' < /dev/null && pwd -P >| /dev/null"
    child("s", ["/bin/sh", "-c", cmd], f["sh"], tasks + "/bsh1.output")
    now = int(time.time())
    sub_file(sid, "agent-aOWN.jsonl", json.dumps(
        {"type": "assistant", "timestamp": iso(now - 1), "agentId": "aOWN",
         "isSidechain": True, "message": {"role": "assistant", "content": [
             {"type": "tool_use", "id": "toolu_1", "name": "Bash",
              "input": {"command": "x", "description": "d"}}]}},
        separators=(",", ":")) + "\n" + json.dumps(
        {"type": "user", "timestamp": iso(now), "agentId": "aOWN",
         "isSidechain": True, "message": {"role": "user", "content": [
             {"type": "tool_result", "tool_use_id": "toolu_1",
              "content": "running"}]},
         "toolUseResult": {"backgroundTaskId": "bsh1"}},
        separators=(",", ":")) + "\n")
    # and one with no owner line: a call in the foreground, a process
    child("k", ["/bin/sh", "-c", cmd], f["kid"], tasks + "/bsh2.output")
    time.sleep(0.3)
    order = ["start", "now", "proc", "sh", "said", "kid", "claude"]
    before = tree(SOCK, STATE, HOME, REAL)
    r = dict(zip(order, use(*[f[k] for k in order])))
    after = tree(SOCK, STATE, HOME, REAL)
    check("nothing written: state, sockets, home, temp", before == after,
          {k for k in set(before) | set(after)
           if before.get(k) != after.get(k)})

    def only(k, *how):
        check("live, %s: %s" % (k, "+".join(how)), hows(r[k]) ==
              sorted(("liv", "live", h) for h in how) and
              r[k]["use"] == "live" and r[k]["complete"] and
              all(b.get("id") == sid for b in r[k]["by"]), r[k])
    only("start", "cwd")            # its record's folder
    only("now", "cwd", "process")   # its program's
    only("claude", "cwd")           # its Claude's own record
    only("proc", "process")
    only("said", "named")
    only("sh", "shell", "process")
    only("kid", "process")
    check("the shell's subagent", [b.get("agent") for b in r["sh"]["by"]
                                   if b["how"] == "shell"] == ["aOWN"], r["sh"])

    # an idle live session named folders that were made only later, by what it
    # left running: its files are read however old
    kid = os.path.join(PROJ, sid, "subagents", "agent-aEARLY.jsonl")
    write(kid, line(W + "/later2", now - 7200), now - 7200)
    old = main_file(sid, line(f["said"] + " " + W + "/later1", now - 7200),
                    now - 7200)
    os.mkdir(W + "/later1")
    os.mkdir(W + "/later2")
    r = use(W + "/later1", W + "/later2")
    check("a live session's text is older than the folder: still live",
          [hows(x) for x in r] == [[("liv", "live", "named")]] * 2, r)
    gone(kid)
    os.utime(old)

    # one conversation, read once: under the live session
    rec = plant("liv-old", sid=sid)
    r = use(f["said"])[0]
    check("an ended record of the live conversation adds no second",
          hows(r) == [("liv", "live", "named")], r)
    gone(rec)

    # a live session that only lists it, an ended one that names it (#945)
    s2 = new()
    p = main_file(sid, result(W + "/lst1 " + W + "/lst2", now - 9))
    q = main_file(s2, line(W + "/lst1", now - 5000))
    rec = plant("lst", sid=s2)
    r = use(W + "/lst1", W + "/lst2")
    check("listed by a live one, named by an ended one: revivable",
          hows(r[0]) == [("liv", "live", "listed"),
                         ("lst", "revivable", "named")] and
          r[0]["use"] == "revivable" and r[0]["complete"], r[0])
    check("only listed by a live one: listed", hows(r[1]) ==
          [("liv", "live", "listed")] and r[1]["use"] == "listed" and
          r[1]["complete"], r[1])
    gone(q, rec)
    main_file(sid, line(f["said"], now - 3))

    # the agent its record names, one that quit back to the shell: read when
    # it is there
    p = os.path.join(REC, "liv.json")
    with open(p) as h:
        was = h.read()
    old = new()
    write(p, json.dumps(dict(json.loads(was), agent=dict(
        kind="claude", session_id=old, name="", cwd=OK, launch=["claude"]))))
    r = use(W + "/old")[0]
    check("a live session's older agent, no transcript: no matter",
          r["use"] == "none_seen" and r["complete"], r)
    q = main_file(old, line(W + "/old", now - 9))
    r = use(W + "/old")[0]
    check("... with one: read, the session is live", hows(r) ==
          [("liv", "live", "named")], r)
    gone(q)
    write(p, was)

    # the lock other whole reads take: waited for, what is known said
    r = dch("--path-use", "--json", f["proc"])
    check("no lock file made", not os.path.exists(SOCK + "/.questions.lock"))
    with open(SOCK + "/.questions.lock", "w") as lk:
        fcntl.flock(lk, fcntl.LOCK_EX)
        t = time.time()
        r = use(f["proc"], f["said"], ms=600)
        t = time.time() - t
        check("another read holds the lock: cut at the limit (%.2f s)" % t,
              0.55 < t < 0.6 + SLACK and hows(r[0]) ==
              [("liv", "live", "process")] and not r[0]["complete"] and
              r[1]["use"] == "unknown" and not r[1]["complete"], r)
    r = use(f["said"])[0]
    check("the lock let go: read", r["use"] == "live" and r["complete"], r)
    gone(SOCK + "/.questions.lock")

    # a master that does not answer
    mpid = int(subprocess.run(["/bin/ps", "-o", "ppid=", "-p", str(pid)],
                              capture_output=True, text=True).stdout)
    os.kill(mpid, signal.SIGSTOP)
    try:
        r = use(W + "/none", ms=20000)[0]
    finally:
        os.kill(mpid, signal.SIGCONT)
    check("a stopped master: unknown", r["use"] == "unknown" and
          not r["complete"], r)
    kill("liv")
    r = use(f["start"])[0]
    check("killed: revivable", hows(r) == [("liv", "revivable", "cwd")], r)
    gone(*[os.path.join(REC, x) for x in os.listdir(REC)],
         os.path.join(PROJ, sid), os.path.join(PROJ, sid + ".jsonl"))


def codex():
    now = int(time.time())
    tid, kid, kid2, other = (new() for _ in range(4))
    a, b, c, d = (W + "/cx" + x for x in "abcd")

    def meta(t, up=None, **src):
        src = {"subagent": {"thread_spawn": {"parent_thread_id": up,
                                             "depth": 1}}} if up else "cli"
        return json.dumps({"timestamp": iso(now - 99), "type": "session_meta",
                           "payload": {"id": t, "cwd": OK, "source": src}},
                          separators=(",", ":")) + "\n"

    def item(text, t):
        return json.dumps({"timestamp": iso(t), "type": "event_msg",
                           "payload": {"message": text}}) + "\n"

    def roll(t, text, z=""):
        return write(os.path.join(DAY, "rollout-2026-11-10T10-00-00-%s.jsonl%s"
                                  % (t, z)), zst(text.encode()) if z else text)
    pad = item("w" * 2000, now) * 1300      # 2.7 MB: over the block's border
    # (that it names itself as its parent changes nothing)
    roll(tid, meta(tid, tid) + item("in " + a, now - 80) + pad +
         item("in " + a, now - 70) + pad + item(b, now - 60) + pad, ".zst")
    roll(kid, meta(kid, tid) + item(c, now - 40))
    roll(kid2, meta(kid2, kid) + item(d, now - 30))
    roll(other, meta(other) + item(W + "/cxother", now - 30))
    rec = plant("cdx", codex=tid, argv=["codex"])
    r = use(a, b, c, d, W + "/cxother")
    check("a compressed rollout: the newest line that names it",
          [(x.get("id"), x.get("last")) for x in r[0]["by"]] ==
          [(tid, now - 70)], r[0])
    check("... another folder in it", [x.get("last") for x in r[1]["by"]] ==
          [now - 60], r[1])
    # the borders of the window it is read in: the first one's ends of what is
    # tested and of what is read, and where no overlap would put them; at
    # each a name cut at every other byte, one a file, on a line longer than
    # the window whose time stands at its start. (Their last part is what is
    # looked for: far behind their start)
    fs = [W + "/zborder%02d" % k for k in range(63)]
    ov = 12 * len(os.path.realpath(fs[0])) + 1024
    ats = ("tested", BLOCK + ov), ("read", BLOCK + 2 * ov), ("a block", BLOCK)
    for k, f in enumerate(fs):
        long = '{"timestamp":"%s","m":"' % iso(now - 100 - k)
        long = long.ljust(ats[k // 21][1] - 2 * (k % 21) + 4) + f + " "
        write(os.path.join(DAY, "rollout-2026-11-10T10-00-00-%s_%s.jsonl.zst" %
                           (tid, new())),
              zst((long.ljust(3 * BLOCK) + '"}\n').encode()))
    y = use(*fs)
    for i, (what, _) in enumerate(ats):
        lost = [x for k, x in enumerate(y) if k // 21 == i and
                ([b.get("last") for b in x["by"]] != [now - 100 - k] or
                 not x["complete"])]
        check("names across the end of what is %s of a compressed one" % what,
              not lost, (len(lost), lost[:2]))
    # a line longer than the widest window: the same at that one's ends
    fs = [W + "/zwide%02d" % k for k in range(20)]
    ov = 12 * len(os.path.realpath(fs[0])) + 1024
    ends = [16 * (BLOCK + 2 * ov) - x for x in (0, ov)]
    for k, f in enumerate(fs):
        long = '{"timestamp":"%s","m":"' % iso(now - 100 - k)
        long = long.ljust(ends[k // 10] - 2 * (k % 10) + 1 - len(f)
                          + len("/zwide00") + 1) + f + " "
        write(os.path.join(DAY, "rollout-2026-11-10T10-00-00-%s_%s.jsonl.zst" %
                           (tid, new())),
              zst((long.ljust(18 * BLOCK) + '"}\n').encode()))
    lost = [x for k, x in enumerate(use(*fs)) if not x["complete"] or
            [b.get("last") for b in x["by"]] != [now - 100 - k]]
    check("names across the ends of the widest window", not lost,
          (len(lost), lost[:2]))
    check("a thread it started, and one that one started",
          [(x.get("agent"), x.get("last")) for y in r[2:4] for x in y["by"]] ==
          [(kid, now - 40), (kid2, now - 30)], r[2:4])
    check("a rollout of no known session", r[4]["use"] == "none_seen" and
          r[4]["complete"], r[4])
    # a subagent's rollout that names no parent, and one whose first line is
    # not the known one: whose they are is not known
    src = '"payload":{"id":"x","source":{"subagent":"review"}}}\n'
    odd = roll(new(), '{"type":"session_meta",' + src + item(W + "/cxodd", now))
    new1 = roll(new(), '{"type":"other"}\n' + item(W + "/cxnew", now))
    nid = write(os.path.join(DAY, "rollout-%s.jsonl" % ("x" * 70)),
                meta(other) + item(W + "/cxnid", now))
    r = use(W + "/cxodd", W + "/cxnew", W + "/cxnid", W + "/cxno", a)
    check("rollouts that do not say whose they are: unknown where they name it",
          [(x["use"], x["complete"]) for x in r] == [("unknown", False)] * 3 +
          [("none_seen", True), ("revivable", True)], r)
    # one whose first line is damaged may have said any folder (#947)
    cut = roll(new(), '{"type":"session_meta" ' + W + "/cxcut")
    r = use(W + "/cxcut", W + "/cxno", a)
    check("... with a damaged first line: not known for any",
          [(x["use"], x["complete"]) for x in r] == [("unknown", False)] * 2 +
          [("revivable", False)], r)
    gone(cut)
    # one of these written long before the folder was made: whose it is, so
    # whether that one is live, is not known
    os.mkdir(W + "/cxodd")
    os.utime(odd, (now - 7200, now - 7200))
    r = use(W + "/cxodd")[0]
    check("... also one older than the folder", r["use"] == "unknown", r)
    gone(odd, new1, nid)
    # a thread between the session and the one that names the folder
    q = os.path.join(DAY, "rollout-2026-11-10T10-00-00-%s.jsonl" % kid)
    whole = open(q).read()
    for what, text in (("missing", None), ("cut", '{"cut'),
                       ("with no parent named", whole.replace(tid, "?"))):
        gone(q)
        if text:
            write(q, text)
        r = use(d, W + "/cxno")
        check("a started thread's parent is %s: unknown" % what,
              [(x["use"], x["complete"]) for x in r] ==
              [("unknown", False), ("unknown", False) if what == "cut" else
               ("none_seen", True)], r)
        write(q, whole)
    # a fork: the thread it came from holds its older text
    fork, mid, root = new(), new(), new()

    def forked(t, base):
        return meta(t).replace('"source"', '"forked_from_id":"%s","source"' %
                               base)
    roll(fork, forked(fork, mid) + item("x", now))
    roll(mid, forked(mid, root) + item(W + "/cxf1", now - 20))
    roll(root, meta(root) + item(W + "/cxf2", now - 30))
    fr = plant("cxf", codex=fork)
    r = use(W + "/cxf1", W + "/cxf2", W + "/cxno")
    check("a fork: what it was forked from is read, no subagent's",
          [([(b["name"], b.get("agent"), b.get("last")) for b in x["by"]],
            x["complete"]) for x in r] == [([("cxf", None, now - 20)], True),
                                           ([("cxf", None, now - 30)], True),
                                           ([], True)], r)
    gone(os.path.join(DAY, "rollout-2026-11-10T10-00-00-%s.jsonl" % root))
    r = use(W + "/cxno")[0]
    check("... one that is gone: unknown", r["use"] == "unknown" and
          not r["complete"], r)
    fr = plant("cxf", codex=fork, ended=now - 7200)
    r = use(W + "/cxodd")[0]
    check("... but not for a folder made after the fork ended", r["use"] ==
          "none_seen" and r["complete"], r)
    gone(fr)
    for what, data in (("an empty", b""), ("a compressed empty", zst(b""))):
        e = new()
        ep = write(os.path.join(DAY, "rollout-2026-11-10T10-00-00-%s.jsonl.zst"
                                % e), data)
        er = plant("cxe", codex=e)
        r = use(W + "/cxno")[0]
        check("%s .zst rollout is a cut one: unknown" % what,
              r["use"] == "unknown" and not r["complete"], r)
        gone(ep, er)
    # two more sessions: one of the same home, one of another
    home2 = os.path.join(HOME, ".codex2")
    two = new()
    write(os.path.join(home2, "sessions", "2026", "11", "10",
                       "rollout-2026-11-10T10-00-00-%s.jsonl" % two),
          meta(two) + item(W + "/cxtwo", now - 20))
    more = [plant("cdx2", codex=other), plant("cdx3", codex=two, home=home2)]
    r = use(W + "/cxother", W + "/cxtwo", fs[0])
    check("three sessions, two homes: each its own",
          [([b["name"] for b in x["by"]], x["complete"]) for x in r] ==
          [(["cdx2"], True), (["cdx3"], True), (["cdx"], True)], r)
    gone(home2, *more)
    p = os.path.join(DAY, "rollout-2026-11-10T10-00-00-%s.jsonl.zst" % tid)
    with open(p, "rb+") as f:
        f.truncate(os.path.getsize(p) - 9)
    r = use(W + "/cxnone", a)
    check("a cut compressed rollout: unknown", r[0]["use"] == "unknown", r)
    check("... what it names is said, not complete", r[1]["use"] ==
          "revivable" and not r[1]["complete"], r[1])
    gone(*[os.path.join(DAY, x) for x in os.listdir(DAY) if tid in x])
    r = use(c, W + "/cxnone")
    check("its own rollout is gone, not its subagent's: not complete",
          [(x["use"], x["complete"]) for x in r] ==
          [("revivable", False), ("unknown", False)], r)
    gone(rec, *[os.path.join(DAY, x) for x in os.listdir(DAY)])

    # a live one, by its shell snapshot
    exe = os.path.join(REAL, "bin", "codex")
    os.makedirs(os.path.dirname(exe))
    subprocess.run(["cc", "-o", exe, os.path.join(HERE, "fake_codex.c")],
                   check=True)
    ENV["FAKE_CODEX_SNAP_TID"] = tid
    ENV["CODEX_HOME"] = CODEX
    roll(tid, meta(tid) + item(a, now - 20))
    spawn("cxl", OK, exe)
    until(lambda: os.path.isdir(CODEX + "/shell_snapshots") and
          os.listdir(CODEX + "/shell_snapshots"))
    r = use(a)[0]
    check("a live Codex", hows(r) == [("cxl", "live", "named")] and
          r["by"][0].get("id") == tid and r["complete"], r)
    shutil.rmtree(CODEX + "/shell_snapshots")
    r = use(b)[0]
    check("a live Codex whose thread is not known: unknown",
          r["use"] == "unknown" and not r["complete"], r)
    kill("cxl")
    gone(*[os.path.join(REC, x) for x in os.listdir(REC)])


def outside():
    """Conversations no session of the answer has (#946)"""
    now = int(time.time())
    made = []

    def conv(*text, home=".claude", proj="-o", mt=None, i=None):
        i = i or new()
        made.append(write(os.path.join(HOME, home, "projects", proj,
                                       i + ".jsonl"), b"".join(
            x if isinstance(x, bytes) else x.encode() for x in text), mt))
        return i

    def said(cwd, t=None, text="hi", role="user", **kw):
        if cwd:
            kw["cwd"] = cwd
        return js(role, t, sessionId="x", message={
            "role": role, "content": [{"type": "text", "text": text}]}, **kw)

    def got(x):
        return [(c["agent"], c["id"], c["cwd"], c["last"])
                for c in x["conversations"]]

    def row(what, x, want, use_="resumable", whole=True):
        check(what, got(x) == want and x["use"] == use_ and x["complete"] is
              whole and x["conversations_total"] == len(want), x)

    def clean():
        gone(*[p for p in made if os.path.lexists(p)])
        made.clear()
    title = js("ai-title", aiTitle="x") + js("summary", summary="x")
    a, b, c, d = (W + "/out" + x for x in "abcd")
    i = conv(title, said(a, now - 90), said(a, now - 80), title)
    r = use(a, W, a + "/kid", W + "/ou", a + "-2", d)
    row("no record, its own folder", r[0], [("claude", i, a, now - 80)])
    row("... the one above", r[1], [("claude", i, a, now - 80)])
    for k, what in ((2, "one below"), (3, "one its name starts with"),
                    (4, "one that starts the same"), (5, "another")):
        row("... not " + what, r[k], [], "none_seen")
    check("the keys, in order", list(r[0]) == [
        "path", "use", "by", "conversations", "conversations_total",
        "complete"] and list(r[0]["conversations"][0]) ==
        ["agent", "id", "cwd", "last"], r[0])
    clean()

    i = conv(said(a + "/in", now - 90), said(c, now - 85), said(b, now - 80))
    r = use(a, b, c, W)
    row("the first folder, one below it", r[0],
        [("claude", i, a + "/in", now - 80)])
    row("the last folder", r[1], [("claude", i, b, now - 80)])
    row("one between is not said", r[2], [], "none_seen")
    row("both in the folder: the last", r[3], [("claude", i, b, now - 80)])
    clean()

    j = '{"cwd":"%s"} "cwd":"%s"' % (b, b)
    conv(said(a, now - 9, j) + result(j, now - 8, cwd=a, toolUseResult={
        "stdout": j, "cwd": b}) + said(a, now - 7, j))
    row("a quoted cwd is no folder of it", use(b)[0], [], "none_seen")
    clean()

    # whose: a revivable record, one that is not, the id before a /clear
    i, k, was = conv(said(a, now - 9)), conv(said(b, now - 8)), conv(
        said(a, now - 7))
    recs = [plant("orev", sid=i, cwd=OK), plant("olost", sid=k, cwd=W + "/no")]
    r = use(a, b)
    check("a revivable session's: only the one from before its /clear",
          got(r[0]) == [("claude", was, a, now - 7)] and hows(r[0]) ==
          [("orev", "revivable", "named")] and r[0]["use"] == "revivable" and
          r[0]["conversations_total"] == 1, r[0])
    row("one whose session cannot come back", r[1],
        [("claude", k, b, now - 8)])
    # a folder made again since: that session's text is not read for it
    mk = W + "/oborn"
    os.makedirs(mk)
    for what, t in (("the first", [said(mk, now - 9000), said(OK, now - 8990)]),
                    ("the last", [said(OK, now - 9000), said(mk, now - 8990)])):
        i2 = conv(*t, mt=now - 8990)
        rec2 = plant("oborn", sid=i2, cwd=OK, ended=now - 8980)
        row("a revivable session's older than the folder, %s cwd" % what,
            use(mk)[0], [("claude", i2, mk, now - 8990)])
        gone(rec2, made.pop())
    # ... though a newer file of the session lists the folder
    i2 = conv(said(mk, now - 9000), mt=now - 8990)
    rec2 = plant("oborn", sid=i2, cwd=OK, ended=now)
    sub_file(i2, "agent-a1.jsonl", result("see %s\n" % mk, now), now)
    r = use(mk)[0]
    check("... that a newer file of the session only lists: still said",
          hows(r) == [("oborn", "revivable", "listed")] and got(r) ==
          [("claude", i2, mk, now - 9000)] and r["use"] == "resumable", r)
    gone(rec2, made.pop(), os.path.join(PROJ, i2))
    # ... and one with a broken line
    i2 = conv(said(OK, now - 9000), said(mk, now)[:-30], mt=now - 8990)
    rec2 = plant("oborn", sid=i2, cwd=OK, ended=now - 8980)
    row("a revivable session's with a broken line: a folder made since",
        use(mk)[0], [], "unknown", False)
    gone(rec2, made.pop())
    # ... and one cut inside the folder's name
    at = said(d, now)
    i2 = conv(said(OK, now - 9), at[:at.index(d) + len(d) - 2])
    rec2 = plant("oborn", sid=i2, cwd=OK, ended=now - 5)
    row("a revivable session's, cut inside the folder's name", use(d)[0], [],
        "unknown", False)
    gone(rec2, made.pop())
    # ... and one that does not say where it worked
    i2 = conv(js("odd-new-kind"), mt=now - 8990)
    rec2 = plant("oborn", sid=i2, cwd=OK, ended=now - 8980)
    old = W + "/oborn-not-there"
    row("a revivable session's that does not say where: a folder made since",
        use(mk)[0], [], "unknown", False)
    row("... one not there: it was read", use(old)[0], [], "none_seen")
    gone(rec2, made.pop())
    # ... that session's own file by another name: still its own
    os.makedirs(HOME + "/.claude-l")
    os.symlink(HOME + "/.claude/projects", HOME + "/.claude-l/projects")
    ENV["CLAUDE_CONFIG_DIR"] = HOME + "/.claude-l"
    r = use(a, b)
    check("... a home whose projects are a link: each once",
          got(r[0]) == [("claude", was, a, now - 7)] and got(r[1]) ==
          [("claude", k, b, now - 8)], r)
    del ENV["CLAUDE_CONFIG_DIR"]
    gone(HOME + "/.claude-l", *recs)
    clean()

    # a live one
    f = W + "/olive"
    os.mkdir(f)
    pid = spawn("oliv", f, "sleep", "300")
    i, k = conv(said(f, now - 9)), conv(said(f, now - 8))
    start = subprocess.run(["/bin/ps", "-o", "lstart=", "-p", str(pid)],
                           capture_output=True, text=True,
                           env={"LC_ALL": "C", "TZ": "UTC"}).stdout.strip()
    s = write(os.path.join(SESS, "%d.json" % pid), json.dumps(
        {"pid": pid, "sessionId": i, "cwd": f, "procStart": start,
         "version": "2.1.0", "kind": "interactive", "status": "idle",
         "updatedAt": now * 1000, "statusUpdatedAt": now * 1000}))
    os.chmod(s, 0o600)
    r = use(f)[0]
    check("a live session's is left out, another one is not", r["use"] ==
          "live" and got(r) == [("claude", k, f, now - 8)], r)
    # its last line, damaged in the name of a folder no other line has
    p = [x for x in made if i in x][0]
    text = open(p).read()
    row("(before its line is cut)", use(d)[0], [], "none_seen")
    at = said(d, now)
    write(p, text + at[:at.index(d) + len(d) - 2])
    row("a live session's, cut inside the folder's name", use(d)[0], [],
        "unknown", False)
    write(p, text)
    kill("oliv")
    gone(s, *[os.path.join(REC, x) for x in os.listdir(REC)])
    clean()

    # homes: this shell's, a record's, one a link to another
    ENV["CLAUDE_CONFIG_DIR"] = HOME + "/.claude-e"
    os.symlink(HOME + "/.claude", HOME + "/.claude-s")
    i, k, m = conv(said(a, now - 9)), conv(said(a, now - 8), home=".claude-e"), \
        conv(said(a, now - 7), home=".claude-r")
    recs = [plant("o%d" % n, cwd=W + "/no", agent=dict(
        kind="claude", session_id=new(), name="", cwd=OK, launch=["claude"],
        config_dir=HOME + "/" + h)) for n, h in enumerate(
            (".claude-r", ".claude-s", ".claude-none"))]
    row("four homes, a link and one that is gone: each conversation once",
        use(a)[0], [("claude", m, a, now - 7), ("claude", k, a, now - 8),
                    ("claude", i, a, now - 9)])
    del ENV["CLAUDE_CONFIG_DIR"]
    gone(*recs)
    os.unlink(HOME + "/.claude-s")
    clean()
    gone(HOME + "/.claude-e", HOME + "/.claude-r")
    # one id, two files: the newer one's word; in two folders, both
    i = conv(said(a, now - 9), said(b, now - 8), proj="-o1")
    conv(said(a, now - 7), i=i)
    r = use(a, b)
    row("one id in two files: once, the newer", r[0],
        [("claude", i, a, now - 7)])
    row("... a folder only the older has", r[1], [("claude", i, b, now - 8)])
    clean()

    # forms of a path; a folder that is not there; a link
    real = os.path.realpath
    i = conv(said(real(W) + "/gone/x", now - 9))
    r = use(W + "/gone", real(W) + "/gone")
    row("/tmp for /private/tmp, a folder that is not there", r[0],
        [("claude", i, real(W) + "/gone/x", now - 9)])
    clean()
    i = conv(said(W + "/gone", now - 9))
    row("... the other way round", use(real(W) + "/gone")[0],
        [("claude", i, W + "/gone", now - 9)])
    clean()
    os.mkdir(W + "/oreal")
    os.symlink(W + "/oreal", W + "/olink")
    i = conv(said(W + "/olink/lost/x", now - 9))
    row("by a link, a folder in it that is gone", use(W + "/oreal")[0],
        [("claude", i, W + "/olink/lost/x", now - 9)])
    clean()
    os.mkdir(a)
    i = conv(said(a, now - 9000), mt=now - 9000)
    row("older than the folder", use(a)[0], [("claude", i, a, now - 9000)])
    os.rmdir(a)
    clean()

    # what a file may hold
    conv()
    conv("\n\n")
    conv(title, js("queue-operation", now, operation="enqueue",
                   content="in " + a))
    r = use(a)[0]
    row("empty ones, one with no message: no conversations", r, [],
        "none_seen")
    clean()
    for what, text in (("a message with no cwd", said(None, now)),
                       ("a cut first line", said(a, now)[:-30]),
                       ("a cwd that is no path", said("x", now)),
                       ("a line of an unknown kind", title + js("news", now)),
                       ("a line that is no object", "[]\n")):
        conv(text)
        row(what + ": not known", use(d)[0], [], "unknown", False)
        clean()
    # a broken line may have said another folder; so not between two good ones
    ok, end = said(a, now - 9), said(b, now - 9)
    for what, bad in (("cut", end[:-30] + "\n"), ("with a NUL", "\0" + end),
                      ("not UTF-8", end[:-3].encode() + b"\xff" + b'"}\n'),
                      ("with two folders", end[:-2] + ',"cwd":"%s"}\n' % b),
                      ("with a number for one", '{"cwd":1}\n'),
                      ("with one by ..", said(b + "/../outb", now - 9)),
                      ("too deep", '{"x":' + "[" * 1100 + "]" * 1100 + "}\n")):
        for at, text in (("last", (ok, bad)), ("last but a title", (
                ok, bad, title)), ("first", (bad, ok))):
            i = conv(*text)
            r = use(a, b)
            row("%s line %s: the good one's" % (at, what), r[0],
                [("claude", i, a, now - 9)], whole=False)
            row("... another folder is not known", r[1], [], "unknown", False)
            clean()
        i = conv(ok, bad, ok)
        row("... between two good ones: no matter", use(b)[0], [],
            "none_seen")
        clean()
    env, home = dict(ENV), ENV.pop("HOME")
    r = use(d)[0]
    row("no HOME: not known", r, [], "unknown", False)
    ENV["HOME"] = home
    check("(HOME is back)", ENV == env, sorted(ENV))
    # one that moves to a folder listed before, while they are read
    big = said(a, now - 9, "z" * 40000)
    for k in range(200):
        conv(big, proj="-m")
    lost = []
    for k in range(20):
        i = conv(said(b, now - 9), proj="-m2")
        p = subprocess.Popen([DCH, "--path-use", "--json", b], env=ENV,
                             stdout=subprocess.PIPE)
        time.sleep(0.004 + 0.001 * k)
        to = os.path.join(HOME, ".claude/projects/-m", i + ".jsonl")
        os.rename(made.pop(), to)
        r = json.loads(p.communicate()[0])[0]
        if r["use"] == "none_seen":
            lost.append((k, r))
        os.unlink(to)
    check("one that moves meanwhile is never lost for sure (20 tries)",
          not lost, lost[:2])
    clean()
    # a /cd, as the strings in Claude's program have it
    i = conv(ok, js("x", relocatedCwd=b, cwd=a))
    row("a /cd with nothing said after it", use(b)[0],
        [("claude", i, b, now - 9)])
    clean()
    to = js("x", relocatedCwd=a)
    i = conv(said(OK, now - 9), to, said(b, now - 9), to)
    r = use(a, b)
    row("... said again after a later folder: both", r[0],
        [("claude", i, a, now - 9)])
    row("... the later one, too", r[1], [("claude", i, b, now - 9)])
    clean()
    i = conv(ok, to, js("x", relocatedCwd=b))
    row("... two of them: the newer one", use(b)[0],
        [("claude", i, b, now - 9)])
    clean()
    conv(ok, js("x", relocatedCwd=1, cwd=a))
    row("... with a number for one", use(b)[0], [], "unknown", False)
    clean()
    i = conv(said(a, now - 9), said(b, now - 8)[:-1])
    row("a last line with no newline", use(b)[0], [("claude", i, b, now - 8)])
    clean()
    i = conv(said(a, now - 9)[:-1])
    row("one line with no newline", use(a)[0], [("claude", i, a, now - 9)])
    clean()
    i = conv(said(a, now - 9, "z" * 300000))
    row("a first line of 300 KB", use(a)[0], [("claude", i, a, now - 9)])
    clean()
    i = conv(said(a, now - 9), said(b))
    r = use(a, b)
    row("a last line with no time: its folder, the time before", r[1],
        [("claude", i, b, now - 9)])
    clean()
    i = conv(said(W + "/olink", now - 9))
    row("a folder that is a link to it", use(W + "/oreal")[0],
        [("claude", i, W + "/olink", now - 9)])
    clean()
    # files that are not named as a conversation is
    for x in (new() + ".jsonl.bak", new() + ".jsonx", "x" * 36 + ".jsonl"):
        made.append(write(os.path.join(HOME, ".claude/projects/-o", x),
                          said(a, now)))
    row("files of other names", use(a)[0], [], "none_seen")
    clean()
    # the newer of two files first, too; a held id's text in another home
    i, k = conv(said(a, now - 7), proj="-o1"), conv(said(b, now - 6))
    conv(said(a, now - 9), i=i)
    conv(said(a, now - 5), i=k, home=".claude-r")
    recs = [plant("oh1", sid=k), plant("oh2", cwd=W + "/no", agent=dict(
        kind="claude", session_id=new(), name="", cwd=OK, launch=["claude"],
        config_dir=HOME + "/.claude-r"))]
    row("the older file last; a session's id in a home not its own",
        use(a)[0], [("claude", k, a, now - 5), ("claude", i, a, now - 7)])
    gone(*recs)
    clean()

    snap = js("file-history-snapshot", snapshot={"x": "y" * 40000})
    big = said(b, now - 7, "z" * 300000, "assistant")
    i = conv(snap * 5, said(a, now - 9), snap * 5, big, snap * 5,
             js("mode", now - 6))
    r = use(a, b)
    row("cwd past the first 64 KB", r[0], [("claude", i, a, now - 6)])
    row("... and before the last, on a line of 300 KB", r[1],
        [("claude", i, b, now - 6)])
    clean()
    i = conv(said(a), title, mt=now - 77)
    row("no timestamp: the file's time", use(a)[0],
        [("claude", i, a, now - 77)])
    clean()
    long = said(b, now, "z" * (17 << 20))
    i = conv(said(a, now - 9), long, title, mt=now - 5)
    r = use(a, d)
    row("a last line that is too long: said, not complete", r[0],
        [("claude", i, a, now - 5)], whole=False)
    row("... and any other folder is not known", r[1], [], "unknown", False)
    clean()

    # no conversation of its own: a subagent's, an old one's beside it
    i = new()
    made += [write(os.path.join(HOME, ".claude/projects/-o", x), said(
        a, now, isSidechain=True)) for x in (
            i + "/subagents/agent-a1.jsonl", "agent-a2.jsonl")]
    row("a Claude's subagents", use(a)[0], [], "none_seen")
    clean()

    # not readable
    if os.getuid():
        i = conv(said(a, now - 9), proj="-ok")
        conv(said(b, now - 9))
        for what, p in (("file", made[-1]), ("project folder",
                        os.path.dirname(made[-1])),
                        ("projects folder", HOME + "/.claude/projects"),
                        ("home", HOME + "/.claude")):
            os.chmod(p, 0)
            r = use(d, a)
            os.chmod(p, 0o700)
            row("an unreadable %s: unknown" % what, r[0], [], "unknown", False)
            if "project" not in what[:8] and what != "home":
                row("... what is found still counts", r[1],
                    [("claude", i, a, now - 9)], whole=False)
        rec = plant("ohome", cwd=W + "/no", codex=new(), home=CODEX + "/shut/in")
        os.makedirs(CODEX + "/shut/in/sessions")
        os.chmod(CODEX + "/shut", 0)
        row("a home below an unreadable folder: unknown", use(d)[0], [],
            "unknown", False)
        os.chmod(CODEX + "/shut", 0o700)
        gone(CODEX + "/shut", rec)
        clean()

    # the 20 newest
    ids = [conv(said(a, now - 100 - k)) for k in range(20)]
    row("20 of them", use(a)[0], [("claude", x, a, now - 100 - k)
                                 for k, x in enumerate(ids)])
    first = conv(said(a, now - 50))
    r = use(a, b)
    check("21: the 20 newest, and how many there are", got(r[0]) == [
        ("claude", x, a, t) for x, t in zip([first] + ids, [now - 50] + [
            now - 100 - k for k in range(19)])] and
        r[0]["conversations_total"] == 21 and r[0]["use"] == "resumable" and
        r[1]["conversations_total"] == 0, r)
    clean()

    # Codex
    def roll(first, *rest, z="", t=None, day=DAY, **kw):
        t = t or new()
        kw.setdefault("source", "cli")
        if first:
            kw["cwd"] = first
        text = cx("session_meta", now - 99, id=t, **kw) + "".join(rest)
        made.append(write(os.path.join(
            day, "rollout-2026-11-10T10-00-00-%s.jsonl%s" % (t, z)),
            zst(text.encode()) if z else text))
        return t

    def turn(cwd, t):
        return cx("turn_context", t, cwd=cwd)
    pad = cx("event_msg", now - 60, m='"turn_context" ' + "w" * 2000) * 200
    quote = cx("response_item", now - 55, type="function_call_output",
               output=turn(d, now), cwd=d, name="turn_context")
    for z in ("", ".zst"):
        i = roll(a, turn(c, now - 90), turn(b, now - 80), pad, quote, z=z)
        r = use(a, b, c, d)
        row("Codex%s: where it began" % z, r[0], [("codex", i, a, now - 55)])
        row("... its last turn's folder", r[1], [("codex", i, b, now - 55)])
        row("... not one between", r[2], [], "none_seen")
        check("... nor one an output quotes", r[3]["conversations"] == [] and
              r[3]["use"] == "none_seen", r[3])
        clean()
        big = cx("event_msg", now - 50, m="w" * 300000)
        i = roll(a, big, turn(b, now - 40)[:-1], z=z)
        row("... after a long line, with no newline", use(b)[0],
            [("codex", i, b, now - 40)])
        clean()
        i = roll(a, z=z)
        roll(b, z=z, source={"subagent": {"thread_spawn": {
            "parent_thread_id": i}}})
        roll(b, z=z, source={"subagent": "review"})
        r = use(a, b)
        row("... no turn yet", r[0], [("codex", i, a, now - 99)])
        check("... a subagent's is none", r[1]["conversations"] == [] and
              r[1]["conversations_total"] == 0, r[1])
        clean()
        roll(None, cx("event_msg", now, m="in " + a), z=z)
        r = use(a, b)
        row("... that says no folder: not known where it names it", r[0], [],
            "unknown", False)
        row("... and no matter elsewhere", r[1], [], "none_seen")
        clean()

    for z in ("", ".zst"):
        ok, end = turn(a, now - 80), turn(b, now - 70)
        for what, bad in (("cut", end[:-30] + "\n"), ("cut early", end[:20] +
                          "\n"), ("cut, no newline", '{"timest' +
                          '{"timestamp":"%s","type":"event_msg"}\n' %
                          iso(now - 65)), ("with a NUL", "\0" + end), (
                          "with a NUL in its name", end.replace("n_c", "\0")),
                          ("with no start", end[end.index("context"):]),
                          ("with a number "
                          "for one", cx("turn_context", now, cwd=1))):
            i = roll(a, ok, bad, pad, z=z)
            r = use(a, b)
            row("Codex%s, last turn %s: the good one's" % (z, what), r[0],
                [("codex", i, a, now - 60)], whole=False)
            row("... another folder is not known", r[1], [], "unknown", False)
            clean()
            roll(a, bad, ok, z=z)
            row("... with a good turn after it: no matter", use(d)[0], [],
                "none_seen")
            clean()
        roll(None, "", z=z)
        p = made[-1]
        i = os.path.basename(p)[28:64]
        text = cx("session_meta", now - 99, id=i, cwd=b)[:-30] + "\n" + ok
        write(p, zst(text.encode()) if z else text)
        row("Codex%s, a cut first line, a turn elsewhere" % z, use(b)[0], [],
            "unknown", False)
        text = '{"timestamp":"2026\n' + ok
        write(p, zst(text.encode()) if z else text)
        row("... cut before it says what it is", use(b)[0], [], "unknown",
            False)
        clean()

    # one that moves while the folders are listed, from one not listed yet to
    # one that was: tests/moves.c does it as they are opened
    lib = os.path.join(HOME, "moves.so")
    mac = sys.platform == "darwin"
    var = "DYLD_INSERT_LIBRARIES" if mac else "LD_PRELOAD"
    cc = shutil.which("cc")
    if not cc or subprocess.run(
            [cc, "-shared", "-fPIC", "-o", lib, os.path.join(HERE, "moves.c")]
            + ([] if mac else ["-ldl"])).returncode:
        print("  skip exact moves (no cc)")
        cc = None
    old = [os.path.join(HOME, ".claude/projects", x) for x in ("-m", "-m3")]
    for z, two in (("claude", old),
                   ("codex", [CODEX + "/archived_sessions", DAY])):
        for x in two:
            os.makedirs(x, exist_ok=True)
        for at, on in ((0, ""), (1, ""), (0, "1"), (1, "1")):
            if not cc:
                continue
            if z == "claude":
                i = conv(said(b, now - 9), proj=os.path.basename(two[at]))
            else:
                i = roll(b, turn(b, now - 9), day=two[at])
            name = os.path.basename(made.pop())
            env = {var: lib, "MOVE_A": two[0], "MOVE_B": two[1],
                   "MOVE_F": name, "MOVE_ON": on}
            ENV.update(env)
            r = use(b)[0]
            for k in env:
                del ENV[k]
            if on:
                row("%s %d: one that moves all the time" % (z, at), r, [],
                    "unknown", False)
            else:
                row("%s %d: one that moves once" % (z, at), r,
                    [(z, i, b, now - 9)])
            for x in two:
                if os.path.exists(os.path.join(x, name)):
                    os.unlink(os.path.join(x, name))
    clean()

    i = roll(a, turn(a, now - 80), day=CODEX + "/archived_sessions")
    row("an archived one", use(a)[0], [("codex", i, a, now - 80)])
    clean()
    i = roll(a, pad, z=".zst")
    with open(made[-1], "rb+") as h:
        h.truncate(os.path.getsize(made[-1]) - 9)
    r = use(a, d)
    row("a cut compressed one: said, not complete", r[0],
        [("codex", i, a, now - 60)], whole=False)
    row("... nor is any other folder", r[1], [], "unknown", False)
    clean()
    long = cx("event_msg", now - 50, m="w" * (17 << 20))
    i = roll(a, long, turn(b, now - 40), z=".zst")
    r = use(a, b, d)
    row("a compressed one, over a line that is too long", r[1],
        [("codex", i, b, now - 40)], whole=False)
    row("... not complete only where it names it", r[2], [], "none_seen")
    clean()
    if os.getuid():
        roll(a)
        os.chmod(made[-1], 0)
        row("an unreadable rollout: unknown", use(d)[0], [], "unknown", False)
        clean()
    ENV["CODEX_HOME"] = HOME + "/.codex-e"
    i, k = roll(a), roll(a, turn(a, now - 9), day=HOME +
                         "/.codex-e/sessions/2026/11/10")
    rec = plant("ocx", codex=i, argv=["codex"])
    r = use(a)[0]
    check("a revivable session's is left out, $CODEX_HOME is read",
          got(r) == [("codex", k, a, now - 9)] and r["use"] == "revivable", r)
    del ENV["CODEX_HOME"]
    gone(rec)
    clean()
    gone(HOME + "/.codex-e")

    # the decoder holds the end of the last block when the text's part before
    # it left less room
    lost = []
    for n in range(12):
        i = roll(a, *[cx("event_msg", now, m="v%d" % x * 500) for x in
                      range(100 + n * 7)], turn(b, now - 40), z=".zst")
        r = use(b)[0]
        if got(r) != [("codex", i, b, now - 40)] or not r["complete"]:
            lost.append((n, r))
        clean()
    check("compressed ones of many sizes: the last turn", not lost, lost[:2])
    # one folder is both agents' home
    ENV["CODEX_HOME"] = ENV["CLAUDE_CONFIG_DIR"] = HOME + "/.both"
    i, k = conv(said(a, now - 9), home=".both"), roll(
        a, turn(a, now - 8), day=HOME + "/.both/sessions/2026/11/10")
    row("one home of both", use(a)[0], [("codex", k, a, now - 8),
                                        ("claude", i, a, now - 9)])
    clean()
    gone(HOME + "/.both")
    # homes only a live session's programs have
    day = HOME + "/.codex-l/sessions/2026/11/10"
    os.makedirs(HOME + "/.claude-l/sessions")
    i, k = conv(said(a, now - 9), home=".claude-l"), roll(
        a, turn(a, now - 8), day=day)
    t = roll(OK, cx("event_msg", now - 7, m="in " + b), day=day)
    ENV.update(CLAUDE_CONFIG_DIR=HOME + "/.claude-l",
               CODEX_HOME=HOME + "/.codex-l", FAKE_CODEX_SNAP_TID=t)
    spawn("ohl", OK, os.path.join(REAL, "bin", "codex"))
    until(lambda: os.path.isdir(HOME + "/.codex-l/shell_snapshots") and
          os.listdir(HOME + "/.codex-l/shell_snapshots"))
    for x in ("CLAUDE_CONFIG_DIR", "CODEX_HOME", "FAKE_CODEX_SNAP_TID"):
        del ENV[x]
    r = use(a, b)
    row("homes only a live session's programs have", r[0],
        [("codex", k, a, now - 8), ("claude", i, a, now - 9)])
    check("... its own thread there is read", hows(r[1]) ==
          [("ohl", "live", "named")] and r[1]["complete"], r[1])
    kill("ohl")
    clean()
    gone(HOME + "/.claude-l", HOME + "/.codex-l",
         *[os.path.join(REC, x) for x in os.listdir(REC)])

    # said before the long reads: another one holds their lock
    i = conv(said(a, now - 9))
    with open(SOCK + "/.questions.lock", "w") as lk:
        fcntl.flock(lk, fcntl.LOCK_EX)
        r = use(a, b, ms=500)
    gone(SOCK + "/.questions.lock")
    row("cut at the limit: said", r[0], [("claude", i, a, now - 9)],
        whole=False)
    row("... the rest unknown", r[1], [], "unknown", False)
    before = tree(SOCK, STATE, HOME, REAL)
    use(a)
    check("nothing written", before == tree(SOCK, STATE, HOME, REAL))
    clean()


def stops():
    """One huge file (a hole, no disk), named at its end"""
    sid, now = new(), int(time.time())
    p = main_file(sid, "{}\n")
    with open(p, "rb+") as f:
        f.truncate(3 << 40)
        f.seek(0, 2)
        f.write(("\n" + line(W + "/s1", now) +
                 result(W + "/s3", now)).encode())
    rec = plant("huge", sid=sid)
    t = time.time()
    r = use(W + "/s1", W + "/s2", W + "/s3", ms=700)
    t = time.time() - t
    check("the limit inside a file: held (%.2f s)" % t,
          0.65 < t < 0.7 + SLACK)
    check("... what is known said, the rest unknown",
          hows(r[0]) == [("huge", "revivable", "named")] and
          r[1]["use"] == "unknown" and
          not r[0]["complete"] and not r[1]["complete"], r)
    check("... only listed so far: unknown, too",
          hows(r[2]) == [("huge", "revivable", "listed")] and
          r[2]["use"] == "unknown" and not r[2]["complete"], r)

    def begin(**kw):
        q = subprocess.Popen([DCH, "--path-use", "--json", W + "/s2"], env=ENV,
                             stdout=subprocess.PIPE, start_new_session=True,
                             **kw)
        time.sleep(0.4)
        check("reading", q.poll() is None)
        return q

    def left(q):
        try:
            os.killpg(q.pid, 0)
            return True
        except OSError:
            return False

    def over(q, what):
        t = time.time()
        try:
            q.wait(10)
        except subprocess.TimeoutExpired:
            q.kill()
            q.wait()
        t = time.time() - t
        check("%s ends it at once (%.2f s), nothing left" % (what, t),
              t < 2 and not left(q), q.returncode)    # else 60 s
    for s in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP):
        q = begin(preexec_fn=lambda: [signal.signal(x, signal.SIG_IGN) for x in
                                      (signal.SIGINT, signal.SIGHUP)])
        q.send_signal(s)
        over(q, s.name)
        check("... with no answer", q.stdout.read() == b"")
        q.stdout.close()
    q = begin()
    q.stdout.close()
    over(q, "a closed stdout")
    gone(p, rec)


def usage():
    for what, a in (("no folder", ["--json"]), ("no --json", [W]),
                    ("a relative folder", ["--json", "w"]),
                    ("an empty one", ["--json", W, ""]),
                    ("/", ["--json", "/"]), ("/ by ..", ["--json", "/a/.."]),
                    ("65 folders", ["--json"] + [W + "/%d" % k
                                                 for k in range(65)]),
                    ("a limit of 0", ["--json", "--timeout", "0", W]),
                    ("a limit that is no number",
                     ["--json", "--timeout", "1x", W]),
                    ("an unknown option", ["--json", "--all", W])):
        r = dch("--path-use", *a)
        check("usage: %s" % what, r.returncode == 2 and not r.stdout and
              r.stderr.startswith("dch: "), (r.returncode, r.stdout, r.stderr))
    r = use(*[W + "/n%d" % k for k in range(64)])
    check("64 folders, none there, no session: none_seen",
          all(x["use"] == "none_seen" and x["complete"] for x in r), r)
    r = use(HOME)[0]
    check("the home folder: never surely none", not r["complete"] and
          r["use"] == "unknown", r)


try:
    for part in (usage, matching, newest, named, ended, live, codex, outside,
                 stops):
        print("-- " + part.__name__)
        part()
finally:
    for n in names:
        dch("-k", n)
    for r_, d_, _ in os.walk(T):
        for x in d_:
            os.chmod(os.path.join(r_, x), 0o700)
    shutil.rmtree(T, ignore_errors=True)
print("FAIL" if fails else "OK", "path_use_test: %d failure(s)" % fails)
sys.exit(1 if fails else 0)
