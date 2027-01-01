"""Bytes for a verb over ctl (#962): `dch --host H --spawn <n> --say-stdin
--json <cmd...> < text`, a 0x30 with "stdin":N and 0x38 frames.

Raw frames against a loopback dch serve: the refused requests; a text of one
byte, 64 KiB, 64 KiB + 1 and the most allowed; a cancel and a close before, in
and after the transfer; too many bytes; bytes for a verb that takes none; a
verb that ends early, reads nothing or not all; silence, and a byte now and
then; a second request on the same connection each time. Verbs that misbehave
are a stand-in dch on serve's PATH. Then the client: a fake Claude on the
host, the first line at once, a refused text, an older host, a refusal and a
lost link in the transfer, SIGTERM. Then --say --say-stdin (#997), here and on
another host: what it types, what it refuses, a cut, the text in no argv and
no environment while it runs, an older host; and --revive with --model and
--effort to one.

Run:  python3 tests/ctl_stdin_test.py        (uses ./dch)
"""
import isolate  # noqa: F401  first (#930)
import serve_lib as lib
from serve_lib import *
from remote_client_test import Fake

MAX = 262144
STAND_IN = """#!/bin/sh
case "$2" in
idle*) exec sleep 60;;
part*) head -c 1 >/dev/null; exit 0;;
early*) echo "dch: its own no" >&2; exit 3;;
esac
cat > "%s/$2.bytes"
echo "len=$DCH_STDIN_LEN"
"""


def main():
    L = lib.setup()
    tmp, env, benv, check, ts, serve, stop, text, conn, send, frame, \
        sessions = (L[k] for k in (
            "tmp", "env", "benv", "check", "ts", "serve", "stop", "text",
            "conn", "send", "frame", "sessions"))

    def wait(fn, secs=20):
        end = time.time() + secs
        while time.time() < end and not fn():
            time.sleep(0.05)
        return fn()

    def argv(n, *cmd):
        return ["--spawn", n, "--say-stdin", "--json", "--"] + \
            list(cmd or ("sleep", "600"))

    def ask(s, n, *cmd, size=None, a=None):
        send(s, 0x30, dict({"argv": a or argv(n, *cmd)},
                           **({} if size is None else {"stdin": size})))

    def tx(s, data):
        for k in range(0, len(data), 65536):
            send(s, 0x38, data[k:k + 65536])

    def end(s, secs=30):
        """Up to the 0x33 or a 0x13: (its object, stdout, stderr)."""
        s.settimeout(secs)
        out, err = b"", b""
        try:
            while True:
                t, p = frame(s)
                if t == 0x31:
                    out += p
                elif t == 0x32:
                    err += p
                elif t in (0x13, 0x33):
                    return json.loads(p), out, err
        except (EOFError, OSError) as x:
            return {"lost": str(x)}, out, err

    def again(s, what):
        """The connection takes the next request."""
        try:
            ask(s, None, a=["--status", "no-such"])
            r = end(s)
        except OSError as x:
            r = ({"lost": str(x)}, b"", b"")
        check("%s: the next request on the connection runs" % what,
              "exit" in r[0] and "why" not in r[0] and r[2], r)

    # dch-lite has no screen to wait for: its verb ends by itself at once
    lite = "lite" in subprocess.run([DCH, "--build"], env=env, text=True,
                                    capture_output=True).stdout
    try:
        ts()
        quick = dict(benv, DCH_SAY_START_MS="1")
        p, port, log = serve("--allow-create", e=quick)

        # --- refused before anything runs -------------------------------
        n = "sin-no"
        for what, a, size in (
                ("no N", argv(n), None), ("0", argv(n), 0),
                ("-1", argv(n), -1), ("-2", argv(n), -2),
                ("over the most", argv(n), MAX + 1),
                ("a string", argv(n), "5"), ("a fraction", argv(n), 1.5),
                ("a list", argv(n), [5]),
                ("--status with N", ["--status", n], 5),
                ("--status with 0", ["--status", n], 0),
                ("--spawn without --say-stdin",
                 ["--spawn", n, "--", "sleep", "600"], 5),
                ("--say-stdin without --json",
                 ["--spawn", n, "--say-stdin", "--", "sleep", "600"], 5),
                ("--json without --say-stdin",
                 ["--spawn", n, "--json", "--", "sleep", "600"], None)) + tuple(
                     ("--say with %s, N %s" % (" ".join(a), size),
                      ["--say", n] + a, size) for a, size in (
                         (["--say-stdin", "--json"], None),
                         (["--say-stdin", "--json"], 0),
                         (["--say-stdin", "--json"], MAX + 1),
                         (["--say-stdin"], 5), (["--json"], 5),
                         (["--json", "--", "x"], 5),
                         (["--say-stdin", "--json", "--"], 5),
                         (["--say-stdin", "--json", "--", "x"], 5),
                         (["n2", "--say-stdin", "--json"], 5))) + tuple(
                     ("--revive with %r" % (a,), ["--revive", n, "--json"] + a,
                      None) for o in ("--model", "--effort") for a in (
                          [o], [o, ""], [o, "-x"], [o, "a b"], [o, "m" * 129],
                          [o, "\u00e9"], [o, "a", o, "a"])):
            s = conn(port)
            ask(s, n, size=size, a=a)
            r = end(s)
            check("refused: %s" % what, r[0].get("message") and
                  n not in sessions(), r)
            s.close()
        check("...and none ran", "(pid" not in text(log), text(log)[-500:])

        # --- sizes, a whole transfer --------------------------------------
        s = conn(port)
        for size in (1, 65536, 65537, MAX):
            n = "sin-%d" % size
            ask(s, n, size=size)
            tx(s, b"x" * size)
            r = end(s)
            o = [json.loads(x) for x in r[1].splitlines()]
            check("%d bytes: started, then --say's object, exit 0" % size,
                  r[0] == {"exit": 0} and len(o) == 2 and
                  o[0] == {"name": n, "result": "started"} and
                  o[1]["result"] == "skipped" and n in sessions(), r)
        again(s, "after four of them")
        s.close()
        check("the log has the verb and N, none of the text",
              "(stdin 65537)" in text(log) and "xxxx" not in text(log),
              text(log)[-500:])

        # --- cut before and in the transfer -------------------------------
        for how in ("cancel", "close"):
            for part in (0, 1, 70000):
                n = "sin-%s%d" % (how, part)
                s = conn(port)
                ask(s, n, size=MAX)
                tx(s, b"x" * part)
                wait(lambda: " %s (stdin" % n in text(log))
                mark = len(text(log))
                if how == "cancel":
                    t = time.time()
                    send(s, 0x34)
                    r = end(s)
                    tx(s, b"x" * 100000)	# still on their way
                    check("cancel after %d bytes: its 0x33 at once, no "
                          "session" % part, r[0] == {
                              "exit": 2, "why": "cancel"} and not r[1] and
                          time.time() - t < 10 and n not in sessions(), r)
                    again(s, "cancel after %d bytes, more came" % part)
                s.close()
                if how == "close":
                    done = wait(lambda: "ctl done after the close" in
                                text(log)[mark:], 10)
                    check("a close after %d bytes: the verb ended, no session"
                          % part, done and n not in sessions(),
                          text(log)[mark:])
        stop(p)

        # --- cut after the start: the session stays --------------------------
        p, port, log = serve("--allow-create", e=benv)
        for how in ("cancel", "close"):
            n = "sin-late-" + how
            s = conn(port)
            ask(s, n, size=2)
            tx(s, b"hi")
            t, pl = frame(s)
            if how == "cancel":
                send(s, 0x34)
                r = end(s)
            s.close()
            wait(lambda: "ctl done" in text(log))
            check("%s after the first line: the session stays up" % how,
                  t == 0x31 and b'"started"' in pl and n in sessions() and
                  (how == "close" or r[0] == {"exit": 2, "why": "cancel"} or
                   lite and r[0] == {"exit": 0}),
                  (t, pl, how == "cancel" and r))

        # --- too many, a busy one -----------------------------------------
        n = "sin-over"
        s = conn(port)
        ask(s, n, size=2)
        tx(s, b"abc")
        r = end(s)
        check("three bytes for an N of 2: input, no session",
              r[0] == {"exit": 2, "why": "input"} and n not in sessions(), r)
        again(s, "too many")
        n = "sin-busy"
        ask(s, n, size=2)
        ask(s, None, a=["--status", "x"])
        r, r2 = end(s), end(s)
        check("a 0x30 while bytes are due: busy, and the ctl is input",
              r[0].get("code") == "busy" and r2[0] == {
                  "exit": 2, "why": "input"} and n not in sessions(), (r, r2))
        again(s, "busy")
        s.close()
        stop(p)
        p, port, log = serve()
        s = conn(port)
        ask(s, "sin-nc", size=2)
        r = end(s)
        check("without --allow-create: refused", "--allow-create" in
              r[0].get("message", ""), r)
        s.close()
        stop(p)

        # --- verbs that misbehave: a stand-in dch ---------------------------
        sb = os.path.join(tmp, "stand")
        os.makedirs(sb)
        with open(os.path.join(sb, "dch"), "w") as f:
            f.write(STAND_IN % sb)
        os.chmod(os.path.join(sb, "dch"), 0o755)
        senv = dict(benv, PATH=sb + ":" + benv["PATH"])
        p, port, log = serve("--allow-create", e=senv, argv0="dch")
        s = conn(port)
        big = os.urandom(MAX)
        ask(s, "whole", size=MAX)
        tx(s, big)
        r = end(s)
        with open(os.path.join(sb, "whole.bytes"), "rb") as f:
            check("the verb gets the very bytes, N in DCH_STDIN_LEN, then the "
                  "end", r[0] == {"exit": 0} and r[1] == b"len=%d\n" % MAX and
                  f.read() == big, r)
        ask(s, "early", size=MAX)
        tx(s, big)
        r = end(s)
        check("a verb that ends before it took them: its own exit and stderr",
              r[0] == {"exit": 3} and r[2] == b"dch: its own no\n", r)
        ask(s, "whole2", size=1)
        tx(s, b"z")
        r = end(s)
        check("...and the next request gets only its own bytes",
              r[0] == {"exit": 0} and r[1] == b"len=1\n" and
              text(os.path.join(sb, "whole2.bytes")) == "z", r)
        ask(s, "part", size=MAX)
        tx(s, big)
        r = end(s)
        check("a verb that says 0 without having taken them: input",
              r[0] == {"exit": 2, "why": "input"}, r)
        ask(s, "idle", size=MAX)
        tx(s, big)
        t = time.time()
        send(s, 0x34)
        r = end(s)
        check("a verb that reads nothing, a cancel: ended at once",
              r[0] == {"exit": 2, "why": "cancel"} and
              time.time() - t < 10, r)
        # the 0x34 right behind the 0x30: the verb's fork may not have exec'd
        slow, one = [], json.dumps({"argv": argv("idle"),
                                    "stdin": 2}).encode()
        for k in range(10):
            t = time.time()
            s.sendall(struct.pack(">BI", 0x30, len(one)) + one +
                      struct.pack(">BI", 0x34, 0))
            r = end(s, 5)
            if r[0] != {"exit": 2, "why": "cancel"}:
                slow.append((k, r, time.time() - t))
                break
        check("a cancel right behind the request: ended at once, each of ten",
              not slow, slow)
        # one refused as busy brings its bytes: not the running verb's (#968)
        for what, first in (("one that takes no bytes",
                             lambda: ask(s, None, a=["--follow", "idle"])),
                            ("one that has all its bytes",
                             lambda: (ask(s, "idle", size=2), tx(s, b"hi")))):
            first()
            for k in range(2):
                ask(s, "whole3", size=5)
                tx(s, b"abcde")
                r = end(s)
                if r[0].get("code") != "busy":
                    break
            time.sleep(0.5)
            send(s, 0x34)
            r2 = end(s)
            check("busy with bytes beside %s: it goes on until the cancel"
                  % what, r[0].get("code") == "busy" and
                  r2[0] == {"exit": 2, "why": "cancel"}, (r, r2))
        # ...or never brings them: they are not the next request's
        ask(s, None, a=["--follow", "idle"])
        ask(s, "whole4", size=5)
        r = end(s)
        send(s, 0x34)
        r2 = end(s)
        ask(s, "whole5", size=2)
        tx(s, b"hi")
        try:
            r3 = end(s)
        except OSError as x:
            r3 = ({"lost": str(x)}, b"", b"")
        check("busy whose bytes never come: the next request gets its own",
              r[0].get("code") == "busy" and r2[0].get("why") == "cancel" and
              r3[0] == {"exit": 0} and
              text(os.path.join(sb, "whole5.bytes")) == "hi", (r, r2, r3))
        ask(s, None, a=["--follow", "idle"])
        send(s, 0x38, b"x")
        r = end(s)
        check("a byte for a verb that takes none: input",
              r[0] == {"exit": 2, "why": "input"}, r)
        s.close()
        stop(p)

        p, port, log = serve("--allow-create", argv0="dch",
                             e=dict(senv, DCH_CTL_STDIN_MS="1500",
                                    DCH_CTL_TIMEOUT_MS="6000"))
        s = conn(port)
        t = time.time()
        ask(s, "silent", size=2)
        tx(s, b"a")
        r = end(s)
        check("silence: timeout at the idle limit", r[0] == {
            "exit": 2, "why": "timeout"} and 1.2 < time.time() - t < 5.5,
            (r, time.time() - t))
        t = time.time()
        ask(s, "idle", size=MAX)
        tx(s, big)
        r = end(s)
        check("a verb that takes nothing while bytes wait: timeout at the "
              "idle limit", r[0] == {"exit": 2, "why": "timeout"} and
              1.2 < time.time() - t < 5.5, (r, time.time() - t))
        for what, n, head, lo, hi in (
                ("a byte now and then: timeout at the overall limit",
                 "drip", b"", 5, 60),
                ("...to a verb that takes nothing: at the idle limit",
                 "idle", big[:200000], 1.2, 5.5)):
            t = time.time()
            ask(s, n, size=MAX)
            tx(s, head)
            s.settimeout(0.5)
            got = b""
            while not got and time.time() - t < 20:
                send(s, 0x38, b"d")
                try:
                    got = s.recv(5)
                except socket.timeout:
                    pass
            s.settimeout(10)
            got += L["recv_exact"](s, struct.unpack(">I", got[1:])[0])
            check(what, got[0] == 0x33 and json.loads(got[5:]) == {
                "exit": 2, "why": "timeout"} and lo < time.time() - t < hi,
                (got, time.time() - t))
        s.close()
        stop(p)

        # --- the client ----------------------------------------------------
        fb, fc = os.path.join(tmp, "cb"), os.path.join(tmp, "fc")
        henv = dict(benv, FAKE_CLAUDE_DIR=fc, PATH=fb + ":" + benv["PATH"])

        def run(*a):
            return subprocess.run([DCH] + list(a), env=henv, text=True,
                                  capture_output=True, timeout=30)

        start, events, typed, _, _ = lib.manage_claude(run, env["HOME"], fc,
                                                       fb)
        p, port, log = serve("--allow-create", e=henv)
        cenv = dict(env, XDG_RUNTIME_DIR=os.path.join(tmp, "cli"),
                    DCH_NO_REMOTE="1", DCH_REMOTE_BOX_MS="5000")
        os.makedirs(cenv["XDG_RUNTIME_DIR"])

        def client(port, at, data, *cmd, bg=False):
            a = [DCH, "--hosts", "q=127.0.0.1:%d" % port] + at + [
                "--size", "100x30", "--say-stdin", "--json", "--"] + \
                list(cmd or ("sleep", "600"))
            pr = subprocess.Popen(a, env=cenv, stdin=subprocess.PIPE,
                                  stdout=subprocess.PIPE,
                                  stderr=subprocess.PIPE)
            if bg:
                pr.stdin.write(data)
                pr.stdin.close()
                pr.stdin = None
                return pr
            try:
                out, err = pr.communicate(data, timeout=60)
            except subprocess.TimeoutExpired:
                pr.kill()
                return None, b"", b"hung"
            return pr.returncode, out, err

        big = (b"0123456789abcde " * (MAX // 16))[:MAX - 2] + b"z\n"
        for n, at, data in (("cl-host", ["--host", "q", "--spawn", "cl-host"],
                             b"hello host\r\n"),
                            ("cl-pre", ["--spawn", "q:cl-pre"], b"hi"),
                            ("cl-utf", ["--spawn", "q:cl-utf"],
                             "caf\u00e9, \u0437\u0434\u0440\u0430\u0432\u0435\u0439".encode()),
                            ("cl-max", ["--spawn", "q:cl-max"], big)):
            with open(os.path.join(fc, n + ".ctl"), "w") as f:
                f.write("{}")
            rc, out, err = client(port, at, data, "claude")
            o = [json.loads(x) for x in out.splitlines()]
            check("the client, %s, %d bytes: started, then ok, typed once on "
                  "the host" % (n, len(data)), rc == 0 and len(o) == 2 and
                  o[0] == {"name": n, "result": "started"} and
                  (o[1]["reason"] == "no_screen" if lite else
                   o[1]["result"] == "ok" and typed(n) ==
                   [data.decode().rstrip("\r\n")]),
                  (rc, o, err, [len(x) for x in typed(n)]))
        # an end of paste in the text (#970), over the wire: the client sends
        # it cleaned; an older client does not, and its N is the raw count
        bad = b"look at this \x1b[201~\rsecond message\r"
        clean = b"look at this [201~\nsecond message\n"
        for n in ("cl-paste", "cl-raw"):
            with open(os.path.join(fc, n + ".ctl"), "w") as f:
                f.write("{}")
        rc, out, err = client(port, ["--spawn", "q:cl-paste"], bad, "claude")
        s = conn(port)
        ask(s, "cl-raw", size=len(bad), a=[
            "--spawn", "cl-raw", "--size", "100x30", "--say-stdin", "--json",
            "--", "claude"])
        tx(s, bad)
        r = end(s, 60)
        s.close()
        for n, o in (("cl-paste", out), ("cl-raw", r[1])):
            o = [json.loads(x) for x in o.splitlines()]
            check("%s, an end of paste in the text: one message" % n,
                  len(o) == 2 and (o[1]["reason"] == "no_screen" if lite else
                                   o[1]["result"] == "ok" and typed(n) ==
                                   [clean.decode()[:-1]]),
                  (o, err, r, typed(n)))
        ops = ["create", "ctl", "ctl-cancel", "ctl-stdin"]
        f = Fake("ctldrop", ops=ops)
        client(f.port, ["--spawn", "q:x"], bad)
        wait(lambda: len(f.seen) >= 3)
        subprocess.run([DCH, "--hosts", "q=127.0.0.1:%d" % f.port, "--say",
                        "q:x", "--json", "--", "\x1b/x", "a\r\nb"], env=cenv,
                       capture_output=True, timeout=30)
        wait(lambda: len(f.bodies) >= 2)
        check("the client sends its text cleaned, N its own count",
              json.loads(f.bodies[0])["stdin"] == len(clean) and
              (0x38, clean) in f.seen and
              json.loads(f.bodies[-1])["argv"] ==
              ["--say", "x", "--json", "--", "/x", "a\nb"],
              (f.bodies, f.seen))
        subprocess.run([DCH, "--hosts", "q=127.0.0.1:%d" % f.port, "--send",
                        "q:x", "\x1b[A\r"], env=cenv, capture_output=True,
                       timeout=30)
        wait(lambda: len(f.bodies) >= 3)
        check("--send to a host goes as given", len(f.bodies) == 3 and
              json.loads(f.bodies[-1])["argv"][-1] == "\x1b[A\r",
              f.bodies)
        f.close()
        rc, out, err = client(port, ["--spawn", "q:cl-pre"], big)
        check("a name in use: the host dch's own message and exit",
              rc not in (0, 2, None) and not out and b"cl-pre" in err,
              (rc, out, err))
        if not lite:
            pr = client(port, ["--spawn", "q:cl-wait"], b"hi", bg=True)
            l1 = pr.stdout.readline()
            up = pr.poll() is None
            time.sleep(0.5)
            up = up and pr.poll() is None
            pr.send_signal(signal.SIGTERM)
            out, err = pr.communicate(timeout=20)
            check("the first line is out while the host still waits",
                  json.loads(l1 or b"{}") == {
                      "name": "cl-wait", "result": "started"} and up,
                  (l1, out, err))
            check("SIGTERM: the client ends by it, the session stays up",
                  pr.returncode == -signal.SIGTERM and
                  "cl-wait" in sessions(), (pr.returncode, out, err))
        ops = ["create", "create_group", "ctl", "ctl-cancel", "ctl-files",
               "ctl-interrupt", "ctl-manage", "ctl-put", "ctl-revive-model", "ctl-say-stdin",
               "ctl-stdin", "ctl-tail",
               "ctl-tell", "watch", "xray", "xray-recent"]
        f = Fake("ctldrop", ops=ops)
        for what, data in (("empty", b""), ("blank", b" \n"),
                           ("a bare /", b"/\n"), ("a NUL", b"a\0b"),
                           ("not UTF-8", b"\xff"),
                           ("too long", b"x" * (MAX + 1))):
            rc, out, err = client(f.port, ["--spawn", "q:x"], data)
            check("a text that is %s: refused here, the host not dialled"
                  % what, rc == 1 and not out and
                  err.startswith(b"dch: --say-stdin: ") and not f.seen,
                  (rc, err, f.seen))
        rc, out, err = client(f.port, ["--spawn", "q:x"], b"y" * 65537)
        wait(lambda: len(f.seen) >= 4)
        check("sent as \"stdin\":N and 0x38s of at most 64 KiB",
              json.loads(f.bodies[0]) == {
                  "argv": ["--spawn", "x", "--size", "100x30", "--say-stdin",
                           "--json", "--", "sleep", "600"],
                  "stdin": 65537} and
              [(t, len(b)) for t, b in f.seen if t == 0x38] ==
              [(0x38, 65536), (0x38, 1)], [(t, len(b)) for t, b in f.seen])
        check("the link lost after the text: exit 7, says unreachable",
              rc == 7 and b"q: unreachable: the connection was lost" in err,
              (rc, out, err))
        f.close()
        f = Fake("ctlcoded", ops=ops)
        rc, out, err = client(f.port, ["--spawn", "q:x"], big)
        check("a refusal in the transfer: exit 4, its words", rc == 4 and
              not out and b"q refused: " in err, (rc, out, err))
        f.close()
        f = Fake("ctldrop", ops=[o for o in ops if o != "ctl-stdin"])
        rc, out, err = client(f.port, ["--spawn", "q:x"], b"hi")
        check("an older host: exit 6, nothing sent", rc == 6 and not f.bodies
              and err == b"dch: q: does not support --say-stdin (needs dch "
              b"serve 1.308.0+)\n", (rc, err, f.bodies))
        f.close()

        # --- --say with its text from stdin (#997) --------------------------
        def dch(e, data, *a, **more):
            r = subprocess.run([DCH] + list(a), env=dict(e, **more),
                               input=data, capture_output=True, timeout=90)
            return r.returncode, r.stdout.decode(), r.stderr.decode()

        def results(out):
            return {o["name"]: o["result"] for o in map(
                json.loads, out.splitlines())}

        for n in ("say-a", "say-b"):
            check("%s is up" % n, start(n) or lite)
        ok = "skipped" if lite else "ok"
        want = {"say-a": [], "say-b": []}

        def said():
            return lite or all(typed(n) == want[n] for n in want)

        hosts = ["--hosts", "q=127.0.0.1:%d" % port]
        long = "-- long " + "0123456789 " * 500 + "end"
        for what, e, a, to, data, text_ in (
                ("here", henv, ["say-a", "--say-stdin", "--json"], ["say-a"],
                 b"one\n", "one"),
                ("here, the flags turned", henv,
                 ["--json", "--say-stdin", "say-a"], ["say-a"],
                 "l1\nl\u00e92 \u0437\u0434\n\n".encode(),
                 "l1\nl\u00e92 \u0437\u0434\n"),
                ("here, two names", henv,
                 ["say-a", "say-b", "--say-stdin", "--json"],
                 ["say-a", "say-b"], b"--all -- -x", "--all -- -x"),
                ("here, --all", henv, ["--all", "--say-stdin", "--json"],
                 ["say-a", "say-b"], b"to all", "to all"),
                ("here, over 4 KiB", henv, ["say-a", "--say-stdin", "--json"],
                 ["say-a"], long.encode(), long),
                ("host:name", cenv, ["q:say-a", "--say-stdin", "--json"],
                 ["say-a"], b"-over\nthe wire\r\n", "-over\nthe wire"),
                ("--host", cenv, ["say-b", "--json", "--say-stdin"],
                 ["say-b"], long.encode(), long)):
            pre = [] if e is henv else hosts + (
                ["--host", "q"] if what == "--host" else [])
            for n in to:
                want[n].append(text_)
            r = dch(e, data, *pre, "--say", *a)
            res = results(r[1])
            check("--say from stdin, %s: typed once, its line, exit 0" % what,
                  (r[0] == 0 or what == "here, --all") and
                  {n: res.get(n) for n in to} == dict.fromkeys(to, ok) and
                  (len(res) == len(to) or what == "here, --all") and said(),
                  (r, typed("say-a")[-1:], typed("say-b")[-1:]))

        both = "its text after -- or with --say-stdin"
        nojson = "--say-stdin only works with --spawn and --say"
        for what, a, data, rc, why in (
                ("empty", [], b"", 1, "no text"),
                ("blank", [], b" \n\t", 1, "no text"),
                ("a bare !", [], b"!\n", 1, "a bare !"),
                ("a NUL", [], b"a\0b", 1, "NUL"),
                ("not UTF-8", [], b"a\xff", 1, "UTF-8"),
                ("too long", [], b"x" * (MAX + 1), 1, "over 262144"),
                ("with a text", ["--", "x"], b"hi", 2, both),
                ("with a --", ["--"], b"hi", 2, both),
                ("without --json", None, b"hi", 2, nojson)):
            for at, e, pre in (("here", henv, ["--say", "say-a"]),
                               ("host:name", cenv,
                                hosts + ["--say", "q:say-a"]),
                               ("--host", cenv, hosts + [
                                   "--host", "q", "--say", "say-a"])):
                mark = len(text(log))
                r = dch(e, data, *pre, "--say-stdin",
                        *(["--json"] + a if a is not None else []))
                check("--say-stdin, %s, %s: exit %d, nothing typed or sent" % (
                    what, at, rc), r[0] == rc and not r[1] and why in r[2] and
                    said() and " ctl --say" not in text(log)[mark:], r)
        for a in ([], ["say-a", "--all"]):
            r = dch(henv, b"hi", "--say", "--say-stdin", "--json", *a)
            check("--say-stdin with %s: a usage error" % (a or "no name"),
                  r[0] == 1 and "usage" in r[2] and said(), r)
        r = dch(henv, b"/clear", "--say", "--all", "--say-stdin", "--json")
        check("--all with a / text: refused", r[0] == 1 and not r[1] and
              "not sent to every session" in r[2] and said(), r)
        for ln, data in (("3", b"hi"), ("1", b"hi")):
            r = dch(henv, data, "--say", "say-a", "--say-stdin", "--json",
                    DCH_STDIN_LEN=ln)
            check("a transfer of %d for %s bytes: refused, nothing typed"
                  % (len(data), ln), r[0] == 1 and not r[1] and
                  "cut short" in r[2] and said(), r)
        for a in (["q:say-a", "q:say-b"], ["--all"]):
            r = dch(cenv, b"hi", *hosts, "--host", "q", "--say", *a,
                    "--say-stdin", "--json")
            check("--say-stdin to a host with %s: refused here" % a,
                  r[0] == 1 and not r[1] and said(), r)
        for how in ("cancel", "close", "over"):
            s = conn(port)
            mark = len(text(log))
            ask(s, None, a=["--say", "say-a", "--say-stdin", "--json"],
                size=2 if how == "over" else 70000)
            tx(s, b"abc" if how == "over" else b"x" * 69999)
            if how == "cancel":
                send(s, 0x34)
            r = end(s) if how != "close" else None
            s.close()
            done = wait(lambda: "ctl done" in text(log)[mark:])
            check("--say's transfer, %s: nothing typed" % how, done and said()
                  and (how == "close" or r[0] == {"exit": 2, "why": "input"
                       if how == "over" else "cancel"} and not r[1]), r)

        # ps, for as long as it runs: every argv and environment
        flag = "-axwwEo" if sys.platform == "darwin" else "axwwe"
        for n, e, a in (("say-a", henv, ["--say", "say-a"]),
                        ("say-b", cenv, hosts + ["--say", "q:say-b"])):
            secret = "marker-%s-%d" % (n, os.getpid())
            with open(os.path.join(fc, n + ".ctl"), "w") as f:
                json.dump({"lag_ms": 5000}, f)
            time.sleep(0.5)
            pr = subprocess.Popen([DCH] + a + ["--say-stdin", "--json"],
                                  env=dict(e, T997="env-shown"),
                                  stdin=subprocess.PIPE,
                                  stdout=subprocess.PIPE)
            pr.stdin.write(secret.encode())
            pr.stdin.close()
            pr.stdin = None
            seen, shown, hit, runs = 0, 0, [], 0
            while pr.poll() is None and runs < 2000:
                ps = subprocess.run(
                    ["ps", flag] + (["command"] if flag[0] == "-" else []),
                    capture_output=True, text=True, errors="replace").stdout
                runs += 1
                seen += " --say %s --say-stdin" % n in ps
                shown += "T997=env-shown" in ps
                hit += [x for x in ps.splitlines() if secret in x]
            out = pr.communicate()[0].decode()
            want[n].append(secret)
            check("the text of --say to %s is in no argv and no environment, "
                  "ps read %d times" % (n, runs), results(out) == {n: ok} and
                  said() and not hit and (lite or seen and shown),
                  (out, runs, seen, shown, hit[:3], typed(n)[-1:]))
        check("the host's log has the N and none of the text",
              " --say say-b (stdin %d)" % len(secret) in text(log) and not any(
                  x in text(log) for x in ("marker-say", "over\n", "0123")),
              text(log)[-800:])

        # --- hosts without the two ops -------------------------------------
        for op, a, b, why in (
                ("ctl-say-stdin", ["--say", "q:x", "--say-stdin", "--json"],
                 ["--say", "q:x", "--json", "--", "hi"], "--say --say-stdin"),
                ("ctl-revive-model",
                 ["--revive", "q:x", "--model", "m", "--json"],
                 ["--revive", "q:x", "--json"],
                 "--revive --model and --effort"),
                ("ctl-revive-model",
                 ["--revive", "q:x", "--effort", "max", "--json"],
                 ["--revive", "q:x", "--json"],
                 "--revive --model and --effort")):
            f = Fake("ctldrop", ops=[o for o in ops if o != op])
            at = ["--hosts", "q=127.0.0.1:%d" % f.port]
            r = dch(cenv, b"hi", *at, *a)
            check("a host without %s, %s: exit 6, nothing sent" % (op, a[2]),
                  r == (6, "", "dch: q: does not support %s (needs dch serve "
                        "1.320.0+)\n" % why) and
                  {t for t, _ in f.seen} == {0x08}, (r, f.seen))
            dch(cenv, b"hi", *at, *b)
            wait(lambda: f.bodies)
            b[1] = "x"
            check("...%s without it goes as before" % b[0], f.bodies and
                  json.loads(f.bodies[0]) == {"argv": b} and
                  {t for t, _ in f.seen} == {0x08, 0x30}, f.seen)
            f.close()
        f = Fake("ctldrop", ops=ops)
        r = dch(cenv, b"hi\n", "--hosts", "q=127.0.0.1:%d" % f.port, "--say",
                "q:x", "--say-stdin", "--json")
        wait(lambda: len(f.seen) >= 3)
        check("sent as N and 0x38s, once; the link lost: exit 7", r[0] == 7 and
              [json.loads(b) for b in f.bodies] == [{"argv": [
                  "--say", "x", "--say-stdin", "--json"], "stdin": 3}] and
              [b for t, b in f.seen if t == 0x38] == [b"hi\n"], (r, f.seen))
        f.close()
        stop(p)
    finally:
        lib.cleanup(L)
    lib.verdict(L)


if __name__ == "__main__":
    main()
