#!/usr/bin/env python3
"""`dch --xray <n> --schedules --json` (#850): the prefiltered decode and
its saved state <sock>.schedules.state, over fake transcripts only.

  - prefilter: the answer is byte for byte the unfiltered decode's
    (DCH_XRAY_NOPF=1) on a transcript with JSON-escaped forms of every
    needle (\\u0043ronCreate, an escaped tool_use_id, an escaped
    scheduled_task_fire), prompts in a tool_result line's text part, a
    peer's message, a compact summary, a queued command and noise lines
    between them (the chapter anchors included)
  - the whole file is read: partial false with the state
  - state: 0600, a regular file; a second read resumes it (a byte changed
    before its resume point is not seen), an append is decoded on top and
    matches the unfiltered answer; a changed head, a new inode, a shorter
    file, a truncated, garbage or other-version state, a symlink: ignored,
    the answer is the unfiltered one, a symlink's target untouched
  - #866 (LOW-XI100): a result of a call made before the resume point,
    between two queued prompts and before a session_cron_carry: paired
    with its call, as in the full decode
  - #859: sidechain lines in the main transcript (older Claude Code): a
    tool_use-only one the prefilter must read (its agent is known later),
    an agent seen before the resume point known after it; an open call's
    id with a '-' its result writes as \u002d; the state goes with the
    session (dch -k, the agent's exit)
  - #877 (NIT-XI110): a truncate past the 4 KiB head regrown past the
    resume point with other rows: the fresh decode's; a pure append still
    resumes (--perf's bytes are the tail's)
  - #872 (MED-XI103): a Bash call the prefilter skips past a step, its
    result between two queued prompts: paired, the prompts merge; the
    row's chapter is a --json chapter

Run:  python3 tests/xray_schedules_state_test.py    (uses ./dch)
"""
import isolate  # noqa: F401  first (#930)
import json, os, shutil, stat, sys

from xray_cli_lib import *  # noqa: E402,F401,F403
import xray_schedules_test as xs  # noqa: E402

NOPF = dict(ENV, DCH_XRAY_NOPF="1")
B = xs.B


def raw(o, *subs):
    """o as a line, each (old, new) replaced in its text"""
    s = json.dumps(o)
    for a, b in subs:
        assert a in s, a
        s = s.replace(a, b)
    return s


def noise(t, k):
    """lines no schedule reads: an assistant's text, a tool's result with
    text parts inside it, an unknown entry"""
    return [json.dumps({"type": "assistant", "timestamp": xs.ts(t),
                        "message": {"content": [{"type": "text",
                                                 "text": "step %d " % k +
                                                 "y" * 300}]}}),
            json.dumps({"type": "user", "timestamp": xs.ts(t),
                        "message": {"content": [{
                            "type": "tool_result", "tool_use_id": "n%d" % k,
                            "content": [{"type": "text",
                                         "text": "out %d" % k}]}]}}),
            json.dumps({"type": "api-request-blob", "timestamp": xs.ts(t),
                        "body": {"messages": [{"role": "user",
                                               "content": "z" * 200}]}})]


def lines(cwd):
    L = [json.dumps(xs.ask(B - 60, "pad " + "p" * 5000, cwd))]
    L += noise(B - 50, 0)
    L += [json.dumps(o) for o in xs.transcript(cwd)]
    k = 1
    for t in range(B + 1400, B + 1500, 10):
        L += noise(t, k)
        k += 1
    # a prompt in a tool_result line's text part opens a chapter
    L.append(json.dumps({"type": "user", "timestamp": xs.ts(B + 1500),
                         "message": {"content": [
                             {"type": "tool_result", "tool_use_id": "q1",
                              "content": "done"},
                             {"type": "text", "text": "now the nightly"}]}}))
    L += noise(B + 1510, 50)
    # CronCreate behind an escape, its result's id behind one too
    c = xs.cron(B + 1520, "tu7", "ffff0006", "nightly build", True,
                cr="0 3 * * *", human="at 03:00", nxt=xs.NOW + 3000)
    L.append(raw(c[0], ('"CronCreate"', '"\\u0043ronCreate"')))
    L += noise(B + 1525, 51)
    L.append(raw(c[1], ('"tu7"', '"t\\u00757"')))
    L += noise(B + 1530, 52)
    # an escaped scheduled_task_fire of it
    L.append(raw(xs.fire(B + 1540, "ffff0006"),
                 ("scheduled_task_fire", "scheduled\\u005ftask_fire")))
    # a peer's message, a compact summary, a queued command: prompts
    L.append(json.dumps({"type": "user", "timestamp": xs.ts(B + 1550),
                         "origin": {"kind": "peer", "body": "from a peer"},
                         "message": {"content": "from a peer"}}))
    L += noise(B + 1555, 53)
    L.append(json.dumps({"type": "user", "timestamp": xs.ts(B + 1560),
                         "isCompactSummary": True,
                         "message": {"content": [{"type": "tool_result",
                                                  "tool_use_id": "s1",
                                                  "content": "summary"}]}}))
    L += noise(B + 1565, 54)
    c = xs.cron(B + 1570, "tu8", "abab0008", "after compact", False,
                cr="15 4 * * *", human="at 04:15", nxt=xs.NOW + 4000)
    L += [json.dumps(o) for o in c]
    L.append(json.dumps({"type": "attachment", "timestamp": xs.ts(B + 1580),
                         "attachment": {"type": "queued_command",
                                        "prompt": "queued one"}}))
    L += noise(B + 1585, 55)
    c = xs.cron(B + 1590, "tu9", "cdcd0009", "after queued", False,
                cr="20 5 * * *", human="at 05:20", nxt=xs.NOW + 5000)
    L += [json.dumps(o) for o in c]
    L += xi103(B + 1592)
    return L


def xi103(t):
    """#872 (MED-XI103): past a step, a Bash call the prefilter skips, a
    queued prompt, the call's result, a second queued prompt: the result
    pairs (no step), so the second merges into the first's chapter (#615),
    where the CronCreate after it sits"""
    q = lambda t, p: json.dumps({"type": "attachment", "timestamp": xs.ts(t),
                                 "attachment": {"type": "queued_command",
                                                "prompt": p}})
    L = [json.dumps({"type": "assistant", "timestamp": xs.ts(t),
                     "message": {"content": [{"type": "text",
                                              "text": "looking"}]}}),
         json.dumps(xs.use(t + 1, "toolu_xb", "Bash",
                           {"command": "make test"})),
         q(t + 2, "queued two"),
         json.dumps({"type": "user", "timestamp": xs.ts(t + 3),
                     "message": {"content": [{"type": "tool_result",
                                              "tool_use_id": "toolu_xb",
                                              "content": "ok"}]}}),
         q(t + 4, "queued three")]
    c = xs.cron(t + 5, "tu10", "abcd0010", "after the merge", True,
                cr="*/20 * * * *", human="every 20 minutes",
                nxt=xs.NOW + 1200)
    return L + [json.dumps(o) for o in c]


def put(path, L, mode="w"):
    with open(path, mode) as f:
        for s in L:
            f.write(s + "\n")


def same(what, n):
    """the default answer is the unfiltered one; (header, rows)"""
    a = xs.scheds(n)
    b = xs.scheds(n, env=NOPF)
    check("%s: the answer is the unfiltered decode's" % what,
          a[0] == 0 and a[5] == b[5] and a[1].get("partial") is False,
          (a[5], b[5]))
    return a


def test_prefilter():
    cfg = os.path.join(HOME, ".claude")
    cwd = "/home/demo/schedpf"
    sid = "11111111-2222-4333-8444-5555555555e1"
    pdir = os.path.join(cfg, "projects", key(cwd))
    os.makedirs(pdir, exist_ok=True)
    put(os.path.join(pdir, sid + ".jsonl"), lines(cwd))
    xs.history("xp-hist", sid, cfg, cwd)
    rc, h, rows, done, err, out = same("prefilter, ended", "xp-hist")
    ids = {r["id"]: r for r in rows if r}
    check("prefilter: the escaped CronCreate's row, its escaped fire",
          "ffff0006" in ids and ids["ffff0006"]["fires"] == 1, out)
    ch = set(r["chapter"] for r in rows if r and r["id"] in
             ("ffff0006", "abab0008", "cdcd0009", "aaaa0001"))
    check("prefilter: rows past the hidden prompts sit in 4 chapters",
          len(ch) == 4 and None not in ch, ch)
    # #872: the row's chapter is the merged queued prompts', a --json one
    rc, one, _ = xray("xp-hist", "--json")
    anchors = [c.get("anchor") for c in one.get("chapters", [])]
    check("#872: the row after a call's result between queued prompts sits "
          "in a --json chapter", "abcd0010" in ids and
          ids["abcd0010"]["chapter"] in anchors, (ids.get("abcd0010"),
                                                  anchors))


def spawn(n, pname="projst"):
    bindir = os.path.join(T, "bin")
    fdir = os.path.join(T, "fake")
    proj = os.path.join(T, pname)
    for d in (bindir, fdir, proj):
        os.makedirs(d, exist_ok=True)
    shutil.copy(os.path.join(HERE, "fake_claude.py"),
                os.path.join(bindir, "claude"))
    os.chmod(os.path.join(bindir, "claude"), 0o755)
    env = dict(ENV, PATH=bindir + ":" + ENV.get("PATH", "/usr/bin:/bin"),
               FAKE_CLAUDE_DIR=fdir, DCH_RECORD_MS="300")
    r = dch("--spawn", n, "--size", "80x24", "--cwd", proj, "claude",
            env=env)
    check("state: fake claude spawned", r.returncode == 0, r.stderr)
    sdir = os.path.join(HOME, ".claude", "sessions")
    rec = wait_for(lambda: [f for f in os.listdir(sdir)
                            if f.endswith(".json") and f not in SEEN]
                   if os.path.isdir(sdir) else None, 10)
    if not rec:
        return None, None
    SEEN.add(rec[0])
    j = json.load(open(os.path.join(sdir, rec[0])))
    PID[n] = j.get("pid")
    pdir = os.path.join(HOME, ".claude", "projects", key(proj))
    os.makedirs(pdir, exist_ok=True)
    return os.path.join(pdir, j["sessionId"] + ".jsonl"), proj


SEEN, PID = set(), {}


def side(t, ag, content):
    """a sidechain line in the main transcript (older Claude Code)"""
    return json.dumps({"type": "user" if isinstance(content, str)
                       else "assistant", "isSidechain": True, "agentId": ag,
                       "timestamp": xs.ts(t), "message": {"content": content}})


def put_new(path, L):
    tmp = path + ".new"
    put(tmp, L)
    os.rename(tmp, path)


def chapters(a):
    return [r and r["chapter"] for r in a[2]]


def test_sidechain(n, path, proj, sp):
    """#859: QA's two shapes (qa_x_1268 sect_h), an escaped '-' id"""
    tool_only = [{"type": "tool_use", "id": "sb1", "name": "Bash",
                  "input": {"command": "ls"}}]
    # the prefilter alone: a tool_use-only sidechain line is read
    L = [json.dumps(xs.ask(B, "p1", proj))] + noise(B + 1, 1)
    L += [side(B + 2, "ag9", tool_only), json.dumps(xs.ask(B + 3, "p2", proj)),
          side(B + 4, "ag9", "sub"), json.dumps(xs.ask(B + 5, "p3", proj))]
    L += [json.dumps(o) for o in xs.cron(B + 6, "toolu_h1", "a1b2c3d4", "h1",
                                         True, nxt=xs.NOW + 600)]
    # NIT-XI95: an open call's '-' written \u002d in its result
    c = xs.cron(B + 7, "tu-h3", "e5e5e5e5", "dash", True, nxt=xs.NOW + 700)
    L += [json.dumps(c[0])] + noise(B + 8, 2)
    L.append(raw(c[1], ('"tu-h3"', '"tu\\u002dh3"')))
    put_new(path, L)
    if os.path.exists(sp):
        os.unlink(sp)
    a = same("#859 sidechain, prefilter", n)
    b = xs.scheds(n, env=NOPF)
    check("#859: a skipped-agent's chapters are the full decode's",
          chapters(a) == chapters(b), (chapters(a), chapters(b)))
    check("#859: the \\u002d result's row is created",
          '"e5e5e5e5"' in a[5], a[5])
    # the resume: an agent seen before the resume point is known past it
    L = [json.dumps(xs.ask(B, "p1", proj))] + noise(B + 1, 1)
    L += [side(B + 2, "ag8", "sub first")] + noise(B + 3, 2)
    put_new(path, L)
    xs.scheds(n)		# the state, ag8 known
    check("#859: a state saved", os.path.exists(sp))
    more = [json.dumps(xs.ask(B + 4, "p2", proj)),
            side(B + 5, "ag8", "sub again"),
            json.dumps(xs.ask(B + 6, "p3", proj))]
    more += [json.dumps(o) for o in xs.cron(B + 7, "toolu_h2", "d4c3b2a1",
                                            "h2", True, nxt=xs.NOW + 600)]
    put(path, more, "a")
    a = same("#859 sidechain, resumed", n)
    b = xs.scheds(n, env=NOPF)
    check("#859: resumed, a known agent's chapters are the full decode's",
          chapters(a) == chapters(b), (chapters(a), chapters(b)))
    os.unlink(sp)
    same("#859 sidechain, a fresh prefiltered read", n)


def queued(t, text):
    return json.dumps({"type": "attachment", "timestamp": xs.ts(t),
                       "attachment": {"type": "queued_command",
                                      "prompt": text}})


def test_open_call(n, path, proj, sp):
    """#866 (LOW-XI100): the state carries the open calls"""
    c = xs.cron(B + 2, "toolu_oc1", "0c0c0c0c", "open across", True,
                nxt=xs.NOW + 600)
    L = [json.dumps(xs.ask(B, "p1", proj))] + noise(B + 1, 1)
    L += [json.dumps(c[0])] + noise(B + 3, 2)
    L += [json.dumps(xs.ask(B + 4, "p2", proj))]
    L += [json.dumps(o) for o in xs.cron(B + 4, "toolu_oc2", "0d0d0d0d",
                                         "done", True, nxt=xs.NOW + 600)]
    put_new(path, L)
    if os.path.exists(sp):
        os.unlink(sp)
    xs.scheds(n)		# the state, toolu_oc1 open
    check("#866: a state saved", os.path.exists(sp))
    carry = {"type": "attachment", "timestamp": xs.ts(B + 9), "attachment": {
        "type": "session_cron_carry",
        "tasks": [{"id": "0e0e0e0e", "cron": "*/10 * * * *",
                   "prompt": "carried", "createdAt": (B + 2) * 1000,
                   "recurring": True}], "ended": []}}
    put(path, [queued(B + 5, "q1"), json.dumps(c[1]), queued(B + 7, "q2"),
               json.dumps(carry)], "a")
    a = same("#866 an open call's result, resumed", n)
    b = xs.scheds(n, env=NOPF)
    check("#866: resumed, the rows' chapters are the full decode's",
          chapters(a) == chapters(b), (chapters(a), chapters(b)))
    os.unlink(sp)
    same("#866 an open call's result, a fresh prefiltered read", n)


def perf(n):
    """the one-shot's (rows, perf) with --perf"""
    r = dch("--xray", n, "--schedules", "--json", "--perf")
    ls = ref_lines(r.stdout) or [{}]
    return ([l["schedule"]["id"] for l in ls if "schedule" in l],
            ([l["perf"] for l in ls if "perf" in l] or [{}])[0])


def test_regrow(n, path, proj, sp):
    """#877 (NIT-XI110): a truncate past the 4 KiB head, regrown past the
    kept offset with other rows: a fresh decode, not the state's; a pure
    append still resumes (--perf's bytes: the tail only)"""
    old = lambda i: [json.dumps(o) for o in xs.cron(
        B + 10 + i, "tu_o%d" % i, "01d0%04d" % i, "old %d" % i, True,
        nxt=xs.NOW + 600)]
    new = lambda i: [json.dumps(o) for o in xs.cron(
        B + 40 + i, "tu_n%d" % i, "0e10%04d" % i, "new %d" % i, True,
        nxt=xs.NOW + 600)]
    L = [json.dumps(xs.ask(B, "p" * 6000, proj))] + noise(B + 1, 1)
    keep = sum(len(l) + 1 for l in L)
    for i in range(4):
        L += old(i)
    put_new(path, L)
    if os.path.exists(sp):
        os.unlink(sp)
    xs.scheds(n)
    size0 = os.path.getsize(path)
    check("#877: a state saved, the cut past the head's 4 KiB",
          os.path.exists(sp) and 4096 < keep < size0, (keep, size0))
    with open(path, "r+b") as f:
        f.truncate(keep)
    M = []
    for i in range(3):
        M += new(i)
    k = 2
    while keep + sum(len(l) + 1 for l in M) <= size0:
        M += noise(B + 50 + k, k)
        k += 1
    put(path, M, "a")
    a = same("#877 truncated past the head, regrown past the offset", n)
    ids = [r["id"] for r in a[2] if r]
    check("#877: the cut rows gone, the new rows there",
          ids == ["0e10%04d" % i for i in range(3)], ids)
    os.unlink(sp)
    fr = xs.scheds(n)
    check("#877: == a fresh decode (no state)", fr[5] == a[5], (fr[5], a[5]))
    # a pure append resumes: --perf's bytes are the appended ones only
    xs.scheds(n)
    size1 = os.path.getsize(path)
    put(path, new(7), "a")
    ids, p = perf(n)
    b = xs.scheds(n, env=NOPF)
    check("#877: an append resumes (bytes: the tail), the unfiltered rows",
          p.get("bytes") == os.path.getsize(path) - size1 and
          ids == [r["id"] for r in b[2] if r], (p, ids, b[5]))


def test_gone():
    """#859 (LOW-XI94): <sock>.schedules.state goes with its session"""
    for how in ("-k", "exit"):
        n = "xp-gone-" + how.strip("-")
        path, proj = spawn(n)
        if not path:
            check("gone %s: the fake's session record" % how, False)
            dch("-k", n)
            continue
        sp = sock(n) + ".schedules.state"
        put(path, lines(proj))
        xs.scheds(n)
        check("gone %s: the state written" % how, os.path.exists(sp))
        if how == "-k" or not PID.get(n):
            dch("-k", n)
        else:
            os.kill(PID[n], 15)	# the fake Claude this test spawned
        wait_for(lambda: not os.path.exists(sock(n)), 10)
        check("gone %s: the socket gone" % how, not os.path.exists(sock(n)))
        check("gone %s: no .schedules.state left" % how,
              not os.path.exists(sp))
        dch("-k", n)


def test_pend_order(n, path, proj, sp):
    """#873 (LOW-XI104): a state with more open calls than its order is
    refused; resumed, it must not overrun the decoder's open-call array"""
    ids = ["toolu_%04d" % i for i in range(256)]
    L = [json.dumps(xs.ask(B, "p1", proj))]
    for i, k in enumerate(ids):
        L.append(json.dumps(xs.cron(B + 2 + i, k, "%08x" % (0x1000 + i),
                                    "open %d" % i, True,
                                    nxt=xs.NOW + 600)[0]))
    put_new(path, L)
    if os.path.exists(sp):
        os.unlink(sp)
    xs.scheds(n)
    good = open(sp, "rb").read()
    at = good.index(ids[0].encode(), good.index(ids[0].encode()) + 10) - 16
    one = 8 + len(ids[0])
    ok = (good[at:at + 8] == (256).to_bytes(8, sys.byteorder) and
          good[at + 8 + 255 * one:at + 8 + 256 * one].endswith(
              ids[255].encode()))
    check("#873: the state's order found", ok, good[at:at + 8])
    with open(sp, "wb") as f:
        f.write(good[:at] + (0).to_bytes(8, sys.byteorder) +
                good[at + 8 + 256 * one:])
    # past the array's 257 slots, so an unbounded append shows
    put(path, [json.dumps(xs.cron(B + 400 + i, "toolu_x%d" % i,
                                  "%08x" % (0x2000 + i), "new", True,
                                  nxt=xs.NOW + 600)[0])
               for i in range(300)], "a")
    same("#873 more open calls than the order, ignored", n)


def test_state():
    n = "xp-live"
    path, proj = spawn(n)
    if not path:
        check("state: the fake's session record", False)
        dch("-k", n)
        return
    sp = sock(n) + ".schedules.state"
    try:
        L = lines(proj)
        put(path, L)
        rc, h, rows, done, err, out = same("state: first read", n)
        st = os.lstat(sp) if os.path.lexists(sp) else None
        check("state: written, a 0600 regular file",
              st and stat.S_ISREG(st.st_mode) and
              stat.S_IMODE(st.st_mode) == 0o600, st)
        # a byte before the resume point changed: the state answers
        with open(path, "r+b") as f:
            data = f.read()
            at = data.index(b"nightly build")
            f.seek(at)
            f.write(b"N")
        a = xs.scheds(n)
        b = xs.scheds(n, env=NOPF)
        check("state: a second read resumes (the old prompt stands)",
              a[0] == 0 and "nightly build" in a[5] and
              "Nightly build" in b[5] and a[1].get("partial") is False,
              (a[5], b[5]))
        with open(path, "r+b") as f:
            f.seek(at)
            f.write(b"n")
        # an append: decoded on top of the state
        more = noise(B + 1600, 60) + [json.dumps(xs.ask(B + 1610,
                                                        "later", proj))]
        more += noise(B + 1615, 61)
        more += [json.dumps(o) for o in xs.cron(
            B + 1620, "tu10", "efef0010", "appended", True,
            cr="*/5 * * * *", human="every 5 minutes", nxt=xs.NOW + 300)]
        put(path, more, "a")
        rc, h, rows, done, err, out = same("state: an append", n)
        check("state: the appended row", '"efef0010"' in out, out)
        # each a miss: the answer is the unfiltered one
        good = open(sp, "rb").read()

        def miss(what):
            same("state: %s ignored" % what, n)

        with open(sp, "wb") as f:
            f.write(good[:len(good) // 2])
        miss("a truncated state")
        with open(sp, "wb") as f:
            f.write(b"dch-schs" + os.urandom(len(good)))
        miss("a garbage state")
        with open(sp, "wb") as f:
            f.write(good[:8] + (1).to_bytes(8, sys.byteorder) + good[16:])
        miss("another version's state")
        # a symlink: not followed, its target untouched
        tgt = os.path.join(T, "elsewhere")
        with open(tgt, "wb") as f:
            f.write(good)
        os.unlink(sp)
        os.symlink(tgt, sp)
        miss("a symlinked state")
        check("state: the symlink's target untouched",
              open(tgt, "rb").read() == good)
        # the head changed (same inode, same size)
        with open(path, "r+b") as f:
            f.seek(100)
            f.write(b"Q")
        miss("a changed head")
        # a new inode, a different middle
        tmp = path + ".new"
        put(tmp, lines(proj) + more)
        with open(tmp, "r+b") as f:
            d = f.read()
            f.seek(d.index(b"nightly build"))
            f.write(b"M")
        xs.scheds(n)		# a state for the old inode
        os.rename(tmp, path)
        a = same("state: a new inode ignored", n)
        check("state: the new file's prompt", "Mightly build" in a[5], a[5])
        # a shorter file than the state's resume point
        put(path, L[:len(L) // 2])
        miss("a state past the file's end")
        test_sidechain(n, path, proj, sp)
        test_open_call(n, path, proj, sp)
        test_pend_order(n, path, proj, sp)
        test_regrow(n, path, proj, sp)
    finally:
        dch("-k", n)


def main():
    print("xray_schedules_state_test: %s" % DCH)
    try:
        test_prefilter()
        test_state()
        test_gone()
    finally:
        kill_all()
        shutil.rmtree(T, ignore_errors=True)
    if fails[0]:
        print("%d failed" % fails[0])
        sys.exit(1)


if __name__ == "__main__":
    main()
