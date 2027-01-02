"""dch --block over a host (#1000): `dch --host H --block <verb> ...` and
<h>:<id>, the ops "ctl-block" and "ctl-block-act".

Raw requests against a loopback dch serve whose dch is a stand-in that notes
its argv, environment and stdin: every form the host lets through and what it
refuses, before anything runs; the log. Then the client to the same host: the
words it sends, the params (in no argv, environment or log), the request id,
the reader's name, a 4 MiB answer, exits, a wait as a chain of short ones.
Then fake hosts: one without the ops, a lost link, a refusal. Last, the real
callers and a real provider, once `dch --block types` works ("skipped"
before).

Run:  python3 tests/block_remote_test.py        (uses ./dch)
"""
import isolate  # noqa: F401  first (#930)
import serve_lib as lib
from serve_lib import *
from remote_client_test import Fake
import threading

MAX = 256 * 1024
OPS = ["create", "ctl", "ctl-block", "ctl-block-act", "ctl-cancel",
       "ctl-stdin"]
STAND_IN = r"""#!%s
import json, os, sys, time
sb = %r
a = sys.argv[1:]
d = sys.stdin.buffer.read()
with open(sb + "/calls", "a") as f:
    f.write(json.dumps({"argv": a, "in": d.decode(), "env": dict(os.environ),
                        "at": time.time()}) + "\n")
n = a[2] if len(a) > 2 else ""
def say(o, rc=0):
    sys.stdout.write((o if isinstance(o, str) else json.dumps(o)) + "\n")
    sys.stdout.flush()
    os._exit(rc)
late = {"error": {"code": "timeout", "message": "nothing came"}}
if n.startswith("w-"):                  # a wait: nothing until the third
    p = sb + "/" + n
    k = len(open(p).read()) if os.path.exists(p) else 0
    open(p, "a").write("x")
    if n == "w-hang":
        time.sleep(60)
    if n == "w-fast":
        say(late, 3)
    if n == "w-never" or k < 2 and n == "w-third":
        time.sleep(int(a[a.index("--timeout") + 1]))
        say(late, 3)
    say({"result": {"events": [{"n": k}]}})
if n == "big":
    say('{"result":"' + "x" * (4 * 1024 * 1024 - 14) + '"}')
if n == "over":
    say('{"result":"' + "x" * (4 * 1024 * 1024 + 8192) + '"}')
if n == "ctlch":
    say('{"result":"a\x7f\u009b\u202eb"}')
if n == "six":
    say({"error": {"code": "busy", "message": "m"}}, 6)
if n == "three":
    say({"error": {"code": "busy", "message": "m"}}, 3)
if n == "two":
    say({"error": {"code": "bad_request", "message": "m"}}, 2)
if n == "mute":
    os._exit(0)
if n == "twolines":
    say("{}\n{}")
if n == "nojson":
    say("{nope}")
if n == "killed":
    os.kill(os.getpid(), 9)
say({"result": n})
"""


def main():
    L = lib.setup()
    tmp, env, benv, check, ts, serve, stop, text, conn, send, frame = (
        L[k] for k in ("tmp", "env", "benv", "check", "ts", "serve", "stop",
                       "text", "conn", "send", "frame"))

    def wait(fn, secs=20):
        end = time.time() + secs
        while time.time() < end and not fn():
            time.sleep(0.05)
        return fn()

    sb = os.path.join(tmp, "stand")
    os.makedirs(sb)
    with open(os.path.join(sb, "dch"), "w") as f:
        f.write(STAND_IN % (sys.executable, sb))
    os.chmod(os.path.join(sb, "dch"), 0o755)

    def ran():
        p = os.path.join(sb, "calls")
        return [json.loads(x) for x in text(p).splitlines()] \
            if os.path.exists(p) else []

    def raw(port, a, data=None, size=None):
        """One 0x30 on its own connection: (the 0x33's or 0x13's object,
        stdout)."""
        s = conn(port)
        s.settimeout(20)
        out = b""
        try:
            n = size if size is not None else data and len(data)
            send(s, 0x30, dict({"argv": a}, **({"stdin": n} if n is not None
                                               else {})))
            for k in range(0, len(data or b""), 65536):
                send(s, 0x38, data[k:k + 65536])
            while True:
                t, p = frame(s)
                if t == 0x31:
                    out += p
                elif t in (0x13, 0x33):
                    return json.loads(p), out
        except (EOFError, OSError) as x:
            return {"lost": str(x)}, out
        finally:
            s.close()

    cenv = dict(env, XDG_RUNTIME_DIR=os.path.join(tmp, "cli"),
                DCH_NO_REMOTE="1")
    os.makedirs(cenv["XDG_RUNTIME_DIR"])

    def dch(port, *a, data=b"", secs=60, **more):
        r = subprocess.run([DCH, "--hosts", "q=127.0.0.1:%d" % port] +
                           list(a), env=dict(cenv, **more), input=data,
                           capture_output=True, timeout=secs)
        return r.returncode, r.stdout, r.stderr.decode()

    def err(r):
        """The error object of a client's one line, {} for anything else."""
        try:
            return json.loads(r[1])["error"] if r[1].count(b"\n") == 1 else {}
        except (ValueError, KeyError):
            return {}

    try:
        ts()
        senv = dict(benv, PATH=sb + ":" + benv["PATH"], DCH_BLOCK_REMOTE="x")
        p, port, log = serve("--allow-create", e=senv, argv0="dch")

        # --- the host lets through ----------------------------------------
        o = ["--request-id", "r.1", "--if-rev", "0", "--instance", "i_-1",
             "--as", "me@x", "--timeout", "600"]
        good = [["list"], ["describe", "a_b-1"], ["describe", "x" * 48],
                ["describe", "serve"], ["call", "b", "m"],
                ["call", "b", "a" * 64], ["call", "b", "m.n_o-1"] + o,
                ["act", "b", "m"] + o, ["wait", "b", "--timeout", "45"],
                ["wait", "b", "--since", "7", "--instance", "i", "--as", "r",
                 "--timeout", "1"],
                ["wait", "b", "--link", "0af" * 10 + "12.3", "--timeout",
                 "45"], ["close", "b"],
                ["close", "b", "--instance", "i"], ["new", "review"],
                ["new", "review", "--beside", "api", "--title",
                 "a: title\u00e9"], ["new", "review", "--beside", "-"],
                ["new", "review", "--beside", "-", "--title", "t"]]
        for a in good:
            n = len(ran())
            r = raw(port, ["--block"] + a)
            c = ran()[n:]
            check("the host runs --block %s" % " ".join(a)[:60],
                  r[0] == {"exit": 0} and len(c) == 1 and
                  c[0]["argv"] == ["--block"] + a and c[0]["in"] == "" and
                  c[0]["env"].get("DCH_BLOCK_REMOTE") == "1", (r, c))
        for a in (["call", "b", "m", "-"], ["act", "b", "m", "-"] + o,
                  ["new", "review", "-", "--title", "t"]):
            for data in (b"{}", b'{"k":"' + b"v" * (MAX - 8) + b'"}'):
                n = len(ran())
                r = raw(port, ["--block"] + a, data)
                c = ran()[n:]
                check("--block %s with %d bytes: on stdin, no "
                      "DCH_STDIN_LEN" % (a[0], len(data)),
                      r[0] == {"exit": 0} and len(c) == 1 and
                      c[0]["argv"] == ["--block"] + a and
                      c[0]["in"].encode() == data and
                      "DCH_STDIN_LEN" not in c[0]["env"],
                      (r, [x["argv"] for x in c]))
        r = raw(port, ["--status", "zz"])
        check("another verb there has no DCH_BLOCK_REMOTE",
              r[0] == {"exit": 0} and
              "DCH_BLOCK_REMOTE" not in ran()[-1]["env"], r)

        # --- and refuses ----------------------------------------------------
        sec = '{"s":"SECRET-1"}'
        bad = [["list", "b"], ["describe"], ["describe", "b", "c"],
               ["describe", "B"], ["describe", "-b"], ["describe", "_b"],
               ["describe", "x" * 49], ["describe", ""], ["describe", "h:b"],
               ["describe", "a/b"], ["describe", ".."],
               ["call", "h:b", "m"], ["act", "h:b", "m"],
               ["wait", "h:b", "--timeout", "1"], ["close", "h:b"],
               ["--host", "h", "list"], ["list", "--host", "h"],
               ["describe", "b", "--host", "h"],
               ["call", "b", "m", "--host", "h"],
               ["call", "b"], ["call", "b", "M"], ["call", "b", "1m"],
               ["call", "b", "-m"], ["call", "b", ""], ["call", "b", "mM"],
               ["call", "b", "a" * 65], ["call", "b", "m@"],
               ["call", "b", "m n"], ["act", "b", "M"],
               ["call", "b", "m", sec], ["act", "b", "m", sec],
               ["new", "review", sec], ["call", "b", "m", "--x", sec],
               ["call", "b", sec], ["describe", sec], [sec],
               ["call", "b", "m", "--as", sec],
               ["call", "b", "m", "--as", "a:b"],
               ["call", "b", "m", "--as", "a" * 65],
               ["call", "b", "m", "--as", ""], ["call", "b", "m", "--as"],
               ["call", "b", "m", "--as", "a", "--as", "b"],
               ["call", "b", "m", "--request-id", "a@b"],
               ["call", "b", "m", "--request-id", "a" * 65],
               ["call", "b", "m", "--instance", "a.b"],
               ["call", "b", "m", "--if-rev", "-1"],
               ["call", "b", "m", "--if-rev", "1x"],
               ["call", "b", "m", "--if-rev", "1" * 19],
               ["call", "b", "m", "--timeout", "0"],
               ["call", "b", "m", "--timeout", "601"],
               ["call", "b", "m", "--since", "1"],
               ["call", "b", "m", "--title", "x"],
               ["wait", "b"], ["wait", "b", "--timeout", "46"],
               ["wait", "b", "--since", "1", "--timeout", "1"],
               ["wait", "b", "--since", "x", "--instance", "i", "--timeout",
                "1"], ["wait", "b", "--if-rev", "1", "--timeout", "1"],
               ["wait", "b", "--timeout", "1", "--link", "a" * 32],
               ["wait", "b", "--timeout", "1", "--link", "a" * 32 + ".0"],
               ["wait", "b", "--timeout", "1", "--link", "A" * 32 + ".1"],
               ["wait", "b", "--timeout", "1", "--link", "a" * 31 + ".1"],
               ["call", "b", "m", "--link", "a" * 32 + ".1"],
               ["describe", "b", "--link", "a" * 32 + ".1"],
               ["close", "b", "--as", "x"], ["close", "b", "--timeout", "1"],
               ["new"], ["new", "Review"], ["new", "a_b"],
               ["new", "x" * 33], ["new", "-x"],
               ["new", "review", "--beside", "h:s"],
               ["new", "review", "--beside", "a/b"],
               ["new", "review", "--title", "t" * 121],
               ["new", "review", "--title", "a\nb"],
               ["new", "review", "--as", "x"],
               ["provide"], ["provide", "b"], ["types"], ["skill"],
               ["nudge", "s", "b", "1"], ["LIST"], [""], []]
        n = len(ran())
        for a in bad:
            r = raw(port, ["--block"] + a)
            check("the host refuses --block %s" % " ".join(a)[:50],
                  r[0].get("message") and "SECRET" not in str(r), r)
        for what, a, data, size in (
                ("- and no bytes", ["call", "b", "m", "-"], None, None),
                ("- and 0 bytes", ["call", "b", "m", "-"], b"", 0),
                ("- and too many", ["call", "b", "m", "-"], None, MAX + 1),
                ("bytes and no -", ["call", "b", "m"], b"{}", None),
                ("bytes for describe", ["describe", "b"], b"{}", None),
                ("- for close", ["close", "b", "-"], b"{}", None),
                ("- for wait", ["wait", "b", "-", "--timeout", "1"], b"{}",
                 None)):
            r = raw(port, ["--block"] + a, data, size)
            check("the host refuses %s" % what, r[0].get("message"), r)
        check("...none of them ran", len(ran()) == n, ran()[n:])
        check("...and no params are in the log", "SECRET" not in text(log))
        check("the log has verb, id, method and size",
              re.search(r"ctl --block call b m \(stdin 2\) \(pid \d+\)\n",
                        text(log)) and
              re.search(r"ctl --block list \(pid", text(log)) and
              re.search(r"ctl --block close b \(pid", text(log)) and
              re.search(r"ctl --block new review \(pid", text(log)) and
              "me@x" not in text(log) and "a: title" not in text(log),
              text(log)[-1500:])

        # --- the client's words ---------------------------------------------
        hid = re.compile(r"[0-9a-f]{32}")

        def sent(n):
            """The one request since n, its made-up id as RID."""
            c = ran()[n:]
            return [hid.sub("RID", x) for x in c[0]["argv"][1:]] \
                if len(c) == 1 else c

        tail = ["--request-id", "RID"]
        for a, want, data in (
                (["--host", "q", "--block", "list"], ["list"], ""),
                (["--block", "describe", "q:b"], ["describe", "b"], ""),
                (["--host", "q", "--block", "describe", "b"],
                 ["describe", "b"], ""),
                (["--block", "call", "q:b", "m"], ["call", "b", "m"] + tail,
                 ""),
                (["--block", "call", "q:b", "m", '{"a":1}'],
                 ["call", "b", "m", "-"] + tail, '{"a":1}'),
                (["--block", "act", "q:b", "m", "-"],
                 ["act", "b", "m", "-"] + tail, '{"in":2}\n'),
                (["--host", "q", "--block", "act", "b", "m", "--if-rev", "3",
                  "--instance", "i", "{}", "--request-id", "mine"],
                 ["act", "b", "m", "-", "--if-rev", "3", "--instance", "i",
                  "--request-id", "mine"], "{}"),
                (["--block", "close", "q:b", "--instance", "i"],
                 ["close", "b", "--instance", "i"], ""),
                (["--host", "q", "--block", "new", "review", "-", "--beside",
                  "api", "--title", "T"],
                 ["new", "review", "-", "--beside", "api", "--title", "T"],
                 '{"in":2}\n'),
                (["--host", "q", "--block", "new", "review", "--beside", "-",
                  "{}", "--title", "T"],
                 ["new", "review", "-", "--beside", "-", "--title", "T"],
                 "{}"),
                (["--block", "wait", "q:b"], ["wait", "b", "--link", "RID.1",
                                              "--timeout", "45"], ""),
                (["--block", "wait", "q:b", "--timeout", "7"],
                 ["wait", "b", "--link", "RID.1", "--timeout", "7"], ""),
                (["--block", "wait", "q:b", "--since", "4", "--instance", "i",
                  "--timeout", "86400"],
                 ["wait", "b", "--since", "4", "--instance", "i",
                  "--link", "RID.1", "--timeout", "45"], "")):
            n = len(ran())
            r = dch(port, *a, data=b'{"in":2}\n')
            check("client: %s" % " ".join(a), r[0] == 0 and
                  json.loads(r[1]) == {"result": want[1] if want[1:] else ""}
                  and not r[2] and sent(n) == want and
                  ran()[-1]["in"] == data, (r, ran()[n:] and ran()[n]["argv"]))
        cf = os.path.join(tmp, "blcfg")
        with open(cf, "w") as f:
            f.write("remote_hosts = q=127.0.0.1:%d\n" % port)
        for a in (["--block", "describe", "q:b"],
                  ["--host", "q", "--block", "describe", "b"]):
            n = len(ran())
            r = subprocess.run([DCH] + a, env=dict(
                cenv, DCH_CONFIG=cf, DCH_NO_REMOTE="0"),
                               capture_output=True, timeout=60)
            check("a host of the config, %s" % " ".join(a), r.returncode == 0
                  and sent(n) == ["describe", "b"], (r, ran()[n:]))
        ids = {x["argv"][-1] for x in ran() if hid.fullmatch(x["argv"][-1])}
        check("each request id made here is another", len(ids) == 3, ids)

        for v in (["call", "q:b", "m"], ["act", "q:b", "m"], ["wait", "q:b"]):
            for s, more, want in (("api", [], "api"), ("a b", [], None),
                                  ("\u00e9", [], None), ("x" * 65, [], None),
                                  ("api", ["--as", "z"], "z")):
                n = len(ran())
                r = dch(port, "--block", *v, *more, DCH_SESSION=s)
                c = ran()[n]["argv"] if len(ran()) > n else []
                check("%s from session %s%s: --as %s" % (
                    v[0], s[:8], " ".join([""] + more), want), r[0] == 0 and
                    c.count("--as") == (want is not None) and
                    (want is None or c[c.index("--as") + 1] == want), (r, c))
        n = len(ran())
        r = dch(port, "--block", "close", "q:b", DCH_SESSION="api")
        check("close sends no --as", r[0] == 0 and "--as" not in
              ran()[n]["argv"], r)

        # --- params -----------------------------------------------------------
        sec = "SECRET-%d" % os.getpid()
        for v in ("call", "act"):
            n = len(ran())
            r = dch(port, "--block", v, "q:b", "m", "-",
                    data=json.dumps({"p": sec}).encode())
            c = ran()[n]
            check("%s: the params are in no argv, environment or log there"
                  % v, r[0] == 0 and sec in c["in"] and
                  sec not in str(c["argv"]) + str(c["env"]) + text(log), r)
        full = b'{"k":"' + b"v" * (MAX - 8) + b'"}'
        r = dch(port, "--block", "call", "q:b", "m", "-", data=full)
        check("256 KiB of params arrive whole", r[0] == 0 and
              ran()[-1]["in"].encode() == full, r)
        n = len(ran())
        for what, data, code in (
                ("one byte more", full + b" ", "too_big"),
                ("nothing", b"", "bad_request"), ("a list", b"[1]",
                                                  "bad_request"),
                ("cut JSON", b'{"a":', "bad_request"),
                ("two objects", b"{}{}", "bad_request"),
                ("a NUL", b'{"a":1}\0', "bad_request"),
                ("not UTF-8", b'{"a":"\xff"}', "bad_request")):
            r = dch(port, "--block", "call", "q:b", "m", "-", data=data)
            check("params, %s: %s, exit 2, not sent" % (what, code),
                  r[0] == 2 and err(r).get("code") == code and
                  len(ran()) == n, (r[0], r[1][:200], r[2][:200]))

        # --- answers ----------------------------------------------------------
        r = dch(port, "--block", "describe", "q:big")
        check("a 4 MiB answer comes whole", r[0] == 0 and
              json.loads(r[1]) == {"result": "x" * (4 * 1024 * 1024 - 14)},
              (r[0], len(r[1]), r[2]))
        r = dch(port, "--block", "call", "q:over", "m")
        check("a longer one: unknown, not the cut line", r[0] == 7 and
              err(r).get("code") == "unknown" and
              hid.fullmatch(err(r).get("request_id", "")),
              (r[0], r[1][:200], r[2]))
        r = dch(port, "--block", "describe", "q:ctlch")
        check("control characters in an answer come escaped", r[0] == 0 and
              r[1] == b'{"result":"a\\u007f\\u009b\\u202eb"}\n', r)
        for n_, rc, code in (("six", 1, "busy"), ("three", 1, "busy"),
                             ("two", 2, "bad_request"),
                             ("mute", 1, "unknown"),
                             ("twolines", 1, "unknown"),
                             ("nojson", 1, "unknown"),
                             ("killed", 1, "unknown")):
            r = dch(port, "--block", "act", "q:" + n_, "m",
                    "--request-id", "my-id")
            check("the host's dch, %s: exit %d, %s" % (n_, rc, code),
                  r[0] == rc and err(r).get("code") == code and
                  (code != "unknown" or err(r)["request_id"] == "my-id"), r)
        r = dch(port, "--block", "describe", "q:mute")
        check("...of a verb that changes nothing: not_delivered", r[0] == 1
              and err(r).get("code") == "not_delivered" and
              "request_id" not in err(r), r)

        # --- wait, a chain ------------------------------------------------------
        def links(i):
            return [x for x in ran() if x["argv"][2:3] == [i]]

        t = time.time()
        r = dch(port, "--block", "wait", "q:w-third", "--since", "3",
                "--instance", "i", DCH_BLOCK_LINK_S="1")
        c = [x["argv"] for x in links("w-third")]
        ids = {x[-3][:32] for x in c}
        check("wait goes on after a link that timed out, the same request "
              "each time but for the link's number", r[0] == 0 and not r[2] and json.loads(r[1]) ==
              {"result": {"events": [{"n": 2}]}} and len(ids) == 1 and
              hid.fullmatch(min(ids)) and
              c == [["--block", "wait", "w-third", "--since", "3",
                     "--instance", "i", "--link", "%s.%d" % (min(ids), k),
                     "--timeout", "1"] for k in (1, 2, 3)], (r, c))
        t = time.time()
        r = dch(port, "--block", "wait", "q:w-never", "--timeout", "3",
                DCH_BLOCK_LINK_S="2")
        t = time.time() - t
        check("wait's own --timeout: exit 3 after it, one line", r[0] == 3 and
              err(r).get("code") == "timeout" and t >= 3 and
              [x["argv"][-1] for x in links("w-never")][0] == "2" and
              len(links("w-never")) >= 2, (r, t))
        r = dch(port, "--block", "wait", "q:w-fast", "--timeout", "3")
        check("a host that says timeout at once is asked once a second",
              r[0] == 3 and 2 <= len(links("w-fast")) <= 4,
              (r, len(links("w-fast"))))
        pr = subprocess.Popen([DCH, "--hosts", "q=127.0.0.1:%d" % port,
                               "--block", "wait", "q:w-hang"], env=cenv,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        up = wait(lambda: links("w-hang"))
        mark = len(text(log))
        pr.send_signal(signal.SIGTERM)
        o_, e_ = pr.communicate(timeout=20)
        check("SIGTERM in a wait: the client ends by it, the host's too",
              up and pr.returncode == -signal.SIGTERM and not o_ and
              wait(lambda: "ctl done" in text(log)[mark:]),
              (pr.returncode, o_, e_, text(log)[mark:]))

        # --- usage: nothing sent ------------------------------------------------
        f = Fake("ctldrop", ops=OPS)
        H = ["--host", "q", "--block"]
        for a in (H, H + ["describe"], H + ["describe", "q:b"],
                  H + ["call", "b"], H + ["provide", "b"], H + ["types"],
                  H + ["skill"], H + ["nudge", "s", "b", "1"],
                  H + ["describe", "b", "--json"], H + ["describe", "b", "x"],
                  H + ["call", "b", "m", "{}", "{}"],
                  H + ["call", "b", "m", "--as"],
                  H + ["wait", "b", "--as"],
                  H + ["wait", "b", "--timeout", "0"],
                  H + ["wait", "b", "--timeout", "86401"],
                  H + ["wait", "b", "--timeout", "1", "--timeout", "1"],
                  H + ["wait", "b", "--link", "a" * 32 + ".1"],
                  H + ["wait", "b", "{}"], H + ["call", "b", "M"],
                  H + ["act", "b", "m", "--request-id", "x" * 65],
                  ["--block", "describe", ":b"],
                  ["--block", "describe", "q:B"],
                  ["--block", "call", "q:b:c", "m"]):
            r = dch(f.port, *a)
            check("usage, %s: exit 2, one line, the host not dialled"
                  % " ".join(a)[:60], r[0] == 2 and
                  err(r).get("code") == "bad_request" and not f.conns, r)
        for a in (["types"], ["skill"], ["provide"], ["provide", "b"]):
            r = dch(f.port, *H, *a)
            check("--host and %s: local only, exit 2, the host not dialled"
                  % " ".join(a), r[0] == 2 and not f.conns and
                  err(r).get("code") == "bad_request" and "--block %s is "
                  "local only" % a[0] in err(r).get("message", ""), r)
        f.close()
        r = dch(port, "--host", "nix", "--block", "list")
        check("an unknown host: not_found, exit 1", r[0] == 1 and
              err(r).get("code") == "not_found", r)

        # --- hosts without the ops -----------------------------------------------
        for op, v, ok in (("ctl-block", ["describe", "b"], ["act", "b", "m"]),
                          ("ctl-block", ["call", "b", "m"], None),
                          ("ctl-block", ["wait", "b"], None),
                          ("ctl-block", ["close", "b"], None),
                          ("ctl-block", ["list"], None),
                          ("ctl-block", ["new", "review"], None),
                          ("ctl-block-act", ["act", "b", "m"],
                           ["call", "b", "m"]),
                          ("create", ["new", "review"], ["list"]),
                          ("ctl-stdin", ["call", "b", "m", "{}"],
                           ["call", "b", "m"])):
            f = Fake("ctldrop", ops=[x for x in OPS if x != op])
            r = dch(f.port, *H, *v)
            check("a host without %s, %s: unsupported, exit 6, nothing sent"
                  % (op, v[0]), r[0] == 6 and
                  err(r).get("code") == "unsupported" and
                  "--block %s" % v[0] in r[2] and "needs dch serve" in r[2] and
                  {t for t, _ in f.seen} == {0x08}, (r, f.seen))
            if ok:
                dch(f.port, *H, *ok)
                check("...%s is sent there" % ok[0], wait(lambda: f.bodies),
                      f.seen)
            f.close()

        # --- a lost link, a refusal ------------------------------------------------
        for v, code in ((["call", "b", "m", "{}"], "unknown"),
                        (["act", "b", "m"], "unknown"),
                        (["close", "b"], "unknown"),
                        (["new", "review"], "unknown"),
                        (["describe", "b"], "not_delivered"),
                        (["list"], "not_delivered"),
                        (["wait", "b"], "not_delivered")):
            f = Fake("ctldrop", ops=OPS)
            r = dch(f.port, *H, *v)
            a = json.loads(f.bodies[0])["argv"] if f.bodies else []
            e = err(r)
            check("the link lost in %s: %s, exit 7, sent once" % (v[0], code),
                  r[0] == 7 and e.get("code") == code and len(f.bodies) == 1
                  and bool(hid.fullmatch(e.get("request_id", ""))) ==
                  (code == "unknown") and
                  ("--request-id" not in a or a[-1] == e["request_id"]) and
                  ("--request-id" in a) == (v[0] in ("call", "act")), (r, a))
            f.close()
        for mode, rc, code in (("ctlcoded", 4, "refused"),
                               ("ctlerr", 4, "refused"),
                               ("refuse", 4, "refused"),
                               ("ctlcut", 1, "unknown"),
                               ("busy", 7, "not_delivered")):
            f = Fake(mode, ops=OPS)
            r = dch(f.port, *H, "act", "b", "m")
            check("a host that answers as %s: %s, exit %d" % (mode, code, rc),
                  r[0] == rc and err(r).get("code") == code and
                  (mode != "ctlcut" or "stopped by the host (cap)" in r[2]),
                  r)
            f.close()
        r = dch(f.port, *H, "act", "b", "m")
        check("a closed port: not_delivered, exit 7", r[0] == 7 and
              err(r).get("code") == "not_delivered", r)
        stop(p)

        # --- without --allow-create ---------------------------------------------
        p, port, log = serve(e=senv, argv0="dch")
        n = len(ran())
        r = raw(port, ["--block", "new", "review"])
        check("new without --allow-create: refused, its words",
              r[0].get("message") == "--block new is off on this host (needs "
              "dch serve --allow-create)" and len(ran()) == n, r)
        r = raw(port, ["--block", "act", "b", "m"])
        check("...act runs", r[0] == {"exit": 0} and len(ran()) == n + 1, r)
        stop(p)
        real(L, dch, err, wait)
    finally:
        lib.cleanup(L)
    lib.verdict(L)


def real(L, dch, err, wait):
    """The host's own dch, a provider's helper there, the client here."""
    env, benv, check, serve, stop, home = (
        L[k] for k in ("env", "benv", "check", "serve", "stop", "home"))
    r = subprocess.run([DCH, "--block", "types"], env=env,
                       capture_output=True, timeout=20)
    if r.returncode:
        print("  skipped: the end-to-end rows (dch --block types does not "
              "work yet)")
        return
    p, port, log = serve(e=benv)
    h = subprocess.Popen([DCH, "--block", "provide", "rv"], env=env,
                         stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                         stderr=subprocess.DEVNULL)
    got = []

    def tell(o):
        h.stdin.write(json.dumps(o).encode() + b"\n")
        h.stdin.flush()

    def provider():
        for x in h.stdout:
            o = json.loads(x)
            got.append(o)
            if "call" in o:
                tell({"reply": o["call"], "result": o["params"]})
            elif "close" in o:
                tell({"reply": o["close"], "result": True})
    try:
        tell({"v": 1, "hello": {
            "type": "review", "title": "T", "about": "a", "instance": "i1",
            "state": {"s": 1}, "rev": 1, "methods": [
                {"name": "get", "effect": "read"},
                {"name": "send", "effect": "outside"}]}})
        threading.Thread(target=provider, daemon=True).start()
        check("e2e: the block is up", wait(lambda: got and "ready" in got[0]),
              got)
        r = dch(port, "--host", "q", "--block", "list")
        check("e2e: list", r[0] == 0 and [b["id"] for b in json.loads(r[1])[
            "result"]["blocks"]] == ["rv"], r)
        r = dch(port, "--block", "describe", "q:rv")
        check("e2e: describe", r[0] == 0 and json.loads(r[1])["result"][
            "state"] == {"s": 1}, r)
        for v, m in (("call", "get"), ("act", "send")):
            r = dch(port, "--block", v, "q:rv", m, '{"p":"x"}',
                    DCH_SESSION="api")
            c = [o for o in got if o.get("method") == m]
            check("e2e: %s, its caller is remote" % v, r[0] == 0 and
                  json.loads(r[1])["result"] == {"p": "x"} and len(c) == 1 and
                  c[0]["caller"]["remote"] is True and
                  c[0]["caller"]["reader"] == "remote:api" and
                  not c[0]["caller"]["session"], (r, c))
        r = dch(port, "--block", "call", "q:rv", "send")
        check("e2e: call of an outside method: wrong_effect", r[0] == 1 and
              err(r).get("code") == "wrong_effect", r)
        late = threading.Timer(2.5, tell, [{"event": {
            "n": 1, "kind": "k", "at": 1, "data": {}}}])
        late.start()
        r = dch(port, "--block", "wait", "q:rv", DCH_BLOCK_LINK_S="1")
        check("e2e: an event in the third link of a wait", r[0] == 0 and
              [e["n"] for e in json.loads(r[1])["result"]["events"]] == [1],
              r)
        r = dch(port, "--block", "wait", "q:rv", "--since", "1",
                "--instance", "i1", "--timeout", "1")
        check("e2e: nothing more: exit 3", r[0] == 3 and
              err(r).get("code") == "timeout", r)


        def chain():
            """A wait over the host, in links of 2 s."""
            return subprocess.Popen(
                [DCH, "--hosts", "q=127.0.0.1:%d" % port, "--block", "wait",
                 "q:rv", "--since", "1", "--instance", "i1"],
                env=dict(env, DCH_NO_REMOTE="1", DCH_BLOCK_LINK_S="2"),
                stdout=subprocess.PIPE, stderr=subprocess.PIPE)

        def seen(what):
            return L["text"](log).count(what)

        # the old one is stopped between two links when the new one comes:
        # then only its next link can tell them apart
        n, done = seen("ctl --block wait"), seen("ctl done")
        a = chain()
        up = wait(lambda: seen("ctl --block wait") > n)
        a.send_signal(signal.SIGSTOP)
        up = up and wait(lambda: seen("ctl done") > done)
        n = seen("ctl --block wait")
        c = chain()
        up = up and wait(lambda: seen("ctl --block wait") > n)
        time.sleep(0.5)     # into the helper; too short fails nothing
        a.send_signal(signal.SIGCONT)
        if not wait(lambda: a.poll() is not None):
            a.kill()
        o = a.communicate()[0]
        check("e2e: an old wait that goes on after a new one came: "
              "superseded, exit 1", up and a.returncode == 1 and
              err((1, o)).get("code") == "superseded", (up, o))
        n = seen("ctl --block wait")
        check("e2e: ...and the new one goes on over its links",
              wait(lambda: seen("ctl --block wait") > n + 1) and
              c.poll() is None, L["text"](log)[-600:])
        tell({"event": {"n": 2, "kind": "k", "at": 1, "data": {}}})
        if not wait(lambda: c.poll() is not None):
            c.kill()
        o = c.communicate()[0]
        check("e2e: ...and hears the next event", c.returncode == 0 and
              [e["n"] for e in json.loads(o)["result"]["events"]] == [2], o)
        r = dch(port, "--block", "describe", "q:nope")
        check("e2e: no such block", r[0] == 1 and
              err(r).get("code") == "not_found", r)
        r = dch(port, "--block", "close", "q:rv", "--instance", "i1")
        check("e2e: close", r[0] == 0 and
              json.loads(r[1])["result"] == {"closed": True}, r)
    finally:
        h.stdin.close()
        try:
            h.wait(15)
        except subprocess.TimeoutExpired:
            h.kill()
        stop(p)


if __name__ == "__main__":
    main()
