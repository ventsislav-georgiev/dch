#!/usr/bin/env python3
"""`dch --xray <n> --schedules --json` (#685): a session's crons, its /loop
wake-up and Codex heartbeats as JSON lines, over fake transcripts only.

  - the header ("block":"schedules", live) and row key order, exactly
  - pending, deleted, fired (a one-shot) and a recurring fire; a 300
    character prompt whole; a /loop wake-up row; createdAt over 7 days:
    expired
  - #800: a prompt past SCH_PROMPT (8 KiB) cut on a scalar, "cut":true
    right after "prompt"; under it no "cut" key
  - live from the running (fake) Claude; its History record after it exits,
    and a planted one: live false, pending rows "ended"
  - an ended Codex rollout: a heartbeat envelope's row; none: the warn
  - a shell: source "none"; the usage errors
  - the tasks and memory headers carry "block" too
  - #801: a pending cron re-created with a deleted one's cron and prompt
    carries the chain's fires, last_fired and previous_id; a different
    prompt or another session's deleted twin does not
  - durable crons (#689) against the project's .claude/scheduled_tasks.json:
    listed stays pending with its lastFiredAt, not listed ended, a job only
    the file names not added; absent, a symlink or over 1 MiB: the
    transcript's answer; unparsable: that answer plus a warn

Run:  python3 tests/xray_schedules_test.py    (uses ./dch; run.sh isolates)
"""
import isolate  # noqa: F401  first (#930)
import json, os, shutil, sys, time

from xray_cli_lib import *  # noqa: E402,F401,F403

HEAD = ["schema", "block", "session", "session_id", "source", "live",
        "title", "partial"]
KEYS = ["id", "kind", "status", "recurring", "cron", "human", "durable",
        "prompt", "reason", "created", "next", "jitter_s", "last_fired",
        "expires",
        "fires", "noop_streak", "chapter", "created_chapter", "previous_id"]
HSID = "11111111-2222-4333-8444-5555555555d1"
TID = "019a3333-4444-7555-8666-7777888899d1"
TID2 = "019a3333-4444-7555-8666-7777888899d2"
NOW = int(time.time()) // 60 * 60
B = NOW - 3600			# the transcript's first line
WEEK = 7 * 86400


def jit10(t):
    """#802: the seconds t sits after its */10 local cron match"""
    lt = time.localtime(t)
    return lt.tm_min % 10 * 60 + lt.tm_sec


def iso(t):
    return time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime(t))


def ts(t):
    return time.strftime("%Y-%m-%dT%H:%M:%S.000Z", time.gmtime(t))


def scheds(n, env=None):
    """(rc, header, [schedule], done, stderr)"""
    r = dch("--xray", n, "--schedules", "--json", env=env)
    ls = ref_lines(r.stdout) or [{}]
    return (r.returncode, ls[0], [l.get("schedule") for l in ls[1:-1]],
            ls[-1], r.stderr, r.stdout)


def ask(t, text, cwd):
    return {"type": "user", "cwd": cwd, "timestamp": ts(t),
            "message": {"content": text}}


def use(t, tuid, name, inp):
    return {"type": "assistant", "timestamp": ts(t), "message": {"content": [
        {"type": "tool_use", "id": tuid, "name": name, "input": inp}]}}


def res(t, tuid, r):
    return {"type": "user", "timestamp": ts(t), "toolUseResult": r,
            "message": {"content": [{"type": "tool_result",
                                     "tool_use_id": tuid,
                                     "content": "ok"}]}}


def fire(t, tid, **kw):
    return dict({"type": "system", "subtype": "scheduled_task_fire",
                 "timestamp": ts(t), "taskId": tid, "cron": "* * * * *",
                 "prompt": "fired", "isMeta": True}, **kw)


def cron(t, tuid, cid, prompt, recurring, cr="*/10 * * * *",
         human="every 10 minutes", nxt=None):
    r = {"id": cid, "humanSchedule": human, "recurring": recurring,
         "durable": False}
    if nxt is not None:
        r["nextFireAt"] = nxt * 1000
    return [use(t, tuid, "CronCreate", {"cron": cr, "prompt": prompt,
                                        "recurring": recurring}),
            res(t, tuid, r)]


LONG = "watch the deploy " + "x" * 283	# 300: whole (#800)
CAP = 8192					# SCH_PROMPT


def transcript(cwd):
    """the lines, the rows they make (chapters filled in later)"""
    return ([ask(B, "set up the jobs", cwd)] +
            cron(B + 60, "tu1", "aaaa0001", "check CI on #812", True,
                 nxt=NOW + 600) +
            cron(B + 60, "tu2", "bbbb0002", "drop me", False, cr="5 9 * * *",
                 human="at 09:05", nxt=NOW + 900) +
            cron(B + 60, "tu3", "cccc0003", LONG, False, cr="30 8 * * *",
                 human="at 08:30", nxt=B + 600) +
            [use(B + 120, "w1", "ScheduleWakeup",
                 {"delaySeconds": 1200, "reason": "waiting on CI",
                  "prompt": "check again", "noop": False}),
             res(B + 120, "w1", {"scheduledFor": (B + 1320) * 1000,
                                 "clampedDelaySeconds": 1200,
                                 "wasClamped": False}),
             {"type": "attachment", "timestamp": ts(B + 150), "attachment": {
                 "type": "session_cron_carry",
                 "tasks": [{"id": "aaaa0001", "cron": "*/10 * * * *",
                            "prompt": "check CI on #812",
                            "createdAt": (B + 60) * 1000, "recurring": True},
                           {"id": "bbbb0002", "cron": "5 9 * * *",
                            "prompt": "drop me",
                            "createdAt": (B + 60) * 1000, "recurring": False},
                           {"id": "cccc0003", "cron": "30 8 * * *",
                            "prompt": LONG,
                            "createdAt": (B + 60) * 1000, "recurring": False},
                           {"id": "eeee0005", "cron": "0 9 * * *",
                            "prompt": "old daily",
                            "createdAt": (NOW - 8 * 86400) * 1000,
                            "recurring": True}],
                 "ended": []}},
             ask(B + 600, "go on", cwd),
             fire(B + 600, "cccc0003"),
             use(B + 660, "tu4", "CronDelete", {"id": "bbbb0002"}),
             res(B + 660, "tu4", {"id": "bbbb0002"}),
             fire(B + 1320, "zz99", taskKind="loop", cronKind="loop"),
             use(B + 1380, "w2", "ScheduleWakeup",
                 {"delaySeconds": 1800, "reason": "still waiting",
                  "prompt": "check again", "noop": True}),
             res(B + 1380, "w2", {"scheduledFor": (NOW + 1800) * 1000,
                                  "clampedDelaySeconds": 1800,
                                  "wasClamped": False})])


def want(a0, a1, live):
    """the rows in their order: pending by next, the wake-up, the rest
    newest change first (not live: the ended cron among the rest)"""
    pend = "pending" if live else "ended"
    row = lambda **kw: dict(dict.fromkeys(KEYS), **kw)
    v = [
        row(id="aaaa0001", kind="cron", status=pend, recurring=True,
            cron="*/10 * * * *", human="every 10 minutes", durable=False,
            prompt="check CI on #812", created=iso(B + 60),
            next=iso(NOW + 600) if live else None,
            jitter_s=jit10(NOW + 600) if live else None,
            expires=iso(B + 60 + WEEK),
            fires=0, chapter=a0, created_chapter=a0),
        row(id="wakeup", kind="wakeup", status=pend, recurring=False,
            human="in 30m", durable=False, prompt="check again",
            reason="still waiting", created=iso(B + 1380),
            next=iso(NOW + 1800) if live else None,
            last_fired=iso(B + 1320), fires=1, noop_streak=1,
            chapter=a1, created_chapter=a1),
        row(id="bbbb0002", kind="cron", status="deleted", recurring=False,
            cron="5 9 * * *", human="at 09:05", durable=False,
            prompt="drop me", created=iso(B + 60), fires=0,
            chapter=a1, created_chapter=a0),
        row(id="cccc0003", kind="cron", status="fired", recurring=False,
            cron="30 8 * * *", human="at 08:30", durable=False,
            prompt=LONG, created=iso(B + 60), last_fired=iso(B + 600),
            fires=1, chapter=a1, created_chapter=a0),
        row(id="eeee0005", kind="cron", status="expired", recurring=True,
            cron="0 9 * * *", durable=False, prompt="old daily",
            created=iso(NOW - 8 * 86400),
            expires=iso(NOW - 8 * 86400 + WEEK), fires=0,
            chapter=a0, created_chapter=a0)]
    return v if live else v[1:] + v[:1]


def write(path, recs):
    with open(path, "w") as f:
        for o in recs:
            f.write(json.dumps(o) + "\n")


def anchors(n):
    rc, o, err = xray(n, "--json")
    return [c["anchor"] for c in (o or {}).get("chapters", [])]


def check_rows(what, n, sid, live, a, source="claude"):
    rc, h, rows, done, err, out = scheds(n)
    check("%s: the header, its keys in order" % what,
          rc == 0 and list(h) == HEAD and
          h == {"schema": 1, "block": "schedules", "session": n,
                "session_id": sid, "source": source, "live": live,
                "title": None, "partial": False}, (rc, out, err))
    check("%s: each row's keys in order, then done" % what,
          all(r and list(r) == KEYS for r in rows) and
          done == {"done": True, "count": 5, "dropped": 0}, out)
    w = want(a[0], a[1], live) if len(a) == 2 else None
    check("%s: pending, deleted, fired, the wake-up, expired; a 300 "
          "character prompt whole, no cut key; %s" % (what, "next set" if live else
                              "pending rows ended, no next"),
          rows == w, [(i, k, r.get(k), w[i].get(k)) for i, r in
                      enumerate(rows) if w and i < len(w) for k in KEYS
                      if r.get(k) != w[i].get(k)] if w else (rows, a))
    return out


def history(name, sid, cfg, cwd):
    sockdir = os.path.join(T, "dch-%d" % os.getuid())
    hdir = os.path.join(T, "state", "dch", "sessions",
                        sockdir.replace("/", "-"))
    os.makedirs(hdir, exist_ok=True)
    rec = {"name": name, "cwd": cwd, "end": "exited", "argv": ["claude"],
           "started": NOW - 7200, "updated": NOW - 60, "ended": NOW - 60,
           "sock_dir": sockdir,
           "agent": {"session_id": sid, "cwd": cwd, "config_dir": cfg}}
    with open(os.path.join(hdir, name + ".json"), "w") as f:
        f.write(json.dumps(rec) + "\n")


def codex(name, tid, beat):
    """an ended Codex: its History record and a fake rollout"""
    home = os.path.join(T, "codexhome")
    day = os.path.join(home, "sessions", "2026", "11", "10")
    os.makedirs(day, exist_ok=True)
    line = lambda s, typ, p: json.dumps({"timestamp": ts(B + s), "type": typ,
                                         "payload": p}) + "\n"
    msg = lambda role, kind, text: line(1, "response_item", {
        "type": "message", "role": role,
        "content": [{"type": kind, "text": text}]})
    body = (line(0, "session_meta", {"id": tid, "cwd": T,
                                     "cli_version": "0.167.2"}) +
            msg("user", "input_text", "fix the parser"))
    if beat:
        body += msg("user", "input_text",
                    "<heartbeat>\n  <automation_id>auto-1</automation_id>\n"
                    "  <current_time_iso>%s</current_time_iso>\n"
                    "  <instructions>\nCheck the build\n  </instructions>\n"
                    "</heartbeat>" % iso(B + 300))
    body += msg("assistant", "output_text", "done")
    p = os.path.join(day, "rollout-2026-11-10T10-00-00-%s.jsonl" % tid)
    with open(p, "w") as f:
        f.write(body)
    os.chmod(p, 0o600)
    sockdir = os.path.join(T, "dch-%d" % os.getuid())
    hdir = os.path.join(T, "state", "dch", "sessions",
                        sockdir.replace("/", "-"))
    os.makedirs(hdir, mode=0o700, exist_ok=True)
    rec = dict(name=name, sock_dir=sockdir, alias="", cwd=T, argv=["codex"],
               started=NOW - 660, updated=NOW - 60, ended=NOW - 60,
               end="exit 0", agent=None,
               codex={"thread_id": tid, "home": home})
    with open(os.path.join(hdir, name + ".json"), "w") as f:
        f.write(json.dumps(rec) + "\n")


def rec_get(n):
    p = os.path.join(T, "state", "dch", "sessions",
                     os.path.join(T, "dch-%d" % os.getuid()).replace("/", "-"),
                     n + ".json")
    try:
        with open(p) as f:
            return json.load(f)
    except (OSError, ValueError):
        return {}


def test_live_claude():
    """a fake Claude: live true; after it exits, its History record: live
    false, the pending rows ended"""
    n = "xs-live"
    bindir = os.path.join(T, "bin")
    fdir = os.path.join(T, "fake")
    proj = os.path.join(T, "proj")
    for d in (bindir, fdir, proj):
        os.makedirs(d, exist_ok=True)
    shutil.copy(os.path.join(HERE, "fake_claude.py"),
                os.path.join(bindir, "claude"))
    os.chmod(os.path.join(bindir, "claude"), 0o755)
    env = dict(ENV, PATH=bindir + ":" + ENV.get("PATH", "/usr/bin:/bin"),
               FAKE_CLAUDE_DIR=fdir, DCH_RECORD_MS="300")
    r = dch("--spawn", n, "--size", "80x24", "--cwd", proj, "claude",
            env=env)
    check("live: fake claude spawned", r.returncode == 0, r.stderr)
    sdir = os.path.join(HOME, ".claude", "sessions")
    rec = wait_for(lambda: [f for f in os.listdir(sdir)
                            if f.endswith(".json")]
                   if os.path.isdir(sdir) else None, 10)
    if not rec:
        check("live: the fake's session record", False)
        dch("-k", n)
        return
    sid = json.load(open(os.path.join(sdir, rec[0])))["sessionId"]
    pdir = os.path.join(HOME, ".claude", "projects", key(proj))
    os.makedirs(pdir, exist_ok=True)
    write(os.path.join(pdir, sid + ".jsonl"), transcript(proj))
    try:
        a = wait_for(lambda: (lambda x: x if len(x) == 2 else None)
                     (anchors(n)), 10) or []
        check_rows("live Claude", n, sid, True, a)
        # the record keeps the agent once a refresh saw it
        check("live: the record holds the agent",
              wait_for(lambda: (rec_get(n).get("agent") or {})
                       .get("session_id") == sid, 10), rec_get(n))
    finally:
        dch("-k", n)
    check("live: the exited session's History record",
          wait_for(lambda: rec_get(n).get("end"), 10), rec_get(n))
    check_rows("exited Claude (History)", n, sid, False, a)


def test_history():
    """a planted ended record: live false, ended rows"""
    cfg = os.path.join(HOME, ".claude")
    cwd = "/home/demo/sched"
    pdir = os.path.join(cfg, "projects", key(cwd))
    os.makedirs(pdir, exist_ok=True)
    write(os.path.join(pdir, HSID + ".jsonl"), transcript(cwd))
    history("xs-hist", HSID, cfg, cwd)
    check_rows("ended History record", "xs-hist", HSID, False,
               anchors("xs-hist"))
    # the read range cut: partial, as --tasks
    caps = dict(ENV, DCH_XRAY_CAPS="0:0:0:%d:%d" % (200, 600))
    # #850: --schedules reads a file up to 16 times head + tail whole
    rc, h, rows, done, err, out = scheds("xs-hist", env=caps)
    check("history: --schedules reads a file up to 16x the range whole",
          rc == 0 and h.get("partial") is False and done.get("done"), out)
    tiny = dict(ENV, DCH_XRAY_CAPS="0:0:0:%d:%d" % (10, 20))
    rc, h, rows, done, err, out = scheds("xs-hist", env=tiny)
    check("history: a read range that skipped bytes is partial",
          rc == 0 and h.get("partial") is True and done.get("done"), out)
    r = dch("--xray", "xs-hist", "--tasks", "--json", env=caps)
    h = (ref_lines(r.stdout) or [{}])[0]
    check("history: --tasks over the same cut range is partial (#783)",
          r.returncode == 0 and h.get("partial") is True, r.stdout)
    # the other blocks' headers say which block they are (#685)
    r = dch("--xray", "xs-hist", "--tasks", "--json")
    h = (ref_lines(r.stdout) or [{}])[0]
    check("tasks header: \"block\":\"tasks\" after schema",
          r.returncode == 0 and list(h)[:3] == ["schema", "block", "session"]
          and h["block"] == "tasks", r.stdout)
    r = dch("--xray", "xs-hist", "--memory", "--json")
    h = (ref_lines(r.stdout) or [{}])[0]
    check("memory header: \"block\":\"memory\" after schema",
          r.returncode == 0 and list(h)[:3] == ["schema", "block", "source"]
          and h["block"] == "memory", r.stdout)


def test_prompt_cap():
    """#800: a prompt past the cap is cut on a scalar with "cut":true right
    after "prompt"; a multibyte one never split mid-character"""
    cfg = os.path.join(HOME, ".claude")
    cwd = "/home/demo/schedcap"
    sid = "11111111-2222-4333-8444-5555555555e2"
    pdir = os.path.join(cfg, "projects", key(cwd))
    os.makedirs(pdir, exist_ok=True)
    big = "line one\n" + "y" * (CAP + 500)
    euro = "\u20ac" * 3000			# 9000 bytes; CAP % 3 == 2
    write(os.path.join(pdir, sid + ".jsonl"),
          [ask(B, "caps", cwd)] +
          cron(B + 60, "c1", "ffff0001", big, True, nxt=NOW + 600) +
          cron(B + 60, "c2", "ffff0002", euro, True, nxt=NOW + 700) +
          cron(B + 60, "c3", "ffff0003", "z" * CAP, True, nxt=NOW + 800))
    history("xs-cap", sid, cfg, cwd)
    rc, h, rows, done, err, out = scheds("xs-cap")
    by = {r.get("id"): r for r in rows if r}
    a, e, z = by.get("ffff0001", {}), by.get("ffff0002", {}), \
        by.get("ffff0003", {})
    after = lambda r: list(r)[list(r).index("prompt") + 1] if r else None
    check("cap: a prompt past 8 KiB cut at the cap, its lines kept, "
          "\"cut\":true right after \"prompt\"",
          rc == 0 and a.get("prompt") == big[:CAP] and a.get("cut") is True
          and after(a) == "cut", (rc, err, {k: (len(v) if
                                  isinstance(v, str) else v)
                                  for k, v in a.items()}))
    check("cap: a multibyte prompt cut on a character boundary",
          e.get("prompt") == "\u20ac" * (CAP // 3) and e.get("cut") is True,
          len(e.get("prompt") or ""))
    check("cap: a prompt of exactly the cap whole, no cut key",
          z.get("prompt") == "z" * CAP and "cut" not in z,
          len(z.get("prompt") or ""))


def test_codex():
    codex("xs-cx", TID, True)
    rc, h, rows, done, err, out = scheds("xs-cx")
    check("Codex: a heartbeat envelope gives a fired heartbeat row",
          rc == 0 and list(h) == HEAD and h["source"] == "codex" and
          h["session_id"] == TID and h["live"] is False and
          rows == [dict(dict.fromkeys(KEYS), id="auto-1", kind="heartbeat",
                        status="fired", recurring=False, durable=False,
                        prompt="Check the build", created=iso(B + 300),
                        last_fired=iso(B + 300), fires=1,
                        chapter=rows[0]["chapter"] if rows else None,
                        created_chapter=rows[0]["created_chapter"]
                        if rows else None)] and
          done == {"done": True, "count": 1, "dropped": 0}, out)
    codex("xs-cx2", TID2, False)
    rc, h, rows, done, err, out = scheds("xs-cx2")
    check("Codex: no heartbeat: no row, the warn in the header",
          rc == 0 and h.get("source") == "codex" and rows == [] and
          list(h) == HEAD + ["warn"] and
          h["warn"] == "Codex CLI has no session scheduler; Codex app "
          "automations show when they fire" and
          done == {"done": True, "count": 0, "dropped": 0}, out)


def test_shell():
    n = "xs-sh"
    try:
        r = dch("--spawn", n, "--size", "80x24", "sh", "-c", "sleep 60")
        check("shell: spawned", r.returncode == 0, r.stderr)
        rc, o, err = xray(n, "--json")
        rc, h, rows, done, err, out = scheds(n)
        check("shell: source none, live false, no row",
              rc == 0 and list(h) == HEAD and h["source"] == "none" and
              h["live"] is False and h["session"] == n and
              h["session_id"] == (o or {}).get("session_id") and
              rows == [] and
              done == {"done": True, "count": 0, "dropped": 0}, out)
    finally:
        dch("-k", n)


def test_usage():
    for a, msg in (
            (["--ref", "#1"], "--schedules and --ref"),
            (["--search", "needle"], "--schedules and --search"),
            (["--chapter", "f1:0"], "--schedules and --chapter"),
            (["--clear"], "--schedules and --clear"),
            (["--tasks"], "--schedules and --tasks"),
            (["--memory"], "--schedules and --memory"),
            (["--questions"], "--questions and --schedules"),
            (["--schedules"], "--schedules twice"),
            (["--since", "1h"], "--since takes --json only")):
        r = dch("--xray", "xs-hist", "--schedules", *a, "--json")
        check("usage: --schedules with %s: exit 2" % a[0],
              r.returncode == 2 and r.stdout == "" and
              r.stderr == "dch: bad usage: %s\n" % msg,
              (r.returncode, r.stdout, r.stderr))
    r = dch("--xray", "xs-hist", "--schedules")
    check("usage: --schedules without --json: exit 2",
          r.returncode == 2 and r.stdout == "" and
          "--json is required" in r.stderr, (r.returncode, r.stderr))


def test_durable():
    """an ended record whose transcript made two durable crons, the fake
    project's .claude/scheduled_tasks.json rewritten between asks"""
    cfg = os.path.join(HOME, ".claude")
    cwd = os.path.join(T, "dproj")
    sid = "11111111-2222-4333-8444-5555555555d9"
    pdir = os.path.join(cfg, "projects", key(cwd))
    cdir = os.path.join(cwd, ".claude")
    os.makedirs(pdir, exist_ok=True)
    os.makedirs(cdir, exist_ok=True)
    lines = [ask(B, "durable jobs", cwd)]
    for tu, cid, rec in (("d1", "dddd0001", True), ("d2", "dddd0002", False)):
        lines += [use(B + 60, tu, "CronCreate", {"cron": "*/10 * * * *",
                                                 "prompt": "p " + cid,
                                                 "recurring": rec,
                                                 "durable": True}),
                  res(B + 60, tu, {"id": cid, "humanSchedule": "x",
                                   "recurring": rec, "durable": True,
                                   "nextFireAt": (NOW + 600) * 1000})]
    write(os.path.join(pdir, sid + ".jsonl"), lines)
    history("xs-dur", sid, cfg, cwd)
    fpath = os.path.join(cdir, "scheduled_tasks.json")

    def task(cid, **kw):
        return dict({"id": cid, "cron": "*/10 * * * *", "prompt": "p " + cid,
                     "createdAt": (B + 60) * 1000}, **kw)

    def put(body):
        if os.path.lexists(fpath):
            os.unlink(fpath)
        if body is not None:
            with open(fpath, "w") as f:
                f.write(body)

    def ask_rows(what, st1, st2, warn=False, last=None):
        rc, h, rows, done, err, out = scheds("xs-dur")
        by = {r["id"]: r for r in rows if r}
        check("durable: %s" % what,
              rc == 0 and h.get("live") is False and
              sorted(by) == ["dddd0001", "dddd0002"] and
              by["dddd0001"]["status"] == st1 and
              by["dddd0002"]["status"] == st2 and
              by["dddd0001"]["durable"] is True and
              by["dddd0001"]["last_fired"] == last and
              (list(h) == HEAD + ["warn"] and
               "scheduled_tasks.json" in h["warn"] if warn
               else list(h) == HEAD), out)

    put(None)
    ask_rows("no file: both pending (the transcript's), no warn",
             "pending", "pending")
    rc, h, rows, done, err, out = scheds("xs-dur")
    by = {r["id"]: r for r in rows if r}
    check("#802 durable: the recurring */10 cron's jitter_s is next past "
          "its match, the one-shot's null",
          by.get("dddd0001", {}).get("jitter_s") == jit10(NOW + 600) and
          by.get("dddd0001", {}).get("next") == iso(NOW + 600) and
          "jitter_s" in by.get("dddd0002", {}) and
          by["dddd0002"]["jitter_s"] is None, out)
    put(json.dumps({"tasks": [task("dddd0001", recurring=True,
                                   lastFiredAt=(NOW - 30) * 1000),
                              task("ffff0009")]}))
    ask_rows("listed stays pending with the file's lastFiredAt; not listed "
             "ended; a file-only job is not added",
             "pending", "ended", last=iso(NOW - 30))
    put(json.dumps({"tasks": []}))
    ask_rows("an empty task list: both ended", "ended", "ended")
    put('{"tasks": [ {"id": "dddd0001"')
    ask_rows("a malformed file: the transcript's answer and a warn",
             "pending", "pending", warn=True)
    other = os.path.join(T, "elsewhere.json")
    with open(other, "w") as f:
        f.write(json.dumps({"tasks": []}))
    put(None)
    os.symlink(other, fpath)
    ask_rows("a symlinked file is refused: the transcript's answer, no warn",
             "pending", "pending")
    put(json.dumps({"tasks": []}) + " " * (1 << 20))
    ask_rows("a file over 1 MiB is refused: the transcript's answer, no "
             "warn", "pending", "pending")
    put(None)
    # a durable recurring cron 8 days old: permanent in the file never ages
    old = NOW - 8 * 86400
    sid8 = "11111111-2222-4333-8444-5555555555da"
    write(os.path.join(pdir, sid8 + ".jsonl"),
          [ask(old, "old job", cwd),
           use(old, "p1", "CronCreate", {"cron": "0 9 * * *", "prompt": "daily",
                                         "recurring": True, "durable": True}),
           res(old, "p1", {"id": "eeee0008", "humanSchedule": "x",
                           "recurring": True, "durable": True})])
    history("xs-dur8", sid8, cfg, cwd)
    for perm, st, exp in ((True, "pending", None),
                          (False, "expired", iso(old + WEEK))):
        t8 = dict(task("eeee0008", recurring=True, createdAt=old * 1000),
                  **({"permanent": True} if perm else {}))
        put(json.dumps({"tasks": [t8]}))
        rc, h, rows, done, err, out = scheds("xs-dur8")
        check("durable: a recurring cron 8 days old, %s: %s, expires %s" %
              ("permanent" if perm else "not permanent", st, exp),
              rc == 0 and len(rows) == 1 and rows[0]["status"] == st and
              rows[0]["expires"] == exp, out)
    put(json.dumps({"tasks": []}))
    rc, h, rows, done, err, out = scheds("xs-dur8")
    check("durable: XB3 a recurring cron 8 days old the file does not list "
          "is expired", rc == 0 and len(rows) == 1 and
          rows[0]["status"] == "expired" and
          rows[0]["expires"] == iso(old + WEEK), out)
    for first, st in ((True, "expired"), (False, "pending")):
        ta = dict(task("eeee0008", recurring=True, createdAt=old * 1000),
                  permanent=first)
        tb = dict(ta, permanent=not first)
        put(json.dumps({"tasks": [ta, tb]}))
        rc, h, rows, done, err, out = scheds("xs-dur8")
        check("durable: XB12 a repeated id, the last entry wins (first "
              "permanent=%s): %s" % (first, st),
              rc == 0 and len(rows) == 1 and rows[0]["status"] == st, out)
    put(json.dumps({"tasks": [task("dddd0001", recurring=True, lastFiredAt=(
        NOW + 365 * 86400) * 1000), task("dddd0002")]}))
    ask_rows("XB10 a lastFiredAt a year ahead is ignored", "pending",
             "pending", last=None)
    put(json.dumps({"tasks": []}))
    real = cdir + "_real"
    os.rename(cdir, real)
    os.symlink(real, cdir)
    ask_rows("XB11 a symlinked .claude is refused: the transcript's answer, "
             "no warn", "pending", "pending")
    os.unlink(cdir)
    os.rename(real, cdir)
    put(None)


def gone(t, tuid, cid):
    return [use(t, tuid, "CronDelete", {"id": cid}), res(t, tuid, {"id": cid})]


def test_chain():
    """#801: a live fake Claude re-creating its crons after restarts; a
    History session holding a deleted twin of one of them"""
    cfg = os.path.join(HOME, ".claude")
    P, X = "check the deploy", "*/5 * * * *"
    L = "review the daily spend " * 8   # 184 chars: the title is its 120
    # another session: the deleted twin of the live one's "solo" cron
    ocwd = "/home/demo/other"
    osid = "11111111-2222-4333-8444-5555555555db"
    odir = os.path.join(cfg, "projects", key(ocwd))
    os.makedirs(odir, exist_ok=True)
    write(os.path.join(odir, osid + ".jsonl"),
          [ask(B, "other", ocwd)] + cron(B + 10, "o1", "9999aaaa", "solo",
                                         True, cr=X) +
          [fire(B + 20, "9999aaaa"), fire(B + 30, "9999aaaa")] +
          gone(B + 40, "o2", "9999aaaa"))
    history("xs-other", osid, cfg, ocwd)
    n = "xs-chain"
    bindir = os.path.join(T, "bin")
    fdir = os.path.join(T, "fake2")
    proj = os.path.join(T, "proj2")
    for d in (bindir, fdir, proj):
        os.makedirs(d, exist_ok=True)
    shutil.copy(os.path.join(HERE, "fake_claude.py"),
                os.path.join(bindir, "claude"))
    os.chmod(os.path.join(bindir, "claude"), 0o755)
    env = dict(ENV, PATH=bindir + ":" + ENV.get("PATH", "/usr/bin:/bin"),
               FAKE_CLAUDE_DIR=fdir, DCH_RECORD_MS="300")
    r = dch("--spawn", n, "--size", "80x24", "--cwd", proj, "claude",
            env=env)
    check("chain: fake claude spawned", r.returncode == 0, r.stderr)
    sdir = os.path.join(HOME, ".claude", "sessions")
    sid = wait_for(lambda: next((json.load(open(os.path.join(sdir, f)))
                                 ["sessionId"] for f in os.listdir(sdir)
                                 if f.endswith(".json") and
                                 json.load(open(os.path.join(sdir, f)))
                                 .get("cwd") in (proj, os.path.realpath(proj))),
                                None)
                   if os.path.isdir(sdir) else None, 10)
    if not sid:
        check("chain: the fake's session record", False, os.listdir(sdir))
        dch("-k", n)
        return
    pdir = os.path.join(cfg, "projects", key(proj))
    os.makedirs(pdir, exist_ok=True)
    write(os.path.join(pdir, sid + ".jsonl"),
          [ask(B, "jobs", proj)] +
          # the chain of 3: two deleted, one pending
          cron(B + 60, "c1", "8b4b0001", P, True, cr=X) +
          [fire(B + 120, "8b4b0001"), fire(B + 180, "8b4b0001")] +
          gone(B + 200, "c1d", "8b4b0001") +
          cron(B + 300, "c2", "8b4b0002", P, True, cr=X) +
          [fire(B + 400, "8b4b0002")] +
          gone(B + 500, "c2d", "8b4b0002") +
          cron(B + 600, "c3", "ee990003", P, True, cr=X, nxt=NOW + 300) +
          # the same cron, another prompt: no carry
          cron(B + 60, "d1", "dddd0011", "check the build", True, cr=X) +
          [fire(B + 90, "dddd0011")] +
          gone(B + 100, "d1d", "dddd0011") +
          cron(B + 610, "d2", "dddd0012", "check the tests", True, cr=X,
               nxt=NOW + 300) +
          # its twin is deleted in another session only: no carry
          cron(B + 620, "s1", "5050aaaa", "solo", True, cr=X,
               nxt=NOW + 300) +
          # #804: re-created with the prompt's tail edited: still a chain
          cron(B + 70, "e1", "eeee0001", L + " old tail", True, cr=X) +
          [fire(B + 80, "eeee0001")] +
          gone(B + 90, "e1d", "eeee0001") +
          cron(B + 630, "e2", "eeee0002", L + " new, longer tail", True,
               cr=X, nxt=NOW + 300))
    try:
        def ready():
            rc, h, rows, done, err, out = scheds(n)
            by = {x["id"]: x for x in rows if x}
            return (by, out) if len(by) == 8 and h.get("live") else None
        got = wait_for(ready, 10)
        by, out = got if got else ({}, None)
        c1, c2, c3 = (by.get(k, {}) for k in ("8b4b0001", "8b4b0002",
                                              "ee990003"))
        check("chain: the pending one carries fires 2+1+0, last_fired the "
              "latest, previous_id the second",
              c3.get("status") == "pending" and c3.get("fires") == 3 and
              c3.get("last_fired") == iso(B + 400) and
              c3.get("previous_id") == "8b4b0002", out)
        check("chain: the deleted rows unchanged",
              c1.get("status") == "deleted" and c1.get("fires") == 2 and
              c1.get("last_fired") == iso(B + 180) and
              c1.get("previous_id") is None and
              c2.get("status") == "deleted" and c2.get("fires") == 1 and
              c2.get("last_fired") == iso(B + 400) and
              c2.get("previous_id") is None, out)
        d2 = by.get("dddd0012", {})
        check("chain: the same cron with another prompt carries nothing",
              d2.get("status") == "pending" and d2.get("fires") == 0 and
              d2.get("last_fired") is None and d2.get("previous_id") is None,
              out)
        s1 = by.get("5050aaaa", {})
        check("chain: another session's deleted twin carries nothing",
              s1.get("status") == "pending" and s1.get("fires") == 0 and
              s1.get("last_fired") is None and s1.get("previous_id") is None,
              out)
        e2 = by.get("eeee0002", {})
        check("#804 chain: a prompt edited past its title still carries",
              e2.get("fires") == 1 and e2.get("last_fired") == iso(B + 80)
              and e2.get("previous_id") == "eeee0001", out)
        rc, h, rows, done, err, out = scheds("xs-other")
        check("chain: the other session's deleted twin unchanged",
              rc == 0 and len(rows) == 1 and rows[0]["fires"] == 2 and
              rows[0]["previous_id"] is None, out)
    finally:
        dch("-k", n)


def test_jitter():
    """#802: Claude Code's nextFireAt for a recurring "7 * * * *" with id
    8000aaaa: the :07 match plus min(0x8000aaaa / 2^32 x 0.5 x 1 h, 30 min)
    = 900.029 s; jitter_s 900, next the jittered fire"""
    cfg = os.path.join(HOME, ".claude")
    cwd = os.path.join(T, "jproj")
    sid = "11111111-2222-4333-8444-5555555555dc"
    pdir = os.path.join(cfg, "projects", key(cwd))
    os.makedirs(pdir, exist_ok=True)
    os.makedirs(os.path.join(cwd, ".claude"), exist_ok=True)
    p = NOW + 60
    while time.localtime(p).tm_min != 7:
        p += 60
    ms = p * 1000 + int(0x8000aaaa / 2 ** 32 * 0.5 * 3600000)
    lines = [ask(B, "hourly jobs", cwd)]
    for tu, cid, rec, nxt in (("j1", "8000aaaa", True, ms),
                              ("j2", "8000bbbb", False, p * 1000)):
        lines += [use(B + 60, tu, "CronCreate", {"cron": "7 * * * *",
                                                 "prompt": "p " + cid,
                                                 "recurring": rec,
                                                 "durable": True}),
                  res(B + 60, tu, {"id": cid, "humanSchedule": "x",
                                   "recurring": rec, "durable": True,
                                   "nextFireAt": nxt})]
    write(os.path.join(pdir, sid + ".jsonl"), lines)
    history("xs-jit", sid, cfg, cwd)
    rc, h, rows, done, err, out = scheds("xs-jit")
    by = {r["id"]: r for r in rows if r}
    a, b = by.get("8000aaaa", {}), by.get("8000bbbb", {})
    check("#802 recurring hourly cron, known id: jitter_s 900 right after "
          "next, next the plain :07 plus it",
          rc == 0 and a.get("status") == "pending" and
          list(a).index("jitter_s") == list(a).index("next") + 1 and
          a.get("jitter_s") == 900 and a.get("next") == iso(p + 900), out)
    check("#802 a one-shot cron: jitter_s null", "jitter_s" in b and
          b["jitter_s"] is None and b.get("next") == iso(p), out)

    # NIT-XI55: Claude Code refuses an empty list element, trailing included
    ok = "1 * * * *"
    bad = ["1, * * * *", ",1 * * * *", "1,,2 * * * *", "* 1, * * *",
           "* * * 1, *"]
    sid2 = "11111111-2222-4333-8444-5555555555dd"
    lines = [ask(B, "empty elements", cwd)]
    for i, cr in enumerate([ok] + bad):
        lines += [use(B + 60, "e%d" % i, "CronCreate",
                      {"cron": cr, "prompt": "e%d" % i, "recurring": True,
                       "durable": True}),
                  res(B + 60, "e%d" % i,
                      {"id": "8000%04x" % i, "humanSchedule": "x",
                       "recurring": True, "durable": True,
                       "nextFireAt": ms})]
    write(os.path.join(pdir, sid2 + ".jsonl"), lines)
    history("xs-jit2", sid2, cfg, cwd)
    rc, h, rows, done, err, out = scheds("xs-jit2")
    check("#802 an empty list element (trailing comma too): jitter_s null",
          rc == 0 and len(rows) == 6 and
          all(r.get("jitter_s") is None for r in rows
              if r.get("cron") != ok) and
          [r for r in rows if r.get("cron") == ok] != [] and
          all("jitter_s" in r for r in rows), out)


def test_chain_many():
    """NIT-XI54: XR_SCHEDS pending crons with one cron and distinct 120-char
    titles: the chain takes each title once, not per pair"""
    cfg = os.path.join(HOME, ".claude")
    cwd = os.path.join(T, "bproj")
    sid = "11111111-2222-4333-8444-5555555555de"
    pdir = os.path.join(cfg, "projects", key(cwd))
    os.makedirs(pdir, exist_ok=True)
    lines = [ask(B, "many crons", cwd)]
    for i in range(5000):
        tu, cid = "m%d" % i, "%08x" % (0x70000000 + i)
        lines += [use(B + 60, tu, "CronCreate",
                      {"cron": "*/10 * * * *", "recurring": True,
                       "prompt": "%05d " % i + "z" * 140, "durable": True}),
                  res(B + 60, tu, {"id": cid, "humanSchedule": "x",
                                   "recurring": True, "durable": True})]
    write(os.path.join(pdir, sid + ".jsonl"), lines)
    history("xs-many", sid, cfg, cwd)
    t0 = time.time()
    rc, h, rows, done, err, out = scheds("xs-many")
    el = time.time() - t0
    check("NIT-XI54 5000 pending crons, one cron, distinct titles: %.1f s"
          % el, rc == 0 and len(rows) == 5000 and el < 5, "%d rows" %
          len(rows))


def main():
    print("xray_schedules_test: %s" % DCH)
    try:
        test_history()
        test_prompt_cap()
        test_usage()
        test_codex()
        test_shell()
        test_live_claude()
        test_durable()
        test_chain()
        test_jitter()
        test_chain_many()
    finally:
        kill_all()
        shutil.rmtree(T, ignore_errors=True)
    if fails[0]:
        print("%d failed" % fails[0])
        sys.exit(1)


if __name__ == "__main__":
    main()
