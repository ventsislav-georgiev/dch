"""`dch --block provide` (#998): the helper of a block, its two wires.

The provider here is this test, over the helper's own pipes; the callers are
raw sockets, so what the helper itself refuses is seen. Where it matters who
calls, the line goes through a small program in a real dch session, or in none
at all. The contract's 10 s are shortened with DCH_BLOCK_TEN_MS, which only
tests set.

Run:  python3 tests/block_provide_test.py        (uses ./dch)
"""
import isolate  # noqa: F401  first (#930)
import ctypes, json, os, re, signal, socket, stat, subprocess, sys, tempfile
import threading, time, traceback

HERE = os.path.dirname(os.path.abspath(__file__))
DCH = os.path.abspath(os.environ.get("DCH") or os.path.join(HERE, "..", "dch"))
MAC = sys.platform == "darwin"
T = tempfile.mkdtemp(prefix="b", dir=os.environ["XDG_RUNTIME_DIR"])
DIR = os.path.join(os.environ["XDG_RUNTIME_DIR"],
                   "dch-%d.blocks" % os.getuid())
failed = []
# by hand, one part of the test that ends at its first failure: a planted mistake
ONLY = os.environ.get("BLOCK_TEST_ONLY", "")

# A caller in a session: each connection to its socket is one to a block's,
# named in its first line, made by this process.
AGENT = r"""
import os, socket, sys, threading
if sys.argv[2:] == ["detach"] and os.fork():
    os._exit(0)
if sys.argv[2:] == ["detach"]:
    os.setsid()
def pump(a, b):
    try:
        while True:
            d = a.recv(65536)
            if not d:
                break
            b.sendall(d)
    except OSError:
        pass
    for s in (a, b):
        try:
            s.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
def one(c):
    f = c.makefile("rb", 0)
    path = f.readline().decode().strip()
    s = socket.socket(socket.AF_UNIX)
    s.connect(path)
    t = threading.Thread(target=pump, args=(s, c))
    t.start()
    pump(c, s)
    t.join()
    s.close()
    c.close()
l = socket.socket(socket.AF_UNIX)
l.bind(sys.argv[1] + ".new")
l.listen(64)
os.rename(sys.argv[1] + ".new", sys.argv[1])
while True:
    threading.Thread(target=one, args=(l.accept()[0],), daemon=True).start()
"""
# Connects to <dir>/up<i> the moment the name is there, for i in turn, and writes
# what the first connect to a name that exists gave: 0, or the errno.
POLL = r"""
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
int main(int c, char **v) { (void)c; alarm(120);
for (int i = 0, n = atoi(v[2]); i < n; i++) {
  struct sockaddr_un a; int s, r; memset(&a, 0, sizeof a); a.sun_family = AF_UNIX;
  snprintf(a.sun_path, sizeof a.sun_path, "%s/up%d", v[1], i);
  s = socket(AF_UNIX, SOCK_STREAM, 0);
  puts("on"); fflush(stdout);
  do r = connect(s, (struct sockaddr *)&a, sizeof a) ? errno : 0;
  while (r == ENOENT);
  close(s); printf("%d ", r); puts(""); fflush(stdout); }
return 0; }
"""
# Loaded into the helper: a SIGTERM just before its first poll() with a caller
# there, after it looked whether to stop. Four other fds are in each poll.
SIGNAL = r"""
#include <poll.h>
#include <signal.h>
#include <unistd.h>
static void hit(nfds_t n) { static int did;
if (n > 4 && !did) { did = 1; kill(getpid(), SIGTERM); } }
#ifdef __APPLE__
static int my_poll(struct pollfd *p, nfds_t n, int ms) { hit(n); return poll(p, n, ms); }
__attribute__((used, section("__DATA,__interpose"))) static struct {
  const void *to, *from; } ip[] = { { (const void *)my_poll, (const void *)poll } };
#else
#include <sys/syscall.h>
#include <time.h>
static int real(struct pollfd *p, nfds_t n, int ms) {
struct timespec t = { ms / 1000, ms % 1000 * 1000000L };
return syscall(SYS_ppoll, p, n, ms < 0 ? 0 : &t, 0, 0); }
int poll(struct pollfd *p, nfds_t n, int ms) { hit(n); return real(p, n, ms); }
int __poll_chk(struct pollfd *p, nfds_t n, int ms, size_t z) {
(void)z; hit(n); return real(p, n, ms); }
#endif
"""
# a Codex app-server that runs a command, as the shared daemon does
CODEX = r"""
#include <sys/wait.h>
#include <unistd.h>
int main(int c, char **v) { (void)c; pid_t p = fork();
if (!p) { execvp(v[2], v + 2); _exit(127); } waitpid(p, 0, 0); return 0; }
"""


def check(name, ok, got=None):
    print("%s %s%s" % ("ok  " if ok else "FAIL", name,
                       "" if ok else "  got %.400r" % (got,)), flush=True)
    if not ok:
        failed.append(name)
        if ONLY:
            sys.exit(1)


def until(fn, secs=15):
    end = time.time() + secs
    while not fn() and time.time() < end:
        time.sleep(0.01)
    return fn()


class Gone(Exception):
    pass


class Block:
    """A provider with its helper."""

    def __init__(self, hello=None, args=(), ten=None, raw=None, env=None,
                 argv0=None, ready=True, **more):
        e = dict(os.environ, **(env or {}))
        if ten:
            e["DCH_BLOCK_TEN_MS"] = str(ten)
        self.err = tempfile.TemporaryFile()
        self.p = subprocess.Popen([argv0 or DCH, "--block", "provide"] +
                                  list(args), executable=DCH, env=e,
                                  stdin=subprocess.PIPE, bufsize=0,
                                  stdout=subprocess.PIPE, stderr=self.err)
        self.lines, self.cv, self.end = [], threading.Condition(), False
        self.hold = threading.Event()   # clear: the provider reads nothing
        self.hold.set()
        threading.Thread(target=self.read, daemon=True).start()
        h = {"type": "review", "instance": "life1"}
        h.update(hello or {}, **more)
        self.instance = h["instance"]
        if raw is None:
            self.say({"v": 1, "hello": h})
        elif raw:
            self.write(raw)
        if ready:
            self.first = self.get(lambda m: "ready" in m or "error" in m)
            self.id = self.first.get("ready", {}).get("id")
            self.path = os.path.join(DIR, self.id or "none")

    def read(self):
        buf = b""
        while True:
            self.hold.wait()
            d = os.read(self.p.stdout.fileno(), 1 << 20)
            with self.cv:
                buf += d
                *ls, buf = buf.split(b"\n")
                self.lines += [json.loads(x) for x in ls]
                self.end = not d
                self.cv.notify_all()
            if not d:
                return

    def write(self, b):
        try:
            self.p.stdin.write(b)
        except BrokenPipeError:
            pass

    def say(self, *objs):
        b = b"".join(json.dumps(o).encode() + b"\n" for o in objs)
        v = memoryview(b)
        try:
            while v:
                v = v[self.p.stdin.write(v):]
        except BrokenPipeError:
            pass

    def get(self, pred, secs=15):
        """The next line that fits, taken out; the others stay."""
        end = time.time() + secs
        if isinstance(pred, str):
            key, pred = pred, lambda m: key in m
        with self.cv:
            while True:
                for i, m in enumerate(self.lines):
                    if pred(m):
                        return self.lines.pop(i)
                if self.end or time.time() > end:
                    raise Gone("no such line; there are %.300r" % self.lines)
                self.cv.wait(0.5)

    def has(self, key):
        with self.cv:
            return [m for m in self.lines if key in m]

    def conn(self, req=None, via=None, raw=None):
        assert self.id, self.first
        return Conn(self.path, req, via, raw)

    def ask(self, req, via=None, raw=None):
        return self.conn(req, via, raw).end()

    def sync(self):
        """Everything said so far was taken in."""
        r = self.ask({"op": "describe"})
        return r

    def serve(self, *reply, **kw):
        """Answers the next call."""
        m = self.get("call")
        self.say(dict({"reply": m["call"]}, **(kw or {"result": "r"})))
        return m

    def ended(self):
        """Its exit code, when it ends within 5 s."""
        until(lambda: self.p.poll() is not None, 5)
        return self.p.poll()

    def stop(self):
        try:
            self.p.stdin.close()
        except OSError:
            pass
        return self.p.wait(15)

    def tried(self, req, **answer):
        """Asks; (the reply, whether the provider was asked). When it was, it
        answers with this."""
        def asked():
            return self.has("call") or self.has("close")
        c = self.conn(req)
        until(lambda: asked() or not c.quiet(0.05))
        m = asked()
        if m:
            m = self.get(lambda x: x in m)
            self.say(dict({"reply": m.get("call") or m["close"]},
                          **(answer or {"result": "asked"})))
        return c.end(), bool(m)

    def lives(self):
        """It answers, and its process is there."""
        try:
            return "result" in self.sync() and self.p.poll() is None
        except OSError:
            return False

    def told(self, key):
        """The first line of this kind, when it comes within 5 s."""
        until(lambda: self.has(key), 5)
        return (self.has(key) and self.get(key)) or None

    def errs(self):
        self.err.seek(0)
        return self.err.read().decode()


class Conn:
    def __init__(self, path, req=None, via=None, raw=None):
        self.s = socket.socket(socket.AF_UNIX)
        self.s.settimeout(20)
        self.s.connect(via or path)
        if via:
            self.s.sendall(path.encode() + b"\n")
        if req is not None:
            raw = json.dumps(dict({"v": 1}, **req)).encode() + b"\n"
        self.sent = True
        if raw:
            try:
                self.s.sendall(raw)
            except OSError:     # the answer is there all the same
                self.sent = False

    def bytes(self):
        b = b""
        try:
            while True:
                d = self.s.recv(1 << 20)
                if not d:
                    break
                b += d
        except OSError as x:
            b = b or repr(x).encode()
        self.s.close()
        return b

    def end(self):
        b = self.bytes()
        try:
            if b.count(b"\n") == 1:
                return json.loads(b)
        except ValueError:
            pass
        return {"raw": b[:300]}

    def quiet(self, secs=0.2):
        """No answer yet, and the connection stands."""
        self.s.settimeout(secs)
        try:
            self.s.recv(1, socket.MSG_PEEK)
            return False
        except socket.timeout:
            return True
        finally:
            self.s.settimeout(20)

    def soon(self):
        """Its answer, when it comes within 5 s."""
        until(lambda: not self.quiet(0.05), 5)
        return None if self.quiet(0.05) else self.end()

    def close(self):
        self.s.close()


def code(r):
    return r.get("error", {}).get("code") if isinstance(r, dict) else r


def ns(r):
    return [e["n"] for e in r.get("result", {}).get("events", [])] \
        if "result" in r else code(r)


def spent(pid):
    """What the process has used: any wakeup shows."""
    if MAC:
        b = (ctypes.c_uint64 * 64)()
        ctypes.CDLL(None).proc_pid_rusage(pid, 0, b)
        return tuple(b[2:6])
    return tuple(re.findall(r"ctxt_switches:\s*(\d+)",
                            open("/proc/%d/status" % pid).read()))


def start_us(pid):
    """The process's start as the kernel has it, by another way."""
    if MAC:     # struct proc_bsdinfo: 136 bytes, the start is its end
        b = (ctypes.c_uint64 * 17)()
        ctypes.CDLL(None).proc_pidinfo(pid, 3, ctypes.c_uint64(0), b, 136)
        return b[15] * 1000000 + b[16]
    f = open("/proc/%d/stat" % pid).read().rsplit(")", 1)[1].split()
    boot = int(re.search(r"btime (\d+)", open("/proc/stat").read())[1])
    return boot * 1000000 + int(f[19]) * 1000000 // os.sysconf("SC_CLK_TCK")


W = {"name": "w", "effect": "write", "about": "writes", "params": {"x": "s"}}
M = [W, {"name": "r", "effect": "read"}, {"name": "o", "effect": "outside"},
     {"name": "odd", "effect": "maybe"}, {"name": "none"}]


def ev(n, **kw):
    return dict({"n": n, "kind": "comment", "at": 1735800000 + n,
                 "data": {"t": n}}, **kw)


def call(m="w", rid=None, op=None, **kw):
    r = {"op": op or ("call" if m in "wr" else "act"), "method": m}
    if rid:
        r["request_id"] = rid
    return dict(r, **kw)


def offers():
    print("-- hello, ids, the folder")
    b = Block(title="T", methods=M)
    st = os.lstat(b.path)
    check("ready with id and instance, as the first line",
          b.first == {"ready": {"v": 1, "id": "review-1", "instance": "life1",
                                "can": ["events", "by", "waiting"]}}, b.first)
    check("a socket of this user alone, in a folder of this user alone",
          stat.S_ISSOCK(st.st_mode) and not st.st_mode & 0o077 and
          stat.S_IMODE(os.stat(DIR).st_mode) == 0o700, oct(st.st_mode))
    check("nothing is left under the name it was bound by",
          not [f for f in os.listdir(DIR) if f.startswith(".new")],
          os.listdir(DIR))
    c = Block()
    check("the next one is the next number", c.id == "review-2", c.first)
    check("the provider's end is the block's: exit 0, no socket",
          b.stop() == 0 and not os.path.lexists(b.path))
    d = Block()
    check("an id given out in the last hour is not given again",
          d.id == "review-3", d.first)
    ids = os.path.join(DIR, ".ids")
    with open(ids, "w") as f:
        f.write("%d review-1\n" % (time.time() - 3700))
    e = Block()
    check("...but after an hour", e.id == "review-1", e.first)
    for x in (c, d, e):
        x.stop()
    b = Block(args=["named"], env={"DCH_BLOCK_ID": "env"})
    c = Block(env={"DCH_BLOCK_ID": "env"})
    check("the id of the argument, then of DCH_BLOCK_ID",
          (b.id, c.id) == ("named", "env"), (b.first, c.first))
    d = Block(args=["named"])
    check("a live id: exists, exit 1", code(d.first) == "exists" and
          d.p.wait(10) == 1 and b.sync()["result"]["id"] == "named", d.first)
    b.p.kill()
    b.p.wait()
    check("kill -9 of the helper leaves its socket",
          os.path.lexists(b.path))
    d = Block(args=["named"], instance="life2")
    check("...and the next one takes the id", d.id == "named" and
          d.sync()["result"]["instance"] == "life2", d.first)
    d.p.kill()
    d.p.wait()
    s = socket.socket(socket.AF_UNIX)
    s.bind(os.path.join(DIR, "held"))
    d = Block(args=["held"])
    check("a socket that is held but refuses (not listening yet): exists, and "
          "it stays", code(d.first) == "exists" and
          os.path.lexists(os.path.join(DIR, "held")), d.first)
    s.close()
    d.stop()
    d = Block(args=["held"])
    check("...and once nobody holds it the id is free", d.id == "held",
          d.first)
    d.stop()
    won = []
    for _ in range(6):
        two = [Block(args=["named"], ready=False) for _ in range(2)]
        f = [x.get(lambda m: True) for x in two]
        won.append(sorted("ready" if "ready" in x else code(x) for x in f))
        for x, y in zip(two, f):
            x.p.kill() if "ready" in y else None
            x.p.wait()
    check("two at the same moment over a dead one: exactly one, six times",
          won == [["exists", "ready"]] * 6, won)
    p = os.path.join(DIR, "file")
    open(p, "w").write("mine")
    d = Block(args=["file"])
    check("a file in the place of the socket stays", code(d.first) == "exists"
          and open(p).read() == "mine", d.first)
    os.unlink(p)
    c.stop()
    b = Block(args=["named"])
    b.stop()
    prog, n = os.path.join(T, "poll"), 60
    with open(prog + ".c", "w") as f:
        f.write(POLL)
    subprocess.run(["cc", "-O1", "-o", prog, prog + ".c"], check=True)
    p = subprocess.Popen([prog, DIR, str(n)], stdout=subprocess.PIPE)
    got = []
    for i in range(n):
        p.stdout.readline()     # it looks for the name already
        b = Block(args=["up%d" % i])
        got.append(int(p.stdout.readline() or -1))
        b.stop()
    p.wait()
    check("who connects the moment the name is there is never refused, %d "
          "starts" % n, got == [0] * n, got)

    print("-- a hello that is refused: one error line, exit 1, no socket")
    many = [{"name": "m%d" % i} for i in range(129)]
    for what, h in (
            ("no type", {"type": ""}), ("a bad type", {"type": "Re view"}),
            ("a type that makes no id", {"type": "-a"}),
            ("a long title", {"title": "x" * 121}),
            ("a control in the title", {"title": "a\x1bb"}),
            ("a bad beside", {"beside": "a/b"}),
            ("a bad session", {"session": "a/b"}),
            ("an about over 8 KiB", {"about": "x" * 8193}),
            ("a bad instance", {"instance": "a.b"}),
            ("a long instance", {"instance": "a" * 65}),
            ("a state that is a list", {"state": []}),
            ("a rev below 0", {"rev": -1}), ("a rev of 1.5", {"rev": 1.5}),
            ("a visible we do not know", {"visible": "me"}),
            ("a remote that is a word", {"remote": "yes"}),
            ("a session without start_us", {"sessions": [{"pid": 1}]}),
            ("a method in capitals", {"methods": [{"name": "Go"}]}),
            ("two methods of one name", {"methods": [W, W]}),
            ("129 methods", {"methods": many}),
            ("events that fall", {"events": [ev(2), ev(2)]}),
            ("an event with no kind", {"events": [{"n": 1}]}),
            ("an ack that is a word", {"acks": {"a": "1"}})):
        b = Block(h)
        check(what, code(b.first) == "bad_request" and b.p.wait(10) == 1 and
              not [f for f in os.listdir(DIR) if f[0] != "."],
              (b.first, os.listdir(DIR)))
    for what, raw, want in (
            ("no JSON", b"hi\n", "bad_request"),
            ("a NUL", b'{"v":1,"hello":{"type":"a"}}\0\n', "bad_request"),
            ("no hello in it", b'{"v":1}\n', "bad_request"),
            ("v 2", b'{"v":2,"hello":{"type":"a"}}\n', "bad_request"),
            ("over 4 MiB", b'{"v":1,"hello":{"type":"a","state":{"a":"' +
             b"x" * (4 << 20) + b'"}}}\n', "too_big")):
        b = Block(raw=b"", ready=False)
        v = memoryview(raw)
        try:
            while v:
                v = v[b.p.stdin.write(v):]
        except OSError:
            pass
        r = b.get(lambda m: True)
        check("the first line is %s" % what, code(r) == want and
              b.p.wait(10) == 1, r)
    b = Block(args=["Bad"])
    check("a bad id", code(b.first) == "bad_request", b.first)
    b = Block(args=["a", "b"], ready=False)
    check("two ids: usage, exit 2", code(b.get(lambda m: True)) ==
          "bad_request" and b.p.wait(10) == 2)
    b = Block(raw=b"", ten=200, ready=False)
    r = b.told("error")
    check("no first line in 10 s: timeout", r and code(r) == "timeout" and
          b.p.wait(10) == 1, r)
    b.stop()
    b = Block(raw=b"", ready=False)
    b.p.stdin.close()
    check("the provider ends before it", code(b.get(lambda m: True)) ==
          "bad_request" and b.p.wait(10) == 1)
    x = tempfile.mkdtemp(dir=T)
    os.mkdir(os.path.join(x, "dch-%d.blocks" % os.getuid()), 0o755)
    b = Block(env={"XDG_RUNTIME_DIR": x})
    check("a folder others can read: refused", code(b.first) == "refused",
          b.first)


def describes():
    print("-- describe, and what is wrong with a request")
    b = Block(title="T", about="how", beside="api", session="s",
              state={"a": "\x1b\x7f\u0085\u202e\u2066 \u00e9",
                     "holder": {"kind": "agent"}}, rev=3, methods=M,
              events=[ev(1), ev(2)])
    raw = b.conn({"op": "describe", "new_key": 1}).bytes()
    r = json.loads(raw)
    d = r.get("result", {})
    check("describe has all of it", r.get("rev") == 3 and
          [d.get(k) for k in ("id", "type", "title", "about", "instance",
                              "beside", "session", "first_event",
                              "last_event", "provider_pid", "shown",
                              "holder")] ==
          [b.id, "review", "T", "how", "life1", "api", "s", 1, 2,
           os.getpid(), None, {"kind": "agent"}], r)
    check("its methods, a missing or unknown effect is outside",
          [(m["name"], m["effect"]) for m in d["methods"]] ==
          [("w", "write"), ("r", "read"), ("o", "outside"),
           ("odd", "outside"), ("none", "outside")] and
          d["methods"][0]["params"] == {"x": "s"} and
          d["methods"][0]["about"] == "writes", d["methods"])
    check("controls and bidi are \\u in the line, the value is the same",
          d["state"]["a"] == "\x1b\x7f\u0085\u202e\u2066 \u00e9" and
          not re.search("[\x00-\x09\x0b-\x1f\x7f-\x9f\u202a-\u202e"
                        "\u2066-\u2069]", raw.decode()), raw)
    b.write(json.dumps({"state": {"a": "\x7f\u0085\u200f\u061c"}, "rev": 4},
                       ensure_ascii=False).encode() + b"\n")
    raw = b.conn({"op": "describe"}).bytes()
    check("...also when the provider wrote them as they are",
          json.loads(raw)["result"]["state"]["a"] ==
          "\x7f\u0085\u200f\u061c" and raw.count(b"\\u") >= 4 and
          b"\x7f" not in raw and b"\xc2\x85" not in raw, raw)
    b.say({"title": "new"}, {"shown": True}, {"methods": [W]},
          {"state": {"b": 1}})
    r = b.sync()
    check("title, shown, methods and state change; rev stays without one",
          r["rev"] == 4 and (r["result"]["title"], r["result"]["shown"],
                             len(r["result"]["methods"]),
                             r["result"]["state"], r["result"]["holder"]) ==
          ("new", True, 1, {"b": 1}, None), r)
    for what, raw in (
            ("no JSON", b"{\n"), ("a list", b"[]\n"), ("empty", b"\n"),
            ("a NUL", b'{"v":1,"op":"describe"}\0\n'),
            ("no UTF-8", b'{"v":1,"op":"describe","a":"\xff"}\n')):
        r = b.ask(None, raw=raw)
        check("a line that is %s: bad_request" % what,
              code(r) == "bad_request", r)
    for what, q in (
            ("no op", {}), ("an op we do not know", {"op": "list"}),
            ("a bad as", {"op": "wait", "as": "a/b"}),
            ("an as with :", {"op": "wait", "as": "remote:x"}),
            ("a long as", {"op": "wait", "as": "a" * 65}),
            ("a bad request id", call(rid="a b")),
            ("a method in capitals", call("w", method="W")),
            ("no method", {"op": "call"}),
            ("params that are a list", call(params=[])),
            ("an if_rev below 0", call(if_rev=-1)),
            ("no time", call(timeout_ms=0)),
            ("over 600 s", call(timeout_ms=600001)),
            ("a wait over a day", {"op": "wait", "timeout_ms": 86400001}),
            ("a since without instance", {"op": "wait", "since": 1}),
            ("a since after the last", {"op": "wait", "since": 3,
                                        "instance": "life1"})):
        r = b.ask(q)
        check("%s: bad_request" % what, code(r) == "bad_request", r)
    r = b.ask({"v": 2, "op": "describe"})
    check("v 2: bad_request with v 1", code(r) == "bad_request" and
          r["error"]["v"] == 1, r)
    r = b.tried(call(params={"a": "x" * 262144}))
    check("params over 256 KiB: too_big, not sent", code(r[0]) == "too_big"
          and not r[1], r)
    r = b.ask(None, raw=b'{"a":"' + b"x" * 2000000 + b'"}\n')
    check("a line over the most: too_big, heard by who still writes",
          code(r) == "too_big", r)
    c = b.conn()
    try:
        c.s.sendall(b'{"a":"' + b"x" * 3000000 + b'"}\n')
        r = code(c.end())
    except OSError as x:
        r = x
    check("...who writes on gets no broken pipe", r == "too_big", r)
    check("none of it came to the provider", not b.has("call"), b.lines)
    b.stop()


def calls():
    print("-- calls")
    b = Block(methods=M, rev=3)
    c = b.conn(call("w", "a1", params={"k": [1, "\u00e9"]}, if_rev=3,
                    timeout_ms=9000))
    m = b.get("call")
    who = m["caller"]
    me = who["session"] or "-"
    check("the provider's line has all of it",
          [m.get(k) for k in ("method", "effect", "params", "request_id",
                              "if_rev", "timeout_ms")] ==
          ["w", "write", {"k": [1, "\u00e9"]}, "a1", 3, 9000] and
          who["pid"] == os.getpid() and who["reader"] == me and
          who["remote"] is False and "shared" not in who, m)
    check("the caller's start is the kernel's",
          abs(who["start_us"] - start_us(os.getpid())) <= (0 if MAC else 1e6),
          (who, start_us(os.getpid())))
    c2 = b.conn(call("r", "a2"))
    m2 = b.get("call")
    b.say({"reply": m2["call"], "result": None})
    r2 = c2.end()
    b.say({"reply": m["call"], "result": {"ok": 1}, "rev": 4})
    r = c.end()
    check("answers in any order, rev of the block",
          r2 == {"result": None, "rev": 3} and
          r == {"result": {"ok": 1}, "rev": 4}, (r2, r))
    r = b.ask(call("w", "a1", params={"k": [1, "\u00e9"]}, if_rev=3))
    check("the same id again: the same reply, also with the old if_rev",
          r == {"result": {"ok": 1}, "rev": 4} and not b.has("call"), r)
    r = b.ask(call("w", "a1", op="act", params={"k": [1, "\u00e9"]}))
    check("the same id with the other verb: wrong_effect",
          code(r) == "wrong_effect", r)
    for what, q in (("other params", call("w", "a1", params={})),
                    ("another method", call("r", "a1"))):
        r = b.tried(q)
        check("the same id with %s: bad_request, not sent" % what,
              code(r[0]) == "bad_request" and not r[1], r)
    r = b.tried(call("w", "a3", if_rev=3))
    check("an old if_rev: conflict with rev, not sent", code(r[0]) ==
          "conflict" and r[0]["error"]["rev"] == 4 and not r[1], r)
    for m_, op, want in (("o", "call", "outside"), ("none", "call", "outside"),
                         ("w", "act", "write"), ("r", "act", "read")):
        r = b.tried(call(m_, op=op))
        check("%s of %s: wrong_effect, not sent" % (op, m_), code(r[0]) ==
              "wrong_effect" and r[0]["error"]["effect"] == want and
              not r[1], r)
    r = b.ask(call("nope"))
    check("method_not_found", code(r) == "method_not_found", r)
    for op in ("call", "act", "close"):
        r = b.tried(dict(call("o" if op == "act" else "w", op=op),
                         instance="old"), error={"code": "asked"})
        check("another life, %s: instance, not sent" % op, code(r[0]) ==
              "instance" and r[0]["error"]["instance"] == "life1" and
              not r[1], r)
    check("...and none of them came to the provider", not b.lines, b.lines)
    c = b.conn(call("o", instance="life1"))
    m = b.serve(error={"code": "my_own", "message": "no", "holder": {"k": 1}})
    r = c.end()
    check("the provider's own error as it is; an id was made",
          r == {"error": {"code": "my_own", "message": "no",
                          "holder": {"k": 1}}} and m["request_id"], r)
    c = b.conn(call("w", "bad"))
    b.serve(error={"code": "Not A Code"})
    r = c.end()
    check("an answer that cannot be read: unknown with the id",
          code(r) == "unknown" and r["error"]["request_id"] == "bad", r)
    c = b.conn(call("w", "big"))
    b.serve(result="x" * ((4 << 20) + 1))
    r = c.end()
    check("a result over 4 MiB: too_big", code(r) == "too_big", r)
    c = b.conn(call("w", "big2"))
    m = b.get("call")
    b.write(json.dumps({"reply": m["call"], "result": "\x7f" * 800000},
                       ensure_ascii=False).encode() + b"\n")
    r = c.end()
    check("...also when only its escapes make it that: it was done",
          code(r) == "too_big" and "was done" in r["error"]["message"] and
          b.ask(call("w", "big2")) == r and not b.has("call"), r)
    b.say({"reply": 999, "result": 1})
    check("a reply to an unknown number is ignored", "result" in b.sync())

    print("-- retries, late and gone")
    c, c2 = b.conn(call("w", "j1")), None
    m = b.get("call")
    c2 = b.conn(call("w", "j1"))
    check("a retry of a call under way waits", c2.quiet())
    c.close()
    b.sync()
    b.say({"reply": m["call"], "result": 7})
    r = c2.end()
    b.sync()
    check("the first caller leaves, the second gets the reply, no gone",
          r.get("result") == 7 and not b.has("gone") and not b.has("call"),
          (r, b.lines))
    two = [b.conn(call("w", "j2"))]
    m = b.get("call")
    two.append(b.conn(call("w", "j2")))
    two[1].quiet(0.1)
    for c in two:
        c.close()
    g = b.get("gone")
    c = b.conn(call("w", "j2"))
    c.quiet(0.1)
    c.close()
    time.sleep(0.1)
    b.sync()
    check("both leave: one gone, also after a third", g["gone"] == m["call"]
          and not b.has("gone"), (g, b.lines))
    b.say({"reply": m["call"], "result": 8})
    r = b.ask(call("w", "j2"))
    check("the reply of a call nobody waited for is kept",
          r.get("result") == 8 and not b.has("call"), r)
    r = b.ask(call("w", "l1", timeout_ms=150))
    m = b.get("call")
    check("no answer in time: unknown with the id, the provider hears late",
          code(r) == "unknown" and r["error"]["request_id"] == "l1" and
          b.told("late") == {"late": m["call"]}, r)
    c = b.conn(call("w", "l1"))
    c.quiet(0.1)
    b.say({"reply": m["call"], "result": 9})
    r = c.end()
    check("...a retry gets the late answer, sent once",
          r.get("result") == 9 and not b.has("call"), r)
    b.tried(call("r", "rd"), result=1)
    r = b.tried(call("r", "rd"), result=2)
    check("a read is not kept: the provider is asked again",
          r == ({"result": 2, "rev": 4}, True), r)
    for i in range(257):
        c = b.conn(call("w", "k%d" % i))
        b.serve(result=i)
        c.end()
    r = b.ask(call("w", "k1"))
    check("the last 256 replies are kept", r.get("result") == 1, r)
    r = b.tried(call("w", "k0"), result="again")
    check("...not the one before", r[1] and r[0]["result"] == "again", r)
    for i in range(3):
        c = b.conn(call("w", "h%d" % i))
        b.serve(result="x" * (3 << 19))
        c.end()
    a = b.tried(call("w", "h0"), result="again")
    r = b.tried(call("w", "h2"))
    check("...and not past 4 MiB", a[1] and a[0]["result"] == "again" and
          not r[1] and len(r[0].get("result", "")) == 3 << 19, a)

    print("-- limits")
    cs = [b.conn(call("w", "u%d" % i)) for i in range(32)]
    ms = [b.get("call") for _ in cs]
    r = b.tried(call("w", "u32"))
    check("32 calls under way, the next is busy, not sent", code(r[0]) ==
          "busy" and not r[1], r)
    c = b.conn(call("w", "u0"))
    check("...but not a retry of one", c.quiet())
    b.say(*[{"reply": m["call"], "result": 0} for m in ms])
    check("...and all get their answer", all(
        x.end().get("result") == 0 for x in cs + [c]))
    b.stop()

    b = Block(methods=M, ten=1500)
    half = [b.conn(raw=b'{"v":1,"op":"desc') for _ in range(62)]
    r = b.sync()
    check("62 callers with half a line hold nobody up", "result" in r, r)
    half += [b.conn(raw=b"{") for _ in range(2)]
    time.sleep(0.1)
    r = b.ask({"op": "describe"})
    check("64 connections, the next is busy", code(r) == "busy", r)
    t = time.time()
    check("no whole line in 10 s: dropped without a word",
          all(x.bytes() == b"" for x in half) and time.time() - t < 5 and
          "result" in b.sync())
    c = b.conn()
    for ch in b'{"v":1,"op":"describe"}\n':
        c.s.sendall(bytes([ch]))
    check("a line byte by byte", "result" in c.end())
    b.stop()


def waits():
    print("-- waits")
    b = Block(methods=M, rev=1)
    c = b.conn(call("r"))
    me = b.serve()["caller"]["session"] or "-"
    c.end()
    w = {"op": "wait"}
    c = b.conn(w)
    check("a wait with nothing there waits", c.quiet())
    b.say({"event": ev(1)})
    r = c.end()
    check("an event ends it", r == {"result": {
        "instance": "life1", "events": [ev(1)], "last": 1, "more": False},
        "rev": 1}, r)
    check("the provider hears delivered", b.get("delivered") ==
          {"delivered": {"reader": me, "n": 1}} and not b.has("read"))
    r = b.ask(w)
    check("without since, not acknowledged: the same again", ns(r) == [1], r)
    c = b.conn(dict(w, since=1, instance="life1"))
    check("since 1 acknowledges: read, and waits for the next",
          b.get("read") == {"read": {"reader": me, "n": 1}} and c.quiet())
    b.say({"event": ev(4)}, {"event": ev(4)}, {"event": ev(3)})
    check("numbers may jump", ns(c.end()) == [4])
    r = b.ask(w)
    check("...a number that does not rise is a bad line; without since goes "
          "on after the acknowledged", ns(r) == [4] and
          b.errs().count("skipped") == 2, (r, b.errs()))
    b.ask(dict(w, since=1, instance="life1"))
    b.ask(dict(w, since=4, instance="life1", timeout_ms=1))
    b.ask(dict(w, since=1, instance="life1", timeout_ms=1))
    check("an older since acknowledges nothing and takes nothing back",
          [m["read"]["n"] for m in b.has("read")] == [4] and
          code(b.ask(dict(w, timeout_ms=1))) == "timeout", b.has("read"))
    r = b.ask(dict(w, since=1, instance="old"))
    check("another life: instance", code(r) == "instance" and
          r["error"]["instance"] == "life1", r)
    b.ask(dict(w, **{"as": "x"}))
    d = b.get(lambda m: m.get("delivered", {}).get("reader") == me + "/x")
    check("the reader of --as is <session>/<as>, and has its own place",
          d["delivered"]["n"] == 4, d)
    t = time.time()
    r = b.ask(dict(w, since=4, instance="life1", timeout_ms=150))
    check("timeout", code(r) == "timeout" and time.time() - t >= 0.15, r)
    c, x = b.conn(w and dict(w, since=4, instance="life1")), b.conn(
        dict(w, since=4, instance="life1", **{"as": "x"}))
    c.quiet(0.1), x.quiet(0.1)
    c2 = b.conn(w)
    check("a newer wait of the same reader takes over, no other's",
          code(c.soon()) == "superseded" and x.quiet() and c2.quiet())
    c2.close()
    b.sync()
    with b.cv:
        b.lines.clear()
    b.say({"event": ev(5)})
    check("a wait whose caller left: only the other is delivered to",
          ns(x.end()) == [5] and b.get("delivered")["delivered"]["reader"] ==
          me + "/x" and not (b.sync() and b.has("delivered")), b.lines)
    b.ask(dict(w, since=5, instance="life1", timeout_ms=1))
    many = [b.conn(dict(w, since=5, instance="life1", **{"as": "m%d" % i}))
            for i in range(8)]
    [c.quiet(0.02) for c in many]
    c = b.conn(dict(w, since=5, instance="life1", **{"as": "m8"}))
    rem = b.conn(dict(w, since=5, instance="life1", remote=True))
    check("a ninth wait of a session ends the oldest, a remote one none",
          code(many[0].soon()) == "superseded" and c.quiet(0.05) and
          all(x.quiet(0.02) for x in many[1:]) and rem.quiet(0.02))
    b.say({"closed_for_reads": {"code": "busy", "message": "you",
                                "holder": {"kind": "person"}}},
          {"event": ev(6)})
    r = b.sync()
    check("closed for reads: no state, and why", "state" not in r["result"]
          and r["result"]["closed_for_reads"]["holder"] == {"kind": "person"},
          r)
    r = b.ask(w)
    check("...a new wait gets it as its error, who waits gets nothing",
          r == {"error": {"code": "busy", "message": "you",
                          "holder": {"kind": "person"}}} and c.quiet() and
          rem.quiet(0.02), r)
    c3 = b.conn(call("w"))
    b.serve(result=5)
    check("...a call still goes through", c3.end().get("result") == 5)
    b.say({"closed_for_reads": None})
    check("...and open again they get it", [ns(x.end()) for x in
                                            many[1:] + [c, rem]] == [[6]] * 9)
    b.say(*[{"event": ev(n)} for n in range(7, 1107)])
    r = b.ask(dict(w, since=6, instance="life1"))
    check("1000 events are kept: a since before them is a gap",
          code(r) == "gap" and (r["error"]["first_event"],
                                r["error"]["last_event"]) == (107, 1106), r)
    check("...also the acknowledged one", code(b.ask(w)) == "gap")
    r = b.ask(dict(w, **{"as": "new"}))
    check("...a new reader starts at the first kept; 100 at once, more",
          ns(r) == list(range(107, 207)) and r["result"]["more"] is True and
          r["result"]["last"] == 206, r)
    r = b.ask(dict(w, since=1006, instance="life1"))
    check("...the last 100: no more", ns(r) == list(range(1007, 1107)) and
          r["result"]["more"] is False, r)
    b.say(*[{"event": ev(n, data="x" * 700000)} for n in range(2001, 2009)])
    r = b.ask(dict(w, since=2005, instance="life1"))
    check("1 MiB at once", ns(r) == [2006] and r["result"]["more"], ns(r))
    r = b.sync()["result"]
    check("4 MiB are kept", (r["first_event"], r["last_event"]) ==
          (2004, 2008), (r["first_event"], r["last_event"]))
    b.say({"event": ev(2009, data="x" * 2000000)})
    r = b.ask(dict(w, since=2008, instance="life1"))
    check("one over 1 MiB comes alone", ns(r) == [2009], ns(r))
    b.stop()
    b = Block(events=[ev(5), ev(6)], acks={me: 5, me + "/a": 9})
    r = b.ask(w)
    check("a restart with an acknowledgement above the events kept: gap",
          code(r) == "gap", r)
    r = b.sync()["result"]
    check("...numbers go on after the highest of them",
          (r["first_event"], r["last_event"]) == (0, 9), r)
    b.stop()
    b = Block(events=[ev(5), ev(6)], acks={me: 5})
    check("...this reader gets the one after its own", ns(b.ask(w)) == [6])
    r = b.ask(dict(w, since=2, instance="life1"))
    check("...what the provider no longer has is a gap", code(r) == "gap", r)
    b.stop()


def together():
    print("-- events that belong together")
    b = Block(methods=M, events=[ev(1)])
    w = {"op": "wait", "instance": "life1"}
    c = b.conn(dict(w, since=1))
    x = b.conn(dict(w, since=1, **{"as": "x"}))
    c.quiet(0.1), x.quiet(0.1)
    b.say({"events": [ev(2), ev(3), ev(7)]})
    r = [c.end(), x.end()]
    check("three in one line: each waiter wakes once and has all three",
          [ns(y) for y in r] == [[2, 3, 7]] * 2 and
          r[0]["result"]["last"] == 7 and not r[0]["result"]["more"], r)
    c = b.conn(dict(w, since=7))
    c.quiet(0.1)
    bad = [[], {}, 1, None, [ev(8), ev(8)], [ev(9), ev(8)], [ev(7), ev(8)],
           [ev(8), {"n": 9}], [ev(8), 9], [ev(8), ev(9, kind="a b")],
           [ev(n) for n in range(8, 109)]]
    for v in bad:
        b.say({"events": v})
    b.say({"events": [ev(8)], "event": ev(8)})
    r = b.sync()["result"]
    check("one bad event, none, 101, not a list, two things: a bad line, and "
          "nothing of it is there", c.quiet() and r["last_event"] == 7 and
          b.errs().count("skipped") == len(bad) + 1, (r, b.errs()))
    b.say({"events": [ev(n) for n in range(8, 108)]})
    r = c.end()
    check("...100 are one answer", ns(r) == list(range(8, 108)) and
          not r["result"]["more"], r)
    for i in range(10):
        b.say({"events": [ev(n + 200 + i * 100) for n in range(100)]})
    r = b.sync()["result"]
    check("1000 are kept over lines of many", (
        r["first_event"], r["last_event"]) == (200, 1199), r)
    c = b.conn(dict(w, since=1199))
    c.quiet(0.1)
    b.say({"events": [ev(2000 + n, data="x" * 300000) for n in range(13)]})
    r = c.end()
    check("more than 1 MiB in one line: as much as one answer has, and more",
          ns(r) == [2000, 2001, 2002] and r["result"]["more"] and
          r["result"]["last"] == 2002, ns(r))
    # 80 events without at and data, short on the wire: 4 MiB only when kept
    pad = (4 * 1048576 + 3900 - 80 * 34) // 80
    c = b.conn(dict(w, since=2012))
    c.quiet(0.1)
    line = json.dumps({"events": [
        {"n": 3000 + n, "kind": "k", "data": "y" * pad}
        for n in range(80)]}, separators=(",", ":"))
    b.write(line.encode() + b"\n") if len(line) <= 4 * 1048576 + 4096 else 0
    r, d = c.end(), b.sync()["result"]
    check("a line whose end pushes out its own first event: gap, never a hole",
          code(r) == "gap" and 3000 < d["first_event"] < 3010 and
          d["last_event"] == 3079 and
          r["error"]["first_event"] == d["first_event"], (len(line), r, d))
    b.stop()
    b = Block()
    c = b.conn({"op": "wait"})
    c.quiet(0.1)
    b.say({"closed_for_reads": {"code": "busy", "message": "m"}},
          {"events": [ev(1), ev(2)]})
    b.sync()
    q = c.quiet()
    b.say({"closed_for_reads": None})
    check("closed for reads: they wait, and come together",
          q and ns(c.end()) == [1, 2])
    b.stop()


def who_waits():
    print("-- the provider hears who waits")
    b = Block(methods=M, events=[ev(1)])
    c = b.conn(call("r"))
    me = b.serve()["caller"]["session"] or "-"
    c.end()
    w = {"op": "wait", "since": 1, "instance": "life1"}

    def line(name, on):
        return {"waiting": {"reader": name, "on": on}}

    def off(*names):
        """These stop, in any order, and nobody else."""
        got = [b.told("waiting") for _ in names]
        return sorted(map(str, got)) == sorted(
            str(line(n, False)) for n in names) and not b.has("waiting")

    b.ask({"op": "wait"})
    b.say({"closed_for_reads": {"code": "busy", "message": "m"}})
    b.sync()
    b.ask(w)
    b.say({"closed_for_reads": None})
    b.ask(dict(w, since=9))
    b.sync()
    check("answered at once, by an event, as closed or as wrong: nothing said",
          not b.has("waiting"), b.lines)
    c = b.conn(w)
    check("a wait begins to wait: on", b.told("waiting") == line(me, True))
    c2 = b.conn(w)
    r = code(c.end())
    b.say({"event": ev(2)})
    c2.end()
    c = b.conn(dict(w, since=2))
    c.quiet(0.1)
    time.sleep(2.3)
    check("replaced, answered and there again within 2 s: nothing said",
          r == "superseded" and c.quiet(0.02) and not b.has("waiting"),
          b.lines)
    t = time.time()
    b.say({"event": ev(3)})
    c.end()
    check("answered, and nobody comes again: off, after 2 s", off(me) and
          1.9 < time.time() - t < 4, (time.time() - t, b.lines))
    b.sync()
    u = spent(b.p.pid)
    time.sleep(1)
    check("...and then not one wakeup", spent(b.p.pid) == u,
          (u, spent(b.p.pid)))
    w["since"] = 3
    c = b.conn(w)
    check("...it waits again: on again", b.told("waiting") == line(me, True))
    c.close()
    check("its caller left: off", off(me), b.lines)
    b.ask(dict(w, timeout_ms=20))
    check("timed out: on and off", b.told("waiting") == line(me, True) and
          off(me), b.lines)

    def lk(n, **kw):
        return dict(w, remote=True, link="a" * 32 + ".%d" % n, **kw)
    r = [code(b.ask(lk(n, timeout_ms=900))) for n in (1, 2, 3)]
    b.say({"closed_for_reads": {"code": "busy", "message": "m"}})
    r += [code(b.ask(lk(n, timeout_ms=900))) for n in (4, 5)]
    b.say({"closed_for_reads": None})
    b.sync()
    check("the links of a chain: on once, also while closed for reads",
          r == ["timeout"] * 5 and b.told("waiting") == line("remote:-", True)
          and not b.has("waiting"), (r, b.lines))
    check("...and off when no next one comes", off("remote:-"), b.lines)
    nine = []
    for i in range(9):
        nine.append(b.conn(dict(w, **{"as": "n%d" % i})))
        b.get(lambda m: m == line("%s/n%d" % (me, i), True))
    check("a ninth wait ends the oldest: off for that one alone",
          code(nine[0].end()) == "superseded" and off(me + "/n0"), b.lines)
    t = time.time()
    b.say({"event": ev(4)})
    [c.end() for c in nine[1:]]
    check("eight that end together", off(*[me + "/n%d" % i
                                           for i in range(1, 9)]), b.lines)
    # 1024 readers are kept; these are answered at once
    stays = b.conn(dict(w, since=4, **{"as": "stays"}))
    b.get("waiting")
    left = b.conn(dict(w, since=4, **{"as": "left"}))
    b.get("waiting")
    left.close()
    b.sync()
    with b.cv:
        b.lines.clear()
    t = time.time()
    for i in range(0, 1040, 40):
        cs = [b.conn(dict(w, since=0, **{"as": "f%d" % k}))
              for k in range(i, i + 40)]
        [c.end() for c in cs]
    t = time.time() - t
    check("who left and is forgotten: off all the same (%.1f s)" % t,
          off(me + "/left"), b.has("waiting"))
    b.say({"event": ev(5)})
    r = stays.end()
    c = b.conn({"op": "wait", "as": "stays"})
    check("who waits is not forgotten, nor what it read",
          ns(r) == [5] and ns(c.end()) == [5], r)
    off(me + "/stays")
    c = b.conn(dict(w, since=5))
    b.get("waiting")
    b.stop()
    until(lambda: b.end)
    check("the helper ends: the wait is gone, the end of its lines says it",
          code(c.end()) == "gone" and b.end and not b.has("waiting"), b.lines)


def made_by():
    print("-- who made an event")
    b = Block(methods=M, events=[ev(1)])
    c = b.conn(call("r"))
    me = b.serve()["caller"]["session"] or "-"
    c.end()
    w = {"op": "wait", "instance": "life1"}
    x = {"as": "x"}
    c, y = b.conn(dict(w, since=1)), b.conn(dict(w, since=1, **x))
    c.quiet(0.1), y.quiet(0.1)
    b.say({"event": ev(2, by=me)})
    r = y.end()
    check("its own event does not end its wait, another's it does",
          c.quiet() and ns(r) == [2] and r["result"]["last"] == 2, r)
    check("...nobody hears that it was delivered to who made it",
          [b.get("delivered")] + b.has("delivered") ==
          [{"delivered": {"reader": me + "/x", "n": 2}}], b.lines)
    b.say({"event": ev(3, by=me + "/x")})
    r = c.end()
    check("...the next one does, without the own before it; last is its n",
          ns(r) == [3] and r["result"]["events"] == [ev(3)] and
          r["result"]["last"] == 3, r)
    b.say({"events": [ev(4, by=me), ev(5), ev(6, by=me), ev(7), ev(8, by=me),
                      ev(9, by=me)]})
    b.sync()
    b.get(lambda m: m.get("delivered", {}).get("n") == 3)   # of before
    with b.cv:
        b.lines.clear()
    r = b.ask(dict(w, since=3))
    check("among others': left out, and last counts those at the end too",
          ns(r) == [5, 7] and r["result"]["last"] == 9 and
          r["result"]["more"] is False, r)
    check("...delivered is the last one it got",
          b.told("delivered") == {"delivered": {"reader": me, "n": 7}},
          b.lines)
    r = b.ask(dict(w, since=5))
    check("...a since in the middle", ns(r) == [7] and
          r["result"]["last"] == 9, r)
    b.sync()
    with b.cv:
        b.lines.clear()
    c = b.conn(dict(w, since=7))
    check("only its own behind since: it waits",
          c.quiet() and b.told("waiting") is not None)
    c2 = b.conn(w)
    c.end()
    check("...and without since, after what it acknowledged, too", c2.quiet())
    r = b.ask(dict(w, since=9, timeout_ms=1))
    b.sync()
    check("since last acknowledges its own: read says so", code(r) ==
          "timeout" and [m["read"]["n"] for m in b.has("read")] == [7, 9],
          b.has("read"))
    r = b.ask(dict(w, since=3, **x))
    check("the other reader gets them all", ns(r) == [4, 5, 6, 7, 8, 9], r)
    # waits while more of its own pass than are kept
    c, z = b.conn(dict(w, since=9)), b.conn(dict(w, since=9, **x))
    c.quiet(0.1)
    for i in range(12):
        b.say({"events": [ev(10 + i * 100 + n, by=me) for n in range(100)]})
    b.sync()
    q = c.quiet()
    b.say({"event": ev(5000)})
    r = c.end()
    check("1200 of its own pass while it waits: no gap, the next one comes",
          q and ns(r) == [5000], r)
    z.end()
    r = b.ask(dict(w, since=9, **x))
    check("...a gap for a since before the kept ones", code(r) == "gap", r)
    # one answer: 100 of others and 1 MiB, its own not counted
    b.say({"events": [ev(5001 + n, **({"by": me} if n % 2 else {}))
                      for n in range(100)]},
          {"events": [ev(5101 + n, **({"by": me} if n % 2 else {}))
                      for n in range(100)]},
          {"event": ev(5201, by=me)})
    r = b.ask(dict(w, since=5000))
    check("100 of others are one answer, its own behind them passed",
          ns(r) == list(range(5001, 5201, 2)) and
          r["result"]["last"] == 5201 and not r["result"]["more"], r)
    b.say({"event": ev(5202)})
    r = b.ask(dict(w, since=5000))
    check("...with one more: more, and last is before it", len(ns(r)) == 100
          and r["result"]["last"] == 5201 and r["result"]["more"], r)
    b.say({"events": [ev(6001, data="x" * 700000),
                      ev(6002, data="x" * 700000, by=me), ev(6003)]},
          {"event": ev(6004, data="x" * 700000)})
    r = b.ask(dict(w, since=5202))
    check("its own takes nothing of the 1 MiB", ns(r) == [6001, 6003] and
          r["result"]["last"] == 6003 and r["result"]["more"], (
              ns(r), r.get("result", {}).get("last")))
    bad = ["", "/x", "a/", "a/b/c", "a/ b", "-x", "a\nb", "a/" + "b" * 65, 1,
           {"k": 1}, "a" * 400, ["a"]]
    for v in bad:
        b.say({"event": ev(7000, by=v)})
    r = b.sync()["result"]["last_event"]
    check("by that is no reader's name: a bad line", r == 6004 and
          b.errs().count("by is a reader") == len(bad), (r, b.errs()))
    good = [None, "-", "-/a", "api", "my api/x@y.z", "remote:-", "remote:phone"]
    for i, v in enumerate(good):
        b.say({"event": ev(7001 + i, by=v)})
    r = b.sync()["result"]["last_event"]
    check("...each form of one is taken, null is nobody", r == 7007, (r, b.errs()))
    c = b.conn(dict(w, since=7006, remote=True, **{"as": "phone"}))
    z = b.conn(dict(w, since=7006, remote=True, **{"as": "pad"}))
    check("...over a host as well", ns(z.end()) == [7007] and c.quiet())
    b.stop()
    c.end()
    b = Block(events=[ev(1, by=me), ev(2), ev(3, by=me)], acks={me: 0})
    r, q = b.ask(w), b.ask(dict(w, **x))
    check("events of the hello have it too", ns(r) == [2] and
          r["result"]["last"] == 3 and ns(q) == [1, 2, 3], (r, q))
    b.stop()

def links():
    print("-- the links of a wait over a host")
    b = Block(methods=M, events=[ev(1)])
    w = {"op": "wait", "remote": True, "since": 1, "instance": "life1"}

    def lk(c, n, **kw):
        return dict(w, link="%s.%d" % (c * 32, n), **kw)

    old, other = b.conn(lk("a", 1)), b.conn(lk("c", 1, **{"as": "x"}))
    old.quiet(0.1), other.quiet(0.1)
    new = b.conn(w)
    check("a wait without a link ends a chain's link",
          code(old.end()) == "superseded" and new.quiet())
    r = b.ask(lk("a", 2))
    check("...that chain's next link: superseded, and ends nobody",
          code(r) == "superseded" and new.quiet() and other.quiet(0.02), r)
    two = b.conn(lk("b", 1))
    check("link 1 of a new chain takes over",
          code(new.end()) == "superseded" and two.quiet())
    r = b.ask(lk("a", 3))
    check("...a later link of the older one does not",
          code(r) == "superseded" and two.quiet(), r)
    two.close()
    b.sync()
    r = [code(b.ask(lk("b", n, timeout_ms=30))) for n in (2, 3, 4)]
    check("a chain goes on over its links", r == ["timeout"] * 3, r)
    r = b.ask(lk("a", 4))
    check("...the old one is superseded also while nobody waits",
          code(r) == "superseded", r)
    b.say({"event": ev(2)})
    b.sync()
    r = b.ask(lk("a", 5, since=2))
    check("...and acknowledges nothing", code(r) == "superseded" and
          not (b.sync() and [m for m in b.has("read")
                             if m["read"]["n"] == 2]), (r, b.has("read")))
    r = b.ask(lk("b", 5))
    check("...the newest one gets the event", ns(r) == [2], r)
    two = b.conn(lk("b", 6, since=2))
    two.quiet(0.1)
    r = [b.ask(dict(w, link=v)) for v in (
        "a" * 32, "a" * 32 + ".", "a" * 32 + ".0", "a" * 31 + ".1",
        "a" * 33 + ".1", "A" * 32 + ".1", "g" * 32 + ".1", "a" * 32 + ".1x",
        "a" * 32 + ".-1", "a" * 32 + "." + "1" * 19, "a" * 32 + "-1",
        "a" * 32 + ".1" + " " * 99, "", 5, None)]
    check("a malformed link: bad_request, and ends nobody",
          [code(x) for x in r] == ["bad_request"] * len(r) and two.quiet(), r)
    b.say({"closed_for_reads": {"code": "busy", "message": "you"}})
    b.sync()
    go = b.conn(lk("b", 7, since=2))
    check("closed for reads: a chain waits on, a new one gets the error",
          go.quiet() and code(b.ask(lk("d", 1, since=2))) == "busy" and
          go.quiet(0.05))
    b.say({"event": ev(3)}, {"closed_for_reads": None})
    check("...and open again it gets the event", ns(go.end()) == [3])
    other.close(), two.close()
    b.stop()
    b = Block(events=[ev(1)], acks={"remote:-": 1})
    c = b.conn(lk("a", 7))
    check("a new helper, where nobody waited yet, takes a later link as the "
          "first", c.quiet())
    r = b.ask(lk("b", 2))
    check("...then another chain's later link is superseded",
          code(r) == "superseded" and c.quiet(), r)
    c.close()
    for i in range(1025):   # past the 1024 readers that are kept
        b.ask(lk("a", 1, since=0, **{"as": "r%d" % i}))
    r = b.ask(lk("b", 2, since=0, **{"as": "late"}))
    check("a reader in a forgotten one's place has no chain of it",
          ns(r) == [1], r)
    b.stop()


def agents():
    """Callers in a session, in another of the same name, in none."""
    print("-- who calls, who sees it")
    prog = os.path.join(T, "agent.py")
    with open(prog, "w") as f:
        f.write(AGENT)
    os.mkdir(os.path.join(T, "bin"))
    codex = os.path.join(T, "bin", "codex")
    with open(codex + ".c", "w") as f:
        f.write(CODEX)
    subprocess.run(["cc", "-o", codex, codex + ".c"], check=True)

    def spawn(name, sock, *pre):
        p = os.path.join(T, sock)
        subprocess.run([DCH, "--spawn", name, "--"] + list(pre) +
                       [sys.executable, prog, p], check=True,
                       stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL)
        check("  (%s is up)" % sock, until(lambda: os.path.exists(p)))
        return p

    none = os.path.join(T, "none")
    subprocess.run([sys.executable, prog, none, "detach"], check=True,
                   stdin=subprocess.DEVNULL)
    until(lambda: os.path.exists(none))
    s1, s2 = spawn("one", "s1"), spawn("two", "s2")
    dx = spawn("dx", "dx", codex, "app-server")

    b = Block(methods=M)

    def who(via, **kw):
        c = b.conn(call("r", **kw), via=via)
        m = b.serve(result=1)
        c.end()
        return m["caller"]

    a, z, n, x = who(s1, claimed="one"), who(s2, claimed="one"), \
        who(none, claimed="one"), who(dx)
    check("the session by the parents, its master by pid and start",
          a["session"] == "one" and a["claimed"] == "" and
          abs(a["master"]["start_us"] - start_us(a["master"]["pid"])) <=
          (0 if MAC else 1e6) and "--master-of" in subprocess.run(
              ["ps", "-o", "command=", "-p", str(a["master"]["pid"])],
              capture_output=True, text=True).stdout, a)
    check("a claim of another session goes along as one",
          z["session"] == "two" and z["claimed"] == "one", z)
    check("no master above: no session, whatever it claims",
          n["session"] == "" and n["master"] is None and n["reader"] == "-"
          and n["claimed"] == "one", n)
    check("a Codex app-server between: no session, shared",
          x["session"] == "" and x["master"] is None and
          x.get("shared") is True and x["reader"] == "-", x)
    r = who(s1, remote=True, **{"as": "phone"})
    check("over a host: remote, no session, reader remote:<as>",
          r["remote"] is True and r["session"] == "" and r["master"] is None
          and r["reader"] == "remote:phone", r)
    check("...and remote:- without", who(s1, remote=True)["reader"] ==
          "remote:-")
    check("a name given stands after the session's",
          who(s1, **{"as": "two"})["reader"] == "one/two")

    def kept(via, rid, **kw):
        """Asks; the provider answers when it is asked at all."""
        c = b.conn(call("w", rid, **kw), via=via)
        sent = until(lambda: b.has("call") or not c.quiet(0.05))
        if b.has("call"):
            b.serve(result=rid + str(time.time()))
        assert sent
        return c.end().get("result")

    both = {"remote": True}
    got = [kept(s1, "q"), kept(s2, "q"), kept(none, "q"),
           kept(none, "q", **{"as": "b"}), kept(s1, "q", **both),
           kept(s2, "q", **dict(both, **{"as": "b"}))]
    check("one request id from two sessions, two in none and two remote "
          "ones: six calls", len(set(got)) == 6 and None not in got, got)
    check("...each gets its own again", got ==
          [kept(s1, "q"), kept(s2, "q"), kept(none, "q"),
           kept(none, "q", **{"as": "b"}), kept(s2, "q", **both),
           kept(s1, "q", **dict(both, **{"as": "b"}))])
    check("...a session by any --as, it is its master's",
          kept(s1, "q", **{"as": "z"}) == got[0])
    # the same --as from two sessions: nobody's wait ends
    w1, w2 = b.conn({"op": "wait", "as": "main"}, s1), \
        b.conn({"op": "wait", "as": "main"}, s2)
    check("the same --as in two sessions: both wait",
          w1.quiet() and w2.quiet())
    b.say({"event": ev(1)})
    check("...and both get it", ns(w1.end()) == [1] and ns(w2.end()) == [1])
    b.stop()

    me = {"name": "x", "pid": a["master"]["pid"],
          "start_us": a["master"]["start_us"]}
    b = Block(methods=M, visible="session", sessions=[me], rev=1,
              events=[ev(1)])
    b.path and check("visible: session, its session sees it",
                     "result" in b.ask({"op": "describe"}, s1))
    c = b.conn(call("w", "known"), s1)
    b.serve(result="secret")
    c.end()
    bad = [dict(q, **kw) for kw in ({}, both) for q in (
        {"op": "describe"}, {"op": "wait"}, {"op": "close"}, call("w"),
        call("o"), call("w", "known"), call("w", if_rev=9), call("nope"),
        dict(call("w"), instance="old"), {"op": "bogus"},
        {"op": "describe", "v": 9}, {"op": "wait", "as": "a/b"})]
    want = {"error": {"code": "not_found", "message": "no such block"}}
    for what, via in (("another session", s2), ("no session", none),
                      ("a shared Codex", dx)):
        r = [b.ask(q, via) for q in bad]
        check("...%s: not_found to everything, in the same words" % what,
              all(y == want for y in r), [y for y in r if y != want])
    r = [b.ask(None, s2, raw=x) for x in (b"{\n", b"x" * 300000 + b"\n")]
    check("...also to a line that is none", r == [want] * 2, r)
    check("...and nothing came to the provider", not b.has("call") and
          not b.has("close") and not b.has("read"), b.lines)
    w1 = b.conn({"op": "wait", "since": 1, "instance": "life1"}, s1)
    w1.quiet(0.1)
    on = b.told("waiting")
    c1 = b.conn(call("w", "on"), s1)
    m = b.get("call")
    b.say({"sessions": []})
    r1, r2 = w1.soon(), c1.soon()
    check("a session goes out of the set: its wait is gone, its call unknown",
          code(r1) == "gone" and code(r2) == "unknown" and
          b.get("late") == {"late": m["call"]}, (r1, r2))
    off = b.told("waiting")
    check("...and the provider hears that it waits no more", (on, off) == tuple(
        {"waiting": {"reader": "one", "on": x}} for x in (True, False)),
        (on, off))
    b.say({"reply": m["call"], "result": "late"})
    r = b.ask(call("w", "known"), s1)
    check("...and its kept reply is not_found", r == want, r)
    b.say({"sessions": [dict(me, start_us=me["start_us"] + 2000000)]})
    b.say({"event": ev(2)})
    time.sleep(0.05)
    r = b.ask({"op": "describe"}, s1)
    check("the same pid with another start is another session", r == want, r)
    b.say({"sessions": [me]})
    time.sleep(0.05)
    check("back in the set, its kept reply is there",
          b.ask(call("w", "known"), s1).get("result") == "secret")
    subprocess.run([DCH, "-k", "--", "one"], stdout=subprocess.DEVNULL,
                   stdin=subprocess.DEVNULL)
    check("  (the first session ended)",
          until(lambda: not isolate.alive(me["pid"])))
    s3 = spawn("one", "s3")
    r = b.ask({"op": "describe"}, s3)
    check("a new session with the old name does not see it", r == want, r)
    b.stop()
    b = Block(methods=M, visible="session", sessions=[], remote=True)
    r = b.ask({"op": "describe", "remote": True}, s2)
    check("remote: true with session: callers over a host do",
          "result" in r, r)
    b.stop()
    b = Block(methods=M, remote=False)
    r = [b.ask({"op": "describe", "remote": x}, s2) for x in (True, False)]
    check("remote: false with all: they do not, the others do",
          r[0] == want and "result" in r[1], r)

    # the peer that connected has ended, another process holds the socket
    rd, wr = os.pipe()
    code_ = ("import os, socket, sys\n"
             "s = socket.socket(socket.AF_UNIX); s.connect(sys.argv[1])\n"
             "if os.fork(): os._exit(0)\n"
             "os.read(int(sys.argv[2]), 1)\n"
             "s.sendall(b'{\"v\":1,\"op\":\"call\",\"method\":\"r\"}\\n')\n"
             "s.recv(100)\n")
    os.kill(b.p.pid, signal.SIGSTOP)
    subprocess.run([sys.executable, "-c", code_, b.path, str(rd)],
                   pass_fds=[rd], check=True, stdout=subprocess.DEVNULL)
    os.kill(b.p.pid, signal.SIGCONT)
    b.sync()
    os.write(wr, b"x")
    m = b.serve(result=1)["caller"]
    check("the process that connected ended before the accept: no session",
          m["session"] == "" and m["master"] is None and
          m["start_us"] == 0, m)
    b.stop()
    return z["master"]


def closes():
    print("-- close")
    b = Block(methods=M, ten=600)
    c = b.conn({"op": "close"})
    m = b.get("close")
    c2 = b.conn({"op": "close"})
    c2.quiet(0.1)
    b.say({"reply": m["close"], "error": {"code": "refused",
                                          "message": "unsent words"}})
    r = [c.end(), c2.end()]
    check("the provider refuses it: both who asked hear why, the block stays",
          [code(x) for x in r] == ["refused"] * 2 and not b.has("close") and
          b.lives() and m["caller"]["pid"] == os.getpid(), r)
    c = b.conn({"op": "close"})
    m = b.get("close")
    r = c.end()
    check("no answer in 10 s: unknown, and the block stays",
          code(r) == "unknown" and r["error"]["request_id"] and
          b.told("late") == {"late": m["close"]} and b.lives(), r)
    b.say({"reply": m["close"], "result": True})
    check("...also after a yes that comes too late", b.lives())
    c = b.conn({"op": "close"})
    m = b.get("close")
    c.close()
    check("who asked leaves: gone", b.get("gone") == {"gone": m["close"]})
    time.sleep(0.7)
    check("...and a yes after the 10 s ends nothing",
          b.lives())
    wa, ca = b.conn({"op": "wait"}), b.conn(call("w", "cc"))
    b.get("call")
    c = b.conn({"op": "close"})
    b.say({"reply": b.get("close")["close"], "result": True})
    check("a yes: who asked waits for the end", c.quiet(0.1))
    r = b.ask(call("w"))
    check("...a new call is gone, not sent", code(r) == "gone" and
          not b.has("call"), r)
    t = time.time()
    rc = b.ended()
    r = [x.soon() for x in (c, wa, ca)]
    check("...the provider does not end: the helper does after 10 s",
          rc == 0 and time.time() - t > 0.2 and
          not os.path.lexists(b.path), rc)
    check("...closed: true, a wait is gone, a call unknown",
          r[0] == {"result": {"closed": True}} and code(r[1]) == "gone" and
          code(r[2]) == "unknown", r)
    b = Block()
    c = b.conn({"op": "close"})
    b.say({"reply": b.get("close")["close"], "result": True})
    b.stop()
    check("the provider ends by itself: closed: true",
          c.end() == {"result": {"closed": True}})


def wakes(two):
    print("-- the pointer")
    log = os.path.join(T, "nudges")
    wrap = os.path.join(T, "wrap")
    with open(wrap, "w") as f:
        f.write('#!/bin/sh\necho "$*" >> "%s"\n[ ! -e "%s/noclaude" ]\n' %
                (log, T))
    os.chmod(wrap, 0o755)

    def said():
        try:
            return open(log).read().split("\n")[:-1]
        except OSError:
            return []

    b = Block(beside="two", ten=300, argv0=wrap)
    b.say({"event": ev(1)})
    time.sleep(0.6)
    check("an event without wake tells nobody", not said(), said())
    t0 = t = time.time()
    b.say({"event": ev(2, wake=True)}, {"event": ev(3, wake=True)})
    until(said)
    check("one not delivered in 10 s: told once, with the count",
          said() == ["--block nudge two %s 3" % b.id] and
          time.time() - t > 0.2, said())
    b.ask({"op": "wait"})
    b.say({"event": ev(4, wake=True)})
    until(lambda: len(said()) > 1)
    took = time.time() - t0     # the first one left 0.3 s after t0 or later
    check("...after a wait again, but not within a minute of the last",
          said()[1:] == ["--block nudge two %s 1" % b.id] and took > 2.0,
          (said(), took))
    b.say({"event": ev(5, wake=True)})
    time.sleep(2.3)
    check("...and no more until a wait came", len(said()) == 2, said())
    b.stop()
    os.unlink(log)
    b = Block(beside="two", ten=300, argv0=wrap)
    c = b.conn({"op": "wait"})
    c.quiet(0.1)
    b.say({"event": ev(1, wake=True)})
    c.end()
    time.sleep(0.6)
    check("a delivered one tells nobody", not said(), said())
    b.stop()
    b = Block(beside="two", ten=300, argv0=wrap, visible="session",
              sessions=[{"pid": os.getpid(), "start_us": start_us(
                  os.getpid())}])
    b.say({"event": ev(1, wake=True)})
    time.sleep(0.6)
    check("visible: session, beside not in the set: nobody", not said(),
          said())
    b.say({"sessions": [dict(pid=two["pid"], start_us=two["start_us"])]})
    until(said)
    check("...in the set: told", len(said()) == 1, said())
    b.stop()
    os.unlink(log)
    b = Block(beside="two", ten=300, argv0=wrap)
    b.say({"events": [ev(1, wake=True, by="two"),
                      ev(2, by="two")]})
    time.sleep(0.6)
    check("made by the session beside: it is not told", not said(), said())
    b.say({"events": [ev(3), ev(4, wake=True, by="twofold"), ev(5)]})
    until(said)
    time.sleep(0.4)
    check("one line with one wake in it: told once, its own not counted",
          said() == ["--block nudge two %s 3" % b.id], said())
    b.stop()
    os.unlink(log)
    b = Block(beside="two", ten=300, argv0=wrap)
    b.say({"event": ev(1, wake=True, by="two/x")})
    until(said)
    check("made by another agent in that session: it is told",
          said() == ["--block nudge two %s 1" % b.id], said())
    b.stop()
    os.unlink(log)
    b = Block(beside="two", ten=300, argv0=wrap, acks={"two": 1},
              events=[ev(1, wake=True)])
    time.sleep(0.6)
    check("read before the helper started: told to nobody", not said(),
          said())
    b.stop()
    b = Block(beside="two", ten=300, argv0=wrap)
    w = {"op": "wait", "remote": True, "instance": "life1"}
    c = b.conn(dict(w, since=0))
    c.quiet(0.1)
    b.say({"event": ev(1, wake=True, by="remote:-")})
    n = 1
    while not said() and n < 60:
        n += 1
        b.say({"event": ev(n)})
        c.end()
        c = b.conn(dict(w, since=n))
        time.sleep(0.15)
    check("passed over by who made it, others delivered meanwhile: told in "
          "its own time", said()[:1] == ["--block nudge two %s 1" % b.id],
          said())
    c.close()
    b.stop()
    os.unlink(log)
    b = Block(beside="two", ten=100, argv0=wrap)
    b.say({"event": ev(1, wake=True)})
    until(said)
    b.say({"closed_for_reads": {"code": "busy", "message": "you"}})
    b.sync()
    r = b.ask({"op": "wait"})
    b.say({"event": ev(2, wake=True)})
    time.sleep(0.9)
    check("closed: the wait it asked for is refused, and nobody is told",
          code(r) == "busy" and len(said()) == 1, (r, said()))
    b.say({"closed_for_reads": None})
    until(lambda: len(said()) > 1)
    check("...open again: told again", said()[1:] ==
          ["--block nudge two %s 2" % b.id], said())
    b.stop()
    os.unlink(log)
    open(T + "/noclaude", "w").close()
    b = Block(beside="two", ten=100, argv0=wrap)
    b.say({"event": ev(1, wake=True)})
    until(said)
    time.sleep(1.5)
    check("no Claude there: not tried again by itself", len(said()) == 1,
          said())
    os.unlink(T + "/noclaude")
    b.say({"event": ev(2, wake=True)})
    until(lambda: len(said()) > 1)
    b.say({"event": ev(3, wake=True)})
    time.sleep(1.2)
    check("...the next event tries again, and that one was heard",
          said()[1:] == ["--block nudge two %s 2" % b.id], said())
    b.stop()
    os.unlink(log)
    b = Block(beside="two", ten=100, argv0=wrap)
    b.say({"event": ev(1, wake=True)})
    n = b.sync()["result"]["last_event"]
    c = b.conn({"op": "wait", "since": n, "instance": "life1"})
    time.sleep(0.5)
    check("read by a describe, then a wait from there: told nothing",
          not said() and c.quiet(), said())
    c.close()
    b.stop()


def escapes():
    print("-- an event that only its escapes make too big")
    b = Block()
    for n, d in ((1, "\x7f" * 800000), (1, "a")):
        b.write(json.dumps({"event": ev(n, data=d)},
                           ensure_ascii=False).encode() + b"\n")
    r = b.ask({"op": "wait"})
    check("it is refused as a line, and holds up no reader",
          [e["data"] for e in r["result"]["events"]] == ["a"] and
          "an event over 4 MiB" in b.errs(), (str(r)[:200], b.errs()[:200]))
    b.stop()
    b = Block(raw=json.dumps({"v": 1, "hello": {
        "type": "review", "instance": "life1", "events": [
            ev(4), ev(5, data="\x7f" * 800000), ev(6, by=""),
            ev(7, by=None)]}},
        ensure_ascii=False).encode() + b"\n")
    r = b.ask({"op": "wait", "since": 4, "instance": "life1"})
    check("saved in the hello: left out, the others are there",
          [e["n"] for e in r["result"]["events"]] == [7] and
          b.errs().count("left out") == 2, (str(r)[:200], b.errs()[:200]))
    b.stop()


def ends():
    print("-- ends, and who does not read")
    for s in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP):
        b = Block(methods=M)
        c, w = b.conn(call("w")), b.conn({"op": "wait"})
        h = b.conn(raw=b"{")
        b.get("call")
        w.quiet(0.05)
        b.p.send_signal(s)
        rc = b.p.wait(10)
        r = [code(x.end()) for x in (c, w, h)]
        check("%s: no socket, everybody hears it" % s.name, rc == 0 and
              not os.path.lexists(b.path) and r == ["unknown", "gone",
                                                    "gone"], (rc, r))
    so = os.path.join(T, "early.so")
    with open(so + ".c", "w") as f:
        f.write(SIGNAL)
    subprocess.run(["cc", "-shared", "-fPIC", "-o", so, so + ".c"], check=True)
    b = Block(env={"DYLD_INSERT_LIBRARIES" if MAC else "LD_PRELOAD": so})
    c = b.conn()    # says nothing: no other fd ends that poll()
    rc = b.ended()
    check("SIGTERM between its look at the flag and its poll() ends it",
          rc == 0, rc)
    c.close()
    b.stop()
    prov = subprocess.Popen(
        [sys.executable, "-c", "import subprocess, sys, time\n"
         "p = subprocess.Popen([sys.argv[1], '--block', 'provide', 'kp'],"
         " stdin=subprocess.PIPE, bufsize=0)\n"
         "p.stdin.write(b'{\"v\":1,\"hello\":{\"type\":\"a\"}}\\n')\n"
         "time.sleep(600)", DCH], stdout=subprocess.PIPE)
    prov.stdout.readline()
    p = os.path.join(DIR, "kp")
    w = Conn(p, {"op": "wait"})
    w.quiet(0.1)
    prov.kill()
    prov.wait()
    check("kill -9 of the provider: the wait is gone, and the socket",
          code(w.end()) == "gone" and until(lambda: not os.path.lexists(p)))

    b = Block(methods=M)
    k = subprocess.Popen([sys.executable, "-c",
                          "import socket, sys, time\n"
                          "s = socket.socket(socket.AF_UNIX)\n"
                          "s.connect(sys.argv[1])\n"
                          "s.sendall(b'{\"v\":1,\"op\":\"call\",\"method\":"
                          "\"w\"}\\n'); time.sleep(600)", b.path])
    m = b.get("call")
    k.kill()
    k.wait()
    check("kill -9 of a caller: gone", b.get("gone") == {"gone": m["call"]})
    os.unlink(b.path)
    open(b.path, "w").close()
    b.stop()
    check("what stands in the socket's place now is not removed",
          os.path.exists(b.path))
    os.unlink(b.path)

    b = Block(methods=M, state={"big": "x" * 4000000})
    slow = [b.conn({"op": "describe"}) for _ in range(4)]
    t = time.time()
    c = b.conn(call("r"))
    b.serve(result=3)
    check("four slow readers of 4 MB hold nobody up",
          c.end().get("result") == 3 and time.time() - t < 3)
    check("...and get all of it", all(
        len(x.end()["result"]["state"]["big"]) == 4000000 for x in slow))
    b.sync()
    u = spent(b.p.pid)
    time.sleep(2)
    check("nothing under way: 2 s without one wakeup", spent(b.p.pid) == u,
          (u, spent(b.p.pid)))
    w = b.conn({"op": "wait"})
    w.quiet(0.2)
    u = spent(b.p.pid)
    time.sleep(1)
    check("...nor with a wait without a time", spent(b.p.pid) == u,
          (u, spent(b.p.pid)))
    w.close()
    b.sync()
    u = spent(b.p.pid)
    time.sleep(1)
    check("...nor after who waited has left", spent(b.p.pid) == u,
          (u, spent(b.p.pid)))
    b.stop()

    b = Block(methods=M)
    b.hold.clear()
    b.say({"shown": True})
    time.sleep(0.1)     # its reader is in one read(), which takes one line
    cs, r = [], None
    for i in range(60):
        c = b.conn(call("w", "n%d" % i, params={"a": "x" * 260000},
                        timeout_ms=100 if i < 31 else 30000))
        cs.append(c)
        if not c.sent:
            r = "its helper takes no lines"
            break
        if i < 31:
            continue
        if not c.quiet(0.15):
            r = c.end()
            break
    check("a provider that does not read: busy at 8 MiB", code(r) == "busy"
          and "read" in r["error"]["message"] and "result" in b.sync(), r)
    cs = cs[31:-1]
    b.p.stdin.close()
    b.p.wait(10)
    got = {code(x.end()) for x in cs}
    check("...it ends: what it never got is not_delivered",
          got == {"not_delivered"}, got)
    b.hold.set()

    b = Block(methods=M)
    b.write(b"junk\n" * 19 + b'{"shown":true}\n' + b"junk\n" * 19)
    check("19 bad lines, a good one, 19 more: it lives",
          "result" in b.sync() and b.errs().count("\n") == 38, b.errs()[-300:])
    b.write(b"junk\n")
    check("20 in a row end it", b.ended() == 1 and
          not os.path.lexists(b.path))
    b = Block(methods=M)
    b.say({"a": 1}, {"title": "a", "shown": True}, {"title": "x" * 200},
          {"shown": 1}, {"event": {"n": 1}}, {"state": [1]},
          {"closed_for_reads": {"code": "busy"}}, {"sessions": [1]},
          {"methods": [{"name": "X"}]}, {"reply": "1"})
    b.write(b" " * (5 << 20))   # its end alone would be a good line
    b.write(b'{"title":"tail"}\n{"shown":false}\n')
    r = b.sync()
    check("each bad line is skipped with one line on stderr, also one over "
          "4 MiB", b.errs().count("skipped") == 11 and
          r["result"]["shown"] is False and r["result"]["title"] == "", (
              b.errs(), r))
    b.stop()


def main():
    os.chdir(T)
    try:
        for f in (offers, describes, calls, waits, together, who_waits, made_by, links,
                  escapes, ends):
            if f.__name__ in (ONLY or f.__name__):
                f()
        if "agents" in (ONLY or "agents"):
            two = agents()
            closes()
            wakes(two)
        check("no socket and no .new is left", not [
            f for f in os.listdir(DIR) if f != ".ids"], os.listdir(DIR))
    except Exception:
        check("the test itself ran", False, traceback.format_exc()[-390:])
    finally:
        for p in subprocess.run(["ps", "-axo", "pid=,command="], text=True,
                                capture_output=True).stdout.splitlines():
            if T in p and "agent.py" in p and "--master-of" not in p:
                try:
                    os.kill(int(p.split()[0]), signal.SIGKILL)
                except OSError:
                    pass
    print("FAILED: %d" % len(failed) if failed else "all ok")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
