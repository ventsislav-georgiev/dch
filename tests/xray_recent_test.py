#!/usr/bin/env python3
"""--recent (#982): the small X-ray snapshot. The newest 10 chapters, the
newest that is not auto, each told in the last 10 minutes, no refs; with
--follow its deltas; a shell; another host, an older one; what it does not go
with. The object without the flag is xray_golden.py's.

Run:  python3 tests/xray_recent_test.py    (uses ./dch; run.sh isolates)
"""
import isolate  # noqa: F401  first (#930)

from xray_cli_lib import *  # noqa: E402,F401,F403
from xray_follow_test import Follow, is_reset  # noqa: E402
from xray_schedules_test import history, ts  # noqa: E402
import xray_schedules_state_test as ss  # noqa: E402
from xray_tell_test import (CWD, DUR, SID, ask, body_of, idle, plant,  # noqa
                            queued, run, say, v)
from remote_client_test import Fake, OWNER, WHOIS  # noqa: E402
from serve_lib import fake_ts  # noqa: E402

NOW = int(time.time())
OLD = NOW - 7200


def at(t, recs):
    return [dict(r, timestamp=ts(t)) for r in recs]


def note(text):
    """a record Claude Code wrote itself"""
    return [dict(ask(text)[0], origin={"kind": "task-notification"})]


def turn(i, t=OLD, text=None):
    """a prompt and its answer, refs in both"""
    return at(t, ask(text or "ask %d about #%d" % (i, 1000 + i)) +
              run("t%d" % i) + say("see src/f%d.c and o/r#%d" % (i, i),
                                   "end_turn") + DUR)


def auto(i, t=OLD):
    return at(t, note("<task-notification>\n<summary>job %d</summary>\n"
                      "</task-notification>" % i) + say("ok", "end_turn") +
              DUR)


def told(i, t):
    return at(t, idle(v(i)) + say("reply to %s, #77" % i, "end_turn") + DUR)


def flat(ls):
    return [r for x in ls for r in x]


def both(n, env=None):
    """(the whole object, the --recent one, its bytes)"""
    a = xray(n, "--json", env=env)[1] or {}
    r = dch("--xray", n, "--recent", "--json", env=env)
    try:
        return a, json.loads(r.stdout), r.stdout
    except ValueError:
        return a, {}, r.stdout + r.stderr


def pick(what, n, want, refs=True):
    """--recent's chapters are the whole object's at want (indexes), and the
    rest of it but refs is the same"""
    a, b, raw = both(n)
    ch = a.get("chapters", [])
    ok = b.get("chapters") == [ch[k] for k in want if k < len(ch)] and want
    check(what, ok, ([c["i"] - 1 for c in b.get("chapters", [])], want, raw))
    rest = lambda o: {k: w for k, w in o.items() if k not in
                      ("chapters", "refs", "dropped_keys", "recent")}
    check("...the same shape, recent true, refs [], nothing dropped",
          rest(a) == rest(b) and "recent" not in a and
          b.get("recent") is True and b.get("refs") == [] and
          b.get("dropped_keys") == 0 and bool(a.get("refs")) == refs and
          [k for k in b if k != "recent"] == list(a), (a.keys(), raw))
    return a, b


def test_pick():
    last = lambda n: list(range(n - 10, n))
    plant(flat(turn(i) for i in range(4)))
    pick("fewer than 10 chapters: all", "xt", [0, 1, 2, 3])
    plant(flat(turn(i) for i in range(10)))
    pick("ten: all", "xt", last(10))
    plant(flat(turn(i) for i in range(25)))
    a, _ = pick("more: the newest 10, i and offsets as in the whole object",
                "xt", last(25))
    check("...the whole one has many refs", len(a.get("refs", [])) > 40)
    plant(flat([turn(i) for i in range(5)] + [auto(i) for i in range(12)]))
    pick("the newest 10 all auto: the newest typed one too", "xt",
         [4] + last(17))
    plant(flat([turn(i) for i in range(5)] + [auto(i) for i in range(9)]))
    pick("a typed one the oldest of the ten: no other", "xt", last(14))
    plant(flat(auto(i) for i in range(12)))
    pick("every chapter auto: the newest 10", "xt", last(12), refs=False)
    now = time.time()
    plant(flat([turn(0), told("m11", now - 660), turn(2),
                told("m9", now - 540), turn(4, now - 530)] +
               [turn(i) for i in range(5, 20)]))
    a, b = pick("told 9 minutes ago: there; 11 minutes ago, or not told: not",
                "xt", [3] + last(20))
    c = (b.get("chapters") or [{}])[0]
    check("...with its reply", c.get("tell") == {"id": "m9", "kind": "voice"}
          and c.get("reply") == "reply to m9, #77", c)
    plant(flat([turn(0), told("m9", now - 540)] +
               [auto(i) for i in range(11)]))
    pick("told lately and the newest that is not auto: once", "xt",
         [1] + last(13))
    plant(flat([told("m8", now - 480), turn(1), told("m3", now - 200)] +
               [auto(i) for i in range(11)]))
    pick("two told, both older than the ten, in order", "xt",
         [0, 2] + last(14))
    plant(flat([told("m8", now - 480)] + [auto(i) for i in range(5)] +
               [told("m1", now - 60)]))
    pick("told ones within the ten: each once", "xt", list(range(7)))


def test_from():
    """response_from a chapter that is not among those shown"""
    t = time.time() - 540
    plant(flat([turn(0), at(t, idle(v("m9")) + run("z1") + queued("more") +
                            run("z2") + say("one answer", "end_turn") + DUR)] +
               [turn(i) for i in range(3, 15)]))
    _, b = pick("told lately, its response another chapter's", "xt",
                [1] + list(range(5, 15)))
    ch = b.get("chapters") or [{}]
    check("...which is not in it, the text is", ch[0].get("response_from") and
          ch[0]["response_from"] not in [c["anchor"] for c in ch] and
          ch[0].get("response") == "one answer", ch[0])


def test_ended():
    """an ended session's --follow, an ended Codex, no transcript"""
    plant(flat(turn(i) for i in range(25)))
    _, b, _ = both("xt")
    r = dch("--xray", "xt", "--follow", "--recent", "--json")
    ls = [json.loads(s) for s in r.stdout.splitlines()]
    check("an ended session's --follow: the one snapshot, --recent's object",
          r.returncode == 0 and ls == [{"schema": 1, "snapshot": b}], r)
    history("gone", SID.replace("978", "111"), os.path.join(HOME, ".claude"),
            CWD)
    b = xray("gone", "--recent", "--json")[1] or {}
    check("no transcript: the empty object, recent true",
          b.get("recent") is True and b.get("chapters") == [] and
          b.get("corpus") == "none", b)


def asked(p, argv):
    """what --requests answers to one ask, its end line last"""
    p.stdin.write(json.dumps({"req": 1, "argv": argv}) + "\n")
    p.stdin.flush()
    o = []
    while not o or "exit" not in o[-1]:
        o.append(json.loads(p.stdout.readline() or '{"exit":-1}'))
    return o


def no_refs(fl):
    """no ref line, and refs [] in each snapshot"""
    return "ref" not in fl.kinds() and all(
        o["snapshot"]["refs"] == [] and o["snapshot"].get("recent") is True
        for o in fl.objs() if "snapshot" in o)


def test_live():
    n = "xr-live"
    path, proj = ss.spawn(n, "projrecent")
    if not path:
        check("the fake's session record", False)
        return

    def add(recs, mode="a"):
        with open(path, mode) as f:
            f.write(body_of(recs))

    ch = lambda title: lambda o: o.get("chapter", {}).get("title") == title
    add(flat([turn(i) for i in range(15)] + [
        ask("the long one"), run("b0"),
        flat(queued("more %d for #%d" % (i, 500 + i)) + run("b%d" % (i + 1))
             for i in range(12))]), "w")
    wait_for(lambda: (xray(n, "--json")[1] or {}).get("corpus") == "claude")
    a, b, _ = both(n)
    check("live: the newest 10 of 28", len(a.get("chapters", [])) == 28 and
          b.get("chapters") == a["chapters"][-10:] and a["refs"], b)
    fl = Follow(n, extra=["--recent", "--tasks"])
    whole = Follow(n)
    try:
        s = fl.wait(lambda o: "snapshot" in o)
        check("follow: its snapshot is --recent's object, --tasks' block "
              "after it", s and s[0]["snapshot"] == b and
              fl.wait(lambda o: "source" in o), (s, b))
        whole.wait(lambda o: "snapshot" in o)
        time.sleep(0.6)
        k = len(fl.got)
        add(say("done all, #9001", "end_turn") + DUR)
        old = fl.wait(ch("the long one"), frm=k)
        time.sleep(0.5)
        c = [o["chapter"] for o in fl.objs(k) if "chapter" in o]
        now = (xray(n, "--json")[1] or {}).get("chapters", [])
        check("follow: a chapter older than the ten that changes is sent, "
              "whole", old and old[0]["chapter"]["response"] ==
              "done all, #9001" and c == now[15:] and len(c) == 13, (c, now))
        k = len(fl.got)
        add(ask("a new one, #9002"))
        x = fl.wait(ch("a new one, #9002"), frm=k)
        time.sleep(0.5)
        check("follow: a new chapter, and nothing on the one that left the "
              "ten", x and x[0]["chapter"]["i"] == 29 and
              fl.kinds(k) == ["chapter"], fl.objs(k))
        k = len(fl.got)
        add(at(time.time(), queued("x")[:0] + idle(v("m1"))) +
            say("Hello, #9003."))
        x = fl.wait(lambda o: o.get("chapter", {}).get("reply"), frm=k)
        check("follow: a told message's reply", x and
              x[0]["chapter"]["reply"] == "Hello, #9003." and
              x[0]["chapter"]["tell"]["id"] == "m1", fl.objs(k))
        check("follow: refs in no line, though the whole follow has them",
              no_refs(fl) and whole.wait(lambda o: "ref" in o) and
              whole.objs()[0]["snapshot"]["refs"] and
              "9003" not in json.dumps([o for o in fl.objs() if "chapter"
                                        not in o]), fl.objs())
        k = len(fl.got)
        add(flat(turn(i) for i in range(12)), "w")
        x = fl.wait(lambda o: "snapshot" in o, frm=k)
        check("follow: a reset's snapshot is small too",
              x and [o for o in fl.objs(k) if "reset" in o] and
              len(x[0]["snapshot"]["chapters"]) == 10 and no_refs(fl),
              fl.objs(k))
    finally:
        fl.stop()
        whole.stop()
    # the resident reader keeps a live session's plain snapshot
    p = subprocess.Popen([DCH, "--xray", "--requests", "--json"], env=ENV,
                         stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                         text=True)
    p.stdout.readline()     # "ready"
    a, b, _ = both(n)
    got = [asked(p, [n, *x, "--json"]) for x in ([], [], ["--recent"], [])]
    p.stdin.close()
    p.wait(20)
    check("--requests: --recent is its own answer, not the kept snapshot, "
          "nor kept", [g[0].get("line") for g in got] == [a, a, b, a] and
          ["kept_ms" in g[-1] for g in got] == [False, True, False, True],
          got)
    dch("-k", n)


def test_shell():
    n = "xr-sh"
    prog = ("while :; do printf '\\033]133;A\\007$ \\033]133;B\\007'; "
            "read -r cmd || exit; printf '\\033]133;C\\007'; eval \"$cmd\"; "
            "printf '\\033]133;D;0\\007'; done")
    cwd = os.path.join(T, "sh proj")
    os.makedirs(cwd)
    r = dch("--spawn", n, "--size", "80x24", "--cwd", cwd, "sh", "-c", prog)
    check("shell: spawned", r.returncode == 0, r.stderr)
    wait_for(lambda: "$" in screen(n), 5)
    if dch("--build").stdout.strip() == "lite":     # keeps no ring
        a, b, _ = both(n)
        check("lite, a shell: the empty object, recent true",
              a.get("reason") == "lite" and b == dict(a, recent=True), (a, b))
        dch("-k", n)
        return
    fl = None
    try:
        for i in range(13):     # the number it prints is in no command
            # a chapter once its prompt left the screen
            dch("--send", n, "echo o/r#$((40000 + %d)); seq 1 30\n" % i)
            wait_for(lambda: len((xray(n, "--json")[1] or {}).get(
                "chapters", [])) == i + 1, 5)
            time.sleep(0.2)
        time.sleep(0.3)
        a, b, raw = both(n)
        rest = lambda o: {k: w for k, w in o.items() if k not in
                          ("chapters", "refs", "recent")}
        check("shell: the newest 10 commands, the rest as without the flag",
              len(a.get("chapters", [])) == 13 and
              b.get("chapters") == a["chapters"][-10:] and
              rest(a) == rest(b) and len(a["refs"]) >= 13 and
              b["refs"] == [], (a, b))
        check("shell: nothing a command printed", "4000" not in
              raw.replace("40000 + ", ""), raw)
        fl = Follow(n, extra=["--recent"])
        s = fl.wait(lambda o: "snapshot" in o)
        check("shell follow: the snapshot is --recent's object",
              s and s[0]["snapshot"] == b, (s, b))
        k = len(fl.got)
        dch("--send", n, "echo o/r#$((50000 + 1)); seq 1 30\n")
        x = fl.wait(lambda o: "chapter" in o, frm=k)
        time.sleep(0.6)
        check("shell follow: a command's delta, no ref line, no output",
              x and x[0]["chapter"]["title"] ==
              "echo o/r#$((50000 + 1)); seq 1 30" and
              no_refs(fl) and "50001" not in json.dumps(fl.objs()),
              fl.objs(k))
        k = len(fl.got)
        dch("--xray", n, "--clear", "--json")
        x = fl.wait(is_reset("cleared"), frm=k)
        y = fl.wait(lambda o: "snapshot" in o, frm=k)
        check("shell follow: cleared, a reset and a small snapshot",
              x and y and no_refs(fl), fl.objs(k))
    finally:
        if fl:
            fl.stop()
        dch("-k", n)


ONLY = "dch: bad usage: --recent takes --json and --follow only\n"
BAD = [["--ref", "#1"], ["--search", "ab"], ["--chapter", "f1:2"], ["--clear"],
       ["--tasks"], ["--memory"], ["--schedules"], ["--questions"],
       ["--prompts"], ["--refs"], ["--since", "1h"],
       ["--answer", "q1", "-"], ["--tasks", "--memory"]]


def test_usage():
    plant(flat(turn(i) for i in range(3)))
    for a in BAD + [["--requests"]]:
        r = dch("--xray", "xt", "--recent", *a, "--json")
        check("--recent %s: exit 2" % " ".join(a), r.returncode == 2 and
              r.stdout == "" and r.stderr.startswith("dch: bad usage: "), r)
        if a[0] in ("--tasks", "--ref", "--chapter", "--prompts", "--since",
                    "--questions", "--clear", "--memory", "--schedules",
                    "--search", "--refs", "--requests") and len(a) < 3 and \
                a != ["--tasks", "--memory"]:
            check("...said", r.stderr == ONLY, r.stderr)
    for a, e in ((["--recent", "--recent", "--json"], "--recent twice"),
                 (["--recent"], "--json is required (the --xray view takes "
                                "no flag)")):
        r = dch("--xray", "xt", *a)
        check("%s: %s" % (" ".join(a), e), r.returncode == 2 and
              r.stderr == "dch: bad usage: %s\n" % e, r)


def test_remote():
    tmp = os.path.join(T, "net")
    fk, cd = os.path.join(tmp, "fake"), os.path.join(tmp, "cli")
    os.makedirs(fk)
    os.makedirs(os.path.join(cd, "home"))
    fake_ts(fk)
    for name, obj in (("status.json", OWNER), ("whois.json", WHOIS)):
        with open(os.path.join(fk, name), "w") as f:
            json.dump(obj, f)
    with open(os.path.join(fk, "ip.txt"), "w") as f:
        f.write("100.100.1.1\n")
    os.chmod(os.path.join(fk, "tailscale"), 0o755)
    # serve runs its ctl children as `dch` on PATH
    os.symlink(DCH, os.path.join(fk, "dch"))
    path = fk + ":" + ENV.get("PATH", "/usr/bin:/bin")
    senv = dict(ENV, DCH_SERVE_TEST_LOOPBACK="1", PATH=path)
    cenv = dict(ENV, PATH=path, XDG_RUNTIME_DIR=cd, HOME=cd + "/home",
                XDG_STATE_HOME=cd + "/st", DCH_CONFIG=cd + "/config",
                DCH_REMOTE_BOX_MS="5000")
    cenv.pop("DCH_NO_REMOTE", None)

    def hosts(s):
        with open(cenv["DCH_CONFIG"], "w") as f:
            f.write("remote_hosts = %s\n" % s)

    def sent():
        """the asks serve logged, taken or refused; not their ends"""
        return len(re.findall(r": ctl (?!done)", open(log).read()))

    plant(flat([told("m1", time.time() - 60)] + [turn(i) for i in range(20)]))
    log = os.path.join(tmp, "serve.log")
    with open(log, "w") as lf:
        sp = subprocess.Popen(["dch", "serve", "--bind", "127.0.0.1",
                               "--port", "0"], executable=DCH, env=senv,
                              stdin=subprocess.DEVNULL,
                              stdout=subprocess.DEVNULL, stderr=lf)
    try:
        m = wait_for(lambda: re.search(r"listening on 127\.0\.0\.1:(\d+)",
                                       open(log).read()), 30)
        check("dch serve listens", m, open(log).read()[-600:])
        if not m:
            return
        check("serve lists xray-recent in ops", ", xray, xray-recent" in
              open(log).read(), open(log).read())
        hosts("srv=127.0.0.1:" + m.group(1))
        for a in (["--recent", "--json"], ["--follow", "--recent", "--json"]):
            here = dch("--xray", "xt", *a)
            for av in (["--xray", "srv:xt"], ["--host", "srv", "--xray",
                                              "xt"]):
                r = dch(*av, *a, env=cenv)
                check("%s %s: that host's own bytes" % (" ".join(av),
                                                        " ".join(a)),
                      r.returncode == 0 and r.stdout == here.stdout and
                      '"recent":true' in r.stdout and
                      r.stdout.count('"anchor"') == 11, r)
        n0 = sent()
        for a in BAD:
            r = dch("--xray", "srv:xt", "--recent", *a, "--json", env=cenv)
            if r.returncode != 2 or r.stdout:
                check("another host, --recent %s: exit 2" % " ".join(a),
                      False, r)
        check("another host: a bad combination sends nothing",
              sent() == n0, open(log).read())
        # rframe.c's own check: serve's of a request, --requests' before it
        # sends one
        p = subprocess.Popen(
            [DCH, "--xray", "srv:xt", "--requests", "--json"], env=cenv,
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        p.stdout.readline()     # "ready"
        got = []
        for a in [[]] + [x for x in BAD if x[0] != "--answer"]:
            o = asked(p, ["--recent", "--json"] + a)
            got.append((a, o[-1]["exit"], o[0]))
        p.stdin.close()
        p.wait(20)
        check("--requests to another host: --recent is answered, each bad "
              "combination refused, nothing sent",
              sent() == n0 + 1 and got[0][1] == 0 and
              got[0][2]["line"].get("recent") is True and
              [g[1] for g in got[1:]] == [2] * 12 and
              all("stderr" in g[2] for g in got[1:]) and
              ONLY.strip() in [g[2].get("stderr") for g in got], got)
    finally:
        sp.send_signal(signal.SIGTERM)
        try:
            sp.wait(10)
        except subprocess.TimeoutExpired:
            sp.kill()
            sp.wait(10)
    ops = ["ctl", "ctl-cancel", "ctl-files", "ctl-manage", "ctl-put",
           "ctl-stdin", "ctl-tail", "ctl-tell", "watch", "xray"]
    check("serve lists xray-recent in ops", "ctl-tell, watch, xray, "
          "xray-recent" in open(log).read(), open(log).read())
    f = Fake("ctldrop", ops=ops)  # 1.315.0's
    hosts("old=127.0.0.1:%d" % f.port)
    for a in (["--recent", "--json"], ["--recent", "--follow", "--json"]):
        r = dch("--xray", "old:xt", *a, env=cenv)
        check("an older host, %s: exit 6, said, nothing sent" % " ".join(a),
              (r.returncode, r.stdout, r.stderr) ==
              (6, "", "dch: old: does not support --xray --recent (needs dch "
                      "serve 1.316.0+)\n") and
              not any(t == 0x30 for t, _ in f.seen), (r, f.seen))
    r = dch("--xray", "old:xt", "--json", env=cenv)
    check("...without the flag it is asked", r.returncode == 7 and
          any(t == 0x30 for t, _ in f.seen), (r, f.seen))
    f.close()


def main():
    print("xray_recent_test: %s" % DCH)
    only = os.environ.get("ROWS", "").split()
    try:
        for t in (test_pick, test_from, test_ended, test_live, test_shell,
                  test_usage, test_remote):
            if not only or t.__name__ in only:
                t()
    finally:
        kill_all()
        shutil.rmtree(T, ignore_errors=True)
    if fails[0]:
        print("%d failed" % fails[0])
        sys.exit(1)


if __name__ == "__main__":
    main()
