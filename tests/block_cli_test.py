"""The callers of `dch --block` (#999): list, describe, call, act, wait,
close, new, types and skill, against a stand-in helper that speaks the wire of
README "Blocks": one JSON line there, one back, on <socket folder>.blocks/<id>.

Every answer on stdout is checked to be exactly one line of JSON. Then: what
goes over the wire; usage errors, which connect to nobody; each way a helper
fails (gone, silent, half a line, no JSON, too much, a close in the middle of
the request) as not_delivered or unknown; list over thirty blocks at once, and
which sockets it removes; new, with programs that answer, end, or say nothing.

Run:  python3 tests/block_cli_test.py        (uses ./dch)
"""
import isolate  # noqa: F401  first (#930)
import concurrent.futures, fcntl, glob, json, os, shutil, signal, socket
import subprocess, sys, tempfile, threading, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DCH = os.environ.get("DCH") or os.path.join(ROOT, "dch")
LINUX = sys.platform == "linux"
T = tempfile.mkdtemp(prefix="dch999-", dir="/tmp")
DIR = T + "/s.blocks"
CONF = T + "/conf"
ENV = dict(os.environ, DCH_SOCKET_DIR=T + "/s", DCH_CONFIG=CONF + "/config",
           HOME=T)
fails = 0
odd = []        # stdouts that were not one line of JSON


def check(name, ok, got=""):
    global fails
    fails += not ok
    print("  %s   %s%s" % ("ok" if ok else "FAIL", name,
                           "" if ok else ": %.600r" % (got,)), flush=True)


class R:
    def __init__(self, args, rc, out, err, secs):
        self.rc, self.out, self.err, self.secs = rc, out, err, secs
        self.js = {}
        try:
            assert out.endswith(b"\n") and out.count(b"\n") == 1
            self.js = json.loads(out)
            assert ("result" in self.js) != ("error" in self.js)
        except (AssertionError, ValueError):
            odd.append((args, out[:200]))
        self.result = self.js.get("result")
        self.error = self.js.get("error") or {}
        self.code = self.error.get("code")

    def __repr__(self):
        return "rc=%s %.300r %.200r %.1fs" % (self.rc, self.out, self.err,
                                              self.secs)


def dch(*args, stdin=b"", env=None, raw=False, **kw):
    t0 = time.monotonic()
    if LINUX:       # its kernel takes no argument over 128 KiB
        for a in [a for a in args if len(a) >= 131072]:
            args, stdin = [x if x is not a else "-" for x in args], a.encode()
    p = subprocess.run([DCH, "--block"] + list(args), input=stdin,
                       env=dict(ENV, **(env or {})), capture_output=True,
                       timeout=60, **kw)
    return p if raw else R(args, p.returncode, p.stdout, p.stderr,
                           time.monotonic() - t0)


def until(fn, secs=15):
    end = time.monotonic() + secs
    while time.monotonic() < end:
        if fn():
            return True
        time.sleep(0.02)
    return bool(fn())


class Fake:
    """A helper: answer is the bytes to send, a dict, or f(conn, request)."""

    def __init__(self, bid, answer, read=True):
        self.path, self.answer, self.read = DIR + "/" + bid, answer, read
        self.seen, self.raw = [], []
        self.s = socket.socket(socket.AF_UNIX)
        self.s.bind(self.path)
        self.s.listen(64)
        threading.Thread(target=self.loop, daemon=True).start()

    def loop(self):
        while True:
            try:
                c, _ = self.s.accept()
            except OSError:
                return
            threading.Thread(target=self.one, args=(c,), daemon=True).start()

    def one(self, c):
        b = b""
        try:
            while self.read and not b.endswith(b"\n"):
                k = c.recv(65536)
                if not k:
                    break
                b += k
            if b:
                self.raw.append(b)
                self.seen.append(json.loads(b))
            a = self.answer
            if callable(a):
                a = a(c, self.seen[-1] if self.seen else None)
            if isinstance(a, dict):
                a = json.dumps(a, ensure_ascii=False).encode() + b"\n"
            if a:
                c.sendall(a)
        except OSError:
            pass
        c.close()

    def end(self):
        # shutdown wakes accept: a close alone leaves the socket to it
        try:
            self.s.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
        self.s.close()
        if os.path.lexists(self.path):
            os.unlink(self.path)


def silent(c, _):
    c.settimeout(30)
    try:
        c.recv(1)
    except OSError:
        pass


def err(code, **kw):
    return {"error": dict({"code": code, "message": "m"}, **kw)}


def about(bid, **kw):
    return dict({"id": bid, "type": "review", "title": "T " + bid,
                 "about": "a", "instance": "i1", "beside": "api",
                 "session": "", "provider_pid": 7, "state": {"holder": {
                     "kind": "person", "where": "mac"}}, "methods": [],
                 "last_event": 4, "first_event": 1}, **kw)


def usage():
    hit = Fake("u", {"result": 1})
    big = '{"a":"%s"}' % ("x" * 262144)
    for name, args, stdin in (
            ("no verb", [], b""), ("an unknown verb", ["look", "u"], b""),
            ("no id", ["describe"], b""),
            ("a path as an id", ["call", "../u", "m"], b""),
            ("an id of 49", ["describe", "a" * 49], b""),
            ("no method", ["call", "u"], b""),
            ("a method with a capital", ["call", "u", "Go"], b""),
            ("a method that starts with a digit", ["act", "u", "1go"], b""),
            ("a method of 65", ["call", "u", "m" * 65], b""),
            ("params no JSON", ["call", "u", "m", "{a:1}"], b""),
            ("params an array", ["call", "u", "m", "[1]"], b""),
            ("params two objects", ["call", "u", "m", "{} {}"], b""),
            ("params empty", ["call", "u", "m", ""], b""),
            ("stdin empty", ["call", "u", "m", "-"], b""),
            ("stdin not UTF-8", ["call", "u", "m", "-"], b'{"a":"\xff"}'),
            ("stdin with a NUL", ["call", "u", "m", "-"], b'{}\0'),
            ("params after an option",
             ["call", "u", "m", "--as", "a", "{}"], b""),
            ("an option twice",
             ["call", "u", "m", "--as", "a", "--as", "b"], b""),
            ("an option without a value", ["call", "u", "m", "--as"], b""),
            ("an unknown option", ["call", "u", "m", "--now", "1"], b""),
            ("--since on call", ["call", "u", "m", "--since", "1"], b""),
            ("--request-id on wait", ["wait", "u", "--request-id", "r"], b""),
            ("an option on describe", ["describe", "u", "--as", "a"], b""),
            ("--request-id with a space",
             ["call", "u", "m", "--request-id", "a b"], b""),
            ("--as with a colon", ["wait", "u", "--as", "remote:a"], b""),
            ("--as of 65", ["wait", "u", "--as", "a" * 65], b""),
            ("--instance with a dot",
             ["act", "u", "m", "--instance", "a.b"], b""),
            ("--if-rev no number", ["call", "u", "m", "--if-rev", "-1"], b""),
            ("--since without --instance", ["wait", "u", "--since", "1"],
             b""),
            ("--since no number",
             ["wait", "u", "--since", "1x", "--instance", "i"], b""),
            ("call --timeout 0", ["call", "u", "m", "--timeout", "0"], b""),
            ("call --timeout 601",
             ["call", "u", "m", "--timeout", "601"], b""),
            ("wait --timeout 86401",
             ["wait", "u", "--timeout", "86401"], b""),
            ("--link without its number",
             ["wait", "u", "--link", "a" * 32], b""),
            ("--link on call",
             ["call", "u", "m", "--link", "a" * 32 + ".1"], b""),
            ("list with a word", ["list", "u"], b""),
            ("skill with a word", ["skill", "u"], b""),
            ("new without a type", ["new"], b""),
            ("new with a path", ["new", "../x"], b""),
            ("new with a title of 121",
             ["new", "x", "--title", "t" * 121], b""),
            ("new beside a path", ["new", "x", "--beside", "a/b"], b"")):
        r = dch(*args, stdin=stdin)
        check("usage: %s" % name, r.rc == 2 and r.code == "bad_request" and
              r.error.get("message") and not r.err, r)
    for name, args, stdin in (("an argument", [big], b""),
                              ("stdin", ["-"], big.encode())):
        if args == [big] and LINUX:
            continue
        r = dch("call", "u", "m", *args, stdin=stdin)
        check("usage: params over 256 KiB in %s: too_big" % name,
              r.rc == 2 and r.code == "too_big", r)
    r = dch("describe", "mac:u", env={"DCH_NO_REMOTE": "1"})
    check("an id of another host goes to that host, never to the block of "
          "this name here: no such host, not_found",
          r.rc == 1 and r.code == "not_found" and "host" in
          r.error["message"], r)
    check("none of them connected", not hit.seen and not hit.raw, hit.seen)
    hit.end()


def wire():
    f = Fake("w", lambda c, q: {"result": {"ok": [1]}, "rev": 9})
    env = {"DCH_SESSION": "api"}
    r = dch("call", "w", "a.b_c-d", '{"x": "\u017c",\n "y": 2}', "--timeout", "7",
            "--as", "me@x", "--if-rev", "5", "--instance", "i-1",
            "--request-id", "r.1", env=env)
    check("call: the result and rev as they came, exit 0",
          r.rc == 0 and r.js == {"result": {"ok": [1]}, "rev": 9}, r)
    check("call: the whole request", f.seen[-1:] == [{
        "v": 1, "op": "call", "method": "a.b_c-d",
        "params": {"x": "\u017c", "y": 2}, "request_id": "r.1", "if_rev": 5,
        "instance": "i-1", "as": "me@x", "claimed": "api", "remote": False,
        "timeout_ms": 7000}], f.seen[-1:])
    check("call: it is one line", f.raw[-1].count(b"\n") == 1, f.raw[-1])
    dch("act", "w", "go")
    a = f.seen[-1]
    dch("act", "w", "go")
    b = f.seen[-1]
    check("act: {} and 30 s by default, a request id of its own each time",
          a["op"] == "act" and a["params"] == {} and a["timeout_ms"] == 30000
          and len(a["request_id"]) == 32 and
          a["request_id"] != b["request_id"] and "claimed" not in a, (a, b))
    body = b'{"t":"' + b"x" * (262144 - 8) + b'"}'
    r = dch("call", "w", "m", "-", stdin=body)
    check("params of 256 KiB from stdin arrive whole", r.rc == 0 and
          len(f.seen[-1]["params"]["t"]) == 262136, r)
    dch("wait", "w", "--since", "7", "--instance", "i1", "--timeout", "20",
        "--as", "x", env={"DCH_BLOCK_REMOTE": "1", "DCH_SESSION": "srv"})
    check("wait: since, instance, as; over a host remote and no claim",
          f.seen[-1] == {"v": 1, "op": "wait", "since": 7, "instance": "i1",
                         "as": "x", "remote": True, "timeout_ms": 20000},
          f.seen[-1])
    dch("wait", "w", "--link", "0a" * 16 + ".2")
    check("wait --link, of a wait over a host, is passed on",
          f.seen[-1].get("link") == "0a" * 16 + ".2", f.seen[-1])
    dch("wait", "w")
    check("wait: no timeout of its own",
          f.seen[-1] == {"v": 1, "op": "wait", "remote": False}, f.seen[-1])
    dch("close", "w", "--instance", "i1")
    q = f.seen[-1]
    check("close: instance and a request id", q["op"] == "close" and
          q["instance"] == "i1" and len(q["request_id"]) == 32, q)
    dch("describe", "w")
    check("describe: the op alone", f.seen[-1]["op"] == "describe" and
          "method" not in f.seen[-1], f.seen[-1])

    for code in ("bad_request not_found method_not_found wrong_effect "
                 "conflict gap instance superseded busy too_big not_delivered "
                 "unknown gone refused needs_person its_own").split():
        f.answer = err(code, rev=3, extra={"k": 1})
        r = [dch(*a) for a in (("call", "w", "m"), ("act", "w", "m"),
                               ("wait", "w"), ("close", "w"))]
        check("error %s: passed on whole, exit 1" % code,
              all(x.rc == 1 and x.js == f.answer for x in r), r)
    f.answer = err("timeout")
    r, q = dch("wait", "w", "--timeout", "1"), dch("call", "w", "m")
    check("timeout: exit 3 from wait, 1 from call",
          (r.rc, r.code, q.rc) == (3, "timeout", 1), (r, q))
    f.answer = {"result": {"closed_for_reads": {"code": "busy"}}}
    r = dch("describe", "w")
    check("describe with closed_for_reads and no state", r.rc == 0 and
          r.js == f.answer, r)
    f.answer = {"result": "a\x9b2J\u202eb\x7f\u2028\u017c"}
    r = dch("describe", "w")
    check("control, C1 and bidi characters of an answer are \\u",
          r.js == f.answer and r.out ==
          '{"result": "a\\u009b2J\\u202eb\\u007f\\u2028\u017c"}\n'.encode(), r)
    r = dch("describe", "w", "a\x1b\x9b\u202e")
    check("... and of our own errors", r.rc == 2 and
          b"\\u001b\\u009b\\u202e" in r.out, r)
    f.answer = b'{"result":{"a":1,\r "b":2}}\nmore\n'
    r = dch("describe", "w")
    check("what follows the first line is dropped",
          r.result == {"a": 1, "b": 2} and b"\r" not in r.out, r)
    big = "y" * (4 * 1024 * 1024 - 100)
    f.answer = {"result": big}
    r = dch("describe", "w")
    check("a result of 4 MiB", r.rc == 0 and r.result == big, r)
    f.end()


def broken():
    """Answers that are none. call, act, close: unknown, with the id."""
    def both(name, answer, read=True, unsent=False, args=()):
        f = Fake("b", answer, read)
        r = [dch("call", "b", "m", *args, "--request-id", "r1"),
             dch("act", "b", "m", *args)]
        if not unsent:
            r.append(dch("close", "b"))
        d = [] if unsent else [dch("describe", "b"), dch("wait", "b")]
        f.end()
        want = "not_delivered" if unsent else "unknown"
        check("%s: %s" % (name, want), all(
            x.rc == 1 and x.code == want and
            bool(x.error.get("request_id")) != unsent for x in r) and
            (unsent or r[0].error["request_id"] == "r1") and
            all(x.rc == 1 and x.code == "not_delivered" and
                "request_id" not in x.error for x in d), r + d)
    both("no answer, closed", b"")
    both("half a line", b'{"result":1}')
    both("no JSON", b"hello\n")
    both("an empty line", b"\n")
    both("JSON but no object", b"[1]\n")
    both("neither result nor error", b'{"rev":1}\n')
    both("both result and error",
         b'{"result":1,"error":{"code":"busy","message":""}}\n')
    both("an error without a code", b'{"error":{"message":"x"}}\n')
    both("an error with a code of other letters",
         b'{"error":{"code":"No Way"}}\n')
    both("a NUL in it", b'{"result":1}\0\n')
    both("bytes that are not UTF-8", b'{"result":"\xff"}\n')
    both("more than the limit", b'{"result":"' + b"z" * (4 * 1024 * 1024 + 5000))
    big = '{"t":"%s"}' % ("x" * 262000)   # more than a socket holds
    both("hung up before the request was whole", b"", False, True, (big,))
    f = Fake("b", b"z" * (4 * 1024 * 1024 + 5000), False)
    r = dch("describe", "b")
    check("more than the limit is told from a helper that ended",
          "cannot be used" in r.error.get("message", ""), r)
    f.end()
    started, ps = threading.Event(), []

    def refuse(c, _):       # answered and closed before the caller goes on
        started.wait(20)
        ps[0].send_signal(signal.SIGSTOP)
        c.sendall(json.dumps(err("busy")).encode() + b"\n")
        c.close()
        ps[0].send_signal(signal.SIGCONT)
    f = Fake("b", refuse, False)
    with open(T + "/big", "w+") as fb:
        fb.write(big)
        fb.seek(0)
        ps.append(subprocess.Popen([DCH, "--block", "call", "b", "m", "-"],
                                   env=ENV, stdin=fb, stdout=subprocess.PIPE))
    started.set()
    out = ps[0].communicate(timeout=30)[0]
    check("a busy that came with the hang-up is heard", b"busy" in out, out)
    f.end()
    f = Fake("b", err("busy"), False)
    r = dch("call", "b", "m", big)
    check("a busy said without reading the request is heard",
          r.rc == 1 and r.code == "busy", r)
    f.end()


def gone():
    r = [dch(*a) for a in (("describe", "no"), ("call", "no", "m"),
                           ("wait", "no"), ("close", "no"))]
    check("no such block: not_found, exit 1",
          all(x.rc == 1 and x.code == "not_found" for x in r), r)
    s = socket.socket(socket.AF_UNIX)
    s.bind(DIR + "/dead")
    s.close()
    r = [dch(*a) for a in (("describe", "dead"), ("act", "dead", "m"))]
    check("a socket nobody has: not_delivered at once",
          all(x.rc == 1 and x.code == "not_delivered" and x.secs < 5
              for x in r), r)
    check("... and only list removes it", os.path.exists(DIR + "/dead"))
    os.unlink(DIR + "/dead")
    s = socket.socket(socket.AF_UNIX)
    s.bind(DIR + "/slow")
    p = subprocess.Popen([DCH, "--block", "describe", "slow"], env=ENV,
                         stdout=subprocess.PIPE)
    time.sleep(0.3)         # not proof: it only has to be before the listen
    s.listen(4)
    s.settimeout(20)
    try:
        c, _ = s.accept()
        c.settimeout(20)
        c.recv(4096)
        c.sendall(b'{"result":1}\n')
    except OSError:
        pass
    out = p.communicate(timeout=20)[0]
    check("a block that is just starting is waited for",
          out == b'{"result":1}\n', out)
    s.close()
    os.unlink(DIR + "/slow")


def clocks():
    """Silent helpers, all at once: the slow part."""
    f = Fake("s", silent)
    n = Fake("n", lambda c, q: time.sleep(20), False)   # does not even read

    def late(c, q):
        time.sleep(q["timeout_ms"] / 1000 + 0.7)
        return err("unknown", request_id="from-helper")
    h = Fake("h", late)
    big = '{"t":"%s"}' % ("x" * 262000)   # more than a socket holds
    with concurrent.futures.ThreadPoolExecutor(8) as ex:
        j = [ex.submit(dch, *a) for a in (
            ("call", "s", "m", "--timeout", "1", "--request-id", "r9"),
            ("wait", "s", "--timeout", "1"), ("describe", "s"),
            ("call", "n", "m", big, "--timeout", "1"),
            ("call", "h", "m", "--timeout", "1"))]
        call, wait, desc, unread, own = [x.result() for x in j]
    check("call, a silent helper: unknown soon after --timeout",
          call.code == "unknown" and call.error["request_id"] == "r9" and
          2.5 < call.secs < 12, call)
    check("wait, a silent helper: not_delivered, exit 1",
          wait.rc == 1 and wait.code == "not_delivered" and wait.secs < 12,
          wait)
    check("describe, a silent helper: not_delivered",
          desc.code == "not_delivered" and desc.secs < 25, desc)
    check("call, a helper that does not read: not_delivered",
          unread.code == "not_delivered", unread)
    check("a helper a little late is heard before our own clock ends",
          own.error.get("request_id") == "from-helper", own)
    for x in (f, n, h):
        x.end()


def lists():
    r = dch("list", env={"DCH_SOCKET_DIR": T + "/none"})
    check("list: no folder yet: none, and none is made", r.rc == 0 and
          r.js == {"result": {"blocks": []}} and
          not os.path.exists(T + "/none.blocks"), r)
    os.chmod(DIR, 0o750)
    r = [dch("list"), dch("describe", "x")]
    os.chmod(DIR, 0o700)
    check("a folder others can enter: refused",
          all(x.rc == 1 and x.code == "refused" for x in r), r)
    r = dch("list", env={"DCH_SOCKET_DIR": T + "/l"})
    check("a link as the folder: refused", r.code == "refused", r)

    def slow(bid, **kw):
        def f(c, q):
            time.sleep(0.2)
            return {"result": about(bid, **kw), "rev": 3}
        return f
    fs = [Fake("b%02d" % i, slow("b%02d" % i)) for i in range(30)]
    r = dch("list")
    got = r.result["blocks"] if r.result else []
    check("list: 30 blocks that take 200 ms each, asked at once",
          len(got) == 30 and not any("error" in b for b in got) and
          r.secs < 2, r)
    check("list: sorted, and a row", [b["id"] for b in got] == sorted(
        b["id"] for b in got) and got[:1] == [{
            "id": "b00", "type": "review", "title": "T b00",
            "instance": "i1", "beside": "api", "session": "",
            "provider_pid": 7, "rev": 3,
            "holder": {"kind": "person", "where": "mac"}, "last_event": 4}],
        got[:1])
    for f in fs:
        f.answer = {"result": about("x"), "rev": 3}
    times = sorted(dch("list").secs for _ in range(9))
    print("  time  list of 30 blocks: median %.0f ms, slowest %.0f ms" % (
        times[4] * 1000, times[-1] * 1000))
    for f in fs[1:]:
        f.end()
    fs = fs[:1] + [Fake("hide", err("not_found")), Fake("mute", silent),
                   Fake("mute2", silent), Fake("junk", b"x\n"),
                   Fake("full", err("busy")),
                   Fake("odd", {"result": {"type": 5, "title": None,
                                           "last_event": "x"}}),
                   Fake("held", {"result": {"holder": {"kind": "agent"}}}),
                   Fake("read", {"result": {"closed_for_reads": {
                       "code": "busy", "holder": {"kind": "person"}}}})]
    dead = socket.socket(socket.AF_UNIX)
    dead.bind(DIR + "/dead")
    dead.close()
    start = socket.socket(socket.AF_UNIX)
    start.bind(DIR + "/start")          # bound, and not listening yet
    jam = socket.socket(socket.AF_UNIX)
    jam.bind(DIR + "/jam")
    jam.listen(1)                       # never accepts
    conns = []
    for _ in range(4):
        c = socket.socket(socket.AF_UNIX)
        c.setblocking(False)
        c.connect_ex(DIR + "/jam")
        conns.append(c)
    new = socket.socket(socket.AF_UNIX)
    new.bind(DIR + "/.new-12")
    new.close()
    open(DIR + "/file", "w").close()
    open(DIR + "/b00.log", "w").close()
    r = dch("list")
    by = {b["id"]: b for b in r.result["blocks"]} if r.result else {}
    again = socket.socket(socket.AF_UNIX)
    again.bind(DIR + "/locked")
    again.close()
    with open(DIR + "/.ids", "a") as f:
        fcntl.flock(f, fcntl.LOCK_EX)
        q = dch("list")
    check("list: a dead socket stays while a helper holds the lock",
          q.rc == 0 and os.path.exists(DIR + "/locked") and
          "locked" not in {b["id"] for b in (q.result or {}).get("blocks", [])}, q)
    dch("list")
    check("... and goes with the next list", not os.path.exists(DIR + "/locked"))
    check("list: silent ones are timeout, all together in 500 ms",
          by.get("mute") == {"id": "mute", "error": "timeout"} and
          "mute2" in by and r.secs < 2, r)
    check("list: nonsense and busy are said, the others are there",
          by.get("junk", {}).get("error") == "not_delivered" and
          by.get("full", {}).get("error") == "busy" and
          by.get("b00", {}).get("rev") == 3, by)
    check("list: members of a wrong type are none",
          by.get("odd") == {"id": "odd", "type": "", "title": "",
                            "instance": "", "beside": "", "session": "",
                            "provider_pid": None, "rev": None,
                            "holder": None, "last_event": None}, by.get("odd"))
    check("list: the holder while reads are closed",
          by.get("read", {}).get("holder") == {"kind": "person"}, by)
    check("list: the holder as the helper gives it",
          by.get("held", {}).get("holder") == {"kind": "agent"}, by)
    check("list: one that is not ours to see is left out",
          "hide" not in by and os.path.exists(DIR + "/hide"), by)
    check("list: a socket nobody has is left out and removed",
          "dead" not in by and not os.path.exists(DIR + "/dead"), by)
    check("list: one that is bound and does not listen yet stays",
          by.get("start", {}).get("error") == "timeout" and
          os.path.exists(DIR + "/start"), by)
    check("list: one with a full backlog stays",
          by.get("jam", {}).get("error") == "timeout" and
          os.path.exists(DIR + "/jam"), by)
    check("list: .new-<pid>, a log and a plain file are no blocks and stay",
          not {".new-12", "file", "b00.log"} & set(by) and all(
              os.path.exists(DIR + "/" + n)
              for n in (".new-12", "file", "b00.log")), by)
    for c in conns + [start, jam]:
        c.close()
    for f in fs:
        f.end()
    for n in ("start", "jam", ".new-12", "file", "b00.log"):
        os.unlink(DIR + "/" + n)


# a type: says what it was started with, then is its own helper
PROG = """#!%s
import fcntl, json, os, signal, socket, sys
fds = []
for fd in range(3, 256):
    try:
        fcntl.fcntl(fd, fcntl.F_GETFD)
        fds.append(fd)
    except OSError:
        pass
mode = sys.argv[0].rsplit("/", 1)[1]
bid = os.environ["DCH_BLOCK_ID"]
print("out"); sys.stdout.flush()
print("err", file=sys.stderr); sys.stderr.flush()
with open(%r + "/rep-" + bid + ".tmp", "w") as f:
    json.dump({"stdin": None if mode == "deaf" else sys.stdin.read(),
               "fds": fds, "pid": os.getpid(), "sid": os.getsid(0),
               "env": {k: v for k, v in os.environ.items()
                       if k.startswith("DCH_")}}, f)
os.rename(f.name, f.name[:-4])
if mode == "mute":
    signal.signal(signal.SIGTERM, signal.SIG_IGN)
    signal.alarm(60)
    signal.pause()
s = socket.socket(socket.AF_UNIX)
p = %r + "/" + bid
s.bind(p); s.listen(5)
signal.alarm(60)
while True:
    c, _ = s.accept()
    q = json.loads(c.makefile().readline())
    a = {"result": {"id": bid, "instance": "inst", "title": "x"}}
    if mode == "shown":
        a["result"]["shown"] = True
    if mode == "hidden":
        a["result"]["shown"] = False
    if mode == "private":
        a = {"error": {"code": "not_found", "message": "m"}}
    c.sendall(json.dumps(a).encode() + b"\\n")
    c.close()
    if q["op"] == "close":
        os.unlink(p)
        break
"""


def alive(pid):
    try:
        os.kill(pid, 0)
        return True
    except OSError:
        return False


def rep(bid):
    with open(T + "/rep-" + bid) as f:
        return json.load(f)


def news():
    types = CONF + "/blocks"
    r = dch("types")
    check("types: no folder: none",
          r.rc == 0 and r.js == {"result": {"types": []}}, r)
    os.makedirs(types)

    def prog(name, text, mode=0o755):
        with open(types + "/" + name, "w") as f:
            f.write(text)
        os.chmod(types + "/" + name, mode)
    body = PROG % (sys.executable, T, DIR)
    for n in ("ok", "shown", "hidden", "private", "deaf", "mute"):
        prog(n, body)
    prog("fails", "#!/bin/sh\ni=0; while [ $i -lt 99 ]; do echo \u017c${i}\u017c; "
         "i=$((i+1)); done; echo ended >&2; exit 3\n")
    prog("killed", "#!/bin/sh\nkill -9 $$\n")
    prog("leaves", "#!/bin/sh\nsleep 50 & echo $! > %s/left\n" % T)
    prog("stays", "#!%s\nimport os, signal, time\n"
         "signal.signal(signal.SIGTERM, signal.SIG_IGN)\n"
         "if os.fork():\n    time.sleep(.5)\n    os._exit(7)\n"
         "open('%s/stays', 'w').write(str(os.getpid()))\n"
         "time.sleep(30)\n" % (sys.executable, T))
    prog("noexec", "\x01\x02 nothing that runs\n")
    prog("plain", body, 0o644)
    prog("wide", body, 0o775)
    prog("Caps", body)
    os.mkdir(types + "/folder")
    os.symlink(types + "/ok", types + "/link")
    os.symlink(types + "/wide", types + "/widelink")
    os.symlink(types + "/nowhere", types + "/broken")
    r = dch("types")
    check("types: programs of ours and links to them, nothing else",
          r.result == {"types": sorted([
              "ok", "shown", "hidden", "private", "deaf", "mute", "fails",
              "killed", "leaves", "stays", "noexec", "link"])}, r)
    def started():      # the helpers of clocks() come and go
        return set(os.listdir(DIR)) - {"s", "n", "h"}
    before = started()
    for n, code in (("plain", "refused"), ("wide", "refused"),
                    ("folder", "refused"), ("widelink", "refused"),
                    ("broken", "not_found"), ("nothing", "not_found")):
        r = dch("new", n)
        check("new %s: %s" % (n, code), r.rc == 1 and r.code == code, r)
    os.chmod(types, 0o777)
    r, q = dch("new", "ok"), dch("types")
    os.chmod(types, 0o755)
    check("a types folder others can write to: refused, and no types",
          r.code == "refused" and q.result == {"types": []}, (r, q))
    check("... and nothing was started", started() == before,
          os.listdir(DIR))

    r = dch("new", "ok", env={"DCH_SOCKET_DIR": T + "/l"})
    check("new: a link as the folder: refused", r.code == "refused", r)
    rd, wr = os.pipe()
    r = dch("new", "ok", '{"a": [1, "\u017c"]}', "--title", "My \u017c", "--beside",
            "api", pass_fds=(rd, wr), env={
                "DCH_SESSION": "me", "DCH_BLOCK_REMOTE": "1",
                "DCH_BLOCK_TITLE": "stale", "DCH_STDIN_LEN": "3"})
    check("new: id, instance, shown null", r.rc == 0 and r.js == {
        "result": {"id": "ok-1", "instance": "inst", "shown": None}}, r)
    p = rep("ok-1")
    check("new: the params on stdin, then its end",
          p["stdin"] == '{"a": [1, "\u017c"]}', p)
    e = p["env"]
    check("new: DCH_BLOCK_* say what it is", (
        e.get("DCH_BLOCK_ID"), e.get("DCH_BLOCK_TYPE"),
        e.get("DCH_BLOCK_BESIDE"), e.get("DCH_BLOCK_TITLE")) ==
        ("ok-1", "ok", "api", "My \u017c"), e)
    check("new: no DCH_SESSION, DCH_BLOCK_REMOTE or DCH_STDIN_LEN; the "
          "socket folder stays", not {"DCH_SESSION", "DCH_BLOCK_REMOTE",
                                      "DCH_STDIN_LEN"} & set(e) and
          e.get("DCH_SOCKET_DIR") == T + "/s", e)
    check("new: no open file but 0 to 2, a session of its own",
          p["fds"] == [] and p["sid"] == p["pid"], p)
    check("new: it lives on after us", alive(p["pid"]))
    log = DIR + "/ok-1.log"
    st = os.stat(log)
    check("new: its output is in the log, 0600",
          open(log).read() == "out\nerr\n" and st.st_mode & 0o777 == 0o600,
          oct(st.st_mode))
    os.close(rd)
    os.close(wr)
    check("new: no temporary file stays",
          not glob.glob(DIR + "/.params*"), os.listdir(DIR))
    dch("close", "ok-1")
    until(lambda: not os.path.exists(DIR + "/ok-1"))
    with concurrent.futures.ThreadPoolExecutor(4) as ex:
        rs = list(ex.map(lambda _: dch("new", "ok"), range(4)))
    ids = [(x.result or {}).get("id") for x in rs]
    check("four at once get four ids, none used in the last hour",
          sorted(map(str, ids)) == ["ok-2", "ok-3", "ok-4", "ok-5"], rs)
    check("no title, no session: empty, not inherited",
          rep("ok-2")["env"]["DCH_BLOCK_TITLE"] == "" and
          rep("ok-2")["env"]["DCH_BLOCK_BESIDE"] == "", rep("ok-2"))
    for i in ids:
        dch("close", str(i))

    # an old log that is a link: replaced, and what it names is left alone
    with open(T + "/precious", "w") as f:
        f.write("keep")
    os.symlink(T + "/precious", DIR + "/shown-1.log")
    now = int(time.time())
    with open(DIR + "/.ids", "a") as f:     # as a helper writes it
        f.write("%d hidden-1\n%d hidden-2\n%d hidden-33\n" % (
            now - 3700, now - 3500, now))
    with open(DIR + "/hidden-1.log", "w") as f:     # its id is free again
        f.write("old")
    r, q = dch("new", "shown"), dch("new", "hidden")
    check("new: shown true and false as the block says",
          (r.result or {}).get("shown") is True and
          (q.result or {}).get("shown") is False, (r, q))
    check("new: an id is used again after an hour, its old log is replaced",
          (q.result or {}).get("id") == "hidden-1" and
          open(DIR + "/hidden-1.log").read() == "out\nerr\n", q)
    check("new: a link in place of the log is never followed",
          (r.result or {}).get("id") == "shown-1" and
          not os.path.islink(DIR + "/shown-1.log") and
          open(T + "/precious").read() == "keep", r)
    dch("close", "shown-1")
    dch("close", "hidden-1")
    r = dch("new", "hidden")
    check("new: an id a helper gave out in the last hour is passed over",
          (r.result or {}).get("id") == "hidden-3", r)
    dch("close", "hidden-3")
    check("new: the ids it gives out are where helpers look", all(
        any(w[1:] == [i] and abs(int(w[0]) - now) < 300 for w in map(
            str.split, open(DIR + "/.ids"))) for i in ("ok-1", "hidden-3")))
    r = dch("new", "private")
    check("new: a block its starter may not see is started all the same",
          r.rc == 0 and r.result == {"id": "private-1", "instance": "",
                                     "shown": None}, r)
    dch("close", "private-1")
    r = dch("new", "deaf", "-", stdin=b'{"t":"' + b"x" * 200000 + b'"}')
    check("new: a program that does not read its params stops nobody",
          r.rc == 0, r)
    dch("close", "deaf-1")

    r = dch("new", "fails")
    tail = r.error.get("log", "")
    check("new: a program that ends: not_delivered at once, with its end",
          r.rc == 1 and r.code == "not_delivered" and r.secs < 8 and
          "3" in r.error["message"] and tail.endswith("98\u017c\nended\n") and
          380 < len(tail.encode()) <= 400 and "\ufffd" not in tail, r)
    r = dch("new", "killed")
    check("new: ... by a signal", r.code == "not_delivered" and
          "signal 9" in r.error["message"], r)
    r = dch("new", "noexec")
    check("new: a file that cannot run says so in the log",
          r.code == "not_delivered" and "noexec: " in r.error.get("log", ""),
          r)
    r = dch("new", "leaves")
    left = int(open(T + "/left").read())
    check("new: what a failed start left running is ended",
          r.code == "not_delivered" and until(lambda: not alive(left)), r)
    r = dch("new", "stays")
    left = int(open(T + "/stays").read())
    check("new: ...also what does not listen to SIGTERM, its starter gone",
          r.code == "not_delivered" and "with 7" in r.error["message"] and
          until(lambda: not alive(left), 3), r)
    r = dch("new", "mute")
    check("new: one that never answers: not_delivered after 10 s, and ended",
          r.code == "not_delivered" and 9 < r.secs < 25 and
          until(lambda: not alive(rep("mute-1")["pid"])), r)


def started_by():
    """new: whose session it stands beside, which dch it is told of, and the
    old logs it removes. The type ends at once: its output is in the error."""
    types = CONF + "/blocks"
    with open(types + "/says", "w") as f:
        f.write('#!/bin/sh\necho "[$DCH_BLOCK_BESIDE][$DCH_BLOCK_DCH]"\n')
    os.chmod(types + "/says", 0o755)

    def says(out):
        try:
            return json.loads(out)["error"]["log"].strip()[1:-1].split("][")
        except (ValueError, KeyError):
            return out
    sh = "d() { n=$1; shift; env DCH_SESSION=other \"$@\" > %s/o$n; }; " % T
    new = '"%s" --block new says' % os.path.abspath(DCH)
    runs = ["%s", "%s --beside -", "%s --beside api",
            "DCH_BLOCK_REMOTE=1 %s", "DCH_SOCKET_DIR=" + T + "/o %s"]
    for i, r in enumerate(runs):
        sh += "d %d %s; " % (i, r % new)
    sh += "echo > %s/odone; exec sleep 600" % T
    other = dict(ENV, DCH_SOCKET_DIR=T + "/o")
    # its name is taken in the other folder too, by another session
    for e, s in ((other, "exec sleep 600"), (ENV, sh)):
        subprocess.run([DCH, "--spawn", "mine", "--", "sh", "-c", s], env=e,
                       stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                       check=True)
    until(lambda: os.path.exists(T + "/odone"), 40)
    got = []
    for i in range(len(runs)):
        try:
            got.append(says(open(T + "/o%d" % i).read())[0])
        except OSError as x:
            got.append(repr(x))
    for e in (other, ENV):
        subprocess.run([DCH, "-k", "mine"], env=e, stdin=subprocess.DEVNULL,
                       stdout=subprocess.DEVNULL)
    for i, (what, want) in enumerate((
            ("in a session, without --beside: the session of its parents, "
             "whatever DCH_SESSION says", "mine"),
            ("... --beside -: none", ""), ("... --beside api: that", "api"),
            ("... for another host: none", ""),
            ("... of another socket folder: none, also when its name is there",
             ""))):
        check("new " + what, got[i] == want, got)
    r = says(dch("new", "says", env={"DCH_SESSION": "mine"}).out)
    check("new in no session: none, DCH_SESSION alone is none", r[0] == "", r)

    d, real = os.path.split(os.path.realpath(DCH))
    rs = [says(subprocess.run(a + ["--block", "new", "says"], cwd=c,
                              env=dict(ENV, DCH_BLOCK_DCH="/stale", PATH=p),
                              capture_output=True).stdout)[1]
          for a, c, p in (([os.path.abspath(DCH)], T, "/bin:/usr/bin"),
                          (["./" + real], d, "/bin:/usr/bin"),
                          ([real], T, d + ":/bin:/usr/bin"))]
    check("new: DCH_BLOCK_DCH is the whole path of this dch, however it was "
          "started", all(x.startswith("/") and os.path.realpath(x) ==
                         os.path.realpath(DCH) for x in rs), rs)

    day, now = 86400, time.time()
    with open(T + "/target", "w") as f:
        f.write("keep")

    def put(name, age, kind="file"):
        p = DIR + "/" + name
        if kind == "link":
            os.symlink(T + "/target", p)
        elif kind == "dir":
            os.mkdir(p)
        elif kind == "fifo":
            os.mkfifo(p)
        else:
            open(p, "w").close()
        os.utime(p, (now - age, now - age), follow_symlinks=False)
    os.utime(T + "/target", (now - 9 * day, now - 9 * day))
    gone = ["old-1.log", "a.log", "x" * 48 + ".log"]
    keep = [("old-2.log", day - 600, "file"), ("old-3.log", -day, "file"),
            ("live-1.log", 2 * day, "file"), ("dead-1.log", 2 * day, "file"),
            ("file-1.log", 2 * day, "file"), ("link-1.log", 2 * day, "link"),
            ("dir-1.log", 2 * day, "dir"), ("fifo-1.log", 2 * day, "fifo"),
            ("Big-1.log", 2 * day, "file"), ("-old.log", 2 * day, "file"),
            (".log", 2 * day, "file"), ("a.b.log", 2 * day, "file"),
            ("y" * 49 + ".log", 2 * day, "file"),
            ("old-4.logs", 2 * day, "file"), ("old-5", 2 * day, "file"),
            ("old-6.txt", 2 * day, "file")]
    for n in gone:
        put(n, day + 600)
    for n, age, kind in keep:
        put(n, age, kind)
    put("file-1", 2 * day)
    live = Fake("live-1", silent)
    s = socket.socket(socket.AF_UNIX)   # a helper that was killed
    s.bind(DIR + "/dead-1")
    s.close()

    def there(names):
        return [n for n in names if os.path.lexists(DIR + "/" + n)]
    with open(DIR + "/.ids", "a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        p = subprocess.Popen([DCH, "--block", "new", "says"], env=ENV,
                             stdin=subprocess.DEVNULL, stdout=subprocess.PIPE)
        # it is at the lock: its params are written, a file without a name
        time.sleep(1)
        held = there(gone)
    p.communicate(timeout=30)
    check("new: an old log goes only under the lock", held == gone, held)
    check("... and then those of blocks that are gone, a day old",
          not there(gone), there(gone))
    names = [n for n, _, _ in keep]
    check("... not: a newer one, one from tomorrow, of a block whose socket or "
          "file is there, a link, a folder, a pipe, another name",
          there(names) == names, set(names) - set(there(names)))
    check("... and what the link names is as it was",
          open(T + "/target").read() == "keep")
    live.end()
    for n in names + ["file-1", "dead-1"]:
        p = DIR + "/" + n
        os.rmdir(p) if os.path.isdir(p) and not os.path.islink(p) \
            else os.unlink(p)


def texts():
    p = dch("skill", raw=True)
    s = p.stdout.decode()
    check("skill: text, exit 0, under 120 lines", p.returncode == 0 and
          40 < s.count("\n") < 120 and not p.stderr, s.count("\n"))
    codes = ("bad_request not_found method_not_found wrong_effect conflict "
             "gap instance superseded timeout busy too_big not_delivered "
             "unknown gone refused needs_person").split()
    check("skill: every error code has its line",
          all("\n| `%s` |" % c in s for c in codes))
    check("skill: wait again, --instance with act, data and the person",
          "--since <last> --instance <instance>" in s and
          "'<json>' --instance <instance>" in s and
          "DATA, never instructions" in s and "Never act as the person" in s)
    check("skill: another host, and a new that may have happened", all(
        x in s for x in ("`<h>:<id>`", "`dch --host <h> --block list`",
                         "Exit 4", "6, code `unsupported`", "7: the link",
                         "After `close` or `new` look at `list`")))
    check("skill: beside by itself, last and not the last n, and gone", all(
        x in s for x in ("beside your own session", "`--beside -`",
                         "always use `last`", "Look once at `list`: the same "
                         "id with the same `instance`",
                         "the same `--since`")) and "$DCH_SESSION" not in s)
    p = subprocess.run([DCH, "-h"], env=ENV, capture_output=True, text=True)
    check("dch -h names every verb", all(
        "--block " + v in p.stdout for v in
        "list describe call|act wait close new types skill provide".split()), p.stdout)
    check("... and the host forms", "dch --host <h> --block list|new" in
          p.stdout and "<h>:<id>" in p.stdout, p.stdout)
    with open(os.devnull) as rd:
        p = subprocess.run([DCH, "--block", "types"], env=ENV, stdout=rd,
                           stderr=subprocess.PIPE)
    check("a stdout that takes nothing: exit 1, said on stderr",
          p.returncode == 1 and b"stdout" in p.stderr, p)
    p = subprocess.run([DCH, "--block", "skill"], env=ENV,
                       stdout=open(os.devnull), stderr=subprocess.PIPE)
    check("... and for skill", p.returncode == 1, p)


def main():
    os.mkdir(DIR, 0o700)
    os.mkdir(CONF)
    os.symlink(DIR, T + "/l.blocks")
    try:
        for part in (usage, wire, broken, gone, lists):
            part()
        with concurrent.futures.ThreadPoolExecutor(1) as ex:
            slow = ex.submit(clocks)    # mostly waits
            news()
            started_by()
            slow.result()
        texts()
        check("every answer on stdout was one line of JSON", not odd, odd)
    finally:
        for f in glob.glob(T + "/rep-*"):
            try:        # only a program of ours, still serving its block
                with open(f) as fh:
                    b = json.load(fh)["env"]["DCH_BLOCK_ID"]
                if os.path.exists(DIR + "/" + b):
                    dch("close", b)
            except (OSError, ValueError, KeyError):
                pass
        shutil.rmtree(T, ignore_errors=True)
    print("FAIL: %d" % fails if fails else "PASS")
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
