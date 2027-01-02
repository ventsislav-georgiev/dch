#!/usr/bin/env python3
"""`dch --block nudge <session> <id> <n>` (#1001): the one line a block says to
the Claude it stands beside when something waits and nobody took it.

Fake Claudes with a peer record, an inbox key and a fake inbox that keeps every
byte; "screen" makes the fake log each key it gets. Covered: the frame, whole;
nothing typed, printed or stored; usage; no session, a dead one's socket, a
shell, Codex; a Claude with no key or a dead inbox; an inbox that hangs up; a
Claude killed in its session, its record and inbox still there, and the next
one in its place; odd names; a master that is silent or drips bytes; nothing
of it over dch serve.

Run:  python3 tests/block_nudge_test.py        (uses ./dch; run.sh isolates)
"""
import isolate  # noqa: F401  first (#930)
import hashlib, json, os, re, shutil, signal, socket, subprocess, sys
import tempfile, threading, time, uuid
import serve_lib as lib
from serve_lib import DCH, HERE

USAGE = "dch: usage: dch --block nudge <session> <id> <n>\n"
# loaded into dch: each write comes 0.3 s late
SLOW = r'''#define _GNU_SOURCE
#include <dlfcn.h>
#include <unistd.h>
#ifdef __APPLE__
static ssize_t slow(int fd, const void *b, size_t n) {
  usleep(300000);
  return write(fd, b, n);
}
__attribute__((used, section("__DATA,__interpose"))) static struct {
  const void *a, *b;
} ip = { (const void *)slow, (const void *)write };
#else
ssize_t write(int fd, const void *b, size_t n) {
  ssize_t (*real)(int, const void *, size_t) =
      (ssize_t (*)(int, const void *, size_t))dlsym(RTLD_NEXT, "write");
  usleep(300000);
  return real(fd, b, n);
}
#endif
'''


class Inbox:
    """one Claude's: each connection's bytes, whole at its end"""

    def __init__(self, path, slam=False):
        self.path, self.slam, self.got = path, slam, []
        self.token = "tok-" + uuid.uuid4().hex
        self.rec = self.key = None
        self.off = False
        self.srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.srv.bind(path)
        os.chmod(path, 0o600)
        self.srv.listen(16)
        self.srv.settimeout(0.1)
        self.th = threading.Thread(target=self.loop, daemon=True)
        self.th.start()

    def loop(self):
        while not self.off:
            try:
                c, _ = self.srv.accept()
            except socket.timeout:
                continue
            data = b""
            with c:
                c.settimeout(5)
                try:
                    while not self.slam:
                        k = c.recv(65536)
                        if not k:
                            break
                        data += k
                except OSError:
                    pass
            if not self.slam:
                self.got.append(data)

    def close(self):
        """nobody listens; the socket file stays"""
        self.off = True
        self.th.join()
        self.srv.close()


def main():
    L = lib.setup()
    tmp, env, benv, check, ts, serve, ctl1 = (L[k] for k in (
        "tmp", "env", "benv", "check", "ts", "serve", "ctl1"))
    fc, fb = tmp + "/fc", tmp + "/fake"  # fb: where setup()'s env looks
    recs = env["HOME"] + "/.claude/sessions"
    env.update(FAKE_CLAUDE_DIR=fc, CODEX_HOME=env["HOME"] + "/.codex")
    ran = tmp + "/command-ran"
    with open(env["DCH_CONFIG"], "w") as f:
        f.write("tell_command = /usr/bin/touch %s\n"
                "answer_command = /usr/bin/touch %s\n" % (ran, ran))
    sd = tempfile.mkdtemp(prefix="dch1001-", dir="/tmp")  # sun_path: 104
    socks = "%s/dch-%d" % (tmp, os.getuid())
    boxes = []

    def run(*a):
        return subprocess.run([DCH, *a], env=env, capture_output=True,
                              text=True, timeout=60)

    _, events, _, wait, _ = lib.manage_claude(run, env["HOME"], fc, fb)

    def box(**kw):
        boxes.append(Inbox("%s/%d.sock" % (sd, len(boxes)), **kw))
        return boxes[-1]

    def knobs(n, b):
        p = os.path.join(fc, n + ".ctl")
        with open(p + ".new", "w") as f:
            json.dump({"screen": ["a screen"], "sticky": True, "peer": {
                "peerProtocol": 1, "name": "x", "nameSource": "auto",
                "pidDomain": sys.platform,
                "messagingSocketPath": b.path}}, f)
        os.rename(p + ".new", p)

    def record(b):
        for nm in os.listdir(recs):
            if not nm.endswith(".json"):
                continue
            try:
                with open(os.path.join(recs, nm)) as f:
                    j = json.load(f)
            except (OSError, ValueError):
                continue
            if j.get("messagingSocketPath") == b.path:
                return j
        return None

    def key(b):
        """b's Claude is up: its inbox's key, as Claude writes it"""
        b.rec = wait(lambda: record(b))
        b.key = os.path.join(recs, "%d.%s.key" % (
            b.rec["pid"], hashlib.sha256(b.path.encode()).hexdigest()))
        with open(os.open(b.key, os.O_WRONLY | os.O_CREAT, 0o600), "w") as f:
            json.dump({"peerToken": b.token, "procStart": b.rec["procStart"],
                       "pidDomain": sys.platform}, f)

    def claude(n, *cmd, **kw):
        b = box(**kw)
        knobs(n, b)
        run("--spawn", n, "--size", "100x30", *(cmd or ("claude",)))
        key(b)
        return b

    def nudge(*a, **kw):
        t0 = time.time()
        try:
            r = subprocess.run([DCH, "--block", "nudge", *a],
                               env=dict(env, **kw), capture_output=True,
                               text=True, timeout=15)
        except subprocess.TimeoutExpired:
            return None, "", "still running", time.time() - t0
        return r.returncode, r.stdout, r.stderr, time.time() - t0

    def count():
        return sum(len(b.got) for b in boxes)

    def sent(b, i, text, got, what):
        """exit 0 and silence, and b, alone of all, has the one message"""
        wait(lambda: b.got, 5)
        raw, n = b.got[0] if b.got else b"", count()
        for x in boxes:
            x.got.clear()
        ls = [json.loads(x) for x in raw.split(b"\n") if x]
        mid = ls[1].pop("msg_id", "") if len(ls) == 2 else ""
        check(what, got[:3] == (0, "", "") and n == 1 and
              raw.endswith(b"\n") and re.fullmatch("[0-9a-f-]{36}", mid) and
              ls == [{"type": "auth", "token": b.token}, {
                  "type": "user", "priority": "next",
                  "session_id": b.rec["sessionId"],
                  "message": {"role": "user", "content":
                              '<cross-session-message from-name="block %s">\n'
                              '%s\n</cross-session-message>' % (i, text)}}],
              (got, n, raw))

    def nothing(rc, got, what, err=None):
        check(what, got[0] == rc and got[1] == "" and got[3] < 5 and
              (got[2] == err if err else got[2].startswith("dch: nudge: ") and
               got[2].count("\n") == 1) and count() == 0, (got, count()))
        for x in boxes:
            x.got.clear()

    def line(i, n):
        return ("Block %s has %s for you. Read them with: dch --block wait %s"
                ". What the block is and how to answer in it: dch --block "
                "describe %s. How an agent uses blocks: dch --block skill."
                % (i, "1 new entry" if n == 1 else "%d new entries" % n, i, i))

    try:
        nc = claude("nc")
        wait(lambda: "a screen" in run("--read", "nc").stdout)
        scr = run("--read", "nc").stdout
        sent(nc, "review-1", line("review-1", 3), nudge("nc", "review-1", "3"),
             "three entries: one message, the fixed text, from \"block "
             "review-1\"; exit 0, nothing printed")
        sent(nc, "a", line("a", 1), nudge("nc", "a", "1"),
             "one: \"1 new entry\"")
        i = "9" + "_-" * 23 + "z"
        sent(nc, i, line(i, 1000000), nudge("nc", i, "1000000"),
             "the longest id, the largest count")
        sent(nc, "a", line("a", 2), nudge("nc", "a", "2", DCH_SESSION="nc"),
             "from a process of a session, as a block's helper may be")

        for a, what in (
                ((), "no words"), (("nc", "a"), "no count"),
                (("nc", "a", "1", "x"), "a word too many"),
                (("nc", "A", "1"), "an id with a capital"),
                (("nc", "-a", "1"), "an id that starts with -"),
                (("nc", "a<b", "1"), "an id with <"),
                (("nc", "a" * 49, "1"), "an id of 49"),
                (("nc", "", "1"), "no id"), (("nc", "a", ""), "no digits"),
                (("nc", "a", "0"), "0"), (("nc", "a", "-1"), "-1"),
                (("nc", "a", "1x"), "1x"), (("nc", "a", " 1"), "a blank, 1"),
                (("nc", "a", "007"), "007"),
                (("nc", "a", "1000001"), "1000001"),
                (("nc", "a", "18446744073709551617"), "2^64 + 1"),
                (("", "a", "1"), "no session name"),
                (("--all", "a", "1"), "a name that starts with -"),
                (("../nc", "a", "1"), "a name with /"),
                (("n\nc", "a", "1"), "a name with a line feed"),
                (("x" * 5000, "a", "1"), "a name over the cap")):
            nothing(2, nudge(*a), "usage, exit 2: " + what, USAGE)

        nothing(3, nudge("none", "a", "1"), "no such session: exit 3")
        nothing(3, nudge("h:nc", "a", "1"), "host:name: no host is asked, 3")
        s = socket.socket(socket.AF_UNIX)
        s.bind(socks + "/left.sock")
        s.close()
        nothing(3, nudge("left", "a", "1"), "a dead session's socket: 3")
        run("--spawn", "sh", "cat")
        nothing(3, nudge("sh", "a", "1"), "a shell: exit 3")
        r = subprocess.run(["cc", "-o", fb + "/codex",
                            os.path.join(HERE, "fake_codex.c")],
                           capture_output=True, text=True, timeout=60)
        env["FAKE_CODEX_LOG"] = log = tmp + "/codex.log"
        run("--spawn", "cx", "codex")
        check("a fake Codex runs", r.returncode == 0 and
              wait(lambda: os.path.exists(log)), r.stderr)
        nothing(3, nudge("cx", "a", "1"), "Codex: exit 3")
        env["FAKE_CODEX_TUI"] = os.path.join(HERE, "fake_claude.py")
        claude("cx2", "codex")
        nothing(3, nudge("cx2", "a", "1"),
                "a Claude that a Codex runs is not the session's: exit 3")

        odd = "h:\u00e9 \"$x' \\ <b>\U0001f468\u200d\U0001f4bb"
        o = claude(odd)
        sent(o, "a", line("a", 5), nudge(odd, "a", "5"),
             "a session name of other characters, a ':' too")

        # the Claude is killed: its record, key and live inbox stay behind
        two = claude("two", "/bin/sh", "-c",
                     "claude; while [ ! -e %s/go ]; do sleep 0.1; done; "
                     "claude" % tmp)
        sent(two, "a", line("a", 1), nudge("two", "a", "1"),
             "a Claude under a shell")
        os.kill(two.rec["pid"], signal.SIGKILL)  # the fake's own, by its pid
        wait(lambda: subprocess.run(["ps", "-p", str(two.rec["pid"])],
                                    capture_output=True).returncode)
        nothing(3, nudge("two", "a", "1"), "that Claude gone, the shell still "
                "there: exit 3, and its old inbox gets nothing")
        check("...its record was still there", record(two) is not None)
        new = box()
        knobs("two", new)
        open(tmp + "/go", "w").close()
        key(new)
        sent(new, "a", line("a", 2), nudge("two", "a", "2"),
             "another Claude in its place: that one, by its own session id")

        os.rename(nc.key, nc.key + ".off")
        nothing(3, nudge("nc", "a", "1"), "a Claude with no inbox key: 3")
        os.rename(nc.key + ".off", nc.key)
        o.close()
        nothing(1, nudge(odd, "a", "1"), "an inbox nobody listens on: exit 1")
        # it hangs up while the frame is on its way: each write 0.3 s late
        slam, so = claude("slam", slam=True), tmp + "/slow.so"
        mac = sys.platform == "darwin"
        r = subprocess.run(["cc", "-shared", "-fPIC", "-x", "c", "-o", so,
                            "-"] + ([] if mac else ["-ldl"]), input=SLOW,
                           capture_output=True, text=True, timeout=60)
        check("the slow write builds", r.returncode == 0, r.stderr)
        nothing(1, nudge("slam", "a", "1", **{
            "DYLD_INSERT_LIBRARIES" if mac else "LD_PRELOAD": so}),
            "an inbox that hangs up: exit 1, no signal's")
        slam.close()

        # masters that do not answer: silent, and a byte every 0.3 s of a
        # MSG_READ_DATA (8) of 0x808 bytes, which no idle limit ends
        for n, drip in (("mute", b""), ("drip", b"\x08")):
            s = socket.socket(socket.AF_UNIX)
            s.bind("%s/%s.sock" % (socks, n))
            s.listen(8)
            held = []

            def feed(c, drip):
                try:
                    while drip:
                        c.sendall(drip)
                        time.sleep(0.3)
                except OSError:
                    pass

            def master(s, drip, held):
                while True:
                    try:
                        c, _ = s.accept()
                    except OSError:
                        return
                    held.append(c)
                    threading.Thread(target=feed, args=(c, drip),
                                     daemon=True).start()
            threading.Thread(target=master, args=(s, drip, held),
                             daemon=True).start()
            nothing(1, nudge(n, "a", "1"), "a %s master: exit 1 within 5 s" % n,
                    drip and "dch: nudge: no answer in time\n")
            os.unlink("%s/%s.sock" % (socks, n))

        ts()
        _, port, _ = serve("--allow-create", e=dict(benv, **env))
        got = ctl1(port, ["--block", "nudge", "nc", "a", "1"])
        check("dch serve refuses it, and no message goes",
              got[0] == "refused" and count() == 0, got)

        check("no key reached the Claude, its screen is as it was",
              events("nc", "key") == [] and
              run("--read", "nc").stdout == scr, events("nc"))
        check("no command of the config ran, and no note of --tell's",
              not os.path.exists(ran) and
              not [x for x in os.listdir(socks) if ".told" in x],
              os.listdir(socks))
        run("--send", "nc", "q")
        check("...and a typed key would have shown",
              wait(lambda: events("nc", "key"), 5), events("nc"))
    finally:
        lib.cleanup(L)
        shutil.rmtree(sd, ignore_errors=True)
    lib.verdict(L)


if __name__ == "__main__":
    main()
