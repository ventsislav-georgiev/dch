#!/usr/bin/env python3
"""`dch --xray <n> --prompts --json` and `--refs --json` (#767): the light
reads of the corpus `--xray <n> --json` builds, newest first, as JSON lines,
over fake transcripts only.

  - the header ("block", source, live, partial) and done lines
  - prompts: the corpus's chapters newest first, the same anchor, i, offset,
    at, kind and text (its title); a prompt over 120 characters "cut":true
  - refs: the corpus's refs newest last mention first, the same counts,
    last_at the mention's time
  - --limit N: the newest N, the rest counted in done's dropped
  - response_from: only on a row whose chapter shares a response (#906)
  - an ended record with no transcript: the header, no row
  - the usage errors, --requests' refusal, an unknown session

Run:  python3 tests/xray_light_test.py    (uses ./dch; run.sh isolates)
"""
import isolate  # noqa: F401  first (#930)
import json, os, shutil, sys, time

from xray_cli_lib import *  # noqa: E402,F401,F403

HEAD = ["schema", "block", "session", "session_id", "source", "live",
        "partial"]
SID = "11111111-2222-4333-8444-5555555555e7"
NOW = int(time.time()) // 60 * 60
B = NOW - 3600
LONG = "please refactor the parser " + "y" * 200


def ts(t):
    return time.strftime("%Y-%m-%dT%H:%M:%S.000Z", time.gmtime(t))


def ask(t, text, cwd):
    return {"type": "user", "cwd": cwd, "timestamp": ts(t),
            "message": {"content": text}}


def say(t, text):
    return {"type": "assistant", "timestamp": ts(t),
            "message": {"content": [{"type": "text", "text": text}]}}


def history(name, sid, cfg, cwd, agent=True):
    sockdir = os.path.join(T, "dch-%d" % os.getuid())
    hdir = os.path.join(T, "state", "dch", "sessions",
                        sockdir.replace("/", "-"))
    os.makedirs(hdir, exist_ok=True)
    rec = {"name": name, "cwd": cwd, "end": "exited", "argv": ["claude"],
           "started": NOW - 7200, "updated": NOW - 60, "ended": NOW - 60,
           "sock_dir": sockdir,
           "agent": {"session_id": sid, "cwd": cwd, "config_dir": cfg}
           if agent else None}
    with open(os.path.join(hdir, name + ".json"), "w") as f:
        f.write(json.dumps(rec) + "\n")


def light(n, *a):
    """(rc, header, [row], done, stderr, stdout)"""
    r = dch("--xray", n, *a, "--json")
    ls = ref_lines(r.stdout) or [{}]
    return (r.returncode, ls[0], ls[1:-1], ls[-1] if len(ls) > 1 else {},
            r.stderr, r.stdout)


def plant():
    cfg = os.path.join(HOME, ".claude")
    cwd = "/home/demo/light"
    pdir = os.path.join(cfg, "projects", key(cwd))
    os.makedirs(pdir, exist_ok=True)
    recs = [ask(B, "look at src/alpha.c please", cwd),
            say(B + 10, "src/alpha.c has the loop; see src/beta.c too"),
            ask(B + 600, "now check src/beta.c and docs/guide.md", cwd),
            say(B + 610, "docs/guide.md is fine"),
            ask(B + 1200, LONG, cwd),
            say(B + 1210, "done with src/gamma.c"),
            ask(B + 1800, "and src/alpha.c once more", cwd),
            say(B + 1810, "ok")]
    with open(os.path.join(pdir, SID + ".jsonl"), "w") as f:
        for o in recs:
            f.write(json.dumps(o) + "\n")
    history("xl-hist", SID, cfg, cwd)
    history("xl-empty", "", cfg, cwd, agent=False)


def test_prompts():
    n = "xl-hist"
    rc, full, err = xray(n, "--json")
    chs = (full or {}).get("chapters", [])
    check("corpus: four chapters to compare with", rc == 0 and len(chs) == 4,
          (rc, err, len(chs)))
    rc, h, rows, done, err, out = light(n, "--prompts")
    check("prompts: the header, its keys in order",
          rc == 0 and list(h) == HEAD and
          h == {"schema": 1, "block": "prompts", "session": n,
                "session_id": SID, "source": "claude", "live": False,
                "partial": False}, (rc, out, err))
    ps = [r.get("prompt") or {} for r in rows]
    check("prompts: one row per chapter, newest first, then done",
          [p.get("anchor") for p in ps] ==
          [c["anchor"] for c in reversed(chs)] and
          done == {"done": True, "count": 4, "dropped": 0}, out)
    check("prompts: i, offset, at, kind and text are the corpus's",
          all(p.get("i") == c["i"] and p.get("offset") == c["offset"] and
              p.get("at") == c["at"] and p.get("kind") == c["kind"] and
              p.get("text") == c["title"]
              for p, c in zip(ps, reversed(chs))), out)
    check("prompts: newest first by time",
          [p.get("at") for p in ps] == [B + 1800, B + 1200, B + 600, B], ps)
    check("prompts: a prompt over 120 characters is cut, \"cut\":true",
          len(ps) == 4 and ps[1].get("text") == LONG[:120] and
          ps[1].get("cut") is True and
          all("cut" not in p for i, p in enumerate(ps) if i != 1), ps)
    rc, h, rows, done, err, out = light(n, "--prompts", "--limit", "2")
    check("prompts --limit 2: the newest two, two dropped",
          rc == 0 and [r["prompt"]["anchor"] for r in rows] ==
          [c["anchor"] for c in reversed(chs)][:2] and
          done == {"done": True, "count": 2, "dropped": 2}, out)


def test_refs():
    n = "xl-hist"
    rc, full, err = xray(n, "--json")
    want = {r["key"]: r["count"] for r in (full or {}).get("refs", [])}
    rc, h, rows, done, err, out = light(n, "--refs")
    rs = [r.get("ref") or {} for r in rows]
    check("refs: the header", rc == 0 and list(h) == HEAD and
          h.get("block") == "refs" and h.get("source") == "claude", out)
    check("refs: the corpus's keys and counts",
          {r.get("key"): r.get("count") for r in rs} == want and
          done == {"done": True, "count": len(want), "dropped": 0},
          (want, out))
    order = [r.get("text", "").split("/light/")[-1] for r in rs
             if r.get("shape") == "file"]
    check("refs: newest last mention first (alpha.c, mentioned again last, "
          "on top)", order[:1] == ["src/alpha.c"] and
          order.index("src/gamma.c") < order.index("docs/guide.md")
          if "src/gamma.c" in order and "docs/guide.md" in order else False,
          order)
    check("refs: last_at the newest mention's time, descending",
          rs and rs[0].get("last_at") == B + 1800 and
          all(a.get("last_at") >= b.get("last_at")
              for a, b in zip(rs, rs[1:])), rs)
    rc, h, rows, done, err, out = light(n, "--refs", "--limit", "1")
    check("refs --limit 1: the newest one, the rest dropped",
          rc == 0 and len(rows) == 1 and rows[0]["ref"] == rs[0] and
          done == {"done": True, "count": 1, "dropped": len(want) - 1}, out)
    # #783: a read range that skipped bytes says so on both light reads
    caps = dict(ENV, DCH_XRAY_CAPS="0:0:0:200:300")
    for blk in ("--prompts", "--refs"):
        r = dch("--xray", n, blk, "--limit", "1", "--json", env=caps)
        hs = ref_lines(r.stdout) or [{}]
        check("%s: a capped read's header says partial true (#783)" % blk,
              r.returncode == 0 and hs[0].get("partial") is True and
              hs[-1].get("done") is True, r.stdout)


def test_empty():
    for blk in ("--prompts", "--refs"):
        rc, h, rows, done, err, out = light("xl-empty", blk)
        check("empty %s: no corpus: the header, source none, no row" % blk,
              rc == 0 and h.get("source") == "none" and rows == [] and
              done == {"done": True, "count": 0, "dropped": 0}, (rc, out, err))


def test_usage():
    for a, msg in [
            (["--prompts", "--refs"], "--prompts and --refs"),
            (["--prompts", "--tasks"], "--prompts and --tasks"),
            (["--refs", "--follow"], "--refs and --follow"),
            (["--refs", "--search", "foo"], "--refs and --search"),
            (["--prompts", "--since", "1h"], "--prompts and --since"),
            (["--limit", "5"], "--limit comes with --prompts or --refs"),
            (["--prompts", "--limit", "0"], "--limit takes 1 to 1000"),
            (["--prompts", "--limit", "1001"], "--limit takes 1 to 1000"),
            (["--prompts", "--limit", "-3"], "--limit takes 1 to 1000"),
            (["--prompts", "--limit", "5x"], "--limit takes 1 to 1000"),
            (["--prompts", "--limit", " 5"], "--limit takes 1 to 1000"),
            (["--prompts", "--limit", "\t5"], "--limit takes 1 to 1000"),
            (["--prompts", "--prompts"], "--prompts twice")]:
        r = dch("--xray", "xl-hist", *a, "--json")
        check("usage %s: exit 2, %s" % (" ".join(a), msg),
              r.returncode == 2 and r.stdout == "" and
              r.stderr == "dch: bad usage: %s\n" % msg, (r.returncode,
                                                          r.stderr))
    r = dch("--xray", "xl-hist", "--prompts", "--json", "--limit")
    check("usage: --limit without a value: exit 2",
          r.returncode == 2 and
          r.stderr == "dch: bad usage: --limit needs a value\n", r.stderr)
    r = dch("--xray", "xl-hist", "--prompts")
    check("usage: --prompts without --json: exit 2",
          r.returncode == 2 and "--json is required" in r.stderr, r.stderr)
    r = dch("--xray", "h:xl-hist", "--requests", "--prompts", "--json")
    check("usage: --requests takes no --prompts",
          r.returncode == 2 and "--requests takes" in r.stderr, r.stderr)
    a = dch("--xray", "xl-nosuch", "--json")
    b = dch("--xray", "xl-nosuch", "--prompts", "--json")
    check("an unknown session: --json's exit and message",
          b.returncode == a.returncode != 0 and b.stderr == a.stderr,
          (a.returncode, a.stderr, b.returncode, b.stderr))


def test_shared():
    """#906: a prompt sent into a running turn shares the turn's response;
    its --prompts row carries response_from, the full chapter's anchor."""
    cfg = os.path.join(HOME, ".claude")
    cwd = "/home/demo/shared"
    pdir = os.path.join(cfg, "projects", key(cwd))
    os.makedirs(pdir, exist_ok=True)
    sid = "11111111-2222-4333-8444-555555555906"
    tool = {"type": "assistant", "message": {"stop_reason": "tool_use",
            "content": [{"type": "tool_use", "id": "t1", "name": "Bash",
                         "input": {"command": "true"}}]}}
    res = {"type": "user", "message": {"content": [
        {"type": "tool_result", "tool_use_id": "t1", "content": "ok"}]}}
    queued = {"type": "attachment", "attachment": {
        "type": "queued_command", "commandMode": "prompt",
        "prompt": "ask B"}}
    said = {"type": "assistant", "message": {"stop_reason": "end_turn",
            "content": [{"type": "text", "text": "answer both"}]}}
    dur = {"type": "system", "subtype": "turn_duration", "durationMs": 9}
    lines = [ask(B, "ask A", cwd), tool, res, queued, said, dur,
             ask(B + 60, "ask C", cwd), say(B + 70, "done C"), dur]
    with open(os.path.join(pdir, sid + ".jsonl"), "w") as f:
        for o in lines:
            f.write(json.dumps(o) + "\n")
    history("xl-shared", sid, cfg, cwd)
    rc, full, err = xray("xl-shared", "--json")
    chs = (full or {}).get("chapters", [])
    rc, h, rows, done, err, out = light("xl-shared", "--prompts")
    ps = [r.get("prompt") or {} for r in rows]
    check("shared: response_from on the chapter that shares, the full "
          "chapter's anchor; the lone prompt has none",
          len(chs) == 3 and len(ps) == 3 and
          chs[0].get("response_from") == chs[1]["anchor"] and
          ps[2].get("response_from") == chs[1]["anchor"] and
          all(("response_from" in p) == ("response_from" in c)
              for p, c in zip(ps, reversed(chs))) and
          "response_from" not in ps[0], (chs, out, err))
def main():
    print("xray_light_test: %s" % DCH)
    try:
        plant()
        test_prompts()
        test_refs()
        test_shared()
        test_empty()
        test_usage()
    finally:
        kill_all()
        shutil.rmtree(T, ignore_errors=True)
    if fails[0]:
        print("%d failed" % fails[0])
        sys.exit(1)


if __name__ == "__main__":
    main()
