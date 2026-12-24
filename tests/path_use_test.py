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
cannot be read is unknown, never none_seen; the time limit, signals, a closed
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
    d = json.dumps(dict(type="user", **kw))[:-1] + ',"t":"%s"' % text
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


def gone(*paths):
    for p in paths:
        (shutil.rmtree if os.path.isdir(p) else os.unlink)(p)


def new():
    return str(uuid.uuid4())


def hows(x):
    return sorted((b["name"], b["session"], b["how"]) for b in x["by"])


def zst(data):
    """A zstd frame of raw blocks (RFC 8878), window 8 MB"""
    out, k = b"\x28\xb5\x2f\xfd\x00\x68", 0
    while True:
        b = data[k:k + 65536]
        k += 65536
        last = k >= len(data)
        out += (len(b) << 3 | last).to_bytes(3, "little") + b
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
            ("match", "revivable", "mentioned")] and a["complete"] and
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
          [("mentioned", "aNOMETA", now - 500)], r[0])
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
          [("rev1", "revivable", "mentioned")], r[3])
    check("named by the one that can", hows(r[4]) ==
          [("rev1", "revivable", "mentioned")], r[4])
    check("named by the one that cannot", r[5]["use"] == "none_seen", r[5])
    check("nor one whose name only starts its folder's", r[8]["use"] ==
          "none_seen", r[8])
    check("a folder below its folder is not in use", r[6]["use"] ==
          "none_seen", r[6])
    check("the folder above is: two entries of one session",
          [x for x in hows(r[7]) if x[0] == "rev1"] ==
          [("rev1", "revivable", "cwd"), ("rev1", "revivable", "mentioned")],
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
            check("... nor leave it unknown, only the other",
                  [x["complete"] for x in r] == [True, False], r)
            os.chmod(p, 0o600)
        os.utime(p, (now - 30, now - 30))
        r = use(young)[0]
        check("one written within the slack is read", hows(r) ==
              [("rev1", "revivable", "mentioned")], r)
        os.utime(p, (now - 4000, now - 4000))
        os.rmdir(young)
        r = use(young)[0]
        check("a folder that is not there: no such skip", hows(r) ==
              [("rev1", "revivable", "mentioned")], r)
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
          [("hb", "revivable", "mentioned")] and r["complete"], r)
    main_file(s1, line(W + "/hx", now - 50))
    r = use(W + "/hx")[0]
    check("... one home by two names: read once", hows(r) ==
          [("ha", "revivable", "mentioned")], r)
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
    only("said", "mentioned")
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
          [hows(x) for x in r] == [[("liv", "live", "mentioned")]] * 2, r)
    gone(kid)
    os.utime(old)

    # one conversation, read once: under the live session
    rec = plant("liv-old", sid=sid)
    r = use(f["said"])[0]
    check("an ended record of the live conversation adds no second",
          hows(r) == [("liv", "live", "mentioned")], r)
    gone(rec)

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
          [("liv", "live", "mentioned")], r)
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
    dch("-k", "liv")
    until(lambda: not os.path.exists(SOCK + "/liv.sock"))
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
                           "payload": {"id": t, "source": src}},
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
    cut = roll(new(), '{"type":"session_meta" ' + W + "/cxcut")
    nid = write(os.path.join(DAY, "rollout-%s.jsonl" % ("x" * 70)),
                meta(other) + item(W + "/cxnid", now))
    r = use(W + "/cxodd", W + "/cxnew", W + "/cxcut", W + "/cxnid",
            W + "/cxno", a)
    check("rollouts that do not say whose they are: unknown where they name it",
          [(x["use"], x["complete"]) for x in r] == [("unknown", False)] * 4 +
          [("none_seen", True), ("revivable", True)], r)
    # one of these written long before the folder was made: whose it is, so
    # whether that one is live, is not known
    os.mkdir(W + "/cxodd")
    os.utime(odd, (now - 7200, now - 7200))
    r = use(W + "/cxodd")[0]
    check("... also one older than the folder", r["use"] == "unknown", r)
    gone(odd, new1, cut, nid)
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
              [("unknown", False), ("none_seen", True)], r)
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
    check("a live Codex", hows(r) == [("cxl", "live", "mentioned")] and
          r["by"][0].get("id") == tid and r["complete"], r)
    shutil.rmtree(CODEX + "/shell_snapshots")
    r = use(b)[0]
    check("a live Codex whose thread is not known: unknown",
          r["use"] == "unknown" and not r["complete"], r)
    dch("-k", "cxl")
    until(lambda: not os.path.exists(SOCK + "/cxl.sock"))
    gone(*[os.path.join(REC, x) for x in os.listdir(REC)])


def stops():
    """One huge file (a hole, no disk), named at its end"""
    sid, now = new(), int(time.time())
    p = main_file(sid, "{}\n")
    with open(p, "rb+") as f:
        f.truncate(3 << 40)
        f.seek(0, 2)
        f.write(("\n" + line(W + "/s1", now)).encode())
    rec = plant("huge", sid=sid)
    t = time.time()
    r = use(W + "/s1", W + "/s2", ms=700)
    t = time.time() - t
    check("the limit inside a file: held (%.2f s)" % t,
          0.65 < t < 0.7 + SLACK)
    check("... what is known said, the rest unknown",
          hows(r[0]) == [("huge", "revivable", "mentioned")] and
          r[1]["use"] == "unknown" and
          not r[0]["complete"] and not r[1]["complete"], r)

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
    for part in (usage, matching, newest, ended, live, codex, stops):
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
