#!/usr/bin/env python3
"""A message told with `dch --tell` and Claude's first reply to it (#978):
"tell", "reply", "reply_offset", "reply_cut" on its chapter, over synthetic
transcripts in the record shapes a real Claude Code 2.1.355 writes (an idle
session: queue-operation lines, then a user record with a peer origin; a
running turn: a queued_command attachment after the tool's result, its
timestamp the arrival's).

Run:  python3 tests/xray_tell_test.py    (uses ./dch; run.sh isolates)
"""
import isolate  # noqa: F401  first (#930)
import json, os, shutil, sys, time

from xray_cli_lib import *  # noqa: E402,F401,F403
from xray_follow_test import Follow  # noqa: E402
from xray_schedules_test import history  # noqa: E402
import xray_schedules_state_test as ss  # noqa: E402

NAME = "operator (dch tell)"
VOICE = ("voice message %s from the operator, transcribed from speech, words "
         "may be misheard: go by the meaning, and ask back when a name or an "
         "action is unclear or cannot be undone. Before anything else, answer "
         "in one or two sentences to be read aloud, in the language of the "
         "message, with no code, paths or ids. If you then work on, make the "
         "first paragraph of your last answer a short spoken summary too. "
         "Text: %s")
CWD = "/home/demo/tell"
SID = "11111111-2222-4333-8444-555555555978"
KEYS = ("tell", "reply", "reply_offset", "reply_cut", "reply_cut_chars",
        "reply_summary", "reply_summary_offset", "reply_summary_cut",
        "reply_summary_cut_chars")


def origin(body, name=NAME):
    return {"kind": "peer", "from": "uds:/tmp/x.sock", "msg_id": "m1",
            "name": name, "body": body}


def wrap(body, name=NAME):
    return ("Another Claude session sent a message:\n<cross-session-message "
            'from="uds:/tmp/x.sock" from-name="%s">\n%s\n'
            "</cross-session-message>" % (name, body))


def qop(op):
    return {"type": "queue-operation", "operation": op,
            "timestamp": "2026-12-30T10:00:00.000Z"}


def idle(body, name=NAME):
    return [qop("enqueue"), qop("dequeue"),
            {"type": "user", "isMeta": True, "origin": origin(body, name),
             "timestamp": "2026-12-30T10:00:01.000Z", "cwd": CWD,
             "message": {"role": "user", "content": wrap(body, name)}}]


def step(body, name=NAME):
    return [qop("remove"),
            {"type": "attachment", "timestamp": "2026-12-30T09:00:00.000Z",
             "attachment": {"type": "queued_command", "commandMode": "prompt",
                            "prompt": wrap(body, name),
                            "origin": origin(body, name)}}]


def queued(text):
    return [{"type": "attachment", "attachment": {
        "type": "queued_command", "commandMode": "prompt", "prompt": text}}]


def ask(text):
    return [{"type": "user", "cwd": CWD,
             "message": {"role": "user", "content": text}}]


def say(text, stop="tool_use", **k):
    return [dict({"type": "assistant", "message": {
        "stop_reason": stop,
        "content": [{"type": "text", "text": text}]}}, **k)]


def think(text, stop="tool_use"):
    return [{"type": "assistant", "message": {
        "stop_reason": stop,
        "content": [{"type": "thinking", "thinking": text}]}}]


def call(i):
    return [{"type": "assistant", "message": {
        "stop_reason": "tool_use",
        "content": [{"type": "tool_use", "id": i, "name": "Bash",
                     "input": {"command": "true"}}]}}]


def result(i):
    return [{"type": "user", "message": {"content": [
        {"type": "tool_result", "tool_use_id": i, "content": "ok"}]}}]


def run(i):
    return call(i) + result(i)


DUR = [{"type": "system", "subtype": "turn_duration", "durationMs": 9}]
# /usage as a running Claude Code records it: system records, its echo and
# its output
LOCAL = [{"type": "system", "subtype": "local_command", "content": c}
         for c in ("<command-name>/usage</command-name>\n<command-message>"
                   "usage</command-message>\n<command-args></command-args>",
                   "<local-command-stdout>41%</local-command-stdout>")]
COMPACT = [{"type": "system", "subtype": "compact_boundary",
            "content": "Conversation compacted"},
           {"type": "user", "isCompactSummary": True,
            "message": {"content": "This session is being continued"}}]


def v(i, text="how is it going"):
    return VOICE % (i, text)


def body_of(recs):
    return "".join(json.dumps(o) + "\n" for o in recs)


def line_of(path, off):
    with open(path, "rb") as f:
        f.seek(off)
        return json.loads(f.readline())


def plant(recs, name="xt"):
    cfg = os.path.join(HOME, ".claude")
    pdir = os.path.join(cfg, "projects", key(CWD))
    os.makedirs(pdir, exist_ok=True)
    tp = os.path.join(pdir, SID + ".jsonl")
    with open(tp, "w") as f:
        f.write(body_of(recs))
    history(name, SID, cfg, CWD)
    return tp


def chapters(recs, env=None):
    tp = plant(recs)
    rc, o, err = xray("xt", "--json", env=env)
    return (o or {}).get("chapters", []), tp


def told(ch):
    """the told chapters: (id, kind, title, reply)"""
    return [(c["tell"]["id"], c["tell"]["kind"], c["title"], c.get("reply"))
            for c in ch if "tell" in c]


def row(what, recs, want, env=None):
    """recs' told chapters are want; each reply's offset is its line"""
    ch, tp = chapters(recs, env)
    ok = told(ch) == want
    for c in ch:
        if "tell" not in c:     # no other chapter has a key of these
            ok = ok and not [k for k in KEYS if k in c]
        if "reply" in c and "reply_cut" not in c:
            ok = ok and any(b.get("text", "").strip() == c["reply"] for b in
                            line_of(tp, c["reply_offset"])["message"]
                            ["content"])
        elif "reply" not in c:
            ok = ok and not [k for k in KEYS[1:] if k in c]
    check(what, ok, (told(ch), ch))
    return ch


H = "how is it going"


def test_rows():
    start = ask("start") + run("a1")
    ch = row("idle: the message's chapter, titled by its text, with the reply",
             ask("start") + say("hi", "end_turn") + DUR + idle(v("v-1")) +
             think("hm") + say("  All good.\n", "end_turn") + DUR,
             [("v-1", "voice", H, "All good.")])
    check("idle: peer stays, after it tell; response is the turn's",
          len(ch) == 2 and ch[1].get("peer") == NAME and
          ch[1].get("response") == "All good." and
          list(ch[1])[8:12] == ["peer", "tell", "response", "reply"] and
          not [k for k in KEYS if k in ch[0]], ch)
    ch = row("inside a step: the text being written when it came is not the "
             "reply; tools after the reply leave it",
             ask("start") + say("I am on it") + call("a1") + result("a1") +
             step(v("v2")) + say("Halfway there.") + run("a2") +
             say("done all", "end_turn") + DUR,
             [("v2", "voice", H, "Halfway there.")])
    check("inside a step: response is the turn's last text still",
          [c.get("response") for c in ch] == ["done all"] * 2 and
          ch[0].get("response_from") == ch[1]["anchor"], ch)
    row("a turn still running after the reply has it",
        start + step(v("v2")) + say("Halfway.") + run("a2") + call("a3"),
        [("v2", "voice", H, "Halfway.")])
    row("a text-only turn: the message waits, then its own turn answers",
        ask("start") + [qop("enqueue")] + say("long text", "end_turn") +
        [qop("dequeue")] + idle(v("v3"))[2:] + DUR + say("Yes.", "end_turn"),
        [("v3", "voice", H, "Yes.")])
    row("two in one step, a typed prompt between: both get the one text",
        start + step(v("a")) + queued("typed too") + step(v("b", "second")) +
        say("Both.") + run("a2") + say("end", "end_turn"),
        [("a", "voice", H, "Both."), ("b", "voice", "second", "Both.")])
    row("a typed prompt, then a message in one step: a chapter of its own",
        start + queued("typed first") + step(v("b")) + say("Sure."),
        [("b", "voice", H, "Sure.")])
    row("two in later steps of one turn, a typed prompt between",
        start + step(v("a")) + run("a2") + queued("typed too") + run("a3") +
        step(v("b", "second")) + run("a4") + say("Both now."),
        [("a", "voice", H, "Both now."), ("b", "voice", "second",
                                          "Both now.")])
    row("the second message after the first's reply gets its own",
        start + step(v("a")) + say("one") + run("a2") + step(v("b")) +
        say("two") + run("a3") + say("three", "end_turn"),
        [("a", "voice", H, "one"), ("b", "voice", H, "two")])
    row("two while idle: each its own turn and reply",
        idle(v("a")) + say("one", "end_turn") + DUR + idle(v("b")) +
        say("two", "end_turn") + DUR,
        [("a", "voice", H, "one"), ("b", "voice", H, "two")])
    row("a turn that ends with no text: none, a later text is not it",
        start + step(v("a")) + run("a2") + think("x", "end_turn") + DUR +
        say("woken by a timer", "end_turn"), [("a", "voice", H, None)])
    # a silent turn has no step at all: its thinking's text is left out
    for what, c in (("an empty thinking", [{"type": "thinking",
                                            "thinking": "",
                                            "signature": "c2ln"}]),
                    ("empty content", [])):
        row("a turn that ends with %s: none, the next one's is its own" % what,
            idle(v("a")) + [{"type": "assistant", "message": {
                "stop_reason": "end_turn", "content": c}}] + DUR +
            idle(v("b", "second")) + say("Mine.", "end_turn") + DUR,
            [("a", "voice", H, None), ("b", "voice", "second", "Mine.")])
    row("Claude killed in its turn, resumed, compacted: the next one's reply "
        "is its own",
        start + step(v("a")) + run("a2") + COMPACT + idle(v("b", "second")) +
        say("Mine.", "end_turn") + DUR,
        [("a", "voice", H, None), ("b", "voice", "second", "Mine.")])
    row("queued past an end_turn with no turn_duration ever: none",
        start + step(v("a")) + run("a2") + think("x", "end_turn") +
        queued("next") + say("for next", "end_turn"),
        [("a", "voice", H, None)])
    for what, p in (("a typed prompt", ask("new")),
                    ("a slash command", ask(
                        "<command-name>/status</command-name>")),
                    ("another session's message", idle("hi", "qa"))):
        row("%s starts a turn first: no reply" % what,
            idle(v("a")) + run("a2") + p + say("for the new one"),
            [("a", "voice", H, None)])
    row("right after it, before any step: no reply either",
        idle(v("a")) + ask("new") + say("for the new one"),
        [("a", "voice", H, None)])
    row("two waiting for a text-only turn, delivered together as two user "
        "records: both get the one text",
        ask("start") + [qop("enqueue"), qop("enqueue")] +
        say("long text", "end_turn") + DUR + idle(v("a"))[1:] +
        idle(v("b", "second"))[1:] + say("Both.", "end_turn"),
        [("a", "voice", H, "Both."), ("b", "voice", "second", "Both.")])
    row("two user records with a step between: the first gets none",
        idle(v("a")) + think("x") + idle(v("b", "second")) + say("Mine."),
        [("a", "voice", H, None), ("b", "voice", "second", "Mine.")])
    row("a local command between (it starts no model turn): the reply stays",
        start + step(v("a")) + run("a2") + LOCAL + say("Still yours."),
        [("a", "voice", H, "Still yours.")])
    row("an image alone starts a turn first: no reply",
        idle(v("a")) + run("a2") + ask([{"type": "image", "source": {
            "type": "base64", "data": "aa"}}]) + say("for the image"),
        [("a", "voice", H, None)])
    row("queued past an end_turn where turn_duration marks ends (a Stop "
        "hook's): the turn goes on",
        ask("s") + say("x", "end_turn") + DUR + start + step(v("a")) +
        run("a2") + think("x", "end_turn") + queued("go on") + say("On it."),
        [("a", "voice", H, "On it.")])
    row("/clear between: no reply",
        idle(v("a")) + run("a2") + ask("<command-name>/clear</command-name>") +
        say("fresh"), [("a", "voice", H, None)])
    row("compaction between: the turn goes on, its text is the reply",
        start + step(v("a")) + run("a2") + COMPACT + say("After it."),
        [("a", "voice", H, "After it.")])
    row("a message right after a compaction has its own chapter",
        start + COMPACT + step(v("a")) + say("Here."),
        [("a", "voice", H, "Here.")])
    row("subagent text and thinking are never the reply",
        start + step(v("a")) + say("side", isSidechain=True, agentId="g1") +
        think("hm") + say("  \n ") + say("Main."),
        [("a", "voice", H, "Main.")])
    ch = row("another kind: its title, the text's first line",
             idle("note message n.1 from the operator. Text: one\ntwo") +
             say("ok"), [("n.1", "note", "one", "ok")])
    row("a blank text: the title is the notice's own line",
        idle("note message n.2 from the operator. Text:  \n ") + say("ok"),
        [("n.2", "note", "note message n.2 from the operator. Text:", "ok")])
    big = "h" + "\U0001f600" * 700 + "t"
    ch, _ = chapters(idle(v("a")) + say(big, "end_turn"))
    c = ch[0] if ch else {}
    check("a long reply is cut as response is",
          c.get("reply_cut") is True and c.get("reply") == c.get("response")
          and "\n\u2026\n" in c["reply"] and
          c.get("reply_cut_chars") == c.get("response_cut_chars") > 0, c)


# the lines Claude Code writes between a message, a thinking and a tool call
NOISE = [{"type": t, "timestamp": "2026-12-30T10:00:02.000Z"}
         for t in ("call-started", "api-request", "api-request-blob")]


def shown(text, disp="summarized", stop="tool_use", **k):
    """a thinking as the terminal shows it: thinkingDisplay on the line"""
    o = dict(think(text, stop)[0], thinkingDurationMs=1, **k)
    return [dict(o, thinkingDisplay=disp) if disp else o]


def test_summary():
    """#994: reply_summary, the shown thinking a tool call followed"""
    def srow(what, recs, want):
        """want: (id, reply, reply_summary); its offset is its line"""
        ch, tp = chapters(recs)
        t = [c for c in ch if "tell" in c]
        ok = [(c["tell"]["id"], c.get("reply"), c.get("reply_summary"))
              for c in t] == want
        for c in ch:
            if c.get("reply_summary") and "reply_summary_cut" not in c:
                ok = ok and line_of(tp, c["reply_summary_offset"])[
                    "message"]["content"][0]["thinking"].strip() == \
                    c["reply_summary"]
            elif "reply_summary" not in c:
                ok = ok and not [k for k in c if k.startswith("reply_s")]
        check("summary: " + what, ok, ch)
        return t

    start = ask("start") + run("a1")
    a = start + step(v("a"))
    two = call("t1") + call("t2")
    srow("the case: at the tool call, the turn still running",
         a + shown(" Fine so far.\n") + [qop("call-started")] + two,
         [("a", None, "Fine so far.")])
    srow("no tool call yet: none", a + shown("Fine."), [("a", None, None)])
    srow("a text between: the reply alone",
         a + shown("Fine.") + say("Hi.") + two, [("a", "Hi.", None)])
    srow("two thinkings: the later",
         a + shown("one") + shown("two") + two, [("a", None, "two")])
    srow("later thinking and tools change nothing, a later reply joins it",
         a + shown("one") + run("t1") + shown("two") + run("t2") +
         say("Done.", "end_turn") + DUR, [("a", "Done.", "one")])
    srow("a tool call with no thinking before it does not end the wait",
         a + run("t1") + shown("one") + run("t2"), [("a", None, "one")])
    srow("two told before one thinking: both",
         a + step(v("b")) + shown("one") + two,
         [("a", None, "one"), ("b", None, "one")])
    srow("one told between the thinking and the tool call waits for its own",
         a + shown("one") + step(v("b")) + run("t1") + shown("two") +
         run("t2"), [("a", None, "one"), ("b", None, "two")])
    srow("one told after the first's summary gets its own",
         a + shown("one") + run("t1") + step(v("b")) + shown("two") +
         run("t2"), [("a", None, "one"), ("b", None, "two")])
    srow("a compaction between", a + shown("one") + COMPACT + two,
         [("a", None, "one")])
    srow("a compaction after", a + shown("one") + run("t1") + COMPACT +
         shown("two") + run("t2"), [("a", None, "one")])
    for what, r in (("no thinkingDisplay", shown("x", None)),
                    ("omitted", shown("x", "omitted")),
                    ("blank", shown(" \n")),
                    ("redacted", [dict(shown("x")[0], message={
                        "stop_reason": "tool_use", "content": [{
                            "type": "redacted_thinking", "thinking": "x"}]})]),
                    ("a subagent's", shown("x", isSidechain=True,
                                           agentId="g1"))):
        srow("%s: none" % what, a + r + two, [("a", None, None)])
    srow("a subagent's tool call does not give it",
         a + shown("x") + [dict(call("s1")[0], isSidechain=True,
                                agentId="g1")], [("a", None, None)])
    srow("lines of other types all between, as Claude Code writes them",
         a + NOISE + shown("one") + NOISE + two, [("a", None, "one")])
    srow("the turn ended with no text: given there, later tools leave it",
         a + shown("x", stop="end_turn") + DUR + shown("y") + two,
         [("a", None, "x")])
    srow("the turn ended after a text: the reply alone",
         a + shown("x") + say("Hi.", "end_turn") + DUR, [("a", "Hi.", None)])
    srow("the turn ended, one told since the thinking: that one waits on",
         a + shown("x") + step(v("b")) + DUR, [("a", None, "x"),
                                               ("b", None, None)])
    srow("...and gets its own",
         a + shown("x") + step(v("b")) + DUR + shown("y") + two,
         [("a", None, "x"), ("b", None, "y")])
    srow("a new turn: none", a + shown("x") + ask("new") + two,
         [("a", None, None)])
    t = srow("a long one is cut", a + shown("h" + "\U0001f600" * 700 + "t") +
             two, [("a", None, "h" + "\U0001f600" * 255 + "\n\u2026\n" +
                    "\U0001f600" * 255 + "t")])
    check("summary: the scalars left out", t and
          t[0].get("reply_summary_cut") is True and
          t[0].get("reply_summary_cut_chars") == 190, t)


def test_never():
    """no chapter gets tell but by its record's origin and its body"""
    L32, L33 = "k" * 32, "k" * 33
    for b in ("hello", "voice message a from the operator", "voice message a "
              "from the operator; Text: x", " " + v("a"), "voice message "
              "from the operator. Text: x", "-v message a from the operator. "
              "Text: x", "v message -a from the operator. Text: x",
              "v v message a from the operator. Text: x",
              L33 + " message a from the operator. Text: x",
              "v message " + L33 + " from the operator. Text: x"):
        ch, _ = chapters(idle(b) + say("ok", "end_turn"))
        check("the name with another body: a plain peer prompt: %r" % b[:44],
              len(ch) == 1 and ch[0].get("peer") == NAME and
              ch[0]["title"].strip() == b.strip()[:120].strip() and
              not [k for k in KEYS if k in ch[0]], ch)
    row("a kind and an id of 32 bytes",
        idle("%s message %s from the operator. Text: x" % (L32, L32)) +
        say("ok"), [(L32, L32, "x", "ok")])
    a = v("a")
    for what, r in (("typed", ask(a)), ("typed with the wrapper",
                                        ask(wrap(a))),
                    ("another sender", idle(a, "operator (dch tell) ")),
                    ("a hand-back", [dict(idle(a)[2], origin=dict(
                        origin(a), handback=True))]),
                    ("typed into a turn", ask("x") + run("a1") + queued(a))):
        ch, _ = chapters(r + say("ok", "end_turn"))
        check("the same words, %s: no tell, no reply" % what,
              ch and not [k for c in ch for k in KEYS if k in c], ch)
    # what the told chapters show beside the new keys and the title is what
    # another session's message shows
    f = lambda name: (
        ask("start") + run("a1") + step(v("a"), name) + say("one") +
        run("a2") + say("two", "end_turn") + DUR + idle(v("b"), name) +
        say("three", "end_turn") + DUR)
    pad = lambda n: n.ljust(len(NAME), "x")
    x, _ = chapters(f(NAME))
    y, _ = chapters(f(pad("qa")))
    cut = lambda ch: [{k: w for k, w in c.items()
                       if k not in KEYS + ("title", "peer")} for c in ch]
    check("every other key is as on a message of another session",
          len(told(x)) == 2 and not told(y) and cut(x) == cut(y), (x, y))


def test_reads():
    """--prompts, --chapter, a read with a hole in it, light --ref"""
    ch, _ = chapters(ask("start") + run("a1") + step(v("a")) + say("one"))
    r = dch("--xray", "xt", "--prompts", "--json")
    ps = [json.loads(s).get("prompt") for s in r.stdout.splitlines()]
    ps = [p for p in ps if p]
    check("--prompts: tell on its row", len(ps) == 2 and
          ps[0].get("tell") == {"id": "a", "kind": "voice"} and
          ps[0]["text"] == H and "tell" not in ps[1], r.stdout)
    rc, c, err, raw = chapter("xt", ch[1]["anchor"])
    check("--chapter: tell in its head", rc == 0 and c and
          c.get("tell") == {"id": "a", "kind": "voice"}, raw)
    # the head has the message, the hole its reply, the tail another text
    recs = (ask("start") + run("a1") + step(v("a")) + run("a2") +
            say("the reply") + run("a3") * 200 + say("much later"))
    n = len(body_of(recs[:len(recs) - 404]))
    caps = dict(ENV, DCH_XRAY_CAPS="0:0:0:%d:%d" % (n + 10, 3000))
    row("a read with a hole after the message: no reply, never a wrong one",
        recs, [("a", "voice", H, None)], env=caps)
    row("the same read whole: the reply", recs,
        [("a", "voice", H, "the reply")])
    head = ask("start") + run("a1") + step(v("a")) + shown("x")
    more = head + say("the reply") + run("a3") * 200 + call("a4")
    row("a read with a hole after the shown thinking: no reply_summary", more,
        [("a", "voice", H, None)], env=dict(
            ENV, DCH_XRAY_CAPS="0:0:0:%d:%d" % (len(body_of(head)) + 10,
                                                3000)))
    caps = dict(ENV, DCH_XRAY_CAPS="0:0:0:%d:%d" %
                (len(body_of(recs[:1])) + 10, 3000))
    row("a read that begins after the message: no told chapter", recs, [],
        env=caps)

    # 4096-byte lines: a light --ref window starts at line 256
    def fill(o):
        o = dict(o, pad="")
        return dict(o, pad="z" * (4095 - len(json.dumps(o))))
    ref = "note message n1 from the operator. Text: see #4711"
    for what, mid in (("at a window's start", ask("typed") + [
            step(ref)[1]]), ("after a result whose call is older",
                             call("a9") + result("a9") + [idle(ref)[2]])):
        at = 255 + len(mid) - 1
        L = ask("start") + say("pad") * 254 + mid
        L += say("pad") * (600 - len(L))
        plant([fill(o) for o in L])
        got = []
        for a in ([], ["--full"]):
            r = dch("--xray", "xt", "--ref", "#4711", "--json", *a,
                    env=dict(ENV, DCH_XRAY_NOCLOCK="1"))
            got.append([json.loads(s)["mention"]["chapter"]
                        for s in r.stdout.splitlines()
                        if "mention" in json.loads(s)])
        check("light --ref, the message %s: its own chapter, as --full" % what,
              got[0] == got[1] and len(got[0]) == 1 and
              str(got[0][0]).endswith(":%d" % (at * 4096)), (at * 4096, got))
    # --search's windows are 1 MiB and 2 bytes from the file's end: the last
    # one's first line is 256 lines before it
    for what, older, mid in (
            ("first in a window after a typed prompt", ask("typed"), []),
            ("after a result whose call is in the older window", call("a8"),
             result("a8"))):
        L = ask("start") + say("pad") * 342 + older + mid + [step(ref)[1]]
        L += say("pad") * (600 - len(L))
        plant([fill(o) for o in L])
        r = dch("--xray", "xt", "--search", "4711", "--json")
        hs = json.loads(r.stdout or "{}").get("hits", [])
        at = (344 + len(mid)) * 4096
        check("--search, the message %s: its own chapter" % what,
              len(hs) == 1 and str(hs[0]["chapter"]).endswith(":%d" % at),
              (at, r.stdout, r.stderr))


def test_live():
    """a live session: --follow's deltas in a running turn, a late follow,
    the saved decode"""
    n = "xt-live"
    path, proj = ss.spawn(n, "projtell")
    if not path:
        check("the fake's session record", False)
        return

    def add(recs, mode="a"):
        with open(path, mode) as f:
            f.write(body_of(recs))

    def rm():
        for f in os.listdir(os.path.dirname(sock(n))):
            if f.startswith(n + ".sock.xray."):
                os.unlink(os.path.join(os.path.dirname(sock(n)), f))

    def one():
        r = dch("--xray", n, "--json", "--perf")
        out = r.stdout.rstrip("\n").split("\n")
        return out[0], json.loads(out[-1]).get("perf", {})

    is_v = lambda o: o.get("chapter", {}).get("tell", {}).get("id") == "v9"
    add(ask("start") + run("a1"), "w")
    fl = Follow(n)
    try:
        fl.wait(lambda o: "snapshot" in o)
        time.sleep(0.6)
        add(call("a2"))
        time.sleep(0.4)
        k = len(fl.got)
        add(result("a2") + step(v("v9")))
        a = fl.wait(is_v, frm=k)
        check("follow: the message's chapter comes in the running turn, no "
              "reply yet", a and "reply" not in a[0]["chapter"] and
              a[0]["chapter"]["title"] == H, fl.objs(k))
        time.sleep(0.4)
        k = len(fl.got)
        t0 = time.time()
        add(say("Halfway there.") + call("a3"))
        b = fl.wait(lambda o: is_v(o) and "reply" in o["chapter"], frm=k)
        dt = next((t for t, o in fl.got[k:] if b and o is b[0]), 1e12) - t0
        check("follow: the reply comes as the chapter's delta, the turn "
              "still running", b and b[0]["chapter"]["reply"] ==
              "Halfway there." and "response" not in b[0]["chapter"] and
              "reset" not in fl.kinds(k), fl.objs(k))
        check("follow: within 1 s of the write (%.0f ms)" % (dt * 1000),
              dt < (3 if SANITIZED else 1), dt)
        late = Follow(n)
        try:
            s = late.wait(lambda o: "snapshot" in o)
            check("a follow that starts late shows both",
                  s and [(c["tell"]["id"], c.get("reply")) for c in
                         s[0]["snapshot"]["chapters"] if "tell" in c] ==
                  [("v9", "Halfway there.")], s)
        finally:
            late.stop()
        # #994: an answer in the shown thinking alone
        is_s = lambda o: o.get("chapter", {}).get("tell", {}).get("id") == "s1"
        k = len(fl.got)
        add(result("a3") + step(v("s1", "sum")) + NOISE + shown("Looking."))
        a = fl.wait(is_s, frm=k)
        time.sleep(1.2)
        check("follow: no reply_summary while no tool call came", a and
              not [o for o in fl.objs(k) if "reply_summary" in json.dumps(o)],
              fl.objs(k))
        k = len(fl.got)
        t0 = time.time()
        add(NOISE + call("s2"))
        b = fl.wait(lambda o: is_s(o) and "reply_summary" in o["chapter"],
                    frm=k)
        dt = next((t for t, o in fl.got[k:] if b and o is b[0]), 1e12) - t0
        check("follow: the reply_summary comes as the chapter's delta, the "
              "turn still running", b and "reply" not in b[0]["chapter"] and
              b[0]["chapter"]["reply_summary"] == "Looking." and
              "reset" not in fl.kinds(k), fl.objs(k))
        check("follow: within 1 s of the tool call's line (%.0f ms)" %
              (dt * 1000), dt < (3 if SANITIZED else 1), dt)
        k = len(fl.got)
        add(result("s2") + say("Found it.") + call("s3"))
        b = fl.wait(lambda o: is_s(o) and "reply" in o["chapter"], frm=k)
        check("follow: a later reply joins it", b and
              b[0]["chapter"]["reply"] == "Found it." and
              b[0]["chapter"]["reply_summary"] == "Looking.", fl.objs(k))
        k = len(fl.got)
        add(result("s3") + step(v("s4", "end")) +
            shown("All done.", stop="end_turn") + DUR)
        b = fl.wait(lambda o: o.get("chapter", {}).get("tell", {}).get("id")
                    == "s4" and "reply_summary" in o["chapter"], frm=k)
        check("follow: the turn's end gives it too", b and
              b[0]["chapter"]["reply_summary"] == "All done.", fl.objs(k))
        has = lambda ch: [(c["tell"]["id"], c.get("reply"),
                           c.get("reply_summary")) for c in ch if "tell" in c]
        want = [("v9", "Halfway there.", None), ("s1", "Found it.",
                "Looking."), ("s4", None, "All done.")]
        r = dch("--xray", n, "--recent", "--json")
        check("--recent --json has both keys", r.returncode == 0 and
              has(json.loads(r.stdout)["chapters"]) == want, r.stdout)
        for what, extra in (("starts late", ()), ("is --recent",
                                                  ["--recent"])):
            late = Follow(n, extra=extra)
            try:
                s = late.wait(lambda o: "snapshot" in o)
                check("a follow that %s shows both keys" % what, s and
                      has(s[0]["snapshot"]["chapters"]) == want, s)
                if extra:
                    k = len(late.got)
                    add(ask("go") + run("a3") + step(v("s5", "more")) +
                        shown("On it.") + call("s6"))
                    b = late.wait(lambda o: o.get("chapter", {}).get(
                        "reply_summary") == "On it.", frm=k)
                    check("--recent --follow: the delta has it", b and
                          b[0]["chapter"]["tell"]["id"] == "s5",
                          late.objs(k))
                    add(result("s6") + say("ok") + run("a3") + call("a3"))
            finally:
                late.stop()
    finally:
        fl.stop()

    # #994: saved at every line border of the case, then the rest
    case = (ask("start") + run("c1") + step(v("c", "cut")) + NOISE +
            shown("First.") + step(v("d", "cut 2")) + NOISE + call("c2") +
            result("c2") + shown("Second.") + call("c3") + result("c3") +
            say("Read aloud.") + step(v("e", "cut 3")) +
            shown("Third.", stop="end_turn") + DUR)
    bad, warm = [], 0
    rm()
    add(case, "w")
    cold, _ = one()
    for k in range(1, len(case)):
        rm()
        add(case[:k], "w")
        one()
        add(case[k:])
        a, pa = one()
        warm += pa.get("bytes") == len(body_of(case[k:]))
        if a != cold:
            bad.append((k, a))
    check("saved decode cut at each of %d line borders: the cold answer" %
          (len(case) - 1), not bad and warm == len(case) - 1 and
          [(c["tell"]["id"], c.get("reply"), c.get("reply_summary"))
           for c in json.loads(cold)["chapters"] if "tell" in c] ==
          [("c", "Read aloud.", "First."), ("d", "Read aloud.", "Second."),
           ("e", None, "Third.")], (bad, warm, cold))
    check("the saved result: the same answer", one()[0] == cold, cold)
    add(ask("start") + run("a1") + call("a3"), "w")

    # saved with the message waiting, then the reply's line, then more
    rm()
    add(result("a3") + say("a") + run("a4") + step(v("w1", "again")), "a")
    one()
    a, pa = one()
    check("saved decode: warm, the message waits", "load_ms" not in pa and
          told(json.loads(a)["chapters"])[-1] == ("w1", "voice", "again",
                                                  None), (pa, a))
    for what, more, want in (
            ("then its reply", run("a5") + say("Yes, again."), "Yes, again."),
            ("then more lines", run("a6") + say("the end", "end_turn") + DUR,
             "Yes, again.")):
        add(more)
        a, pa = one()
        rm()
        b, pb = one()
        check("saved decode, %s: only the new bytes read, the cold answer" %
              what, a == b and pa.get("bytes") == len(body_of(more)) <
              pb.get("bytes", 0) and
              told(json.loads(a)["chapters"])[-1][3] == want, (pa, pb, a))
    dch("-k", n)


def main():
    print("xray_tell_test: %s" % DCH)
    try:
        test_rows()
        test_summary()
        test_never()
        test_reads()
        test_live()
    finally:
        kill_all()
        shutil.rmtree(T, ignore_errors=True)
    if fails[0]:
        print("%d failed" % fails[0])
        sys.exit(1)


if __name__ == "__main__":
    main()
