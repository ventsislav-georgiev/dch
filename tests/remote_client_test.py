"""The dch client for remote hosts (#087): -ls, --ls-json/-lj --remote, -a.

A real `dch serve` runs on 127.0.0.1 (DCH_SERVE_TEST_LOOPBACK=1, --bind
127.0.0.1 --port 0, a fake `tailscale` first on PATH), its sessions in their
own socket dir; the client has another, and reaches the server only through
--hosts label=127.0.0.1:port. DCH_NO_REMOTE=1 on the client, so discovery
never runs except in the checks that feed it a stub status and name an
unknown host, or one whois refuses (neither dials anything). Fake servers on loopback play a hostile
peer, a hanging one, a newer protocol and a link that drops.

Covers: remote rows in -ls, -lj and --ls-json with --remote only, and plain
-ls, -lj and --ls-json never connecting; -a host:name shows the screen,
input round-trips, a resize arrives, the detach leaves the session alive;
--host <h> -a <name>; an exact local name wins; an unknown host (and
discovery's peer filter, by its known list, only with BackendState Running);
a discovered host refused unless `tailscale whois` says it is the user's,
untagged; a hostile server's control bytes escaped (C1 and bidi too, in
--ls-json); a hanging host within the time box, then its cached rows marked
stale; a tampered cache (an "at" out of range, a host that is not a label)
shown nowhere, the picker included; a newer major skipped; a dropped link
exits 1 with a message and the terminal restored; a 0x13 then a reset keeps
the 0x13's reason; 0x12 ends the attach with 0; a host whose gate refuses us
(a 0x13 with a code, #094): -a says why and exits 4 (#102), --ls/--ls-json --remote
say why and show none of its cached rows, against a fake and dch serve; a
busy host (#095) is transient: -a says its message and exits 1, --ls/--ls-json
--remote keep its cached rows as stale. #101: --scrollback and
DCH_REPLAY_SCROLLBACK put "scrollback" in the 0x01 (none for 0), and over a
real dch serve the rows reach the terminal. #102: a newer attach to the same
session over a real dch serve ends the older with its "taken" message and
exit 5 (and a fake's 0x13 "taken" the same). #114: each control verb on
host:name (and --host) over a dch serve --allow-create prints and exits
byte for byte as the same verb run there; --cwd; the client's own refusals;
exit 6 for a host without ctl (or create), 7 for a closed port or a cut
link, 4 for a coded 0x13, 1 with the reason for an uncoded one. #157: each
--xray form on srv:<n> (remote_hosts) byte for byte as run on the host,
3.1's value rules checked before anything is sent, exit 6 for a host
without "xray", 4 and 7 as above, and Ctrl-C, SIGTERM or a closed stdout
ending the host's --follow. #158: --xray srv:<n> --requests --json, every
rule of spec 4.3 (requests_checks), with a relay (Proxy) that hides
"ctl-cancel", cuts the link or holds a request. #959: --host srv with --xray
and with --ls-json (host_checks).

Run:  python3 tests/remote_client_test.py        (uses ./dch)
"""
import isolate  # noqa: F401  first (#930)
import errno, glob, json, os, re, select, shutil, signal, socket
import struct, subprocess, sys, tempfile, threading, time
from serve_lib import GROUPS_GOOD, MANAGE_BAD, fake_ts, manage_claude

HERE = os.path.dirname(os.path.abspath(__file__))
# the 300 ms box plus a process start; ASan (DCH_TEST_NO_BUDGET) is slower
BUDGET = 10.0 if os.environ.get("DCH_TEST_NO_BUDGET") else 1.5
DCH = os.path.abspath(os.environ.get("DCH", os.path.join(HERE, "..", "dch")))

OWNER = {"Self": {"ID": "1001", "UserID": 42, "Tags": []},
         "User": {"42": {"LoginName": "me@example.com"}}}
WHOIS = {"UserProfile": {"ID": 42, "LoginName": "me@example.com"},
         "Node": {"ID": 2002, "StableID": "2002", "Tags": []}}
# discovery's input: only "mybox" is the user's, online and untagged. None
# is ever dialled: the checks name an unknown host, or one whois refuses
# before any connect. mybox's address is in 100.115.92.0/23, which
# Tailscale never assigns (ChromeOS reserves it), should one ever be.
PEERS = dict(OWNER, BackendState="Running", Peer={
    "k1": {"DNSName": "mybox.tail1.ts.net.", "HostName": "MyBox",
           "UserID": 42, "Online": True, "TailscaleIPs": ["100.115.92.1"]},
    "k2": {"DNSName": "theirs.tail1.ts.net.", "UserID": 7, "Online": True,
           "TailscaleIPs": ["100.64.9.2"]},
    "k3": {"DNSName": "server.tail1.ts.net.", "UserID": 42, "Online": True,
           "Tags": ["tag:server"], "TailscaleIPs": ["100.64.9.3"]},
    "k4": {"DNSName": "sleepy.tail1.ts.net.", "UserID": 42,
           "Online": False, "TailscaleIPs": ["100.64.9.4"]},
    "k5": {"DNSName": "noip.tail1.ts.net.", "UserID": 42, "Online": True,
           "TailscaleIPs": ["8.8.8.8"]}})


# dch -a's exit codes (#102): 0 detached/ended, 1 lost/down/busy (retry ok)
REFUSED_EXIT, TAKEN_EXIT = 4, 5
TAKEN = {"code": "taken", "message": "another client attached to this "
         "session"}
REFUSAL = {"code": "not_owner",
           "message": "this host serves only its owner's devices"}
# the one transient code (#095): try again later, not a refusal
BUSY = {"code": "busy",
        "message": "this host is at its connection limit: try again shortly"}


def read_clock_at(want, got, secs):
    """want, got: lines (str or bytes) of two runs. A live shell's screen
    rows carry the clock at read time as their "at" (dch.c ring_screen:
    time(NULL)), so a run a second later says a second later. got's mention
    "at" takes want's where it is later by 0 to secs (the seconds between
    the runs), never earlier; every other byte still has to match. A
    --search object's hits (#297) and its first/latest each take want's "at"
    the same way."""
    if len(want) != len(got):
        return got
    out = []
    for w, g in zip(want, got):
        b = isinstance(w, bytes)
        p = MENTION_AT[b]
        mw, mg = p.search(w), p.search(g)
        if mw and mg and 0 <= int(mg[2]) - int(mw[2]) <= secs:
            g = g[:mg.start(2)] + mw[2] + g[mg.end(2):]
        hw = list(HIT_AT[b].finditer(w)) if (b'"hits":[' if b else
                                             '"hits":[') in w else []
        hg = list(HIT_AT[b].finditer(g))
        if hw and len(hw) == len(hg):
            for x, y in reversed(list(zip(hw, hg))):
                if 0 <= int(y[1]) - int(x[1]) <= secs:
                    g = g[:y.start(1)] + x[1] + g[y.end(1):]
        for p in (FIRST_AT[b], LATEST_AT[b]):
            x, y = p.search(w), p.search(g)
            if x and y and 0 <= int(y[1]) - int(x[1]) <= secs:
                g = g[:y.start(1)] + x[1] + g[y.end(1):]
        out.append(g)
    return out


MENTION_AT = {False: re.compile(r'("mention":\{.*?"at":)(\d+)'),
              True: re.compile(rb'("mention":\{.*?"at":)(\d+)')}
FIRST_AT = {False: re.compile(r'"first":\{[^{}]*?"at":(\d+)'),
            True: re.compile(rb'"first":\{[^{}]*?"at":(\d+)')}
LATEST_AT = {False: re.compile(r'"latest":\{[^{}]*?"at":(\d+)'),
             True: re.compile(rb'"latest":\{[^{}]*?"at":(\d+)')}
HIT_AT = {False: re.compile(r'"at":(\d+),"who"'),
          True: re.compile(rb'"at":(\d+),"who"')}


# what Fake's "ctllist" answers a ctl with, and an exit 3
LIST = '[{"name":"h1","shells":1,"subagents":2}]\n'


def frame(t, payload=b""):
    if isinstance(payload, (dict, list)):
        payload = json.dumps(payload).encode()
    return struct.pack(">BI", t, len(payload)) + payload


class Fake:
    """A remote-frames server on loopback that answers as `mode` says."""

    def __init__(self, mode, rows=None, proto="1.0", ops=None):
        self.mode, self.rows, self.proto = mode, rows or [], proto
        self.ops = ops
        self.sock = socket.socket()
        self.sock.bind(("127.0.0.1", 0))
        self.sock.listen(16)
        self.port = self.sock.getsockname()[1]
        self.conns = []
        self.attached = threading.Event()
        self.bodies = []  # each 0x01's payload: the name it attaches
        self.seen = []  # each frame: (type, payload)
        # what answers a 0x2f: bytes (b"": it closes), or a list of them,
        # one each 0.1 s
        self.groups = None
        self.first = b""  # what comes ahead of a list
        self.says = b""  # what answers a ctl, ahead of the mode's (#975)
        threading.Thread(target=self.loop, daemon=True).start()

    def loop(self):
        while True:
            try:
                c, _ = self.sock.accept()
            except OSError:
                return
            self.conns.append(c)
            if self.mode != "hang":
                threading.Thread(target=self.serve, args=(c,),
                                 daemon=True).start()

    def serve(self, c):
        buf = b""
        try:
            if self.mode in ("refuse", "busy"):
                # dch serve's gate (#094) or its limits (#095): one 0x13
                # with a code before a byte is read, the FIN, then read off
                # what the client sent
                c.sendall(frame(0x13, REFUSAL if self.mode == "refuse"
                                else BUSY))
                c.shutdown(socket.SHUT_WR)
                while c.recv(65536):
                    pass
                return
            while True:
                d = c.recv(65536)
                if not d:
                    return
                buf += d
                while len(buf) >= 5:
                    t, n = struct.unpack(">BI", buf[:5])
                    if len(buf) < 5 + n:
                        break
                    body, buf = buf[5:5 + n], buf[5 + n:]
                    self.seen.append((t, body))
                    if t == 0x08:
                        hello = {"proto": self.proto, "server": "fake"}
                        if self.ops is not None:
                            hello["ops"] = self.ops
                        c.sendall(frame(0x18, hello))
                    elif t == 0x30:
                        # a ctl (#114): what the mode says, then the FIN
                        self.bodies.append(body)
                        c.sendall(self.says or {
                            "ctlcoded": frame(0x13, REFUSAL),
                            "ctlerr": frame(0x13, {"message": "nope-why"}),
                            "ctlcut": frame(0x31, b"part\n")
                            + frame(0x32, b"err\n")
                            + frame(0x33, {"exit": 2, "why": "cap"}),
                            # #129: 60 bytes, 240 escaped: past why[100]
                            "ctlwhy": frame(0x33, {"exit": 2,
                                                   "why": "\x01" * 60}),
                            "ctldrop": frame(0x31, b"half"),
                            # #130: a why or a 0x33 we cannot read
                            "ctlwhylong": frame(0x33, {"exit": 2,
                                                       "why": "\x01" * 64}),
                            "ctlwhynul": frame(0x33, {"exit": 2,
                                                      "why": "a\x00b"}),
                            "ctlwhynum": frame(0x33, {"exit": 2, "why": 7}),
                            "ctlbig": frame(0x33, {"exit": 2,
                                                   "why": "\x1b" * 100}),
                            # #297: an older dch serve's allowlist
                            "ctlold": frame(0x13, {
                                "message": "--search is not allowed with "
                                           "--xray"}),
                            # #319: one before --tasks
                            "ctloldtasks": frame(0x13, {
                                "message": "--tasks is not allowed with "
                                           "--xray"}),
                            # #322: one that predates --memory
                            "ctloldmem": frame(0x13, {
                                "message": "--memory is not allowed with "
                                           "--xray"}),
                            # #959: a host's --ls-json; one before a bare verb
                            "ctllist": frame(0x31, LIST.encode())
                            + frame(0x33, {"exit": 3}),
                            "ctlbare": frame(0x13, {
                                "message": "a ctl request takes a verb and "
                                           "a session name"}),
                        }[self.mode])
                        c.shutdown(socket.SHUT_WR)
                    elif t == 0x03:
                        c.sendall(self.first + frame(0x11, self.rows))
                    elif t == 0x2f and self.groups is not None:  # #954
                        for g in (self.groups if isinstance(
                                self.groups, list) else [self.groups]):
                            c.sendall(g)
                            time.sleep(0.1 if g is not self.groups else 0)
                        if not self.groups:
                            c.shutdown(socket.SHUT_WR)
                    elif t == 0x01:
                        self.bodies.append(body)
                        self.attached.set()
                        c.sendall(frame(0x10, b"FAKE-SCREEN\r\n"))
                        if self.mode == "drop":
                            time.sleep(0.3)
                            c.close()
                            return
                        if self.mode == "exit":
                            time.sleep(0.3)
                            c.sendall(frame(0x12, {"code": 0}))
                            c.shutdown(socket.SHUT_WR)
                            return
                        if self.mode == "taken":
                            time.sleep(0.3)
                            c.sendall(frame(0x13, TAKEN))
                            c.shutdown(socket.SHUT_WR)
                            while c.recv(65536):
                                pass
                            return
                        if self.mode == "errrst":
                            c.sendall(frame(0x13, {"message": "bye-why"}))
                            time.sleep(0.3)
                            c.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER,
                                         struct.pack("ii", 1, 0))
                            c.close()
                            return
        except OSError:
            return

    def close(self):
        # on Linux a close alone leaves the accept() that waits one more
        # connection; macOS has no shutdown of a listener (ENOTCONN)
        try:
            self.sock.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
        self.sock.close()
        for c in self.conns:
            try:
                c.close()
            except OSError:
                pass


# dch's exits for a control verb on a remote host (#114): 0-3 the remote
# dch's own, 1 refused (uncoded) or a bad request, 4 refused (coded), 6 the
# host lacks the op, 7 unreachable
UNSUPPORTED_EXIT, UNREACHABLE_EXIT = 6, 7


def ctl_checks(dch, check, senv, cenv, serve_at, procs, fakes, tmp, hosts):

    """#114: each control verb on srv (a dch serve with --allow-create)
    prints and exits exactly as the same verb run there locally: the local
    one on session ctl-qa, the remote one on ctl-qb, read as ctl-qb."""
    slog = os.path.join(tmp, "serve-ctl.log")
    port = serve_at(slog, "--allow-create")
    check("a dch serve --allow-create for the control verbs",
          port is not None)
    if port is None:
        return
    H = ["--hosts", "srv=127.0.0.1:%d" % port]
    wd = os.path.join(tmp, "wd")
    os.makedirs(wd)

    def same(label, *args, a="ctl-qa", b="ctl-qb", settle=0):
        loc = dch(senv, *[x.replace("@", a) for x in args])
        time.sleep(settle)
        # a verb with no name (--history) is remote by --host alone
        rem = dch(cenv, *H, *([] if "@" in args else ["--host", "srv"]),
                  *[x.replace("@", "srv:" + b) for x in args])
        got = (rem.stdout, rem.stderr, rem.returncode)
        want = (loc.stdout.replace(a, b), loc.stderr.replace(a, b),
                loc.returncode)
        check("ctl %s: byte for byte the local verb's (exit %d)"
              % (label, loc.returncode), got == want, (want, got))
        return rem

    spawn = ["--spawn", "@", "--size", "20x2", "--cwd", wd, "--",
             "/bin/sh", "-c", "pwd >> wd.txt; exec /bin/cat"]
    same("--spawn --cwd", *spawn)
    end, got = time.time() + 15, []
    while len(got) < 2 and time.time() < end:   # the shells write it
        time.sleep(0.1)
        if os.path.exists(os.path.join(wd, "wd.txt")):
            with open(os.path.join(wd, "wd.txt")) as f:
                got = f.read().split()
    check("--cwd: both sessions started in it",
          got == [os.path.realpath(wd)] * 2, got)
    same("--send -- text", "--send", "@", "--", "say", "-f", "--config")
    same("--run", "--run", "@", "printf", "x")
    same("--keys", "--keys", "@", "Enter", "Tab")
    same("--keys with a bad key", "--keys", "@", "C-a")
    time.sleep(0.5)
    same("--read", "--read", "@")
    same("--read --ansi --cursor", "--read", "@", "--ansi", "--cursor")
    same("--read --recent 5", "--read", "@", "--recent", "5")
    same("--read --recent --cursor (dch refuses)", "--read", "@",
         "--recent", "--cursor")
    # "working" lasts a moment past the last output: both idle before the pair
    for _ in range(100):
        if (dch(senv, "--status", "ctl-qa").stdout,
                dch(senv, "--status", "ctl-qb").stdout) == ("idle\n",) * 2:
            break
        time.sleep(0.1)
    same("--status", "--status", "@")
    same("-m", "-m", "@", "nick")
    same("--pin --json", "--pin", "@", "--json")
    same("--unpin --json", "--unpin", "@", "--json")
    same("--say --json --", "--say", "@", "--json", "--", "hello")
    same("-d", "-d", "@")
    same("--history --json", "--history", "--json")
    same("--status of no session", "--status", "@", a="nx", b="nx")
    same("--stop --json", "--stop", "@", "--json")
    same("-k of a stopped session", "-k", "@")
    same("--forget --json", "--forget", "@", "--json")
    same("--revive of no session", "--revive", "@", "--json", a="nx", b="nx")
    rem = dch(cenv, "--host", "srv", *H, "--status", "ctl-qb")
    check("--host srv --status <name>: the unambiguous form",
          rem.returncode == 1 and rem.stderr == "no session: ctl-qb\n", rem)

    # --follow: frames as they come, the exit when the session ends. The
    # children end on a go file after both follows started: a fixed sleep
    # could end fa before a loaded runner (ASan) got its follow attached.
    go = os.path.join(tmp, "follow.go")
    for n in ("fa", "fb"):
        dch(senv, "--spawn", n, "--size", "20x2", "--", "/bin/sh", "-c",
            "while [ ! -e '%s' ]; do sleep 0.05; done" % go)
    pl = subprocess.Popen([DCH, "--follow", "fa"], env=senv,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                          stdin=subprocess.DEVNULL)
    pr = subprocess.Popen([DCH] + H + ["--follow", "srv:fb"], env=cenv,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                          stdin=subprocess.DEVNULL)
    mirror = dch(cenv, "--build").stdout.strip() == "full"
    # both attached = each printed its first frame (a lite build prints none
    # and its --follow exits by itself, rc 3: wait for that instead). What is
    # read is kept for the compare.
    pre = {}
    for p_ in (pl, pr):
        pre[p_] = b""
        if mirror:
            end = time.time() + 20
            while b"dch-frame" not in pre[p_] and time.time() < end:
                if not select.select([p_.stdout], [], [], 0.5)[0]:
                    continue
                c = os.read(p_.stdout.fileno(), 65536)
                if not c:
                    break
                pre[p_] += c
    if not mirror:
        for p_ in (pl, pr):
            try:
                p_.wait(20)
            except subprocess.TimeoutExpired:
                pass
    open(go, "w").close()
    lo, le = pl.communicate(timeout=20)
    ro, re_ = pr.communicate(timeout=20)
    lo, ro = pre[pl] + lo, pre[pr] + ro
    check("ctl --follow: the local verb's frames, its exit at the end",
          (ro, re_, pr.returncode) == (lo, le, pl.returncode)
          and (not mirror or (pr.returncode == 0
                              and ro.startswith(b"dch-frame"))),
          ((lo, le, pl.returncode), (ro, re_, pr.returncode)))

    # a reader that closes our stdout ends a remote --follow with 0
    dch(senv, "--spawn", "fc", "--size", "20x2", "--", "/bin/cat")
    if mirror:
        pr = subprocess.Popen([DCH] + H + ["--follow", "srv:fc"], env=cenv,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                              stdin=subprocess.DEVNULL)
        first = pr.stdout.read(9)
        pr.stdout.close()
        dch(senv, "--send", "fc", "--", "more")
        try:
            rc = pr.wait(10)
        except subprocess.TimeoutExpired:
            pr.kill()
            rc = pr.wait()
        check("ctl --follow into a closed pipe: exit 0, as the local one",
              first == b"dch-frame" and rc == 0, (first, rc))
        # #118: Ctrl-C cancels it on the host (a 0x34), then dies of SIGINT
        pr = subprocess.Popen([DCH] + H + ["--follow", "srv:fc"], env=cenv,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                              stdin=subprocess.DEVNULL)
        first = pr.stdout.read(9)
        pr.send_signal(signal.SIGINT)
        try:
            _, err = pr.communicate(timeout=10)
        except subprocess.TimeoutExpired:
            pr.kill()
            _, err = pr.communicate()
        with open(slog) as f:
            cut = f.read().count("ctl cut short: cancel")
        check("ctl --follow, SIGINT: a 0x34 each (closed pipe too), "
              "then the signal's death, quietly",
              first == b"dch-frame" and pr.returncode == -signal.SIGINT
              and err == b"" and cut == 2, (first, pr.returncode, err, cut))
    dch(senv, "-k", "fc")

    # what the client refuses itself, and what the host refuses
    r = dch(cenv, *H, "--read", "srv:ctl-qa", "-f")
    check("off the allowlist: refused here, exit 1", r.returncode == 1
          and r.stderr == "dch: can't run on a remote host: -f is not "
          "allowed\n", r)
    # #466: --revive's --env/--unset are local only: refused here, exit 2,
    # no ctl --revive in the host's log
    with open(slog) as f:
        n0 = f.read().count(" ctl --revive ")
    for a in (["--env", "K=V"], ["--unset", "K"]):
        r = dch(cenv, *H, "--revive", "srv:ctl-qa", *a)
        check("--revive %s on a host: local only, exit 2" % a[0],
              r.returncode == 2 and r.stderr == "dch: --env and --unset with "
              "--revive are local only\n", r)
    r = dch(cenv, *H, "--host", "srv", "--revive", "--all", "--env", "K=V")
    check("--revive --all --env --host: local only, exit 2",
          r.returncode == 2 and "local only" in r.stderr, r)
    with open(slog) as f:
        check("...none of them reached the host",
              f.read().count(" ctl --revive ") == n0)
    # #120: --xray is argv[1] only, so after --hosts it is never sent;
    # dch --xray srv:<n> goes to the host (#157, xray_checks)
    r = dch(cenv, *H, "--xray", "srv:ctl-qa")
    check("--xray is no control verb here", r.returncode == 2
          and "--xray comes first" in r.stderr, r)
    r = dch(cenv, *H, "--read", "srv:ctl-qa", "--cwd", "/")
    check("--cwd with a verb but --spawn: a usage error", r.returncode == 1
          and "--cwd only works with --spawn" in r.stderr, r)
    r = dch(cenv, *H, "--cwd", "/nonexistent-dch-114", "--spawn", "srv:cz",
            "--", "/bin/cat")
    check("the host refusing the request: dch: srv: why, exit 1",
          r.returncode == 1 and r.stderr == "dch: srv: no such directory\n",
          r)
    r = dch(cenv, "--cwd", "/nonexistent-dch-114", "--spawn", "lz", "--",
            "/bin/cat")
    check("--cwd for a local --spawn must be a directory",
          r.returncode == 1 and "no such directory" in r.stderr, r)
    r = dch(cenv, *H, "--read", "srv:ctl-qa", "nope:cb")
    check("names on two hosts: refused", r.returncode == 1, r)
    r = dch(cenv, "--hosts", hosts, "--spawn", "srv:cz", "--", "/bin/cat")
    check("--spawn on a host without --allow-create: exit %d"
          % UNSUPPORTED_EXIT, r.returncode == UNSUPPORTED_EXIT
          and r.stderr == "dch: srv: does not support --spawn (needs dch "
          "serve --allow-create)\n", r)
    # #723: a host with create but before create_group: nothing sent
    pre = Fake("list", ops=["create", "ctl", "ctl-cancel", "watch", "xray"])
    fakes.append(pre)
    r = dch(cenv, "--hosts", "q=127.0.0.1:%d" % pre.port, "--spawn", "q:cg",
            "--group", "Ops", "--", "/bin/cat")
    check("#723: --spawn --group on a host whose hello lacks create_group: "
          "exit %d" % UNSUPPORTED_EXIT, r.returncode == UNSUPPORTED_EXIT
          and r.stderr == "dch: q: does not support --group (needs dch "
          "serve 1.202.0+)\n" and not pre.bodies, r)
    old = Fake("list", proto="1.0")
    fakes.append(old)
    r = dch(cenv, "--hosts", "q=127.0.0.1:%d" % old.port, "--read", "q:x")
    check("a host whose hello lacks ctl: exit %d" % UNSUPPORTED_EXIT,
          r.returncode == UNSUPPORTED_EXIT and r.stderr == "dch: q: does "
          "not support --read (needs dch serve 1.41+)\n" and not old.bodies,
          r)
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    dead = s.getsockname()[1]
    s.close()
    r = dch(cenv, "--hosts", "q=127.0.0.1:%d" % dead, "--status", "q:x")
    check("a closed port: unreachable, exit %d" % UNREACHABLE_EXIT,
          r.returncode == UNREACHABLE_EXIT
          and r.stderr.startswith("dch: q: unreachable: "), r)
    UNREADABLE = "dch: q: --status stopped by the host (unreadable)"
    for mode, want, err in (
            ("refuse", REFUSED_EXIT, "dch: q refused: " + REFUSAL["message"]),
            ("ctlcoded", REFUSED_EXIT,
             "dch: q refused: " + REFUSAL["message"]),
            ("ctlerr", 1, "dch: q: nope-why"),
            ("ctldrop", UNREACHABLE_EXIT,
             "dch: q: unreachable: the connection was lost"),
            ("ctlcut", 2, "err\ndch: q: --status stopped by the host (cap)"),
            ("ctlwhy", 2, "dch: q: --status stopped by the host (%s)"
             % ("\\x01" * 23)),
            ("ctlwhylong", 2, UNREADABLE),
            ("ctlwhynul", 2, UNREADABLE),
            ("ctlwhynum", 2, UNREADABLE),
            ("ctlbig", 1, UNREADABLE)):
        f = Fake(mode, ops=["ctl", "watch"])
        fakes.append(f)
        r = dch(cenv, "--hosts", "q=127.0.0.1:%d" % f.port, "--status",
                "q:x")
        check("a host that answers %s: exit %d" % (mode, want),
              r.returncode == want and r.stderr == err + "\n"
              and not re.search(r"[\x00-\x09\x0b-\x1f\x7f]", r.stderr)
              and r.stdout == {"ctlcut": "part\n",
                               "ctldrop": "half"}.get(mode, ""), r)
    body = json.loads(f.bodies[-1])
    check("the 0x30 is the argv as typed, the host: off",
          body == {"argv": ["--status", "x"]}, body)
    dch(senv, "-k", "ctl-qa")
    dch(senv, "-k", "ctl-qb")


def xray_checks(dch, check, senv, cenv, port, fakes, tmp, slog):
    """#157 (spec #832 4.1-4.2, 9.5 Remote): every --xray form on srv:<n>
    goes over ctl to srv's dch serve (no --allow-create) and prints and
    exits exactly as the same argv run there; 3.1's value rules are checked
    here first, nothing sent; a host without "xray" in its ops is exit 6
    with nothing sent, a refusal 4, an unreachable host 7; Ctrl-C, SIGTERM
    and a closed stdout end the host's dch. dch --xray takes no --hosts
    (argv[1] only), so the client names srv in remote_hosts."""
    def side(hosts):
        cfg = os.path.join(tmp, "xcfg-%d" % len(fakes))
        with open(cfg, "w") as f:
            f.write("remote_hosts = %s\n" % hosts)
        e = dict(cenv, DCH_CONFIG=cfg)
        e.pop("DCH_NO_REMOTE", None)
        return e

    xenv = side("srv=127.0.0.1:%d" % port)
    elapsed = re.compile(r'"elapsed_ms":\d+')

    def ctls():
        with open(slog) as f:
            return f.read().count(" ctl --xray ")

    def same(label, *args, n="xr1", mask=False):
        """args with "@" for the name: n there, srv:n here."""
        # 1 s slack: the host's "at" is time(NULL), on glibc the coarse
        # clock, a tick behind time.time(), so it can read t0 - 1
        t0 = int(time.time()) - 1
        loc = dch(senv, "--xray", *[n if a == "@" else a for a in args])
        rem = dch(xenv, "--xray", *["srv:" + n if a == "@" else a
                                    for a in args])
        secs = int(time.time()) - t0
        got = (rem.stdout, rem.stderr, rem.returncode)
        want = (loc.stdout, loc.stderr, loc.returncode)
        if mask:
            # progress lines are timing (one per 250 ms of scan), as in
            # xray_golden.py: under load one run crosses 250 ms, the other not
            got, want = [("".join(x for x in elapsed.sub(
                              '"elapsed_ms":0', o).splitlines(True)
                              if not x.startswith('{"schema":1,"progress":')),)
                         + g[1:] for o, g in ((got[0], got), (want[0], want))]
            got = ("".join(read_clock_at(want[0].splitlines(True),
                                         got[0].splitlines(True), secs)),
                   ) + got[1:]
        check("xray %s: byte for byte the host's own run (exit %d)"
              % (label, loc.returncode), got == want, (want, got))

    dch(senv, "--spawn", "xr1", "--size", "60x6", "--", "/bin/sh")
    dch(senv, "--send", "xr1", "--", "echo see #831 and o/r#7")
    time.sleep(0.8)
    n0 = ctls()
    same("--json", "@", "--json")
    same("--json, flags first", "--json", "@")
    same("--ref --scope session", "@", "--ref", "#831", "--scope",
         "session", "--json", mask=True)
    same("--ref --full --budget-ms", "--json", "--full", "--ref", "o/r#7",
         "@", "--budget-ms", "50", "--scope", "session", mask=True)
    same("--ref --scope project", "@", "--ref", "#831", "--scope",
         "project", "--json", mask=True)
    same("--ref --scope all", "@", "--ref", "#831", "--scope", "all",
         "--json", mask=True)
    same("--chapter", "@", "--chapter", "s1", "--json")
    loc = dch(senv, "--xray", "xr1", "--search", "SEE #831", "--json")
    # lite: a shell has no corpus
    lite = dch(cenv, "--build").stdout.strip() != "full"
    check("xray --search on a shell on the host: the command and its row",
          (loc.returncode, loc.stderr) == (1, "dch: no x-ray corpus\n")
          if lite else
          loc.returncode == 0 and len(json.loads(loc.stdout)["hits"]) >= 1,
          (loc.stdout, loc.stderr))
    same("--search on a shell", "@", "--search", "SEE #831", "--json",
         mask=True)
    same("--clear", "@", "--clear", "--json")
    same("a Claude session UUID", "@", "--json",
         n="9f9f9f9f-0000-4000-8000-000000000000")
    same("a <file>.json record name", "@", "--json", n="nosuch.json")
    same("no such session", "@", "--json", n="xr-nope")
    check("xray: each remote form ran one ctl on the host",
          ctls() - n0 == 12, ctls() - n0)

    # #168: forms that answer with content on the host, not only errors.
    # The host's store gets History Claude sessions: xrs0 and xrs1 in one
    # project dir (a real dir on this host, with a file to resolve), xrs2
    # in another. srv:<n> must print exactly what the host prints.
    cfg = os.path.join(senv["HOME"], ".claude")
    sockdir = os.path.join(senv["XDG_RUNTIME_DIR"], "dch-%d" % os.getuid())
    hdir = os.path.join(senv["XDG_STATE_HOME"], "dch", "sessions",
                        sockdir.replace("/", "-"))
    os.makedirs(hdir, exist_ok=True)
    proj = os.path.join(tmp, "xproj")
    os.makedirs(os.path.join(proj, "src"))
    with open(os.path.join(proj, "src", "w.c"), "w") as f:
        f.write("".join("line %d\n" % k for k in range(1, 41)))

    def hist(k, cwd, prompts):
        sid = "33333333-4444-4555-8666-%012d" % k
        pdir = os.path.join(cfg, "projects", cwd.replace("/", "-"))
        os.makedirs(pdir, exist_ok=True)
        with open(os.path.join(pdir, sid + ".jsonl"), "w") as f:
            for t in prompts:   # a reply after each: one chapter a prompt
                f.write(json.dumps({"type": "user", "cwd": cwd,
                                    "message": {"content": t}}) + "\n")
                f.write(json.dumps({"type": "assistant", "message": {
                    "content": [{"type": "text", "text": "done"}]}}) + "\n")
        with open(os.path.join(hdir, "xrs%d.json" % k), "w") as f:
            f.write(json.dumps({
                "name": "xrs%d" % k, "cwd": cwd, "end": "exited",
                "argv": ["claude"], "started": 1794299400,
                "updated": 1794300000 + k, "ended": 1794300000 + k,
                "sock_dir": sockdir,
                "agent": {"session_id": sid, "cwd": cwd,
                          "config_dir": cfg}}) + "\n")

    hist(0, proj, ["fix #931 in src/w.c:20", "then o/r#7"])
    hist(1, proj, ["older #931"])
    hist(2, "/home/demo/elsewhere", ["far #931"])
    loc = dch(senv, "--xray", "xrs0", "--json")
    o = json.loads(loc.stdout) if loc.returncode == 0 else {}
    anchors = [c["anchor"] for c in o.get("chapters", [])]
    check("xray parity setup: xrs0 has two chapters on the host",
          len(anchors) == 2, (loc.returncode, loc.stdout, loc.stderr))
    # #296: the chapters' responses pass through as the host wrote them
    check("xray parity setup: xrs0's chapters carry their response",
          [c.get("response") for c in o.get("chapters", [])] ==
          ["done", "done"], o)
    same("--json, the chapters' responses", "@", "--json", n="xrs0")

    # #978: a message told to a live Claude there, and the reply Claude
    # gives in the running turn: srv:<n> as the host's own answer, its
    # --follow the same deltas
    bindir = os.path.join(tmp, "tellbin")
    tproj = os.path.join(tmp, "tellproj")
    for d in (bindir, tproj, os.path.join(tmp, "tellfake")):
        os.makedirs(d)
    shutil.copy(os.path.join(os.path.dirname(os.path.abspath(__file__)),
                             "fake_claude.py"), os.path.join(bindir, "claude"))
    os.chmod(os.path.join(bindir, "claude"), 0o755)
    sdir = os.path.join(cfg, "sessions")
    old = set(os.listdir(sdir)) if os.path.isdir(sdir) else set()
    dch(dict(senv, FAKE_CLAUDE_DIR=os.path.join(tmp, "tellfake"),
             PATH=bindir + ":" + senv["PATH"]),
        "--spawn", "xrt", "--size", "80x24", "--cwd", tproj, "claude")
    rec, end = [], time.time() + 10
    while not rec and time.time() < end:
        time.sleep(0.1)
        rec = [f for f in (os.listdir(sdir) if os.path.isdir(sdir) else [])
               if f.endswith(".json") and f not in old]
    check("xray tell setup: a live fake Claude on the host", rec, rec)
    if rec:
        with open(os.path.join(sdir, rec[0])) as f:
            sid = json.load(f)["sessionId"]
        pdir = os.path.join(cfg, "projects", "".join(
            c if c.isascii() and c.isalnum() else "-" for c in tproj))
        os.makedirs(pdir, exist_ok=True)

        def add(*recs):
            with open(os.path.join(pdir, sid + ".jsonl"), "a") as f:
                f.write("".join(json.dumps(r) + "\n" for r in recs))

        def step(i, *blocks):
            return [{"type": "assistant", "message": {
                "stop_reason": "tool_use", "content": [*blocks, {
                    "type": "tool_use", "id": i, "name": "Bash",
                    "input": {"command": "true"}}]}},
                    {"type": "user", "message": {"content": [{
                        "type": "tool_result", "tool_use_id": i,
                        "content": "ok"}]}}]

        body = "note message r1 from the operator. Text: how is it going"
        add({"type": "user", "cwd": tproj, "message": {"content": "go"}},
            *step("t1"))
        got = {}
        ps = [subprocess.Popen([DCH, "--xray", n, "--follow", "--json"],
                               env=e, stdout=subprocess.PIPE,
                               stderr=subprocess.PIPE,
                               stdin=subprocess.DEVNULL)
              for n, e in (("xrt", senv), ("srv:xrt", xenv))]

        def drain(k):
            for x in ps[k].stdout:
                got.setdefault(k, []).append(x)

        ths = [threading.Thread(target=drain, args=(k,), daemon=True)
               for k in (0, 1)]
        for th in ths:
            th.start()

        def both(what):
            end = time.time() + 10
            while time.time() < end and not all(
                    any(what in x for x in got.get(k, [])) for k in (0, 1)):
                time.sleep(0.05)

        both(b'"snapshot":')
        add({"type": "attachment", "attachment": {
            "type": "queued_command", "commandMode": "prompt", "prompt": body,
            "origin": {"kind": "peer", "from": "uds:/x", "msg_id": "m",
                       "name": "operator (dch tell)", "body": body}}})
        both(b'"tell":')
        add(*step("t2", {"type": "text", "text": "Halfway there."}))
        both(b'"reply":')
        for p, th in zip(ps, ths):
            p.terminate()
            p.wait(10)
            th.join(5)
        told = [[(c["tell"], c["title"], c.get("reply")) for c in (
                 json.loads(x).get("chapter", {}) for x in got.get(k, []))
                 if "tell" in c] for k in (0, 1)]
        m = ({"id": "r1", "kind": "note"}, "how is it going")
        check("xray --follow, a told message and its reply in a running "
              "turn: the host's own chapters",
              all(t and t[0] == m + (None,) and
                  t[-1] == m + ("Halfway there.",) for t in told), (told, got))
        same("--json, a told message and its reply", "@", "--json", n="xrt")
        r = dch(xenv, "--xray", "srv:xrt", "--json")
        check("xray srv:<n> --json: tell and reply on the message's chapter",
              [(c["tell"]["id"], c.get("reply")) for c in
               json.loads(r.stdout or "{}").get("chapters", [])
               if "tell" in c] == [("r1", "Halfway there.")], r.stdout)
    dch(senv, "-k", "xrt")
    n0 = ctls()
    for a in anchors:
        loc = dch(senv, "--xray", "xrs0", "--chapter", a, "--json")
        check("xray --chapter %s on the host: its entries" % a,
              loc.returncode == 0 and '"entries":[{"role":"user"'
              in loc.stdout, loc)
        same("--chapter <a real anchor>", "@", "--chapter", a, "--json",
             n="xrs0")
    loc = dch(senv, "--xray", "xrs0", "--ref", "#931", "--scope", "all",
              "--full", "--json")
    tal = [json.loads(l)["tally"]["session"] for l in loc.stdout.splitlines()
           if '"tally"' in l]
    check("xray --ref --scope all on the host: xrs0, its project, then the "
          "other dir", loc.returncode == 0 and tal == ["xrs0", "xrs1", "xrs2"],
          (tal, loc.stderr))
    same("--ref --scope all --full, other sessions' transcripts", "@",
         "--ref", "#931", "--scope", "all", "--full", "--json", n="xrs0",
         mask=True)
    same("--ref --scope all, light", "@", "--ref", "#931", "--scope", "all",
         "--json", n="xrs0", mask=True)
    # a dash-led anchor is --chapter's value on the host, never a flag
    # #297: --search over the host's transcript, its hits newest first
    loc = dch(senv, "--xray", "xrs0", "--search", "#931", "--json")
    o = json.loads(loc.stdout) if loc.returncode == 0 else {}
    check("xray --search on the host: the prompt's hit, under its chapter",
          [(h["who"], h["snippet"], h["chapter"]) for h in
           o.get("hits", [])] == [("user", "fix #931 in src/w.c:20",
                                   anchors[0] if anchors else None)],
          (loc.stdout, loc.stderr))
    same("--search on a Claude session", "@", "--search", "#931", "--json",
         n="xrs0")
    same("--search, nothing found", "@", "--json", "--search", "absent",
         n="xrs0")
    for a in ("-f", "--config", "--json"):
        loc = dch(senv, "--xray", "xrs0", "--chapter", a, "--json")
        check("xray --chapter %s on the host: read as the anchor (chapter "
              "gone)" % a, loc.returncode == 1 and
              loc.stderr == "dch: chapter gone\n", loc)
        same("--chapter %s (a dash-led anchor)" % a, "@", "--chapter", a,
             "--json", n="xrs0")
    # --ref --full resolves a file on the host: its resolved line, first
    loc = dch(senv, "--xray", "xrs0", "--ref", "src/w.c:20", "--scope",
              "session", "--full", "--json")
    rv = [json.loads(l)["resolved"] for l in loc.stdout.splitlines()
          if '"resolved"' in l]
    check("xray --ref <file> --full on the host: a resolved line, ok, "
          "first 14", loc.returncode == 0 and len(rv) == 1 and
          rv[0]["kind"] == "file" and rv[0]["state"] == "ok" and
          rv[0].get("first") == 14 and rv[0]["lines"][6] == "line 20",
          (rv, loc.stderr))
    same("--ref <file> --full, the resolved line", "@", "--ref",
         "src/w.c:20", "--scope", "session", "--full", "--json", n="xrs0",
         mask=True)
    # #176: at --scope all the resolved line follows xrs0's own tally,
    # before the other sessions' lines; srv:xrs0 carries the same order
    loc = dch(senv, "--xray", "xrs0", "--ref", "src/w.c:20", "--scope",
              "all", "--full", "--json")
    seq = [k for l in loc.stdout.splitlines() for k in
           (json.loads(l),) if "progress" not in k]
    seq = ["resolved" if "resolved" in k else "done" if "done" in k else
           k["tally"]["session"] if "tally" in k else list(k)[1]
           for k in seq]
    check("xray --ref <file> --scope all --full on the host: resolved right "
          "after xrs0's tally, before xrs1 and xrs2",
          loc.returncode == 0 and seq[seq.index("resolved") - 1:] ==
          ["xrs0", "resolved", "xrs1", "xrs2", "done"], (seq, loc.stderr))
    same("--ref <file> --scope all --full, the resolved line's order", "@",
         "--ref", "src/w.c:20", "--scope", "all", "--full", "--json",
         n="xrs0", mask=True)
    check("xray parity: each remote form ran one ctl on the host",
          ctls() - n0 == 11, ctls() - n0)

    # QA 1.55.0 LOW-7: the host's JSON escapes U+061C, U+2028 and U+2029
    # as \u, so its lines pass --requests as objects, byte for byte. A
    # title ends at U+2028 (a newline), so the title carries U+061C and
    # the chapter's entry all three.
    hist(3, proj, ["see\u061c it a\u2028b\u2029c"])
    loc = dch(senv, "--xray", "xrs3", "--json")
    o = json.loads(loc.stdout) if loc.returncode == 0 else {}
    ch = o.get("chapters", [])
    check("xray xrs3 on the host: U+061C in its title, written \\u061c",
          len(ch) == 1 and ch[0]["title"] == "see\u061c it a"
          and "\\u061c" in loc.stdout and "\u061c" not in loc.stdout,
          (loc.returncode, loc.stdout[:400], loc.stderr))
    rq = Requests(xenv, "srv:xrs3")
    rq.line()
    for req, argv, esc in (
            (1, ["--json"], [b"\\u061c"]),
            (2, ["--chapter", ch[0]["anchor"] if ch else "s1", "--json"],
             [b"\\u061c", b"\\u2028", b"\\u2029"])):
        lr = subprocess.run([DCH, "--xray", "xrs3"] + argv, env=senv,
                            capture_output=True, stdin=subprocess.DEVNULL)
        rq.send({"req": req, "argv": argv})
        got = rq.until(req)
        want = [b'{"req":%d,"line":%s}' % (req, x)
                for x in lr.stdout.splitlines()]
        check("requests %s on xrs3: U+061C/U+2028/U+2029 \\u-escaped, "
              "the host's lines as objects, byte for byte" % " ".join(argv),
              lr.returncode == 0 and all(e in lr.stdout for e in esc)
              and got == want + [b'{"req":%d,"exit":0,"why":null}' % req],
              (want, got))
    rq.end()

    # #184: a project in <repo>/.claude/worktrees/<name> (a Claude Code
    # worktree, its .git a file) reads its own a.txt and refuses its .env,
    # on the host and as srv:xrs4
    wt = os.path.join(tmp, "wrepo", ".claude", "worktrees", "w")
    os.makedirs(os.path.join(tmp, "wrepo", ".git"))
    os.makedirs(wt)
    for name, body in ((".git", "gitdir: ../../../.git/wt/w\n"),
                       ("a.txt", "FAKE A\n"), (".env", "FAKE=1\n")):
        with open(os.path.join(wt, name), "w") as f:
            f.write(body)
    hist(4, wt, ["read a.txt:1"])
    for key, state in (("a.txt:1", "ok"),
                       (os.path.join(wt, ".env") + ":1", "secret_name")):
        loc = dch(senv, "--xray", "xrs4", "--ref", key, "--scope",
                  "session", "--full", "--json")
        rv = [json.loads(l)["resolved"] for l in loc.stdout.splitlines()
              if '"resolved"' in l]
        check("xray --ref %s --full in a .claude/worktrees project on the "
              "host: %s" % (os.path.basename(key), state),
              loc.returncode == 0 and len(rv) == 1 and
              rv[0]["state"] == state and (rv[0].get("lines") == ["FAKE A"]
              if state == "ok" else not rv[0].get("lines") and
              "FAKE" not in loc.stdout), (rv, loc.stderr))
        same("--ref <file> --full in a .claude/worktrees project (%s)"
             % state, "@", "--ref", key, "--scope", "session", "--full",
             "--json", n="xrs4", mask=True)

    # 3.1's value rules, here first: the local run's line, nothing sent
    n0 = ctls()
    for a, line in ((["--ref", "#1\x01"], "dch: bad ref"),
                    (["--ref", "#1\u202e"], "dch: bad ref"),
                    (["--ref", "x"], "dch: not a ref"),
                    (["--chapter", "a/b"], "dch: bad anchor"),
                    (["--ref", "#831", "--scope", "none"], "dch: bad scope"),
                    (["--ref", "#831", "--budget-ms", "0x40"],
                     "dch: bad budget"),
                    (["--json"], "dch: bad usage: --json twice"),
                    (["--search", "x"], "dch: bad search: 2 to 200 bytes, "
                     "no control character"),
                    (["--search", "a\x1bb"], "dch: bad search: 2 to 200 "
                     "bytes, no control character"),
                    (["--search", "ab", "--ref", "#1"],
                     "dch: bad usage: --search and --ref")):
        r = dch(xenv, "--xray", "srv:xr1", "--json", *a)
        check("xray value rule %r: %s, exit 2, nothing sent" % (a, line),
              r.returncode == 2 and r.stderr == line + "\n", r)
    r = dch(xenv, "--xray", "srv:xr1")
    check("xray view form on srv:xr1 with no terminal: exit 2, nothing sent "
          "(the view itself: xray_remote_view_test.py)",
          r.returncode == 2 and r.stderr == "dch: the --xray view needs a "
          "terminal (--json prints the object)\n", r)
    check("xray: no value-rule case reached the host", ctls() == n0)

    # --follow: the snapshot as the host's own; Ctrl-C and SIGTERM cancel
    # it there (0x34), a closed stdout ends it with 0
    pl = subprocess.Popen([DCH, "--xray", "xr1", "--follow", "--json"],
                          env=senv, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, stdin=subprocess.DEVNULL)
    a = pl.stdout.readline()
    pl.terminate()
    pl.communicate(timeout=10)
    mirror = dch(cenv, "--build").stdout.strip() == "full"
    for sig in (signal.SIGINT, signal.SIGTERM, None):
        if not sig and not mirror:
            # a closed stdout shows at the next line written, and a lite
            # shell's --follow writes none after its snapshot
            print("  skip xray --follow (stdout closed): the shell writes "
                  "no delta (build has no terminal mirror)")
            continue
        with open(slog) as f:
            cut0 = f.read().count("ctl cut short: cancel")
        pr = subprocess.Popen([DCH, "--xray", "srv:xr1", "--follow",
                               "--json"], env=xenv, stdout=subprocess.PIPE,
                              stderr=subprocess.PIPE,
                              stdin=subprocess.DEVNULL)
        b = pr.stdout.readline()
        if sig:
            pr.send_signal(sig)
        else:
            pr.stdout.close()
            # a new ref is a delta line: its write meets the EPIPE
            dch(senv, "--send", "xr1", "--", "echo more o/r#11")
        try:
            pr.wait(10)
        except subprocess.TimeoutExpired:
            pr.kill()
            pr.wait()
        err = pr.stderr.read()
        time.sleep(0.3)
        with open(slog) as f:
            cut = f.read().count("ctl cut short: cancel") - cut0
        check("xray --follow (%s): the host's snapshot line, then %s"
              % (sig and sig.name or "stdout closed",
                 "its death, quietly, the host's dch cancelled" if sig
                 else "exit 0"),
              a.startswith(b'{"schema":1,"snapshot":') and b == a
              and err == b"" and cut == 1
              and pr.returncode == (-sig if sig else 0),
              (a[:60], b[:60], err, cut, pr.returncode))
    dch(senv, "-k", "xr1")

    # ctl's own exits: 6 without "xray" (nothing sent), 4, 7
    nox = Fake("ctlerr", ops=["ctl", "ctl-cancel", "watch"])
    fakes.append(nox)
    r = dch(side("q=127.0.0.1:%d" % nox.port), "--xray", "q:x", "--json")
    check("xray on a host whose ops lack xray: exit %d, nothing sent"
          % UNSUPPORTED_EXIT, r.returncode == UNSUPPORTED_EXIT
          and r.stderr == "dch: q: does not support --xray (needs dch "
          "serve 1.55.0+)\n" and not nox.bodies, r)
    for mode, want, err in (
            ("refuse", REFUSED_EXIT, "dch: q refused: " + REFUSAL["message"]),
            ("ctlcoded", REFUSED_EXIT,
             "dch: q refused: " + REFUSAL["message"]),
            ("ctlerr", 1, "dch: q: nope-why"),
            ("ctldrop", UNREACHABLE_EXIT,
             "dch: q: unreachable: the connection was lost")):
        f = Fake(mode, ops=["ctl", "ctl-cancel", "watch", "xray"])
        fakes.append(f)
        r = dch(side("q=127.0.0.1:%d" % f.port), "--xray", "q:x",
                "--follow", "--json")
        check("xray on a host that answers %s: exit %d" % (mode, want),
              r.returncode == want and r.stderr == err + "\n", r)
    body = json.loads(f.bodies[-1])
    check("xray: the 0x30 is --xray <name> first, the host: off",
          body == {"argv": ["--xray", "x", "--follow", "--json"]}, body)
    # #297: a host whose dch serve predates --search refuses the flag
    f = Fake("ctlold", ops=["ctl", "ctl-cancel", "watch", "xray"])
    fakes.append(f)
    r = dch(side("q=127.0.0.1:%d" % f.port), "--xray", "q:x", "--search",
            "needle", "--json")
    check("xray --search on an older host: its dch does not know --search, "
          "exit 1", r.returncode == 1 and r.stdout == "" and
          r.stderr == "dch: q: the host's dch does not know --search\n", r)
    check("xray --search: the 0x30 carries the needle as typed",
          json.loads(f.bodies[-1]) == {"argv": ["--xray", "x", "--search",
                                                "needle", "--json"]},
          f.bodies[-1])
    # #319: and one whose dch serve predates --tasks, said the same way
    f = Fake("ctloldtasks", ops=["ctl", "ctl-cancel", "watch", "xray"])
    fakes.append(f)
    r = dch(side("q=127.0.0.1:%d" % f.port), "--xray", "q:x", "--tasks",
            "--json")
    check("xray --tasks on an older host: its dch does not know --tasks, "
          "exit 1, as --search says it", r.returncode == 1 and
          r.stdout == "" and
          r.stderr == "dch: q: the host's dch does not know --tasks\n" and
          json.loads(f.bodies[-1]) == {"argv": ["--xray", "x", "--tasks",
                                                "--json"]}, r)
    # #322: a host whose dch serve predates --memory
    f = Fake("ctloldmem", ops=["ctl", "ctl-cancel", "watch", "xray"])
    fakes.append(f)
    r = dch(side("q=127.0.0.1:%d" % f.port), "--xray", "q:x", "--memory",
            "--json")
    check("xray --memory on an older host: its dch does not know --memory, "
          "exit 1", r.returncode == 1 and r.stdout == "" and
          r.stderr == "dch: q: the host's dch does not know --memory\n", r)
    check("xray --memory: the 0x30 carries the argv as typed",
          json.loads(f.bodies[-1]) == {"argv": ["--xray", "x", "--memory",
                                                "--json"]}, f.bodies[-1])
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    dead = s.getsockname()[1]
    s.close()
    r = dch(side("q=127.0.0.1:%d" % dead), "--xray", "q:x", "--json")
    check("xray on a closed port: unreachable, exit %d" % UNREACHABLE_EXIT,
          r.returncode == UNREACHABLE_EXIT
          and r.stderr.startswith("dch: q: unreachable: "), r)


class Proxy:
    """#158: a loopback relay to a dch serve, frame by frame. "nocancel"
    takes "ctl-cancel" out of the hello's ops; "cut" closes the first
    connection at its first 0x30 (a lost link); "hold" swallows the first
    connection's 0x30s and 0x34s (a request that never ends); "lines" sends
    `lines` in place of the first connection's first 0x31, as frames of
    type `lt` of 1 MiB at most, and drops its other 0x31s (a host's own
    stdout or stderr bytes). #231: "slow07" passes each 0x07 (a redraw's
    re-arm) `delay` seconds late, a slow link; "no07" drops them, a host
    that never re-arms."""

    def __init__(self, up, mode, lines=b"", lt=0x31, delay=0.0):
        self.up, self.mode, self.n, self.lines = up, mode, 0, lines
        self.lt, self.delay = lt, delay
        self.sock = socket.socket()
        self.sock.bind(("127.0.0.1", 0))
        self.sock.listen(16)
        self.port = self.sock.getsockname()[1]
        self.conns = []
        threading.Thread(target=self.loop, daemon=True).start()

    def loop(self):
        while True:
            try:
                c, _ = self.sock.accept()
                u = socket.create_connection(("127.0.0.1", self.up))
            except OSError:
                return
            self.n += 1
            self.conns += [c, u]
            for a, b, up in ((c, u, True), (u, c, False)):
                threading.Thread(target=self.pipe, args=(a, b, up,
                                                         self.n == 1),
                                 daemon=True).start()

    def pipe(self, a, b, up, first):
        buf, sent = b"", False
        try:
            while True:
                d = a.recv(65536)
                if not d:
                    b.shutdown(socket.SHUT_WR)
                    return
                buf += d
                while len(buf) >= 5:
                    t, n = struct.unpack(">BI", buf[:5])
                    if len(buf) < 5 + n:
                        break
                    body, buf = buf[5:5 + n], buf[5 + n:]
                    if up and first and t == 0x30 and self.mode == "cut":
                        a.close()
                        b.close()
                        return
                    if up and first and t in (0x30, 0x34) \
                            and self.mode == "hold":
                        continue
                    if up and t == 0x07 and self.mode == "no07":
                        continue
                    if up and t == 0x07 and self.mode == "slow07":
                        time.sleep(self.delay)
                    if not up and t == 0x18 and self.mode == "nocancel":
                        h = json.loads(body)
                        h["ops"] = [o for o in h["ops"] if o != "ctl-cancel"]
                        body = json.dumps(h).encode()
                    if not up and first and t == 0x31 \
                            and self.mode == "lines":
                        if not sent:
                            for i in range(0, len(self.lines), 1 << 20):
                                b.sendall(frame(self.lt,
                                                self.lines[i:i + (1 << 20)]))
                        sent = True
                        continue
                    b.sendall(frame(t, body))
        except OSError:
            return

    def close(self):
        self.sock.close()
        for c in self.conns:
            try:
                c.close()
            except OSError:
                pass


class Requests:
    """#158: one `dch --xray <n> --requests --json`, its stdin and stdout
    as NDJSON lines, raw bytes kept for the byte-exact checks."""

    def __init__(self, env, n, *pre):	# pre: --host <h>, ahead of --xray
        self.p = subprocess.Popen([DCH, *pre, "--xray", n, "--requests",
                                   "--json"], env=env, stdin=subprocess.PIPE,
                                  stdout=subprocess.PIPE,
                                  stderr=subprocess.PIPE)
        self.buf = b""

    def send(self, *lines):
        try:
            self.p.stdin.write(b"".join(
                (x if isinstance(x, bytes) else json.dumps(x).encode())
                + b"\n" for x in lines))
            self.p.stdin.flush()
        except BrokenPipeError:
            pass	# it has gone: the checks say so

    def line(self, secs=15):
        """the next stdout line (no newline), or None"""
        end = time.time() + secs
        fd = self.p.stdout.fileno()
        while b"\n" not in self.buf and time.time() < end:
            r, _, _ = select.select([fd], [], [], 0.1)
            if r:
                d = os.read(fd, 65536)
                if not d:
                    break
                self.buf += d
        if b"\n" not in self.buf:
            return None
        ln, self.buf = self.buf.split(b"\n", 1)
        return ln

    def until(self, req, secs=15):
        """every line up to req's end line (its "exit")"""
        out = []
        while True:
            ln = self.line(secs)
            if ln is None:
                return out
            out.append(ln)
            j = json.loads(ln)
            if j.get("req") == req and "exit" in j:
                return out

    def quiet(self, secs=0.5):
        """nothing more on stdout within secs"""
        return self.line(secs) is None

    def end(self, secs=15):
        """stdin closed: (exit, the rest of stdout, stderr)"""
        try:
            self.p.stdin.close()
        except BrokenPipeError:
            pass
        self.p.stdin = None	# communicate() would flush it
        try:
            out, err = self.p.communicate(timeout=secs)
        except subprocess.TimeoutExpired:
            self.p.kill()
            out, err = self.p.communicate()
        return self.p.returncode, self.buf + out, err


def requests_checks(dch, check, senv, cenv, serve_at, fakes, tmp, slog):
    """#158 (spec #832 4.3): dch --xray srv:<n> --requests --json holds one
    warm ctl connection to a dch serve on loopback. The ready line carries
    the host's ops; each {"req":N,"argv":[...]} on stdin runs on the host,
    its stdout lines wrapped byte for byte, its stderr escaped, one end line
    each; the argv is checked here first (3.1's value rules, the request
    forms only), refusals sent nowhere; one at a time (busy); {"cancel":N}
    is a 0x34, or without "ctl-cancel" the close and a quiet re-dial; an
    idle close or a lost link re-dials, the request in flight ends exit 7
    "lost"; stdin EOF exits 0; a local name exits 2; a host without "xray"
    gets one exit 6 line."""
    cfgs = []

    def side(hosts):
        cfg = os.path.join(tmp, "rcfg-%d" % len(cfgs))
        cfgs.append(cfg)
        with open(cfg, "w") as f:
            f.write("remote_hosts = %s\n" % hosts)
        e = dict(cenv, DCH_CONFIG=cfg)
        e.pop("DCH_NO_REMOTE", None)
        return e

    def count(what, log=slog):
        with open(log) as f:
            return f.read().count(what)

    def ctls(log=slog):
        return count(" ctl --xray ", log)

    def conns(log=slog):
        return count("let in by the test-only bypass", log)

    port = int(re.search(r"listening on 127\.0\.0\.1:(\d+)",
                         open(slog).read()).group(1))
    xenv = side("srv=127.0.0.1:%d" % port)
    elapsed = re.compile(rb'"elapsed_ms":\d+')
    dch(senv, "--spawn", "xq1", "--size", "60x6", "--", "/bin/sh")
    dch(senv, "--send", "xq1", "--", "echo see #831 and o/r#7")
    time.sleep(0.8)

    rq = Requests(xenv, "srv:xq1")
    ready = rq.line()
    check("requests: the ready line carries the host's ops",
          ready == b'{"schema":1,"ready":{"ops":["ctl","ctl-block","ctl-block-act","ctl-cancel",'
          b'"ctl-files","ctl-interrupt","ctl-manage","ctl-put","ctl-revive-model","ctl-say-stdin","ctl-stdin","ctl-tail","ctl-tell","watch",'
          b'"xray","xray-recent"]}}', ready)
    c0 = conns()

    def same(req, argv, mask=False):
        """argv on the warm connection, as the host's own run of it"""
        # 1 s slack: the host's "at" is time(NULL), on glibc the coarse
        # clock, a tick behind time.time(), so it can read t0 - 1
        t0 = int(time.time()) - 1
        loc = subprocess.run([DCH, "--xray", "xq1"] + argv, env=senv,
                             capture_output=True, stdin=subprocess.DEVNULL)
        rq.send({"req": req, "argv": argv})
        got = rq.until(req)
        secs = int(time.time()) - t0
        lines = [g for g in got if g.startswith(b'{"req":%d,"line":' % req)]
        errs = [json.loads(g)["stderr"] for g in got if b'"stderr":' in g]
        want = [b'{"req":%d,"line":%s}' % (req, x)
                for x in loc.stdout.splitlines()]
        cmp = lines
        if mask:
            # progress lines are timing (see the xray same() above)
            prog = b'{"req":%d,"line":{"schema":1,"progress":' % req
            cmp = [elapsed.sub(b'"elapsed_ms":0', x) for x in lines
                   if not x.startswith(prog)]
            want = [elapsed.sub(b'"elapsed_ms":0', x) for x in want
                    if not x.startswith(prog)]
            cmp = read_clock_at(want, cmp, secs)
        end = json.loads(got[-1]) if got else None
        check("requests %s: each host line byte for byte, its stderr, one "
              "end line (exit %d)" % (" ".join(argv), loc.returncode),
              cmp == want and errs == loc.stderr.decode().splitlines()
              and end == {"req": req, "exit": loc.returncode, "why": None}
              and len(got) == len(lines) + len(errs) + 1,
              (want, loc.stderr, got))

    n0 = ctls()
    same(1, ["--json"])
    same(2, ["--ref", "#831", "--scope", "session", "--json"], mask=True)
    same(3, ["--json", "--full", "--ref", "o/r#7", "--budget-ms", "50",
             "--scope", "session"], mask=True)
    same(4, ["--search", "831", "--json"], mask=True)
    same(5, ["--json"])
    same(6, ["--search", "o/r", "--scope", "project", "--json"], mask=True)
    same(7, ["--chapter", "s1", "--json"])
    same(8, ["--clear", "--json"])
    check("requests: each ran one ctl, all on the one warm connection",
          ctls() - n0 == 8 and conns() == c0, (ctls() - n0, conns() - c0))

    # the argv checked here first: refused, nothing sent
    n0 = ctls()
    req = 10
    for argv, line in (
            (["--search", "831"], "dch: bad usage: --xray needs --json "
             "(the view is client-side only)"),
            (["--scope", "all", "--json"], "dch: bad usage: --scope, "
             "--full and --budget-ms come with --ref"),
            (["--follow", "--json"],
             "dch: bad usage: --follow is not a request"),
            (["--requests", "--json"],
             "dch: bad usage: --requests is not allowed with --xray"),
            ([], "dch: bad usage: --xray needs --json (the view is "
             "client-side only)"),
            (["--ref", "#1\x01", "--json"], "dch: bad ref"),
            (["--ref", "#1‮", "--json"], "dch: bad ref"),
            (["--ref", "x", "--json"], "dch: not a ref"),
            (["--chapter", "a/b", "--json"], "dch: bad anchor"),
            (["--ref", "#831", "--scope", "none", "--json"],
             "dch: bad scope"),
            (["--ref", "#831", "--budget-ms", "0x40", "--json"],
             "dch: bad budget"),
            (["--json", "--json"], "dch: bad usage: --json twice"),
            (["--clear", "--full", "--json"], "dch: bad usage: --scope, "
             "--full and --budget-ms come with --ref"),
            (["xq2", "--json"], "dch: bad usage: unexpected xq2 after "
             "--xray"),
            (["--all", "--json"], "dch: bad usage: --all is not allowed")):
        req += 1
        rq.send({"req": req, "argv": argv})
        got = [json.loads(g) for g in rq.until(req)]
        check("requests refuse %r: %s, exit 2, refused" % (argv, line),
              got == [{"req": req, "stderr": line},
                      {"req": req, "exit": 2, "why": "refused"}], got)
    bad = "dch: bad request: send {\"req\":N,\"argv\":[...]} or " \
          "{\"cancel\":N}, one per line"
    for raw, rn in ((b"garbage", None),
                    (b'{"req":0,"argv":["--json"]}', None),
                    (b'{"req":2147483648,"argv":["--json"]}', None),
                    (b'{"req":-3,"argv":["--json"]}', None),
                    (b'{"req":1.5,"argv":["--json"]}', None),
                    (b'{"req":"7","argv":["--json"]}', None),
                    (b'{"req":40,"argv":"--json"}', 40),
                    (b'{"req":41,"argv":["--json",1]}', 41),
                    (b'{"req":42,"argv":["--json"],"x":1}', 42),
                    (b'{"req":43,"req":43,"argv":["--json"]}', None),
                    (b'{"req":44}', 44),
                    (b'{"cancel":45,"x":1}', None),
                    (b'{"req":46,"argv":["--json"]}\x00', None),
                    (b'[1]', None)):
        rq.send(raw)
        got = [json.loads(g) for g in rq.until(rn)]
        check("requests: a malformed line %r is refused as req %s"
              % (raw, rn), got == [{"req": rn, "stderr": bad},
                                   {"req": rn, "exit": 2,
                                    "why": "refused"}], got)
    rq.send(b"", b"  \r")
    rq.send(b'{"req":47,"argv":["--json"]}'.replace(b"--json", b"x" * 70000))
    got = [json.loads(g) for g in rq.until(None)]
    check("requests: blank lines are skipped, a line over 64 KiB refused",
          got == [{"req": None,
                   "stderr": "dch: bad request: a line over 64 KiB"},
                  {"req": None, "exit": 2, "why": "refused"}], got)
    check("requests: no refused request reached the host", ctls() == n0,
          ctls() - n0)

    # one at a time: a second while one runs is busy, the first goes on
    rq.send({"req": 50, "argv": ["--json"]}, {"req": 51, "argv": ["--json"]})
    a = rq.line()
    got = rq.until(50)
    check("requests: a second request while one runs: busy, exit 1",
          json.loads(a) == {"req": 51, "exit": 1, "why": "busy"}
          and json.loads(got[-1]) == {"req": 50, "exit": 0, "why": None}
          and len(got) == 2, (a, got))

    # cancel: a 0x34 ("ctl-cancel"), its 0x33 ends it; the connection stays
    cut0, n0 = count("ctl cut short: cancel"), ctls()
    rq.send({"req": 60, "argv": ["--json"]}, {"cancel": 60})
    got = [json.loads(g) for g in rq.until(60)]
    time.sleep(0.3)
    check("requests: {\"cancel\":N} is a 0x34, the host's 0x33 ends it",
          got == [{"req": 60, "exit": 2, "why": "cancel"}]
          and count("ctl cut short: cancel") - cut0 == 1, got)
    rq.send({"cancel": 60}, {"cancel": 99})
    check("requests: a cancel with nothing of its req running: nothing",
          rq.quiet())
    same(61, ["--json"])
    check("requests: after a cancel the same warm connection takes more",
          conns() == c0 and ctls() - n0 == 2, conns() - c0)
    rc, rest, err = rq.end()
    check("requests: stdin EOF closes the connection, exit 0",
          rc == 0 and rest == b"" and err == b"", (rc, rest, err))

    # #516: --since on the warm connection, a History Claude of the host's
    # with timed turns: each answer byte for byte the host's own run's
    sid = "51600000-2222-4333-8444-555555555516"
    cfg = os.path.join(senv["HOME"], ".claude")
    sockdir = os.path.join(senv["XDG_RUNTIME_DIR"], "dch-%d" % os.getuid())
    hdir = os.path.join(senv["XDG_STATE_HOME"], "dch", "sessions",
                        sockdir.replace("/", "-"))
    pdir = os.path.join(cfg, "projects", "-home-demo-since")
    os.makedirs(pdir, exist_ok=True)
    os.makedirs(hdir, exist_ok=True)
    now = int(time.time())
    with open(os.path.join(pdir, sid + ".jsonl"), "w") as f:
        for k in range(24):
            at = now - 7200 + 300 * k
            for who, t, c in (("user", at, "step %d" % k),
                              ("assistant", at + 1, [{"type": "text",
                               "text": "see #%d and o/r#%d" % (k, k)}])):
                f.write(json.dumps({"type": who, "cwd": "/home/demo/since",
                    "timestamp": time.strftime("%Y-%m-%dT%H:%M:%SZ",
                                               time.gmtime(t)),
                    "message": {"content": c}}) + "\n")
    with open(os.path.join(hdir, "xs16.json"), "w") as f:
        f.write(json.dumps({
            "name": "xs16", "cwd": "/home/demo/since", "end": "exited",
            "argv": ["claude"], "started": now - 7200, "updated": now,
            "ended": now, "sock_dir": sockdir,
            "agent": {"session_id": sid, "cwd": "/home/demo/since",
                      "config_dir": cfg}}) + "\n")
    rq = Requests(xenv, "srv:xs16")
    check("requests --since: the ready line", rq.line() is not None)
    iso = time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime(now - 3600))
    for req, argv in ((70, ["--since", str(now - 3600), "--json"]),
                      (71, ["--json", "--since", iso]),
                      (72, ["--since", "0", "--json"]),
                      (73, ["--since", str(now + 60), "--json"])):
        loc = subprocess.run([DCH, "--xray", "xs16"] + argv, env=senv,
                             capture_output=True, stdin=subprocess.DEVNULL)
        rq.send({"req": req, "argv": argv})
        got = rq.until(req)
        check("requests %s: the host's answer byte for byte (%d bytes)"
              % (" ".join(argv), len(loc.stdout)),
              loc.returncode == 0 and b'"chapters":[' in loc.stdout and
              got == [b'{"req":%d,"line":%s}' % (req, x) for x in
                      loc.stdout.splitlines()] +
              [b'{"req":%d,"exit":0,"why":null}' % req], (loc, got))
    for req, argv, line in (
            (74, ["--since", "1h"], "dch: bad usage: --xray needs --json "
             "(the view is client-side only)"),
            (75, ["--since", "1w", "--json"], "dch: bad since: epoch "
             "seconds, 2026-11-19T10:00:00Z (UTC) or <N>m, <N>h, <N>d"),
            (76, ["--since", "1h", "--search", "x1", "--json"],
             "dch: bad usage: --since takes --json only")):
        rq.send({"req": req, "argv": argv})
        got = [json.loads(g) for g in rq.until(req)]
        check("requests refuse %r: %s, exit 2, refused" % (argv, line),
              got == [{"req": req, "stderr": line},
                      {"req": req, "exit": 2, "why": "refused"}], got)
    rq.end()

    # without "ctl-cancel": the close and a quiet re-dial
    px = Proxy(port, "nocancel")
    fakes.append(px)
    rq = Requests(side("q=127.0.0.1:%d" % px.port), "q:xq1")
    ready = rq.line()
    rq.send({"req": 1, "argv": ["--json"]}, {"cancel": 1})
    got = [json.loads(g) for g in rq.until(1)]
    time.sleep(0.3)
    check("requests without ctl-cancel: a cancel closes and re-dials",
          b'"ctl-cancel"' not in ready
          and got == [{"req": 1, "exit": 2, "why": "cancel"}]
          and px.n == 2, (ready, got, px.n))
    rq.send({"req": 2, "argv": ["--json"]})
    got = [json.loads(g) for g in rq.until(2) if b'"exit"' in g]
    check("requests without ctl-cancel: the next request runs on the new "
          "connection", got == [{"req": 2, "exit": 0, "why": None}]
          and px.n == 2, (got, px.n))
    rq.end()

    # a lost link: the request in flight ends exit 7 "lost"; the next dials
    px = Proxy(port, "cut")
    fakes.append(px)
    rq = Requests(side("q=127.0.0.1:%d" % px.port), "q:xq1")
    rq.line()
    rq.send({"req": 1, "argv": ["--json"]})
    got = [json.loads(g) for g in rq.until(1)]
    check("requests: a lost link ends the request in flight exit 7 lost",
          got == [{"req": 1, "stderr": "dch: q: unreachable: the "
                   "connection was lost"},
                  {"req": 1, "exit": UNREACHABLE_EXIT, "why": "lost"}], got)
    rq.send({"req": 2, "argv": ["--json"]})
    got = rq.until(2)
    check("requests: after a lost link the next request re-dials",
          json.loads(got[-1]) == {"req": 2, "exit": 0, "why": None}
          and px.n == 2, (got, px.n))
    rq.end()

    # stdin EOF with one in flight: it ends "cancel", exit 0; a 0x33 that
    # never comes after the 0x34 is the close's cancel too
    px = Proxy(port, "hold")
    fakes.append(px)
    rq = Requests(side("q=127.0.0.1:%d" % px.port), "q:xq1")
    rq.line()
    rq.send({"req": 1, "argv": ["--json"]}, {"cancel": 1})
    t0 = time.time()
    got = [json.loads(g) for g in rq.until(1)]
    took = time.time() - t0
    end = time.time() + 10
    while px.n < 2 and time.time() < end:
        time.sleep(0.05)	# the quiet re-dial, after the end line (#226)
    check("requests: a 0x34 with no 0x33 in 3 s: the close cancels it",
          got == [{"req": 1, "exit": 2, "why": "cancel"}]
          and took > 2.5 and px.n == 2, (got, took, px.n))
    px.n = 0	# the next connection is "first" again: it holds
    time.sleep(0.2)
    rq2 = Requests(side("q=127.0.0.1:%d" % px.port), "q:xq1")
    rq2.line()
    rq2.send({"req": 3, "argv": ["--json"]})
    time.sleep(0.5)
    rc, rest, err = rq2.end()
    check("requests: stdin EOF with one in flight: it ends cancel, exit 0",
          rc == 0 and rest == b'{"req":3,"exit":2,"why":"cancel"}\n'
          and err == b"", (rc, rest, err))
    rq.end()

    # a host stdout line passes byte for byte only when it is one JSON
    # object any reader takes, also once wrapped a level deeper; else it is
    # a JSON string (raw bytes compared: Python's json stops short of 1024)
    def deep(d):
        return b'{"a":' * (d - 1) + b"{}" + b"}" * (d - 1)
    keep = [b'{"a":1}', b'{"a":"\\ud800","b":1e999}', deep(1023)]
    wrap = [b'{"a":"\xff"}', b'{"a":"\x01"}', b'{"a":1}x', b'{"a":1} {"b":2}',
            b'{"a":01}', b'{"a":1.}', b'{"a":.5}', b'{"a":+1}', b'{"a":-}',
            b'{"a":NaN}', b'{"a":tRUE}', b'{"a":1,}', b"{a:1}", b"{'a':1}",
            b'{"a":1}\x7f', b'{"a":"\x7f"}', b'{"a":"\xc2\x9b"}',
            b'{"a":"\xe2\x80\xae"}', b'{"a":1}\r', deep(1024)]
    px = Proxy(port, "lines", b"".join(x + b"\n" for x in keep + wrap))
    fakes.append(px)
    rq = Requests(side("q=127.0.0.1:%d" % px.port), "q:xq1")
    rq.line()
    rq.send({"req": 1, "argv": ["--json"]})
    got = [rq.line() for _ in keep + wrap + [0]]
    check("requests: a host object line passes byte for byte, escapes, "
          "numbers and depth 1023 as they are",
          got[:len(keep)] == [b'{"req":1,"line":%s}' % x for x in keep],
          got[:len(keep)])
    for x, g in zip(wrap, got[len(keep):]):
        check("requests: host line %r comes back as a JSON string" % x[:24],
              g is not None and g.startswith(b'{"req":1,"line":"')
              and isinstance(json.loads(g)["line"], str), g)
    check("requests: then the host's end line",
          got[-1] == b'{"req":1,"exit":0,"why":null}', got[-1])
    rq.end()

    # a host line past what dch carries (one over 8 MiB, or one it cannot
    # escape, about 2.67 MiB): the request in flight ends exit 2 "cap", the
    # close and a quiet re-dial; one queued behind it got "busy", the next
    # runs on the new connection, and stdin EOF is still exit 0
    for what, lt, body in (
            ("a 3 MiB stderr line", 0x32, b"e" * (3 << 20) + b"\n"),
            ("a 3 MiB stdout line, no object", 0x31, b"x" * (3 << 20) + b"\n"),
            ("a 9 MiB stdout object", 0x31,
             b'{"a":"' + b"y" * (9 << 20) + b'"}\n')):
        px = Proxy(port, "lines", body, lt)
        fakes.append(px)
        rq = Requests(side("q=127.0.0.1:%d" % px.port), "q:xq1")
        rq.line()
        rq.send({"req": 1, "argv": ["--json"]}, {"req": 2, "argv": ["--json"]})
        got = [json.loads(g) for g in rq.until(1, 30)]
        rq.send({"req": 3, "argv": ["--json"]})
        got3 = rq.until(3)
        rc, rest, err = rq.end()
        check("requests: %s: exit 2 cap, re-dialled; the next runs" % what,
              got == [{"req": 2, "exit": 1, "why": "busy"},
                      {"req": 1, "exit": 2, "why": "cap"}]
              and [json.loads(g).get("req") for g in got3] == [3] * len(got3)
              and got3[-1:] == [b'{"req":3,"exit":0,"why":null}']
              and px.n == 2 and rc == 0 and rest == b"" and err == b"",
              (got, got3[-1:], px.n, rc, rest[:80], err[:200]))

    # the host's idle close, and its cap: re-dialled, wrapped
    ilog = os.path.join(tmp, "serve-idle.log")
    iport = serve_at(ilog, DCH_CTL_IDLE_MS="400", DCH_CTL_CAP="64")
    check("a dch serve with a short idle and a small cap", iport is not None)
    if iport is not None:
        rq = Requests(side("i=127.0.0.1:%d" % iport), "i:xq1")
        rq.line()
        # lite: a shell has no corpus, so no --ref line; --json still cuts
        full = dch(cenv, "--build").stdout.strip() == "full"
        rq.send({"req": 1, "argv": ["--ref", "#831", "--scope", "session",
                                    "--json"] if full else ["--json"]})
        got = rq.until(1)
        check("requests: the host's cap: a cut line as a string, exit 2 cap",
              json.loads(got[-1]) == {"req": 1, "exit": 2, "why": "cap"}
              and all(g.startswith(b'{"req":1,"line":') for g in got[:-1])
              and isinstance(json.loads(got[-2])["line"], str), got)
        time.sleep(1.2)
        check("requests: the host's idle close: nothing on stdout",
              count("idle; closing", ilog) == 1 and rq.quiet(0.2))
        rq.send({"req": 2, "argv": ["--json"]})
        got = rq.until(2)
        check("requests: after an idle close the next request re-dials",
              json.loads(got[-1]) == {"req": 2, "exit": 2, "why": "cap"}
              and conns(ilog) == 2, (got, conns(ilog)))
        rq.end()
        loc = subprocess.run([DCH, "--xray", "xq-none", "--json"], env=senv,
                             capture_output=True, stdin=subprocess.DEVNULL)
        rq = Requests(side("i=127.0.0.1:%d" % iport), "i:xq-none")
        rq.line()
        rq.send({"req": 3, "argv": ["--json"]})
        got = [json.loads(g) for g in rq.until(3)]
        check("requests: the host's stderr a line of its own, its exit",
              got == [{"req": 3, "stderr": loc.stderr.decode().rstrip("\n")},
                      {"req": 3, "exit": loc.returncode, "why": None}]
              and loc.returncode == 1, (got, loc))
        rq.end()

    # #176: a wide --full read over --requests carries the host's order
    # (resolved right after xrs0's own file, before the others); a host cap
    # that cuts it after that line keeps the line: no done, exit 2 "cap",
    # over --requests and over the plain ctl path alike
    argv = ["--ref", "src/w.c:20", "--scope", "all", "--full", "--json"]
    loc = subprocess.run([DCH, "--xray", "xrs0"] + argv, env=senv,
                         capture_output=True, stdin=subprocess.DEVNULL)
    prog = re.compile(rb'^\{"schema":1,"progress":')

    def bare(lines):
        return [elapsed.sub(b'"elapsed_ms":0', x) for x in lines
                if not prog.match(x)]

    rq = Requests(xenv, "srv:xrs0")
    rq.line()
    rq.send({"req": 1, "argv": argv})
    got = rq.until(1)
    lines = [g[len(b'{"req":1,"line":'):-1] for g in got
             if g.startswith(b'{"req":1,"line":')]
    check("requests --ref <file> --scope all --full: the host's lines in "
          "its order, resolved before xrs1's tally",
          loc.returncode == 0 and bare(lines) ==
          bare(loc.stdout.splitlines()) and
          json.loads(got[-1]) == {"req": 1, "exit": 0, "why": None} and
          loc.stdout.index(b'"resolved"') <
          loc.stdout.index(b'"tally":{"session":"xrs1"'), (loc, got))
    rq.end()
    # the cap ends the stream inside xrs1's tally, the first other session
    out = loc.stdout
    t1 = out.find(b'{"schema":1,"tally":{"session":"xrs1"')
    clog = os.path.join(tmp, "serve-cap.log")
    cport = serve_at(clog, DCH_CTL_CAP=str(out.index(b"\n", t1)))
    check("a dch serve whose cap cuts the wide read in xrs1's tally",
          cport is not None and t1 > 0)
    if cport is not None:
        cenv2 = side("c=127.0.0.1:%d" % cport)
        rq = Requests(cenv2, "c:xrs0")
        rq.line()
        rq.send({"req": 1, "argv": argv})
        got = rq.until(1)
        objs = [json.loads(g)["line"] for g in got[:-1]]
        objs = [o for o in objs if isinstance(o, dict)]
        check("requests: a host cap in the other sessions: the resolved "
              "line, no done, exit 2 cap",
              json.loads(got[-1]) == {"req": 1, "exit": 2, "why": "cap"}
              and any("resolved" in o for o in objs)
              and not any("done" in o for o in objs), got)
        rq.end()
        r = subprocess.run([DCH, "--xray", "c:xrs0"] + argv, env=cenv2,
                           capture_output=True, stdin=subprocess.DEVNULL)
        check("xray c:xrs0: a host cap in the other sessions: the resolved "
              "line, no done, exit 2 (cap)", r.returncode == 2 and
              b'{"schema":1,"resolved":' in r.stdout and
              b'"done":true' not in r.stdout and
              r.stderr.endswith(b"stopped by the host (cap)\n"), r)

    # a local name, and the wrong flags: exit 2, nothing dialled
    for args, line in (
            (["xq1"], "dch: bad usage: --requests takes a remote "
             "host:name"),
            (["srv:xq1", "--ref", "#831"], "dch: bad usage: --requests "
             "takes host:name and --json, nothing else"),
            (["srv:xq1", "--follow"], "dch: bad usage: --requests takes "
             "host:name and --json, nothing else"),
            (["srv:xq1", "--since", "1h"], "dch: bad usage: --requests "
             "takes host:name and --json, nothing else"),
            (["srv:xq1", "--requests"], "dch: bad usage: --requests "
             "twice")):
        r = dch(xenv, "--xray", "--requests", "--json", *args)
        check("requests %r: exit 2" % args, r.returncode == 2
              and r.stderr == line + "\n" and r.stdout == "", r)
    r = dch(xenv, "--xray", "srv:xq1", "--requests")
    check("requests without --json: exit 2", r.returncode == 2
          and "takes host:name and --json" in r.stderr, r)

    # no warm connection at all: one exit line, its status
    nox = Fake("ctlerr", ops=["ctl", "ctl-cancel", "watch"])
    fakes.append(nox)
    r = dch(side("q=127.0.0.1:%d" % nox.port), "--xray", "q:x",
            "--requests", "--json")
    msg = "dch: q: does not support --xray (needs dch serve 1.55.0+)"
    check("requests on a host whose ops lack xray: one exit 6 line",
          r.returncode == UNSUPPORTED_EXIT and r.stderr == msg + "\n"
          and json.loads(r.stdout) == {"schema": 1, "exit": 6,
                                       "stderr": msg}
          and r.stdout.count("\n") == 1 and not nox.bodies, r)
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    dead = s.getsockname()[1]
    s.close()
    r = dch(side("q=127.0.0.1:%d" % dead), "--xray", "q:x", "--requests",
            "--json")
    check("requests on a closed port: one exit 7 line",
          r.returncode == UNREACHABLE_EXIT
          and json.loads(r.stdout)["exit"] == UNREACHABLE_EXIT
          and r.stderr.startswith("dch: q: unreachable: "), r)
    dch(senv, "-k", "xq1")


def host_checks(dch, check, senv, cenv, fakes, tmp, slog):
    """#959: `--host srv --xray <n> ...` is `--xray srv:<n> ...`, form by
    form, but reads nothing local: its client also has a live session and a
    History record named exactly srv:<n>. `--host srv --ls-json` is the
    host's own list. What neither takes is refused, never run as something
    else. The view and its o: xray_remote_view_test.py; --answer:
    xray_answer_test.py."""
    port = int(re.search(r"listening on 127\.0\.0\.1:(\d+)",
                         open(slog).read()).group(1))
    H = "srv=127.0.0.1:%d" % port
    cfg = os.path.join(tmp, "hcfg")
    with open(cfg, "w") as f:
        f.write("remote_hosts = %s\n" % H)
    plain = dict(cenv, DCH_CONFIG=cfg)
    del plain["DCH_NO_REMOTE"]
    d = os.path.join(tmp, "decoy")
    os.makedirs(d)
    denv = dict(plain, XDG_RUNTIME_DIR=d, XDG_STATE_HOME=d + "/st",
                HOME=d + "/home")

    def sessions(env):
        sock = os.path.join(env["XDG_RUNTIME_DIR"], "dch-%d" % os.getuid())
        return sock, os.path.join(env["XDG_STATE_HOME"], "dch", "sessions",
                                  sock.replace("/", "-"))

    def hist(env, name, sid, prompt):
        """a History Claude record of env's, one prompt in it"""
        sock, hdir = sessions(env)
        cc = os.path.join(env["HOME"], ".claude")
        pdir = os.path.join(cc, "projects", "-home-demo-hx")
        os.makedirs(pdir, exist_ok=True)
        os.makedirs(hdir, exist_ok=True)
        with open(os.path.join(pdir, sid + ".jsonl"), "w") as f:
            f.write(json.dumps({"type": "user", "cwd": "/home/demo/hx",
                                "message": {"content": prompt}}) + "\n")
        with open(os.path.join(hdir, name + ".json"), "w") as f:
            f.write(json.dumps({
                "name": name, "cwd": "/home/demo/hx", "end": "exited",
                "argv": ["claude"], "started": 1794299400,
                "updated": 1794300000, "ended": 1794300000,
                "sock_dir": sock,
                "agent": {"session_id": sid, "cwd": "/home/demo/hx",
                          "config_dir": cc}}) + "\n")

    hist(senv, "hxc", "55555555-4444-4555-8666-000000000001",
         "the HOST's #931")
    hist(denv, "srv:hxc", "55555555-4444-4555-8666-000000000002",
         "a DECOY's #931")
    for env, name, say in ((senv, "hxs", "HOST"), (denv, "srv:hxs", "DECOY")):
        dch(dict(env, DCH_NO_REMOTE="1"), "--spawn", name, "--size", "60x6",
            "--", "/bin/sh", "-c", "echo %s o/r#%d; exec cat"
            % (say, len(say)))
    time.sleep(0.8)
    a, b = (dch(denv, "--xray", "srv:" + n, "--json") for n in ("hxc", "hxs"))
    want = [dch(plain, "--xray", "srv:" + n, "--json").stdout
            for n in ("hxc", "hxs")]
    check("--host decoys: srv:<n> reads the local History record and the "
          "local live session", "DECOY" in a.stdout and "HOST" in want[0]
          and b.returncode == 0 and b.stdout != want[1], (a, b, want))

    X = ("--host", "srv", "--xray")
    prog = re.compile(r'"elapsed_ms":\d+')

    def norm(r):
        # progress lines and elapsed_ms are timing (xray_checks' same())
        return r.returncode, r.stderr, [
            prog.sub('"elapsed_ms":0', x) for x in r.stdout.splitlines()
            if not x.startswith('{"schema":1,"progress":')]

    for n, args in (("hxs", ["@", "--json"]),
                    ("hxc", ["--json", "@"]),
                    ("hxc", ["@", "--ref", "#931", "--scope", "session",
                             "--json"]),
                    ("hxc", ["--search", "#931", "@", "--json"]),
                    ("hxc", ["@", "--search", "-", "--json"]),
                    ("hxc", ["@", "--chapter", "s1", "--json"]),
                    ("hxc", ["@", "--prompts", "--limit", "1", "--json"]),
                    ("hxc", ["@", "--refs", "--json"]),
                    ("hxc", ["@", "--tasks", "--json"]),
                    ("hxc", ["@", "--memory", "--json"]),
                    ("hxc", ["@", "--schedules", "--json"]),
                    ("hxc", ["@", "--questions", "--json"]),
                    ("hxs", ["@", "--clear", "--json"]),
                    ("hx-none", ["@", "--json"]),
                    ("hxc", ["@", "--tasks"])):
        w = dch(plain, "--xray", *["srv:" + n if x == "@" else x
                                   for x in args])
        g = dch(denv, *X, *[n if x == "@" else x for x in args])
        check("--host srv --xray %s: as srv:%s, no decoy read (exit %d)"
              % (" ".join(args), n, w.returncode), norm(g) == norm(w)
              and "DECOY" not in g.stdout, (w, g))
    g = dch(cenv, "--host", "srv", "--hosts", H, "--xray", "hxc", "--json")
    check("--host and --hosts, either first, then --xray",
          g.returncode == 0 and g.stdout == want[0], g)

    # --follow and its cancel
    with open(slog) as f:
        cut0 = f.read().count("ctl cut short: cancel")
    lines = []
    for env, args in ((plain, ["--xray", "srv:hxs"]), (denv, [*X, "hxs"])):
        p = subprocess.Popen([DCH, *args, "--follow", "--json"], env=env,
                             stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                             stdin=subprocess.DEVNULL)
        end = threading.Timer(15, p.kill)
        end.start()
        ln = p.stdout.readline()
        p.send_signal(signal.SIGINT)
        err = p.communicate()[1]
        end.cancel()
        lines.append((ln, err, p.returncode))
    time.sleep(0.3)
    with open(slog) as f:
        cut = f.read().count("ctl cut short: cancel") - cut0
    check("--host srv --xray hxs --follow: srv:hxs's snapshot, Ctrl-C "
          "cancels it on the host", lines[0] == lines[1] and cut == 2
          and lines[1][0].startswith(b'{"schema":1,"snapshot":')
          and lines[1][1:] == (b"", -signal.SIGINT), (lines, cut))

    # --requests: the ready line, a request, the end
    got = []
    for env, n, pre in ((plain, "srv:hxc", ()), (denv, "hxc", X[:2])):
        rq = Requests(env, n, *pre)
        out = [rq.line()]
        rq.send({"req": 1, "argv": ["--json"]})
        got.append((out + rq.until(1), rq.end()))
    check("--host srv --xray hxc --requests: srv:hxc's answers",
          got[0] == got[1] and b"HOST" in b"".join(got[1][0][1:])
          and got[1][1] == (0, b"", b""), got)

    # --ls-json: the host's list; a fake's bytes and exit status as sent
    r = dch(denv, "--host", "srv", "--ls-json")
    names = [x["name"] for x in json.loads(r.stdout or "[]")]
    check("--host srv --ls-json: the host's own rows, none of ours",
          r.returncode == 0 and "hxs" in names and "srv:hxs" not in names, r)

    def fake(mode, ops):
        f = Fake(mode, ops=ops)
        fakes.append(f)
        return f, ("--hosts", "q=127.0.0.1:%d" % f.port, "--host", "q")

    f, Q = fake("ctllist", ["ctl"])
    r = dch(cenv, *Q, "--ls-json")
    check("--host q --ls-json: the host's bytes and exit status, one "
          "[\"--ls-json\"] asked", (r.returncode, r.stdout, r.stderr) ==
          (3, LIST, "") and [json.loads(x) for x in f.bodies] ==
          [{"argv": ["--ls-json"]}], (r, f.bodies))
    old = ("dch: q: does not support --ls-json (needs dch serve "
           "1.227.0+)\n")
    for what, mode, ops in (("before a bare --ls-json", "ctlbare", ["ctl"]),
                            ("without ctl", "ctllist", ["watch"])):
        f, Q = fake(mode, ops)
        r = dch(cenv, *Q, "--ls-json")
        check("--host q --ls-json, a dch serve %s: said, exit 6" % what,
              (r.returncode, r.stdout, r.stderr) == (6, "", old)
              and len(f.bodies) == (mode == "ctlbare"), (r, f.bodies))

    r = dch(denv, "--host", "srv", "--send", "hxs", "--", "--ls-json", "x")
    check("--host srv --send hxs -- --ls-json x: --send's text, no --ls-json",
          (r.returncode, r.stderr) == (0, ""), r)

    # refused here, nothing sent
    only ="dch: bad usage: only --host and --hosts go before --xray\n"
    colon = "dch: bad session: with --host a session name takes no ':'\n"
    lsj = ("dch: bad usage: dch [--hosts <l>] --host <h> --ls-json, nothing "
           "else\n")
    bad = "dch: bad usage: --xray cannot use this --host name\n"
    for args, code, err in (
            ([*X, "a:b", "--json"], 2, colon),
            ([*X, "--requests", "--json"], 2, "dch: bad usage: --host <h> "
             "--xray --requests takes a session name and --json\n"),
            (["--cwd", "/", *X, "hxc", "--json"], 2, only),
            (["--remote", *X, "hxc", "--json"], 2, only),
            (["--host", "srv", "--ls-json", "--bogus"], 2, lsj),
            (["--host", "srv", "--ls-json", "--remote"], 2, lsj),
            (["--ls-json", "--follow", "--host", "srv"], 2, lsj),
            (["--remote", "--host", "srv", "--ls-json"], 2, lsj),
            (["--cwd", "/", "--host", "srv", "--ls-json"], 2, lsj),
            (["--host", "nope", "--xray", "hxc", "--json"], 1,
             "dch: nope is not a known host (known: srv)\n"),
            (["--host", "nope", "--ls-json"], 1,
             "dch: nope is not a known host (known: srv)\n")):
        with open(slog) as f:
            n0 = f.read().count(" ctl --")
        r = dch(denv, *args)
        with open(slog) as f:
            sent = f.read().count(" ctl --") - n0
        check("%s: refused, exit %d, nothing sent" % (" ".join(args), code),
              (r.returncode, r.stdout, r.stderr, sent) == (code, "", err, 0),
              (r, sent))
    # a --host value no host:name can carry never becomes another request: a
    # label may start with "-"; 64 bytes are no label
    f = Fake("ctllist", ops=["ctl", "xray"])
    fakes.append(f)
    for h in ("-b", "a/b", "a" * 64):
        for form in (["--search", "typed", "--json"], ["--requests",
                                                       "--json"]):
            r = dch(cenv, "--hosts", "-b=127.0.0.1:%d" % f.port, "--host", h,
                    "--xray", "hxc", *form)
            check("--host %.4s --xray hxc %s: no other request runs, exit 2"
                  % (h, form[0]), (r.returncode, r.stdout, r.stderr,
                                   f.bodies) == (2, "", bad, []),
                  (r, f.bodies))
    dch(senv, "-k", "hxs")
    dch(dict(denv, DCH_NO_REMOTE="1"), "-k", "srv:hxs")


# --- #180 (QA 1.55.0 LOW-6, LOW-8, LOW-9, LOW-10, NIT-4, NIT-8, NIT-9) -------

class XFake:
    """#180: a loopback host whose hello has ctl, ctl-cancel and xray, and
    whose 0x30 answer is `mode`'s: "silent" a partial stdout line, then
    nothing; "cut" whole lines, a partial stdout and stderr line, then the
    close with no 0x33; "nul" a NUL in
    a stdout and a stderr line; "order" stdout, stderr, stdout in one
    write; "osc" OSC 52 and title escapes on both streams; "hold" answers
    only a 0x34 (its 0x33 cancel); "dark" answers the first connection's
    0x30 and closes it, and every later connection gets no hello; "hist"
    answers `out` as stdout, exit 0 (a --history --json); #197: "slow"
    1025 KiB of 1 KiB lines, then 1 s later one more and its 0x33; "esc" a
    line that escapes past 16 MiB (3 MiB of 0x01 in a string); "crlf" CR
    as JSON space and in a string; "capcut" whole lines, a partial line,
    then a 0x33 "cap"; "holdcut" whole lines and a partial line, its 0x33
    only for a 0x34; "crash" whole lines, a partial line, then the 0x33 of
    a host dch SIGKILLed (exit 137, no why); "crashnl", "crashnone" the
    same with a whole stderr line, with none; "raw" a 17 MiB line with no
    control, in serve's 64 KiB frames; #226: "late" its hello 0.4 s late,
    then `{"ok":1}`, exit 0 and the close (shut() waits for it)."""

    def __init__(self, mode, out=b""):
        self.mode, self.n, self.out = mode, 0, out
        self.sock = socket.socket()
        self.sock.bind(("127.0.0.1", 0))
        self.sock.listen(16)
        self.port = self.sock.getsockname()[1]
        self.conns, self.said = [], []
        self.log = []	# #622: (event, time.time()), for a missed hello
        threading.Thread(target=self.loop, daemon=True).start()

    def loop(self):
        while True:
            try:
                c, _ = self.sock.accept()
            except OSError:
                return
            self.n += 1
            self.log.append(("accept", time.time()))
            self.conns.append(c)
            if self.mode != "dark" or self.n == 1:
                threading.Thread(target=self.serve, args=(c,),
                                 daemon=True).start()

    def serve(self, c):
        buf = b""
        self.log.append(("serve", time.time()))
        answers = {
            "nul": frame(0x31, b'{"a":1}\x00junk\n')
            + frame(0x32, b"e\x00rr\n") + frame(0x33, {"exit": 0}),
            "order": frame(0x31, b'{"o":1}\n') + frame(0x32, b"e1\n")
            + frame(0x31, b'{"o":2}\n') + frame(0x32, b"e2\n")
            + frame(0x33, {"exit": 0}),
            "osc": frame(0x31, b'{"schema":1}\x1b]52;c;cHduZWQ=\x07\x1b[2J'
                         b'\n{"t":"a\xc2\x9bb\xe2\x80\xaec"}\n')
            + frame(0x32, b"dch: \x1b]0;PWNED\x07x\n")
            + frame(0x33, {"exit": 0}),
            "dark": frame(0x33, {"exit": 0}),
            "late": frame(0x31, b'{"ok":1}\n') + frame(0x33, {"exit": 0}),
            "silent": frame(0x31, b'{"cut":'),
            "cut": frame(0x31, b'{"a":1}\n{"b":2}\n{"cut":')
            + frame(0x32, b"e-cut"),
            "hist": frame(0x31, self.out) + frame(0x33, {"exit": 0}),
            "esc": b"" if self.mode != "esc" else b"".join(frame(0x31, x[i:i + 60000]) for x in
                            [b'{"s":"' + b"\x01" * (3 << 20)
                             + b'"}\n{"after":1}\n'] for i in
                            range(0, len(x), 60000))
            + frame(0x33, {"exit": 0}),
            "crlf": frame(0x31, b'{"f":1}\r\n{"g":"a\rb"}\n{"h":\r2}\r\n')
            + frame(0x33, {"exit": 0}),
            "capcut": frame(0x31, b'{"ok":1}\n{"cut":"aaaa')
            + frame(0x33, {"exit": 2, "why": "cap"}),
            "whycut": frame(0x32, b"e-why")
            + frame(0x33, {"exit": 2, "why": "cap"}),
            "holdcut": frame(0x31, b'{"ok":1}\n{"cut":'),
            "crash": frame(0x31, b'{"ok":1}\n{"half":')
            + frame(0x32, b"e-half") + frame(0x33, {"exit": 137}),
            "crashnl": frame(0x31, b'{"ok":1}\n')
            + frame(0x32, b"e-whole\n") + frame(0x33, {"exit": 137}),
            "crashnone": frame(0x31, b'{"ok":1}\n')
            + frame(0x33, {"exit": 137}),
            "raw": b"" if self.mode != "raw" else b"".join(frame(0x31, x[i:i + 65536]) for x in
                            [b'{"s":"' + b"a" * (17 << 20) + b'"}\n']
                            for i in range(0, len(x), 65536))
            + frame(0x33, {"exit": 0})}
        try:
            while True:
                d = c.recv(65536)
                if not d:
                    return
                buf += d
                while len(buf) >= 5:
                    t, n = struct.unpack(">BI", buf[:5])
                    if len(buf) < 5 + n:
                        break
                    buf = buf[5 + n:]
                    if t == 0x08:
                        self.log.append(("0x08", time.time()))
                        if self.mode == "late":
                            time.sleep(0.4)
                        c.sendall(frame(0x18, {
                            "proto": "1.1", "server": "fake",
                            "ops": ["ctl", "ctl-cancel", "xray"]}))
                        self.log.append(("hello", time.time()))
                    elif t == 0x34 and self.mode in ("hold", "holdcut"):
                        c.sendall(frame(0x33, {"exit": 2, "why": "cancel"}))
                    elif t == 0x30 and self.mode == "slow":
                        pad = b"x" * 1000
                        c.sendall(b"".join(frame(0x31, b"".join(
                            b'{"n":%d,"p":"%s"}\n' % (i + j, pad)
                            for j in range(32))) for i in range(0, 1024, 32)))
                        time.sleep(1)
                        c.sendall(frame(0x31, b'{"last":1}\n')
                                  + frame(0x33, {"exit": 0}))
                    elif t == 0x30 and self.mode in answers:
                        if self.mode in ("dark", "cut", "late"):
                            self.said.append(c)
                        c.sendall(answers[self.mode])
                        if self.mode in ("dark", "cut", "late"):
                            time.sleep(0.2)
                            c.close()
                            return
        except OSError:
            return

    def shut(self, secs=10):
        """#279: until each connection it answered and closes is closed: a
        request sent before that goes to a socket closing with it unread
        (a reset, exit 7 lost), which dch serve never does 0.2 s after an
        answer (it keeps the connection warm for CTL_IDLE_MS)"""
        end = time.time() + secs
        while any(c.fileno() >= 0 for c in self.said) and time.time() < end:
            time.sleep(0.01)

    def close(self):
        self.sock.close()
        for c in self.conns:
            try:
                c.close()
            except OSError:
                pass


def nfds(pid):
    """pid's open descriptors, counted"""
    if os.path.isdir("/proc/%d/fd" % pid):
        return len(os.listdir("/proc/%d/fd" % pid))
    lsof = "/usr/sbin/lsof" if os.path.exists("/usr/sbin/lsof") else "lsof"
    return len(subprocess.run([lsof, "-p", str(pid)], capture_output=True,
                              text=True).stdout.splitlines())


def dial_cancel_checks(check, side, fake):
    """#226 (QA 1.56.0 LOW-10 residual): --requests reads stdin while it
    dials, so a {"cancel":N} for the request still dialling, or stdin's
    end, ends it "cancel" at once, not "lost" once the dial gives up. The
    host is dark (XFake "dark": the first connection answers, later ones
    get no hello), so a dial takes RM_ATTACH_MS, 5 s: the bounds are
    against that, with room for a loaded machine."""
    dark = "dch: q: unreachable: no answer within 5000 ms"
    cancel = [{"req": n, "exit": 2, "why": "cancel"} for n in range(4)]

    def dialling():
        """a --requests whose warm connection the dark host has closed:
        the next request dials"""
        f = fake("dark")
        rq = Requests(side(f.port), "q:x")
        rq.line()
        rq.send({"req": 1, "argv": ["--json"]})
        rq.until(1)
        time.sleep(0.5)	# the host's close reaches dch, quietly
        return f, rq

    # the dialling request's cancel; one for an id not running: nothing
    f, rq = dialling()
    t0 = time.time()
    rq.send({"req": 2, "argv": ["--json"]})
    time.sleep(0.3)
    rq.send({"cancel": 9}, {"cancel": 2})
    got = [json.loads(g) for g in rq.until(2, 30)]
    took = time.time() - t0
    check("#226: a cancel while its request dials ends it cancel, exit 2, "
          "at once, not lost when the 5 s dial gives up; a cancel for an id "
          "not running writes nothing", got == cancel[2:3] and took < 4,
          (got, took))
    # the same dark host after the cancel: the dial goes on, quietly; the
    # next request waits on it and is cancelled the same way; the one
    # after that ends lost when that one dial gives up
    rq.send({"req": 3, "argv": ["--json"]})
    time.sleep(0.3)
    t0 = time.time()
    rq.send({"cancel": 3})
    got = [json.loads(g) for g in rq.until(3, 30)]
    took = time.time() - t0
    rq.send({"req": 4, "argv": ["--json"]})
    got4 = [json.loads(g) for g in rq.until(4, 30)]
    rc, rest, err = rq.end()
    check("#226: the next request to the dark host after the cancel: its "
          "cancel too ends it at once; the one after ends lost when the one "
          "dial gives up, no dial of its own",
          got == cancel[3:4] and took < 3
          and got4 == [{"req": 4, "stderr": dark},
                       {"req": 4, "exit": UNREACHABLE_EXIT, "why": "lost"}]
          and f.n == 2 and rc == 0 and rest == b"",
          (got, took, got4, f.n, rc, rest, err))

    # a request queued behind the dialling one waits; the dialling one's
    # cancel ends it, the queued one then waits on the same dial, and its
    # cancel ends it too
    f, rq = dialling()
    t0 = time.time()
    rq.send({"req": 2, "argv": ["--json"]}, {"req": 3, "argv": ["--json"]})
    time.sleep(0.3)
    rq.send({"cancel": 2})
    got = [json.loads(g) for g in rq.until(2, 30)]
    rq.send({"cancel": 3})
    got += [json.loads(g) for g in rq.until(3, 30)]
    took = time.time() - t0
    rc, rest, err = rq.end()
    check("#226: a request queued behind the dialling one: the dialling "
          "one's cancel ends it at once, then the queued one's ends it",
          got == cancel[2:4] and took < 4 and f.n == 2 and rc == 0
          and rest == b"", (got, took, f.n, rc, rest, err))

    # stdin's end while a request dials, one queued behind it
    f, rq = dialling()
    rq.send({"req": 2, "argv": ["--json"]}, {"req": 3, "argv": ["--json"]})
    time.sleep(0.3)
    t0 = time.time()
    rc, rest, err = rq.end(30)
    took = time.time() - t0
    check("#226: stdin EOF while a request dials: it and the one queued "
          "behind it end cancel, exit 0, at once",
          rc == 0 and [json.loads(x) for x in rest.splitlines()]
          == cancel[2:4] and took < 4, (rc, rest, err, took))

    # a dial that ends as the cancel arrives, either side of it: each
    # request ends once, cancel or the host's exit 0, and no socket stays
    f = fake("late")
    rq = Requests(side(f.port), "q:x")
    rq.line()
    rq.send({"req": 1, "argv": ["--json"]})
    rq.until(1)
    f.shut()
    time.sleep(0.5)
    n0 = nfds(rq.p.pid)
    got = []
    for i, d in enumerate((0.1, 0.2, 0.3, 0.4, 0.5, 0.6)):
        rq.send({"req": 10 + i, "argv": ["--json"]})
        time.sleep(d)
        rq.send({"cancel": 10 + i})
        got.append([json.loads(g) for g in rq.until(10 + i, 30)])
        f.shut()	# #279: the host's close, then the next request dials
        time.sleep(0.3)
    rq.send({"req": 20, "argv": ["--json"]})
    last = [json.loads(g) for g in rq.until(20, 30)]
    f.shut()
    time.sleep(0.5)	# the host's close reaches dch
    n1 = nfds(rq.p.pid)
    rc, rest, err = rq.end()
    ends = [g[-1] for g in got if g]
    check("#226: a dial ending as its cancel arrives: one end line each, "
          "cancel or the host's exit 0, no descriptor left behind",
          all(len([x for x in g if "exit" in x]) == 1 for g in got)
          and all(e in ({"req": e["req"], "exit": 2, "why": "cancel"},
                        {"req": e["req"], "exit": 0, "why": None})
                  for e in ends) and len(ends) == 6
          and last[-1:] == [{"req": 20, "exit": 0, "why": None}]
          and n1 == n0 and rc == 0 and rest == b"",
          (got, last, n0, n1, rc, rest, err))


def robust_checks(dch, check, cenv, fakes, tmp):
    """#180: remote History's depth and duplicate rules (NIT-8, NIT-9); the
    one-shot remote --xray --json escapes a host's controls
    (LOW-6) and gives up on a host that never answers (LOW-10); --requests
    ends a request once even when its id is reused (LOW-8), keeps a NUL
    (LOW-9), the host's stdout/stderr order (NIT-4), bounds a silent host
    (LOW-10) and a dark host's dial once for the requests queued behind it
    (LOW-10). The host's ctl timeout is lowered to 1 ms on the client
    (DCH_CTL_TIMEOUT_MS, the test knob dch serve reads), so a silent host
    is lost after RM_ATTACH_MS, 5 s."""
    n = [0]
    last = {}

    def side(port, **kw):
        n[0] += 1
        cfg = os.path.join(tmp, "rbcfg-%d" % n[0])
        with open(cfg, "w") as f:
            f.write("remote_hosts = q=127.0.0.1:%d\n" % port)
        # #622: dch's probe steps (DCH_DEBUG), for a missed hello
        last["trace"] = os.path.join(tmp, "rbtrace-%d" % n[0])
        e = dict(cenv, DCH_CONFIG=cfg, DCH_DEBUG=last["trace"], **kw)
        e.pop("DCH_NO_REMOTE", None)
        return e

    def fake(mode, out=b""):
        f = XFake(mode, out)
        fakes.append(f)
        last["fake"] = f
        return f

    def check(msg, cond, extra="", check=check):
        """#622: a failure also prints the last fake's steps and dch's probe
        trace, wall clock both: which side was late with the hello"""
        if not cond and "fake" in last:
            try:
                with open(last.get("trace", "")) as tf:
                    tr = [x for x in tf.read().splitlines() if "probe" in x]
            except OSError:
                tr = []
            extra = "%s\nfake %s: %s\ndch trace: %s" % (
                extra, last["fake"].mode, last["fake"].log, tr[-12:])
        check(msg, cond, extra)

    # NIT-8, NIT-9: remote History keeps what a strict reader takes (objects
    # and arrays to 64 deep in a record, keys not counted) and drops a
    # record with any key twice in one object, read by dch or not
    def deep(d, o="{", c="}", k='"a":'):
        return (o + k) * (d - 1) + o + c + c * (d - 1) if o == "{" \
            else o * d + c * d
    f = fake("hist", (
        '[{"name":"k33","d":%s},{"name":"k64","d":%s},'
        '{"name":"k65","d":%s},{"name":"a64","d":%s},{"name":"a65","d":%s},'
        '{"name":"u1","x":1,"x":2},{"name":"u2","n":{"y":1,"y":2}},'
        '{"name":"u3","z":1,"\\u007a":2},{"name":"u4","l":[{"w":1,"w":1}]},'
        '{"name":"ok","x":1,"n":{"x":1},"l":[{"x":1},{"x":2}]}]'
        % (deep(33), deep(64), deep(65), deep(64, "[", "]"),
           deep(65, "[", "]"))).encode())

    def nodup(kv):
        if len({k for k, _ in kv}) != len(kv):
            raise ValueError("duplicate key")
        return dict(kv)
    r = dch(cenv, "--history", "--json", "--remote", "--hosts",
            "q=127.0.0.1:%d" % f.port)
    try:
        got = [x["name"] for x in json.loads(r.stdout, object_pairs_hook=nodup)
               if x.get("host") == "q"]
    except (ValueError, RecursionError) as e:
        got = [str(e)]
    check("NIT-8, NIT-9: remote History: 33 and 64 deep kept, 65 dropped; "
          "a key twice anywhere dropped; the document strict",
          r.returncode == 0 and got == ["k33", "k64", "a64", "ok"],
          (got, r.stderr))

    # LOW-6: one-shot --xray --json, every control a \u escape
    f = fake("osc")
    r = subprocess.run([DCH, "--xray", "q:x", "--json"], env=side(f.port),
                       capture_output=True, stdin=subprocess.DEVNULL,
                       timeout=20)
    check("LOW-6: one-shot --xray --json escapes a host's OSC 52, C1 and "
          "bidi, exit 0", r.returncode == 0
          and r.stdout == b'{"schema":1}\\u001b]52;c;cHduZWQ=\\u0007'
          b'\\u001b[2J\n{"t":"a\\u009bb\\u202ec"}\n'
          and r.stderr == b"dch: \\u001b]0;PWNED\\u0007x\n"
          and json.loads(r.stdout.splitlines()[1]) == {"t": "a\x9bb\u202ec"},
          r)

    # NIT-5 (Prosper's ruling): one-shot, the link lost mid-line: the whole
    # lines, the partial stdout line dropped, stderr's kept, exit 7
    f = fake("cut")
    r = subprocess.run([DCH, "--xray", "q:x", "--json"], env=side(f.port),
                       capture_output=True, stdin=subprocess.DEVNULL,
                       timeout=20)
    check("NIT-5: one-shot --xray, the link lost mid-line: whole lines out, "
          "the partial stdout line dropped, exit 7",
          r.returncode == UNREACHABLE_EXIT
          and r.stdout == b'{"a":1}\n{"b":2}\n'
          and r.stderr == b"e-cut\ndch: q: unreachable: the connection was "
          b"lost\n", r)

    f = fake("whycut")
    r = subprocess.run([DCH, "--xray", "q:x", "--json"], env=side(f.port),
                       capture_output=True, stdin=subprocess.DEVNULL,
                       timeout=20)
    check("#280: stopped by the host after an unfinished stderr line: "
          "on its own line", r.returncode == 2 and r.stderr ==
          b"e-why\ndch: q: --xray stopped by the host (cap)\n", r)

    # LOW-10: one-shot, a host that stops mid-line and never ends: exit 7
    # after 5 s, the partial line dropped (NIT-5)
    f = fake("silent")
    t0 = time.time()
    r = subprocess.run([DCH, "--xray", "q:x", "--json"],
                       env=side(f.port, DCH_CTL_TIMEOUT_MS="1"),
                       capture_output=True, stdin=subprocess.DEVNULL,
                       timeout=60)
    took = time.time() - t0
    check("LOW-10: one-shot --xray on a silent host: exit 7, no answer "
          "within 5001 ms, its partial line dropped", r.returncode == UNREACHABLE_EXIT
          and r.stderr == b"dch: q: unreachable: no answer within 5001 ms\n"
          and r.stdout == b"" and 4.5 < took < 40, (r, took))

    # LOW-10: --requests, the same silent host: exit 7 lost, once
    rq = Requests(side(f.port, DCH_CTL_TIMEOUT_MS="1"), "q:x")
    rq.line()
    t0 = time.time()
    rq.send({"req": 1, "argv": ["--json"]})
    got = [json.loads(g) for g in rq.until(1, 60)]
    took = time.time() - t0
    rc, rest, err = rq.end()
    check("LOW-10: --requests on a silent host: exit 7 lost after 5 s",
          got == [{"req": 1, "stderr": "dch: q: unreachable: no answer "
                   "within 5001 ms"},
                  {"req": 1, "exit": UNREACHABLE_EXIT, "why": "lost"}]
          and 4.5 < took < 40 and rc == 0 and rest == b"",
          (got, took, rc, rest, err))

    # LOW-10: a dark host: one dial for the requests queued behind it
    f = fake("dark")
    rq = Requests(side(f.port), "q:x")
    rq.line()
    rq.send({"req": 1, "argv": ["--json"]})
    got = [json.loads(g) for g in rq.until(1)]
    end = time.time() + 10
    while f.n < 1 and time.time() < end:
        time.sleep(0.05)
    time.sleep(0.5)	# the host's close reaches dch, quietly
    rq.send({"req": 2, "argv": ["--json"]}, {"req": 3, "argv": ["--json"]},
            {"cancel": 3})
    got2 = [json.loads(g) for g in rq.until(2, 30)]
    t2 = time.time()
    got3 = [json.loads(g) for g in rq.until(3, 30)]
    t3 = time.time()
    dark = "dch: q: unreachable: no answer within 5000 ms"
    check("LOW-10: a dark host's dial: its request exit 7 lost, the one "
          "queued behind it at once, with no dial of its own",
          got == [{"req": 1, "exit": 0, "why": None}]
          and got2 == [{"req": 2, "stderr": dark},
                       {"req": 2, "exit": UNREACHABLE_EXIT, "why": "lost"}]
          and got3 == [{"req": 3, "stderr": dark},
                       {"req": 3, "exit": UNREACHABLE_EXIT, "why": "lost"}]
          and t3 - t2 < 2 and f.n == 2 and rq.quiet(0.3),
          (got, got2, got3, t3 - t2, f.n))
    time.sleep(5.2)
    rq.send({"req": 4, "argv": ["--json"]})
    end = time.time() + 10
    while f.n < 3 and time.time() < end:
        time.sleep(0.05)
    check("LOW-10: past RM_ATTACH_MS the next request dials again",
          f.n == 3, f.n)
    rq.end(30)
    dial_cancel_checks(check, side, fake)	# #226

    # LOW-8: a reused id while it runs: busy as req null, one end for it
    f = fake("hold")
    rq = Requests(side(f.port), "q:x")
    rq.line()
    rq.send({"req": 1, "argv": ["--json"]}, {"req": 1, "argv": ["--json"]})
    a = rq.line()
    rq.send({"cancel": 1})
    got = rq.until(1)
    rc, rest, err = rq.end()
    check("LOW-8: a reused running id: busy with req null, then its one "
          "end line", a is not None	# #622: a missed hello, not a crash
          and json.loads(a) == {"req": None, "exit": 1, "why": "busy"}
          and [json.loads(g) for g in got]
          == [{"req": 1, "exit": 2, "why": "cancel"}]
          and rc == 0 and rest == b"", (a, got, rc, rest, err))

    # LOW-9: a NUL in a host line, stdout and stderr: kept as \u0000
    f = fake("nul")
    rq = Requests(side(f.port), "q:x")
    rq.line()
    rq.send({"req": 1, "argv": ["--json"]})
    got = rq.until(1)
    rq.end()
    check("LOW-9: a NUL in a host line: the whole line, \\u0000 for it",
          got == [b'{"req":1,"line":"{\\"a\\":1}\\u0000junk"}',
                  b'{"req":1,"stderr":"e\\u0000rr"}',
                  b'{"req":1,"exit":0,"why":null}'], got)

    # NIT-4: the host's order of stdout and stderr lines, in one read
    f = fake("order")
    rq = Requests(side(f.port), "q:x")
    rq.line()
    rq.send({"req": 1, "argv": ["--json"]})
    got = [json.loads(g) for g in rq.until(1)]
    rq.end()
    check("NIT-4: stdout and stderr lines in the host's order",
          got == [{"req": 1, "line": {"o": 1}}, {"req": 1, "stderr": "e1"},
                  {"req": 1, "line": {"o": 2}}, {"req": 1, "stderr": "e2"},
                  {"req": 1, "exit": 0, "why": None}], got)

    # #197 (QA 1.56.0 MED-R1): one-shot, a reader that stalls past the
    # quiet bound (5001 ms here) is not the host's silence: every line,
    # exit 0
    f = fake("slow")
    p = subprocess.Popen([DCH, "--xray", "q:x", "--json"],
                         env=side(f.port, DCH_CTL_TIMEOUT_MS="1"),
                         stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                         stderr=subprocess.PIPE)
    time.sleep(8)
    out, err = p.communicate(timeout=60)
    lines = out.splitlines()
    check("MED-R1: one-shot --xray, its reader stalled 8 s: all 1025 "
          "lines, exit 0", p.returncode == 0 and err == b""
          and len(lines) == 1025 and lines[-1] == b'{"last":1}',
          (p.returncode, len(lines), err))

    # ... and a reader that goes away still ends it at once (EPIPE: 0)
    p = subprocess.Popen([DCH, "--xray", "q:x", "--json"],
                         env=side(f.port, DCH_CTL_TIMEOUT_MS="1"),
                         stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                         stderr=subprocess.PIPE)
    first = p.stdout.readline()
    t0 = time.time()
    p.stdout.close()
    rc = p.wait(timeout=30)
    took = time.time() - t0
    check("MED-R1: one-shot --xray, its reader gone: exit 0 within the "
          "cancel's 3 s", rc == 0 and first.startswith(b'{"n":0,')
          and took < 4.5 and p.stderr.read() == b"", (rc, first[:20], took))
    p.stderr.close()

    # #197 (LOW-R2): a host line past 16 MiB once escaped is an error, not
    # a quiet exit 0 taken for a closed stdout
    f = fake("esc")
    r = subprocess.run([DCH, "--xray", "q:x", "--json"], env=side(f.port),
                       capture_output=True, stdin=subprocess.DEVNULL,
                       timeout=60)
    check("LOW-R2: a host line over 16 MiB escaped: exit 7, said, nothing "
          "of it written", r.returncode == UNREACHABLE_EXIT
          and r.stdout == b"" and r.stderr == b"dch: q: unreachable: it "
          b"sent a line over 16 MiB escaped\n",
          (r.returncode, r.stdout[:40], r.stderr[:200]))

    # #197 (NIT-R-A): a CR outside a string is JSON space and is dropped,
    # one in a string a \u escape: every line still JSON
    f = fake("crlf")
    r = subprocess.run([DCH, "--xray", "q:x", "--json"], env=side(f.port),
                       capture_output=True, stdin=subprocess.DEVNULL,
                       timeout=20)
    try:
        js = [json.loads(x) for x in r.stdout.splitlines()]
    except ValueError as e:
        js = [str(e)]
    check("NIT-R-A: CRLF and a CR between tokens dropped, a CR in a string "
          "\\u000d: each line JSON", r.returncode == 0
          and r.stdout == b'{"f":1}\n{"g":"a\\u000db"}\n{"h":2}\n'
          and js == [{"f": 1}, {"g": "a\rb"}, {"h": 2}], (r, js))

    # #197 (NIT-R-B): a host's cap and a cancel drop the partial line, as
    # a lost link does (NIT-5): whole lines or nothing
    f = fake("capcut")
    r = subprocess.run([DCH, "--xray", "q:x", "--json"], env=side(f.port),
                       capture_output=True, stdin=subprocess.DEVNULL,
                       timeout=20)
    check("NIT-R-B: a host's cap: the whole lines, the partial line "
          "dropped", r.returncode == 2 and r.stdout == b'{"ok":1}\n'
          and r.stderr == b"dch: q: --xray stopped by the host (cap)\n", r)
    f = fake("holdcut")
    p = subprocess.Popen([DCH, "--xray", "q:x", "--json"],
                         env=side(f.port), stdin=subprocess.DEVNULL,
                         stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    first = p.stdout.readline()
    p.send_signal(signal.SIGINT)
    out, err = p.communicate(timeout=20)
    check("NIT-R-B: Ctrl-C: the whole lines, the partial line dropped",
          first == b'{"ok":1}\n' and out == b""
          and p.returncode == -signal.SIGINT, (first, out, err,
                                               p.returncode))

    # QA 1.58.0 LOW-R7: the host's dch killed by a signal mid-line: the
    # partial stdout line dropped, as for a cut; said; exit 128 + N
    f = fake("crash")
    r = subprocess.run([DCH, "--xray", "q:x", "--json"], env=side(f.port),
                       capture_output=True, stdin=subprocess.DEVNULL,
                       timeout=20)
    check("LOW-R7: a host dch killed mid-line: the whole lines, the partial "
          "line dropped, said, exit 137", r.returncode == 137
          and r.stdout == b'{"ok":1}\n' and r.stderr == b"e-half\ndch: q: "
          b"--xray on the host ended by signal 9\n", r)
    # QA 1.60.0 NIT-R5: the message on its own line, no blank line before
    for m, e in (("crashnl", b"e-whole\n"), ("crashnone", b"")):
        r = subprocess.run([DCH, "--xray", "q:x", "--json"],
                           env=side(fake(m).port), capture_output=True,
                           stdin=subprocess.DEVNULL, timeout=20)
        check("NIT-R5: %s: the signal said on its own line, no blank line"
              % m, r.returncode == 137 and r.stderr == e +
              b"dch: q: --xray on the host ended by signal 9\n", r)

    # QA 1.58.0 NIT-R3: a raw host line over 16 MiB (no control in it) is
    # a line over 16 MiB, not "out of memory": exit 7, nothing written
    f = fake("raw")
    r = subprocess.run([DCH, "--xray", "q:x", "--json"], env=side(f.port),
                       capture_output=True, stdin=subprocess.DEVNULL,
                       timeout=60)
    check("NIT-R3: a raw host line over 16 MiB: exit 7, the line's size "
          "said, nothing written", r.returncode == UNREACHABLE_EXIT
          and r.stdout == b"" and r.stderr == b"dch: q: unreachable: it "
          b"sent a line over 16 MiB escaped\n",
          (r.returncode, r.stdout[:40], r.stderr[:200]))


class PutFake:
    """A host for --put-image (#951): its hello, then one 0x0a taken as
    `mode` says. The frame's length goes in self.len, the payload read in
    self.body, anything after the frame in self.extra; self.over is set at
    the connection's end. "ok" answers the empty 0x14; "late" after 1.5 s,
    other frames before it; "coded", "uncoded" and "busy" a 0x13; "early" a
    0x14 on the header, then the close once the frame is whole; "guard" a
    0x13 and the FIN on the header alone, as a server's receive guard does;
    "cut" the close on the header; "hold" reads no payload until self.go;
    "slow" a piece at a time; "mute" never answers; "big" a 0x14 over the
    client's limit; "refuse" a 0x13 before the hello."""

    def __init__(self, mode, hello=None):
        self.mode = mode
        self.hello = {"proto": "1.0", "server": "dch",
                      "ops": ["ctl", "paste_image"]} if hello is None \
            else hello
        self.len, self.body, self.extra = None, bytearray(), b""
        self.types, self.conns = [], []
        self.begun, self.go = threading.Event(), threading.Event()
        self.over = threading.Event()
        self.sock = socket.socket()
        if mode in ("hold", "slow"):  # little hides in the kernel
            self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 65536)
        self.sock.bind(("127.0.0.1", 0))
        self.sock.listen(4)
        self.port = self.sock.getsockname()[1]
        threading.Thread(target=self.loop, daemon=True).start()

    def loop(self):
        while True:
            try:
                c, _ = self.sock.accept()
            except OSError:
                return
            self.conns.append(c)
            threading.Thread(target=self.serve, args=(c,),
                             daemon=True).start()

    def exact(self, c, n):
        b = b""
        while len(b) < n:
            d = c.recv(n - len(b))
            if not d:
                raise EOFError
            b += d
        return b

    def serve(self, c):
        try:
            if self.mode == "refuse":
                c.sendall(frame(0x13, REFUSAL))
                c.shutdown(socket.SHUT_WR)
            while True:
                t, n = struct.unpack(">BI", self.exact(c, 5))
                self.types.append(t)
                if t == 0x0a:
                    break
                self.exact(c, n)
                if t == 0x08 and self.mode != "refuse":
                    c.sendall(frame(0x18, self.hello))
            self.len = n
            m = self.mode
            self.begun.set()
            if m == "guard":
                c.sendall(frame(0x13, {"message": "frame too large"}))
                c.shutdown(socket.SHUT_WR)
                self.go.wait(20)
            elif m == "cut":
                return
            elif m == "early":
                c.sendall(frame(0x14))
                time.sleep(0.5)  # it comes while the rest cannot be sent
            elif m == "hold":
                self.go.wait(30)
            while len(self.body) < n:
                d = c.recv(min(n - len(self.body), 65536))
                if not d:
                    return
                self.body += d
                if m == "slow":
                    time.sleep(0.03)
            if m in ("early", "guard"):
                return
            if m == "late":
                c.sendall(frame(0x10, b"noise") + frame(0x12, {"code": 0}))
                time.sleep(1.5)
            if m != "mute":
                c.sendall({
                    "coded": frame(0x13, REFUSAL),
                    "uncoded": frame(0x13, {"message": "no\x1b]0;P\x07"}),
                    "busy": frame(0x13, BUSY),
                    "big": struct.pack(">BI", 0x14, 2 << 20),
                }.get(m, frame(0x14)))
            while True:
                d = c.recv(65536)
                if not d:
                    return
                self.extra += d
        except (OSError, EOFError):
            pass
        finally:
            c.close()
            self.over.set()

    def close(self):
        self.go.set()
        self.sock.close()


def put_image_checks(check, cenv, fakes, tmp):
    """#951: dch --put-image <host>: the bytes arrive as one 0x0a, the exit
    is 0 only after the 0x14, every other outcome has its exit and --json
    line, a signal leaves the host a frame cut short and nothing else, and
    nothing of the image is on stdout, stderr or in the DCH_DEBUG trace."""
    mark = b"IMAGE-MARK-951\n"
    small = b"\x89PNG\r\n\x1a\n\0" + mark * 4001
    large = b"\x89PNG\r\n\x1a\n\0" + mark * 800000  # 12 MB
    trace = os.path.join(tmp, "puttrace")
    leaks = []

    def host(mode, hello=None):
        f = PutFake(mode, hello)
        fakes.append(f)
        return f

    def start(f, *args, stdin=subprocess.PIPE, **kw):
        # both signals ignored by the parent: dch must take them all the same
        def ign():
            signal.signal(signal.SIGTERM, signal.SIG_IGN)
            signal.signal(signal.SIGINT, signal.SIG_IGN)
        port = f if isinstance(f, int) else f.port
        return subprocess.Popen(
            [DCH, "--hosts", "h=127.0.0.1:%d" % port] + list(args),
            env=dict(cenv, DCH_DEBUG=trace, **kw), stdin=stdin,
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, preexec_fn=ign)

    def put(f, img, *args, **kw):
        p = start(f, *(args or ("--put-image", "h", "--json")), **kw)
        try:
            out, err = p.communicate(img, timeout=60)
        except subprocess.TimeoutExpired:
            p.kill()
            out, err = p.communicate()
        if img:
            with open(trace, "rb") as t:
                said = out + err + t.read()
            leaks.extend(x for x in (mark[:-1], mark[:8].hex().encode(),
                                     b"%d" % len(img)) if x in said)
        return p.returncode, out, err

    def bad(rc, code, msg, err=None):
        """a failure's exit, --json line and stderr"""
        return (rc, (json.dumps({"host": "h", "ok": False, "code": code,
                                 "message": msg}, separators=(",", ":"))
                     + "\n").encode(),
                ("dch: " + (err or "h: " + msg) + "\n").encode())

    good = (0, b'{"host":"h","ok":true}\n', b"")

    f = host("ok")
    r = put(f, large)
    f.over.wait(10)
    check("--put-image: one 0x0a, the bytes equal, nothing after it, exit 0",
          r == good and f.types == [0x08, 0x0a] and f.body == large
          and f.extra == b"", (r, f.types, len(f.body), f.extra[:40]))
    f = host("ok")
    r = put(f, small, "--put-image", "h:some:name")
    check("--put-image h:name without --json: the host's, nothing printed",
          r == (0, b"", b"") and f.body == small, r)
    r = put(host("ok"), small, "--json", "--put-image", "h:x")
    check("--put-image --json: \"host\" is the label alone", r == good, r)

    # stdin first: whole, within the limit, and only then a connection
    f = host("ok")
    p = start(f, "--put-image", "h")
    p.stdin.write(small[:1000])
    p.stdin.flush()
    time.sleep(0.7)
    early = len(f.conns)
    r = p.communicate(small[1000:], timeout=30)
    check("--put-image: nothing is dialled before stdin's end", early == 0
          and p.returncode == 0 and f.body == small, (early, r))
    most = bytes(32 << 20)
    f = host("ok")
    r = put(f, most)
    check("--put-image: 32 MiB exactly goes", r == good and f.body == most,
          (r, len(f.body)))
    f = host("ok")
    r = put(f, most + b"\0")
    check("--put-image: one byte more: exit 8, no connection",
          r == bad(8, "too_large", "the image is over 32 MiB")
          and not f.conns, r)
    r = put(f, b"")
    check("--put-image: empty stdin: exit 1, no connection",
          r == bad(1, "error", "no image on stdin") and not f.conns, r)
    d = os.open(tmp, os.O_RDONLY)
    r = put(f, None, stdin=d)
    os.close(d)
    check("--put-image: an unreadable stdin: exit 1, no connection",
          r == bad(1, "error", "stdin: Is a directory") and not f.conns, r)

    # the gate: "paste_image", or a Prosper ("server" absent on an old one)
    for hello, ok in (({"server": "prosper", "ops": []}, True), ({}, True),
                      ({"server": "dch", "ops": ["ctl"]}, False),
                      ({"server": "dch"}, False),
                      ({"server": 7}, False),
                      ({"server": "prosper-like-but-not"}, False)):
        f = host("ok", dict(hello, proto="1.0"))
        r = put(f, small)
        f.over.wait(10)
        check("--put-image, hello %s: %s" % (json.dumps(hello), "sent" if ok
              else "exit 6, nothing sent"),
              r == (good if ok else bad(UNSUPPORTED_EXIT, "unsupported",
                                        "does not take images"))
              and f.types == [0x08, 0x0a][:1 + ok], (r, f.types))

    # the host's answers
    t0 = time.time()
    r = put(host("late"), small)
    check("--put-image: a late 0x14 is waited for, other frames skipped",
          r == good and time.time() - t0 >= 1.5, (r, time.time() - t0))
    why = REFUSAL["message"]
    for m in ("coded", "refuse"):
        r = put(host(m), small)
        check("--put-image: a coded 0x13 (%s): exit 4" % m,
              r == bad(REFUSED_EXIT, "refused", why, "h refused: " + why), r)
    r = put(host("uncoded"), small)
    check("--put-image: an uncoded 0x13: exit 1, its message escaped",
          r == bad(1, "error", "no\\x1b]0;P\\x07"), r)
    r = put(host("busy"), small)
    check("--put-image: \"busy\" is no refusal: exit 1",
          r == bad(1, "error", BUSY["message"]), r)
    r = put(host("guard"), large)
    check("--put-image: a 0x13 with the frame half sent: its message, exit 1",
          r == bad(1, "error", "frame too large"), r)

    def lost(msg):
        return bad(UNREACHABLE_EXIT, "unreachable", msg,
                   "h: unreachable: " + msg)
    r = put(host("early"), large)
    check("--put-image: a 0x14 before the last byte is not the answer",
          r == lost("the connection was lost"), r)
    r = put(host("big"), small)
    check("--put-image: a reply over the client's limit: exit 7",
          r == lost("it sent a frame over the size limit"), r)
    r = put(host("cut"), large)
    check("--put-image: the link cut while sending: exit 7",
          r[0] == UNREACHABLE_EXIT and b'"code":"unreachable"' in r[1]
          and r[2].startswith(b"dch: h: unreachable: "), r)
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    r = put(port, small)
    check("--put-image: a closed port: exit 7",
          r == lost(os.strerror(errno.ECONNREFUSED)), r)
    r = put(host("ok", {"proto": "2.0"}), small)
    check("--put-image: a newer major: exit 1", r[0] == 1
          and b'"code":"error"' in r[1] and b"speaks protocol 2.0" in r[2], r)

    # the two limits (30 s, DCH_REMOTE_PUT_MS here)
    f = host("hold")
    r = put(f, large, DCH_REMOTE_PUT_MS="1000")
    f.go.set()
    check("--put-image: a host that stops reading: exit 7",
          r == lost("it took no data for 1000 ms"), r)
    r = put(host("mute"), small, DCH_REMOTE_PUT_MS="1000")
    check("--put-image: no 0x14 after the last byte: exit 7",
          r == lost("no answer within 1000 ms"), r)
    f = host("slow")
    t0 = time.time()
    r = put(f, large, DCH_REMOTE_PUT_MS="2500")
    dt = time.time() - t0
    check("--put-image: a slow reader past the limit in all, never still: "
          "exit 0", r == good and f.body == large and dt > 5, (r, dt))

    # signals
    for sig in (signal.SIGTERM, signal.SIGINT):
        f = host("hold")
        p = start(f, "--put-image", "h", "--json")
        p.stdin.write(large)
        p.stdin.close()
        p.stdin = None
        got = f.begun.wait(20)
        time.sleep(0.3)
        t0 = time.time()
        p.send_signal(sig)
        try:
            out, err = p.communicate(timeout=5)
        except subprocess.TimeoutExpired:  # it lives on: the check says so
            p.kill()
            out, err = p.communicate()
        dt = time.time() - t0
        f.go.set()
        over = f.over.wait(20)
        n = len(f.body)
        check("--put-image: %s halfway: dies of it at once; the host has a "
              "short frame and no more" % sig.name, got and over and dt < 5
              and p.returncode == -sig and (out, err) == (b"", b"")
              and f.len == len(large) and n < f.len
              and f.body == large[:n] and f.types == [0x08, 0x0a],
              (p.returncode, out, err, dt, f.len, n, f.types))
    f = host("ok")
    p = start(f, "--put-image", "h")
    p.stdin.write(small)
    p.stdin.flush()
    # sent until it dies: one before dch is up meets the parent's SIG_IGN
    end = time.time() + 20
    while p.poll() is None and time.time() < end:
        time.sleep(0.3)
        p.send_signal(signal.SIGTERM)
    if p.poll() is None:
        p.kill()
    rc = p.wait()
    p.stdin.close()
    check("--put-image: SIGTERM while reading stdin: dies of it, nothing "
          "dialled", rc == -signal.SIGTERM and not f.conns, rc)

    # usage and an unknown host
    r = put(f, small, "--put-image", "nope", "--json")
    check("--put-image: an unknown host: exit 1, said once", r[0] == 1
          and json.loads(r[1])["code"] == "error"
          and r[2] == b"dch: nope is not a known host (known: h)\n", r)
    r = put(f, small, "--put-image", ":x", "--json")
    check("--put-image :x: no label: exit 1", r[0] == 1
          and r[2] == b"dch: :x: not a host's label\n", r)
    r = put(f, small, "--put-image", "h" * 500, "--json")
    check("--put-image: a label over the limit: exit 1", r[0] == 1
          and r[2].endswith(b": not a host's label\n"), r)
    p = start(host("ok"), "--put-image", "h", "--json")
    p.stdout.close()  # nobody reads the line: the exit still counts
    p.stdin.write(small)
    p.stdin.close()
    try:
        rc = p.wait(20)
    except subprocess.TimeoutExpired:
        p.kill()
        rc = p.wait()
    check("--put-image --json into a closed pipe: still exit 0", rc == 0, rc)
    for a in (["--put-image"], ["--put-image", "--json"],
              ["--put-image", "h", "extra"],
              ["--host", "h", "--put-image", "h"],
              ["-a", "h:x", "--put-image", "h"]):
        r = put(f, None, *a, stdin=subprocess.DEVNULL)
        check("%s: usage, exit 1" % " ".join(a), r[0] == 1 and r[1] == b""
              and b"put-image" in r[2], r)
    check("--put-image: none of those connected", not f.conns, f.conns)
    with open(trace, "rb") as t:
        traced = b"probe h: connected" in t.read()
    check("--put-image: nothing of an image, its size included, on stdout, "
          "stderr or in the trace", traced and not leaks, (traced, leaks))


def row_key_checks(dch, check, senv, cenv, serve_at, fakes, tmp):
    """#952: a remote row hands on the host's other keys, by their names and
    types; absent, too long or of a wrong type: no key; null kept for group,
    group_manual and block; #961: claude_foreground, and state_reason cut to
    200 characters; the same from the cache once the host is gone."""
    block = {"type": "notes", "title": "T \u00e9", "beside": "s1"}
    use = {"window_s": 86400, "at": 1700000000, "source": "claude", "models": [
        {"model": "m \u202e", "input": 1, "output": 2, "cache_read": 3,
         "cache_write_5m": 4, "cache_write_1h": 5},
        {"model": "n", "input": 1, "output": 2, "cache_read": 3,
         "cache_write": 4}, {"model": "o", "input": 0, "output": 0,
                             "cache_read": 0}]}
    one = lambda **k: {"usage": dict(use, models=[  # noqa: E731
        dict({"model": "m", "input": 1, "output": 2, "cache_read": 3}, **k)])}
    full = {"activity": 1700000040, "agents": 0, "block": block,
            "claude_foreground": True, "effort": "high", "group": "Ops",
            "group_manual": "Core",
            "harness": "a \"title\" \u202e\u0085", "harness_source": "auto",
            "meta": {"prs": {"open": [
                {"url": "https://github.com/o/r/pull/5", "title": "\u202eT"}],
                "merged": 2}, "f": 1.5e3, "n": None},
            "meta_epoch": 1700000000, "model": "Opus 4.7", "questions": 3,
            "schedules": 0, "shells": 2, "state_reason": "Run \"x\"? \u202e",
            "usage": use}
    keys = set(full)
    nulls = {"group": None, "group_manual": None, "block": None}
    nest = lambda n: {"d": json.loads("[" * n + "]" * n)}  # noqa: E731
    # name: (what the host sends, the keys the row must have); a str is JSON
    rows = {
        "full": (full, full),
        "bare": ({}, {}),
        "nulls": (nulls, nulls),
        "allnull": ({k: None for k in keys}, nulls),
        "strs": ({k: "7" for k in keys},
                 {k: "7" for k in ("harness", "harness_source", "model",
                                   "effort", "group",
                                   "group_manual", "state_reason")}),
        "nums": ({k: 7 for k in keys},
                 {k: 7 for k in ("activity", "agents", "meta_epoch",
                                 "questions", "schedules", "shells")}),
        "lists": ({k: [1] for k in keys}, {}),
        "objs": ({k: {} for k in keys}, {"meta": {}}),
        "bools": ({k: True for k in keys}, {"claude_foreground": True}),
        "neg": ({k: -1 for k in keys}, {}),
        "frac": ({k: 1.5 for k in keys}, {}),
        "huge": ('"agents":%s,"shells":1e999,"questions":9223372036854775807'
                 % ("9" * 400), {"questions": 2 ** 63 - 1}),
        "long": ({k: "x" * 256 for k in ("harness", "model", "effort",
                                         "group", "group_manual")}, {}),
        "fits": ({k: "x" * 255 for k in ("harness", "group")},
                 {k: "x" * 255 for k in ("harness", "group")}),
        "src31": ({"harness": "h", "harness_source": "x" * 31},
                  {"harness": "h", "harness_source": "x" * 31}),
        "src32": ({"harness": "h", "harness_source": "x" * 32},
                  {"harness": "h"}),
        "nogrp": ({"group": "", "group_manual": ""}, {}),
        "ctl": ({"model": "\x1b[2J\x7f\u009b", "group": "\n\u2028"},
                {"model": "\x1b[2J\x7f\u009b", "group": "\n\u2028"}),
        "dupkey": ('"group":"a","group":"b","model":"m"', {"model": "m"}),
        "dupmeta": ('"meta":{"a":1,"b":{"c":1,"\\u0063":2}},"agents":1',
                    {"agents": 1}),
        "deepok": ({"meta": nest(64)}, {"meta": nest(64)}),
        "deep": ({"meta": nest(65)}, {}),
        "big": ({"meta": {"k": "x" * 32759}, "agents": 1},
                {"meta": {"k": "x" * 32759}, "agents": 1}),
        "toobig": ({"meta": {"k": "x" * 32760}, "agents": 1}, {"agents": 1}),
        # 2 bytes each raw, 6 once escaped: past the cap only then
        "escbig": ('"meta":{"k":"%s"}' % ("\u0085" * 6000), {}),
        "metanum": ('"meta":{"n":1e999}', {}),
        "metasur": ('"meta":{"s":"\\ud800"}', {}),
        "strsur": ('"model":"\\ud800","effort":"a\\u0000b"', {}),
        "blkmin": ({"block": {"type": "t-1", "more": [1]}},
                   {"block": {"type": "t-1", "title": "", "beside": ""}}),
        "blktype": ({"block": {"type": "A b", "title": "", "beside": ""}}, {}),
        "blkempty": ({"block": {"type": "", "title": "", "beside": ""}}, {}),
        "blktlong": ({"block": {"type": "t" * 33}}, {}),
        "blktitle": ({"block": {"type": "t", "title": 1}}, {}),
        "blkbig": ({"block": {"type": "t", "title": "x" * 481}}, {}),
        "blkbeside": ({"block": {"type": "t", "beside": None}}, {}),
        "blkblong": ({"block": {"type": "t", "beside": "x" * 256}}, {}),
        "fgfalse": ({"claude_foreground": False}, {"claude_foreground": False}),
        "fgstr": ({"claude_foreground": "true"}, {}),
        "why200": ({"state_reason": "\U0001f600" * 200},
                   {"state_reason": "\U0001f600" * 200}),
        "whycut": ({"state_reason": "x" * 199 + "\u00e9" * 9},
                   {"state_reason": "x" * 199 + "\u00e9"}),
        "whyhuge": ({"state_reason": "\u20ac" * 100000},
                    {"state_reason": "\u20ac" * 200}),
        "whyesc": ('"state_reason":"%s"' % ("\\u001b" * 201),
                   {"state_reason": "\x1b" * 200}),
        "whyempty": ({"state_reason": ""}, {}),
        "whysur": ('"state_reason":"\\ud800"', {}),
        "whydup": ('"state_reason":"a","state_reason":"b"', {}),
        "usenone": ({"usage": dict(use, models=[])},
                    {"usage": dict(use, models=[])}),
        "usemore": (one(price=[1]), one()),
        "use16": ({"usage": dict(use, models=one()["usage"]["models"] * 16)},
                  {"usage": dict(use, models=one()["usage"]["models"] * 16)}),
        "use17": ({"usage": dict(use, models=one()["usage"]["models"] * 17)},
                  {}),
        "usesrc": ({"usage": dict(use, source="other")}, {}),
        "useat": ({"usage": dict(use, at=-1)}, {}),
        "useatstr": ({"usage": dict(use, at="1")}, {}),
        "usewin": ({"usage": dict(use, window_s=0)}, {}),
        "usemods": ({"usage": dict(use, models={})}, {}),
        "usemod": ({"usage": dict(use, models=[1])}, {}),
        "useneg": (one(cache_write=-1), {}),
        "usefrac": (one(output=1.5), {}),
        "usenull": (one(cache_read=None), {}),
        "usegone": ('"usage":{"window_s":1,"at":1,"source":"codex",'
                    '"models":[{"model":"m","input":1,"output":2}]}', {}),
        "usename": (one(model=""), {}),
        "uselong": (one(model="x" * 65), {}),
    }
    raw = []
    for n, (sent, _) in rows.items():
        s = sent if isinstance(sent, str) else json.dumps(
            sent, ensure_ascii=n == "ctl")[1:-1]
        raw.append('{"name":"%s"%s}' % (n, "," + s if s else ""))
    f = Fake("list", rows=("[" + ",".join(raw) + "]").encode())
    fakes.append(f)

    def remote(host, port, ok):
        """The output once ok(it), as `listed` waits: the 300 ms box."""
        end = time.time() + 10
        while True:
            r = dch(cenv, "--ls-json", "--remote", "--hosts",
                    "%s=127.0.0.1:%d" % (host, port))
            if ok(r.stdout) or time.time() > end:
                return r.stdout
            time.sleep(0.2)

    old = ["name", "alias", "host", "state", "stale", "cwd"]
    for stale in (False, True):
        if stale:
            f.close()
        out = remote("rk", f.port, lambda o: '"stale":%s' % (
            "true" if stale else "false") in o)
        got = {x["name"]: x for x in json.loads(out) if "host" in x}
        how = "from the cache" if stale else "fresh"
        for n, (_, want) in rows.items():
            row = got.get(n, {"missing": 1})
            check("#952: %s, row %s: its keys and no other" % (how, n),
                  row.get("stale") is stale and
                  {k: v for k, v in row.items() if k not in old} == want
                  and [type(row[k]) for k in want] ==
                  [type(v) for v in want.values()], str(row)[:600])
        check("#952: %s: a row with none of the keys is 1.304.0's, byte for "
              "byte" % how, '{"name":"bare","alias":"","host":"rk","state":"",'
              '"stale":%s,"cwd":null}' % ("true" if stale else "false") in out)
        check("#952: %s: no raw control or bidi byte in the output" % how,
              not re.search("[\x00-\x09\x0b-\x1f\x7f-\x9f\u2028\u202e]", out))
        check("#952: %s: cwd stays last" % how,
              list(got.get("full", {}))[-1:] == ["cwd"], got.get("full"))

    # 9 hosts of 1 MB each: past the 8 MiB the cache may have, so the last
    # ones are left out of it and the rest still load
    many = [Fake("list", rows=[{"name": "m%02d" % i, "meta": {"k": "x" * 32000}}
                               for i in range(31)]) for _ in range(9)]
    fakes.extend(many)
    env = dict(cenv, DCH_REMOTE_BOX_MS="5000")
    args = ("--ls-json", "--remote", "--hosts", ",".join(
        "m%d=127.0.0.1:%d" % (i, m.port) for i, m in enumerate(many)))
    n = [json.loads(dch(env, *args).stdout)]
    for m in many:
        m.close()
    n.append(json.loads(dch(env, *args).stdout))
    n = [[x for x in v if x.get("host", "")[:1] == "m"] for v in n]
    check("#952: more metas than the cache may hold: the rows that fit are "
          "still cached", len(n[0]) == 279 and 200 < len(n[1]) < 279 and
          all(x["stale"] and "meta" in x for x in n[1]),
          [len(v) for v in n])

    # dch serve's own rows, end to end
    with open(senv["DCH_CONFIG"], "a") as c:
        c.write("\ngroup = Ops = ^rk-ops$\ngroup = Core = ^rk-none$\n")
    dch(senv, "--spawn", "rk-ops", "--size", "80x24", "--", "/bin/sh")
    dch(senv, "--spawn", "rk-block", "--block", "notes", "--block-title",
        "My notes", "--block-beside", "rk-ops", "--size", "80x24", "--",
        "/bin/sh")
    dch(senv, "--group-set", "rk-block", "Core")
    port = serve_at(os.path.join(tmp, "rk-serve.log"))
    out = remote("srv", port, lambda o: '"rk-block"' in o and '"rk-ops"' in o)
    got = {x["name"]: x for x in json.loads(out) if x.get("host") == "srv"}
    three = lambda n: {k: got.get(n, {}).get(k, "absent")  # noqa: E731
                       for k in ("group", "group_manual", "block")}
    check("#952: dch serve: a session in a group by pattern, block null",
          three("rk-ops") == {"group": "Ops", "group_manual": None,
                              "block": None}, out)
    check("#952: dch serve: a block in a group by hand",
          three("rk-block") == {"group": "Core", "group_manual": "Core",
                                "block": {"type": "notes", "title": "My notes",
                                          "beside": "rk-ops"}}, out)


def manage_checks(dch, check, senv, cenv, serve_at, fakes, tmp):
    """#960: --restart --include-agents, --group-set, --stop-shell and
    --view-agent on a host, by --host and by host:name: end to end on a dch
    serve with a fake Claude; the refused forms, with nothing sent; a host
    without "ctl-manage", and one without "create"."""
    ops = ["create", "create_group", "ctl", "ctl-cancel", "ctl-manage",
           "watch", "xray"]
    good = [["--restart", "@", "--include-agents", "--json"],
            ["--group-set", "@", "Ops", "--json"],
            ["--group-set", "@", "--auto", "--json"],
            ["--stop-shell", "@", "bsh1", "--json"],
            ["--view-agent", "@", "a1", "--json"],
            ["--view-agent", "@", "main", "--json"]]

    def both(port, a):
        """a run as `--host q` and as q:<name>, one after the other"""
        H = ["--hosts", "q=127.0.0.1:%d" % port]
        for how, pre, at in (("--host", ["--host", "q"], "x"),
                             ("host:name", [], "q:x")):
            yield how, dch(cenv, *H, *pre, *[
                x.replace("@", at) if x in ("@", "@2") else x for x in a])

    def fake(o):
        f = Fake("ctllist", ops=o)
        fakes.append(f)
        return f

    f = fake(ops)
    for a in good:
        for how, r in both(f.port, a):
            sent = [json.loads(b).get("argv") for b in f.bodies]
            f.bodies.clear()
            check("#960: %s by %s: sent as typed, the host off"
                  % (" ".join(a), how), r.returncode == 3 and
                  sent == [[x.replace("@", "x") for x in a]], (r, sent))
    for a in MANAGE_BAD:
        for how, r in both(f.port, a):
            if "@" not in a and how == "host:name":
                f.bodies.clear()
                continue	# names no host: a local command
            check("#960: %s by %s: refused here, nothing sent"
                  % (" ".join(map(repr, a)), how),
                  r.returncode in (1, 2) and r.stderr and not f.bodies,
                  (r, f.bodies))
            f.bodies.clear()
    old = fake([o for o in ops if o != "ctl-manage"])
    shut = fake([o for o in ops if not o.startswith("create")])
    for a in good:
        for how, r in both(old.port, a):
            check("#960: %s by %s, a host without ctl-manage: exit 6"
                  % (" ".join(a), how), r.returncode == UNSUPPORTED_EXIT and
                  r.stderr == "dch: q: does not support %s (needs dch serve "
                  "1.307.0+)\n" % a[0] and not old.bodies, r)
        for how, r in both(shut.port, a):
            check("#960: %s by %s, a host without --allow-create: %s"
                  % (" ".join(a), how, "exit 6" if a[0] == "--restart"
                     else "sent"),
                  r.returncode == UNSUPPORTED_EXIT and not shut.bodies and
                  r.stderr == "dch: q: --restart is off there (needs dch "
                  "serve --allow-create)\n" if a[0] == "--restart"
                  else r.returncode == 3 and len(shut.bodies) == 1, r)
            shut.bodies.clear()

    r = dch(cenv, "--stop-shell", "zz:gone", "b1", "--json")
    check("#960: --stop-shell with a host nobody knows: no_session",
          r.returncode == 1 and '"reason":"no_session"' in r.stdout, r)

    # end to end
    fb, fc = os.path.join(tmp, "mbin"), os.path.join(tmp, "mfc")
    menv = dict(senv, FAKE_CLAUDE_DIR=fc, DCH_AGENT_SETTLE_MS="300",
                PATH="%s:%s" % (fb, senv["PATH"]))

    def run(*a):
        return dch(menv, *a)

    start, events, typed, wait, version = manage_claude(
        run, senv["HOME"], fc, fb)
    with open(senv["DCH_CONFIG"], "a") as cf:
        cf.write("\ngroup = Ops = ^mg-nomatch$\n")
    port = serve_at(os.path.join(tmp, "serve-manage.log"), "--allow-create",
                    **{k: v for k, v in menv.items() if senv.get(k) != v})
    V = "2.1.332"
    version(V)
    agents = [{"id": i, "type": "general-purpose", "desc": d,
               "state": "running", "bg": True, "shells": 1}
              for i, d in (("a1", "Explore the parser"),
                           ("a2", "Write the tests"))]
    up = start("x", tasks={"version": V, "agents": agents, "rows": [
        {"label": a["desc"], "id": a["id"], "kind": "agent"}
        for a in agents]})
    lite = run("--read", "x").returncode == 3

    def row():
        return ([r for r in json.loads(run("--ls-json").stdout or "[]")
                 if r["name"] == "x"] or [{}])[0]

    def jl(r):
        try:
            return json.loads(r.stdout.splitlines()[-1])
        except (ValueError, IndexError):
            return {}

    got = [(jl(r), row().get("group_manual"))
           for _, r in both(port, ["--group-set", "@", "ops", "--json"])]
    check("#960: --group-set on a host, both ways: Ops",
          all(j.get("result") == "ok" and j.get("group") == "Ops" and
              g == "Ops" for j, g in got), got)
    got = [(jl(r), row().get("group_manual"))
           for _, r in both(port, ["--group-set", "@", "--auto", "--json"])]
    check("#960: --group-set --auto on a host, both ways: no group",
          all(j.get("result") == "ok" and g is None for j, g in got), got)
    if not lite:
        wait(lambda: len(row().get("shells") or []) == 2)
        ids = sorted(s["id"] for s in row().get("shells") or [])
        H = ["--hosts", "q=127.0.0.1:%d" % port]
        got = [dch(cenv, *H, *a) for a in (
            ["--host", "q", "--stop-shell", "x", "bsha1", "--json"],
            ["--stop-shell", "q:x", "bsha2", "--json"])]
        check("#960: --stop-shell on a host, both ways: ok, the shells gone",
              up and ids == ["bsha1", "bsha2"] and
              all(r.returncode == 0 and jl(r).get("result") == "ok"
                  for r in got) and not row().get("shells"), (ids, got))
        got = [dch(cenv, *H, *a) for a in (
            ["--host", "q", "--view-agent", "x", "a1", "--json"],
            ["--view-agent", "q:x", "a2", "--json"])]
        check("#960: --view-agent on a host, both ways: switched",
              all(r.returncode == 0 and jl(r).get("result") == "switched"
                  for r in got), [jl(r) for r in got])
    run("-k", "x")
    for k, (how, a) in enumerate(() if lite else (
            ("--host", ["--host", "q", "--restart", "mg-r0"]),
            ("host:name", ["--restart", "q:mg-r1"]))):
        n = "mg-r%d" % k
        version("1.0.0")
        up = start(n)
        version("2.0.0")
        r = dch(cenv, "--hosts", "q=127.0.0.1:%d" % port, *a,
                "--include-agents", "--json", timeout=90)
        st = events(n, "start")
        check("#960: --restart --include-agents on a host by %s: Claude back "
              "on its id" % how, up and r.returncode == 0 and
              jl(r).get("result") == "ok" and len(st) == 2 and
              st[0]["sid"] == st[1]["sid"], (r, st, typed(n)))
        run("-k", n)


def groups_checks(dch, check, cenv, fakes):
    """#975: --group-rename and --group-edit with --host: each form sent byte
    for byte, the host's answer and exit as they come; every other form
    refused with nothing dialled; a host without "ctl-groups"; no host."""
    ops = ["ctl", "ctl-cancel", "ctl-groups", "watch"]

    def fake(o, mode="ctllist"):
        f = Fake(mode, ops=o)
        fakes.append(f)
        return f, ["--hosts", "q=127.0.0.1:%d" % f.port]

    def show(a):
        return " ".join(repr(x[:24]) for x in a)

    f, Q = fake(ops)
    for a in GROUPS_GOOD:
        for ok in (True, False):
            out = (b'{"old":"Ops","new":"\xc3\xa9","moved":2,'
                   if a[0] == "--group-rename" else
                   b'{"name":"Ops","edit":"pattern",') + (
                   b'"result":"ok","reason":""}\n' if ok else
                   b'"result":"failed","reason":"no_group"}\n')
            f.says = frame(0x31, out) + frame(0x33, {"exit": 0 if ok else 1})
            f.bodies.clear()
            r = dch(cenv, *Q, "--host", "q", *a)
            sent = [json.loads(b) for b in f.bodies]
            check("#975: %s, %s: sent as typed, the answer and exit as they "
                  "come" % (show(a), "ok" if ok else "failed"),
                  sent == [{"argv": a}] and r.stdout == out.decode() and
                  r.returncode == (0 if ok else 1) and r.stderr == "",
                  (r, sent))
    R, E = "--group-rename", "--group-edit"
    names = ["", "x" * 33, "é" * 17, "a=b", "a\tb", "a\nb", "a\x7fb",
             "a\u0085b", b"a\xffb", "-ops"]
    bad = [[R, n, "b", "--json"] for n in names] + [
        [R, "a", n, "--json"] for n in names] + [
        [E, n, "--add", "--json"] for n in names] + [
        [E, "a", "--pattern", p, "--json"] for p in (
            "x" * 513, "é" * 257, "a\nb", "a\x1bb", "a\u009bb", b"\xc3")] + [
        [E, "a", "--color", c, "--json"] for c in (
            "", "red", "#fff", "#12345g", "#1234567", "1234567", "None",
            "#12345\n", "#ff8800x")] + [
        # no --json, or not last (the text form of --group-set on a host)
        [R, "a", "b"], [R, "--json", "a", "b"], [R, "a", "--json"],
        [R, "a", "b", "c", "--json"], [R, "a", "b", "--json", "--json"], [R],
        [E, "a", "--add"], [E, "a", "--json", "--add"], [E, "a", "--json"],
        [E, "a", "--pattern", "--json"], [E, "a", "--pattern", "x"],
        [E, "a", "--color", "--json"], [E, "a", "--add", "x", "--json"],
        [E, "a", "--add", "--delete", "--json"], [E, "--add", "--json"],
        [E, "a", "--auto", "--json"], [E],
        [R, "a", "b", "c"], [E, "a", "--add", "x"]]
    f.conns.clear()
    for a in bad:
        r = dch(cenv, *Q, "--host", "q", *a)
        check("#975: %s: refused here, the host not dialled" % show(a),
              r.returncode in (1, 2) and r.stderr.startswith("dch: ") and
              r.stdout == "" and not f.conns, (r, f.conns))
        f.conns.clear()
    r = dch(cenv, *Q, "--host", "q", R, "a", "--json")
    check("#977: with --host the usage has --json without brackets",
          r.stderr == "dch: usage: dch --host <h> --group-rename <old> <new> "
          "--json\n", r)
    r = dch(cenv, *Q, "--host", "q", "--cwd", "/", E, "a", "--add", "--json")
    check("#975: --cwd does not go with it", r.returncode == 1 and
          "--cwd only works with --spawn" in r.stderr and not f.conns, r)
    old, Q6 = fake([o for o in ops if o != "ctl-groups"] + ["ctl-manage"])
    for a in (GROUPS_GOOD[0], GROUPS_GOOD[2]):
        r = dch(cenv, *Q6, "--host", "q", *a)
        check("#975: %s, a host without ctl-groups: exit 6, nothing sent"
              % a[0], r.returncode == UNSUPPORTED_EXIT and not old.bodies and
              r.stdout == "" and r.stderr == "dch: q: does not support %s "
              "(needs a newer Prosper there, not dch serve)\n" % a[0],
              (r, old.bodies))
    # no --host: a group's name never routes, "q:Ops" is a local one
    for a in ([E, "q:Ops", "--add", "--json"], [E], [E, "Ops", "--pattern",
              "x", "--json", "--host", "q"]):
        r = dch(cenv, *Q, *a)
        check("#975: %s without a host: refused, says why" % show(a),
              r.returncode == 2 and r.stdout == "" and not f.conns and
              r.stderr == "dch: --group-edit needs --host <h> before it: the "
              "groups here are the config's `group` lines\n", (r, f.conns))
    r = dch(cenv, *Q, R, "q:Ops", "Core", "--json")
    check("#975: --group-rename q:Ops without --host: the local verb",
          r.returncode == 1 and r.stdout == '{"old":"q:Ops","new":"Core",'
          '"moved":0,"result":"failed","reason":"no_group"}\n' and
          not f.conns, (r, f.conns))


def hosts_checks(dch, check, cenv, fakes):
    """#954: --ls-json --remote --with-hosts: {"sessions", "hosts"}, each host
    with the groups its answer to one 0x2f says. Each value is bounded and of
    its type, else left out; whatever comes of the 0x2f, the rows stand; a
    host that is down keeps its cached groups, one that refuses does not."""
    def grp(i, **kw):
        return dict({"id": i, "name": i.upper(), "pattern": "^" + i}, **kw)

    said = lambda *g, **kw: dict({"groups": list(g)}, **kw)  # noqa: E731
    a = grp("a", color="#ff8800")
    one = {"groups": [a], "groups_updated": 5}
    good = frame(0x14, said(a, updated=5))
    n17 = [grp("g%02d" % i) for i in range(17)]
    odd = "\x1b[2J\x7f\u009b\u202e\u2066\u2028\n\"\\"
    # name: (the answer to its 0x2f, the groups and groups_updated wanted):
    # bytes are the frames, b"" closes, a str is a 0x14's body
    cases = {
        "full": (said(a, grp("b"), grp("c", color=""), updated=1700000000000),
                 {"groups": [a, grp("b"), grp("c")],
                  "groups_updated": 1700000000000}),
        "none": (said(updated=0), {"groups": [], "groups_updated": 0}),
        "empty": ({}, {}),
        "noupd": (said(a), {"groups": [a]}),
        "onlyupd": ({"updated": 5}, {"groups_updated": 5}),
        "gnull": ({"groups": None, "updated": 5}, {"groups_updated": 5}),
        "gobj": ({"groups": {"id": "a", "name": "A"}}, {}),
        "gstr": ({"groups": "a"}, {}),
        # the stream's shape is not this answer's
        "nested": ({"groups": said(a, updated=5)}, {}),
        "types": (said("s", 7, None, [grp("a")], {}, grp("a", id=1),
                       grp("a", name=None), {"id": "a"}, {"name": "A"},
                       grp("a", id=""), grp("a", name=""),
                       grp("p", pattern=1, color=[]),
                       grp("q", pattern=None, color={}, more=1)),
                  {"groups": [{"id": "p", "name": "P"},
                              {"id": "q", "name": "Q"}]}),
        "nopat": (said({"id": "a", "name": "A"}, grp("b", pattern="")),
                  {"groups": [{"id": "a", "name": "A"},
                              grp("b", pattern="")]}),
        "fits": (said(grp("i" * 255, name="n" * 255, pattern="p" * 1024,
                          color="c" * 255), grp("\u00e9" * 127)),
                 {"groups": [grp("i" * 255, name="n" * 255,
                                 pattern="p" * 1024, color="c" * 255),
                             grp("\u00e9" * 127)]}),
        "long": (said(grp("i" * 256, name="n"), grp("a", name="n" * 256),
                      grp("\u00e9" * 128, name="n"),
                      grp("a", pattern="p" * 1025, color="c" * 256)),
                 {"groups": [{"id": "a", "name": "A"}]}),
        "g17": (said(*n17), {"groups": n17[:16]}),
        "g17bad": (said({}, 1, *n17), {"groups": n17[:16]}),
        "dup": ('{"groups":[{"id":"a","id":"b","name":"n"},{"id":"a","name":'
                '"n","n\\u0061me":"m"},{"id":"c","name":"n","pattern":"p",'
                '"pattern":"p","color":"x","c\\u006flor":"y"}],"updated":1,'
                '"updated":1}', {"groups": [{"id": "c", "name": "n"}]}),
        "dupgroups": ('{"groups":[],"groups":[],"updated":3}',
                      {"groups_updated": 3}),
        "ctl": (json.dumps(said(grp("a", name=odd, pattern=odd, color=odd)),
                           ensure_ascii=False),
                {"groups": [grp("a", name=odd, pattern=odd, color=odd)]}),
        "sur": ('{"groups":[{"id":"\\ud800","name":"n"},{"id":"a","name":'
                '"\\udc00"},{"id":"a\\u0000","name":"n"},{"id":"a","name":"A"'
                ',"pattern":"\\ud800","color":"x\\u0000"}]}',
                {"groups": [{"id": "a", "name": "A"}]}),
        "uneg": ('{"updated":-1}', {}),
        "ufrac": ('{"updated":1.5}', {}),
        "uexp": ('{"updated":1e3}', {}),
        "umax": ('{"updated":9223372036854775807}',
                 {"groups_updated": 9223372036854775807}),
        "uhuge": ('{"updated":9223372036854775808}', {}),
        "ustr": ('{"groups":[],"updated":"5"}', {"groups": []}),
        "ubool": ('{"updated":true}', {}),
        "unull": ('{"updated":null}', {}),
        "cut": ('{"groups":[', {}),
        "nobody": ("", {}),
        "array": ("[]", {}),
        "nul": ('{"groups":[],"x":"\0"}', {}),
        "aftnul": ('{"groups":[]}\0', {}),
        "toobig": (struct.pack(">BI", 0x14, 2 << 20), {}),
        "err": (frame(0x13, {"message": "no"}), {}),
        "coded": (frame(0x13, REFUSAL), {}),
        "closes": (b"", {}),
        # other frames first; the list again is not taken twice
        "later": (frame(0x55, b"junk") + frame(0x11, []) + good, one),
        "early": (good, one),  # and a 0x14 ahead of its list: not the answer
        "norows": (good, one),
        "noop": (good, {}),
    }
    byname, hosts = {}, []
    for n, (ans, _) in reversed(cases.items()):
        f = Fake("list", rows=[] if n == "norows" else [{"name": "r-" + n}],
                 ops=["ctl", "watch"] if n == "noop" else
                 ["ctl", "watch", "groups"])
        f.groups = ans if isinstance(ans, bytes) else frame(
            0x14, ans.encode() if isinstance(ans, str) else ans)
        if n == "early":
            f.first = frame(0x14, said(grp("no")))
        fakes.append(f)
        byname[n] = f
        hosts.append("%s=127.0.0.1:%d" % (n, f.port))
    env = dict(cenv, DCH_REMOTE_BOX_MS="8000")
    plain = ("--ls-json", "--remote", "--hosts")
    flag = ("--ls-json", "--with-hosts", "--remote", "--hosts")
    asked = lambda f: [b for t, b in f.seen if t == 0x2f]  # noqa: E731

    def js(text):
        """text's value, {} for what is not JSON"""
        try:
            return json.loads(text)
        except ValueError:
            return {}

    def rows(out):
        return js(out).get("sessions", [])

    def entries(out):
        """{host: its entry}; {} for an output that is not the object; the
        fakes' one address checked and taken off, an entry without it left out
        (#966)"""
        try:
            o = json.loads(out)
            if list(o) != ["sessions", "hosts"] or out.count("\n") != 1:
                return {}
            return {h["host"]: h for h in o["hosts"]
                    if h.pop("addr", 0) == "127.0.0.1"}
        except (ValueError, TypeError):
            return {}

    r1 = dch(env, *flag, ",".join(hosts))
    wire = {n: asked(f) for n, f in byname.items()}
    p = dch(env, *plain, ",".join(hosts))
    check("#954: one 0x2f, {}, to a host that lists groups; none to another",
          all(w == ([] if n == "noop" else [b"{}"]) for n, w in wire.items()),
          wire)
    check("#954: without the flag no 0x2f",
          all(asked(f) == wire[n] for n, f in byname.items()))
    check("#954: the 0x2f goes after the hello and the list",
          [t for t, _ in byname["full"].seen][:3] == [0x08, 0x03, 0x2f],
          byname["full"].seen)
    check("#954: sessions is the array without the flag, byte for byte",
          r1.returncode == 0 and p.stdout.startswith("[") and
          len(js(p.stdout)) == len(cases) - 1 and r1.stdout.startswith(
              '{"sessions":' + p.stdout.rstrip("\n") + ',"hosts":['),
          (r1.stdout[:600], p.stdout[:600]))
    dch(env, *flag, ",".join(hosts))  # the plain run's cache has no groups
    with open(glob.glob(os.path.join(cenv["XDG_STATE_HOME"], "**",
                                     ".remote-cache"), recursive=True)[0]) as c:
        path, cached = c.name, js(c.read())
    # what makes an older dch skip them: an object without a "name"
    check("#954: the cache: groups in objects of their own, with no name",
          {x["host"] for x in cached if "name" not in x} ==
          {n for n, (_, w) in cases.items() if w} and
          all(("name" in x) != ("groups" in x or "groups_updated" in x)
              for x in cached), str(cached)[:600])
    for f in byname.values():
        f.close()
    r2 = dch(env, *flag, ",".join(hosts))
    for how, out, stale in (("fresh", r1.stdout, False),
                            ("from the cache", r2.stdout, True)):
        got = entries(out)
        for n, (_, want) in cases.items():
            check("#954: %s, host %s: its groups and no more" % (how, n),
                  got.get(n) == dict(want, host=n, stale=stale),
                  str(got.get(n))[:600])
        check("#954: %s: every host, by label" % how,
              list(got) == sorted(cases), list(got))
        check("#954: %s: every row is there, stale %s" % (how, stale),
              {x["host"]: x["stale"] for x in rows(out)} ==
              {n: stale for n in cases if n != "norows"}, out[:600])
        check("#954: %s: no raw control or bidi byte in the output" % how,
              not re.search("[\x00-\x09\x0b-\x1f\x7f-\x9f\u2028\u202e\u2066]",
                            out))
    check("#954: an entry's keys and their order",
          '{"host":"full","addr":"127.0.0.1","stale":false,"groups":[{"id":'
          '"a","name":"A",'
          '"pattern":"^a","color":"#ff8800"},{"id":"b","name":"B","pattern":'
          '"^b"},{"id":"c","name":"C","pattern":"^c"}],"groups_updated":'
          '1700000000000}' in r1.stdout, r1.stdout[-600:])

    # one host, its cached groups, then what it does next
    def two(what, want, stale=False, listed=True, **now):
        """want: its entry once it has turned to `now` (Fake's fields)"""
        f = Fake("list", rows=[{"name": "t1"}], ops=["groups"])
        f.groups = good
        fakes.append(f)
        h = "t=127.0.0.1:%d" % f.port
        first = entries(dch(env, *flag, h).stdout)
        for k, v in now.items():
            setattr(f, k, v)
        r = dch(env, *flag, h)
        got = entries(r.stdout)
        check("#954: %s" % what,
              first.get("t") == dict(one, host="t", stale=False) and
              got.get("t") == dict(want, host="t", stale=stale) and
              [x["stale"] for x in rows(r.stdout)] ==
              ([stale] if listed else []), (first, r.stdout, r.stderr))
        with open(path) as c:
            return [x for x in js(c.read()) if "name" not in x]

    two("a host that refuses the 0x2f later: fresh, its cached groups", one,
        groups=frame(0x13, REFUSAL))
    two("a host whose answer is unreadable: its cached groups", one,
        groups=frame(0x14, []))
    two("a host that says no groups now: the cached ones are gone", {},
        groups=frame(0x14, {}))
    two("a host that lists groups no more: the cached ones are gone", {},
        ops=["ctl"])
    two("a host that is busy: stale, its cached groups", one, stale=True,
        mode="busy")
    two("a list that is not one: stale, its cached rows, the groups it says",
        {"groups": []}, stale=True, rows={"a": 1},
        groups=frame(0x14, {"groups": []}))
    left = two("a host that refuses us: listed, no rows, no groups", {},
               stale=True, listed=False, mode="refuse")
    check("#954: and none in the cache", left == [], left)
    two("a newer protocol: listed, no rows, no groups", {}, stale=True,
        listed=False, proto="2.0")
    f = Fake("list", ops=["groups"])  # its groups are all the cache holds
    f.groups = good
    fakes.append(f)
    dch(env, *flag, "o=127.0.0.1:%d" % f.port)
    f.close()
    r = dch(env, *flag, "o=127.0.0.1:%d" % f.port)
    check("#954: one host, no sessions, down: stale, its cached groups",
          entries(r.stdout) == {"o": dict(one, host="o", stale=True)}, r)

    # a host that never answers its 0x2f: the box, no more
    f = Fake("list", rows=[{"name": "m1"}], ops=["groups"])  # groups None
    fakes.append(f)
    slow = bool(os.environ.get("DCH_TEST_NO_BUDGET"))
    box = 5.0 if slow else 0.6
    benv = dict(cenv, DCH_REMOTE_BOX_MS=str(int(box * 1000)))
    end = time.time() + 20
    while True:  # as `listed`: under load a hello can miss the box
        t0 = time.time()
        r = dch(benv, *flag, "m=127.0.0.1:%d" % f.port)
        took = time.time() - t0
        if '"stale":false' in r.stdout or time.time() > end:
            break
    check("#954: a host that never answers its 0x2f: fresh rows, no groups, "
          "within the box (%.2f s of %.1f)" % (took, box),
          entries(r.stdout) == {"m": {"host": "m", "stale": False}} and
          [x["stale"] for x in rows(r.stdout)] == [False]
          and len(asked(f)) >= 1 and box - 0.1 < took < box + BUDGET,
          (took, r.stdout))

    # an altered cache, no host up
    dead = byname["full"].port
    now = int(time.time())
    obj = lambda h, **kw: dict({"host": h, "at": now}, **kw)  # noqa: E731
    gs = {"groups": [a], "groups_updated": 5}
    altered = {  # label: (its cache objects, its groups)
        "ok": ([obj("ok", **gs)], gs),
        "upd": ([obj("upd", groups_updated=7)], {"groups_updated": 7}),
        "recent": ([obj("recent", at=now - 90, **gs)], gs),
        "ahead": ([obj("ahead", at=now + 30, **gs)], gs),
        "old": ([obj("old", at=now - 125, **gs)], {}),
        "future": ([obj("future", at=now + 600, **gs)], {}),
        "atstr": ([obj("atstr", at=str(now), **gs)], {}),
        "noat": ([dict(gs, host="noat")], {}),
        "nohost": ([dict(gs, at=now), obj(7, **gs), obj("", **gs),
                    obj("no host", **gs), obj("nohost\x1b[m", **gs),
                    [obj("nohost", **gs)], "nohost"], {}),
        "named": ([obj("named", name="n1", **gs)], {}),
        "nullname": ([obj("nullname", name=None, **gs)], {}),
        "types": ([obj("types", groups={"a": a}, groups_updated="5")], {}),
        "part": ([obj("part", groups=[{"id": 1}, 5, grp("p", pattern=7,
                                                      color="\x1b\u202e")],
                      groups_updated=-1)],
                 {"groups": [{"id": "p", "name": "P",
                              "color": "\x1b\u202e"}]}),
        "g17": ([obj("g17", groups=n17)], {"groups": n17[:16]}),
        "twice": ([obj("twice", **gs), obj("twice", groups=[])], gs),
        "missing": ([], {}),
        # more than the hosts there can be: the rest are not read
        "rest": ([obj("x%d" % i, **gs) for i in range(70)] +
                 [obj("rest", **gs)], {}),
    }
    args = flag + (",".join("%s=127.0.0.1:%d" % (n, dead) for n in altered),)
    doc = json.dumps([x for v, _ in altered.values() for x in v],
                     ensure_ascii=False)
    with open(path, "w") as c:
        c.write(doc)
    r = dch(env, *args)
    got = entries(r.stdout)
    for n, (_, want) in altered.items():
        check("#954: an altered cache, host %s" % n,
              got.get(n) == dict(want, host=n, stale=True), got.get(n))
    check("#954: an altered cache: only its one row, no raw control byte",
          [x["name"] for x in rows(r.stdout)] == ["n1"] and
          not re.search("[\x00-\x09\x0b-\x1f\x7f-\x9f\u202e]", r.stdout),
          r.stdout[:600])
    with open(path) as c:
        at = {x["host"]: x["at"] for x in js(c.read()) if "name" not in x}
    check("#954: a stale host's groups do not get younger in the cache",
          at.get("recent") == now - 90, at)
    for bad in ('{"x":%s}' % json.dumps(obj("ok", **gs)), doc[:-1], ""):
        with open(path, "w") as c:
            c.write(bad)
        r = dch(env, *args)
        check("#954: a cache that is no array (%r): every host, no groups"
              % bad[-9:], entries(r.stdout) ==
              {n: {"host": n, "stale": True} for n in altered}, r.stdout[:600])

    # a cache nearly full of rows, then 9 hosts' groups: it still loads
    big = [Fake("list", ops=["groups"], rows=[
        {"name": "b%02d" % i, "meta": {"k": "x" * 32000}} for i in range(27)])
           for _ in range(9)]
    for f in big:
        f.groups = frame(0x14, said(*[grp("\x01" * 255, pattern="\x01" * 1024,
                                          color=str(i)) for i in range(16)]))
    fakes.extend(big)
    args = flag + (",".join("b%d=127.0.0.1:%d" % (i, f.port)
                            for i, f in enumerate(big)),)
    r1 = dch(env, *args)
    for f in big:
        f.close()
    r = dch(env, *args)
    n = [len(rows(x.stdout)) for x in (r1, r)]
    check("#954: more groups than the cache may hold: the rows and the groups "
          "that fit are still cached", n == [243, 243] and
          0 < r.stdout.count('"groups"') < 9, (n, r.stdout.count('"groups"')))

    r = dch(cenv, "--ls-json", "--remote", "--with-hosts")
    check("#954: no host at all: both arrays empty",
          r.stdout == '{"sessions":[],"hosts":[]}\n', r)
    for args in (["--with-hosts"], ["--ls-json", "--with-hosts"],
                 ["--ls-json", "--follow", "--with-hosts"],
                 ["--ls", "--remote", "--with-hosts"],
                 ["-lj", "--remote", "--with-hosts"],
                 ["--history", "--remote", "--with-hosts"],
                 ["--ls-json", "--remote", "--with-hosts", "--", "x"]):
        r = dch(cenv, *args)
        check("#954: refused with exit 2: dch %s" % " ".join(args),
              r.returncode == 2 and r.stdout == "" and
              r.stderr.startswith("dch: bad usage: dch --ls-json --remote "
                                  "[--follow] --with-hosts"), r)


def addr_checks(dch, check, cenv, fakes, put):
    """#966: each hosts entry's "addr" is what dch dials for that label: the
    host part as written, or the peer's 100.x address. A wrong one is worse
    than none: Prosper opens a link with a token there."""
    f, g = (Fake("list", rows=[{"name": n}]) for n in ("f1", "g1"))
    fakes.extend((f, g))
    s = socket.socket()  # bound, never listening: refused at once
    s.bind(("127.0.0.1", 0))
    down = s.getsockname()[1]
    state = os.path.join(cenv["XDG_STATE_HOME"], "addr")
    path = os.path.join(state, os.path.relpath(glob.glob(os.path.join(
        cenv["XDG_STATE_HOME"], "**", ".remote-cache"), recursive=True)[0],
        cenv["XDG_STATE_HOME"]))
    os.makedirs(os.path.dirname(path), mode=0o700)
    conf = os.path.join(state, "config")
    env = dict(cenv, XDG_STATE_HOME=state, DCH_CONFIG=conf,
               DCH_REMOTE_BOX_MS="8000")

    def run(e, *args):
        """[(host, addr or None, stale)], the fresh rows' names, the output"""
        r = dch(e, "--ls-json", "--remote", "--with-hosts", *args)
        try:
            o = json.loads(r.stdout)
        except ValueError:
            return None, None, r
        return ([(h["host"], h.get("addr"), h["stale"]) for h in o["hosts"]],
                sorted(x["name"] for x in o["sessions"] if not x["stale"]), r)

    def cache(*labels):
        with open(path, "w") as c:
            json.dump([{"at": int(time.time()), "host": h, "name": "old",
                        "addr": "100.115.92.9"} for h in labels] +
                      [{"at": int(time.time()), "host": h, "groups": [],
                        "addr": "100.115.92.9"} for h in labels], c)

    cache("goner", "off")
    got, names, r = run(env, "--hosts", "ip=127.0.0.1:%d,name=localhost:%d,"
                        "off=localhost:%d,LOCALHOST:%d,ip=localhost:%d,"
                        "IP=localhost:%d" % (f.port, g.port, down, f.port,
                                             g.port, g.port))
    check("#966: addr is the host as written, no label, no port; a repeated "
          "label's is the first, the one dialled; a host that is down keeps "
          "it, one only in the cache is not listed",
          got == [("LOCALHOST", "LOCALHOST", False),
                  ("ip", "127.0.0.1", False), ("name", "localhost", False),
                  ("off", "localhost", True)] and
          names == ["f1", "f1", "g1"], r)
    check("#966: addr is right after host", r.stdout.count(
        '{"host":"off","addr":"localhost","stale":true') == 1, r.stdout)
    with open(path) as c:
        text = c.read()
    check("#966: addr is not cached", '"f1"' in text and "addr" not in text,
          text)

    # discovery, its one peer in a range Tailscale never assigns (PEERS)
    put("status.json", PEERS)
    denv = dict(env, DCH_REMOTE_BOX_MS="3000" if BUDGET > 2 else "1000")
    del denv["DCH_NO_REMOTE"]
    cache("mybox", "goner", "sleepy")
    got, names, r = run(denv)
    check("#966: a discovered peer: its 100.x address; an offline or "
          "unknown host of the cache is not listed",
          got == [("mybox", "100.115.92.1", True)], r)
    with open(conf, "w") as c:
        c.write("remote_hosts = mybox=localhost:%d\n" % f.port)
    cache("mybox")
    got, names, r = run(denv)
    check("#966: a label configured and discovered: the configured address, "
          "the one dialled", got == [("mybox", "localhost", False)] and
          names == ["f1"], r)
    put("status.json", OWNER)
    s.close()


def main(part="a"):
    # POSIX only, so windows_client_test.py can import Fake and frame
    import fcntl, pty, termios
    tmp = os.path.realpath(tempfile.mkdtemp(prefix="dchrc", dir=os.environ.get("DCH_TEST_TMP", "/tmp")))
    fake = os.path.join(tmp, "fake")
    os.makedirs(fake)
    fake_ts(fake)

    def put(name, obj):
        with open(os.path.join(fake, name), "w") as f:
            f.write(obj if isinstance(obj, str) else json.dumps(obj))

    put("status.json", OWNER)
    put("whois.json", WHOIS)
    put("ip.txt", "100.100.1.1\n")
    base = {k: v for k, v in os.environ.items()
            if not k.startswith(("DCH_", "MallocStackLogging"))}

    def side(name, **kw):
        d = os.path.join(tmp, name)
        os.makedirs(os.path.join(d, "home"))
        e = dict(base, XDG_RUNTIME_DIR=d, XDG_STATE_HOME=os.path.join(d, "st"),
                 HOME=os.path.join(d, "home"), DCH_LOGIN_ENV="0",
                 DCH_CONFIG=os.path.join(d, "config"), SHELL="/bin/sh",
                 PATH=fake + ":/usr/bin:/bin", TERM="xterm")
        e.update(kw)
        return e

    senv = side("srv")
    cenv = side("cli", DCH_NO_REMOTE="1", DCH_DOUBLE_TAP_MS="0")
    if os.environ.get("DCH_TEST_NO_BUDGET"):
        # ASan: a loopback dch serve can miss the 300 ms box
        cenv["DCH_REMOTE_BOX_MS"] = "5000"
    csock = os.path.join(tmp, "cli", "dch-%d" % os.getuid())
    procs, fakes, clients = [], [], []
    fails = []

    def check(msg, cond, extra=""):
        print("  %s %s" % ("ok  " if cond else "FAIL", msg))
        if not cond:
            fails.append(msg)
            if extra:
                print("       " + str(extra).replace("\n", "\n       "))

    def dch(env, *args, timeout=20):
        return subprocess.run([DCH] + list(args), env=env, timeout=timeout,
                              capture_output=True, text=True,
                              stdin=subprocess.DEVNULL)

    def read(fd, until, secs):
        out = b""
        end = time.time() + secs
        while time.time() < end and until not in out:
            r, _, _ = select.select([fd], [], [], 0.1)
            if fd in r:
                try:
                    c = os.read(fd, 65536)
                except OSError as e:
                    if e.errno == errno.EIO:
                        break
                    raise
                if not c:
                    break
                out += c
        return out

    def attach(args, cols=100, rows=30):
        """dch <args> on its own pty of cols x rows: (pid, fd)."""
        pid, fd = pty.fork()
        if pid == 0:
            os.execve(DCH, [DCH] + args, cenv)
            os._exit(127)
        # pty.fork()'s master is inheritable: a later client would hold it,
        # and closing ours would not hang this pty up (QA 1.59.0 MED-T2)
        os.set_inheritable(fd, False)
        fcntl.ioctl(fd, termios.TIOCSWINSZ,
                    struct.pack("HHHH", rows, cols, 0, 0))
        clients.append((pid, fd))
        return pid, fd

    def reap(pid, fd, secs):
        end = time.time() + secs
        out = b""
        while time.time() < end:
            got, st = os.waitpid(pid, os.WNOHANG)
            if got:
                clients.remove((pid, fd))
                return st, out + read(fd, b"\0never", 0.2)
            out += read(fd, b"\0never", 0.05)
        return None, out

    def serve_at(log, *args, **env):
        """dch serve on a loopback test port: the port, or None."""
        with open(log, "w") as lf:
            sp = subprocess.Popen([DCH, "serve", "--bind", "127.0.0.1",
                                   "--port", "0"] + list(args),
                                  env=dict(senv, DCH_SERVE_TEST_LOOPBACK="1",
                                           **env),
                                  stdin=subprocess.DEVNULL,
                                  stdout=subprocess.DEVNULL, stderr=lf)
        procs.append(sp)
        port = None
        end = time.time() + 10
        while time.time() < end and port is None and sp.poll() is None:
            m = re.search(r"listening on 127\.0\.0\.1:(\d+)", open(log).read())
            port = int(m.group(1)) if m else None
            time.sleep(0.05)
        return port

    try:
        if part == "b":  # split for run time: the #180, #951, #952, #954 checks
            robust_checks(dch, check, cenv, fakes, tmp)
            put_image_checks(check, cenv, fakes, tmp)
            row_key_checks(dch, check, senv, cenv, serve_at, fakes, tmp)
            hosts_checks(dch, check, cenv, fakes)
            manage_checks(dch, check, senv, cenv, serve_at, fakes, tmp)
            groups_checks(dch, check, cenv, fakes)
            addr_checks(dch, check, cenv, fakes, put)  # #966
        else:
            # the server and its session
            log = os.path.join(tmp, "serve.log")
            port = serve_at(log)
            check("dch serve listens on a loopback test port", port is not None,
                  open(log).read())
            if port is None:
                return 1
            r = dch(senv, "--spawn", "rs1", "--size", "80x24", "--", "/bin/sh")
            check("a session on the server", r.returncode == 0, r.stderr)
            r = dch(cenv, "--spawn", "loc1", "--size", "80x24", "--", "/bin/sh")
            check("a local session on the client", r.returncode == 0, r.stderr)
            hosts = "srv=127.0.0.1:%d" % port

            # --- listing --------------------------------------------------
            quiet = Fake("list", rows=[{"name": "q1"}])
            fakes.append(quiet)
            qh = "q=127.0.0.1:%d" % quiet.port
            r = dch(cenv, "-ls", "--hosts", qh)
            r2 = dch(cenv, "-lj", "--hosts", qh)
            r3 = dch(cenv, "--ls-json", "--hosts", qh)
            time.sleep(0.3)
            check("plain -ls, -lj, --ls-json: local rows only, no connection",
                  r.stdout.splitlines() == ["loc1"] and "q:" not in r2.stdout
                  and "q1" not in r3.stdout and quiet.conns == [],
                  (r.stdout, r2.stdout, r3.stdout, len(quiet.conns)))
            r = dch(cenv, "-ls", "--remote", "--hosts", qh)
            check("-ls --remote: it connects and lists q:q1",
                  "q:q1" in r.stdout.splitlines() and len(quiet.conns) == 1,
                  (r.stdout, len(quiet.conns)))
            def listed(ok, *args):
                """args run until ok(r): under load the host's answer can miss
                the 300 ms --ls box; 10 s, as the other waits here"""
                end = time.time() + 10
                r = dch(cenv, *args)
                while not ok(r) and time.time() < end:
                    time.sleep(0.2)
                    r = dch(cenv, *args)
                return r

            r = listed(lambda r: "srv:rs1" in r.stdout.splitlines(),
                       "--ls", "--remote", "--hosts", hosts)
            lines = r.stdout.splitlines()
            check("--ls --remote: the local session, then srv:rs1",
                  r.returncode == 0 and "loc1" in lines and "srv:rs1" in lines
                  and lines.index("loc1") < lines.index("srv:rs1"), r)
            r = dch(cenv, "--ls-json", "--hosts", hosts)
            rows = json.loads(r.stdout)
            check("--ls-json without --remote: local rows only",
                  [x["name"] for x in rows] == ["loc1"]
                  and all("host" not in x for x in rows), r.stdout)
            r = listed(lambda r: '"stale":false' in r.stdout,
                       "--ls-json", "--remote", "--hosts", hosts)
            rows = json.loads(r.stdout)
            rem = [x for x in rows if "host" in x]
            check("--ls-json --remote: a row with host srv and name rs1",
                  len(rem) == 1 and rem[0]["host"] == "srv"
                  and rem[0]["name"] == "rs1" and rem[0]["stale"] is False
                  and "loc1" in [x["name"] for x in rows], r.stdout)
            r = dch(cenv, "-lj", "--hosts", hosts)
            check("-lj without --remote: no remote rows",
                  "srv:" not in r.stdout and "loc1\t" in r.stdout, r.stdout)
            r = listed(lambda r: "srv:rs1\t\t0" in r.stdout.splitlines(),
                       "-lj", "--remote", "--hosts", hosts)
            check("-lj --remote: srv:rs1<TAB>alias<TAB>0",
                  "srv:rs1\t\t0" in r.stdout.splitlines(), r.stdout)
            # --- "agent" (#677): the host's claude/codex, else left out --
            ag = Fake("list", rows=[{"name": "a1", "agent": "codex"},
                                    {"name": "a2", "agent": "bogus"},
                                    {"name": "a3", "agent": None},
                                    {"name": "a4"}])
            fakes.append(ag)
            r = listed(lambda r: "a4" in r.stdout, "--ls-json", "--remote",
                       "--hosts", "ag=127.0.0.1:%d" % ag.port)
            rem = {x["name"]: x for x in json.loads(r.stdout)
                   if x.get("host") == "ag"}
            check("--ls-json --remote: the host's agent passed through just "
                  "before cwd; one it does not send, or no kind, left out",
                  list(rem.get("a1", {}))[-2:] == ["agent", "cwd"]
                  and rem["a1"]["agent"] == "codex"
                  and all("agent" not in rem.get(n, {"agent": 1})
                          for n in ("a2", "a3", "a4")), r.stdout)
            fcx = os.path.join(tmp, "fcx")
            os.makedirs(fcx)
            b = subprocess.run(["cc", "-o", os.path.join(fcx, "codex"),
                                os.path.join(HERE, "fake_codex.c")],
                               capture_output=True, text=True, timeout=60)
            check("the fake codex builds", b.returncode == 0, b.stderr)
            dch(senv, "--spawn", "rcx", "--size", "80x24", "--",
                os.path.join(fcx, "codex"))
            r = listed(lambda r: '"name":"rcx"' in r.stdout and
                       '"agent":"codex"' in r.stdout,
                       "--ls-json", "--remote", "--hosts", hosts)
            rem = {x["name"]: x for x in json.loads(r.stdout)
                   if x.get("host") == "srv"}
            check("dch serve sends agent: srv:rcx (a Codex) codex, srv:rs1 "
                  "(a shell) none", rem.get("rcx", {}).get("agent") == "codex"
                  and "agent" not in rem.get("rs1", {"agent": 1}), r.stdout)
            dch(senv, "-k", "rcx")
            r = dch(cenv, "--remote", "-kl")
            check("--remote with -kl is refused", r.returncode == 1
                  and "--remote only works" in r.stderr, r.stderr)
            r = dch(cenv, "-ls", "--hosts", "a b;c")
            check("a bad --hosts entry is refused", r.returncode == 1
                  and "bad entry" in r.stderr, r.stderr)
            r = dch(cenv, "--host", "srv", "-ls")
            check("--host without -a is refused", r.returncode == 1, r.stderr)

            # --- attach ---------------------------------------------------
            pid, fd = attach(["--hosts", hosts, "-a", "srv:rs1"])
            out = read(fd, b"$ ", 3)
            if b"$ " not in out:
                # lite: no replay, and an idle sh repaints nothing; prompt it
                os.write(fd, b"\r")
                out += read(fd, b"$ ", 8)
            check("-a srv:rs1 shows the remote screen", b"$ " in out, out)
            os.write(fd, b"echo rt$((6*7))\r")
            out = read(fd, b"rt42", 5)
            check("input round-trips", b"rt42" in out, out)
            fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", 33, 111, 0, 0))
            os.kill(pid, signal.SIGWINCH)
            time.sleep(0.5)
            os.write(fd, b"stty size\r")
            out = read(fd, b"33 111", 5)
            check("a resize arrives", b"33 111" in out, out)
            os.write(fd, b"\x1c")
            st, out = reap(pid, fd, 5)
            check("the detach key detaches (exit 0)",
                  st is not None and os.WIFEXITED(st)
                  and os.WEXITSTATUS(st) == 0, (st, out))
            r = dch(senv, "-ls")
            check("the remote session lives on", "rs1" in r.stdout.split(),
                  r.stdout)

            # --- #102: a newer attach takes the session -------------------
            pid, fd = attach(["--hosts", hosts, "-a", "srv:rs1"])
            out = read(fd, b"$ ", 3)
            if b"$ " not in out:
                os.write(fd, b"\r")
                out += read(fd, b"$ ", 8)
            pid2, fd2 = attach(["--hosts", hosts, "-a", "srv:rs1"])
            read(fd2, b"$ ", 3)
            st, out = reap(pid, fd, 8)
            check("a newer attach takes the session: the older says so, exit "
                  "%d (#102)" % TAKEN_EXIT,
                  st is not None and os.WIFEXITED(st)
                  and os.WEXITSTATUS(st) == TAKEN_EXIT
                  and b"dch: srv: " + TAKEN["message"].encode() in out
                  and b"lost the connection" not in out, (st, out[-300:]))
            check("the terminal restored before the message",
                  0 <= out.find(b"\x1b[?1049l") < out.find(b"dch: srv: another"),
                  out[-300:])
            os.write(fd2, b"\x1c")
            st, out = reap(pid2, fd2, 5)
            check("the newer one stays attached, then detaches (exit 0)",
                  st is not None and os.WIFEXITED(st)
                  and os.WEXITSTATUS(st) == 0, (st, out))

            pid, fd = attach(["--hosts", hosts, "--host", "srv", "-a", "rs1"])
            out = read(fd, b"$ ", 8)
            os.write(fd, b"echo h$((2+3))\r")
            out += read(fd, b"h5", 5)
            os.write(fd, b"\x1c")
            st, _ = reap(pid, fd, 5)
            check("--host srv -a rs1 attaches", b"h5" in out and st is not None
                  and os.WEXITSTATUS(st) == 0, out)

            # --- #101: --scrollback / DCH_REPLAY_SCROLLBACK in the 0x01 ------
            sbf = Fake("exit", rows=[{"name": "sb1"}])
            fakes.append(sbf)
            sbh = "sb=127.0.0.1:%d" % sbf.port
            for args, ev, want in ((["--scrollback", "7"], None, 7),
                                   ([], "4", 4), ([], None, None),
                                   (["--scrollback", "0"], "4", None)):
                if ev:
                    cenv["DCH_REPLAY_SCROLLBACK"] = ev
                pid, fd = attach(["--hosts", sbh, "-a", "sb:sb1"] + args)
                reap(pid, fd, 8)
                cenv.pop("DCH_REPLAY_SCROLLBACK", None)
                body = json.loads(sbf.bodies[-1]) if sbf.bodies else {}
                check("0x01 scrollback for %s %s: %s" % (args, ev, want),
                      body.get("scrollback") == want and body.get("name") == "sb1"
                      and list(body) == sorted(body), body)
            mirror = dch(cenv, "--build").stdout.strip() == "full"
            if mirror:
                # end to end: the client's 0x01 key, dch serve's --scrollback for
                # the client it spawns, MSG_ATTACH's len, the master's replay
                r = dch(senv, "--spawn", "rsb", "--size", "40x10", "--", "sh",
                        "-c", "seq 1 40; printf END; exec sleep 300")
                end = time.time() + 10
                while time.time() < end and "END" not in \
                        dch(senv, "--read", "rsb").stdout:
                    time.sleep(0.1)
                pid, fd = attach(["--hosts", hosts, "-a", "srv:rsb",
                                  "--scrollback", "5"], cols=40, rows=10)
                out = read(fd, b"END", 8)
                os.write(fd, b"\x1c")
                reap(pid, fd, 5)
                check("-a srv:rsb --scrollback 5: the rows reach the terminal",
                      b"27\r\n28\r\n29\r\n30\r\n31\x1b[0m\x1b[999H" in out,
                      out[-400:])
                dch(senv, "-k", "rsb")

            # --- ctl (#114): the control verbs on a remote host ------------
            ctl_checks(dch, check, senv, cenv, serve_at, procs, fakes, tmp,
                       hosts)
            xray_checks(dch, check, senv, cenv, port, fakes, tmp, log)
            requests_checks(dch, check, senv, cenv, serve_at, fakes, tmp, log)
            host_checks(dch, check, senv, cenv, fakes, tmp, log)

            # --- precedence -----------------------------------------------
            # (--spawn srv:rs1 is remote now, #114: -n makes the local one)
            pid, fd = attach(["-n", "srv:rs1", "--", "/bin/sh"])
            read(fd, b"$ ", 3)
            os.write(fd, b"\x1c")
            reap(pid, fd, 5)
            check("a local session named srv:rs1",
                  "srv:rs1" in dch(cenv, "-ls").stdout.split())
            # the remote is unreachable now: only a local attach can work
            pid, fd = attach(["--hosts", "srv=127.0.0.1:1", "-a", "srv:rs1"])
            read(fd, b"\0never", 1.5)
            marks = [f for f in os.listdir(csock)
                     if f.startswith("srv:rs1.sock.client.")]
            os.write(fd, b"\x1c")
            st, out = reap(pid, fd, 5)
            check("an exact local name wins", marks and st is not None
                  and os.WEXITSTATUS(st) == 0, (marks, st, out))
            dch(cenv, "-k", "srv:rs1")

            r = dch(cenv, "--hosts", hosts, "-a", "nope:rs1")
            check("an unknown host: a clear error, exit 1", r.returncode == 1
                  and "nope is not a known host" in r.stderr
                  and "known: srv" in r.stderr, r.stderr)
            r = dch(cenv, "--hosts", hosts, "-a", "nosuch")
            check("-a never creates", r.returncode == 1
                  and "no session: nosuch" in r.stderr
                  and "nosuch" not in dch(cenv, "-ls").stdout, r.stderr)
            r = dch(cenv, "--hosts", hosts, "-a", "srv:gone")
            check("-a host:missing says so, creates nothing", r.returncode == 1
                  and "no session gone on srv" in r.stderr
                  and "gone" not in dch(senv, "-ls").stdout, r.stderr)
            put("status.json", PEERS)
            denv = dict(cenv)
            del denv["DCH_NO_REMOTE"]
            r = dch(denv, "-a", "nope:x")
            check("discovery: only the user's online untagged peers",
                  r.returncode == 1 and "known: mybox)" in r.stderr, r.stderr)
            put("status.json", dict(PEERS, BackendState="Stopped"))
            r = dch(denv, "-a", "nope:x")
            check("discovery: none unless BackendState is Running",
                  r.returncode == 1 and "none:" in r.stderr, r.stderr)
            neg = json.loads(json.dumps(PEERS))     # #129: -1 is "unknown"
            neg["Self"]["UserID"] = -1
            for peer in neg["Peer"].values():
                peer["UserID"] = -1 if peer["UserID"] == 42 else peer["UserID"]
            put("status.json", neg)
            r = dch(denv, "-a", "nope:x")
            check("discovery: none for a negative Self.UserID",
                  r.returncode == 1 and "none:" in r.stderr, r.stderr)
            put("status.json", PEERS)
            for why, w in (("another user", dict(WHOIS, UserProfile={
                               "ID": 7, "LoginName": "them@example.com"})),
                           ("a tagged node", dict(WHOIS, Node=dict(
                               WHOIS["Node"], Tags=["tag:x"]))),
                           ("failing", None)):
                if w is None:
                    os.unlink(os.path.join(fake, "whois.json"))
                else:
                    put("whois.json", w)
                r = dch(denv, "-a", "mybox:x")
                check("a discovered host, whois %s: refused before connecting"
                      % why, r.returncode == 1 and "tailscale whois" in r.stderr,
                      r.stderr)
                for a in (["--xray", "x", "--json"], ["--ls-json"]):  # #959
                    r = dch(denv, "--host", "mybox", *a)
                    check("--host with a discovered host, whois %s: %s "
                          "refused too" % (why, a[0]), r.returncode == 1
                          and "tailscale whois" in r.stderr, r)
            put("whois.json", WHOIS)
            r = dch(dict(denv, DCH_NO_REMOTE="1"), "-a", "nope:x")
            check("DCH_NO_REMOTE=1: -a host:name stays local (#122)",
                  r.returncode == 1 and "no session: nope:x" in r.stderr
                  and "known host" not in r.stderr, r.stderr)
            put("status.json", OWNER)

            # --- a hostile server -----------------------------------------
            evil = Fake("list", rows=[
                {"name": "ev\x1b]0;pwn\x07\x1b[31mred", "alias": "a\x1b[2Jb"},
                {"name": "tab\there\nnl", "state": "\x1b[5mworking"},
                {"no": "name"}, {"name": 5}, "junk"])
            fakes.append(evil)
            eh = "evil=127.0.0.1:%d" % evil.port
            r = dch(cenv, "--ls", "--remote", "--hosts", eh)
            check("hostile names in --ls: no ESC, BEL, tab or newline reaches "
                  "the terminal", r.returncode == 0 and "\x1b" not in r.stdout
                  and "\x07" not in r.stdout and "\t" not in r.stdout
                  and "evil:ev\\x1b]0;pwn" in r.stdout
                  and "evil:tab\\x09here\\x0anl" in r.stdout, repr(r.stdout))
            r = dch(cenv, "-lj", "--remote", "--hosts", eh)
            check("hostile names in -lj: 3 fields a line, escaped",
                  "\x1b" not in r.stdout and all(
                      len(l.split("\t")) == 3 for l in r.stdout.splitlines()),
                  repr(r.stdout))
            r = dch(cenv, "--ls-json", "--remote", "--hosts", eh)
            rows = [x for x in json.loads(r.stdout) if "host" in x]
            check("hostile names in --ls-json: valid JSON, JSON-escaped, a bad "
                  "state dropped", "\x1b" not in r.stdout and len(rows) == 2
                  and rows[0]["name"].startswith("ev\x1b]")
                  and all(x["state"] == "" for x in rows), r.stdout)
            c1 = Fake("list", rows=[{"name": "c1\u009b31m\x7f", "alias":
                                     "bi\u202edi\u2066x\u200e\u200fy"}])
            fakes.append(c1)
            r = subprocess.run([DCH, "--ls-json", "--remote", "--hosts",
                                "c=127.0.0.1:%d" % c1.port], env=cenv,
                               capture_output=True, stdin=subprocess.DEVNULL,
                               timeout=20)
            out = r.stdout
            rows = [x for x in json.loads(out) if "host" in x]
            check("C1, DEL and bidi in --ls-json: \\u-escaped, the same value",
                  b"\xc2\x9b" not in out and b"\xe2\x80\xae" not in out
                  and b"\xe2\x81\xa6" not in out and b"\x7f" not in out
                  and b"\xe2\x80\x8e" not in out and b"\xe2\x80\x8f" not in out
                  and b"c1\\u009b31m\\u007f" in out
                  and b"\\u202e" in out and b"\\u2066" in out
                  and b"\\u200e\\u200fy" in out
                  and rows and rows[0]["name"] == "c1\u009b31m\x7f"
                  and rows[0]["alias"] == "bi\u202edi\u2066x\u200e\u200fy", out)

            # --- a hanging host, then its rows stale ----------------------
            hang = Fake("hang")
            fakes.append(hang)
            t0 = time.time()
            r = dch(cenv, "--ls", "--remote", "--hosts",
                    "%s,h=127.0.0.1:%d" % (hosts, hang.port))
            dt = time.time() - t0
            check("a hanging host does not stall --ls (%.2fs)" % dt,
                  dt < BUDGET and "srv:rs1" in r.stdout.splitlines(), r)
            t0 = time.time()
            r = dch(cenv, "--ls", "--remote", "--hosts",
                    "srv=127.0.0.1:%d" % hang.port)
            dt = time.time() - t0
            check("then its cached rows show stale (%.2fs)" % dt,
                  dt < BUDGET and "srv:rs1 [stale]" in r.stdout.splitlines(),
                  r.stdout)
            r = dch(cenv, "--ls-json", "--remote", "--hosts",
                    "srv=127.0.0.1:%d" % hang.port)
            rem = [x for x in json.loads(r.stdout) if "host" in x]
            check("--ls-json marks them stale", rem and rem[0]["stale"] is True,
                  r.stdout)

            # --- a tampered cache -----------------------------------------
            cache = os.path.join(tmp, "cli", "st", "dch", "sessions",
                                 ".remote-cache")
            now = int(time.time())
            bad = [{"host": "srv", "name": "past", "at": -2 ** 63},
                   {"host": "srv", "name": "future", "at": 99999999999},
                   {"host": "srv", "name": "zero", "at": 0},
                   {"host": "srv\u202e\u001b[2J:zz", "name": "spoof",
                    "at": now},
                   {"host": "srv", "name": "keep", "at": now}]

            def put_cache():
                with open(cache, "w") as f:
                    f.write(json.dumps(bad))
            put_cache()
            r = dch(cenv, "--ls", "--remote", "--hosts",
                    "srv=127.0.0.1:%d" % hang.port)
            lines = r.stdout.splitlines()
            check("a tampered cache: an at out of range is not listed",
                  r.returncode == 0 and "srv:keep [stale]" in lines
                  and not any(x in r.stdout for x in ("past", "future", "zero",
                                                      "spoof")), r)
            put_cache()
            pid, fd = attach(["--hosts", "srv=127.0.0.1:%d" % hang.port, "-l"])
            out = read(fd, b"keep", 4)
            out += read(fd, b"\0never", 0.5)
            os.write(fd, b"q")
            st, more = reap(pid, fd, 5)
            out += more
            check("a tampered cache in the picker: only label hosts, in range",
                  # live-pending or (slow ASan) already-stale paint of keep
                  (b"srv:\x1b[0mkeep" in out or b"srv:keep" in out)
                  and b"spoof" not in out
                  and b"\xe2\x80\xae" not in out and b"future" not in out,
                  (st, out))

            # --- a host whose gate refuses us (#094) -----------------------
            refuse = Fake("refuse")
            fakes.append(refuse)
            put_cache()
            r = dch(cenv, "--ls", "--remote", "--hosts",
                    "srv=127.0.0.1:%d" % refuse.port)
            check("a refusing host: no stale rows, its reason on stderr (#094)",
                  r.returncode == 0 and "srv:" not in r.stdout
                  and "dch: srv refused: this host serves only its owner's "
                      "devices" in r.stderr, r)
            put_cache()
            r = dch(cenv, "--ls-json", "--remote", "--hosts",
                    "srv=127.0.0.1:%d" % refuse.port)
            check("--ls-json: no rows of a refusing host, the reason on stderr",
                  r.returncode == 0 and not [x for x in json.loads(r.stdout)
                                             if "host" in x]
                  and "srv refused: this host serves only" in r.stderr, r)
            r = dch(cenv, "--hosts", "srv=127.0.0.1:%d" % refuse.port,
                    "-a", "srv:keep")
            check("-a to a refusing host: its reason, exit %d (#094, #102)"
                  % REFUSED_EXIT, r.returncode == REFUSED_EXIT and r.stderr == "dch: srv refused: this host "
                  "serves only its owner's devices\n", r)

            # --- a busy host (#095): transient, its cached rows stale -----
            busy = Fake("busy")
            fakes.append(busy)
            put_cache()
            r = dch(cenv, "--ls", "--remote", "--hosts",
                    "srv=127.0.0.1:%d" % busy.port)
            check("a busy host: its cached rows stay, stale (#095)",
                  r.returncode == 0 and "srv:keep [stale]" in r.stdout.splitlines()
                  and "refused" not in r.stderr, r)
            r = dch(cenv, "--ls-json", "--remote", "--hosts",
                    "srv=127.0.0.1:%d" % busy.port)
            rem = [x for x in json.loads(r.stdout) if "host" in x]
            check("--ls-json: a busy host's rows stay, stale (#095)",
                  r.returncode == 0 and rem and rem[0]["name"] == "keep"
                  and rem[0]["stale"] is True and "refused" not in r.stderr, r)
            r = dch(cenv, "--hosts", "srv=127.0.0.1:%d" % busy.port,
                    "-a", "srv:keep")
            check("-a to a busy host: its message, not a refusal, exit 1 (#095)",
                  r.returncode == 1 and r.stderr == "dch: srv: says: " +
                  BUSY["message"] + "\n", r)

            # --- a newer protocol -----------------------------------------
            newer = Fake("list", rows=[{"name": "n1"}], proto="2.0")
            fakes.append(newer)
            r = dch(cenv, "--ls", "--remote", "--hosts",
                    "nw=127.0.0.1:%d" % newer.port)
            check("a newer major: skipped, said on stderr",
                  "nw:n1" not in r.stdout and "speaks protocol 2.0" in r.stderr,
                  r)

            # --- the link drops, the session ends -------------------------
            drop = Fake("drop", rows=[{"name": "d1"}])
            fakes.append(drop)
            pid, fd = attach(["--hosts", "dr=127.0.0.1:%d" % drop.port,
                              "-a", "dr:d1"])
            st, out = reap(pid, fd, 8)
            check("a dropped link: exit 1, a clear message",
                  st is not None and os.WIFEXITED(st) and os.WEXITSTATUS(st) == 1
                  and b"FAKE-SCREEN" in out
                  and b"lost the connection to dr" in out, (st, out))
            check("the terminal restored before the message",
                  0 <= out.find(b"\x1b[?1049l") < out.find(b"lost the connection"),
                  out)
            ex = Fake("exit", rows=[{"name": "e1"}])
            fakes.append(ex)
            pid, fd = attach(["--hosts", "ex=127.0.0.1:%d" % ex.port,
                              "-a", "ex:e1"])
            st, out = reap(pid, fd, 8)
            check("the session exits (0x12): exit 0, no message",
                  st is not None and os.WIFEXITED(st) and os.WEXITSTATUS(st) == 0
                  and b"lost" not in out, (st, out))
            rst = Fake("errrst", rows=[{"name": "x1"}])
            fakes.append(rst)
            pid, fd = attach(["--hosts", "rs=127.0.0.1:%d" % rst.port,
                              "-a", "rs:x1"])
            st, out = reap(pid, fd, 8)
            check("a 0x13 then a reset: the 0x13's reason, not the reset",
                  st is not None and os.WIFEXITED(st) and os.WEXITSTATUS(st) == 1
                  and b"lost the connection to rs: it says: bye-why" in out,
                  (st, out))
            tk = Fake("taken", rows=[{"name": "t1"}])
            fakes.append(tk)
            pid, fd = attach(["--hosts", "tk=127.0.0.1:%d" % tk.port,
                              "-a", "tk:t1"])
            st, out = reap(pid, fd, 8)
            check("a 0x13 \"taken\": its message, exit %d (#102)" % TAKEN_EXIT,
                  st is not None and os.WIFEXITED(st)
                  and os.WEXITSTATUS(st) == TAKEN_EXIT
                  and b"dch: tk: " + TAKEN["message"].encode() in out, (st, out))

            # --- the real dch serve's gate refusing us (#094), last: it then
            # refuses 127.0.0.1 for 30 s
            put("whois.json", dict(WHOIS, UserProfile={
                "ID": 7, "LoginName": "other@example.com"}))
            r = dch(cenv, "--hosts", hosts, "-a", "srv:rs1")
            check("dch serve refusing -a: its reason, exit %d (#094, #102)"
                  % REFUSED_EXIT, r.returncode == REFUSED_EXIT and r.stderr == "dch: srv refused: this host "
                  "serves only its owner's devices\n", r)
            r = dch(cenv, "--ls", "--remote", "--hosts", hosts)
            check("and --ls --remote: no srv rows, its reason (the cached "
                  "refusal)", r.returncode == 0 and "srv:" not in r.stdout
                  and "dch: srv refused: this host serves only" in r.stderr, r)
    finally:
        for pid, fd in clients:
            try:
                os.kill(pid, signal.SIGKILL)
                os.close(fd)
                end = time.time() + 10
                while not os.waitpid(pid, os.WNOHANG)[0]:
                    if time.time() > end:
                        print("  leaving client %d unreaped" % pid)
                        break
                    time.sleep(0.05)
            except OSError:
                pass
        for f in fakes:
            f.close()
        dch(senv, "-kl")
        dch(cenv, "-kl")
        for p in procs:
            if p.poll() is None:
                p.send_signal(signal.SIGTERM)
                try:
                    p.wait(10)
                except subprocess.TimeoutExpired:
                    p.kill()
                    p.wait()
        shutil.rmtree(tmp, ignore_errors=True)
    print("all ok" if not fails else "%d FAILED" % len(fails))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
