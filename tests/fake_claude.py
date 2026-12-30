#!/usr/bin/env python3
"""Stand-in for Claude Code, for agent_restart_test.py. Not a test itself.

Installed as `claude` first on PATH. Like the real CLI it writes
$HOME/.claude/sessions/<pid>.json (CLAUDE_CONFIG_DIR wins), paints a composer
between two rules with a dim placeholder, goes busy for a turn per submitted
message, queues messages typed while busy, exits on /exit printing the
`claude --resume <id>` line, and accepts --resume <id>. Its composer
word-wraps at the pane's width and keeps a paste's line breaks; Ctrl-U kills
to the start of the visual row, or the newline before it, as Claude Code
2.1.318's deleteToLineStart does; Backspace deletes one character. Ctrl-D
twice within 2s on an empty composer exits as /exit does. A "!" typed (not
pasted) into an empty composer enters bash mode, its prefix "!" in place of
"❯"; Backspace on an empty bash query leaves it; Enter there runs only a "run <cmd>",
logs bash and leaves it.

State lives in $FAKE_CLAUDE_DIR:
  version           installed version (read at start and by --version)
  version_ctl       JSON knobs of --version: sleep, rc, linger; version_runs
                    gets a line per run (#921)
  version_hold      while there, --version of a binary whose resolved path
                    holds this text does not answer
  <session>.ctl     JSON knobs the test flips while the fake runs:
                    shell, subagents, busy (queued: messages queued),
                    shows (what the box shows in place of the typed text;
                    "composed": that in NFC, as 2.1.355 does),
                    dialog, draft, noexit, crash,
                    mangle, decoy, quote, turn_ms, dialog_on_paste (a prompt comes
                    up as a paste ends; "known": one dch detects),
                    pasted_decoy (a "[Pasted text #1
                    +3 lines]" transcript line), eat_enters (ignore that
                    many Enters on a draft, as a just-resumed Claude did),
                    lag_ms (a paste shows in the composer that late),
                    fold (an Enter read together with typed text folds
                    into it, as Claude Code's paste detection does),
                    exit_ms (/exit takes that long to quit), die_ms
                    (a kill or exit leaves the process that long),
                    peer (fields merged into its session record, as a
                    native-messaging Claude publishes),
                    dialog_after_keys (N: the prompt comes up with the Nth
                    panel Up/Down, #905),
                    dialog_on_kill (the first Ctrl-U raises a known
                    prompt over the draft instead of killing a row),
                    type_on_kill (text a human types after each Ctrl-U
                    kills its row: the composer never empties),
                    screen (rows painted in place of the composer and
                    footer: a dialog; every key typed then is logged as
                    key, and a digit dismisses it until the knob changes,
                    unless sticky), above (rows painted above the composer),
                    tear ([torn_ms, whole_ms]: while a draft shows, the
                    screen is caught mid-repaint torn_ms out of every
                    torn_ms + whole_ms: the rows above the composer drawn,
                    the composer and below not yet, as a mirror read
                    between the pty chunks of a long draft's frame sees it),
                    name (the session name Claude Code 2.1.322 paints into
                    the composer's top rule), bgwork (background work an
                    idle record does not show, a monitor say: /exit then
                    raises Claude Code's "Background work is running"
                    prompt, as it does under shell; "1" or Enter exits, "3"
                    or Esc stays), exit_eaten (every Enter on a typed
                    /exit is ignored: it stays in the composer), mcp_ms
                    (read at start: its MCP servers connect that long after
                    start, the record says idle at once unless
                    MCP_CONNECTION_NONBLOCKING=0 makes it wait; each turn logs mcp, true once they
                    have), bash (the composer is in bash mode, as a
                    human left it), key_cap (a draft stops growing at
                    that many characters: typed text never lands whole),
                    tasks (#713, read at start for its files: a /tasks
                    dialog laid out as Claude Code 2.1.332's "Background"
                    list, see TASKS below), norec (no session
                    record, as a Claude Code before them), footer (rows
                    painted below the footer: a status line, a shells
                    notice), emit (raw bytes written after each paint: a
                    caret shape, a cursor show), nodraw (N: the first N
                    --resume launches hide the cursor and hang without
                    drawing until trust_raw is set, logged nodraw, #919), draw_ms (a --resume
                    launch draws its first frame that late), first (a
                    --resume launch draws frames of rows alone before the
                    rest, each logged first, #932), trust_raw (a
                    --resume launch draws the folder-trust prompt over
                    whatever the screen held), exit_keep (/exit leaves the
                    frame on screen),
                    emit_split (strings
                    written after it one by one, 0.3 s apart: a sequence
                    split across pty reads); a peer change rewrites
                    the record
  <session>.log     JSON lines: start (argv, cwd, sid, the CLAUDE*,
                    DCH_REVIVE* and Claude Code tool env keys, CLAUDE_CONFIG_DIR's value as
                    cfg, MCP_CONNECTION_NONBLOCKING's value as nonblocking), line (typed), turn (a message taken),
                    enter_dialog (Enter while a prompt is up: it would have
                    answered it), enter_eaten, enter_folded, key (typed while a screen
                    knob is up), paste (a paste's start, before lag_ms),
                    exit_prompt (the work it lists), exit_answer (the key),
                    bash (a bash mode submit, its query),
                    exit
<session> is DCH_SESSION, which the master sets for its child.
"""
import json, os, select, signal, subprocess, sys, termios, time
import textwrap, tty, unicodedata, uuid

D = os.environ["FAKE_CLAUDE_DIR"]
SESS = os.environ.get("DCH_SESSION", "nosession")
DECOY = "00000000-dead-beef-0000-000000000000"


def slurp(name, default=""):
    try:
        with open(os.path.join(D, name)) as f:
            return f.read().strip()
    except OSError:
        return default


VERSION = slurp("version", "0.0.0")
if sys.argv[1:2] == ["--version"]:
    # version_ctl: JSON knobs of a first launch (#921): sleep (seconds
    # before it answers), rc, linger (a child keeps its stdout that long);
    # each run's pid goes to version_runs
    with open(os.path.join(D, "version_runs"), "a") as f:
        f.write("%d\n" % os.getpid())
    vc = json.loads(slurp("version_ctl", "{}"))
    while slurp("version_hold") and slurp("version_hold") in \
            os.path.realpath(sys.argv[0]):
        time.sleep(0.05)
    time.sleep(vc.get("sleep", 0))
    if vc.get("linger"):
        subprocess.Popen(["sleep", str(vc["linger"])])
    if vc.get("rc"):
        sys.exit(vc["rc"])
    print(VERSION + " (Claude Code)")
    sys.exit(0)

PID = os.getpid()
base = os.environ.get("CLAUDE_CONFIG_DIR") or os.path.join(
    os.environ["HOME"], ".claude")
SDIR = os.path.join(base, "sessions")
os.makedirs(SDIR, mode=0o700, exist_ok=True)
REC = os.path.join(SDIR, "%d.json" % PID)
LOG = os.path.join(D, SESS + ".log")
args = sys.argv[1:]
SID = str(uuid.uuid4())
if "--resume" in args:
    i = args.index("--resume")
    if i + 1 < len(args):
        SID = args[i + 1]
PROC_START = subprocess.run(
    ["/bin/ps", "-o", "lstart=", "-p", str(PID)], capture_output=True,
    text=True, env={"LC_ALL": "C", "TZ": "UTC"}).stdout.strip()


def log(**ev):
    ev["pid"], ev["t"] = PID, time.time()
    with open(LOG, "a") as f:
        f.write(json.dumps(ev) + "\n")


def ctl():
    try:
        return json.loads(slurp(SESS + ".ctl", "{}") or "{}")
    except ValueError:
        return {}


status, stamp = None, 0


def set_status(s):
    global status, stamp
    status, stamp = s, int(time.time() * 1000)
    rec = {"pid": PID, "sessionId": SID, "cwd": os.getcwd(),
           "startedAt": stamp, "procStart": PROC_START, "version": VERSION,
           "kind": "interactive", "entrypoint": "cli",
           # bgbusy: a background agent runs, so Claude Code's record says
           # busy while its own turn is idle (the screen shows no spinner)
           "status": "busy" if ctl().get("bgbusy") and
           s in ("idle", "shell") else s,
           "updatedAt": stamp, "statusUpdatedAt": stamp}
    rec.update(ctl().get("peer") or {})   # a native peer's record fields
    if ctl().get("norec"):
        try:
            os.unlink(REC)
        except OSError:
            pass
        return
    tmp = REC + ".tmp"
    fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    os.write(fd, json.dumps(rec).encode())
    os.close(fd)
    os.rename(tmp, REC)


def bye(code=0, *_):
    for p in SHELLS:
        p.kill()
    time.sleep(ctl().get("die_ms", 0) / 1000.0)    # lingers after the kill
    try:
        os.unlink(REC)
    except OSError:
        pass
    os._exit(code)


signal.signal(signal.SIGTERM, lambda *a: bye(0))
signal.signal(signal.SIGHUP, lambda *a: bye(0))

log(ev="start", argv=sys.argv[1:], cwd=os.getcwd(), sid=SID,
    procStart=PROC_START,
    env=sorted(k for k in os.environ
               if k.startswith(("CLAUDE", "DCH_REVIVE", "ANTHROPIC")) or k in (
                   "GIT_EDITOR", "AI_AGENT", "COREPACK_ENABLE_AUTO_PIN",
                   "NoDefaultCurrentDirectoryInExePath")),
    cfg=os.environ.get("CLAUDE_CONFIG_DIR"),
    nonblocking=os.environ.get("MCP_CONNECTION_NONBLOCKING"))
saved = termios.tcgetattr(0)
tty.setraw(0)
RAW = termios.tcgetattr(0)
out = sys.stdout.buffer
transcript, queue, draft = [], [], ""
collapsed, prompt_up, pstart, eaten = False, False, 0, 0
kill_dialog = False   # dialog_on_kill: a Ctrl-U raised a prompt
pkeys = 0             # dialog_after_keys: the panel keys read so far
in_paste = False
bash = False         # bash mode: a typed "!" on an empty composer
ctrl_d = 0.0         # the first Ctrl-D of an exit's two
turn_end = 0.0
SHELLS = []          # #889: the background shells an agent owns
dismissed = None     # the screen knob a digit answered
# #920: the "ask" knob draws Claude Code 2.1.355's folder-trust prompt
# ("folder", "repository") or its model switch on a resumed conversation
# ("switch"), row for row as captured from the real screens, in place of
# everything else; "ask_on": "resume" draws it only in a claude started with
# --resume. Every key read while it is up is logged as ask_key; on the
# trust prompt Enter (its default, "No, exit") and Esc exit, as Claude Code
# does; any other key answers it. #923: "home" is the trust prompt of a
# worktree, whose question is the longest, "resume" the menu on resuming a
# long conversation; both are built from 2.1.355's strings, their layout is
# the captured prompts'. Rows wider than the pane wrap at words, indented, as
# Claude Code wraps them.
def ask_trust(what, *path):
    return (["", "\u2500" * 78, " Trust this %s?" % what, "",
             " " + os.getcwd()] + list(path) +
            ["", " Files here can run code without asking. Learn more", "",
             " \u276f No, exit", "   Yes, I trust this " + what, "",
             " enter to confirm \u00b7 esc to cancel"])


ASK = {
    "folder": ask_trust("folder"),
    "repository": ask_trust("repository", " Opened from %s.wt" % os.getcwd()),
    "switch": ["\u2594" * 75, "  Switch model?", "",
               "  Your next response will be slower and use more tokens", "",
               "  This conversation is cached for the current model. "
               "Switching to Opus",
               "  5.6 means the full history gets re-read.", "",
               "  \u276f 1. Yes, switch to Opus 5.6", "    2. No, go back",
               "", "  enter to confirm \u00b7 esc to cancel"],
    "home": ask_trust("repository and your home folder"),
    "resume": ["\u2594" * 75, "  Resuming the full session uses a lot of your "
               "usage limits. Resuming from a summary uses less.", "",
               "  \u276f 1. Resume from summary (instant, recommended)",
               "    2. Resume full session as-is",
               "", "  enter to confirm \u00b7 esc to cancel"],
}
ask_done = False


def ask_rows(rows):
    w = os.get_terminal_size(0).columns - 1
    res = []
    for r in rows:
        ind = r[:len(r) - len(r.lstrip(" "))]
        if " " not in r.strip():
            res.append(r[:w])
            continue
        cur = ind + r.split()[0]
        for word in r.split()[1:]:
            if len(cur) + 1 + len(word) > w:
                res.append(cur)
                cur = ind + word
            else:
                cur += " " + word
        res.append(cur)
    return res


def ask_up(c):
    return (c.get("ask") in ASK and not ask_done and
            (c.get("ask_on") != "resume" or "--resume" in sys.argv))


exit_up = []         # /exit's "Background work is running" prompt, its work


# --- /tasks (#713) ---------------------------------------------------------
# The tasks knob: {"version": written into every transcript line (default
# the installed one), "agents": [{"id","type","desc","state":"running|done|
# failed","bg"}] written as <transcript>/subagents files and Agent calls in
# its transcript ($CONFIG/projects/-fake/<sid>.jsonl), "rows": [{"label",
# "kind":"shell|agent|completed|history","id","state","meta"}] the dialog's rows
# below the "main" leader row, which shows while viewing an agent or, with
# "main_after_ms", that long after the dialog opened (agent rows painted as
# row_cells: icon, name, facts; "meta" [] leaves the facts column out, so
# the label shows whole), "view": the agent viewed at start, "shut": /tasks
# opens nothing (a busy turn queues it), "hints": false leaves the list's
# "Esc to close" hints row out, "stuck": true ignores Up and Down, "below":
# rows painted under the dialog only while it is open}.
# XI112: "idle_after": [event, ms] ends a busy turn (as "busy": false would)
# ms after the first such event of a drive: "key" (any byte read), "tasks"
# (the dialog opened) or "down" (a Down in the list).
# XI113: "nospace": true, a detail pane ignores Space and Enter.
# XI117/XI119 (QA 1.277): top-level "above_open": rows painted above the dialog
# while it is open (output streamed during a busy turn), "pre_mode": status
# lines between the dialog and the mode row, "mode_row": another mode row's
# text ("" none).
# 2.1.332's list: sections apart by a blank line, bare headings ("Shells" only
# beside other kinds, "Background agents", "Completed"; none for main and for
# a "history" row, "Earlier in this session (N)").
# /tasks (immediate: busy too; busy, the dialog is the screen's bottom block,
# no mode row under it, the spinner and output above, #831) opens the list, focus on row 0, or with one row while on main that row's detail
# pane (the frame titled with the label). List: Up/Down move, f takes main or an agent
# (the view switches) and closes, Enter opens a detail pane, Esc closes, x
# logs stop. Detail: f takes the agent, Space or Enter close, Left goes
# back, Esc closes. Outside the dialog Esc or Ctrl-C while viewing an agent
# logs kill (it would stop the agent) and goes back to main. While viewing an
# agent its description labels the composer's top rule (#796). Every byte read
# is logged as byte (hex) with the view and dialog; also tasks_open, view,
# esc, kill, stop.
# #871: "panel": true is 2.1.332 as captured: /tasks lists no main row, and
# while subagents run an agents panel sits under the composer (busy too):
# the mode row ends "↓ to manage", then a blank and "main" plus a row per
# agent showing its activity, the viewed row's glyph "⏺", the others "◯";
# an agent's view has the "Message @general-purpose…" placeholder. Down
# focuses the rows, the cursor ("❯") on the viewed row (captured with no
# shells), or with "panel_footer": true (captured with shells) the footer
# first ("enter to view tasks"), Down again the rows, the cursor on main.
# The hints row then varies with the cursor (captured): on the viewed row
# "↑/↓ to select", on main not viewed "↑/↓ to select · enter to view", on
# an agent not viewed "enter to view · x to stop". Up/Down move, Enter views
# the row and the focus stays on the rows, x logs stop, Up from the first
# row goes to the footer (panel_footer) or the composer, Up on the footer
# to the composer (Up there logs history).
# "panel_bad": "rows" ignores the Down that would focus the rows.
# #889: an agent's "shells": N (its turn ended: "state": "done") starts one
# real background shell (sleep, fd 1 on <sid>/tasks/<id>.output, its Bash
# call and result in the agent's file) so dch reads it as the shell's owner,
# and its panel row reads as captured on 2.1.332, "<type>  waiting on N
# shell(s) · <desc> · since 1:08 PM", cut with "…" at the pane's width.
# "panel_gone": true (captured, idle): on main with every agent done there is
# no panel, the focus is on the composer and the mode row ends "/tasks to see
# subagents".
# Narrow panes (#831, captured at 80 columns): the list's and the detail
# pane's hints rows word-wrap at the pane's width less 4.
vagent = None        # the agent id the main view shows, None main
dlg = None           # None, "list" or "detail"
dfocus, ddet, dopen = 0, None, 0.0
pfoc, pcur = 0, 0    # #871: 0 composer, 1 footer, 2 rows; the focused row
idle_at = None       # XI112: when "idle_after" ends the busy turn


def idle_arm(ev):
    """XI112: start the "idle_after" clock on its event, once, while busy."""
    global idle_at
    k = ctl().get("idle_after")
    if idle_at is None and k and k[0] == ev and status == "busy":
        idle_at = time.time() + k[1] / 1000.0
        log(ev="idle_arm", text=ev)


def pane_cols():
    try:
        return os.get_terminal_size(0).columns
    except OSError:
        return 80


def label_rule(lab):
    """2.1.332's titled rule, "──── <label> ─", the pane's width (XI114)."""
    return "\u2500" * max(pane_cols() - len(lab) - 3, 4) + " %s \u2500" % lab


def tasks():
    return ctl().get("tasks")


def drows():
    t = tasks() or {}
    rows = list(t.get("rows", []))
    ma = t.get("main_after_ms")
    if t.get("panel"):
        return rows     # 2.1.332: Shells, Background agents, Completed
    if vagent is not None or (ma is not None and dlg and
                            time.time() - dopen >= ma / 1000.0):
        rows.insert(0, {"label": "main", "kind": "main"})
    return rows


def tasks_files():
    """The transcript, its lines stamped with the version, and the
    subagents' files (sub_collect reads them)."""
    t = tasks()
    if not t:
        return
    ver = t.get("version", VERSION)
    d = os.path.join(base, "projects", "-fake")
    os.makedirs(os.path.join(d, SID, "subagents"), exist_ok=True)
    now = time.time()
    for a in t.get("agents", []):
        if a.get("shells"):     # #889: a shell the agent owns, started first
            o = os.path.join(base, "tmp", SID, "tasks")
            os.makedirs(o, exist_ok=True)
            with open(os.path.join(o, "bsh%s.output" % a["id"]), "ab") as f:
                SHELLS.append(subprocess.Popen(
                    ["sleep", "120"], stdout=f, stdin=subprocess.DEVNULL,
                    stderr=subprocess.DEVNULL))
            now = time.time() + 1   # the agent's lines after its start

    def iso(x):
        return time.strftime("%Y-%m-%dT%H:%M:%S.000Z", time.gmtime(x))

    def jl(o):
        o.update(version=ver, sessionId=SID, timestamp=iso(now))
        return json.dumps(o, separators=(",", ":")) + "\n"
    lines = [jl({"type": "user", "message": {"role": "user",
                                             "content": "hi"}})]
    for a in t.get("agents", []):
        tu = "toolu_" + a["id"]
        sd = os.path.join(d, SID, "subagents")
        with open(os.path.join(sd, "agent-%s.meta.json" % a["id"]), "w") as f:
            json.dump({"agentType": a.get("type", "general-purpose"),
                       "description": a["desc"], "toolUseId": tu}, f)
        with open(os.path.join(sd, "agent-%s.jsonl" % a["id"]), "w") as f:
            f.write(json.dumps({"type": "user", "isSidechain": True,
                                "agentId": a["id"],
                                "timestamp": iso(now)}) + "\n")
            if a.get("shells"):
                side = {"agentId": a["id"], "isSidechain": True}
                f.write(jl(dict(side, type="assistant", message={"content": [
                    {"type": "tool_use", "id": "toolu_s" + a["id"],
                     "name": "Bash", "input": {"command": "sleep 120",
                                               "run_in_background": True}}
                ]})))
                f.write(jl(dict(side, type="user", message={"content": [
                    {"type": "tool_result", "tool_use_id": "toolu_s" +
                     a["id"], "content": "running"}]},
                    toolUseResult={"backgroundTaskId": "bsh" + a["id"]})))
        inp = {"description": a["desc"], "prompt": "p"}
        if a.get("bg"):
            inp["run_in_background"] = True
        lines.append(jl({"type": "assistant", "message": {"content": [
            {"type": "tool_use", "id": tu, "name": "Agent", "input": inp}]}}))
        if a.get("bg"):
            lines.append(jl({"type": "user", "message": {"content": [
                {"tool_use_id": tu, "type": "tool_result", "content": "ok"}]},
                "toolUseResult": {"status": "async_launched"}}))
        if a.get("state") in ("done", "failed"):
            blk = {"tool_use_id": tu, "type": "tool_result", "content": "ok"}
            if a["state"] == "failed":
                blk["is_error"] = True
            lines.append(jl({"type": "user", "message": {"content": [blk]},
                             "toolUseResult": {"status": "completed"}}))
    with open(os.path.join(d, SID + ".jsonl"), "w") as f:
        f.writelines(lines)


ICONS = {"running": "\u25cf", "done": "\u2714", "failed": "\u2718"}


def cw(t):
    """Columns text t takes (CJK and fullwidth 2)."""
    return sum(2 if unicodedata.east_asian_width(c) in "WF" else 1 for c in t)


def cut_end(t, w):
    """Ink's wrap truncate-end: t in w columns, cut with "…"."""
    if cw(t) <= w:
        return t
    o = ""
    for c in t:
        if cw(o + c) > w - 1:
            break
        o += c
    return o + "\u2026"


def facts(meta, w):
    """so(): the longest " · " join of meta's leading items within w."""
    j = [" \u00b7 ".join(meta[:i + 1]) for i in range(len(meta))]
    return ([x for i, x in enumerate(j) if i == 0 or cw(x) <= w] or [""])[-1]


def row_cells(rows, width):
    """2.1.332's yn rows (Wt's widths, as 2.1.322's _o): an icon box iconWidth wide and a
    blank, the label in a name column nameWidth wide (truncate-end) and 3
    blanks, then the meta joined " · " in a facts column. A Background agents row
    is {label: description, icon: rk(status), meta: [status, model/effort]}.
    A label that already starts with an icon is painted as given (QA probes
    lay rows out themselves)."""
    def meta(r):
        if r.get("kind", "agent") not in ("agent", "completed"):
            return []
        st = r.get("state", "running" if r.get("kind", "agent") == "agent"
                   else "done")
        return [x for x in r.get("meta", [st, "opus/medium"]) if x]

    def icon(r):
        if r.get("kind", "agent") not in ("agent", "completed"):
            return ""
        return ICONS.get(r.get("state", "running"), ICONS["running"])
    items = [r for r in rows if r.get("kind") != "main"]
    W = max([cw(icon(r)) for r in items] + [0])
    B = [r for r in items if meta(r)]
    H = min(50, max([cw(r["label"]) for r in B] + [0]))
    G = max([cw(" \u00b7 ".join(meta(r))) for r in B] + [0])
    x = width - (W + 1 if W > 0 else 0) - 3
    S = x - min(H, max(-(-x // 2), x - G))
    V = 0 if H + G > x and x < 12 else \
        min(S, max([cw(facts(meta(r), S)) for r in B] + [0]))
    h = min(H, x - V)
    out = []
    for r in rows:
        lab = r["label"]
        if r.get("kind") == "main" or lab[:1] in ICONS.values():
            out.append(lab)
            continue
        box = (icon(r) + " " * W)[:W] + " " if W > 0 else ""
        f = facts(meta(r), V) if V > 0 and meta(r) else None
        if f is None:
            out.append(box + cut_end(lab, max(x + 3, 1)))
            continue
        name = cut_end(lab, h)
        # Ink moves over blank cells with CSI C instead of writing spaces
        pad = "\033[C" * (h - cw(name) + 3)
        out.append(box + name + pad + cut_end(f, V))
    return out


def tasks_paint():
    """The dialog in place of the composer: 2.1.332's overlay pane (its "▔"
    rule) holding the Ye frame, which draws no rule of its own there (the
    title, its subtitle, a blank), a two-column glyph (the focused row's
    "❯", else blank) and a gap, then the row (row_cells); sections apart by
    a blank line, their bare headings in the same column. A detail pane is
    the same frame titled with the task's label."""
    rows = drows()
    hints = (tasks() or {}).get("hints", True)
    cols = pane_cols()

    def wrap(h):
        """#831: a hints row word-wrapped at the pane's width less 4."""
        return [" " + x for x in textwrap.wrap(h, cols - 4,
                                               break_long_words=False,
                                               break_on_hyphens=False)]
    if dlg == "detail":
        r = rows[ddet] if ddet is not None and ddet < len(rows) else {}
        ag = r.get("kind", "agent") == "agent"
        return ["\u2594" * cols, " " + r.get("label", "?"),
                " general-purpose \u00b7 3s" if ag else " running", "",
                " Prompt", "  p", ""] + (wrap(
                "\u2190 to go back \u00b7 x to stop \u00b7 " +
                ("f to foreground \u00b7 " if ag else "") +
                "Enter/Space to close \u00b7 Esc to close") if hints else [])
    width = cols - 2 - 3
    cells = row_cells(rows, width)
    out = ["\u2594" * cols, " Background", " %d active" % len(rows), ""]
    kinds = set(r.get("kind", "agent") for r in rows) - {"main", "history"}
    heads = {"shell": "Shells" if len(kinds) > 1 else None,
             "agent": "Background agents", "completed": "Completed"}
    last = None
    for i, r in enumerate(rows):
        k = r.get("kind", "agent")
        if k != last:
            if last is not None:
                out.append("")
            if heads.get(k):
                out.append("   %s" % heads[k])
        last = k
        out.append(" %s %s" % ("\u276f" if i == dfocus else " ", cells[i]))
    if hints:
        f = rows[dfocus].get("kind", "agent") == "agent" if rows else False
        out += [""] + wrap("\u2191/\u2193 to navigate \u00b7 x to stop "
                           "\u00b7 " + ("f to foreground \u00b7 " if f
                                        else "") +
                           "Enter to view \u00b7 Esc to close")
    return out


def tasks_open():
    global dlg, dfocus, ddet, dopen
    dopen, dfocus = time.time(), 0
    rows = drows()
    dlg = "list"
    if vagent is None and len(rows) == 1 and rows[0].get("kind") != "main":
        dlg, ddet = "detail", 0
    log(ev="tasks_open", text=dlg)
    idle_arm("tasks")


def tasks_close(why):
    global dlg
    dlg = None
    log(ev="tasks_close", text=why)


def set_view(v):
    global vagent
    vagent = v
    log(ev="view", text=v or "main")


def tasks_take(r):
    """f or Enter that takes a row's vagent: main or an agent."""
    if r.get("kind") == "main":
        set_view(None)
    elif r.get("kind") in ("agent", "completed"):
        set_view(r.get("id"))
    else:
        return False
    tasks_close("vagent")
    return True


def tasks_key(k):
    """A key while the dialog is up ("up", "down", or the byte)."""
    global dfocus, dlg, ddet
    rows = drows()
    if dlg == "detail":
        r = rows[ddet] if ddet is not None and ddet < len(rows) else {}
        if k == b"f":
            tasks_take(r)
        elif k in (b" ", b"\r") and not (tasks() or {}).get("nospace"):
            tasks_close("space")
        elif k == b"\x1b":
            log(ev="esc", text="detail", vagent=vagent)
            tasks_close("esc")
        elif k == "left":
            dlg = "list"
        elif k == b"x":
            log(ev="stop", text=r.get("label"))
        return
    if k in ("up", "down") and (tasks() or {}).get("stuck"):
        return      # #793: the focus never moves
    if k == "up":
        dfocus = max(dfocus - 1, 0)
    elif k == "down":
        dfocus = min(dfocus + 1, len(rows) - 1)
        idle_arm("down")
    elif k == b"\x1b":
        log(ev="esc", text="list", vagent=vagent)
        tasks_close("esc")
    elif k == b"x":
        log(ev="stop", text=rows[dfocus]["label"])
    elif k == b"f" and dfocus < len(rows):
        tasks_take(rows[dfocus])
    elif k == b"\r" and dfocus < len(rows):
        r = rows[dfocus]
        if r.get("kind") == "history":
            log(ev="history", text=r["label"])     # it would expand
        elif r.get("kind") in ("main", "completed"):
            tasks_take(r)
        else:
            dlg, ddet = "detail", dfocus


def panel():
    """#871: the agents panel's rows: main, then each agent."""
    t = tasks() or {}
    if not t.get("panel") or (t.get("panel_gone") and vagent is None and all(
            a.get("state") == "done" for a in t.get("agents", []))):
        return []
    def lab(a):
        ty, n = a.get("type", "general-purpose"), a.get("shells")
        if not n:
            return "%s  Running a tool… 1m 2s · ↓ 1.2k tokens" % ty
        return cut_end("%s  waiting on %d shell%s · %s · since 1:08 PM" % (
            ty, n, "s" if n > 1 else "", a["desc"]), pane_cols() - 4)
    return [{"id": None, "label": "main"}] + [
        {"id": a["id"], "label": lab(a)} for a in t.get("agents", [])]


def panel_key(k):
    global pfoc, pcur
    rows = panel()
    t = tasks() or {}
    foot = t.get("panel_footer")
    if k == "down" and pfoc == 0 and foot:
        pfoc = 1
    elif k == "down" and pfoc < 2:
        if t.get("panel_bad") != "rows":
            pfoc = 2
            pcur = 0 if foot else [r["id"] for r in rows].index(vagent)
    elif k == "down":
        pcur = min(pcur + 1, len(rows) - 1)
    elif k == "up" and pfoc == 2 and pcur > 0:
        pcur -= 1
    elif k == "up" and pfoc == 2:
        pfoc = 1 if foot else 0
    elif k == "up" and pfoc > 0:
        pfoc = 0
    elif k == "up":
        log(ev="history")   # Up in the composer recalls history
    elif k == "enter" and pfoc == 2:
        set_view(rows[pcur]["id"])
        if not panel():
            pfoc, pcur = 0, 0   # panel_gone: the focus back on the composer
    elif k == "x" and pfoc == 2:
        log(ev="stop", text=rows[pcur]["label"])
    elif k == "enter" and pfoc == 1:
        tasks_open()
    log(ev="panel", text="%d %d" % (pfoc, pcur))


def screen_up(c):
    return c.get("screen") and json.dumps(c) != dismissed
idle_gap = 0.0       # a turn ended with a message queued: idle this long


def row_starts(d):
    """Where each visual row of draft d starts: d's lines, each word-wrapped
    at the composer's width (the pane's, less the 2-column glyph)."""
    try:
        w = max(os.get_terminal_size(0).columns - 2, 10)
    except OSError:
        w = 70
    starts, i = [], 0
    for line in d.split("\n"):
        starts.append(i)
        off, rest = i, line
        while len(rest) > w:
            cut = rest.rfind(" ", 0, w + 1)
            cut = cut + 1 if cut > 0 else w
            off, rest = off + cut, rest[cut:]
            starts.append(off)
        i += len(line) + 1
    return starts


def kill_row(d):
    """Ctrl-U, as Claude Code 2.1.318's deleteToLineStart: right after a
    newline it deletes that newline, else it kills back to the start of the
    cursor's visual row (the cursor is at the end of the draft); at that
    row's column 0, the row before it."""
    if d.endswith("\n"):
        return d[:-1]
    st = row_starts(d)
    return d[:st[-1] if st[-1] < len(d) or len(st) < 2 else st[-2]]


def torn(c):
    t = c.get("tear")
    return bool(t and (draft or c.get("draft")) and
                time.time() * 1000 % (t[0] + t[1]) < t[0])


def paint(c):
    rows = ["  Claude Code v%s (fake)" % VERSION, ""] + transcript[-8:]
    if ask_up(c):
        n = out.write(("\033[H\033[2J" +
                       "\r\n".join(ask_rows(ASK[c["ask"]])) +
                       "\033[?25l").encode())
        out.flush()
        return n
    if screen_up(c):
        n = out.write(("\033[H\033[2J" + "\r\n".join(rows + c["screen"]))
                      .encode())
        out.flush()
        return n
    rows += c.get("above", [])
    if c.get("quote"):
        # a reply quoting a prompt above the composer (Prosper #757)
        rows.append("⏺ The prompt reads \u201cDo you want to proceed?\u201d")
    if c.get("pasted_decoy"):
        rows.append("❯ [Pasted text #1 +3 lines]")
    if status == "busy":
        rows.append(c.get("spin", "✻ Working… (3s · esc to interrupt)"))
    for q in queue:
        rows += ["❯ " + q, "  ctrl+enter to send now"]
    rule = "─" * 60
    if dlg:
        rows += (c.get("above_open", []) + tasks_paint() +
                 (tasks() or {}).get("below", []))
    elif exit_up:
        # Claude Code 2.1.322's, under a ▔ rule (dch reads it as a prompt)
        rows += ["▔" * 60, "   Background work is running",
                 "   The following will stop when you exit:"]
        rows += ["   " + w for w in exit_up]
        rows += ["   ❯ 1. Exit and stop tasks",
                 "     2. Move to background and exit", "     3. Stay",
                 "   Enter to confirm · Esc to cancel"]
    elif prompt_up and c.get("dialog_on_paste") == "known":
        # a permission prompt dch knows (screen_modal: CG_DIALOG)
        rows += [rule, " Bash command", "", " Do you want to proceed?",
                 " ❯ 1. Yes", "   2. No", "", " Esc to cancel"]
    elif prompt_up:
        # a prompt dch's detection does not know (like the trust dialog):
        # only the composer check stands between it and our Enter
        rows += [rule, " A new kind of prompt", "", " \u276f 1. Yes",
                 "   2. No", "", " Enter to confirm \u00b7 Esc to cancel"]
    elif c.get("dialog") or kill_dialog:
        rows += [rule, " Bash command", "", " Do you want to proceed?",
                 " ❯ 1. Yes", "   2. No", "", " Esc to cancel"]
    else:
        # the typed bytes, one a character (latin-1), shown as the text
        d = draft.encode("latin-1", "replace").decode("utf-8", "replace") \
            or c.get("draft", "")
        if draft and c.get("shows"):
            d = c["shows"] if c["shows"] != "composed" else \
                unicodedata.normalize("NFC", d)
        g = "!" if bash or c.get("bash") else "❯"
        if g == "!" and not d:
            comp = "!\u00a0"     # Claude Code shows no placeholder there
        elif d:
            # like Ink: a long paste collapses, a long draft word-wraps
            # at the pane's width under a two-space indent, newlines kept
            if collapsed:
                d = "[Pasted text #1]"
            st = row_starts(d) + [len(d) + 1]
            w = [d[a:b].rstrip("\n ") for a, b in zip(st, st[1:])]
            comp = "\r\n".join([g + "\u00a0" + w[0]] +
                                 ["  " + l for l in w[1:]])
            # Ink moves the cursor over blanks instead of writing spaces,
            # so ghostty 1.4's dump has CSI C where the spaces were
            comp = comp.replace(" ", "\033[C")
        elif queue:
            comp = "❯ \033[2mPress up to edit queued messages\033[0m"
        elif vagent is not None and panel():
            comp = "❯ \033[0m\033[2mMessage @general-purpose\u2026\033[0m"
        else:
            comp = "❯ \033[0m\033[2mTry \"fix the tests\"\033[0m"
        top = rule
        if c.get("name"):
            top = label_rule(c["name"])
        if vagent is not None:
            # 2.1.332 (#796): the viewed subagent's description takes the
            # rule's label (the session title's place), "──── <desc> ─"
            d = [a.get("desc") for a in (tasks() or {}).get("agents", [])
                 if a.get("id") == vagent]
            lab = d[0] if d else vagent
            vc = (tasks() or {}).get("vcut")
            if vc and len(lab) > vc:
                lab = lab[:vc] + "\u2026"
            top = label_rule(lab)
        if torn(c):
            n = out.write(("\033[H\033[2J" + "\r\n".join(rows)).encode())
            out.flush()
            return n
        rows += [top, comp, rule]
    # 2.1.332 on a busy turn (#831, captured): the dialog replaces the
    # composer and the mode row, its hints row the screen's last text
    pr = panel() if not dlg else []
    if pr and pfoc == 2:
        rows.append("  ↑/↓ to select" if pr[pcur]["id"] == vagent else
                    "  ↑/↓ to select · enter to view" if pcur == 0 else
                    "  enter to view · x to stop")
    elif not (dlg and status == "busy") and c.get("mode_row") is not None:
        rows += c.get("pre_mode", [])
        if c["mode_row"]:
            rows.append("  " + c["mode_row"])
        rows += c.get("footer", [])
    elif not (dlg and status == "busy"):
        rows += c.get("pre_mode", [])
        rows.append("  ⏵⏵ auto mode on" +
                    (" · 1 shell" if status == "shell" else "") +
                    # 2.1.332: the mode row offers esc while a turn runs
                    # #890: not while the footer pill is focused
                    (" · esc to interrupt" if ((status == "busy" and
                     not c.get("no_mode_esc")) or c.get("mode_esc")) and
                     not (pr and pfoc == 1) else "") + ("" if not pr else " · enter to view tasks"
                                 if pfoc == 1 else " · ↓ to manage") +
                    (" · /tasks to see subagents" if not pr and
                     (tasks() or {}).get("panel_gone") else ""))
        if c.get("subagents"):
            rows.append("⏺ main")
            rows += ["◯ general-purpose  digging"] * int(c["subagents"])
        rows += c.get("footer", [])
    if pr:
        rows.append("")
        rows += [("❯ " if pfoc == 2 and i == pcur else "  ") +
                 ("⏺ " if r["id"] == vagent else "◯ ") + r["label"]
                 for i, r in enumerate(pr)]
    n = out.write(("\033[H\033[2J" + "\r\n".join(rows) +
                   c.get("emit", "")).encode("utf-8", "surrogateescape"))
    out.flush()
    for part in c.get("emit_split", []):    # #808: one write each, apart
        time.sleep(0.3)
        n += out.write(part.encode("utf-8", "surrogateescape"))
        out.flush()
    return n


def take(text):
    """Start a turn on `text`."""
    global turn_end
    log(ev="turn", text=text, mcp=time.time() >= MCP_AT)
    transcript.append("❯ " + text[:50])
    if ctl().get("decoy"):
        transcript.append("  (see: claude --resume %s)" % DECOY)
    set_status("busy")
    turn_end = time.time() + ctl().get("turn_ms", 500) / 1000.0


def run_cmd(cmd):
    """A "run <cmd>" line (pasted "!run", or bash mode's "run"): run it"""
    env = dict(os.environ)
    env.pop("DCH_SESSION", None)   # leave only ancestry to find us
    with open(os.path.join(D, SESS + ".run.out"), "w") as f:
        subprocess.Popen(cmd, shell=True, stdout=f, stderr=f, env=env)


def submit(text, c, confirmed=False):
    global exit_up
    log(ev="line", text=text)
    if text.strip() == "/exit":
        if c.get("noexit"):
            return
        work = (["shell · sleep 300"] if status == "shell" else []) + \
            c.get("bgwork", [])
        if work and not confirmed:
            exit_up = work
            log(ev="exit_prompt", text="; ".join(work))
            set_status("waiting")
            return
        time.sleep(c.get("exit_ms", 0) / 1000.0)
        termios.tcsetattr(0, termios.TCSADRAIN, saved)
        if c.get("crash"):
            out.write(b"\033[2J\033[HError: fake claude crashed\r\n"
                      b"  at teardown (fake.js:42)\r\n\r\n")
            out.flush()
            bye(3)
        line = "claude --resume " + SID
        if c.get("mangle"):
            # Ink styles the id apart, and a narrow pane hard-wraps it
            line = ("claude --resume \033[1m" + SID[:10] + "\033[22m" +
                    SID[10:20] + "\r\n" + SID[20:])
        # exit_keep (#919): the frame, its typed /exit too, stays on screen
        # and the resume line goes below it
        wipe = "\r\n" * 5 if c.get("exit_keep") else "\033[2J\033[H"
        out.write((wipe + "\033[2mResume this session with:\033[22m\r\n"
                   "\033[2m" + line + "\033[22m\r\n").encode())
        out.flush()
        log(ev="exit")
        bye(0)
    if text.startswith("!run "):
        run_cmd(text[5:])
        return
    if text.strip() == "/tasks" and tasks() is not None and \
            not tasks().get("shut"):
        tasks_open()      # immediate: a busy turn does not queue it
        return
    if status == "busy":
        queue.append(text)
    else:
        take(text)


tasks_files()
vagent = (tasks() or {}).get("view")     # already viewing that agent
# its MCP servers connect in the background, after the idle record (#364)
MCP_AT = time.time() + ctl().get("mcp_ms", 0) / 1000.0
# start busy if asked, so a status read before the first tick never sees idle
if ctl().get("busy"):
    set_status("busy")
    turn_end = float("inf")
    queue += ctl().get("queued", [])    # #890: messages queued at start
else:
    # MCP_CONNECTION_NONBLOCKING=0: Claude waits for its servers before it
    # is usable, so the idle record comes only after they connected
    if os.environ.get("MCP_CONNECTION_NONBLOCKING") == "0":
        time.sleep(max(0, MCP_AT - time.time()))
    set_status("idle")
# nodraw (#919): the first N --resume launches hang before drawing, after
# hiding the cursor (a relaunched Claude that never painted its first frame,
# fleet restart cases 2/2b); 99 never draws, 1 draws only after the retry.
# The count lives in <session>.nodrawn. SIGTERM still ends it (bye).
if "--resume" in args and ctl().get("nodraw"):
    hung = int(slurp(SESS + ".nodrawn", "0") or "0")
    if hung < int(ctl()["nodraw"]):
        with open(os.path.join(D, SESS + ".nodrawn"), "w") as f:
            f.write(str(hung + 1))
        log(ev="nodraw")
        out.write(b"\033[?25l")
        out.flush()
        while not ctl().get("trust_raw"):    # set later: draws it then
            time.sleep(1)
# trust_raw (#919): a --resume launch draws Claude Code 2.1.355's folder-trust
# prompt as captured: from the top left, each row erased to its end, nothing
# below it erased, so a frame the terminal still held stays under it. Every
# byte read while it is up is logged (trust_key); it never goes away.
if "--resume" in args and ctl().get("trust_raw"):
    w = os.get_terminal_size(0).columns
    out.write(("\033[?25l\033[H" + "\r\n".join(r + "\033[K" for r in [
        "\u2500" * w, " Trust this folder?", "", " " + os.getcwd(), "",
        " Files here can run code without asking. Learn more", "",
        " \u276f No, exit", "   Yes, I trust this folder", "",
        " enter to confirm \u00b7 esc to cancel"])).encode())
    out.flush()
    log(ev="trust")
    while True:
        k = os.read(0, 4096)
        if not k:
            bye(0)
        log(ev="trust_key", text=k.decode("utf-8", "replace"))
# draw_ms (#919): a --resume launch that is slow, not hung: it draws that late
if "--resume" in args and ctl().get("draw_ms"):
    out.write(b"\033[?25l")
    out.flush()
    time.sleep(ctl()["draw_ms"] / 1000.0)
# first (#932), [[ms, rows], ...]: a --resume launch draws only these rows, the
# end of the old conversation, each for ms, then the rest of its screen. Keys
# typed meanwhile are read, and logged, once that is up.
for ms, rows in ctl().get("first", []) if "--resume" in args else []:
    out.write(("\033[?25l\033[H\033[2J" +
               "\r\n".join(rows)).encode())
    out.flush()
    log(ev="first")
    time.sleep(ms / 1000.0)
last = None
peer_last = json.dumps(ctl().get("peer"))
buf = b""
conted = False      # SIGCONT came: raw mode back and a repaint, in the loop
cont_paints = 0     # paints after a SIGCONT still to log (#330)


def stopped(*_):
    """Ctrl-Z (SIGTSTP): log it, then stop as the default action would."""
    log(ev="stop")
    signal.signal(signal.SIGTSTP, signal.SIG_DFL)
    os.kill(PID, signal.SIGTSTP)
    signal.signal(signal.SIGTSTP, stopped)


def resumed(*_):
    """fg after Ctrl-Z: raw mode back and a repaint, as Claude Code's Ink
    does on SIGCONT (the shell restored its own tty modes meanwhile). The
    handler only flags it: the loop sets raw with TCSANOW, never setraw's
    TCSAFLUSH, which waits for output to drain (#330)."""
    global conted
    log(ev="cont")
    conted = True


signal.signal(signal.SIGTSTP, stopped)
signal.signal(signal.SIGCONT, resumed)
while True:
    if conted:
        conted = False
        try:
            termios.tcsetattr(0, termios.TCSANOW, RAW)
            log(ev="raw")
        except termios.error as e:
            log(ev="raw", text="error: %s" % e)
        last, cont_paints = None, 3
    c = ctl()
    r, _, _ = select.select([0], [], [], 0.02 if c.get("tear") else 0.1)
    if r:
        try:
            chunk = os.read(0, 4096)
        except OSError:
            bye(0)
        if not chunk:
            bye(0)
        buf += chunk
        burst = len(chunk) > 1
        if tasks() is not None:
            for bt in chunk:
                log(ev="byte", text="%02x" % bt, view=vagent, dlg=dlg)
        idle_arm("key")
        while buf:
            if buf.startswith(b"\033["):          # paste marker / key
                end = 2
                while end < len(buf) and not 0x40 <= buf[end] <= 0x7e:
                    end += 1
                if end >= len(buf):
                    break
                seq, buf = buf[:end + 1], buf[end + 1:]
                if seq == b"\033[200~":
                    in_paste = True
                    pstart = len(draft)
                    log(ev="paste")    # before the lag: it has the paste
                    # busy right after --resume: a paste shows this late
                    time.sleep(c.get("lag_ms", 0) / 1000.0)
                elif dlg and seq in (b"\033[A", b"\033[B", b"\033[D"):
                    tasks_key({b"A": "up", b"B": "down",
                               b"D": "left"}[seq[2:]])
                elif panel() and seq in (b"\033[A", b"\033[B"):
                    panel_key({b"A": "up", b"B": "down"}[seq[2:]])
                    pkeys += 1
                    if pkeys == c.get("dialog_after_keys"):
                        kill_dialog = True      # #905: the prompt comes up
                elif seq == b"\033[201~":
                    in_paste = False
                    collapsed = len(draft) - pstart > 800
                    prompt_up = bool(c.get("dialog_on_paste"))
                continue
            ch, buf = buf[:1], buf[1:]
            if in_paste and ch in (b"\r", b"\n"):
                draft += "\n"      # a paste keeps its line breaks
            elif dlg:
                tasks_key(ch)
            elif pfoc and ch in (b"\r", b"x") and panel():
                panel_key("enter" if ch == b"\r" else "x")
            elif ch in (b"\x1b", b"\x03") and vagent is not None and \
                    tasks() is not None:
                log(ev="kill", text=vagent)   # Claude Code stops the agent
                set_view(None)
            elif exit_up and ch in (b"1", b"\r"):
                log(ev="exit_answer", text=ch.decode())
                exit_up = []
                submit("/exit", c, True)
            elif exit_up and ch in (b"3", b"\x1b"):
                log(ev="exit_answer", text=ch.decode())
                exit_up = []
                transcript.append("❯ /exit")
                set_status("shell" if c.get("shell") else "idle")
            elif exit_up:
                pass               # the prompt takes no other key
            elif ask_up(c):
                log(ev="ask_key", text=ch.decode("latin-1"))
                if c["ask"] != "switch" and ch in (b"\r", b"\x1b"):
                    bye(0)         # "No, exit" (the default) or Esc
                ask_done = True
            elif screen_up(c):
                log(ev="key", text=ch.decode("latin-1"))
                if ch.isdigit() and not c.get("sticky"):
                    dismissed = json.dumps(c)
            elif ch == b"\r" and (prompt_up or c.get("dialog") or kill_dialog):
                log(ev="enter_dialog", text=draft)
            elif ch == b"\r" and burst and c.get("fold"):
                log(ev="enter_folded", text=draft)
            elif ch == b"\r" and draft == "/exit" and c.get("exit_eaten"):
                log(ev="enter_eaten", text=draft)
            elif ch == b"\r" and draft and eaten < c.get("eat_enters", 0):
                eaten += 1
                log(ev="enter_eaten", text=draft)
            elif ch == b"\r" and bash:
                log(ev="bash", text=draft)      # runs only a "run <cmd>"
                if draft.startswith("run "):
                    run_cmd(draft[4:])
                draft, bash = "", False
            elif ch == b"\r":
                collapsed = False
                # the draft is bytes as latin-1: submit what was typed, UTF-8
                text, draft = draft, ""
                submit(text.encode("latin-1").decode("utf-8", "replace"), c)
            elif ch == b"\x04" and not draft:
                if time.time() - ctrl_d < 2:
                    submit("/exit", c)
                ctrl_d = time.time()
            elif ch == b"\x7f" and bash and not draft:
                bash = False
            elif ch == b"\x7f":
                draft = draft[:-1]
            elif ch == b"\x15" and (kill_dialog or c.get("dialog_on_kill")):
                kill_dialog = True     # the key went to the prompt
                log(ev="key", text="\x15")
            elif ch == b"\x15" and collapsed:
                draft, collapsed = "", False    # one row: the placeholder
            elif ch == b"\x15":
                draft = kill_row(draft) + c.get("type_on_kill", "")
            elif ch == b"!" and not draft and not bash and not in_paste:
                bash = True
            elif ch >= b" " and len(draft) >= c.get("key_cap", 1 << 30):
                pass               # lost: the text never lands whole
            elif ch >= b" ":
                draft += ch.decode("latin-1")
    now = time.time()
    if idle_at is not None and now >= idle_at:
        c["busy"] = False       # XI112: the turn ended mid-drive
    if c.get("busy") and status != "busy":
        set_status("busy")
        turn_end = float("inf")
    elif status == "busy" and not c.get("busy") and (
            now >= turn_end or turn_end == float("inf")):
        transcript.append("⏺ ok")
        if queue:
            set_status("idle")
            idle_gap = now + 1.0
        else:
            set_status("shell" if c.get("shell") else "idle")
    elif status in ("idle", "shell") and queue and now >= idle_gap:
        take(queue.pop(0))
    elif status in ("idle", "shell") and not queue and not exit_up:
        want = "shell" if c.get("shell") else "idle"
        if want != status:
            set_status(want)
    if json.dumps(c.get("peer")) != peer_last:
        peer_last = json.dumps(c.get("peer"))
        set_status(status)
    view = (status, len(transcript), len(queue), draft, json.dumps(c),
            prompt_up, collapsed, dismissed, kill_dialog, len(exit_up),
            torn(c), bash, dlg, dfocus, len(drows()) if dlg else 0, vagent,
            pfoc, pcur)
    if view != last:
        if cont_paints:
            cont_paints -= 1
            try:
                log(ev="paint", text="%s bytes" % paint(c))
            except OSError as e:
                log(ev="paint", text="OSError: %s" % e)
                raise
        else:
            paint(c)
        last = view
