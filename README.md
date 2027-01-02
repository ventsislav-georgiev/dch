# dch — detachable terminal sessions, the simple way

A tiny terminal multiplexer built on top of [dtach][dtach]. No windows, no
panes, no tabs, no config file needed. One session per project, auto-named, attached
on demand. Close the laptop, drop the SSH, quit the terminal — your shell
keeps running.

The name is short for **ditch** — ditch your terminal, keep the session.

<img width="641" height="914" alt="image" src="https://github.com/user-attachments/assets/dbd94f7a-ecc6-42c3-a8dd-f348fffd8ebc" />


[dtach]: https://github.com/crigler/dtach

---

## What it is

`dch` wraps a small fork of `dtach` into one statically-built C binary. It
gives you the **one** thing screen/tmux/zellij are useful for — surviving
disconnect — and nothing else:

- **No windows / panes / tabs.** If you want those, use tmux.
- **One session per project.** Auto-named `<repo>-<branch>` when run from a
  git worktree, otherwise the directory basename.
- **Attach is idempotent.** Run `dch <cmd>` (or `dch --`) again from the same dir — it reattaches
  the existing session instead of starting a duplicate. If another terminal
  is attached to it, you get the next free `<name>-2`, `<name>-3`, …; `-f`
  (or `-n <name>`) joins the busy one instead. A passive client (an app's
  hidden pane, `dch -a <name> --passive`) does not make a session busy: `dch --`
  joins it, and the passive client stays attached as a silent extra.
- **Survives client death.** The master daemon is split from the client, so
  killing the terminal window (crash, GUI quit, SSH drop) leaves the shell
  alive. Open a new window and `dch --` reattaches.
- **A picker that acts.** `dch` (or `dch -l`) shows every session's live state, agents
  and PRs, ended sessions to resume, and the settings. See
  [The session picker](#the-session-picker).
- **Agents can drive sessions headlessly.** Each session keeps an in-memory
  terminal mirror (via [libghostty-vt][ghostty]), so scripts and coding
  agents can send keys, read the rendered screen, and wait for output —
  without attaching, without a pty, without disturbing a human who *is*
  attached. See [Agent API](#agent-api).
- **Knows Claude Code.** Opt-in [auto-allow](#auto-allow) of plain permission
  prompts, `--say` to message it, `--stop` to pause and end it, and
  `--restart --include-agents` to restart it on a newly installed Claude
  Code without losing the conversation ([details](#restarting-claude-code-agents)).
- **Sessions come back.** Every session leaves a record; after a reboot or
  crash `dch --revive --all` restarts them with Claude resumed. See
  [Bringing sessions back](#bringing-sessions-back).
- **Claude and Codex talk natively.** A Codex session is a peer Claude's own
  `SendMessage` reaches, and Codex answers with `dch --agent-send`. See
  [Native Claude and Codex messages](#native-claude-and-codex-messages).
- **Upgrades and heals in place.** `dch --restart --all` moves live sessions
  onto a new `dch` without stopping them ([details](#upgrading-a-live-session)),
  and a master whose socket was swept from `/tmp` rebinds it
  ([details](#socket-loss-and-self-heal)).
- **No config file needed, no shell hooks.** One binary on `$PATH`; the
  optional [config file](#config-file) holds only opt-in features.

[ghostty]: https://github.com/ghostty-org/ghostty

## Examples

The forms you'll use 90% of the time are bare `dch`, which opens the
[session picker](#the-session-picker) exactly as `dch -l` does, and
`dch <cmd>`, which auto-names the session from the current directory.
`dch --` is the auto-named session with your default shell (`$SHELL`).
Bare `dch` and `dch -l` with no terminal, or with a stdin that is not a
terminal (`dch </dev/null`, cron, CI), print the session names (`no sessions`
on stderr when there are none) and exit 0: no picker opens.

```sh
cd ~/code/coolapp              # git repo, currently on branch "feat-auth"
dch claude                     # → session "coolapp-feat-auth" if absent;
                               #   then runs claude inside the session

# new terminal, or after detach:
git checkout master
dch --                         # → DIFFERENT session: "coolapp-master" (branch is part of the name)

# new terminal, or after detach:
cd /tmp/scratch                # not a git repo
dch --                         # → session "scratch", starts default shell

dch -n release zsh             # → override auto-name; session "release"
dch -ls                        # → list sessions: display-name (real-name), or real-name
dch                            # → the picker: states, actions, history, filter (/), settings (,)
dch -l                         # → the same picker
dch -rl                        # → pick one, type a new display name, repeat
dch -k                         # → pick one and kill it
dch -kl                        # → kill ALL sessions

dch --config auto_allow true   # → masters answer Claude's plain permission prompts
dch --revive --all             # → after a reboot or crash: sessions back, Claude resumed
dch --stop work                # → pause its Claude, end it; dch --revive work wakes it
dch --restart --all --include-agents  # → after an upgrade: new dch, new Claude Code
```

The auto-name uses cwd basename when you're not in a git repo, and
`<repo-toplevel>-<branch>` when you are — slashes in branch names get
replaced with `_` so they're safe.

`dch -rl` renames a session interactively: pick one, type a new display
name, and you're dropped back on the list to rename the next. The new name
is a display **alias** only — stored in a sidecar file next to the socket,
shown with priority in `-l`/`-rl` as `alias (real-name)`. The underlying
session name is untouched, so attach/kill/detach by real name keep working.
An empty input clears the alias; killing a session removes its alias too.
`dch -m <name> [alias]` sets or clears one without the picker; a name with
no live session is refused (`no session: <name>`, exit 1), as `dch -k` does.

When a session is running a **named Claude Code or Codex session**, the picker
and `-ls` show that name instead: `postman (solution.postman-fix_hop-asset-cache-host-var)`.
The join is exact and live: Claude supplies `~/.claude/sessions/<pid>.json`;
Codex supplies titles in `~/.codex/session_index.jsonl` and current releases
supply the thread ID through the matching shell-snapshot filename (older
releases' process environment IDs remain supported). In both cases dch also
requires a live harness process with the matching `DCH_SESSION`, so old records
and a title for another dch session do not overlay. A Codex snapshot names a
session only while no Codex outside that session's master, such as Codex's
shared app-server daemon, carries its `DCH_SESSION` (see
[Native Claude and Codex messages](#native-claude-and-codex-messages)). Names
Claude derived from the folder (`nameSource` `derived`) and empty Codex titles
are skipped; Codex does not mark derived titles separately.
Explicit aliases win. `--ls-json` keeps the real `name`, `alias`, and resolved
`harness` as separate fields, and `harness_source` says who chose the title.

### The session picker

Bare `dch`, `dch -l`, `dch -k` / `dch -d` without a name, and the detach-key
switch open the same full-screen picker, modelled on Prosper's Agent Island
(inside a session, choosing another one switches your terminal to it: see
[below](#switching-from-inside-a-session)). Its tabs,
each with its count: **Sessions**; one tab per session group, named by it,
in the config's order, shown only when it has sessions; and **History**.
A group is a `group = <name> = <regex>` line in the [config
file](#config-file), one per group: the name (1-32 bytes) before the value's
first `=`, the regex (at most 255 bytes) after it, both trimmed. The regex is
a POSIX extended one, case-insensitive; an invalid one, one that matches
every name, or one whose repeats multiply past 1024 copies of an atom
(`a+++++++++++`, `(x{0,99}){0,99}`), is matched as plain text. A live
session goes to the group set for it by hand (`dch --group-set`, `dch --spawn
--group`; while the config still has that group), else to the first group whose regex matches its name, alias or harness title (the Claude or Codex
name the row shows), else to Sessions. An empty regex (`group = <name> =`) makes a manual-only group: a tab and a colour like any other, but no session matches it, only `dch --group-set` places one in it. A line with an empty name, or
one over its cap, a name of Sessions or History or one an earlier
group has (either, any case), is skipped and the others still apply; at most 8 groups,
the lines after the 8th ignored. With no valid group line, `sidekick_pattern`
(default `-qa`) is the one group, **Sidekicks**, as before; any group line
replaces it, and no group line with `sidekick_pattern =` (empty) means no
groups:

```
group = Review = -review$
group = Sidekicks = -qa
```

An optional `group_color = <name> = #rrggbb` line colours that group's tab
(its name and count): the name is matched to a group ignoring case, the
colour is `#` and exactly six hex digits, and an unknown name or any other
colour is ignored; for a repeated name the last line wins. It is drawn as
24-bit colour on truecolor terminals (`COLORTERM`), as the nearest of the
256 colours on those, as the nearest of the eight ANSI colours on a basic
one, and not at all with `NO_COLOR` or `TERM=dumb`; the selected tab stays
bold on its tint.

**History** holds the ended sessions of `--history`, one row
per session name (its newest record, pinned when any record of the name is):
every pinned name, then the newest other names while there are fewer than 50
rows, so pinned names alone can make more (`--history` itself still lists
every record, newest first). A name with a session running is decided by the
name, not by its records: pinned, it stays on History, its ENDED `running` in
the accent and WHEN its last output, and `Enter` attaches that session; not
pinned, it is not on History (it is on Sessions or a group's tab), and its older
records come back when it ends. With remote hosts on, History also lists the
other hosts' ended sessions as `host:name`, the host faint, at most 50 names
per host on top of the local rows, so a full local History never hides them
(see [Remote hosts](#remote-hosts)). Rows sort pinned first (a remote row
never is), then by the name shown (alias, else agent name, else name; a
remote row's starts with `host:`, and it sorts among the local ones),
case-insensitive, digit runs by value (`a2` before `a10`). On a remote row, `Enter`, `m` and `Shift-Enter`/`o`
resume the record on its host (`o` then attaches to `host:<as>`; see
[Remote hosts](#remote-hosts) for the command), a host
whose `dch serve` lacks `--allow-create` answering in one status line, and
`p` and `d` say they are for this host's records. Every list has column headers and fixed, aligned columns,
sized to the rows on screen. A session row shows NAME (alias, else harness
name, else name), STATE as a glyph and a word (Needs input, red and the
loudest; Working, in the accent; Done, green; Idle, faint), ACTIVE (how long
ago it last printed: `now`, `22m`, `3h`, `2d`), AGENTS, SHELLS (its live background shells and Monitor tasks with an id, shown once a
session has one), MERGED (`✓ 251`) and
PULL REQUESTS (from `--meta`'s `prs`: `solution#22330`, the repo said once
when they share it, `+N` for those that do not fit). A History row shows its
pin (`◆`), NAME, ENDED (closed, stopped, exited, crashed …, or running), WHEN and the
DIRECTORY, cut from the left. As the window narrows the last column goes
first, then merged, agents and the age; the name shrinks last, cut with `…`,
and nothing wraps. The list reloads about once a second and keeps the
selection on the same session.

The look follows Apple's Human Interface Guidelines in a terminal: one accent
(Claude's clay orange) for the active tab, the keys and the working state,
colour otherwise only for state, everything secondary faint, and the selection
a quiet tinted bar the width of the screen with an accent `▌` edge, each cell
keeping its own colour on it. The bottom lines, under a faint rule, are the
status line and the key hints for the view and the selected row, grouped:
the actions, the agents' (`R` `S` `a` `b` `B`, `a` only on a row that needs
input), the view, moving about; destructive keys are red. A window too narrow
for all of them drops the agents' group, then the view's, never cutting a
hint.

| Key | Sessions / a group's | History |
| --- | --- | --- |
| `↑` `↓` / `j` `k`, `PgUp` `PgDn`, `g` `G` | move | move |
| `Tab` `→` `l` / `Shift-Tab` `←` `h` | next / previous tab | next / previous tab |
| `Enter` | attach (`-k`: kill, `-d`: detach) | resume (`--revive`, with the carry-on message); a running row attaches its session (`dch -l` and the switch; the `-k` / `-d` pickers say it is running and do nothing) |
| `Shift-Enter` / `o` | attach (`Shift-Enter`; as `Enter`) | resume, then attach to it once it is up (open); a running row attaches its session; `dch -l` and the switch only, the `-k` / `-d` pickers say so and do nothing |
| `r` | rename (set the alias; empty clears) | |
| `R` | restart the agent (`--restart <n> --include-agents -f`), asks first | |
| `S` | stop (`--stop`), asks first | |
| `x` | open the session's [X-ray view](#x-ray-view-dch---xray-n); `q` comes back (a remote row's runs on its host) | the same, for the row's record (a running row's: its session's) |
| `X` | kill (`-k`), asks first | |
| `a` | allow a plain Yes/No permission prompt (presses `1`, Yes), asks first; a question form or any other prompt is refused: attach to answer it | |
| `b` / `B` | restart stale agents / restart all agents (force), asks first | |
| `s` | sort by activity (blocked, working, done, idle, newest first) or by name (`a2` before `a10`); saved as `picker_sort`, so the next picker starts in it | |
| `m` | | resume without the message (`--no-message`); a running row says it is running |
| `I` | | resume interrupted (n) (`--revive --all`), asks first |
| `p` | | pin / unpin every record of the row's name |
| `d` | | remove every ended record of the row's name (`--forget`), asks first; a pinned name must be unpinned first; a running row says it is running and removes nothing |
| `/` | filter (below) | filter (below) |
| `,` | settings | settings |
| `q` `Esc` `Ctrl-C` `Ctrl-D` | quit (`Esc` clears a filter first) | quit (`Esc` clears a filter first) |

`/` filters, as in vim: a `/` prompt with a caret opens on the status line and
what you type narrows every tab to the rows whose shown name, dch name or
directory contains it (case-insensitive; a remote row's `host:name` too). The
tab counts show the filtered counts, the selection starts on the top match,
and the filter stays across tab switches and reloads, with `No match` for an
empty result. While typing, every printable key goes to the filter (no letter
binding fires; `j` `k` type too), `Tab` switches tabs, `Backspace` edits (on
an empty filter it closes the prompt), `Ctrl-U` clears the text, `↑` `↓`
close the prompt and move, keeping the filter, so the letter actions (`X`,
`S`, `R`, ...) work on the filtered rows, and `Enter` closes the prompt and
acts on the selected row as it always does. `/` reopens the prompt on the
kept text; the filter stays until `Esc`, which clears it, and a later `Esc`
quits.

`,` opens **Settings**: every [config file](#config-file) key with its value
(a bool as `● on` / `○ off`, a choice as all of them with the set one in the
accent), `(default)` when the file has none, and what it is for. `Enter`
changes the selected one — a bool toggles (turning `auto_allow` on asks
first), a choice (`picker_sort`, `detach_key`) steps to the next, a string
(`sidekick_pattern`; empty: no Sidekicks tab; group lines are not listed,
edit the file for them) is typed on the status line,
`Ctrl-D` keeping it. `u` resets the key to its default, `Esc`, `q` or `,` goes
back. Each change is written like `dch --config` does and applies at once (the
sort, the group split).

A question waits for `y`; any other key cancels. Actions run the matching
`dch` verb in the background: the status line shows `restarting …` while it
runs, then its result (`Resumed as <name>`, `killed: <name>`, or the error).
Resuming a record whose name is live again resumes it as `<name>-2`.
`Shift-Enter` or `o` on a History row resumes it the same way and, once the
revive reports `ok`, attaches to the session it made (by the name the revive
answered, so never another session of that name); a failed revive leaves you
in the picker with its line. The picker turns on the kitty keyboard protocol's
disambiguate flag (`CSI > 1 u`) while it is up, popped again before it exits
or attaches, so a terminal that speaks it (Ghostty, kitty, WezTerm, foot)
sends `Shift-Enter` apart from `Enter`; xterm's modifyOtherKeys form works
too. Where the terminal cannot tell them apart, `o` does the same.
A session the picker opened (`dch -l`, the switch, `Shift-Enter`) that ends —
its program exits, Claude Code after `Ctrl-D` twice, a shell's `exit` — takes
you back to the picker instead of the shell, on History with the record that
end wrote selected. `q` there leaves for the shell; so does `Esc`, but a
filter kept from finding the row takes the first `Esc` and the second leaves.
A session attached
with `dch <name>` or `dch -a <name>`, or a remote one, still exits to the
shell when it ends.
Colour is truecolor when `COLORTERM` is `truecolor` or `24bit`, else the 256
palette for a `*256color` `TERM`, else the basic eight (the selection in
reverse video); a light background in `COLORFGBG` picks lighter tints.
`NO_COLOR` draws no colour at all (the layout, the `▌` edge and the active
tab's brackets carry it); `TERM=dumb` also draws ASCII markers. Without a
terminal (`/dev/tty`), `-l` prints the session list instead.

An agent (or plain shell script) can drive a TUI in a session it never
attaches to:

```sh
dch --spawn infra --size 120x40 k9s   # headless session running k9s
dch --wait infra --match "Pods" --timeout 15000   # block until it's up
dch --keys infra :                    # k9s command mode
dch --run infra deployments           # type the view name, press enter
dch --read infra                      # print the rendered screen, no attach
dch --read infra --ansi > snap.txt    # same, with colors
dch --read infra --cursor             # + "cursor <row> <col> ..." on stderr
dch --follow infra                    # stream the screen as it changes
```

## Install with Homebrew

```sh
brew install ventsislav-georgiev/tap/dch        # terminal mirror included
brew install ventsislav-georgiev/tap/dch-lite   # no terminal mirror
```

Two formulas, `conflicts_with` each other — pick one. **dch** embeds
libghostty-vt (~3 MB binary). Both builds support the [Agent API](#agent-api).
**dch-lite** omits only the terminal mirror; what that costs is in
[dch-lite and `DCH_NO_VT`](#dch-lite-and-dch_no_vt). `dch --build` prints
`full` or `lite`.
Brew pours a prebuilt bottle on macOS 14 or later (arm64 and x86_64) and on
Linux (x86_64 and arm64), so no compiler is needed there; anywhere else it
builds from source. The formulas and bottles are published to the tap by
dch's release workflow on every release.

## Install a prebuilt binary

Each [release](https://github.com/ventsislav-georgiev/dch/releases) carries
`dch-<version>-<os>-<arch>.tar.gz` (full) and
`dch-lite-<version>-<os>-<arch>.tar.gz`, each with a `.sha256` beside it, for
`darwin-arm64` and `darwin-x86_64` (macOS 14 or later) and `linux-aarch64`
and `linux-x86_64` (glibc 2.28 or later: RHEL 8, Debian 10, Ubuntu 18.10 and
newer). A tarball holds `dch`, `dch.1`, `COPYING` and this README; the
full build also holds `LICENSE.libghostty-vt`.

```sh
v=1.231.0 t=darwin-arm64           # or darwin-x86_64, linux-aarch64, linux-x86_64
d=dch-$v-$t                       # or dch-lite-$v-$t
u=https://github.com/ventsislav-georgiev/dch/releases/download/v$v
curl -fLO $u/$d.tar.gz -fLO $u/$d.tar.gz.sha256
shasum -a 256 -c $d.tar.gz.sha256 # Linux: sha256sum -c $d.tar.gz.sha256
tar -xzf $d.tar.gz
mkdir -p ~/.local/bin ~/.local/share/man/man1
install -m 0755 $d/dch ~/.local/bin/dch
install -m 0644 $d/dch.1 ~/.local/share/man/man1/dch.1
dch --version
```

Make sure `~/.local/bin` is in your `$PATH`. A file fetched with curl
carries no quarantine flag, so macOS runs it as is. One downloaded in a
browser does: clear it on the installed binary with
`xattr -d com.apple.quarantine ~/.local/bin/dch`.

## Build from source

```sh
git clone https://github.com/ventsislav-georgiev/dch.git
cd dch
./configure               # or: ./configure --without-libghostty  (lite build)
make
mkdir -p ~/.local/bin
install -m 0755 dch ~/.local/bin/dch     # or anywhere on $PATH
```

Make sure `~/.local/bin` is in your `$PATH`, then `dch -h` to confirm.

`make test` runs the suite. `DCH_TEST_JOBS=n` sets how many Python test files
run in parallel (default: the CPU count, at most 8; `1` runs serially; 16 is
the maximum; empty is silently the default; anything else gets a one-line
note and the default).
A `DCH_TEST_TIMES` that is neither empty nor `0` prints each row group's seconds, longest first, before the
counts.

**Dependencies:** a C compiler (`clang` or `gcc`) and `autoconf`.
- macOS: `xcode-select --install` (clang + make) + `brew install autoconf`.
- Debian/Ubuntu: `sudo apt install build-essential autoconf`.

zstd's decoder, for X-ray over Codex's compressed rollouts, is vendored
(`vendor/zstd`, its version and checksum in `vendor/zstd/README`) and
compiled into dch: no system libzstd at build or run time.

## Install with an agent

Point any coding agent (Claude Code, Cursor, Aider, …) at this link:

> **[`docs/AGENT_INSTALL.md`](docs/AGENT_INSTALL.md)**

…and say *"install dch by following this file"*. The agent will clone,
build, install to `~/.local/bin`, and verify in one go.

Once installed, agents should read the [Agent API](#agent-api) section —
it's the whole point of giving them dch.

## Cheatsheet

```sh
dch              # session picker, as dch -l
dch --           # attach the auto-named session, or create it
dch <cmd...>     # same, but if new, run <cmd> in it
dch -ls          # list sessions as alias/harness (real-name), or real-name
dch -lj          # list as name<TAB>alias<TAB>activity_epoch
dch -l           # session picker: tabs, live states, actions; Enter attaches
dch -a host:name # attach to a session on another host (see Remote hosts)
dch --read host:name  # a control verb on another host (dch serve 1.41+)
dch -a <name> --scrollback 200  # attach with the last 200 lines of history above the screen
dch -a <name> --passive         # attach passive: never busy, never sets the size
dch -rl          # rename: pick a session, type a display alias, repeat
dch -m <name> [alias]  # set the alias without the picker (none: clear it)
dch -k [name]    # kill a session (interactive picker if no name)
dch -k -- <name> # kill one whose name starts with '-' (an older dch made it)
dch -kl          # kill ALL sessions
dch -d [name]    # detach all clients of a session (sends SIGUSR1)
dch -n <name>    # override the auto-name
dch -f           # force-attach even if another client is connected
dch -e <c>       # detach key: a char, or ^X for Ctrl-X (default ^\)
dch -E           # no detach key; use dch -d
dch -V           # version; dch --build prints full or lite

# agent / scripting verbs (never attach; see Agent API)
dch --spawn <name> [--size CxR] [--env K=V]... [cmd...]  # headless session
dch --spawn <name> --block <type> [cmd...]      # block session: state from --report only
dch --spawn <name> --say-stdin --json <cmd...> < text   # and type a first prompt
dch --send <name> <text...>                     # type text into the session
dch --run <name> <text...>                      # type text, press enter
dch --keys <name> <key...>                      # send keys: ctrl+c up f2 ...
dch --read <name> [--ansi] [--recent [N]]       # print the rendered screen
dch --read <name> --cursor                      # ... + caret row/col on stderr
dch --follow <name>                             # stream screen frames on change
dch --wait <name> --match <str> [--timeout ms]  # block until output matches
dch --wait <name> --state <s[,s]> [--timeout ms]  # block until state matches
dch --status <name>                             # print session state
dch --report <name> <state>                     # push state (harness hooks)
dch --meta <name> '<json object>'|clear         # attach metadata (PRs, ...)
dch --ls-json                                   # sessions as a JSON array
dch --ls-json [--remote] --follow               # ...again, one line per change
dch --path-use --json [--timeout ms] <folder>... # which sessions still use a folder (read only)
dch --put-image <host> [--json] < file          # an image onto a remote host's clipboard
dch --perf-log [--json]                         # slow operations (> 20 ms), newest first
dch --restart <name>|--all [-f]                 # upgrade a live session in place
dch --restart <name>|--all --include-agents [-f] [--json]  # ...then restart its stale Claude agents
dch --restart ... --include-agents [--codex-drop-provider] [--codex-config K=V]...  # a Codex resumes on another provider
dch --restart ... --include-agents [--model <m>] [--effort <e>]  # relaunch Claude with these; no --effort: its last one
dch --respawn <name> [-- cmd...]                # on child exit, start cmd in its place
dch --respawn <name> --cancel                   # drop a pending respawn
dch --cmd <name>                                # child pid, state, argv, exit status (JSON)
dch --history [--json]                          # sessions that ended, and how
dch --revive <name> [--as <new>]|--all [--no-message] [--env K=V]... [--unset K]... [--json]  # bring ended sessions back, claude resumed
dch --revive ... [--codex-drop-provider] [--codex-config K=V]...  # a Codex resumes on another provider
dch --revive ... [--model <m>] [--effort <e>]    # resume Claude with these; no --effort: its last one
dch --pin|--unpin <name>... [--json]            # keep a record past the 30-day prune, or stop
dch --forget <name>... [-f]|--all [--json]      # delete ended sessions' records
dch --say <name>...|--all --say-stdin --json < text  # the next one with its text from stdin: ps never shows it
dch --say <name>...|--all [--json] -- <text...>  # message each Claude Code or Codex, busy too (queued), never over a prompt
dch --view-agent <name> <id|main> [--json]      # switch a Claude Code's main view to one subagent (via /tasks; one waiting on its shells via the agents panel) or back to main (via the agents panel)
dch --stop <name>...|--all [--json]             # pause Claude/Codex, end the session; --revive wakes it
dch --stop-shell <name> <id> [--json]           # end one Claude Bash tool shell or Monitor and its children
dch --read-file <name> <path> --json            # one text file the session names, as JSON
dch --tail <name> --shell <id>|--agent <id> --json  # the last 64 KiB of a Claude shell's output or a subagent's transcript, as JSON
dch [--host <h>] --list-dirs [<path>] --json    # the folders in one folder of a host (home without a path), as JSON
dch --put-file [<host>] <name> --json < file    # the file into a new private temporary folder (on that host), its path as JSON
dch --tell <name> --id <id> --kind <kind> - --json < text  # a text of yours into a live Claude's own inbox, once per id, stored by your tell_command first
dch --interrupt <name> --json                   # one Escape to a working Claude, never into an open prompt; says why it sent none
dch --host <h> --group-rename <old> <new> --json  # rename a group of the Prosper on host h
dch --host <h> --group-edit <name> --add|--delete|--pattern <re>|--color <c> --json  # add, delete or change one there
dch --config [<key> [<value>|--unset]]          # show, read or set the config file
dch --shell-init zsh|bash|fish                 # OSC 133 prompt marks for your rc file (X-ray)
dch --xray <n>                                  # the X-ray view: prompts, refs (full screen)
dch --xray <n> --json                           # a session's chapters (prompts / commands) as one JSON object
dch --xray <n> --clear --json                   # empty a shell session's X-ray ring
dch --xray <n> --follow --json                  # the same object, then its deltas as NDJSON until the session ends
dch --xray <n> [--follow] --recent --json       # the small object for a slow link: the newest 10 chapters, no refs
dch --xray <n> --follow --tasks --memory --schedules --json # that stream with the task, memory and schedule blocks and their deltas
dch --xray <n> --follow --schedules --json --perf # ...plus one perf line: ms from exec to each step (any --json form takes --perf)
dch --xray <n> --ref <ref|-> [--scope session|project|all] [--full] [--budget-ms <ms>] [--no-github] --json  # one ref's mentions and definitions, NDJSON
dch --xray <n> --search <text|-> --json         # where a word or phrase was said in the newest 50 turns (- reads it from stdin)
dch --xray <n> --search <text> --scope all --json  # the same over every session with a corpus, hits grouped by session (project: <n>'s project only; no --json: text)
dch --xray <n> --since 1h --json                # the turns and refs since a time (epoch, ISO 8601 UTC or <N>m/h/d), newest first
dch --xray <n> --memory --json                  # its memories and instruction files, JSON lines
dch --xray <n> --chapter <anchor> --json        # one chapter's entries (prompt, replies, tool calls, output)
dch --xray <n> --tasks --json                   # the session's task list (TaskCreate, TodoWrite, update_plan), JSON lines
dch --xray <n> --schedules --json               # its crons, /loop wake-up and Codex heartbeats, JSON lines
dch --xray <n> --prompts [--limit N] --json     # its prompts, newest first, JSON lines (a light read of the corpus)
dch --xray <n> --refs [--limit N] --json        # its refs, latest mention first, with count and last time, JSON lines
dch --xray <n> --questions --json               # open questions from your questions_command, JSON lines
dch --xray <n> --answer <qid> - --json          # answer one, the text on stdin, through your answer_command
dch --xray <n> --answer <qid> - --notify <s> --json  # ...then tell session <s> the ruling
dch --agent-list [--json]                       # native Claude peers
dch --agent-send <peer> <message...>            # message one (from a Codex session)
dch --block list                                # the blocks: live objects you and agents share, as JSON
dch --block describe <id>                       # one block's state and methods
dch --block call|act <id> <method> [<json>|-]   # run a method (act: one whose effect is outside)
dch --block wait <id> [--since <n> --instance <i>]  # its next events, as soon as there are any
dch --block close <id> [--instance <i>]         # end it
dch --block new <type> [<json>|-] [--beside <session>|-] [--title <text>]  # start one
dch --block types                               # what new can start
dch --block skill                               # how an agent uses blocks, as text
dch --block provide [<id>]                      # for a program that offers a block
```

Inside a session: `Ctrl-\` to detach. Works in vim, fzf, less, Claude Code,
etc. — terminals that swallow most control keys still pass `Ctrl-\` through.

Press `Ctrl-\` **twice quickly** to switch sessions: dch detaches and shows the
same picker as `dch -l`, so you can hop straight into another session. It opens
where the last picker of that dch left off (its tab, sort and `/` filter) with
the session you just left selected, on whichever tab holds it now (Sessions
or Sidekicks); the first switch after a plain attach opens on that session
too, and so does a session opened from History with `Shift-Enter`. Quitting
the picker (`q` / `Esc`) just leaves you detached. A single press still detaches
— it waits out the double-press window first. `DCH_DOUBLE_TAP_MS` sets that
window in milliseconds (default `300`); `DCH_DOUBLE_TAP_MS=0` turns switching
off and makes detach instant again. A key already waiting when dch looks counts
as inside the window, even if the client was stopped or slow past it, as long
as nothing else read the terminal meanwhile. An interactive shell
with job control takes the terminal back whenever dch stops (Ctrl-Z or a stop
signal), and bash with job control off (`set +m`) goes on to its next command:
either reads that key itself, and dch then does a plain detach.

### Switching from inside a session

Inside a session (`DCH_SESSION` set), bare `dch` and `dch -l` open the
picker in that session's terminal, and choosing another session switches the
terminal you are attached from: your `dch` client leaves this session and
attaches the chosen one, as the double press does. The session you were in
keeps running with its shell back at the prompt (the inner `dch` exits 0).
A History row's `Shift-Enter` / `o` resumes the session and then switches the
same way. Only a pick switches: `dch -a <name>`, `dch -n <name>`, `dch --`
and `dch <command>` inside a session never move your terminal; they are
refused as before. Only the terminal that typed last (the one that made the
pick) switches; another terminal attached to the session stays. When the pick's
last key came from a terminal that cannot switch (a passive or `-E` client) or
from `dch --keys`/`--send`/`--run`, nothing switches and dch refuses as below. Nothing switches, and dch says `dch: already inside session '<n>';
nesting disabled` (exit 1), when no switchable client is attached there: a
headless session, a picker run with `--run`/`--spawn`, only a passive client
(`--passive`) or a `-E` one (dch serve's, Prosper's), a session you are
attached to from another host through `dch serve`, a client or master older
than 1.140.0, or a master `--restart`ed from one. Only the master can tell
your client to switch, behind a secret your client gave it on attach; nothing
a program prints in the session can.

A stop of `dch -a` or of the session picker (`dch -l`) (Ctrl-Z while it
starts, or `kill -TSTP`) puts your shell's terminal modes back before dch
stops, so a shell that does not restore them itself (dash, `/bin/sh` on Debian
and Ubuntu) is not left raw; `fg` brings the session or the picker back raw. A
`SIGSTOP` cannot be caught: under dash the terminal stays raw until dch
continues. Known macOS limit: a process that stops itself inside a signal
handler while SIGCONT is caught can wedge in the kernel (seen without dch). If
`q` then does not close the X-ray view, recover from another terminal: find
the process group with `ps -o pgid= -p <pid of the dch client>` (or
`ps -o pid,pgid,stat,command -t <tty>`, the wedged terminal's tty such as
`ttys003`, which lists every attach form) and `kill -9 -<pgid>` it (closing
the terminal window also recovers; the job holds the terminal raw, so ^Z, ^C
and ^\ do nothing, and if the shell still responds, `kill -9 %1` works too).
Kill the whole group, not only the client, then attach again: a bare
`kill -9` of the client leaves the view's query child orphaned and stopped.
The session is untouched.

`detach_key = switch` in the [config file](#config-file) swaps the two: one
press opens the picker, two detach. With `DCH_DOUBLE_TAP_MS=0` one press then
opens the picker at once and the key never detaches; quit the picker (`q`) or
use `dch -d`. Read at each attach.

## Agent API

Every dch session keeps an in-memory **terminal mirror**: the master feeds
each pty byte into an embedded [libghostty-vt][ghostty] terminal (Ghostty's
VT engine as a C library, no rendering). The mirror is what `--read` prints
and `--wait` scans, and it tracks the modes (kitty keyboard protocol,
application cursor keys) that `--keys` uses to encode keys exactly the way
the running app expects.

Control verbs use a dedicated connection type: they never attach, never
allocate a pty, and never echo to attached humans. Reading a session that
someone is watching is invisible to them.

### Verbs

| Verb | Does | Exit codes |
| --- | --- | --- |
| `--spawn <n> [--size CxR] [--env K=V]... [--group <g>] [--block <type> [--block-title <text>] [--block-beside <session>]] [cmd...]` | Start headless session (default: `$SHELL`, 80x24 or `$COLUMNS`/`$LINES`). `--group <g>` sets the new session's manual group, as `--group-set <n> <g>` does (#714); a `<g>` no config `group` line names exits 1 with `dch: --group: no group <g> in the config (no_group)` on stderr before anything is spawned. On `host:<n>` (or with `--host`) it goes over ctl and the host's config decides (#723, needs `create_group` in the host's ops: dch serve 1.202.0+ with `--allow-create`, else exit 6). `--env` (max 32, first `=` splits) adds variables to the child; reserved keys (`DCH_SESSION`, `TERM` fixup) always win. Like `--revive` (and a plain `dch <new>`), it drops the calling Claude Code session's identity (`CLAUDECODE`, `CLAUDE_CODE_*` session vars), plus `GIT_EDITOR` and the other harness vars when `CLAUDECODE` is set, and sets `LC_TERMINAL=ghostty` unless the caller has it (dch keeps OSC 8 links, but under `TERM=xterm-256color` with no `TERM_PROGRAM` Claude Code would strip its statusline's, and `LC_TERMINAL` is the one signal its check reads that supports-hyperlinks and other Node CLIs ignore; ssh sends it on, by macOS's default `SendEnv LC_*`). Like any session variable it reaches every program in the session, not only Claude Code; a tool that keys on `ghostty` may assume Ghostty-only features (kitty graphics, for one) that the terminal you attach from may lack. dch sets no `FORCE_HYPERLINK`: those CLIs honour it before they check for a terminal, so it put OSC 8 into pipes and files (`stylelint t.css > out`, an agent's Bash tool); a caller's own value still reaches the session. An explicit `--env` (`--env LC_TERMINAL=` included) still wins. Prints the name. A program that cannot be executed is an error (`dch: <n>: <cmd>: <reason>`); one that runs and exits at once is not. `--block <type>` marks the new session as a [block](#blocks). The type is 1 to 32 of `a-z`, `0-9` and `-`. `--block-title <text>` is at most 120 characters of UTF-8 with no control characters. `--block-beside <session>` is a session name; that session need not exist. The last two need `--block`, and all three go after `--spawn <n>`. They are local only. A bad or empty value, or a `host:<n>`, exits 2 and spawns nothing. | 0 ok, 1 exists/failed/not executable/bad --env, 2 bad --block option |
| `--xray <n> --json` | One JSON object: the session's corpus, chapters and refs (see [X-ray queries](#x-ray-queries---xray)). Without `--json` or any other flag: the full-screen [X-ray view](#x-ray-view-dch---xray-n) (`host:name` too; a non-terminal stdout exits 2). `--clear` empties a shell's ring instead; `--ref` streams one ref's lines; `--search` finds a word or phrase; `--tasks` lists the session's task list; `--schedules` its crons, `/loop` wake-up and Codex heartbeats; `--prompts` and `--refs [--limit N]` list the corpus's prompts or refs alone, newest first; `--questions` lists your `questions_command`'s open questions; `--answer <qid> -` answers one through your `answer_command`, its text on standard input; `--memory` lists its memories and instruction files; `--follow` streams the object and then its changes; `--chapter` prints one chapter's entries; `--search -` and `--ref -` read their text from standard input (see [X-ray queries](#x-ray-queries---xray)). `<n>` as `host:name` runs it on that host (dch serve 1.55.0+); `host:name --requests --json` holds one connection there for many requests read off standard input. Must be the first argument. | 0 ok, 1 no such session/ambiguous/no corpus, 2 usage, 3 read failure (`--answer`: not answered), 5 `--answer`: the question is not open (answered or dropped elsewhere) or gone; remote: 4 gate, 6 host lacks `xray`, 7 unreachable |
| `--send <n> <text...>` | Type text (joined with spaces), no enter. Input the program is not reading waits in the session, up to 4 MB (see [Honest caveats](#honest-caveats)); text past that is dropped to its end (all of it when none had gone in yet) and `--send` says `dch: <n>: input dropped: the program is not reading (4 MB held); the text's start may still be in its input`. | 0 ok, 1 input dropped |
| `--run <n> <text...>` | `--send` + enter. Into a session whose Claude Code runs — as its command or typed into its shell — the text goes through `--say`'s composer gate instead: typed only over an empty composer, Enter pressed once it shows and again while it stays (Claude Code folds an Enter sent with the text into the paste). A `/command` is typed raw, a message pasted. A shell or any other program (also one in front of a Claude suspended with Ctrl-Z, when that one is in front as `claude_foreground` defines it), a master without a mirror (`DCH_NO_VT`), dch-lite and your own session (`$DCH_SESSION`) keep the plain burst. A Claude that is not in front with nothing in front of it that is — under a wrapper that does not read the keyboard (plain `unbuffer`), or a shell in front of it inside one — fails `not_foreground` and nothing is typed (dch-lite too): the text would wait there and the shell around it would run it once the wrapper exits. A gate failure prints `dch: <n>: <reason> — <why>` on stderr: `prompt` and `draft` (nothing typed), `not_typed` (the text never showed in the composer, no Enter), `not_submitted` (it stayed there through every Enter); `no_screen` when the composer is not on screen; `not_foreground` (see above); `interrupted`, `withdrawn` or `draft_left` on a SIGINT, SIGTERM or SIGHUP, as for `--say`. | 0 ok, 1 gate failure / input dropped (plain burst, as `--send`) |
| `--keys <n> <key...>` | Encode+send keys mode-aware: `ctrl+c`, `alt+x`, `shift+tab`, `up`, `f5`, `enter`, `esc`, single chars. | 0 ok, 1 unknown key |
| `--read <n> [--ansi] [--cursor] [--recent [N]]` | Print rendered screen. `--ansi` keeps colors and OSC 8 hyperlinks (each line opens and closes its own, so a `--recent` cut never splits one); `--recent [N]` = last N lines incl. scrollback (default 100; the mirror keeps at least `DCH_SCROLLBACK` lines of history, default 2000, max 100000, set when the session is spawned; at most about one page more, ~600 lines at 80 cols, ~240 at 200; 0 keeps only the screen); `--cursor` also prints `cursor <row> <col> <visible> <wrap>` on **stderr** (see below). Plain output drops all styling — to tell a TUI's own ghost text (placeholders, argument hints) from what the human typed, read with `--ansi --cursor`; see [docs/ghost-text.md](docs/ghost-text.md). | 0 ok, 1 error, 3 no mirror |
| `--follow <n>` | Stream the screen, read-only, as self-delimited frames: one at once, then one per change, at most one per 150 ms (`DCH_FOLLOW_MS`). Each frame is the full `--read --ansi` screen plus size and caret; see [Following a screen](#following-a-screen---follow). Runs until the session ends or the reader closes the pipe. | 0 session ended / reader closed, 1 no session / error / master predates `--follow`, 3 no mirror |
| `--wait <n> --match <str> [--timeout ms]` | Block until screen/scrollback contains `<str>` (literal substring, ≤512 bytes); prints the matching line. Default timeout 10 s. | 0 hit, 2 timeout, 3 no mirror |
| `--status <n>` | Print the session state: `working`, `idle`, `blocked`, or `done` — resolved from the reported state, a Claude Code's own session record, the screen-content detection, and the output heuristic (see [Agent state detection](#agent-state-detection)). | 0 ok, 1 no session |
| `--report <n> <state>` | Push a semantic state: `working`, `idle`, `blocked`, or `done` (closed set, unknown tokens rejected); `clear` reverts to auto (detection + heuristic). Last write wins; cleared automatically when the session ends. | 0 ok, 1 no session / bad state |
| `--meta <n> '<json>'` | Attach one JSON object of metadata to the session (see [Optional: session metadata](#optional-session-metadata)); `clear` removes it. Replaced atomically, last write wins, never interpreted; a byte-identical push is a no-op; rejected input leaves the stored object unchanged. Removed automatically when the session's program exits. | 0 ok, 1 no session / not a single-line JSON object ≤ 16 KB |
| `--wait <n> --state <s[,s...]> [--timeout ms]` | Block until the state matches any of the comma list (e.g. `idle,blocked,done` = "turn over"); prints the matched state. `active` is accepted as an alias for `working`. Polls every 100 ms. | 0 hit, 2 timeout, 1 no session |
| `--spawn <n> [its flags] --say-stdin --json [--] <cmd...> < text` | Start a session and type a first prompt into its Claude Code or Codex. dch reads the text from stdin to its end and checks it before anything starts: UTF-8, 1 to 262144 bytes, no NUL, not blank, no bare `/` or `!`; one line end at the end is cut off. Bad text: exit 1, nothing started. It prints `{"name","result":"started"}` at once. Then it tries what `--say` does, at once and every 2 s for up to 90 s, until the agent shows an empty composer. The last line and the exit status are those of `--say --json`. The text is typed once at most, and only into this session, not into another that took its name. The session stays up in every case. dch-lite answers `no_screen` at once. |
| `--ls-json` | All sessions as JSON: `[{"name","alias","harness","harness_source","memory_dir","activity_epoch","state","state_source","state_reason","version","agents","meta","meta_epoch","viewing","questions","schedules","usage","auto_allowed","claude_session_id","transcript_path","claude_foreground","shells","subagents","cols","rows","clients","passive_clients","group","group_manual","block","program_status","agent","cwd"}]`. `program_status` (local rows only) is what the program itself reports over [OSC 7501](#program-status-osc-7501), or `null`: `{"state","kind","app","msg","progress","since","children"}`, and a source of `state` (`program`). `block`, just after `group_manual`, is `null` for an ordinary session and `{"type","title","beside"}` for a [block session](#block-sessions), with `""` for what was not given. `cols` and `rows` are the pty size the session's master holds (set by the attached clients' windows, or `--spawn --size`), `clients` how many clients are attached right now, passive ones left out, and `passive_clients` how many passive ones are (see `--passive`; `0` from a master before passive attach); read in the same control round trip as the rest, never by attaching or resizing, and left out (not `0`) for a master too old to report them and for `--remote` rows. `"group"` and `"group_manual"` come just before `agent` in each local row (#714): `group` is the session's effective group, the tab the [picker](#the-session-picker) puts it on: its manual group (`--group-set`) while the config still has a `group` line of that name, else the first group whose regex matches its name, alias or harness title, else `null`; `group_manual` is the stored manual group, or `null`, kept and shown even when no config group has that name any more (the pattern applies then). `"cwd"` comes last, after every other key: the directory the session started in, from its live history record, `null` when it has none (a master from before history records) or the record already says it ended; a `--remote` row's is the host's, from its `dch serve` list, `null` from a server that does not send one. `agent`, just before `cwd`, is the live agent under the session's program, as the session's command or typed at its shell prompt: `"claude"` while a live interactive Claude Code runs there (also two of them, or one whose id is no UUID: it is the kind, not the id), `"codex"` while a Codex does (as `--stop` finds it), `null` with neither; one nested in the other, the one nearest the session's program wins. Read from the kernel by the client like `claude_foreground` (in the same process walk), so a master of any version gets it; a `--remote` row has it only when the host's `dch serve` list sends `"claude"` or `"codex"` (a server from before it does not). `harness` is the name of the Claude Code or Codex session running inside, or `""`; the real `name` remains separate. `harness_source`, right after it, is who chose that name, as Claude wrote it: `user` (a person) or `auto` (Claude made the title from the first prompt; a newer Claude may write another word), and `""` when `harness` is `""`, for a Codex (it does not say) and when Claude did not say. `memory_dir` (1.248.0, #823), right after `harness_source`, is the auto-memory folder dch gave the session's Claude from your [`memory_dir_command`](#a-memory-folder-per-claude-memory_dir_command), left out when none was given. `state` follows the same resolution rule as `--status`. `state_source` (#806), right after it, says which signal answered: `"report"` (a `--report`ed state), `"program"` (#939: the program's own report over OSC 7501), `"claude"` (the Claude Code session record's own `status`), `"codex"` (#807: a Codex's last turn event in its rollout), `"screen"` (screen detection) or `"output"` (the 5 s output heuristic). `state_reason` comes next: the record's `waitingFor` (`"input needed"`, `"dialog open"`, a dialog's own text) when `blocked` comes from the record, the record's idle-with-background-work status (`"shell"`, `"agent"`, `"monitor"`) when it reads `idle`, `"compacting"` while the state is `working` and Claude Code's "Compacting conversation" is on screen, the question as on screen ("Trust this folder?", "Switch model?") when a screen `blocked` is Claude Code's folder-trust or model-switch prompt, else `null` (a question wrapped over two rows is joined with one blank). `"prompt"` says which startup prompt a screen `blocked` is: `"trust"` or `"model_switch"` with that question (#920), `"resume_summary"` for the menu on resuming a long conversation, whose `state_reason` is `null` (#933). More words can come: read an unknown one as "a startup prompt that waits for a person". The field is absent otherwise, also for a startup prompt dch has no word for. See [Agent state detection](#agent-state-detection). `version` is the dch version of the master serving that session, or `""` for a master old enough not to report one. `agents` is the number of live subagents: from 1.224.0 (#768), for a row with a `transcript_path`, how many of its `subagents` are `"running"` or `"background"` (the same read, so the two always agree, whatever the screen shows and also under `DCH_NO_DETECT=1`); otherwise (no single Claude, a Codex, or a transcript that cannot be found) a screen count: the number of rows on Claude Code's agent panel (the `⏺ main` block under the prompt), which can include agents that just ended, `0` when no panel is on screen — including while a prompt covers it — or `DCH_NO_DETECT=1` is set. Before 1.224.0 it was always that screen count. The picker's agents column stays the screen count. `viewing` (#796), after `meta_epoch` and only on a Claude Code row, is what Claude Code's main view shows right now, read in the same screen pass as `subagents`' `row`: the `id` of the subagent it views, or `"main"`. Claude Code (2.1.332) labels the composer's top rule with the viewed subagent's description, `───── <description> ─`, and leaves it bare on main, so `"main"` needs the composer on screen under a bare rule (positive sign, never the mere absence of a label), and an id needs the label to be exactly one listed subagent's `description` (whole, or cut with `…` as a prefix, ASCII case ignored, also after a mode tag two blanks before it). Left out when unknown: no screen detection (dch-lite, `DCH_NO_DETECT=1`), no composer on screen (a prompt, a form or the `/tasks` dialog over it), a label no listed subagent has or two have (a named agent's `@name`, a teammate, the session's own title on main, one ended more than 10 minutes ago), or no single Claude. `meta` is the object last pushed with `--meta`, verbatim, or `null`; `meta_epoch` is when that content last changed (epoch seconds, like `activity_epoch`), `0` with no meta. `questions` is the session's open-questions count: the rows of your [`questions_command`](#your-own-open-questions-questions_command) answer whose `status` is `pending` (the `--questions` rows the X-ray Questions tab shows as open), `0` when it answers none; cached by the session's master, so a list never runs the command (see the cache rule there); left out when no `questions_command` is set, before its first clean run, and from a master older than 1.217.0 that does not cache it; a `dch serve` list row carries it too. `schedules` is the session's pending schedules count (#766): the rows `dch --xray <n> --schedules --json` lists with `"status":"pending"` (crons, the `/loop` wake-up), `0` when it lists none (a shell too); counted by the same master run as `questions`, on the same lock and tick, also with no `questions_command` set (see [the count in `--ls-json`](#your-own-open-questions-questions_command)), so a list never reads a transcript; left out before the first run, while the transcript cannot be found or read, and from a master that does not run it (before 1.223.0); a `dch serve` list row carries it too, and so a `--remote` row, like `questions`. `usage` is the tokens the session's agent used in the last 24 hours, by model (#965): `{"window_s":86400,"at":<epoch seconds>,"source":"claude"|"codex","models":[{"model","input","output","cache_read","cache_write_5m","cache_write_1h"}]}`, a Claude's subagents included; `input` is without the cached tokens, `at` is when the transcript was last looked at, `"models":[]` is nothing used, and the key is left out when it is not known (see [the usage in `--ls-json`](#your-own-open-questions-questions_command)); a `dch serve` list row carries it too, and so a `--remote` row. `auto_allowed` is the permission prompt the master answered last with [auto-allow](#auto-allow), `{"at":<epoch seconds>,"title":"<the dialog's first line, e.g. Bash command>"}`, or `null`; cleared when the session's program exits, like `meta`. `claude_session_id` is the `sessionId` of the one live interactive Claude Code under the session's program, read fresh from its own `<config>/sessions/<pid>.json` (pid descending from the program, `procStart` matching the process; `CLAUDE_CONFIG_DIR` honoured), so it follows `/clear` and resume; `null` when no Claude runs there, when more than one does (Claudes below another one, such as a test's fake Claude under one of its tool calls, count as that one), once it exits, or when the id is not a UUID. `transcript_path` is that conversation's absolute `<config>/projects/<dir>/<sessionId>.jsonl` when exactly one such file exists, else `null` (also right after `/clear`, until the new conversation writes its first line). `claude_foreground` is `true` while that Claude is in front (the session terminal's foreground job), `false` while it is not — suspended with Ctrl-Z or sent to the background, a shell or another program in front, which is what reads typed keys then. Under a wrapper with a pty of its own (`script`, `unbuffer -p`), in front means Claude is the foreground job of its own terminal and each wrapper the foreground job of the terminal around it, that terminal raw with no echo and no signal keys (as `script`, `unbuffer -p` and `ssh` set it to forward the keyboard); plain `unbuffer` (expect without `-p`) never reads the keyboard and leaves the terminal in the shell's mode, so it is not in front, nor is a wrapper resumed with `fg` after the shell put its own line-buffered mode back. A terminal left non-canonical by an earlier command (`stty -icanon`) does not count either. Limit: the kernel records neither who set a terminal's mode nor who reads it, so a terminal left with line editing, signal keys and echo all off (ICANON, ISIG and ECHO: `stty raw -echo`, `stty raw` on macOS, `stty -icanon -isig -echo`, or a full-screen program that exited without restoring the terminal; such a terminal can look normal at a shell prompt) makes plain `unbuffer` count as in front again, and auto-allow's `1` and `--say` text then reach the shell around it once `unbuffer` exits; `stty sane` puts the terminal back. It is left out when `claude_session_id` is `null` or the process groups cannot be read. A suspended Claude keeps its `claude_session_id` and `transcript_path`. Read from the kernel by the client, so a master of any version gets it. `shells` is that Claude's live Bash tool shells (foreground and `run_in_background` alike), newest first, `[{"id","pid","started","command","output","pgid"}]`, `[]` with none: each process below the Claude whose stdout is its own `<tmp>/claude-<uid>/<project>/<sessionId>/tasks/<id>.output`, the topmost one per id (its children write there too), or rather the Claude's child it runs under: a shell running `cmd > f` has its own stdout on `f` for the while (`dash` moves it before it starts `cmd`, `bash` for `{ …; } > f`), so then only a child it started before shows the file. A Claude that switched its conversation in place (`/resume`) keeps the `<sessionId>` folder it started with: with no shell in the current one's folder, dch takes the one the Claude's direct children write to, for its Monitors' `output` too. `id` is that file's name without `.output` (the task id Claude Code shows), `started` the process's start time from the kernel (epoch seconds; `pid` and `started` together name one shell), `command` the command the shell runs, taken from its wrapper's `eval '…'` with the quoting undone (else its argv joined with spaces), at most 200 bytes cut between UTF-8 characters, each byte of a control character (C0, DEL, and C1 such as U+0085 and U+009B, as X-ray does) or of invalid UTF-8 as a space. `output` is that `.output` file's absolute path as the kernel reports it, `pgid` the shell's process group. The kernel shows a foreground and a background shell alike and cannot tell which conversation started one (every shell is that Claude's child), so after `pgid` come, only when `transcript_path` is set and a transcript holds the shell's `run_in_background` Bash result (`toolUseResult.backgroundTaskId` equal to `id`): `agent`, `null` when the main conversation started it, else the subagent's `agentId` (its lines are in `<sessionId>/subagents/agent-<agentId>.jsonl` beside the transcript), then `agent_description`, that subagent's `description` from its `agent-<agentId>.meta.json`; `description`, the Bash call's own `description` input; and `"background":true`. Each key is left out when unknown, never `null` or `false` for it: a foreground call (its result line is written when it ends), a shell sent to the background later with Ctrl-B, a result line not written yet or still being written, or a description the call or the meta does not have. Both descriptions are cut like `command`. The transcripts are never read whole: the result line is written right after its shell starts, so a binary search by line `timestamp` finds the place 10 s before `started`, and from 64 KB before that place at most about 1 MB is read; only subagent files written since the shell started are searched (from 1.222.0, one whose first line is stamped more than 10 s after `started` is skipped after one small read of it per call, and a subagent file's window ends at the first 64 KB step whose last complete line is stamped past that), and they share a budget of 16 MB read per `--ls-json` call, those small reads included, spent by the shells in listed order (newest first): past it, a shell not found yet gets none of these keys, so many shells no transcript names (foreground calls, Ctrl-B'd ones) times many busy subagents stay well under a second (64 x 256 took seconds before). The main transcript is outside the budget: one window per shell. A transcript, subagent file or meta that is no regular file (a FIFO, a device) is skipped at once. Left out when `claude_session_id` is `null`, and for `--remote` rows (theirs is the host's count, a number); read from the kernel by the client like `claude_foreground`. Claude Code's Monitor tasks are listed in `shells` too, in the same newest-first order, each with `"monitor":true` after its other keys (a Bash shell never has the key): a Monitor runs as the Claude's direct child in the same wrapper as a Bash shell, its stdout a pipe Claude Code copies to `tasks/<id>.output`, so it is one only when its eval'd command equals the `command` input of a Monitor tool_use in the main transcript whose result names the task id (`Monitor started (task <id>, …`), and it started from that tool_use's `timestamp` to 10 s after its result; any other direct child (a foreground Bash call) stays out. Several Monitor calls of one command pair with their live children by start order (the calls' `timestamp`, the children's start then pid) when as many calls fit as children and each fits its pair; else a child that fits only one call no other child fits gets that call's id, and the rest are listed with `"id":null`, never a guessed id. A monitor's keys: `id` (the task id, or `null`), `pid`, `started`, `command`, `output` (`<CLAUDE_CODE_TMPDIR or /tmp>/claude-<uid>/<project>/<sessionId>/tasks/<id>.output` resolved, only when that file exists), `pgid`, `description` (the call's own, cut like `command`; left out without one or with a `null` id), `monitor`. One window of the main transcript is read per distinct start of such a child, oldest start first, so a call kept in one window has its result found in a later one: from 64 KB before the place 10 s before that start (the binary search a shell's uses), at least about 1 MB on, then on in steps until a line is stamped more than 10 s after the start, at most 4 MB per window; a line longer than about 1 MB (a pasted image) is skipped, not read. At most 64 Monitor calls whose command is a candidate child's are kept; when one more is dropped, every child of its command is listed with `"id":null`, never a guessed id. A child no main-transcript call fits is looked for in the subagents' Monitor calls too (from 1.220.0): the same windows of each `<sessionId>/subagents/agent-<agentId>.jsonl` written since 10 s before the child started (from 1.222.0, a file whose first line is stamped more than 10 s after the start is skipped after one small read of it per call, and a window ends at the first complete line stamped past that, not 1 MB on), newest child first, charged to the 16 MB subagent budget the shells share but starting a window only while less than 8 MB of it is spent (a window reads at most 4 MB; foreground Bash calls look the same and are searched too, so this leaves the shells' owners at least 4 MB), the files in directory order; past it such a child stays unlisted. Every child is then paired over the main and the subagents' calls together by the rules above, so an ambiguous one keeps `"id":null` and no agent. A monitor a subagent's call names gets, after `pgid`, `agent` (its `agentId`) and `agent_description` (its meta's `description`, left out without one), as a Bash shell does; a main one has no `agent` key. `subagents`, right after `shells`, is that Claude's subagents, newest first by `started`, at most 64, `[{"id","type","description","started","state","ended","run_in_background","row"}]`, `[]` with none (also when `transcript_path` is `null`): every running one, every `"background"` one, and those that ended in the last 10 minutes. A subagent with no end whose agent file was last written before its Claude started (cut off when an earlier Claude of that conversation died) is not running and is left out. Each comes from `<sessionId>/subagents/` beside the transcript: `agent-<agentId>.meta.json` (`agentType`, `description`, `toolUseId`; a subagent whose meta is missing, unreadable or has no `toolUseId` is left out) and `agent-<agentId>.jsonl`. `id` is the `agentId`, `type` its `agentType` (`""` without one), `description` its meta `description`, cut like `command` (as `agent_description` in `shells`). `started` is the `timestamp` of the agent file's first line (epoch seconds), else that file's birth time (macOS), else its last write. `state` is `"done"` or `"failed"` once the agent ended, else `"running"`; an ended one (done, failed, or its meta says finished or stopped) that still owns a live shell, one listed in the same row's `shells` with `agent` equal to its `id`, is `"background"` instead (from 1.218.0): Claude Code keeps such an agent on its panel while its `run_in_background` work runs. It keeps its `ended` (when its turn ended) and its place in the order, and is listed for as long as such a shell lives, whatever its age (the 24-hour, 10-minute and finished rules below do not drop it). A Monitor task its subagent started counts too (from 1.220.0): a monitor in `shells` whose `agent` is its `id` makes it `"background"` the same way. It ended when the main transcript has a line that ends it, or when its meta says `"finished":true` (Claude Code writes it when the agent ends; older versions never do) or `"stoppedByUser":true` (`"failed"` when no end line is seen). The line: the first complete one stamped from 10 s before the agent file's last write that is either the `tool_result` of its Agent call (`tool_use_id` equal to `toolUseId`; `"is_error":true` in that same result block, before or after its `tool_use_id`, is `"failed"`, else `"done"`; a `run_in_background` agent's own result, whose `toolUseResult.status` is `"async_launched"`, is its launch, not its end) or a `<task-notification>` naming it as `<task-id>` (the `queue-operation`, `attachment` and `user` lines Claude Code writes when a background agent ends; `<status>completed</status>` is `"done"`, any other status, `failed`, `killed` or `stopped`, is `"failed"`). With `"finished":true` and no such line, it is `"done"`. `ended`, right after `state` and only for `"done"`, `"failed"` and `"background"` (left out while `"running"`), is when it ended (epoch seconds): that line's `timestamp`, else the meta's last write. `run_in_background`, after `state` and `ended` (#792), says how its Agent call was launched: `true` when the call's input has `"run_in_background":true` or its `tool_result` line's `toolUseResult.status` is `"async_launched"` (a backgrounded agent, which `/tasks` lists), `false` for a call with neither (a blocking agent: `--view-agent` refuses it `not_listed`, it never shows in `/tasks`), left out when its `tool_use` is not found (unknown, never a guess; not `"background"`, which is the `state` above). It is read from the same window of the main transcript as the end line, and for a running agent launched before that window from one 256 KB read at the place 10 s before its `started` (the same binary search), within the same 16 MB budget; `--view-agent` reads the same value, so the row and its refusal agree. `row` is the agent's 0-based position on Claude Code's agent panel (the rows under `⏺ main`, read in the same screen pass as `agents`' screen count), found by launch order and type: each panel row is `<glyph> <agentType>  <activity>` (no description), in launch order, and the panel can also show agents that just ended. The running ones (`"background"` ones count as running here: the panel shows them), ordered by their first line's `timestamp` (to the millisecond), get rows 0, 1, … when their types are the panel's in order; else, when the panel's types match a contiguous run of the listed ones (running and just ended, in that order) at exactly one place and every running one is in it, those get the rows. Otherwise every `row` is `null`, as it is with no panel or no screen (dch-lite, `DCH_NO_DETECT=1`) for every agent whose type occurs twice among those started in the same millisecond, and when the panel is too long for dch's 4 KB panel copy (very wide rows): `null` whenever the row is not unambiguous, never a guess. Every agent file is stat'ed (a session keeps hundreds; once per call, shared with `shells`' owner search), but the directory itself is listed only when it changed (#771): its `agent-*.jsonl` names are kept in `.subdirs` in the socket dir, keyed on the directory's device, inode, mtime and ctime (adding, removing or renaming a file changes them; appending to one, as a resumed subagent does, does not, which is why every file is still stat'ed, so the output is the same as a full scan's). A directory changed in the last 2 seconds is not kept. The file holds only the directories the last `--ls-json` read (at most 8 MB and 262144 names, a directory past that is listed every call), is rewritten (temp file and rename) only when one of them changed or went away, and is used only as a regular file of yours, not a symlink; one that does not parse is ignored whole. Only the metas of those files written in the last 24 hours are read, so a running subagent silent for longer is not listed; one whose meta says it finished more than 10 minutes ago is dropped unread further. Reads are bounded: the directory once, those agents' metas and the start of their first lines (16 MB in all per call, past it `started` falls back to the file times), and one window of the main transcript for all of them: a binary search by line `timestamp` to 10 s before the oldest one's last write but no earlier than 11 minutes ago, then at most the last 4 MB. An agent with no end in that window and no `"finished"` (Claude Code does not always write it) whose last write lies before the window (written over 11 minutes ago, or more than 4 MB from the main transcript's end, the cap) gets a second look within the same 16 MB budget, newest last write first: from 512 KB before the place 10 s before its last write (found by the same binary search), where its end line lands within seconds however busy the main transcript was then, forward in 1 MB steps until its end line, or up to about 256 KB past 10 s after its last write but at least 1 MB on (an end 15 s after it) and at most 4 MB; what is read is kept and serves the next, older, agents: it is extended back to such an agent's start when that is at most 1 MB away, so a dense stretch costs about the bytes it spans and a quiet one about 1 MB per agent, whatever is written after the end line. A read starts only under the budget, so the last one ends at most 1 MB past it. Past the budget, or with the end line further on, it reads as `"running"` until its file is a day old. Left out when `claude_session_id` is `null`, and for `--remote` rows. | 0 |
| `--ls-json [--remote] --follow` | The `--ls-json` array (with `--remote`, its remote rows too), then the whole array again, one line, each time it changes; nothing while it does not. See [Following the list](#following-the-list). Runs until SIGINT, SIGTERM or the reader closes the pipe; a stdout closed from the start (`>&-`) exits 0 at once. | 0 stopped / reader closed, 1 out of memory, 2 bad usage |
| `--path-use --json [--timeout <ms>] <folder>...` | Which sessions still use each of 1 to 64 folders (#944). Read only: it writes no file and starts no process. One JSON array, in the order given: `{"path","use","by","conversations","conversations_total","complete"}`. `use` is `live` (a live session uses it), `revivable` (only an ended session that `--revive` could still start again), `resumable` (#946: no such session, but `claude --resume` or `codex resume` could go on with a conversation that worked there, see `conversations`), `unknown` (no such trace, but something could not be read), `listed` (#945: everything was read, and it stands only in what sessions were shown, such as a list of folders a tool printed) or `none_seen` (no trace found). `use` is the first of these that fits. `complete` is `false` when a conversation does not surely say where it worked first and last (a line there is cut or damaged, or it moved while it was read), when a transcript, a folder of subagents or of projects, an agent's home folder, a record or the process list could not be read, a Codex rollout that does not say which thread started it or where it worked names the folder, a Claude conversation holds messages but not the folder it worked in, or the time ran out (`--timeout`, 60000 ms by default): then `by` holds what was found by then, and `use` is never `listed` or `none_seen`. Each entry of `by` is one session and one way: `{"name","id","session","how","agent","last"}`, `session` `live` or `revivable`, `how` `cwd` (its current folder), `shell` (a background shell or monitor it owns runs there), `process` (another process below it does), `named` or `listed`: a transcript of its Claude or Codex, or of any subagent of theirs, however old, holds the folder or a path in it. `named`: in what somebody did or said, that is a tool call's input, a prompt, the text of the person or the agent, a line's own folder. `listed`: only in other text, that is what a shell command, a file read or a search printed, an edit's own copy, a hook's output, an attached file's text, a copy of a request. Any other tool's result of a Claude is `named`: it may hold an answer, a refusal or a message; a Codex's outputs are all `listed`, but for the person's answers. What dch does not know, or cannot read as JSON, is `named`. A session that names a folder has no `listed` entry for it, and one that only lists it does not make it `live` or `revivable`. `id` is the conversation, left out when not known; `agent` the subagent, when it is one's; `last`, only for `named` and `listed`, the time in epoch seconds of the newest line that names (lists) it, left out when that line has no time. `conversations` (#946) are the conversations that worked in the folder and that no session in its `by` stands for: of a `claude` or `codex` started without dch, of a session whose record is gone or cannot be revived, from before a `/clear`, or of an ended session that worked there before the folder was made again. At most the 20 newest, newest first, each `{"agent","id","cwd","last"}`: `agent` `claude` or `codex`, `cwd` the folder it worked in, `last` the time in epoch seconds of its newest line (its file's, when that has none). `conversations_total` counts them all; `use` goes by it. One is there when its first or its last working folder is the folder or lies in it, however old it is; not when it only names the folder, or worked there only in between. Looked through are `~/.claude`, `$CLAUDE_CONFIG_DIR`, `~/.codex`, `$CODEX_HOME` and every home a record or a live session of dch names, archived Codex rollouts too; a subagent's transcript, or a file with no message in it, is no conversation. A path is known in its given and its real form, with `/tmp` for `/private/tmp` and `/var` for `/private/var`, as `~/` and `$HOME/`, JSON-escaped, with `//` or `/./` for a `/`, and with a quote beside a `/`; `/tmp/x-2` or `/tmp/x.old` is not `/tmp/x`. A folder that is not there is still answered. For an ended session, a transcript last written more than 60 s before the folder was made is not read: one that named the folder before it was made, or before it was removed and made again, is missed. A live session's are always read. A trace is not proof of need, and `listed` and `none_seen` are no promise: a folder an agent saw only in output and then used through a variable, a relative path or a pipe is `listed`. Not seen: text a session holds only in memory; a path built from parts, with `..` in it, percent-encoded (`a%20dir`), or in other letter case or Unicode form (NFC, NFD) than the folder's; what a conversation no session holds did in or said of a folder it did not work in; agents of other homes, and any other program outside dch; tool results saved to files of their own; processes that left the session's tree. | 0, also when cut by the time limit; 2 no `--json`, no folder, more than 64, a relative one or `/` |
| `--perf-log [--json]` | The slow-operation log (#894): every operation of a few hot paths that took 20 ms or more, newest first, from every ring in the socket dir. Masters log `attach` (the attach handshake), `replay` (the screen replay, `bytes` its size) and `cmd` (the control round trip `--ls-json` makes per row); clients log `ls_json` (the whole call, exec to done), `ls_row` (one row's build), `say`, `xray` and its `xray_tasks`, `xray_questions`, `xray_schedules`, `xray_memory`, `xray_answer`, `xray_query`, `xray_chapter`, `xray_clear` one-shots (exec to done, `bytes` the transcript bytes read) and `xray_follow` (exec to its first snapshot). Each session's records are in `<sock>.perf`, a fixed ring of the last 256 (12 KB, mode 0600, removed with the session); records with no session (`--ls-json`, a `--say` to several, an ended session's X-ray) in one ring per op, `<sock dir>/.<op>.perf` (`.ls_json.perf`, `.say.perf`, …), so a frequent op never pushes out a rare one. Under 20 ms nothing is written: the cost is one clock read. Plain: `time op ms bytes session` per line; `--json`: `[{"session","ts","op","ms","bytes"}]`, `session` `null` for the machine-wide ring, `ts` epoch milliseconds, `ms` to 0.1 ms, `bytes` `0` for an op with no byte count. | 0 |
| `--restart <n>` \| `--restart --all` `[--include-agents [--model <m>] [--effort <e>]] [-f] [--json]` | Re-exec the session's master onto the current `dch` binary, in place — the program inside keeps running (see [Upgrading a live session](#upgrading-a-live-session)). `--all` restarts only sessions whose `version` differs from this binary's; `-f` restarts all of them. A master on a *newer* dch is never moved down without `-f`: `--all` skips it (`newer`; stderr note in text mode, and when other sessions were restarted a final stdout line `skipped: N session(s) on a newer dch; -f moves them down`) and so does `--include-agents`, `<n>` is refused (exit 1). With `--include-agents`, it then restarts the stale Claude Code agents of those sessions, and every stale `--no-daemon` Codex (its binary changed since it started; resumed `codex resume <id> -C <cwd> <resume message>`; a daemon-attached or `--remote` one is skipped, `codex_daemon`; see [Codex agents](#codex-agents)) — the agent as the session's command; one typed into its shell is skipped (`in_shell`); every session with `--all`, only `<n>` otherwise; `-f` forces current agents too (see [Restarting Claude Code agents](#restarting-claude-code-agents)). Without the flag no agent is touched, `--all` included. `--include-agents` without `--restart` is a usage error. `--codex-drop-provider` and `--codex-config K=V` change a Codex's `codex resume` argv (see [Codex provider](#codex-provider)); without `--include-agents` they are a usage error, exit 2. `--model <m>` and `--effort <e>` are launch flags for the restarted Claudes, without `--effort` the last one is kept (see [Model and effort](#model-and-effort)); they do not change which agents are restarted: an up to date one needs `-f`. Without `--include-agents` they are a usage error, exit 2. `--json`: stdout is NDJSON, the master pass included, with or without `--include-agents` (see [Machine-readable output](#machine-readable-output)). | 0 ok, 1 failed / master too old / an agent restart failed |
| `--respawn <n> [-- cmd...]` | Arm a one-shot respawn: when the session's program next exits, the master keeps the session (same socket, pty size, attached clients) and starts `cmd` in its place. No `cmd` arms a *hold*: the session stays up childless until a second `--respawn <n> -- cmd` starts one, or until `DCH_HOLD_MS` (default 120000) ends it. An arm that nothing consumes expires after `DCH_RESPAWN_TTL_MS` (default 300000); both are read from the master's environment. `--restart` refuses while a respawn is armed or held. | 0 ok, 1 no session / refused / master too old |
| `--passive <n> --pid <pid>` | Mark the client attached to the session from process `<pid>` passive (the master finds it by the pid the kernel recorded for its connection). A passive client still gets all output, and its input still goes in except its focus reports (`ESC [ I` / `ESC [ O`, dropped by the master: focus, like size, is the session's), but it never sets the session's size (no resize, no focus-in resize), counts in `--ls-json`'s `passive_clients`, not `clients`, and does not make the session busy: plain `dch --` joins a session whose only clients are passive instead of starting `<name>-2`. `dch -a <n> --passive` (with `-E`, `--scrollback` as usual) attaches passive from the start. A `--restart` keeps the mark. Local attaches only: a remote attach (`host:name`) attaches active. | 0 ok, 1 no session, no attached client with that pid, or a master too old to know it |
| `--active <n> --pid <pid>` | Undo `--passive`: the client counts and makes the session busy again, and follows the focus rules again. It does not take the size at once: its next focus-in or window resize does (see [The focused client sets the size](#the-focused-client-sets-the-size)). | 0 ok, 1 as for `--passive` |
| `--respawn <n> --cancel` | Drop a pending arm. On a held (childless) session it ends the session. | 0 ok, 1 no session |
| `--cmd <n>` | Print `{"pid","state","argv","exit_code","exit_signal","tail"}`: the child's pid (`null` while held), `state` `running`, `armed` or `held`, the argv it was started with, the exit status of a child reaped under an arm (`null` otherwise), and `tail`, the last 8 KB the child wrote since the arm, raw. | 0 ok, 1 no session / master too old |
| `--history [--json]` | List the sessions that ended, newest first, one line each: `name (alias)  when  end  cwd  $ argv  [claude <name> <session id>]`. `end` is `exit N`, `signal N`, `signal N from <pid> <command>` (the master itself got SIGTERM or SIGINT from that process: its command line made printable, cut at 120 bytes; `signal N from <pid>` when it was already gone), `killed` (`dch -k`), `stopped` (`dch --stop`) or `vanished` (the master died without a word: SIGKILL, power loss). Only the records of the current socket dir are listed. A pinned record (`--pin`) ends its line with `  [pinned]`, one a new session under its name moved aside with `  [record <name>.<ended>]`. `--json` prints the stored records as an array, a pinned one with `"pinned":true` added (absent otherwise), every one with `"file"`, its record file without `.json` (`work`, or `work.<ended>` for a moved one), the exact handle for `--pin`/`--unpin`/`--forget <file>.json` (see [Bringing sessions back](#bringing-sessions-back)). With `--remote`, after the local records (unchanged, byte for byte) come the remote hosts' (see [Remote hosts](#remote-hosts)): text lines as `host:name ...`, ending `  [stale]` for a host's cached answer; JSON records as the host sent them plus `"host"` and `"stale"`. | 0 |
| `--revive <n> [--as <new>] [--no-message] [--model <m>] [--effort <e>] [--env K=V]... [--unset K]...` \| `--revive --all [--no-message] [--model <m>] [--effort <e>] [--env K=V]... [--unset K]...` | Start ended sessions again: in their cwd, with their argv, with the Claude Code agent in them resumed via `--resume <id>` and told to carry on (see [Bringing sessions back](#bringing-sessions-back)). `--codex-drop-provider` and `--codex-config K=V` change a Codex's `codex resume` argv, every Codex `--all` revives included (see [Codex provider](#codex-provider)). `--model <m>` and `--effort <e>` are launch flags for the resumed Claude, every one with `--all`; without `--effort` the last one is kept (see [Model and effort](#model-and-effort)). `--no-message`: resumed only, no message typed (`ok`, the line says it was not sent). `--env` (as `--spawn`'s: max 32, first `=` splits, `K=` sets it empty) and `--unset K` (a bare name, max 32; removed, not emptied) apply to every session the revive starts, after the login shell's environment, so they win over your rc files; `DCH_SESSION`, `DCH_SOCKET_DIR`, `XDG_RUNTIME_DIR` and the `TERM` default stay dch's (so a session's own dch calls find its socket; `--spawn --env` likewise). Local only: with a remote name or `--host`, exit 2, nothing sent. `<n>` revives its newest ended record, whatever its end — never a live session's; `<file>.json` (or the bare file `--history` prints, `[record <file>]`) exactly that record file; a live `<n>` is refused unless `--as <new>` names another session. `--all` revives every session that died — anything but `exit 0`, `killed` and `stopped` — within the last 3 days after running at least 5 minutes, and gives one whose name is now taken the first free `<n>-2`, `<n>-3`, …. Older or shorter-lived sessions stay in `--history` and revive by name. Never two Claudes on one conversation: a record whose Claude id a live Claude already runs is skipped by `--all` and refused by name (`live_sid`, naming the holder), and of two records carrying one id `--all` revives only the newest (`dup_sid`). One line per session. `--json`: stdout is NDJSON, each result carrying `"as"`, the name it came back under (see [Machine-readable output](#machine-readable-output)). | 0 ok (skips included), 1 no history / ambiguous / name live / id live / a revive or resume failed |
| `--pin <n>... [--json]` \| `--unpin <n>... [--json]` | Pin a session's history record so the 30-day prune never takes it, or unpin it (see [Bringing sessions back](#bringing-sessions-back)). `--pin` needs a record for the name, live or ended (`<n>: failed — …`, `not_found`, otherwise), and pins every record of the name; pinning a pinned one is `ok`. `--unpin` unpins every record of the name and is `ok` with or without a pin, but `not_found` when there is no record (nor a stray pin) to act on. An argument ending in `.json` names exactly one record file instead, never a name: `--pin work.json` pins the primary `work.json` only, `--pin work.<ended>.json` only that moved record. One that is also a session's name (sessions `a` and `a.json`: `a.json` would be both) is refused, `ambiguous`, nothing touched: `a.json.json` names session `a.json`'s record. A bare argument also matches a record file exactly as given, so the `[record <file>]` that `--history` prints works for a long name's moved record (which the name shortening would hash again). One line per name: `<n>: pinned`, `<n>: unpinned` or `<n>: failed — <why>`. `-f` is a usage error. | 0 nothing failed, 1 usage error / a name failed |
| `--group-set <n> <group> [--json]` \| `--group-set <n> --auto [--json]` | Set a session's group by hand (#714): the picker shows it on that group's tab and `--ls-json` says it in `group`, ahead of every group's regex; `--auto` drops it, so the regexes decide again. `<group>` is matched to the config's `group` lines ignoring case, and the config's spelling is stored (with no `group` line, the one group is Sidekicks). The session is one running or with a history record; the assignment is kept beside its record, keyed by the session's name as a pin is, so it survives `--stop`, `--revive` (`--as` moves it) and restarts; `--forget` drops it, and so does the 30-day prune that removes the name's last record (a pinned name's records are never pruned, nor a live session's record while it has a group). A group later deleted from the config is kept: the pattern applies until a group of that name is back. Text: `<n>: group <Group>`, `<n>: group auto (by pattern)` or `<n>: failed — <why>`. `--json`: one line, `{"name","group","result","reason"}`: `group` the stored group (`null` for `--auto` and on failure), `result` `ok` or `failed`, `reason` `""`, `no_session` (no session running and no record of that name), `no_group` (no config group of that name; nothing stored) or `io_error`. | 0 ok, 1 failed, 2 usage error |
| `--group-rename <old> <new> [--json]` | Rename a group everywhere (#716): the config's `group = <old> = …` line and any `group_color = <old> = …` lines get `<new>` as their name (the rest of each line, and every other line, byte-identical; the file is rewritten by a temp file renamed over it, as `dch --config` does), and every `<name>.group` file whose value is `<old>` (ignoring case, history records of ended sessions too) is rewritten to `<new>`, each atomically. `<old>` is matched to the config's `group` lines ignoring case; renaming only the case of a group is allowed. Order: the config first, the `.group` files after, so a `.group` that fails to move leaves the files already moved resolving by the new config name (only the failed one and those after it keep `<old>`, which no config group has any more, so the pattern applies to them until they are renamed by hand with `--group-set`). Text: `<old>: renamed to <new> (N moved)` or `<old>: failed — <why>`. `--json`: one line, `{"old","new","moved","result","reason"}`: `moved` the `.group` files rewritten, `result` `ok` or `failed`, `reason` `""`, `bad_name` (`<new>` empty, over 32 bytes, with `=` or a newline, or Sessions or History), `no_group` (no config `group` line named `<old>`; the built-in Sidekicks default has none), `exists` (`<new>` is another group) or `io_error`. | 0 ok, 1 failed, 2 usage error |
| `--host <h> --group-rename <old> <new> --json` | Rename a group of the Prosper on host `<h>` (#975), over ctl. That Prosper changes its own list; its answer is printed as it comes: `{"old","new","moved","result":"ok\|failed","reason"}`. `--json` is required and last. A group is no session, so `<h>:<old>` is not a form of this. Needs `ctl-groups` in the host's `ops`: a Prosper that has it, never `dch serve`. Without `--host` the verb is the local one above. | 0 renamed, 1 failed or refused here, 2 usage error; also 4, 6, 7 |
| `--host <h> --group-edit <name> --add\|--delete\|--pattern <regex>\|--color <#rrggbb\|none> --json` | Add or delete a group of the Prosper on host `<h>`, or set its pattern or colour (#975): one change per call, over ctl, as above. `<regex>` is sent as it is: it may be `""` or start with `-`. Answer: `{"name","edit":"add\|pattern\|color\|delete","result":"ok\|failed","reason"}`. Reasons of both verbs: `bad_name`, `no_group`, `exists`, `full`, `bad_pattern`, `bad_color`, `io_error`. Refused here, nothing sent: a name that is not 1 to 32 bytes of UTF-8, starts with `-` or has `=` or a control or text-direction character; a regex over 512 bytes, not UTF-8 or with such a character; any other colour. Without `--host` it is refused: the groups here are the config's `group` lines. | 0 changed, 1 failed or refused here, 2 without `--host`; also 4, 6, 7 |
| `--forget <n>... [-f] [--json]` \| `--forget --all [--json]` | Delete history records of the current socket dir, matched by name as `--revive` matches them (every record that matches); `<file>.json` (`work.json`, `work.<ended>.json`) deletes exactly that one record file; one that is also a session's name is refused, `ambiguous`, as for `--pin`. Never a live session's (`live`: its master would write it back; `-f` does not change that); a pinned one only with `-f`, which removes its pin too (`pinned` otherwise); `not_found` when no record matches. One line per record: `<n>: forgotten` or `<n>: failed — <why>`. `--all` deletes every record that is neither live nor pinned and skips the rest: one `<n>: forgotten` per record deleted, then `forgot N (K pinned, L live kept)`; `-f` with `--all` is a usage error (it never removes a pin). | 0 nothing failed (skips included), 1 usage error / a name failed |
| `--say <n>...` \| `--say --all`, then `--say-stdin --json < text` | `--say` with its text from stdin (1.320.0), so that `ps` never shows it: no process dch starts has it in its command line, here or on another host. The two flags come in any order, with no `--` and no text after it (both texts, or no `--json`: exit 2, nothing typed). dch reads the text to its end and checks it before it touches any session, by the rules of `--spawn --say-stdin`: UTF-8, 1 to 262144 bytes, no NUL, not blank, no bare `/` or `!`, one line end at the end cut off; otherwise exit 1. Then all is as in the row below: the same typing, results, lines and exit status. |
| `--say <n>... [--json] -- <text...>` \| `--say --all [--json] -- <text...>` | Type one message into the Claude Code running in each session — as its command or typed into its shell — and submit it, idle or busy: a busy Claude (or one running a background shell) queues the message, just as Enter does when you type it yourself, and takes it once its turn ends; one with messages already queued queues it after them. Typed only when the screen shows its empty composer (its placeholder, also the "Press up to edit queued messages" one), never over a prompt or dialog (the Enter would answer it) or an unsent draft, never waiting for either. Text is the words after the required `--` joined with spaces. A text starting with `/` and holding no control characters is typed as keys, not pasted (Claude Code opens its slash menu only on typed keys): `dch --say <n> --json -- /model <model>` switches a live Claude's model. A text starting with `!` is typed as keys the same way: Claude Code's bash mode opens and the command runs, its output landing in the conversation (`dch --say <n> -- '! git status'`); a composer already in bash mode reads as a `draft`, never typed into, and a take-back leaves bash mode with a Backspace. `--say --all` with a `/` or `!` text, blanks before it or not, is a usage error, exit 1, nothing typed, and so is a bare `!` or `/` (nothing after it but spaces) to any session. A `!` text that fails `not_submitted` or `not_typed` is taken back out of the composer (Ctrl-U, then the Backspace), bash mode left, so the next Enter there runs nothing; the `detail` then says `taken back out` (when the take-back stops early, because the composer holds something that is no start of ours, a dialog is over it or time ran out, the `detail` says it may be left there in bash mode and to clear it before pressing Enter). Only text that is still a start of ours is removed, never anything else in the composer. Sessions are typed into concurrently; Enter is pressed again while the text still sits in the composer, never once a dialog is up; text that left the composer — submitted, or shown queued above it — is `sent`. One result per session as it finishes: `<n>: sent`, `<n>: skipped — <why>` (`not_claude` under `--all`, `self` = `$DCH_SESSION`, `prompt`, `draft`, `no_screen` — always on dch-lite) or `<n>: failed — <why>` (`no_session`, `not_submitted`, `not_typed`, `old_master`, `interrupted`, `withdrawn`, `draft_left`, `not_foreground` — Claude is not in front, as `claude_foreground` defines it: suspended, in the background or under a wrapper that does not read the keyboard, nothing typed). A first SIGINT, SIGTERM or SIGHUP stops every session at a safe point: once it is handled nothing more is typed and no Enter is pressed; text already in the composer is taken back out one Ctrl-U at a time (Claude Code's Ctrl-U kills one wrapped row), the screen re-read after each; each session not yet `sent` fails with one of the last three; a second signal exits at once (`--run` and `--revive` do the same). A paste still painting is waited for first (up to `DCH_AGENT_LAND_MS`, 30 s). Limit: an Enter sent before the signal that Claude takes only after it sends the text, which is then reported `withdrawn`; likewise a `!` text read as `not_submitted` whose Enter takes right after is reported `taken back … nothing run` though it ran. `--json` prints one `{"name","result":"ok\|skipped\|failed","reason","detail"}` object per line instead. **Codex** (a session whose agent is a Codex: the agent nearest the session's program; a tie, Claude, as `--ls-json`'s `agent`) gets the same gate, results and codes: typed only when the screen shows the main composer's empty placeholder `Ask Codex to do anything` (the side conversation's `Ask a follow-up question` reads `no_screen`: its text would go to a side thread), never over an approval, form or startup dialog (`prompt`, no key sent) or a draft (`draft`). Every text is pasted, `/` and `!` ones too: a pasted `/command` still runs as one, a pasted `!` opens no shell mode, so it goes to Codex as a message. Then, as a later push, Tab, busy or idle: in a running turn Tab queues the message for its end, as Claude's Enter does (Enter would steer the turn), and on an idle composer it submits as Enter does; so a turn whose busy row is hidden while its answer streams still gets a queued message. A `/command` gets Enter: the slash popup takes Tab. A long paste Codex collapses into `[Pasted Content N chars]` counts as landed. Nothing ever sends Ctrl-C or Esc to Codex (one Ctrl-C quits an idle one). `reason` keeps its names (`not_claude` means neither Claude Code nor Codex runs there). | 0 nothing failed (skips included), 1 usage error / a session failed |
| `--view-agent <n> <id\|main> [--json]` | Switch the main view of the Claude Code in session `<n>` to its subagent `<id>` (an `id` from `--ls-json`'s `subagents`), or back to `main`, by driving Claude Code's `/tasks` dialog (`main`, and an agent `--ls-json` reads `"background"`: the agents panel under the composer). Gated like `--say`: Claude Code must run in the session, as its command or typed into its shell (else `not_claude`); `/tasks` is typed only over an empty composer (else `prompt_not_empty`, no key sent), never over a prompt (`prompt`), and with no screen detection — dch-lite, `DCH_NO_DETECT` — it is `no_screen`; a busy turn (the session's Claude Code status `busy` unless the status rows right above its composer (from the last unindented row over the composer's top rule down, queued messages skipped, so a spinner's todo list counts with it; the whole screen when no composer shows) prove its turn idle, and, with main the view, the mode row under the composer does not offer `esc to interrupt`: no spinner row, indented or not, timer or not, and none of the rows drawn in its place while a turn waits on the API (`esc to interrupt`, `waiting for API response`, `will retry in`, `next try in`, `retrying in`, `no response from the API`); a record that reads `busy` only because a background agent runs, the turn idle, is not busy) is switched on the verified version, **2.1.332** (#831): there `/tasks` replaces the composer as the bottom block, so its `Esc to close` hints row must be the last text on screen (a restored pane's never is), or, once the turn has ended under the open dialog, be followed only by the idle footer (at most one status line, then the mode row, `⏵⏵ auto mode on …`, and what 2.1.332 paints under it; a full rule after that mode row starts another block, so a list block and a mode-row line streamed above a real pane are not the footer) and every key is sent only after re-reading that block; on any other version it is `busy`, no key sent, because there the dialog keeps the composer and cannot be told from streamed output; on a Claude Code version other than the one the keys were verified on, **2.1.332** (`VA_VERIFIED` in dch.c), or one the transcript does not name, it is `unverified` (#832), no key sent, so dch never opens a list it could not close; `self`, `no_session`, `old_master`, `not_foreground`, `not_submitted`, `not_typed` and `interrupted` keep their `--say` meanings. Before any key the id is looked up in the session's subagents: one that is missing, ended with no running shell, or failed (with or without one), or a blocking one that never shows in `/tasks` (its `--ls-json` `subagents` row has `"run_in_background":false`, #792), is `not_listed`. The dialog counts only when `/tasks` opened it: its `▔` rule (the pane it sits in; `─` before 2.1.332) and `Background` title sit below the last such title the screen showed before `/tasks` was typed (output only scrolls up, so the same shape in a tool's output or a quoted file is never the dialog, nor its leftover rows the list), and its `Esc to close` hints row (also when a narrow pane wraps it across a line end at a word boundary, `Esc to` / `close` or `Esc` / `to close`; the continuation line belongs to the hints row) follows the list, with no composer on screen (an idle turn's dialog hides it; output streamed in after `/tasks` sits above a live one); else `timeout` (no dialog seen) and no key. Then one key at a time, the screen re-read after each: the row under the `Background agents` heading (2.1.322: `Local agents (N)`; rows of other sections, such as `Completed` or the `Earlier in this session (N)` row, never match) whose label is the agent's description (a label cut with `…` matches as a prefix; none `not_listed`, two or more `ambiguous`) is reached with Down/Up, each press verified, and `f` switches the view and closes the dialog: `switched`. (Enter only opens a detail pane.) When `/tasks` opens straight into one task's detail pane (the same frame, titled with the task's description, its hints row ending `Esc to close`), `f` if it is the target, else Space closes it (`not_listed`). `main` (#871): 2.1.332's `/tasks` lists no `main` row, so `/tasks` is not typed; the agents panel under the composer is driven instead, one key at a time with the screen re-read after each: Down until the focus leaves the composer (either the footer step, `enter to view tasks`, seen when shells are listed, then Down again, or straight to the rows), the rows' focus read from the `❯` cursor row, Up/Down to the `main` row with each press verified to move one row, Enter, then Up back until `↓ to manage` shows (the panel gone with `/tasks to see subagents` counts as back). Never Esc (it stops a viewed agent), Ctrl-C or `x`, and never Up while the composer has focus (it recalls history). An agent whose turn ended (not failed) while a shell it started still runs (`--ls-json` `"background"`, launched in the background; #889) is not in `/tasks`, which lists only its shells, so it is reached the same way through the panel, where 2.1.332 lists it as `<type>  waiting on N shell(s) · <description> · since <time>`: on an idle or a busy turn alike (#890: a busy main's mode row adds `esc to interrupt`, gone while the footer is focused; no key reaches the turn) but only on the verified version (else `unverified`), its row found before any key by the text after `waiting on N shell(s) · ` (cut with `…` at the pane's width: a prefix of the description; none `not_listed`, two or more `ambiguous`), then Down to the footer and the rows, Down/Up to its row, Enter, verified by its row's `⏺` and the `Message @…` composer, then Up back to `↓ to manage`; already its view: `switched`, no key. `main` from that view takes the panel path above. `already_main` (exit 0) is read from the view itself, no key sent: a bare composer rule or the session title, and no `Message @…` placeholder. A refusal is `timeout` with a `detail` ending `; focus back on the composer` or `; the focus may not be on the composer`. **Close rule** (agent targets, after every refusal once `/tasks` was typed, `no /tasks dialog seen` and `the dialog stayed open after f` included, or a `timeout`): the rows are re-read right before the key; a list led by a `main` row has the focus moved there (Up, verified) and `f` takes it, so the view is then main and the `detail` says `view moved to main`; otherwise Esc closes the list; Space closes a detail pane, re-read after it (still open: `; dialog_open` is appended to the `detail`); no key at all when the screen is not the dialog. Busy, before any `f`, a screen the busy rule reads as no dialog (two status lines over the mode row as the turn ends; a list block streamed above the real dialog) is re-read once by the idle rule, when no composer shows (so a dialog is open), the last text is a hints row ending `Esc to close` or a mode row, and no prompt shows (as `--say` reads one: a mode row may be painted under a permission prompt), and its Esc or Space closes the real dialog; any other last text (text under the dialog, a prompt) gets no key, the dialog left open. Ctrl-C and `x` are never sent, and neither is Esc while row 0 is `main`: outside the dialog Esc stops a viewed running agent. Esc is sent only on the verified version (**2.1.332**), which is also the only one `/tasks` is typed on (else `unverified` above); should the close still meet another one, the Esc is skipped, the dialog left open, and the `detail` ends `dialog_open (Esc not verified on <ver>)`. Bump `VA_VERIFIED` only after `python3 tests/claude_tasks_contract.py [bundle]` prints ok for every check on the new bundle (it reads the newest `/opt/homebrew/Caskroom/claude-code*/*/claude` as data; SKIP, exit 0, with none; not run in CI). A refusal prints `dch: <n>: <what> (<code>)` on stderr; `--json` prints `{"name","result":"switched\|already_main\|refused","reason","detail"}`. A `timeout` (no dialog seen, a key that did not move the focus as expected, the dialog still open after `f`) names the last state seen. Limits: rows are matched by label (edge blanks trimmed; the description must be followed by 3+ blanks and the facts, or the row's end, so `Fix` does not match the row `Fix   the bug`), so two agents with one description are `ambiguous`, and so are `Fix` and `Fix   the bug` when the pane is too narrow for the facts (a row that is also another known agent's whole description is never taken for the shorter one: refused); the view switch is read as the dialog closing after `f`, then confirmed by the composer rule's label (as `--ls-json`'s `viewing`): a view that shows another agent or main is `timeout` (#836, the `detail` names it; a decoy pane drawn under the real one cannot turn the answer into `switched`), no label to read (no composer) is not refused; a `Background` title under a rule after the list's hints row is ignored; a dialog tall enough to scroll the screen so its title lands at or above such an earlier title is not seen (`timeout`, left open, no key). **Time cap and signals** (#793): the whole verb ends within 12 s of its start (`DCH_VIEW_TOTAL_MS`, in ms, overrides it; tests use it). Navigation (typing `/tasks`, the dialog wait, each verified key) stops 3 s before the cap; the close rule then runs once in what is left, its waits cut at the cap, and the answer is `refused` `timeout` with a `detail` that names the cap (`the 12 s cap was reached (<the last state seen>); <close outcome>`). The first SIGINT, SIGTERM or SIGHUP during the drive sends no more navigation keys; the close rule still runs, its keys let through, within at most 3 s and never past the cap, and the answer is `refused` `interrupted` with the close outcome in `detail` (`the dialog is closed`, `view moved to main`, `dialog_open …`). A second signal exits at once. A caller that bounds the verb should allow a few seconds above 12 s (e.g. 15 s), and to stop it early send SIGTERM and wait about 4 s before SIGKILL: a SIGKILL mid-drive can leave `/tasks` open on the session's screen. | 0 switched or already_main, 1 refused or usage error |
| `--stop <n>... [--json]` \| `--stop --all [--json]` | End sessions so `--revive` can bring them back. A session whose Claude Code is live — its command, or typed into its shell — is paused first, the way `--include-agents` pauses it: a pause message (`DCH_PAUSE_MSG` replaces it) and a wait until Claude is provably idle (`DCH_AGENT_TIMEOUT_MS`, 600000). Claude as the session's command then gets `/exit` through the same composer gate, its resume id read from the exit line (else from its session record). Claude typed into the shell never gets `/exit` — the shell would run whatever followed `claude` on its line (`claude && git push`, a loop): its resume id is read from its session record, and the session's end hangs up the shell and Claude together. Then the session ends. Claude's session record is looked up in the sessions dir of Claude's own `CLAUDE_CONFIG_DIR` (else its `HOME`), read from the process, so a Claude run as `CLAUDE_CONFIG_DIR=~/.claude-work claude` is found from any env; the history record, `--say` and `--include-agents` look it up the same way. A live interactive Codex (when it is the agent nearest the session's program; a tie, Claude, as `--ls-json`'s `agent`) is paused the same way and gets `/quit`, never Ctrl-C; its thread id comes from its `codex resume <id>` exit line, else its shell snapshot's — one that has none before the pause is left running untouched, `skipped` `no_thread` — and the record ends `stopped` with `"codex":{"thread_id","home"}`, so `--revive` resumes it; only a `--no-daemon` Codex is stopped, one attached to its daemon or started with `--remote` is left running, `skipped` `codex_daemon` (see [Codex agents](#codex-agents)). A session without a live Claude or Codex ends at once; one where a process plainly is an interactive Claude (`claude` as its argv[0]) but no record of it can be read is left running, `failed` `claude_unreadable` — ending it would hang Claude up unpaused, its id unknown. A non-interactive run — `claude -p`/`--print`, or a subcommand such as `claude mcp serve` or `claude update` — has no composer to pause and counts as no Claude. The record ends `stopped` and keeps the agent with that id (see [Bringing sessions back](#bringing-sessions-back)). Sessions are handled concurrently; one line per session as it finishes: `<n>: stopped (claude <name> <id>; revive with dch --revive <n>)` (`codex <id>` for a Codex, its thread id in `session_id`) — or, when the session kept no record (`DCH_NO_HISTORY`, a failed write), `<n>: stopped (no session record kept, so dch --revive cannot bring it back; resume by hand: claude --resume <id>)`, the same text in `--json`'s `detail`, `<n>: skipped — <why>` (`self` = `$DCH_SESSION`, `respawn_pending`, `no_screen` — a Claude session on dch-lite, `codex_daemon`, `no_thread`), `<n>: failed — <why>` (`no_session`, `old_master`, `claude_unreadable`, `not_foreground`, `prompt`, `draft`, `queued`, `not_typed`, `not_idle`, `exit_failed`, `claude_exited`, `codex_exited`, `agent_changed`, `end_failed`) or `<n>: interrupted — <why>`; once dch has read Claude's id, a line that is not `ok` carries it too. A failure leaves the session running and types a resume message into its Claude (`DCH_RESUME_MSG` replaces it); so does a first SIGINT/SIGTERM for every Claude not yet past `/exit` (a second one reports those past `/exit` as `interrupted` with their id and leaves their `.stopped` marker, so the record still ends `stopped`; a third exits at once). A master that stops answering after `/exit` keeps its marker too: `failed`, with the id, and the record ends `stopped` once the master runs again. Both lines end `if claude is still running, run dch --stop <n> again`: the marker stays until then. `--json`: stdout is NDJSON — `{"name","phase":"pausing\|exiting\|ending"}` as a session reaches each (no `exiting` for Claude typed into the shell), then one `{"name","result":"ok\|skipped\|failed\|interrupted","reason","detail","session_id"}` per session (`session_id` `""` when none). | 0 nothing failed (skips included), 1 usage error / a session failed or was interrupted |
| `--stop-shell <n> <id> [--json]` | End one of the session's Claude Bash tool shells or Monitor tasks, the one `--ls-json` lists in `shells` with that `id` (walked and matched the same way; a monitor listed with `"id":null` cannot be named, so it cannot be stopped this way): SIGTERM to the shell and every process below it (collected before any signal), up to 2 s for them to go, then SIGKILL to what is left, and to the shell's process group when it leads its own (never the Claude's, the program's or the caller's). The calling dch is never signalled, so the verb works from inside the shell it stops. Each pid is signalled only while its kernel start time is still the one read first, so a reused pid is never hit; the Claude, the session's program and anything outside the shell's tree are never signalled. `host:<n>` (or `--host`) goes over ctl. Prints `<n>: stopped <id>` or `<n>: failed — <why>` (`no_session`, `old_master`, `not_claude` — no live Claude there, `no_shell` — no such id now, `changed` — the shell's start time moved between listing and signalling, `survived` — a process of the tree was still there after the SIGKILL and a 1 s re-check). `--json`: one line, `{"name","id","result":"ok\|failed","reason"}`, `reason` `""` when ok. | 0 stopped, 1 failed, 2 usage error |
| `--read-file <n> <path> --json` | Print one text file that session `<n>` names, as one JSON object: `{"schema":1,"ok":true,"path":"<real path>","size":N,"mtime":N,"cut":false,"text":"..."}`. `<path>` is absolute, starts with `~/`, or is relative to the session's folder (its Claude's or Codex's, else its program's): 1 to 4096 bytes, no control character, no leading `-` (write `./-x`). One file per call, no wildcards, no folders. At most 1 MiB is read: of a larger file `text` is what comes before its last line end there (without one, up to its last whole character), `cut` is `true` and `size` the real size. Else `{"schema":1,"ok":false,"code":"...","message":"..."}`: `not_found`; `not_regular` (a folder, a pipe, a device, a file with a second hard link, anything under `/proc`, `/sys` or `/dev`); `not_text` (not UTF-8, or a NUL byte); `secret_name` (a name that often holds secrets, X-ray's list: `.env*`, `.ssh`, `.aws`, `*.pem`, `id_*`, `credentials`, `*history`, ...); `no_permission`; `no_session` (no such live session). The name rules hold for the path as given, for the real path behind links and for the file once it is open. One exception: files ending in `.md` in a `.claude` folder are shown. It is a guard for well-known names, no guarantee: a secret in a file with another name is shown, also in `~/.config` and `~/Library`. Changes nothing. `host:<n>` (or `--host`) goes over ctl | 0 a text, 1 any `"ok":false` or a usage error; `host:<n>` also 4, 6, 7 |
| `--tail <n> --shell <id>\|--agent <id> --json` | Print the end of what one of the session's Claude shells or Monitors wrote (`<id>` in `--ls-json`'s `shells`), or of a subagent's transcript (`<id>` in `subagents`), as the same JSON object as `--read-file`. dch finds the file itself; it takes no path. At most the last 64 KiB: with more before them `cut` is `true` and `text` starts after the first line end there (without one, at the first whole character). The last line may be unfinished. NUL and each byte that is no UTF-8 come as U+FFFD. **Escape sequences stay in** (`\u001b` in the JSON): who prints `text` to a terminal must strip them. Else `"ok":false` with `not_found` (the id is not in the list now, or the session has no Claude), `not_regular` (a link, a file with a second hard link, or another file than the shell's own), `no_permission` or `no_session`. One answer per call. Changes nothing. `host:<n>` (or `--host`) goes over ctl | 0 a text, 1 any `"ok":false` or a usage error; `host:<n>` also 4, 6, 7 |
| `--list-dirs [<path>] --json` | Print the names of the folders in one folder, as one JSON object: `{"schema":1,"ok":true,"path":"/Users/x/work","parent":"/Users/x","dirs":["a","b"],"more":false,"skipped":0}`. `<path>` starts with `/` or `~/`, or is `~`; without one it is the home folder (quote a `~` meant for another host, or your shell expands it here): 1 to 4096 bytes of UTF-8, no control or text-direction character. `path` is the real one, links resolved; `parent` the folder above it, `null` for `/`. `dirs`: sorted by bytes, at most 1000, cut after sorting. A link to a folder is listed like a folder; a broken one and one to a file are not. Names that start with a dot are left out (a `<path>` in such a folder works). `skipped` counts the folders left out because `<path>` could not name them: not UTF-8, or with a control or text-direction character. `more` is `true` when `dirs` is not all of them: over 1000, a folder of over 100000 entries, or one not read to its end. A process of its own reads, for at most 5 s, so a dead mount holds up nothing else: what it found by then is the answer. Else `{"schema":1,"ok":false,"code":"...","message":"..."}`: `not_found`; `not_dir`; `no_permission`; `timeout` (nothing found in the 5 s; the first look into Desktop, Documents or Downloads can open a question on that Mac's own screen: allow it there and ask again); `failed` (also when 4 such readers are still at work on this machine). Changes nothing, opens no other folder. `--host <h>` goes over ctl and needs `dch serve --allow-create` there | 0 a list, 1 any `"ok":false` or a usage error; with `--host` also 4, 6, 7 |
| `--put-file [<host>] <name> --json < file` | Put the bytes on stdin (1 byte to 32 MiB) into a new file and print its path: `{"schema":1,"ok":true,"path":"<real path>","size":N}`. With `<host>` (a label, no `host:name` and no `--host`) on that host, over ctl; without it on this machine. The file is `<tmp>/dch-files-<uid>/<32 hex digits>/<name>`, mode 0600, both folders 0700; `<tmp>` is `$TMPDIR` when it is an absolute path, else the user's temporary folder on macOS, else `/tmp`. dch never opens or runs the file, and never writes over one. `<name>`: 1 to 255 bytes of UTF-8, no `/`, no control or text-direction character, no leading `-`, not `.` or `..`. stdin is read to its end first, so a transfer cut short leaves nothing. All such files together: at most 256 MiB, each counted as 4 KiB or more. A folder older than 7 days goes at the next `--put-file` on that machine, when it is empty or holds one file that has not changed in these 7 days. Else `{"schema":1,"ok":false,"code":"...","message":"..."}`: `empty`; `too_large`; `cut`; `full` (the 256 MiB, or the disk); `busy` (another `--put-file` held the lock for 10 s); `no_permission` (also when `dch-files-<uid>` is a link, not yours, or not mode 0700); `error`. SIGINT, SIGTERM and SIGHUP remove the partial file | 0 put, 1 any `"ok":false` or a usage error; with `<host>` also 4, 6, 7 |
| `--tell <n> --id <id> --kind <kind> - --json < text` | Give the text on stdin (1 to 12000 bytes) to `<n>`'s live Claude through its own inbox, once per id, after your `tell_command` stored it; one JSON line says what became of it: `{"id":"m1","kind":"voice","stored":true,"told":{"session":"api","via":"native","ok":true}}`. See [Telling a session](#telling-a-session-tell_command). `host:<n>` (or `--host`) goes over ctl | 0 told (now or before), 3 not told, 2 usage; `host:<n>` also 1, 4, 6, 7 |
| `--interrupt <n> --json` | One Escape to `<n>`'s working Claude Code, never into an open prompt, question or menu: the session's dch process looks at its screen and types in one step. One JSON line, `{"session":"api","ok":true}` or `"ok":false` with a `why`. See [Stopping a working Claude](#stopping-a-working-claude---interrupt). `host:<n>` (or `--host`) goes over ctl | 0 sent, 3 not sent, 2 usage; `host:<n>` also 1, 4, 6, 7 |
| `--agent-list [--json]` | List the native Claude peers, read from Claude Code's own session records, bridged Codex sessions included (see [Native Claude and Codex messages](#native-claude-and-codex-messages)). `--json`: `[{"name","session_id"}]`. | 0 ok, 1 registry ambiguous or too large |
| `--agent-send <peer> <message...>` | Send one native message to the peer of that exact name, from inside a bridged Codex session only. | 0 written, 1 refused / ambiguous / timed out / not in a bridged Codex session |
| `--block list` \| `describe <id>` \| `call <id> <method> [<json>\|-] [options]` \| `act ...` \| `wait <id> [--since <n> --instance <i>] [--as <reader>] [--timeout <s>]` \| `close <id> [--instance <i>]` \| `new <type> [<json>\|-] [--beside <session>\|-] [--title <text>]` \| `types` \| `skill` \| `provide [<id>]` | Use, start or offer a block, a live object that you and agents share (see [Blocks](#blocks)). The options of `call` and `act`: `--request-id <r>`, `--if-rev <n>`, `--instance <i>`, `--as <reader>`, `--timeout <s>`. One line of JSON on stdout, but for `skill` (text) and `provide` (a dialogue). On another host (1.321.0): `dch --host <h> --block ...`, or `<h>:<id>` as the id; not for `types`, `skill` and `provide`. | 0 result, 1 error, 2 usage, 3 `wait` timed out; on another host also 4, 6, 7 ([codes](#remote-hosts)) |
| `--put-image <host> [--json]` | Put the image on stdin (32 MiB at most) on a remote host's clipboard (see [Remote hosts](#remote-hosts)). | 0 done, 1 error, 4 refused, 6 the host takes no images, 7 unreachable, 8 too large |

### Machine-readable output

`--say`, `--stop`, `--restart`, `--revive`, `--pin`, `--unpin` and `--forget` take `--json`: stdout is then
NDJSON, one object per line, flushed as it happens. stderr keeps its human
text (usage errors, warnings, the reason behind a master-pass failure). Exit
codes are the same as without `--json`. Anywhere else `--json` is a usage
error (`--history` and `--agent-list` take their own).

- **Phase** — `{"name","phase"}` as a session reaches each step:
  `--stop` `pausing`, `exiting` (Claude as the command only), `ending`;
  `--restart --include-agents`
  `preparing` (only when the first launch of a new claude binary takes over
  2 s: nothing is typed yet), `pausing`, `queued` (only when the paused
  agent waits for other agent restarts to finish: once, and once more when one
  of those is suspended later), `exiting`, `relaunching`, `resuming`; `--revive` `starting`,
  `resuming` (only with the mirror and without `--no-message`: otherwise no
  resume message is typed). `queued` also has `holders` (#934), the restarts it
  waits for, suspended ones first: `[{"name","pid","suspended"}]`, the session,
  the dch process that restarts it, and whether that process is suspended; `[]`
  when none is known.
- **Result** — one per session, after its phases:
  `{"name","result","reason","detail","session_id"}`. `result` is `ok`,
  `skipped`, `failed` or `interrupted`; `reason` a code below, `""` on `ok`;
  `detail` the text the line would carry without `--json`, `""` when none;
  `session_id` the Claude conversation id when there is one (`--stop`: once
  read, right before `/exit`), else `""`. `--say` prints `{"name","result","reason","detail"}`
  (no `session_id`, never `interrupted`). `--revive` adds `"as"` after
  `"name"`: the name the session came back under, and `"running"` last:
  `true` when the session's agent process is alive as the line is written,
  on every result and reason, else `false`. `--pin`, `--unpin` and
  `--forget` print one per name (`--forget --all`: per record, `skipped`
  `live` or `pinned` for the ones it keeps), `session_id` the record's
  Claude conversation id.
- **Summary** — `--pin`, `--unpin` and `--forget` only: one last line
  `{"ok":N,"skipped":S,"failed":F}`, counting the results. It has no
  `"name"`, which is how to tell it from a result.
- **Master pass** of `--restart` — one
  `{"name","phase":"master","result","reason","detail","session_id":""}` per
  session it looked at, before any agent line: `ok` (`detail`
  `restarted on dch X`), `skipped` `current` (`--all` without `-f`, already
  on this dch), `skipped` `no_sidecar` (`--all`; `failed` for one name),
  `skipped` `newer` (`--all`; `failed` for one name) a master on a newer dch than this one (without `-f`),
  `failed` `no_session` or `restart_failed`. It carries `result` too: tell it
  from an agent result by its `phase`. With `--include-agents` every live
  session then gets one agent result (`skipped` `not_claude` when no Claude
  runs in it), and no summary line is printed.

| Reason | Verbs | Meaning |
| --- | --- | --- |
| `not_claude` | say, restart | No Claude Code runs in the session. |
| `self` | say, stop, restart | The session you run in (`$DCH_SESSION`, or dch runs under its Claude). |
| `prompt`, `draft` | say, stop, restart, revive | A prompt or dialog, an unsent draft: nothing typed over it. |
| `queued` | stop, restart, revive | A queued message is pending: nothing typed over it (`--say` queues its message after it). |
| `no_screen` | say, stop, restart, revive | The composer is not on screen, or the session has no mirror (dch-lite). `--revive` on dch-lite: `ok` with this reason — revived and resumed, resume message not typed (with `--no-message`: `ok`, reason `""`). |
| `no_session` | say, stop, restart | No such session. |
| `old_master` | say, stop, restart | The session's master predates `--cmd` (`--stop`: predates dch 1.24.0, or has no version sidecar); `dch --restart` it. |
| `not_typed`, `not_submitted` | say, stop, restart, revive | Text could not be typed or did not land / stayed in the composer through every Enter. |
| `newer` | restart | The session's master runs a newer dch than this one; `--restart` does not move it down (`--all`: `skipped`, `<n>`: `failed`) unless `-f`. |
| `respawn_pending` | stop, restart | A `--respawn` is armed or held. |
| `not_idle` | stop, restart, revive | Claude did not go idle in time. |
| `claude_exited` | stop, restart, revive | Claude exited while pausing, or its session ended before the pause message (`--revive`: the resume message) was typed. |
| `agent_changed` | stop, restart | The Claude or Codex that dch had checked was replaced by another one, or exited, before the pause message was typed. Nothing is typed into the new one. `--stop`: `failed`, as the session still runs; `--restart`: `skipped`. |
| `exit_failed` | stop, restart | `/exit` could not be typed or did not end Claude, or Claude crashed on it. |
| `codex_exited` | stop, restart | Codex exited while pausing, or its session ended before the pause message was typed. |
| `codex_daemon` | stop, restart | A Codex attached to its daemon (no `--no-daemon`) or started with `--remote`: `/quit` would leave its turn running, so it is left alone, nothing typed (`skipped`). |
| `no_thread` | stop, restart | A Codex whose thread id is unknown before anything is typed — no shell snapshot names it (no turn yet, or snapshots are off): it is left running, nothing typed (`skipped`), detail `codex's thread id is unknown (no shell snapshot names it: no turn yet, or snapshots are off); left running, nothing typed`. Never `codex resume ""`. |
| `claude_unreadable` | stop | An interactive Claude runs in the session (`claude` as a process's argv[0], not `-p`/`--print` or a subcommand like `mcp`), but no session record of it can be read: the session is left running, nothing typed. |
| `end_failed` | stop | Claude quit (or, typed into the shell, was paused), but the session did not end. |
| `signal` | stop, restart | `interrupted` by SIGINT/SIGTERM/SIGHUP. For a Codex interrupted while waiting for it to pause, the detail ends `; the pause message cannot be taken back from codex and still runs once its turn ends` (Tab queued it). |
| `interrupted` | say, run, revive | A SIGINT/SIGTERM/SIGHUP came before anything was typed (`--revive`: before the session started, or before its resume message): nothing typed. |
| `withdrawn` | say, run, revive | The signal came once the text was typed: it left the composer under dch's Ctrl-Us, not sent (unless Claude took an earlier Enter late, after the signal: then it was sent). |
| `draft_left` | say, run, revive | The signal came once the text was typed and it could not be taken back: still there at the deadline, a dialog over it (the keys went to the dialog), or a paste that had not painted by the end of the land wait. It may still sit in the composer, not sent. |
| `current` | restart | Agent: already on the installed claude (a Codex: its binary unchanged since it started). Master pass: already on this dch. |
| `no_record` | restart | Claude is the command, but no live Claude session record joins it. |
| `not_foreground` | say, stop, run | Claude is not in front (see `claude_foreground` under `--ls-json`): suspended with Ctrl-Z or in the background, or under a wrapper that does not read the keyboard (plain `unbuffer`), so a shell or another program would read what is typed. Nothing typed; `fg` it if suspended; under plain `unbuffer` nothing reaches it (use `unbuffer -p`). |
| `in_shell` | restart | Claude was typed into the session's shell, not run as its command: `/exit` would hand the shell back to run whatever followed `claude` on its line. |
| `cwd_mismatch` | restart | Claude's cwd is not the session's launch cwd. |
| `version_unknown` | restart | `claude --version` could not be run as the relaunch would. |
| `binary_not_ready` | restart | `failed`: the first launch of the claude binary the relaunch would run (`claude --version`) failed, or did not finish within `DCH_AGENT_LAUNCH_MS`. Nothing typed, the old Claude keeps running. |
| `cwd_unknown` | restart | A Codex's cwd (the relaunch's `-C`) cannot be read. |
| `relaunch_failed` | restart, revive | The relaunch was refused, could not be typed, or Claude never showed its composer. |
| `not_updated` | restart | Relaunched and resumed, but still on the old version. |
| `no_sidecar`, `restart_failed` | restart | Master pass: version sidecar missing (age unknown); the re-exec failed. |
| `no_history` | revive | No record for that name. |
| `not_found` | forget, pin, unpin | No record for that name (`--unpin`: nor a stray pin). |
| `ambiguous` | revive, forget, pin, unpin | The argument ends in `.json` and is also a session's name (or, bare, is one record's file and another's name): nothing touched; pass `<file>.json`, the record's `"file"` in `--history --json` (session `a.json`: `a.json.json`). |
| `live` | revive, forget | The name is a live session: `--revive`, use `--as`; `--forget` never deletes a live session's record (`--forget --all`: `skipped`). |
| `pinned` | forget | The record is pinned: `--forget <n> -f` deletes it with its pin; `--forget --all` keeps it (`skipped`). |
| `io_error` | forget, pin, unpin | The record or pin file could not be written or removed (`detail` says why). |
| `cwd_gone` | revive | The recorded cwd no longer exists. |
| `live_sid` | revive | A live Claude already runs on the record's Claude id (`session_id`): in a live session (`detail` names it), or outside any (`claude pid N`). `--all`: `skipped`; by name, with or without `--as`: `failed`. |
| `dup_sid` | revive | `--all`, `skipped`: a newer record with the same Claude id is revived in this run (`detail` names the skipped record file). |
| `not_utf8` | revive | The recorded command, cwd or Claude launch had bytes that are not UTF-8, stored as U+FFFD: it would run something else. `--history` still lists it; the detail gives `claude --resume <id>` (`codex resume <id>` for a Codex record). |
| `not_started` | revive | The session did not start (the program cannot be executed: the reason is on stderr). |
| `launch_unknown` | revive | Revived, but its Claude was not resumed: the launch command is unknown. |

`--stop --json` and `--restart --include-agents --json` result lines end with
`"agent":"claude"` or `"agent":"codex"`, the agent kind where dch knows it:
`ok`, `failed`, `interrupted` and `skipped` alike (a Codex's `codex_daemon`,
`no_thread`, `cwd_unknown` too). A line with no agent (a session running none,
an error before detection such as `old_master`, `respawn_pending`,
`not_claude`; `--stop`'s `self` too) carries `"agent":null`: the key is never
left out. `--restart`'s `self` skip carries the agent, as its detection runs
first. Plain
`--restart` and every other verb are unchanged.

`--revive --json` final lines (by name, `--as`, `--all`; ok, failed and skipped)
carry the same key, the record's agent, just before the closing `"running"`:
`"codex"` for a Codex record (a thread id, no Claude id), `"claude"` for a Claude
one, `null` for a plain shell record or an error before a record is read
(`no_history`, `ambiguous`). Always present. `session_id` is the Codex thread
id on a Codex line: pick the resume command from `agent`.

A typical agent loop:

```sh
dch --spawn build --size 120x40
dch --run build "make -j8 2>&1 | tee build.log"
if dch --wait build --match "error:" --timeout 300000; then
    dch --read build --recent 40      # grab context around the failure
fi
```

### Cursor position (`--read --cursor`)

A tool that paints the screen dump somewhere else — its own mirror pane, a
web view — also has to place the caret. Inferring it from the byte stream
gets it wrong the moment the app moves the cursor with anything but plain
printing. `--cursor` asks the mirror instead:

One call, two streams — the screen on stdout, the caret on stderr:

```sh
cur=$(dch --read ui --cursor 2>&1 >screen.txt)   # "cursor 7 12 1 0"
```

Keep it to a single invocation: two reads would put the screen at one instant
and the caret at another, which is the misplacement this flag exists to
remove. (Capturing both in variables needs a third descriptor:
`exec 3>&1; cur=$(dch --read ui --cursor 2>&1 1>&3); exec 3>&-`.)

Fields are `row col visible wrap`: 1-based like `CUP` (`\e[row;colH`), `row`
counted from the top of the visible screen, `visible` = DEC mode 25, and
`wrap` = 1 when `col` is the last column and the *next* printed character
soft-wraps to the next row — the caret still sits on `col`, not past it.

It comes from the *same* snapshot as the screen on stdout — one round trip,
nothing can move in between — and stdout stays byte-identical, so existing
consumers are unaffected. Not valid with `--recent` (the caret belongs to the
visible screen, not a scrollback tail). Exit 1, with the caret withheld, if
the master predates the flag or the screen was big enough to truncate the
response (over 2 MB: the kept tail no longer starts at screen row 1, so the
row would be a lie).

`row` counts *screen* rows and `--read` trims trailing blank lines, so a
caret parked below the last line of content reports a `row` larger than the
number of lines printed — pad the pane out to it instead of clamping to the
line count. Leading and interior blank rows are preserved, so row `N` of the
report is line `N` of the dump whenever the dump is that long.

Still a snapshot, though: bytes the app emits *after* the read move the real
caret, so a client that reads, paints, then types needs another read rather
than trusting the old coordinate.

### Following a screen (`--follow`)

A tool that mirrors a session's screen live — a pane in another app — would
otherwise poll `--read --ansi --cursor` on a timer and trail a busy session by
a whole period. `dch --follow <name>` streams it instead: one frame at once,
then one whenever the screen, its size or the caret changed, at most one per
150 ms (`DCH_FOLLOW_MS`, 20–10000). Each frame on stdout is

```
dch-frame <len> <rows>x<cols> <crow> <ccol> <cvis>\n
<exactly len bytes of payload>
```

- The header is one ASCII line, fields separated by single spaces, ending in
  `\n`. `dch-frame` names this format; a future incompatible one gets a new
  first token, so reject a header that does not start with `dch-frame `.
- `len`: payload byte count (decimal). The payload is byte-for-byte what
  `dch --read <name> --ansi` prints, its trailing newline included: read
  exactly `len` bytes, then the next header starts.
- `rows`x`cols`: the screen size (the mirror's grid, capped at 1024x1024).
- `crow` `ccol`: the caret, 1-based like `--cursor` (row counted from the top
  of the visible screen). `0 0` only when the screen rendered over 2 MB and
  the dump was tail-cut, so the caret has no row in it.
- `cvis`: `1` caret visible, `0` hidden (DEC mode 25).
- Every frame is whole: a frame sent only because the caret moved or was
  hidden still carries the size and the full payload. No short forms.

A frame is sent only when it differs from the last one sent (payload, size
or caret). An idle session costs a few syscalls per tick: the master tells
`--follow` "unchanged" without rendering. Following is read-only like
`--read`: it never attaches, writes nothing to the session, sends no size,
and leaves the activity stamp, `--status` and attached clients alone. A
`--restart` of the session is followed through (it reconnects).

Exit 0 when the session ends or the reader closes the pipe (quietly: no
`SIGPIPE`, nothing on stderr); 1 when there is no such session, the master
stopped answering, or the session's master predates `--follow` ("restart
the session"); 3 when the session has no mirror (dch-lite, `DCH_NO_VT`),
like `--read`.

### Agent state detection

`--status` and `--ls-json` answer "what is this agent doing?" with zero
setup: dch reads the session's rendered screen (the same mirror `--read`
prints) and looks for the strings coding-agent TUIs paint when they are
busy or waiting on a human.

| State | Signal |
| --- | --- |
| `blocked` | Permission/confirmation prompts: "Do you want to proceed?", "Esc to cancel · Tab to amend" (Write/Edit), "Claude has written up a plan …" (plan approval), "permission required", "waiting for approval", … (Claude Code, Codex, Gemini, opencode, Cursor). Codex 0.167: a line starting "Press enter to confirm or esc to cancel" (its run-command, edit, network, permissions and MCP approvals), a line starting "enter to submit \| esc to cancel" (MCP form), "enter to submit answer" / "enter to submit all" (its questions), and lines starting "Trust this folder?", "Hooks need review" or "Working directory · Resume" (startup and resume dialogs); "Allow command?" is kept for Codex before 0.167. Claude Code's folder-trust prompt (a row that is only "Trust this folder?", "Trust this repository?", "Trust this repository and your home folder?" or "Add and trust this folder?") and its model switch on a resumed conversation (a row that is only "Switch model?"), each with a "Yes…" and a "No…" option row below it, numbered ("1. Yes") or not, with or without the `❯` caret: `--ls-json` gives the question as `state_reason` and `"prompt": "trust"` or `"model_switch"`, `--say` and `--stop` skip with reason `prompt`, and `--restart --include-agents` stops with reason `prompt` and types nothing onto it, before the pause or once the relaunch (`claude --resume`) lands on one (Enter or Esc there would pick the trust prompt's default, "No, exit") (#920). Any other Claude Code prompt whose last row is its hints line "enter to confirm · esc to cancel" (wrapped or not), with an option row that has the `❯` caret up to 12 rows above it, reads `blocked` as well, with `state_reason` `null` and no `prompt`, but for two: the menu on resuming a long conversation (option rows "Resume from summary" and "Resume full session as-is") has `"prompt": "resume_summary"`, and a trust question that wraps over two rows has `"trust"` and the whole question as `state_reason` (#933; over three rows, or longer than 200 bytes, it has neither). `--say`, `--stop`, `--restart` and `--revive` treat it the same way (#923). `--revive` with a resume message stops on any of these prompts at once with reason `prompt` too, and types nothing. With Claude Code's input box on screen, only the rows below it count: a reply that quotes a prompt is not one |
| `working` | Busy footers ("esc to interrupt", "ctrl+c to interrupt", Codex's "… to interrupt)" with a remapped key) or an animated braille spinner at the start of a line; with a Claude Code also its spinner row (`✻ Pondering… (3s ·`: a spinner glyph `*` `·` `✢` `✳` `✶` `✻` `✽` at column 0, an ellipsis, then its timer: `(`, digits and `s`, `m` or `h`, as `(3s ·`, `(1m 2s ·` or `(1h 2m 3s ·`; a reply line such as `* Reading files… (3 of 5 done)` is no turn) and "Waiting for N background agents to finish" — only honored if the session also produced output in the last 30 s, so a frozen frame can't read as busy |
| `idle` | Claude Code only (#806): its prompt box, a line starting `❯`, with none of the above and no menu hints ("enter to select", "esc to cancel", "arrow keys to navigate") on screen |
| `idle` / `working` | Fallback output heuristic: pty output within the last 5 s = `working`, else `idle` |

Claude Code keeps its own turn state in its session record,
`<CLAUDE_CONFIG_DIR or ~/.claude>/sessions/<pid>.json` (the record dch
already reads for `claude_session_id`): `status` is `busy` during a turn,
`waiting` with `waitingFor` while a dialog or question waits, and `idle`
otherwise, or `shell`, `agent` or `monitor` when idle with background work
running. dch reads it for the session's one live interactive Claude Code
(pid below the session's program, `procStart` matching) while it holds
the terminal's foreground: `busy` is `working`, `waiting` is `blocked`,
`idle`, `shell`, `agent` and `monitor` are `idle`; any other value (an
unknown word, `BUSY`) does not count, and the screen answers (#809). An idle Claude Code redraws on its own (a client's
focus-in repaint and caret, its status line, the "N shells still running"
notice, the subagent panel); none of that is a turn, so for a Claude the
5 s output heuristic is only the last resort.

A Codex (the session's agent, as `--ls-json`'s `agent` says) keeps its
turns in its rollout, the `<CODEX_HOME>/sessions/…/rollout-…-<thread>.jsonl`
the [X-ray](#x-ray-queries---xray) reads (the same thread mapping, #807): dch reads its last
256 KB, never more, and takes the last turn event there: `task_started`
(`turn_started`) is `working`, `task_complete` (`turn_complete`) or
`turn_aborted` is `idle`. So a Codex streaming an answer (its busy row
hidden) reads `working`, and an idle one that repaints (focus, caret, a
resize) reads `idle`.

Resolution order, per query:

1. A **reported** `done` (see below) always wins — no screen can prove completion.
2. A **detected** `blocked` beats any reported state except `done`: a live permission prompt on screen is ground truth, and this also rescues sessions whose harness hook died mid-turn and left a stale `working` behind.
3. Otherwise the reported state; else what the program in front says itself ([program status](#program-status-osc-7501), #939); else, for a Claude Code in the terminal's foreground with a record that has a `status` (2.1.332 has it), that status, which also goes before the program's `working` when it says `shell`, `agent` or `monitor` (the turn is over, #995) and no compaction is on screen; else, for a Codex, its rollout's last turn event; else the detected state (with a Claude Code in the terminal's foreground, or one whose process groups cannot be read, its prompt box reads `idle`; with several Claudes under one shell, any one in front counts, and only a single one uses its record; a suspended Claude's last frame left above the shell does not count, #809, #813); else the output heuristic.

`--ls-json` names the step in `state_source` (`report`, `restart`, `program`, `claude`, `codex`, `title`, `screen`, `output`) and adds `state_reason` (see `--ls-json`). Limits: a Claude Code whose record has no `status` (older versions), a Claude in the background (Ctrl-Z) or two Claudes under one session fall back to the screen, then the output heuristic. A Codex with no mapped thread (see `--xray`), no plain `.jsonl` rollout, or no turn event in the rollout's last 256 KB (a tool output line longer than that) falls back to the screen rules, then the output heuristic. Codex never writes an approval request into its rollout, so a Codex's `blocked` is the screen's (step 2). A thread whose Codex died mid-turn and was resumed has `task_started` last: it reads `working` until its next turn event. Since 1.243.0 (#808) the master mirrors the program's last OSC 0/2 window title to `<sock>.title`, and a Claude's or Codex's title spinner (herdr's rule) is a step (`state_source` `title`). 1.246.0 (#818): the file is written once per pty read and not for a spinner frame alone (leading or trailing), a title keeps only well-formed UTF-8, and `-k` removes `.title`, `.ver` and `.allowed` too. #919: a respawn clears the mirror, and each local `--ls-json` row has `relaunch`, right after `state_reason`: `"relaunching"` from a respawn, or from the start of a Claude or Codex that `--revive` resumes as the session's command (#923), until the new program puts a visible character on screen (the master keeps it in `<sock>.relaunch`), `"never_drew"` when `--restart` relaunched an agent that showed nothing for 60 s, killed and relaunched it once, and the retry showed nothing either, else `null`. A `relaunching` session whose agent is a Claude or Codex is `working` with `state_source` `restart` (any other program, which may stay silent for good, keeps its usual state; a reported `done` and a prompt on screen go first). A `never_drew` session is `blocked` with `state_source` `restart` and the reason in `state_reason`. A Claude or Codex relaunched or revived longer ago than two draw limits and a step limit (`DCH_AGENT_DRAW_MS`, `DCH_AGENT_STEP_MS`; 180 s) that still drew nothing reads `never_drew` too: no dch command watches it any more (the second line of `<sock>.relaunch` is its start time, epoch ms, and `claude` or `codex`). A program that has drawn anything, a prompt say, is never killed for this.

Honest limits: detection reads the terminal body text, not window titles,
so a harness that shows its busy indicator only in the title falls back to
the output heuristic (still a correct busy/quiet answer, just without
screen confirmation). The rules are English-only and can lag a harness UI
redesign — updating dch updates the rules for every session, nothing else
to install. Transcript/pager views that replay old prompts are recognized
and suppressed, but a program that happens to print a matching string can
still false-positive. `DCH_NO_DETECT=1` in the client's environment
disables detection entirely (reported state, a Claude Code's record status, and the heuristic only).

Codex hides its busy row ("• Working (… • esc to interrupt)") while the
answer streams, so its screen then shows the plain composer. No rule
matches that screen, and the output heuristic reads the streaming text as
`working`; a pause of more than 5 s with no output in that stretch reads
`idle` until output resumes. The hooks below report the turn exactly.

Detection needs the session master's VT mirror: against a lite or
`DCH_NO_VT=1` master it falls back to the reported state + heuristic. A
lite *client* against a full master detects normally.

For multi-agent runs, name sessions `<run>.<role>` (e.g. `crew1.planner`,
`crew1.coder`) and filter `--ls-json` by prefix — dch keeps a flat
namespace on purpose.

### Blocks

A block is a live object that a person and agents share. A program stands
behind it, its provider, and the block ends when that program ends. An
example: a review page shows you a diff in the browser. You write a comment
on a line; your agent, which waits on the block, gets the comment, fixes the
code and answers through the block, and you see the answer on the page. No
dch session is needed for it.

**For an agent or a script.**

```sh
dch --block types                                       # what can be started here
dch --block new notes --title "Release 2.0"              # start one: its id and instance
dch --block list                                        # the blocks there are
dch --block describe notes-1                            # its state, its methods, its instance
dch --block call notes-1 add '{"text":"bump the version"}'
dch --block call notes-1 add - < note.json              # the params from stdin: ps never shows them
dch --block wait notes-1                                # the events not read yet, or the next ones
dch --block wait notes-1 --since 1 --instance <instance>   # 1 and before are read; what comes after
dch --block close notes-1                               # ask the program to end it
dch --block skill                                       # all of this, written for an agent
```

`notes` is the small example below. Every command but `skill` prints one line
of JSON, `{"result":...}` or `{"error":{"code":"...","message":"..."}}`:

```json
{"result":{"id":"notes-1","instance":"ebc9f616085db1eda2a73dda8a5b1fbe","shown":null}}
{"result":{"count": 1},"rev":1}
{"result":{"instance":"ebc9f616085db1eda2a73dda8a5b1fbe","events":[{"n":1,"kind":"added","at":1798895283,"data":{"text": "bump the version"}}],"last":1,"more":false},"rev":1}
```

- **Exit codes.** 0 a result, 1 an error, 2 wrong usage (nothing was sent), 3
  a `wait` that timed out. With another host also 4, 6 and 7, below.
- **`call` and `act`.** `describe` gives the `effect` of each method: `read`,
  `write` or `outside`. `call` runs the first two. `act` runs an `outside`
  one, whose effect leaves the block: a message is sent, a deploy starts. So a
  permission rule can allow `dch --block call` and ask before `dch --block
  act`. The wrong word is the error `wrong_effect`, and nothing happens. The
  params are one JSON object, at most 256 KiB; long ones on stdin, with `-` (Linux
  takes no argument over 128 KiB). `--timeout` is 1 to 600
  seconds, default 30.
- **`--if-rev <n>`.** `rev` counts the changes of the state. With `--if-rev`
  the method runs only when the block still has that `rev`, else the error is
  `conflict`.
- **`--instance <i>`.** An id can come back for another block later. With
  `--instance`, from `new`, `list` or `describe`, a command never reaches that
  other block: the error is `instance`. Pass it with every `act`.
- **`wait`.** It returns all events there are at once, at most 100 (`more`
  says there is more), else it waits for the next one, without an end or for
  `--timeout` seconds (1 to 86400). `--since <n>` marks the events up to `n`
  as read; it needs `--instance`. Without it, you get what this reader has
  not marked. A reader is the session, or `--as <name>` in it, for a second
  agent. One `wait` for each reader: a newer one ends the older with
  `superseded`. What a reader did itself can be missing in its `events`; `last`
  counts it, so pass `last` on, not the `n` of the last event.
- **Send again or not.** `not_delivered`: the program never got it, so it is
  safe to send again. `unknown`: the program got it and no answer came, so it
  may have happened. Read the state first. To send it again, use the same
  command from the same session, with `--request-id` and the `request_id` from
  the error: if it was done, you get the kept answer and it is not done twice.
  dch keeps the last 256 answers of a block for this, while the block lives.
  Only `call` and `act` take `--request-id`: after an `unknown` from `close`
  or `new` (on another host), look at `list`.
- **Other errors.** `not_found`, `method_not_found`, `bad_request`, `busy`,
  `too_big`, `refused`, `needs_person`, `gap` (old events were dropped: read
  the state again), `gone` (the block ended while you waited; the
  same id with the same `instance` in `list` is the same block, started again:
  wait again with the same `--since`) and the program's own. `dch --block skill` says what to do with each.

**For a program that offers a block.** The program starts `dch --block
provide` and talks with it in lines of JSON: it writes to its stdin and reads
from its stdout. The first line, within 10 s, is the hello: what the block is
and can do. The answer is `{"ready":{"v":1,"id":"notes-1","instance":"..."}}`
or `{"error":...}` with exit 1. Then each `call` needs one `reply`; `state` and
`event` go out at any time. This is a whole one:

```python
#!/usr/bin/env python3
import json, os, subprocess
helper = subprocess.Popen(["dch", "--block", "provide"], text=True,
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE)
def send(line):
    print(json.dumps(line), file=helper.stdin, flush=True)
notes = []
send({"v": 1, "hello": {
    "type": "notes", "about": "A list of notes.", "state": {"notes": notes}, "rev": 0,
    "title": os.getenv("DCH_BLOCK_TITLE") or "Notes", "beside": os.getenv("DCH_BLOCK_BESIDE", ""),
    "methods": [{"name": "add", "effect": "write", "about": "Add a note.",
                 "params": {"text": "the note"}}]}})
for line in helper.stdout:
    msg = json.loads(line)
    if "call" in msg:
        notes.append(msg["params"].get("text", ""))
        n = len(notes)
        send({"state": {"notes": notes}, "rev": n})
        send({"event": {"n": n, "kind": "added", "data": {"text": notes[-1]}}})
        send({"reply": msg["call"], "result": {"count": n}, "rev": n})
    elif "close" in msg:
        send({"reply": msg["close"], "result": True})
        break
    elif "error" in msg:
        raise SystemExit(msg["error"]["message"])
```

The id is the argument of `provide`, else `$DCH_BLOCK_ID`, else the type and a
number. An id it picks itself is not picked again within an hour. The block is
gone when stdin of `provide` is closed or the program ends. An event with
`"wake":true` asks for the message below. A program that saves its events also
gives an `instance` of its own in the hello and keeps it over its restarts.

Only `type` is required in the hello. Besides the keys above it takes:

| key | |
|---|---|
| `events`, `acks` | After a restart: the saved events, and the last number each reader has read, `{"api":4}` |
| `visible`, `sessions` | Who sees it, [below](#who-sees-a-block) |
| `remote` | Whether other hosts count, below |

After `ready` the program can write these at any time:

| line | |
|---|---|
| `{"state":{...},"rev":5}`, `{"title":"..."}`, `{"methods":[...]}`, `{"sessions":[...]}` | The new value |
| `{"event":{"n":5,"kind":"comment","data":{...},"wake":true}}` | `n` goes up by at least 1. The newest 1000 events and 4 MiB are kept |
| `{"reply":12,"result":...,"rev":6}` or `{"reply":12,"error":{"code":"...","message":"..."}}` | The answer to call or close 12 |
| `{"shown":true}` | Whether the person can see it now |
| `{"closed_for_reads":{"code":"busy","message":"..."}}`, then `{"closed_for_reads":null}` | The person has it: `describe` has no state and a new `wait` gets this error, until it is null. Calls still come |

An object `"holder":{"kind":"person"}` in `state` (or `"agent"`, with a
`session`) says who works in the block. `list` shows it.

The helper writes these:

| line | |
|---|---|
| `{"call":12,"method":"add","effect":"write","params":{...},"request_id":"...","caller":{...},"timeout_ms":30000}` | Do it, then `reply`. Decide by `caller.master` who it is, never by a name |
| `{"close":13,"caller":{...}}` | Somebody ran `close`. Result `true`: then end within 10 s. An error refuses |
| `{"late":12}` | The caller of call 12 was told `unknown`. Your reply is kept for a retry |
| `{"gone":12}` | Nobody waits for call 12 any more |
| `{"delivered":{"reader":"api","n":4}}`, `{"read":{"reader":"api","n":4}}` | A reader got events up to 4, or has read them |
| `{"error":{...}}` | Instead of `ready`: there is no block |

From dch 1.322.0 a program can also use these:

- **Events that belong together.** `{"events":[{...},{...}]}` adds 1 to 100
  events at once. A `wait` ends once and has them all. One bad event, and none
  of them is added.
- **Who waits.** The helper writes `{"waiting":{"reader":"api","on":true}}`
  when a reader begins to wait, and `"on":false` when nobody has waited as this
  reader for 2 s. An agent that waits again sooner changes nothing. When the
  helper ends, nobody waits any more; no line says so.
- **Who made an event.** `"by":"<reader>"` in an event names the reader whose
  call made it: `caller.reader` of that call. Leave it out, or null, for what
  the person did. A `wait` of that reader passes it
  over, all others get it. It sends no message to the session next to the block
  when that session made it; an agent there with `--as <name>` is another one.

`ready` then has `"can":["events","by","waiting"]`. Without `can`, dch is 1.321
and has none of these.

Skip a line of the helper that you do not know: newer versions add some. A dch
from before 1.321.0 knows no blocks: `dch --block provide` ends with an exit
above 0 and no line of JSON on stdout. Then go on without a block, and do not
try again.

**Types.** `dch --block new notes` runs the file `~/.config/dch/blocks/notes`
(the folder `blocks` beside the [config file](#config-file)). A type's name is
1 to 32 of `a-z`, `0-9` and `-`. The file must be executable. The file and the
folder must be yours or root's, and not writable by others. To try the example above,
save it there and `chmod 755` it. The file gets:

- the params on stdin, one JSON object (`{}` when none were given);
- `DCH_BLOCK_ID`, `DCH_BLOCK_TYPE`, and `DCH_BLOCK_TITLE` and
  `DCH_BLOCK_BESIDE` (empty when there is none) in its environment;
- `DCH_BLOCK_DCH`, the whole path of the dch that started it (1.322.0). Use it
  for `provide`: the `dch` in `PATH` can be another version.

Without `--beside`, a `new` that runs in a session puts the block beside that
session (1.322.0). dch finds it by the parents of the command, not by
`DCH_SESSION`. `--beside -` means none. Over a host there is none unless you
name one.

It must stay in the foreground, and its block must answer within 10 s; else
`new` ends it and says `not_delivered`, with the end of its output in `log`.
Its output goes to `<id>.log` in the folder of the blocks, which is the socket
folder's path with `.blocks` after it, such as `/tmp/dch-501.blocks`. `new`
removes the logs there whose block is gone and that did not change for a day.

<a id="who-sees-a-block"></a>**Who sees a block.** Every program of your user, unless the hello says
`"visible":"session"`. Then only the sessions in its `sessions` list do; for
all others `list` leaves it out and the rest says `not_found`. An entry is
`{"name":"api","pid":812,"start_us":1735800000123456}`: the session's `dch`
process (its master) and the time it started, both as `caller.master` of a
call has them. `name` is only for people. This is a rule
of dch's commands, not a wall: another program of the same user can get around
it. A Codex that runs through a shared app-server counts as no session, so it
does not see such a block.

**On another host.** `dch --host mini --block list`, then `dch --block call
mini:notes-1 add '{"text":"hi"}'`. The id takes the host's name before it;
`list` and `new` take `--host`. `types`, `skill` and `provide` are local only.
The host needs dch serve 1.321.0 (1.322.0 for `--beside -`), and `new` needs
its `--allow-create`. The
params go as bytes: no command line over there has them. Exit 4: the host
refused. 6: it does not know blocks, or `new` is off. 7: no link. The JSON line
is there too: after a 7 its `code` is `not_delivered` or `unknown`, as above.
A provider can keep its block off other hosts (`"remote":false`; with
`visible: session` that is the default).

**The message to the Claude next to it.** A block can stand beside a session
(`new` in a session, `--beside`, or `beside` in the hello). When an event with `"wake":true` is
taken by no `wait` within 10 s, dch sends one message to the Claude in that
session: `Block notes-1 has 2 new entries for you. Read them with: dch --block
wait notes-1.`, and then that `describe` and `skill` say how to answer. It goes to Claude's own inbox and is never typed on the screen.
It holds nothing of the block's content. The next one comes only after a
`wait`, and at most once a minute. When no Claude was there to take it, the
next such event tries again. The provider must run with the same
`CLAUDE_CONFIG_DIR` as the session, else the message does not arrive. A Codex
gets none.

#### Block sessions

A dch session can be marked as the home of a block, with `--spawn <name>
--block <type>`. This only marks the session: it makes no block that `dch
--block list` shows. The mark changes how dch treats it:

- Its state is only what `--report` says, else `idle`. Its screen and output
  are not read, so it has no `state_reason` and no prompt, `agents` is `0`, and
  `state_source` is `report` even before the first report. A report goes when
  the program that was running ends.
- It keeps no X-ray ring: `--xray` answers `corpus: "none"`, `reason: "off"`.
- Its questions and schedules are not counted: `--ls-json` has no `questions`
  and no `schedules` for it.
- `--say` never types into it, by name or with `--all` (`skipped`
  `not_claude`). `--stop --all` leaves it running. `--stop <name>` and `dch
  -kl` end it.
- `--restart --all` and `--revive --all` treat it as any session, and it stays
  a block session.
- Two things still reach a Claude that runs inside one: [auto-allow](#auto-allow),
  when `auto_allow = true`, and `--restart --all --include-agents`.

### Optional: explicit state reporting

Detection can't see everything — `done` in particular is a semantic fact
only the harness knows. A harness running inside the session can push its
state with `--report` (herdr-style): `working`, `idle`, `blocked`, `done`.
A reported state overrides the heuristic (and, except for a live on-screen
permission prompt, the detection) until the next report,
`--report <name> clear`, or session end (the sidecar is removed with the
socket).

Every process inside a dch session has `DCH_SESSION` set to the session
name, so hooks need zero configuration. Reports must never break the
harness: silence stderr and swallow the exit code, as below.

**Claude Code** (`~/.claude/settings.json`) — each entry is
`{"hooks": [{"type": "command", "command": "<cmd>"}]}` with:

| Hook event | Command |
| --- | --- |
| `UserPromptSubmit`, `PreToolUse` | `dch --report "$DCH_SESSION" working 2>/dev/null; true` |
| `Notification` | `dch --report "$DCH_SESSION" blocked 2>/dev/null; true` |
| `Stop` | `dch --report "$DCH_SESSION" idle 2>/dev/null; true` |
| `SessionEnd` | `dch --report "$DCH_SESSION" clear 2>/dev/null; true` |

`PreToolUse` flips `blocked` back to `working` once a permission prompt is
approved; `SessionEnd` clears the report so a closed harness can't leave a
stale `working` behind (a hard-killed one can, until the next report or
session end — same trade-off herdr makes, which uses process-exit rather
than a timeout to expire state).

**OpenAI Codex** (0.167; `[hooks]` in `~/.codex/config.toml`, or a
`hooks.json` beside it) — the same event names and commands as Claude Code:

| Hook event | Command |
| --- | --- |
| `UserPromptSubmit`, `PreToolUse` | `dch --report "$DCH_SESSION" working 2>/dev/null; true` |
| `PermissionRequest` | `dch --report "$DCH_SESSION" blocked 2>/dev/null; true` |
| `Stop`, `Interrupt` | `dch --report "$DCH_SESSION" idle 2>/dev/null; true` |
| `SessionEnd` | `dch --report "$DCH_SESSION" clear 2>/dev/null; true` |

`PermissionRequest` runs before Codex shows its approval dialog. A hook
there can answer allow or deny; the command above answers neither. Codex runs a
hook only after you trust it, and a new or edited hook raises the "Hooks
need review" dialog at the next start (dch reads that dialog as `blocked`).
Trust the hooks once in the Codex TUI. Not verified: that `DCH_SESSION`
reaches Codex's hook processes (Codex builds their environment itself).
Codex's `notify = [...]` fires only at turn end, so it can report `idle` and
nothing else.

**Anything else**: call `dch --report "$DCH_SESSION" <state>` from the
harness's hook/notify mechanism. Outside a dch session `DCH_SESSION` is
empty and the report fails silently.

Then a watcher blocks on the state instead of polling screens:

```sh
dch --wait agent1 --state idle,blocked,done --timeout 600000  # turn over?
```

### Optional: session metadata

A program inside a session can publish a small JSON object about itself —
the PRs an agent has open, say — and every
`--ls-json` consumer sees it as `meta`, next to `state`. dch stores and
passes it through; it never interprets the keys.

Push it from a status line, a hook, or any script running in the session.
`DCH_SESSION` is set in every dch session:

```sh
dch --meta "$DCH_SESSION" '{"prs":{"open":[],"merged":3}}' 2>/dev/null; true
```

Re-push periodically or on every render rather than relying on a single
push: dch may have missed one, and a respawned program starts with none (dch
clears it on exit). Pushing unchanged content is cheap and safe. dch ignores
a byte-identical push and keeps `meta_epoch` at the time the content last
changed, which it stamps itself. Like reports, a push must never break its
caller: silence stderr and swallow the exit code.

**Rules dch enforces** (anything else exits 1 and keeps the stored object):

- one JSON object (`{...}`), strictly valid, UTF-8;
- at most 16384 bytes;
- at most 1024 JSON tokens. Every object, array, key, string, number and
  `true`/`false`/`null` counts as one, so `{"a":[1,2]}` is 5. That is room
  for about 1000 values; a list of 50 four-field PR objects is about 450;
- a single line: no byte below 0x20 (no raw newline or tab), which keeps
  `--ls-json` one line. Compact `JSON.stringify` / `json.dumps` output
  qualifies.

**Standard keys.** Optional, and consumers must tolerate it being
absent. Other top-level keys pass through unchanged, so give your own
distinctive names.

| Key | Shape | Meaning |
| --- | --- | --- |
| `prs` | `{"open":[{"url","repo","num","title"}],"merged":int}` | `open` lists the not-yet-merged PRs, at most 50, e.g. `{"url":"https://github.com/o/r/pull/12","repo":"o/r","num":12,"title":"..."}`, with `url` an absolute `https` link. `merged` is a count. |

**Clearing.** The metadata describes the program running in the session, so
dch removes it when that program exits (including the exit before a
`--respawn` relaunch), when the session is killed, and when its master
exits. An agent started by hand inside a shell session outlives none of
those, so clear from its exit hook — for Claude Code, a `SessionEnd` hook:

| Hook event | Command |
| --- | --- |
| `SessionEnd` | `dch --meta "$DCH_SESSION" clear 2>/dev/null; true` |

**Freshness.** `meta_epoch` is the time the content last changed, not a
liveness signal: a status line typically redraws only on activity, and
identical re-pushes leave it alone, so an idle agent's metadata can be hours
old and still current. Pair it with `state` and
`activity_epoch` for liveness.

### Honest caveats

- **The mirror is a model, not a screenshot.** libghostty-vt implements the
  same VT emulation Ghostty ships, so it's accurate for real-world TUIs
  (vim, k9s, htop, fzf) — but an app probing exotic terminal features could
  in principle render differently on the mirror than on your terminal.
- **`--wait` matches rendered text**, post-VT-processing: a spinner that
  redraws in place produces one line, not hundreds.
- **Timing is yours to handle.** `--send` types instantly; TUIs that debounce
  input may need a `--wait` between verbs, exactly like a human pausing.
- **Input waits for a program that is not reading, up to 4 MB.** Past that,
  input is dropped, and from that point to its end: a `--send` or a paste is
  cut at its tail, never in the middle, and a bracketed paste cut that way
  still gets its end (`ESC[201~`), so the program sees a shorter paste, not an
  open one. A `--send` or `--run` none of whose text had gone in yet (it
  waited behind the 4 MB) is dropped whole: nothing of it is typed.
  `--send` and `--run` then exit 1 with `dch: <n>: input dropped: the program
  is not reading (4 MB held); the text's start may still be in its input`.
  Do not send again blindly: a beginning that got in stays typed in the
  program and the next input continues it (a retried `--run` would run the
  cut text and the command as one line). Clear the program's line first,
  once it reads again: for a shell, `dch --send <n> $'\x15'` (Ctrl-U) or
  `dch --keys <n> ctrl+c`. An attach takes keys again once the
  program has read what waited; there it is not reported (the trace,
  `DCH_DEBUG`, has one line). Input still waiting is lost on `--restart`.
- **A new command's first run can be slow.** On macOS, the first run of a
  `tasks_command`, `memory_command`, `questions_command` or `define_command` program you just
  wrote or edited can wait on endpoint security's scan (about 3 s seen),
  and that wait counts against the 5 s limit: the first answer can be
  `stopped early after 5 s`. Run the program once by hand after an edit.

## Config file

dch runs without one. The optional config holds opt-in features: `key = value`
lines, `#` comments, the last line for a key wins; a line over 1023 bytes
is read as an empty value, never cut; a NUL byte ends its line's text.
It lives at `$DCH_CONFIG`,
else `$XDG_CONFIG_HOME/dch/config`, else `~/.config/dch/config`, and is read
fresh every time it is needed, so an edit takes effect at once, also in
running sessions.

| Key | Value | Default |
| --- | --- | --- |
| `auto_allow` | `true`/`false` (also `1`/`0`, `yes`/`no`, `on`/`off`): the master answers Claude Code's plain permission prompts, see [Auto-allow](#auto-allow) | `false` |
| `sidekick_pattern` | a string, read by the session picker as its one group, Sidekicks, when the file has no `group` line; empty: no group | `-qa` |
| `group` | `<name> = <regex>`, repeated, one per session group in tab order, at most 8 (see [The session picker](#the-session-picker)); not set by `dch --config`, which keeps these lines as they are | none |
| `group_color` | `<name> = #rrggbb`, repeated: the colour of that group's tab, read by the picker (see [The session picker](#the-session-picker)); not set by `dch --config`, which keeps these lines as they are | none |
| `picker_sort` | `activity` or `name`: the session picker's sort, also set by its `s` key | `activity` |
| `detach_key` | `detach` or `switch`: what one `Ctrl-\` press does; two presses do the other (see [Cheatsheet](#cheatsheet)) | `detach` |
| `remote_hosts` | empty: your tailnet peers; `off`: none; else a `[label=]host[:port],...` list (see [Remote hosts](#remote-hosts)) | empty |
| `focus_resize` | `true`/`false`: an attached client takes the session's size when its window gains focus (see [The focused client sets the size](#the-focused-client-sets-the-size)) | `true` |
| `xray_ring` | `0` (off) to `16M` (`K`/`M` suffixes, rounded up to 64 KiB): the shell output each new session keeps in its master's memory for X-ray, the rows that scroll off its primary screen, as text, with OSC 133 prompt marks. Read when a session starts (see [Shell output ring](#shell-output-ring-x-ray)); kept across `--restart`; never on disk, never in core dumps. dch-lite keeps none | `2M` |
| `tasks_command` | a program and its arguments, run with no shell: X-ray's task list (`--tasks`) from your own command; with no row the agent's own (see [Your own task or memory list](#your-own-task-or-memory-list-tasks_command-memory_command)). Your own config only; through `dch serve` the host's | empty |
| `memory_command` | the same for X-ray's memory list (`--memory`) | empty |
| `memory_dir_command` | 1.248.0 (#823): a program and its arguments, run with no shell before each named Claude launch: its first output line is that Claude's auto-memory folder (see [A memory folder per Claude](#a-memory-folder-per-claude-memory_dir_command)). Off by default | empty |
| `questions_command` | the same for X-ray's open questions (`--questions`); no built-in list (see [Your own open questions](#your-own-open-questions-questions_command)) | empty |
| `questions_watch` | (#856) the files your `questions_command` reads (such as a ledger database and its `-wal`), separated by spaces as a command line's words are (quotes for a space in a name, a leading `~/` is your home): while none of them changed, a kept answer is served at any age, and the master's 60 s pass skips the command for up to 60 minutes (#902, #915; see [The kept answer](#your-own-open-questions-questions_command)). `dch --config questions_watch <value>` sets it. Off by default | empty |
| `answer_command` | a program and its arguments, run with no shell, the qid last and the answer on its stdin: records your answer to an open question (`--answer`). Its exit is the contract: 0 answered, 5 or 3 not open any more, 4 no such question, 2 refused the qid or text, any other failed (see [Answering](#answering-answer_command)). Your own config only; through `dch serve` the host's | empty |
| `tell_command` | a program and its arguments, run with no shell, the kind and the id last and the text on its stdin: stores a text before a session is told it (`--tell`). Its exit is the contract: 0 stored, 5 stored already, 4 the id is taken by another text, 2 refused, any other failed (see [Telling a session](#telling-a-session-tell_command)). Your own config only; through `dch serve` the host's | empty |
| `define_command` | a program and its arguments, run with no shell, the ref last: X-ray's definition of a ref no transcript defines (see [Your own definitions](#your-own-definitions-define_command)). Your own config only; through `dch serve` the host's | empty |
| `xray_github` | `true`/`false`: X-ray looks up a `#N`, `owner/repo#N` or GitHub issue/pull URL with your `gh` (title and state; see [Refs](#refs)) | `true` |
| `restart_agents_max` | how many agents `--restart --include-agents` relaunches at the same time, over all dch processes of yours on the machine (see [Restarting Claude Code agents](#restarting-claude-code-agents)); `0`: no limit, over `64` counts as `64`, not a number as `3` | `3` |

```sh
dch --config                         # the path, then every known key's effective value
dch --config auto_allow              # one value; exit 1 when unset
dch --config auto_allow true         # set it
dch --config auto_allow --unset      # remove it
```

Setting rewrites the file whole (a temp file renamed over it, the target of a
symlinked one), keeps every other line and comment, and creates the parent
directory. An unknown key, a bool key given anything else, a choice key given a
value not its own, a `restart_agents_max` that is not all digits, or an
`xray_ring` that is no size, is refused with exit 1. The session picker's
settings view (`,`) sets the same keys the same way.

**Prompt marks for X-ray.** A shell inside dch that marks its prompts, commands
and exit codes with OSC 133 lets X-ray tell commands and their output apart.
Many prompts and terminal integrations already emit them (fish 4 does). For the
rest, add one line to your rc file:

```sh
eval "$(dch --shell-init zsh)"      # ~/.zshrc
eval "$(dch --shell-init bash)"     # ~/.bashrc (bash 4.4+)
dch --shell-init fish | source      # ~/.config/fish/config.fish (fish < 4)
```

The hooks are idempotent: sourcing twice adds nothing. A terminal without OSC 133
support ignores the marks.

### Shell output ring (X-ray)

With the terminal mirror on (not in dch-lite), every session's master (but a
[block session](#block-sessions)'s) keeps
the plain text of the shell's output in memory, in a ring of `xray_ring` bytes
(default 2 MiB, allocated in 64 KiB chunks as it fills).
- **What goes in.** A row goes in when it scrolls off the top of the
  primary screen. The text is ANSI-free, with trailing blanks trimmed and soft
  wraps joined. The alternate screen (vim, less, full-screen TUIs) is never
  captured.
- **Clearing.** Erasing the scrollback (`clear`, `ESC[3J`, `reset`/`ESC c`)
  empties the ring; `--restart` keeps it. A terminal's own clear-screen key
  (Cmd-K) may not clear X-ray: it clears the terminal's window and sends
  nothing to the shell. Run `clear`.
- **Agents.** The ring pauses while an agent (Claude Code, Codex) runs in the
  shell, because the agent's own transcript (a Codex's rollout) is its record.
  The master looks for one on its record tick (once a minute), every second
  while a `--follow` is subscribed (with a Claude Code known, a cheap look:
  the whole search runs when its process, its record or the sessions folders
  changed, and every 10 s, so a second Claude Code with its own
  `CLAUDE_CONFIG_DIR` is counted within 11 s), on a clear, and before it answers an
  X-ray read (when the screen changed since its last look, else at most
  every 100 ms). So an agent's screen is not read into a shell answer. Only
  what Claude Code draws before it writes its session record can be, until
  the first look after that record (100 ms at most). Rows that scroll off
  before the first look go into the ring. It resumes at the shell's next
  prompt.
- **`--restart`.** The ring survives `dch --restart`: it is handed to the new
  image in memory and never written to disk. A `dch --restart` from a client
  older than this release starts the session on an empty ring: such a client
  may be a dch from before the ring, so the master hands it no ring and puts
  your core-dump limit back before the re-exec.
- **Core dumps.** The master lowers its own soft core-dump limit to 0 so ring
  text cannot land in a core file. The program it runs keeps your limit.

The ring is read over the session's own control socket (same user only). It
is not a ctl verb, so `dch serve` does not expose it.

Prompt and command marks make the output searchable by command. They come from
OSC 133 (`A` prompt, `B` input, `C` output, `D;<exit>` end). Shells started
by a dch master do not get the outer terminal's shell integration, so add the
hooks to your rc file:

```sh
eval "$(dch --shell-init zsh)"     # ~/.zshrc
eval "$(dch --shell-init bash)"    # ~/.bashrc (bash 4.4 or newer: it needs PS0)
dch --shell-init fish | source     # ~/.config/fish/config.fish (fish 4 emits them itself)
```

They are idempotent: sourcing twice adds nothing. A shell that already emits
OSC 133 needs none of this. A command block counts as typed only if client
input (keystrokes, `--send`, `--keys`) reached the pty between its `B` and its
`C`. A program that prints a fake prompt and command in one burst gets no
credit for it.

### X-ray view (`dch --xray <n>`)

`dch --xray <n>` with no other flag opens a full-screen view of session
`<n>`'s X-ray. `x` on a picker row opens the same view, and `q` returns to
the picker. The view asks the same engine as `--json` and holds its index as
`--follow` does, so a live session's new prompts and refs appear while it is
open. It writes nothing to disk. Text from the session (titles, lines,
passages) is drawn with every control and bidi character shown as `?`.

The view has four tabs, three for a shell session (no Responses), a
fifth, Tasks, when the session keeps a task list, a sixth, Memory, when
it has memories or instruction files, and a seventh, Schedules, when it has
crons, a /loop wake-up or Codex heartbeats:
- **Prompts** (**Commands** for a shell session): one row per thing you
  typed, a prompt to Claude or Codex, a command to a shell, newest first.
  It opens on the newest, at the top. A new prompt shows on top as you
  type it; the selection stays on the first row there, or on its prompt
  once you moved down, as on Responses. `/` filters.
  `Enter` opens the prompt read-only with everything up to the next one
  (prompt, replies, tool calls, output), scrollable. A long answer
  (over 9000 characters) is kept as its first 6000 and last 3000, with a faint
  `… N characters cut …` line between; `G` reaches the tail.
  The reader reads on: its header says which prompt it is on (`3 of 12`,
  the list's number) and its title. A scroll key at the prompt's end (or
  top) first says on the status line which prompt comes next (or before),
  e.g. "end; again for the next prompt (4 of 12): title"; the same
  direction again opens it, the next one at its top, the previous
  one at its end. `]` and `[` open the next (newer) and the previous
  (older) prompt at its top. Both follow the session's order and skip the auto rows while `n` hides
  them (a `/` filter does not narrow them). `q`, `Esc` or `←` goes back to
  where the reader was opened, the list row or the card, however many
  prompts it moved. On a remote view each move is one more `--chapter`
  query on the host (any version); a host that cannot answer is said on the
  status line and the reader stays. A shell's commands (its typed blocks)
  read on the same way, and the view says command where it says prompt.
  The tab was called Chapters before 1.63.0.
  A prompt the harness wrote, not you (a task notification,
  `"auto"` in `--json`), is hidden until `n` shows it, faint and titled by
  its summary (by its title when it has none); the footer says how many are
  hidden, and `/` matches a summary too. A compaction (`= Conversation
  compacted`) is hidden and counted the same way, and `n` shows it faint
  (the footer calls both kinds "auto rows");
  `Enter` on it reads its summary. The tab's count is the rows
  listed, so it includes the auto rows while `n` shows them. A host or an older dch that sends no `auto` shows
  every prompt.
  Another agent's prompt (`"peer"` in `--json`) is marked at the start of
  its title, on Prompts, on Responses and in the reader's header: 🤖 and
  the sender's name for a message from another Claude session (`🤖 prosper
  Scrollback answers for entry 895`), 📥 and the name for a subagent's
  hand-back, 🔔 for another auto row (a task notification). Your own
  prompts carry no mark. `a` shows or hides the cross-session messages
  (hidden by default; the choice is remembered for every X-ray view, in
  `$XDG_STATE_HOME/dch/xray-view`, `~/.local/state/dch/xray-view` when
  `XDG_STATE_HOME` is unset or relative: one line, `hide_agents=0` or `1`;
  anything else, or a file that is not a regular file, means hidden; dch
  reads and keeps the choice only while `dch` and `dch/sessions` there are
  yours and not group or other writable (when not, the file is ignored: hidden); else, or when something is in the way of
  its temp file, the footer says once "a not saved: " and the reason), the tab counts leave them out, and the footer says how many;
  with `n` and `a` both off only your own prompts are left. A host whose dch
  predates `peer` sends none: no row is marked as an agent's and `a` hides
  nothing. `o`, here and in the reader, leaves the view (as `q` does)
  and attaches to the live session, as `dch -a <n>` does (`host:name` too;
  from the picker's `x`, as the picker's `Enter`; the `-k` and `-d` pickers
  say it is not theirs). On an ended session `o` says so and the view
  stays. Keys typed with `o` (a second `o`, `Enter`) are dropped until the
  keyboard pauses for 100 ms (1 s inside a bracketed paste), for at most
  2 s; a key typed after the pause reaches the session. The attach then
  drops repeats of `o` that follow within 700 ms of each other, so a held
  `o` types nothing; an `o` you type on purpose within 700 ms of opening is
  dropped too. A key-repeat delay longer than about 0.8 s (macOS's slowest
  three settings) is past that window: a held `o` then types its repeats
  into the session. A longer window would drop more `o`s typed on purpose. The attach
  opens at the session's live screen, not at the prompt.
- **Responses** (Claude and Codex sessions): what the agent showed you at
  the end of each turn, as Claude Code's Focus view does: its answer, or
  its summary of the work. Newest first, so the latest answer is on top
  when you switch to it. Each item is the prompt's row as on Prompts, the
  turn's tools on one faint line (e.g. `Edit 3 (2 files, +40 -12), Bash 2,
  Read 1`), then the answer wrapped to the width, at most 8 lines, Markdown
  as written. A faint `…` says there is more: the reader has it. An answer
  over 2 KB comes as its first and last 1 KB; the newest item may use up to
  half the window (not 8 lines) to show the head, a faint `…` and the tail,
  its Next steps. A turn still running says
  `working…`; an answer the size cap left out says `Enter reads it`. `j`
  `k` move item by item. `Enter` reads the prompt in the reader, opened at
  the answer (at the prompt's end when it cannot find it), and `q` comes
  back to the item. `/` filters on the prompt and the answer; `n`, `a` and `o`
  work as on Prompts, and the items carry their prompt's mark. The tab's count is the items shown without `n`. A
  host older than 1.63.0 sends no answers: the tab says `No responses yet`,
  as it does for a session with none yet (nothing the host sends tells the
  two apart).
- **Refs**: what the session touched: the pull requests, issues and tickets
  it mentions, then its terms (a backticked span, a `CONST_CASE` /
  `snake_case` name, a capitalised name like `Mirela` or a short **bold**
  phrase said in a prompt or an answer, never only in a tool's output),
  one row each, a faint line over them saying so; `a` shows its
  files, commits and URLs too, and the footer says how many are hidden. In
  each group below (on screen, the last reply, the rest) the terms come
  after the other refs. `Enter` on a term opens its card: its first mention
  as its definition, its mentions newest first. Rows
  are by latest mention, the one mentioned last on top, as Kindle's X-ray
  does; then by count, highest first; then the most recent first (later in
  the index; a ref seen again while the view is open moves up). The latest
  mention is a record's line, so the newest answer's own order is the "in
  the last reply" group's. A host older
  than 1.62.0 sends no latest mention: its rows are by count, and the faint
  line does not say "latest first". A ref with a definition or two or more mentions is bold. A file
  under the session's directory (top right) shows relative to it, else one
  under your home starts with `~`. A path too long for the row keeps its
  end, the `…` in front; a long URL drops its `https://` and always starts
  with its host: the host, or its first half-row if longer, then the `…` and
  the URL's end (a host wider than the row is cut at its end). Files under
  `/tmp`, `/private/tmp`, `/var/folders` and `$TMPDIR` (a remote view: not
  `$TMPDIR`, which is this machine's) are scratch, except the session's own
  project files: hidden until `t` shows them, and the footer says how many
  are hidden (`t` counts them once `a` shows files). The tab's count is
  every ref, hidden ones included. `/` filters on
  the full ref. `Enter` opens its card.
  The refs on the session's screen right now come first, under a faint
  "on screen now" line, as Kindle's X-ray puts this page first: the lowest
  on the screen on top, one row per ref, then a faint "the rest" line and
  the other rows. A ref on the screen that the index does not hold is there
  too, with no count; a term only when the index holds it (the screen also
  shows tools' output). They follow `a`, `t` and `/` like every row (the
  footer's hidden counts include them), and a ref in the group is not
  repeated below it. Nothing on the screen is a ref: no group line. The
  screen is read when Refs opens and once a second while it shows; it is
  not drawn or kept. An ended session and dch-lite have no screen, so no
  group. Under it (or first, with no screen) a second faint line, "in the
  last reply", groups the refs of the newest answer, the one it names last
  on top, so the last line's "close PAY-219" is the first row; a ref on the
  screen is not repeated there, and a last turn with no answer has no such
  group. It reads the answer text the view holds (the head of a long one,
  up to 2 KB), follows `a`, `t` and `/` like the rest, and is not repeated
  below. Up to 1.61.0 a third tab, On screen, drew the screen with a
  label on each ref.
- **Search**: where a word or phrase was said in this session, for the
  thing on your screen you do not remember, or a topic from earlier. It
  opens typing (`Search: ` with a cursor) until you have searched; `/`
  types again, with the filter's keys. `Enter` searches (`--search`, see
  below: ASCII letters in either case, 2 to 200 bytes, no control
  character; a text outside that is said on the status line and not
  searched), `Esc` stops typing and keeps the last results. The text
  searched stays on the line above the results, also when you switch tabs
  and come back, until the next search. The hits are grouped by turn, the
  newest 50 turns, newest first: a head line with the prompt's time, number
  and title, then each place in that turn on an indented line: who said it
  (`You`, `Reply`, or the tool's name; `Output` for a shell's output) and
  up to 3 lines of the text around it, the match in bold accent colour. A
  prompt whose hit is just its title has no line of its own: its head line
  is that hit. A hit the view has no prompt for is its own group,
  `(outside the prompts shown)`. A faint last line says `the 50 newest
  prompts are shown` when there are more, and one says when the search
  stopped early (too long, too much to read, or the history changed as it
  read); the hits shown stand. The tab's count is the turns, `50+` past the
  cap, nothing before a search. `j` `k` move line by line; `Enter` reads
  the prompt, scrolled to that line's place (the reply or tool output it is
  in, not the text's first place in the prompt; a head line: the prompt),
  and `q` comes back to the line; on a hit outside the prompts the status
  line says the view cannot open it. `o` works as on Prompts. A shell session searches its
  ring; dch-lite and `xray_ring = 0` have none, and the list says `no x-ray
  corpus`. A remote view searches on the host; a host older than 1.63.0
  does not know `--search`, and the list says so.
- **Tasks** (the last tab, only when the session has a task list: Claude
  Code's tasks or todos, Codex's plan): what was done, when, what is
  pending and what is being worked on, from `--tasks`. Rows are under faint
  group lines, each counted: In progress, Pending, Done (newest first),
  and Dropped when there are any. Each row is a mark, the task's id, its
  title (a task in progress shows what it is doing), and at the right a
  label that says more than the status (a ledger's `PARKED`), what blocks
  it (`blocked by 9, 12`) and its age (`5m`, `3h`, `2d`). The tab's count
  is the open tasks, in progress and pending. `Enter` reads the prompt that
  last changed the task, and `q` comes back to it; a task with no prompt
  opens a card with what is known of it (title in full, status, note,
  times, blocked by, group, URL). `/` filters on the id, title, note and
  label; `o` works as on Prompts. The list comes in the view's one
  `--follow` stream (`--tasks --memory`), after the prompts, drawn as it
  comes; while the session runs a task's change shows as the stream sends
  it, with no query of its own. A host whose dch refuses `--follow
  --tasks` (an older one) gets the old queries: the list read again
  when you open the tab and at most every 5 seconds while it shows. A faint line under the rows gives the list's warning, and says
  when the history was too long to read whole. A shell session, an empty
  list and a host older than this dch have no Tasks tab.
- **Memory** (the last tab, only when `--memory` lists something): the
  session's memories and the instruction files in force (CLAUDE.md,
  AGENTS.md), under faint group lines, each counted: This session (what
  this session wrote or loaded, newest first), Memories (newest first),
  Instructions. Each row is the memory's title, its kind and note faint,
  and at the right `wrote` or `loaded` and its age; an instruction file
  shows its path, short. The tab's count is every row. `Enter` opens a card
  with the memory's path, kind, scope and time, then its text, scrollable;
  a text cut at 16 KB says so and names the file, when it has one. On a card of a memory
  this session wrote or loaded, `Enter` reads that prompt, and `q` comes
  back to the card. `/` filters on the id, title, note, kind, path and
  text; `o` works as on Prompts. The list comes in the same stream as
  Tasks; a memory file added, changed or removed shows as the stream sends
  it (on a host that refuses that stream: read again every 30 seconds
  while the tab shows). A shell session, no memory and a host older
  than this dch have no Memory tab; dch-lite has both tabs.
- **Schedules** (the last tab, only when `--schedules` lists something; a
  Codex with no heartbeat has none): the session's crons,
  its /loop wake-up and Codex heartbeats, under faint group lines, each
  counted: Pending, Fired, then Ended (deleted, expired and ended rows,
  faint). Each row is a mark, the id, the prompt, and at the right the
  schedule (`every 10 minutes`), when (`next 4m`, counted down on the
  clock; `due` once that time has passed in a running session with no
  fire seen; `fired 2m ago`; an ended row's status), its fires (`×14`)
  and its no-op streak (`noop 6`). The tab's count is the pending rows.
  `Enter` reads the row's prompt, and `q` comes back to it; `c` opens a
  card with the prompt in full, the whole cron, schedule, next, created,
  expires, last fired, fires and reason, where `Enter` reads the prompt
  too. `/` filters on the id, prompt, schedule, reason and cron; `o` works
  as on Prompts. The list comes in the same stream as Tasks; a cron
  created or deleted, a fire and the session's end show as the stream
  sends them (on a host whose stream refuses it: one `--schedules` query
  of its own, once the prompts are in). A shell session, no schedule and
  a host whose dch knows no `--schedules` have no Schedules tab.

A ref typed after `/` (a ticket, issue, pull request, commit, file, URL or term,
as `--ref` takes it) opens its card with `Ctrl-R`, on any tab, while
typing or after: also when no row has it, a row is not the one you want, or
its kind is hidden until `a`. The footer shows `^R look up` while the filter
holds one. The filter matches prompt titles and summaries, answers on
Responses, and the refs held. Words that are not a ref go to Search with
`Ctrl-R`, which runs them there (the footer shows `^R search`, and an empty
list says `^R searches the session for it`). On a remote view a
host whose dch takes no such ref says so in the status line.

A ref's card shows its definitions (two or more as "N definitions"), its
first and latest mention, its counts (this session, this project, all
projects) and its mentions: this session's first, then each other session's
as the scan finds them (this project's newest first), newest first within
each, also after `f`; the selected mention stays selected while lines
arrive. Another session of this project shows as a group headed `also
discussed in <session>, <age>` (the age from that session's last activity,
as `last_active` gives it), then its turns as this session's are (pN, the
turn's title, the time of its newest mention there, then each mention's
sentence); a light card holds that session's first-found turn only (the
light scan stops at another session's first result), `f` its whole set.
`Enter` on that group's header or on one of its turns' headers or mentions
opens that session's reader at that turn (`q` comes back to the card);
`]` `[` do not turn there. Other projects' sessions (`p`), sessions on a
remote host's view and a shell session keep titles and counts only, as
before 1.104.0. It opens light, as `--ref` does without `--full`.
`f` runs the full scan, `p` scans other projects too (again: this project
only), `o` attaches to the session as in the list, `y` copies the ref to the
clipboard (OSC 52). The card's other-projects key changed in 1.61.0: it was
`o`, which now opens the session everywhere in the view. `Enter` on a mention in this session reads
its prompt (in another session of this project: that session's prompt). A shell session's light card shows titles and counts only; `f`
shows its lines.

The line under the tabs names the corpus: `Shell · last N rows`, `Shell · no
shell integration · mentions only`, `Codex`, `X-ray needs the
full dch build` (dch-lite), `X-ray is off for shells (xray_ring = 0)`
(a [block session](#block-sessions) says this too),
`2 Claude sessions run here; X-ray reads one`, `No Claude session found
here`, and so on. A shell's line adds "a terminal's own clear-screen key may
not clear X-ray; run `clear`".

| Key | List | Card / reader |
| --- | --- | --- |
| `Tab` `→` `l` / `Shift-Tab` `←` `h` | the next / previous tab (Prompts, Responses, Refs, Search, Tasks, Memory, Schedules; a narrow window drops the counts, then shows the current tab and the whole neighbours that fit, `‹` `›` where more are) | `←` `h`: back |
| `↑` `↓` / `j` `k`, `PgUp` `PgDn`, `g` `G` | move | move / scroll; reader: at an end, again for the next / previous prompt |
| `]` `[` | | reader: the next / previous prompt |
| `Enter` | read the prompt (Responses: at its answer; Search: at the hit; Tasks: the one that last changed the task, or its card; Schedules: the row's) / open the card (Refs, Memory); Search, typing: search | card: read the mention's prompt (a header's turn; another session of this project: in its reader); Memory: the prompt that wrote or loaded it; Schedules: the row's |
| `/` | filter; Search: type the text to search; Prompts, Responses: a bare number (`/5` `Enter`) selects that prompt, so `Enter` reads it | reader: find in its text (case folded, the matches stand out); `Enter` goes to the first match below the top line |
| `n` `N` | | reader, after `/`: the next / previous match |
| `r` | Responses: the refs in the selected item's lines, the lowest first | reader: the refs in the lines shown, the lowest first ("no refs in view" when none); `j` `k` move, `Enter` opens the card, `q` there comes back to the reader at the same line, `q` or `Esc` closes the list |
| `Ctrl-R` | with a ref typed after `/`: open its card, a row for it or not, its kind hidden or not; other words: search them on Search | |
| `c` | Schedules: open the row's card | |
| `a` | Refs: show / hide the files, commits and URLs | |
| `t` | Refs: show / hide the temp files | |
| `n` | Prompts, Responses: show / hide the auto rows (auto prompts, the task notifications, and compactions) | |
| `a` | Prompts, Responses: hide / show the messages from other agent sessions (Refs: show / hide files, commits, URLs) | |
| `o` | Prompts, Responses, Search, Tasks, Memory, Schedules: attach to the session (in the chord: back to it) | card, reader: the same |
| `f` `p` `y` | | card: full scan, other projects / this project (`p` was `o` before 1.61.0), copy |
| `q` | quit | back |
| `Esc` | clear the filter, else quit; Search, typing: stop typing, the last results kept | back; reader, after `/`: clear the find |
| `Ctrl-C` `Ctrl-D` | quit | quit |

**While attached**, press the detach key (`Ctrl-\`) and then `x` within the
double-press window (`DCH_DOUBLE_TAP_MS`, default 300 ms). The view opens
over the session on its Refs tab, the refs on its screen on top, and the session keeps running
underneath: the attach is kept, never retired. Leaving the view (`q`,
`Esc`, or `o` on Prompts, Responses or in the reader) returns to the session with its screen repainted as it is now,
output that came in meanwhile included (dch-lite has no screen to repaint
from: the program gets a SIGWINCH, as on any re-attach). The `x` is never
typed into the session; keys that arrive in the same read as the `x` (a
paste, a fast burst) reach neither the view nor the session; nor do keys still unread when `o` leaves the view. When the view cannot
open, it says why and waits for a key. That key is dropped, with what arrives after it until a 100 ms pause (1 s inside a
bracketed paste), for at most 2 s: the rest of a paste paused longer, or still arriving 2 s on, reaches the session. The chord is off under `-E` (no detach key) and
with `DCH_DOUBLE_TAP_MS=0` (one press acts at once); the keys then do what
they did before. Over a remote attach (`dch -a host:name`) the chord opens
the view of `host:name`, as `dch --xray host:name` does: its queries dial
their own ctl connections, and the attach connection is kept. Leaving it,
the host resizes the program for a beat so it repaints, and dch serve
1.58.0+ also re-arms the modes the view turned off (bracketed paste, mouse
reporting, the kitty keyboard flags, the alternate screen), as does the
Prosper server from 2.175.0. An older dch serve, or the Prosper server before
2.175.0, only resizes: those modes stay off on your terminal until you attach
again. There is no
`xray_key` setting: the chord takes no key from the program. In the picker,
`x` opens the view too; `X` is kill, which asks first.

A window smaller than 24x8 shows only "X-ray: the window is too small".

`dch --xray host:name` opens the view of a session on another host (dch
serve 1.55.0+), and so does `x` on a remote row in the picker. Every query
runs on the host, each over its own ctl connection. Refs reads the
host's screen with `--read <name> --ansi`, once a second while it shows: on
the host that is one dch and two serve log lines (`ctl --read`, `ctl done`)
a second. The host's text is drawn
as a local session's is, every control and bidi character as `?`. `x` opens the session of the
row it is on, also next to a local session literally named `host:name`. A
host that refuses us, lacks `--xray` or cannot be reached shows its line in
place of the tabs (`dch: <host>: does not support --xray (needs dch serve
1.55.0+)`, ...); `q` leaves with that exit code. When the link drops later,
the status says `live updates stopped (reopen the view for them): ...` and
keeps saying it: Prompts and Refs stay as they were until you open the view
again. A failed screen read takes the "on screen now" group away, unsaid;
it comes back once the host answers.

Exit codes are those of `--json` below: 0 when you quit, 1 for no such
session, 2 for a flag or a stdout that is not a terminal; for a remote host
also 4 (its gate refused us), 6 (it lacks `--xray`) and 7 (unreachable).

### X-ray queries (`--xray`)

`dch --xray <n> --json` prints one JSON object about session `<n>`: its
corpus and a chapter per prompt. A chapter is one prompt (in a shell, one
command) with what followed it, up to the next; the view lists them on its
Prompts (Commands) tab. It runs entirely in the calling process. No
master parses anything, nothing is written to disk and nothing is shelled out.

`<n>` is one of these (checked in this order):
- an agent UUID (36 characters of `0-9a-f-`): the live session whose Claude
  Code has that session id, else the newest ended History record carrying
  it (a Codex thread id is not one: name its session);
- a History record name, `<file>.json`: that ended record, even when a new
  session has taken its name since. It is answered from History only and
  never reads a live ring. A plain shell's `<name>.json` is rewritten when the
  name starts again; it still answers `corpus: "none"`, `reason: "ended"`,
  with the record's directory as its label. A value that is also a live
  session's name, or a record's, is refused as ambiguous;
- a session name: the live session, else that name's newest ended record.

A `<n>` with a `:` is resolved locally first: a live session or a History
record of that name. Only when nothing local matches and the part before the
`:` is a known host (`--hosts`, `remote_hosts`, or a cached remote row) is it
`host:name`. With `--json`, dch first checks the flags and values by its
own rules (exit 2 and nothing sent on a bad one), then runs `--xray <name>` and the other
flags as typed on that host's `dch serve` over [ctl](#control-verbs-ctl). It
writes the host's output and standard error line by line as they come (the
`--follow` and `--ref` streams included) and exits with the host's exit
status. A control character, DEL, C1, bidi control or U+2028/U+2029 the host
sends raw is written as a `\u` escape, and a byte that is not UTF-8 as
`\ufffd` (a CR outside a string, JSON space, is dropped): a JSON line stays
the same JSON, and the host cannot drive your terminal. A host that sends
nothing for 65 s (its own 60 s timeout, plus 5 s; time spent waiting on a
slow reader of dch's output does not count) is a lost connection, exit 7;
`--follow` has no such limit. A partial line the host was writing is dropped
when the link is lost, on a cancel, when the host cuts the answer short and
when the host's dch dies of a signal (`dch: <host>: --xray on the host ended
by signal <N>`, exit 128 + N).
A host line over 16 MiB once escaped ends it: `dch: <host>: unreachable: it
sent a line over 16 MiB escaped`, exit 7. The
host answers by its own release: `--scope`, `--chapter` and the corpus are
the host's. A host whose hello lacks the `xray` token gets nothing and dch
prints `dch: <host>: does not support --xray (needs dch serve 1.55.0+)`,
exit 6. A refusal by the host's gate exits 4, its own refusal of the
request exits 1 (`dch: <host>: <why>`), and an unreachable host or a lost
connection exits 7. Ctrl-C, SIGTERM or a closed standard output cancel the
query on the host, as for the [remote control verbs](#remote-hosts). A
closed standard output shows at the next line the host sends. A `--follow`
of a shell with no ring (dch-lite, `xray_ring 0`) sends nothing after its
snapshot until an agent starts: it runs on until a signal or the session
ends.

`dch --host <h> --xray <n> ...` is `dch --xray <h>:<n> ...` in every form
(the view, `--follow`, `--answer` and `--requests` included), but it never
looks at local names: `<h>:<n>` first looks for a local session or History
record with exactly that name. Only `--host` and `--hosts` go before
`--xray`. `<n>` takes no `:`, and `--requests` needs a name here; else exit 2.

`dch --xray host:name --requests --json` holds one warm connection to the
host for many requests, one at a time: it is how a client such as Prosper
asks a remote session one question after another without dialling each
time. It takes `host:name` and `--json` only; a local name exits 2 (see
`dch --xray --requests --json` below for this host's sessions). On connect it writes
`{"schema":1,"ready":{"ops":[...]}}`, the host's ops. Then each line on
standard input is a request, as NDJSON:
- `{"req":N,"argv":["--ref","#831","--full","--json"]}`: the flags after
  `--xray <name>`, `N` from 1 to 2147483647. Only the request forms are
  taken: `--json` (with `--recent` when `ready` lists `xray-recent`), `--ref` (with its `--scope`, `--full`, `--budget-ms`, `--no-github`),
  `--search` (with `--scope`; `["--search","push retry","--scope","project",
  "--json"]`, one answer per request, the bytes `dch --xray <n> --search
  ... --json` writes on the host), `--since` (#516), `--chapter`,
  `--clear`, `--tasks`, `--memory`, `--schedules`, `--prompts`, `--refs`
  (with `--limit`) and `--questions`. A request
  without `--json` is refused, so there is no text answer here. dch checks them by its own rules first; any
  other form (`--follow`, `--requests`, the view, an unknown flag) or a bad
  value is answered `{"req":N,"stderr":"dch: ..."}` and
  `{"req":N,"exit":2,"why":"refused"}`, and nothing is sent.
- `{"cancel":N}`: stops request `N` on the host. Nothing is written when
  `N` is not running. While dch is still dialling for `N`, the cancel ends
  it at once with exit 2 and `"why":"cancel"`, and so does the end of
  standard input, for `N` and any request sent after it.

Each line the host writes comes back as `{"req":N,"line":<the line>}`, the
line byte for byte (a line that is not one JSON object comes as a JSON
string, a NUL in it as `\u0000`); each standard-error line as
`{"req":N,"stderr":"..."}`, escaped. Output and standard-error lines come
in the order the host sent them.
Every request ends with exactly one `{"req":N,"exit":E,"why":W}`: `E` is
the host's exit status, `W` is `null`, `"cancel"`, `"cap"` or `"timeout"`
(the host cut it short; `"cap"` with exit 2 also when one host line is more
than dch carries: over 8 MiB, or over about 2.67 MiB as a standard-error
line or a line that comes as a string; dch then closes the connection and
dials again, unseen), `"busy"` (exit 1: a request was already running;
the running one goes on; one that reuses the running one's `N` gets it as
`"req":null`), `"refused"` (exit 2 as above, or the host refused it: 1, or
4 by its gate) or `"lost"` (exit 7: the connection dropped while it ran, or
the host sent nothing for 65 s; a partial line the host was writing is
dropped). A line that is no request gets the same `refused` pair with
`"req":null`; an end line with `"req":null` ends no request. A blank line is skipped, a line over 64 KiB refused. On a host
without `ctl-cancel` a cancel closes the connection and dch dials again,
unseen. After the host's idle close (5 minutes) or a lost connection, the
next request dials again. A dial that fails stands for 5 s from its end:
a request in that time ends at once, without a dial, with the same
standard-error line and end line (`"lost"`, or `"refused"` with 4, 6 or 1);
the first request after it dials again. End of standard input closes the connection and
exits 0; a request still running then ends `"why":"cancel"`. With no
connection at the start, dch writes one `{"schema":1,"exit":E,"stderr":...}`
line, prints the message on standard error and exits `E`: 6 for a host
without `xray`, 7 unreachable, 4 refused by the gate.

`dch --xray --requests --json`, with no session, is the same for this
host's sessions: one resident reader (one per client, such as Prosper's
drawer) that answers without a `dch` spawn per ask. It takes `--json` only
(anything else exits 2). It writes `{"schema":1,"ready":{"local":true}}`,
then reads asks, one JSON object per line on standard input:
- `{"req":N,"argv":["<n>","--schedules","--json"]}`: `argv` is what would
  follow `dch --xray` in the one-shot, the session among the flags, `N` from
  1 to 2147483647. The read forms only: the snapshot (`["<n>","--json"]`,
  with `--recent` too, never a kept one),
  `--tasks`, `--memory`, `--schedules`, `--questions`, `--ref`, `--search`,
  `--since`, `--chapter`, `--prompts`, `--refs`, with their own flags and
  `--perf`; `--json` required. `--follow`, `--clear`, `--answer`,
  `--requests`, an unknown flag, a second session, a bad line or a line over
  64 KiB is answered `{"req":N,"stderr":"dch: bad request..."}` and
  `{"req":N,"exit":2,"why":"refused"}` (`"req":null` when the line has no
  valid `req`), and the reader goes on.

Each ask's answer is its one-shot's standard output, each line as
`{"req":N,"line":<the line>}` (byte for byte; a line that is not one JSON
object as a JSON string), then its standard-error lines as
`{"req":N,"stderr":"..."}`, then one `{"req":N,"exit":E,"why":null}`, `E`
the one-shot's exit status. Asks run at once, up to 8 at a time (past that,
standard input waits), each in a fork of the reader (no exec), so a slow
one (a `tasks_command`, a big transcript's first read) holds no other ask
back: answers come as each ends, not in ask order. A `--questions` ask is
the one-shot's, its kept answer and `"stale"`/`"refreshing"` keys included.

The reader keeps, for the last 4 sessions asked, a live Claude session's
last clean snapshot, `--tasks` and `--memory` answers, and answers the same
ask from it, with no fork, while the session's Claude (its pid and session
id) and its transcript (device, inode, size and mtime in nanoseconds) are
unchanged, for 10 s at most (the commands, the memory directory and the
snapshot's `other_projects`, other sessions' count, change apart from the
transcript). A kept answer costs one master query and two `stat`s; with
`--perf` its perf line has `exec_ms` 0 and the time from the ask
(`exec_ms` 0 is not the contract for telling a kept answer: use `kept_ms`).
A kept answer's end frame carries `"kept_ms":A`, `A` the whole
milliseconds since the answer was produced (`{"req":N,"exit":0,"why":null,
"kept_ms":3120}`); the key is only on a kept answer and is absent on a fresh
one (a fork, or a `--schedules` ask, which is never kept); the `line` and
`stderr` frames are the one-shot's either way. A
`--schedules` ask resumes the schedules decode the reader keeps (or the
one the last one-shot saved), reads only the bytes appended since, up to
4 MB, and prints the block again in the reader, so
`.claude/scheduled_tasks.json` and expiry are as of the ask; a bigger
tail, a truncated or replaced transcript runs the one-shot. The snapshot
after a change runs the one-shot. Any
other ask, a shell, a
Codex or an ended session's, runs every time. End of standard input exits
0 once the asks running have answered.

The corpus:
- **Claude Code.** The chapters come from the session's transcript
  (`<config>/projects/<dir>/<session id>.jsonl`). The file is found by one
  directory listing and must be the only regular file of that name, in a
  real directory: a symlinked `<dir>` is not followed. With two or more,
  the answer is `corpus: "none"` and `project` is the session cwd's key.
  - It is opened with `O_NOFOLLOW` and must still be the file the lookup
    saw. A transcript that is there but cannot be opened (permissions, an
    I/O error) exits 3.
  - It is read in 1 MiB chunks: the first 16 MiB and the newest 256 MiB.
    Past that, `complete` is `false` with `why: "range"`. So it is when the
    file shrinks during the read, or when more than 5000 chapters were
    found (the oldest go). `--ref` reads the middle too (see `--ref`'s
    Range).
  - A line over 1 MiB or over 100000 JSON tokens counts as one failed step.
- **Codex.** A live Codex in the session (the first process named `codex`
  below the session's shell) answers from its rollout: `corpus: "codex"`,
  `mentions_only: false` (#657; before it, always `true`, Prosper's label
  "Codex · mentions only"). Its chapters are its user turns and compactions;
  its refs are mentions and definitions. `session_id` is the Codex thread id.
  - The thread comes only from Codex's shell snapshots,
    `<CODEX_HOME>/shell_snapshots/<id>.<n>.sh`. Exactly one UUID-named
    snapshot must export the session's `DCH_SESSION` (and its bridge marker,
    when the Codex has one). It must be yours and not group- or
    world-writable. A snapshot last written more than 2 s before the Codex
    started is an earlier Codex's (one that died mid-turn, or an earlier
    session of the same name; Codex writes its own at its first turn) and
    is skipped, unless the Codex was started as `codex resume <that id>`
    (#811). No snapshot, two thread ids, or a Codex outside the
    session's master that carries the session (the shared app-server daemon)
    answer `corpus: "none"` with `session_id: ""`, never the newest rollout.
  - `CODEX_HOME` is the Codex process's own, else its `HOME`'s `.codex`. It
    must be absolute with no `..` component, or nothing under it is read.
  - The rollout is found by names only: `sessions/YYYY/MM/DD`, newest first,
    at most 400 day directories and 400 year and month directories, a file
    whose name ends `-<id>.jsonl` or `-<id>_<rollout id>.jsonl` (a reverted
    thread), or either name plus `.zst` when the plain file is not beside
    it (Codex compresses a rollout untouched for 7 days and keeps only the
    `.zst`; a plain `.jsonl` wins, as in Codex). It must be the only one, a regular file
    that is yours and not group- or world-writable, under real directories (a
    symlinked day directory or file is not followed); otherwise the answer is
    `corpus: "none"` with the id. It is opened and read like a Claude Code
    transcript, with the same limits.
  - A `.zst` rollout is decoded (zstd, streamed, at most 1 GiB out) once
    into a private copy, `$TMPDIR/dch-zst-<uid>/` (0700, files 0600, named
    by the `.zst`'s device, inode, size and mtime), and that copy is read.
    The copy is reused, so chapter anchors hold from one query to the
    next; Codex never rewrites a compressed rollout. The cache is bounded:
    each use sets a copy's mtime, and each new copy drops the copies (and
    stray `.dec.*` temp files) unused for 24 hours, then the least recently
    used ones past 4 or while the copies together exceed that 1 GiB. A bad or truncated
    frame gives what decoded before it with `complete: false`, `why:
    "corrupt"`, or, when nothing decoded, `corpus: "none"`, `reason:
    "corrupt"`; a copy cut at 1 GiB has `why: "range"`. `--ref` and `--search` print
    `dch: the Codex rollout is <reason>` before `no x-ray corpus`.
- **Ended Codex** (#656). A History record that kept a Codex thread id and
  `CODEX_HOME` (`"codex":{"thread_id","home"}`, #655) answers from that
  thread's rollout, found and read as above: `corpus: "codex"`, `live:
  false`, `session_id` the thread id. `--ref`, `--search`, `--chapter`,
  `--tasks`, `--memory` and `--follow` (its one snapshot) read it too. No
  rollout (or two for the id) is `corpus: "none"`, `reason: null`, with the
  thread id.
  - A user turn is a `response_item` user message, its text parts joined.
    The parts Codex adds itself (its `AGENTS.md` instructions, and any part
    wrapped in one tag, as `<environment_context>` or an `<image>`
    placeholder) are left out; a message of only those is no turn. A
    `compacted` record is a `compact` chapter, and its summary is prose.
  - Assistant text uses the prose rules. Tool calls (`function_call`
    arguments, `custom_tool_call` input, `local_shell_call` action) and their
    outputs use the code rules, with the tool clips. Developer messages,
    reasoning, every other `event_msg` (a user turn's and an answer's twins
    among them, so a turn counts once) and any other record type give
    nothing.
  - Definitions (#657) follow the rule for a Claude tool result paired with
    its call: a shell command's output defines as a `Bash` result does (a
    file read with `cat` as Claude's `cat`), any other call's output as a
    generic tool's, and a failed one defines nothing. A patch (`apply_patch`,
    a `FileChange`) is a write, as Claude's `Edit`: no definition. The source
    is the `event_msg` `item_completed` record (paginated rollouts):
    `CommandExecution` (`command`, `aggregated_output`; failed when
    `exit_code` is not 0) and `McpToolCall` (`result`'s text; failed with an
    `error` or `isError`). Its `id` is the call's `call_id`, so a call that
    also has a `response_item` output defines once; code mode's inner calls
    exist only as these items, and their output gives its mentions too. A
    rollout without these items (legacy) pairs `function_call` with
    `function_call_output` by `call_id`; the exit status is the output's
    `Process exited with code N` (`exec_command`) or `Exit code: N`
    (`shell`), and the body after its `Output:` line is what defines. Codex
    cuts a persisted command output past 64 KiB in its middle (`... command
    output truncated for persistence ...`): the kept head defines as a
    clipped Claude result does, and D2 (a whole JSON value) is off for it.
  - Rollouts are read as Codex 0.151 to 0.167.2 writes them (a `timestamp`,
    `type`, `payload` line; the `item_completed` fields checked against the
    0.167.2 source). `project_label` is the Codex process's cwd, or
    the rollout's last `cwd` when that cannot be read; file refs resolve
    against the rollout's `cwd`.
  - Nothing in the Codex directory is run or written.
- **Shell.** The chapters come from the [ring](#shell-output-ring-x-ray)'s
  OSC 133 marks: one per typed command block (`A`, `B`, then `C` with client
  input since that `B`, or a line typed ahead, and a non-blank command). A
  `B` or `C` inside an open `C`..`D` orphans that block: it gets no chapter.
  Without marks there are no chapters (`mentions_only: true`).
  - A command typed ahead (sent while the one before it still runs, or one
    `--send` holding several lines) gets its own chapter too. Its `C` has no
    client input since its own `B`, so it counts only when the text between
    its `B` and `C` on the screen is exactly a line the client sent that no
    earlier block used. A line edited before its Enter (backspace, arrows,
    tab completion) does not match and gets no chapter. A line typed at the
    prompt (client input since its `B`) counts the same way: its `B`..`C`
    text must be that line, and each later line of it must end a row (after
    a `> ` prompt). A right prompt after the line and spaces at its end do
    not count. Only a line with an editing key is taken as the screen shows
    it, since history and completion change it. The first command after
    `--restart` (no `B` seen yet) counts when the row above the cursor ends
    with a typed line (the line's rows, when it wraps). A `C` with none of
    these is read as forged by output: a program that prints marks gets a
    chapter only for a block whose text is a line the user typed, once per
    line, or for a block it holds open while the user types a line with an
    editing key. So a program that prints `A` and `B` and then waits while
    the user types a line gets that line's chapter (the terminal echoes the
    line after its `B`), and the shell's own run of the line gets none: the
    screen cannot tell a program's echo from a shell's line editor. The title is the typed
    line; a `C;cmdline=` in the mark is ignored.
  - Rows, and the marks on them, enter the ring only when they scroll off
    the primary screen. So the commands still on the visible screen (in a
    fresh shell or after a `clear`, up to a screen's worth) have no chapter
    yet, and with none older the answer says `mentions_only: true`.
  - A query also reads the current primary screen, after the ring: its rows
    (soft wraps joined, blank ones dropped) count as output, so a ref still
    on screen is found by `--json`, `--ref` and `--follow`. They carry no
    marks yet, so they give no chapter and no definition, not even the
    chapter of the command whose output ends the ring. For the count they
    stay with that command until a row that starts with its prompt (then a
    space, or the row's end), which starts the next command, so a ref counts
    the same before and after its rows scroll. A prompt that changes between
    commands (a new directory in it) or is longer than 255 bytes starts no
    command there. A row a grow pulled back on screen is in the ring
    already and is not read again. A line soft-wrapped across the screen's
    top edge is read as two, its head from the ring, until it scrolls: a ref
    across that wrap is missed until then. A screen read that fails (no answer
    within 2 s, a busy or vanished master) or comes back cut (a screen over
    2 MB keeps its tail; its first row is dropped) makes the answer
    `complete: false` with `why: "range"`, and `--ref`'s `partial: true`.
    `--ref`'s light mode waits for the screen only as long as its budget
    lasts (`why: "budget"`). Rows that scroll into the ring between its read
    and the screen's are read from the ring and the screen read again, up to
    3 times; a shell that still scrolls then gives `why: "range"` too.
    A screen row's `offset` is a provisional seq:
    the row gets another one when it scrolls into the ring, and a later
    ring row can take this one. Their `at` is the
    time of the read, not the time the row was written: two queries a
    second apart can give the same row different `at` values. While the alternate
    screen is active (vim, less), neither screen is read: the answer is the
    ring's alone, with no error and no `why`, and the screen's rows come back
    once it exits. A master started by an older dch answers from its ring
    alone until `dch --restart`.
  - `lines` counts the rows read: the ring's, plus the screen's when it was
    read.
  - `complete` is `false` with `why: "range"` when the ring has evicted rows
    or holds a gap. The master reports evicted rows itself (a status bit, reset
    by a clear), so the querying process's `xray_ring` does not matter. A dch
    1.43.0 master has no such bit: there only a gap, a lost range or a cut
    first row says so.
  - The ring is read 1 MiB at a time, and only up to its tail as it stood
    when the read began. A query stays under 16 MB whatever `xray_ring` is.
- **None.** An ended or History shell (`reason: "ended"`), dch-lite
  (`"lite"`), `xray_ring 0` or a [block session](#block-sessions) (`"off"`), a Claude session whose transcript is
  gone, or a Codex with no thread id or rollout (`reason: null`); a Codex
  whose only rollout is a `.zst` that decodes to nothing (`"corrupt"`). An
  ended Codex whose
  History record has no thread id answers as an ended shell (`reason:
  "ended"`).
  - **`claudes`.** Only while a shell's ring is paused for an agent: how many
    live Claude Code sessions dch found under the session. X-ray reads one:
    `2` or more means several unrelated ones run there; `0` means it found
    none (its record is out of this process's `HOME` or `CLAUDE_CONFIG_DIR`).
    Also in a `--follow` snapshot of one Claude's transcript while other
    Claudes run beside it (`2` or more): the follow keeps that transcript.
    Readers that do not know the field can ignore it.

```json
{"schema":1,"session":"api","session_id":"0b1f6a52-4c1e-4d7a-9a51-2f6d8c3e7a10",
 "live":true,"corpus":"claude","reason":null,"available":true,
 "mentions_only":false,"lines":null,"complete":true,"why":null,
 "project":"-home-me-api","project_label":"/home/me/api","other_projects":0,
 "chapters":[{"anchor":"f3a41c:0","offset":0,"i":1,"at":1794304860,
   "title":"Fix the flaky build","kind":"prompt","partial":false,"error":true}],
 "chapters_evicted":false,"refs":[],"dropped_keys":0}
```

(Printed on one line.)
- **`other_projects`.** How many other sessions of this store have a
  transcript or a live Codex rollout in another project dir: what `--ref
  --scope all` would add.
  Counted from names only; nothing is opened.
- **`session_id`.** The agent UUID for Claude Code, the thread id for Codex
  (`""` while it has none), the ring's id (`m` + 16 hex) for a live shell,
  and the record name for an ended shell.
- **Chapters.** Oldest first; at most 5000 (the newest).
  - `anchor` is opaque: `f<inode>:<offset>` for Claude Code and Codex,
    `s<seq of the prompt record>` for a shell.
  - `kind` is `prompt`, `command` or `compact`.
  - `title` is at most 120 Unicode scalars.
  - `auto` (`true`) and `summary` are there only on a Claude Code prompt that
    the harness wrote, not the user: one made wholly of
    `<task-notification>` and `<system-reminder>` blocks. `summary` is the
    first notification's `<summary>`, else its `<event>`, made as a `title`
    is (whitespace collapsed, at most 120 scalars); it is left out when
    there is neither. The `title` stays as it was. Any other chapter has
    neither key. At most 256 KiB of summaries is held at a time: past that,
    the oldest auto chapters give theirs up (they keep `auto`).
  - `peer` is there only on a Claude Code prompt that another agent sent,
    not the user: its record's `origin` says so (`"kind":"peer"`); text
    alone never does. It is the sender's name, made as a `title` is, or
    `""` when the name is empty, a path, or a bare id (12 or more hex
    digits). A subagent's hand-back is also `auto`, its `summary`
    `subagent <name>: <the report's first line>`, its `title` the report's
    first line. A message from another session is a plain prompt whose
    `title` is the message's first line. Neither shows the wrapper Claude
    Code puts around the message, the sender's socket path or its ids.
  - `response`, `response_offset` and `tools` are what Claude Code's Focus
    view shows of a turn, on a Claude Code or Codex chapter. `response` is
    the turn's last assistant text after its last tool result (thinking and
    subagent text never). Up to 2048 bytes it is whole; a longer one keeps
    its first and last 1024 bytes, never cut inside a UTF-8 character, with
    a line holding only `…` between (`head\n…\ntail`, 1.93.0; before, the
    first 2048 bytes), and adds `response_cut` (`true`) and
    `response_cut_chars`, the Unicode scalars left out. `response_offset` is the byte offset of the
    line that holds it. A turn still running has neither; its `tools` is
    there. `tools` is one line: the calls per tool, most used first, six
    names then `+N more`; an edit tool (Edit, MultiEdit and Write; Codex's
    apply_patch) adds its files and lines, as `Edit 3 (2 files, +40 -12),
    Bash 5`. At most 2 MiB of responses is held: past that, the oldest
    chapters give theirs up (they keep `response_offset`). A prompt sent
    while a turn runs (Claude Code delivers it into that turn) starts a
    chapter of its own; an earlier chapter of that turn with no response of
    its own shows the turn's `response` and `response_offset`, and adds
    `response_from`, the anchor of the chapter that holds them (#615).
  - `tell` and `reply` (#978) are there only on a message told to a Claude
    Code session with `dch --tell`. `tell` is `{"id","kind"}`, on a `peer`
    whose sender is `operator (dch tell)` and whose text begins with
    `<kind> message <id> from the operator` and `,` or `.`; the text alone
    never makes one. Such a message is always a chapter of its own, and its
    `title` is the first line of what follows `Text: `. `reply` is the first
    main-thread assistant text after the message in the transcript (thinking
    and subagent text never), cut as `response` is (then with `reply_cut`
    and `reply_cut_chars`); `reply_offset` is the byte offset of its line.
    Unlike `response` it is there while the turn still runs and stays when
    tools run after it. Several messages told before one text each get it.
    There is no `reply` when the turn ended without a text, a prompt started
    a new turn first, or part of the transcript between the two was not read
    (a file over the range caps). Replies count into the 2 MiB of responses:
    the oldest chapters go first, each with its `response` and `reply` at
    once, and keep both offsets.
  - `reply_summary` (#994) is beside `tell` when Claude went to work, or
    ended its turn, with no `reply` yet: the summary of Claude's thinking that
    the terminal shows as a paragraph too (Claude Code's setting
    `showThinkingSummaries`; its records say `"thinkingDisplay":"summarized"`).
    It is the last one before a main-thread tool call or the turn's end, comes
    with that line and stays as it is: later thinking and tools do not change
    it, and a `reply` that comes later stands beside it. A text before the tool
    call, or a new turn with no turn end recorded before it, leaves it out, and
    a thinking with no summary or a subagent's never gives one. A message told
    after that thinking waits for its own. It is cut (`reply_summary_cut`,
    `reply_summary_cut_chars`), counted and given up as `reply` is;
    `reply_summary_offset` is the byte offset of the thinking's line. A client
    may read it aloud when there is no `reply`.
- **`refs`.** The refs the corpus mentions (see [Refs](#refs)), at most 2400
  keys, each kind in a room of its own: 300 tickets, 400 issues, 500 pull
  requests, 250 commits, 350 files, 200 URLs and 400 terms, so files,
  commits, URLs and terms never push out a pull request, an issue or a
  ticket. In a full room the
  ref whose latest mention is the oldest goes. A ref that went and is
  mentioned again comes back with the mentions since (its `count` starts
  again). The keys out of the index are counted in `dropped_keys` (a name
  or bold candidate that was never listed is not), exactly up
  to 32768 distinct keys and as a lower bound past that. `[]` for corpus
  `none`. Before 1.62.0 the first 2000 keys seen stayed and every later one
  was dropped.
- **Size.** The object is capped at 4 MiB: past that, the copies of a
  shared turn response (chapters with `response_from`) go first, oldest
  first (`response_from` stays), but on a chapter with a `reply`; then the
  oldest chapters' own `response` texts, a chapter's `reply` with it (the
  offsets and `tools` stay; a text goes only once every copy of it has);
  then
  `refs`, from the end of the list, each counted in `dropped_keys`; then the
  oldest chapters go. `why` is `"output"`.

**The small object (`--recent`, 1.316.0, #982).** `dch --xray <n> --recent
--json`, and `--recent` with `--follow` (its `--tasks`, `--memory` and
`--schedules` too), is for a slow link such as a phone's. The object has the
same shape, with `"recent":true` before `chapters`:
- `chapters` has the newest 10; also, when older than those, the newest that
  is not `auto` (the work a client names) and each one with a `tell` whose
  `at` is in the last 10 minutes (a client that comes back finds its message
  and the `reply`). They are in the usual order, each as without the flag.
- `refs` is `[]`, and nothing a shell's commands printed is in it.

What not to conclude from it:
- `refs: []` does not say that the session names no ref, nor `dropped_keys: 0`
  that none was left out. Ask `--refs`, `--ref` or the object without the flag.
- The chapters are not all, and can have gaps: a chapter's `i` is its number
  among all of them, so two neighbours here need not be neighbours there.
- `complete`, `why`, `lines` and `chapters_evicted` speak of the corpus
  that was read, as without the flag, never of what `--recent` left out.
- `response_from` can name a chapter that is not in it (the `response` itself
  is there).

`--recent` takes `--json` and `--follow` only: with `--ref`, `--search`,
`--chapter`, `--clear`, `--since`, `--questions`, `--answer`, `--prompts` or
`--refs`, or with `--tasks`, `--memory` or `--schedules` without `--follow`, it
exits 2. A remote host needs `xray-recent` in its `ops`, else exit 6 and nothing
is sent. A dch before it exits 2 on the flag.

`dch --xray <n> --clear --json` empties a live shell session's ring through
the master's control socket. Nothing is typed into the session. It prints
`{"schema":1,"session","session_id","corpus","ring_cleared"}`.
- **Screen.** A clear blanks the mirror too, as ⌘K does: the master feeds
  ED 2 and ED 3 into its terminal mirror (never into the pty). `--read`,
  `--read --recent` and the next attach's replay then show an empty screen
  and no scrollback. A client attached at that moment keeps showing the old
  screen until the program repaints. Only a live shell ring is cleared this
  way; see the next point.
- **Resolution.** Here `<n>` is first matched as a live ring's exact
  `session_id`, then as a name. A `session_id` match asks each live master
  for its ring's header only, never its records (a dch 1.43.0 master sends one
  reply of records, which is dropped unread). The ring is cleared only if it
  still carries that id.
- **Agent sessions.** A Claude Code or Codex session has no ring:
  `ring_cleared: false`, with `corpus` `"claude"` or `"codex"` and its id (a
  Codex with no thread id: `"none"` and `""`). So it is with `xray_ring 0` and while an agent
  runs in a shell (the ring is paused). Then nothing is cleared: the
  screen and scrollback stay, for `--read`, attach replay and the say gate.
  Once that agent has exited the ring runs again: a clear right after is a
  real one, with no wait for the next record tick.
  A master asked to clear anyway (an older client) ignores it there.
- **Failures.** An ended session or a History record exits 1 with
  `dch: no such session`, as does a master that hangs up mid-request,
  before or after the clear. A dch-lite master exits 1 with
  `dch: no x-ray corpus`.

#### Refs

A ref is an issue (`#831`, `dch#120`), a pull request (`o/r#7`), a ticket
(`PROJ-12`, not `UTF-8` or `SHA-256`), a commit (7 to 40 lowercase hex with a
letter and a digit), a file path (`src/main.c:12`, keyed absolute against the
session's cwd; `~/` is kept as written with `..` at `~` dropped, `~user/` is no
path, and a relative path seen before any cwd is none) or a URL (a GitHub
issue or pull URL keys as `owner/repo#n`,
a commit URL as the commit; only one that starts exactly `https://github.com/`
does, so `https://GitHub.com/o/r/pull/7` stays a plain URL, as Prosper's pull
links validate it). Numbers have set lengths: a bare `#n` takes 2 to 6 digits
(`#5` and `#0` are none, `#00` is one), `repo#n` and `owner/repo#n` 1 to 7
(`dch#5` and `o/r#0` are refs), a ticket 1 to 6, a GitHub URL 1 to 9.
A term (shape `term`, 1.93.0) is a CONST_CASE or snake_case identifier of 2
or more parts and 4 to 64 characters (`ERR_LEDGER_SKEW`,
`test_retry_timeout`; not `Merged`, `foo`, `a_b`, `Foo_Bar`, nor a part of a
path, a URL or an email), or a code span of 2 to 64 printable ASCII
characters with no blank, at least one letter and 2 or more parts (a
character that is not a letter or digit, or a lower-to-upper hump:
`` `shadow_mode` ``, `` `fooBar` ``) that is no other ref in
prose (`` `#412` `` and `` `src/a.c` `` stay what they are; `` `foo` `` and
`` `1234` `` are nothing) and is not code: a flag (`` `--json` ``, `` `-v` ``),
a `K=V` assignment (`` `RETRY_MAX=3` ``), a call (`` `parseN()` ``,
`` `foo(x)` ``) or a bare filename (a name of letters, digits, `_`, `.`, `-` whose last extension is a
common file one: `` `README.md` ``, `` `docker-compose.yml` ``, or a lowercase dotfile: `` `.env` ``, `` `.env.local` ``) is no term; `` `process.env` ``, `` `os.path` ``,
`` `github.com` `` and `` `v1.2` `` stay terms. Terms come from prompts, assistant text and
compact summaries only: never from tool input or output, a notice, a harness
prompt (a task notification) or a shell's ring, and the view's on-screen
scan does not look for them. They count against a text block's 128 like
any ref. `--ref ERR_LEDGER_SKEW` asks for a term; one only a code span makes
is asked for in its backticks (``--ref '`fooBar`'``). `--ref term:<key>` asks
for a term by its `refs` key, as the view does: `--ref term:Mirela` for a
name (its case exact), `--ref 'term:shadow mode'` or `--ref 'term:Shadow
Mode'` for a bold phrase (any case; a one-word bold is found in the case
asked).
Since #460 two more kinds are terms, from the same prose, listed only once
they are said in 2 or more turns (a one-off is emphasis): a capitalised word
of 3 to 32 ASCII letters whose second letter is lowercase (`Mirela`,
`Tailscale`, `GitHub`; never an acronym like `API`, `JSON`, `PRs`) that is
not at a sentence, line, list item, heading, quote or table cell start, not
part of a path, identifier or call (`Foo_bar`, `x.Baz`, `Bar()`), not
followed by `:` or a number (`Step 3`, `Nov 25`, `[Image #2]`), not beside
another capitalised word (Title Case: `Claude Code`, a heading), not an `-ing` or
`-ed` word of 5+ letters the prose also says lowercase (`Solving` beside
`solving`; `Beijing`, `Alfred` stay), not in a short stoplist (sentence words such as
`The` and `Then`, days and months, keys such as `Enter` and `Ctrl`,
booleans, the UI words `Preferences`, `Trash` and `Intent`), and said capitalised more often than lowercase in the session's
prose (`Edit` beside `edit` is a common word); and a `**bold**` phrase of 1
to 4 words and 2 to 40 printable ASCII characters ending in a letter or
digit, that is no label (`**Why:**`, `**Why**:`, `**Next** — text`, a bold
that is the whole line; `- turn on **shadow mode**` is a term), holds no
version-shaped word and does not start with a number (`**v2.1.0**`,
`**1.5x**`, `**3 tries**`; `**V8 isolates**`, `**2FA setup**` and
`**phase 2 rollout**` are terms, and a backticked `v2.1` stays one), not
stopwords only (emphasis such as `**not**`, `**all**`, `**exactly**`,
`**without**`), not one word the prose also says plain (`**important**`
beside `important`) unless the session also has that word as code, in a
code span, a Bash command's unquoted words (a quoted word, even one, is
prose), a `sh`, `bash`, `shell`, `zsh`, `console`, `shell-session` or `sh-session` fence (the last
three: their `$ ` lines) or a tool's file path, as tool names are (`**ripgrep**` beside
`ripgrep` and `` `ripgrep` `` stays a term); a flag (`--required`), a word
after `!` or `=` (`!important`, `--mode=mandatory`) and a path's directories
(`docs/optional/a.md`) are no code. Known limit: a code word that is also
everyday English still lists the bold as a term, such as `echo instead` or a CSS
value (`display: none`), not one capitalised word
(that is the name rule's) and holds no other ref (`**PAY-219 rollout**`
stays the ticket). Neither is taken from harness text: a `<system-reminder>`
block in a prompt or compact summary (tool lists, hook context). A bold phrase keys lowercase (`**Shadow Mode**` and
`**shadow mode**` are one term) and shows its newest spelling. Since #624 a
name is not listed when it is the session's own directory's (the basename of
the cwd of the earliest line read, any case: `Prosper` in `~/prosper`; an exact
match, so `ProsperApp` stays), nor when it is said in more than 35% of the
session's turns (all the turns read, with or without a ref) and in more than 10 of them (said everywhere, it marks
nothing); a session of 10 turns or fewer keeps every name. Since #630 a
name said often but under that share stays: it is a main character and
leads the list (`Mirela` in 11 of 100 turns, `Mac` in 9% of them).
Such a name stays in the index, unwritten, as a one-turn name does. These two take
their own index room (300) and their own 128 a text block, so they never
push out another ref. When that room is full its oldest one-turn candidate
goes first, so one-off capitals never push out a listed term, and such an
unlisted candidate is not counted in `dropped_keys`. The trade-off of the
room: a name said once and again only after more than 300 newer one-offs
(`Mirela` in turns 1 and 202 with 400 one-off capitals between) is lost
and never listed. A number
keys as written: `#00012` and `#12` are two refs. A bare `repo#n` needs a repo of at least 3
characters that starts with a letter, ends with a letter or digit and is not a
glue word or standard (`issue#12`, `step#3`, `PKCS#12`, `PR#831`, `a#12` are
none; `pre-#831` is the issue `#831`). A ref needs a word boundary on both sides,
Unicode-aware: `#831é` is none. Prompts and assistant text use every rule outside code spans and fences;
tool input and output, and a shell's ring, use the code rules only (URLs,
`owner/repo#n`, paths with a line number, commits), so a bare `#831`
mid-line in output is no ref. A prompt, an assistant text and a compact
summary are scanned whole (1.93.0; a line over 1 MiB is not read at all).
Other texts are clipped before the scan: 6000 Unicode scalars of a notice and
of a Bash command, 3000 of tool output, 240 per tool field. A shell line (rows joined at soft wraps, at most 64 KiB) gives at most
128 mentions, and so does a text block: past 128 the newest 128 are kept.

Each entry of `refs` carries `key` (`<shape>:<text>`), `shape`, `text`,
`full` (a commit's hex as written), `project`, `count`, `last_offset`,
`defined`, `definitions`, `title` and `underline` (defined, or counted at
least twice). `last_offset` (1.62.0) is where the ref's latest mention is,
as a chapter's `offset`: the byte offset of its line in a Claude Code
transcript or a Codex rollout, the seq of its record in a shell's ring (on
the screen, a provisional seq). A larger one is a later mention; the list
keeps its order (by `count`, then the first seen).
`count` is per Claude or Codex mention, per shell block with OSC 133 marks,
and per row without. A term's one definition is its first mention's
sentence (from past the last `. `, `! ` or `? ` before it to the first after
it, on its line, at most 600 scalars): a `definition` line with that
sentence as `title` (120 scalars) and `passage`, `"rule":"term"` and
`"source":"first mention"`, written before the file's mentions and counted in
its tally; light `--ref` takes the earliest mention it read (it may stop
before the file's first), `--full` the file's first. It counts as a definition, so `define_command` does not run
for a term the transcript mentions. `defined` in `refs` stays false for a
term. Any other definition comes only from a paired tool result or a finished,
typed shell block that did not fail: a heading (`# #831 Agent panes`), a
`#831` line with `title:` within 3 lines, a JSON object or array with a number
or id and a title (the whole tool result, up to 256 KiB, not the 3000-scalar
clip), or a `--title` on the command with its ref on the command line or in
the output. On the command line the ref is a word by itself that does not
follow an option (a word starting with `-`; one with `=`, like `--title=T`,
carries its own value and does not count); a ref inside a longer word
(`--body "Fixes #9"`, `--opt=#9`) does not count, and with none left the
output defines. A create command (`gh pr create`, `gh pr new`,
`gh issue create`, `gh issue new`) takes its ref from its output only: what it
creates has no number until it prints one. gh's repo flag (`-R o/r`,
`--repo o/r`, `--repo=o/r`) may come before or after `pr` or `issue`; any other
word there makes it no create. A gh alias for a create is not recognised: dch
does not run gh. A backquote ends a command here as `$(` does, and a
`--title` the shell expands (`--title "$T"`, a backquote in it) is no title,
nor does the output define by it. gh's `-t` counts as `--title` only after
`pr` or `issue` with `create`, `new` or `edit` (on `gh pr merge` it is the
merge commit's subject), and no flag after `--` counts. Weakest of all (rule `D5`), in such a result and in the agent's own replies (not the user's): a line of at most 120 bytes, not in a fence, that names one ref (not an issue or pull) and ends in `:` (blanks, `**` or `__` after it too), as `Decision for you (OQ-185):`; its title is the line before the `:`, its passage the non-blank lines after it, up to 6, to a blank line, a heading or the next such line, and with no line after it it does not define. It shows only when no other rule defines the ref anywhere `--ref` reads (then only the first, written just before `done`), and never replaces another rule's title in `refs`, which reads only this session's definitions (`--ref` looks project-wide, so it can show another session's definition where `refs` shows the lead-in's title). An orphan result, a forged or orphaned shell block, an error,
a fence, a diff, a listing command (`rg`, `grep`, `ls`, ...), a file printed
from outside the cwd, a heading with an empty title, and more than 3 headings
of one shape never define. The command counts in every simple command of it
(split at `;`, `&`, `&&`, `|`, `||`, parentheses and newlines, not at the `&`
of `2>&1`, `<&3` or `&>`; `<>` is one redirect; a `<<` inside `$(( ))`,
`$[ ]`, `${a[ ]}` or `a[ ]=` (also after assignments, `x=1 a[ ]=`) is a shift; a `#` comment, which starts only at a
`#` that begins a word (not `$(x)#y` or `<(x)#y`), and each here-doc's body are not a command, and a command with a body the
shell expands, `$(…)` under an unquoted delimiter, or a `${` or `$[` left open
never defines), past env
assignments, redirects, `{`, `!`, `if`, `then`, `elif`,
`else`, `do`, `while`, `until`, `coproc`, `function f`, and `sudo`, `doas`,
`env`, `command`, `exec`, `builtin`, `xargs`, `nice`, `nohup`, `stdbuf`,
`time`, `timeout`, `setsid`, `flock`, `ionice`, `chrt`, `taskset` and
`busybox` with their options (`sudo -u root`,
`timeout --signal KILL 5`; `env -C d` and `sudo -D d` run it in `d`, `sudo -i`
and `sudo --login` in the target's home), by name, by path (`/usr/bin/env`) or by GNU name
(`gtimeout`). It counts inside `sh -c '…'` (`sh`, `bash`, `zsh`, `dash`,
`ksh`, `fish`; `-lc`, `-c --` and `-c -e` too), `eval`, `watch` and `env -S` (`-S'…'` and
`--split-string` too), `flock f -c '…'`, `su` and `script` with `-c` (options
before or after the user or file: `su bob -lc '…'`, `script -q /dev/null -qc
'…'`; macOS `script -t 0 f cmd`), a shell's or `source`'s script from a
here-doc or a here-string (`bash <<'EOF'`, `bash <<< '…'`,
`source /dev/stdin <<< '…'`), and inside `$(…)`, backquotes and bash 5.3's
`${ …; }`, quoted or not. A script dch cannot read never defines: a shell
after a pipe on the line (`… | sh`, `… | (sh)`), a shell or `source` with a `<`
or `<(…)` on it or a script under `/dev/` (`sh < f`, `bash <(…)`,
`source /dev/stdin`), any shell under `xargs`, and inside `sh -c` or `eval` a
bare `sh` or a command named by `$` or a backquote (`eval "$l"`). A search or a printed file found only inside
`$(…)` or backquotes still leaves the command's `--title` to define: its text
feeds the command, it is not the output. A command of more than 256 words
never defines. The file printers are `cat`, `head`, `tail`, `bat`, `batcat`,
`less`, `more`, `nl`, `awk`, `sed`, `jq`, `yq`, `tac`, `sort`, `cut`, `uniq`,
`rev`, `column`, `fold`, `fmt`, `glow`, `zcat` and `gzcat` (also by GNU name:
`gcat`, `gsed`); with no file
argument (`… | jq .`) they print their input and define, but under `xargs`
they print files named by their input and never define; `xargs -a f`
(`--arg-file`) gives its command the text of `f`, a printed file. A `<` or `<>` source is a
printed file of a printer, of a compound command (`done < f`, `} < f`) and
of a redirect with no command (`$(< f)`). A printed file is
outside the cwd when its path, made absolute against the cwd or the directory
an earlier `cd` or `pushd` went to, leaves the cwd (`/etc/x`, `../x`, a `~/`
path read against `HOME`), when it holds `$` or a backquote, or after a `cd`
to a place it cannot follow (`cd`, `cd $X`, `cd ~/x`, `pushd +1`).

`dch --xray <n> --ref <ref> --json` streams one ref's
lines as NDJSON, each with `schema:1`: `first` (the key, `mode`, `scope` and
`budget_ms`), then `definition` and `mention` lines, a `tally` per file,
`progress` at most every 250 ms, a `lead` line (a lone lead-in shown
while [`define_command`](#your-own-definitions-define_command) runs, #575),
and `done` last (`partial`, `why`, `counts`,
`files`, `bytes`, `lines_too_long`, and `define_warn` when a
[`define_command`](#your-own-definitions-define_command) gave none). A Claude `mention` line carries `who` (`user`, `assistant` or `tool`) and `tool` (the tool's name for a call's own text, else `null`), as Search hits do, a Claude mention only. Every `mention` line also carries `session_id` right after `session`: the session's own id (a Claude session's `session_id`, a Codex thread's id, a shell's ring id; `null` when none), stable when the session is renamed, so a client groups by it. `chapter` is `null` on another project's session's line (`<n>`'s and its project's other sessions' lines carry theirs; `dch --xray <session_id> --chapter <chapter>` reads another session's, while it runs by its name). Every `mention` line also carries, right after `line`: `turn`, the prompt number of its chapter in its own session (the `i` of that chapter in that session's `--json` `chapters`, the pN the view shows), `null` when unknown: a null `chapter`, another project's session's line, a shell's ring, or a light scan's window that starts past the file's start (`--full` fills it in); on a line of another session of `<n>`'s project `turn` is followed by `turn_title` (that chapter's title, `null` with a `null` turn) and `last_active` (that session's last activity, epoch seconds, as `--ls-json` and History hold it, `null` when unknown), the two the card's headers show; `sentence`, the sentence holding the ref, taken from the mention's text line: from past the last `. `, `? ` or `! ` before the ref to the first one after it, the line's ends and a list item's `- `/`* `/`+ ` marker as bounds, trimmed, at most 400 bytes; cut, it is cut on a word (on a UTF-8 character when the word would drop more than half of that side's room: CJK text with no spaces, a long hash) with `… ` leading and/or ` …` ending it, and the ref itself is never cut; controls show as spaces (and an invalid byte as `?`), one byte each; and `span`, `[start, end]`, the UTF-8 byte offsets of the ref inside `sentence` (0 <= start <= end <= its byte length, on character boundaries, never inside a `…` mark), so `sentence` bytes `[start, end)` are the ref exactly as written. `span` is `null` only for a ref longer than 400 bytes (a relative path whose absolute spelling is in the text can be; the sentence is then cut from its start); a ref of 393 to 400 bytes in a longer sentence comes alone with the marks that fit. The card groups the mentions by turn, newest first, mentions with no turn last: a header per turn (pN, its title, its time), then its mentions, each as You, Reply or the tool and the sentence with the ref standing out as a Search match does; `Enter` on a mention reads that place, on a header the turn. With no definition the card shows the first mention's line as `First said (prompt N, <title>): ...`, and a light card says `this project: f scans` where `f` has not counted it, never `0 in 0 sessions`. `<ref>` is 1 to 256 bytes of UTF-8 with no
control character and none of the bidi controls U+200E, U+200F, U+202A to
U+202E and U+2066 to U+2069 (`dch: bad ref`), and must parse as exactly one
ref (`dch: not a ref`), relative paths against the session's cwd. `--ref -` reads the ref from standard input like `--search -`
(see [`--search`](#x-ray-queries---xray): stdin not a terminal, the query not routed to a remote host,
256 bytes at most, closed within 5 s, else the empty ref's `dch: bad ref`; on a
terminal or with a remote `host:name` the ref is a plain `-`, so `dch: not a ref`).
- **Scope.** `--scope session` reads `<n>`'s own transcript, or its ring and
  screen. `--scope project`, the default (also for a remote caller), reads
  that first, then the Claude Code transcript or Codex rollout of every other
  session of this store in `<n>`'s project dir, newest `lastSeen` first. `--scope all` then
  adds the other project dirs, the dir with the newest session first. The
  other sessions are the live ones (each master is asked for its command,
  never for its ring or screen) and the History records, one per agent id.
  Each transcript is found and opened as `<n>`'s is (a uuid, a valid
  `config_dir`, one regular file in the store's project dirs, no symlink);
  one that cannot be found is skipped and never opened. A live Codex's
  rollout is found as `<n>`'s is (its thread id, then its rollout by name);
  its project dir is the Codex's cwd's, its `lastSeen` the rollout's last
  write, and History records hold none. A shell `<n>`'s project dir is its
  cwd's. Another session's lines carry `chapter: null`.
- **Light.** The default stops once the first result's window is read to its end (session scope), with `why: "first"` when that left something unread (none when the window reached the file's start: `partial: false`; a shell `<n>`'s ring is read whole and keeps only its newest command block's result, plus every distinct definition (up to 8) of the newest older block that has any, when that block has none, `why: "first"` when an older block's is left out), or after `--budget-ms`
  (50 to 300, default 300, across all files, not counting time spent waiting
  on a reader that pauses) with `why: "budget"`; a window being decoded is
  read to its end, and the scan's first window always is (the budget ends
  only its search for a cwd, which then finds none). With
  `--scope project` or `all`, `<n>`'s own file is read to its end and only
  another session's result stops the scan. A Claude Code transcript or a
  Codex rollout is read newest first (1.62.0), so a ref of the last turns is
  found inside the budget: in windows of 1 MiB from the end, each read from
  its first whole line on, by a decoder that starts there with the cwd the
  full read has there when a line within 16 MB before the window names it,
  else none, so a relative path there is no file ref; when such a window
  may hold the asked path, the answer says `partial: true` with
  `why: "range"` (a mention in the turn the window starts in has
  `chapter: null`, unless the window starts the file, since a prompt there
  may continue an older turn; so does one in a turn the window saw begin
  only after a subagent's first record there or a tool result whose call is
  in an older window, which the full read may not count as steps; such a
  tool result gives no definition). A window whose raw bytes cannot hold the ref is not
  decoded (its bytes and long lines still count), so a ref only in old turns
  is found inside the budget too. Its lines come newest window first, in
  file order within a window, and the file's `mention` lines are its newest
  200. `--full` reads oldest first, as before. A live shell's lines and
  another project's session's give titles and counts only: no `mention`, no
  `passage`; another session of `<n>`'s project gives its `mention` lines
  (since 1.104.0), never a `passage`.
- **Range.** `--ref` (light and `--full`) reads a transcript past `--json`'s
  range (the first 16 MiB and the newest 256 MiB) too, under the same
  budget, 10 s and 1 GiB caps, so a ref in the middle of a file over 272 MiB
  is found. `--full` reads the head, then the newest 256 MiB, then the
  middle, oldest first, so the caps cut only the middle and the newest turns
  are always read: a file over 1 GiB always comes back partial
  (`why: "bytes"` or `"time"`, whichever limit comes first), with its newest 256 MiB kept, and one whose middle takes past
  the 10 s clock says `why: "time"` (a dense 300 MiB file: 2.9 s, 11 MB). A mention or definition in that middle has `chapter: null`, since
  `--json` has no chapter there. So a ref card can show mentions from a part
  of a huge transcript that the Chapters, Prompts and Responses lists do not
  reach.
- **Full.** `--full` reads the whole corpus up to its caps: 64 files
  (`why: "files"`), 1 GiB (`why: "bytes"`) and 10 s (`why: "time"`). The
  10 s count the scan's own time: time spent waiting on a reader that pauses
  is not counted. A `--budget-ms` with it has no effect, but it is still
  checked: outside 50 to 300 it exits 2 (`dch: bad budget`).
- **Counts.** `done.counts` has `session` (`<n>`'s mentions), `project` and
  `project_sessions` (the other sessions of its project dir: their mentions,
  and how many mention it), and `all` and `all_sessions` for the other dirs
  (`null` unless `--scope all`). `progress` carries the counts so far. A file gives its first `mention` line
and its newest 199 (light: see above); the `tally`'s `mentions_dropped` counts the mention lines
left out, and its `count` stays exact. `definition` lines come once per title,
at most 8 per file. The output is capped at 4 MiB with room kept for the
`tally` and `done`; past the cap the scan stops and `done` says
`partial: true, why: "output"`.
A session with no corpus exits 1
with `dch: no x-ray corpus`. Nothing is written to disk: the index lives in the
calling process for that one query. A reader that closes the pipe cancels the
scan: dch stops at its next write, at most 250 ms later (the `progress`
cadence), prints no `done` and exits 0; `--json` and `--clear` exit 0
silently too. Any other write failure prints `dch: X-ray failed on this
session` and exits 3. SIGTERM ends
it at once, with no `done` either.

With `--full`, a commit or file ref also gets one `resolved` line, right
after `<n>`'s own file (its `tally`) and before any other session is read:
`{"schema":1,"resolved":{"kind","state","title","subtitle","lines"}}`,
plus `first` for a file shown (below),
`kind` `"commit"` or `"file"`, `lines` at most 14, each at most 200
characters; the light scan resolves a file by stat alone, and a commit (both below). Every string is the text with
invalid UTF-8 and NUL as U+FFFD, the controls JSON-escaped. The resolver
reads only the ref and `<n>`'s cwd, so with `--scope session` the line is
just before `done`, and a wider read that a cap or the time limit stops
(`done` with `partial: true`), a cancel, a read failure or a remote host's
cut (no `done`) still carries it once `<n>`'s own file was read. A live
Codex `<n>` gets it too.

Without `--full` (the light scan, the card as it opens) a commit ref of a
live `<n>` gets the same commit block, built in (#502): after the files
and after your
[`define_command`](#your-own-definitions-define_command), just before
`done`, only when that command gave no definition (a command that answers
wins; one that fails or is unset leaves the built-in to run), and only
when its `state` is `ok`: an unknown SHA, a cwd that is no repo, a git
error or the deadline give no `resolved` line and no warning. The card shows it as
`commit <subject>  <author> · <age> · <sha> · on HEAD`.

A file ref of a live `<n>` gets a light `resolved` line too (#500), under
the same define_command rule, from `lstat` and `realpath` alone: the file
is never opened or read, so no `lines` and no `first`. The path is
checked against the project exactly as `--full` does (the cwd's git root,
the deny list, links, a symlink or non-regular file); a ref the rules
refuse (outside the project, a secret name, a symlink, a FIFO) gives no
line. An existing regular file is `state: "ok"` with its name as `title`
and `<path> · modified 2026-11-18 14:03 UTC` (the mtime, UTC) as
`subtitle`, whatever its size. One that does not exist is
`state: "missing"`, `title: "Missing"`, the path as `subtitle`: a state of
its own, so a client need not read the subtitle, and unlike `ok` it does
not claim a file was found. `--full` is unchanged: a missing file gives
no line, an existing one the 14-line window.

An issue or pull ref (`#1234`, `repo#12`, `owner/repo#12`, a
`https://github.com/<o>/<r>/issues/<N>` or `/pull/<N>` URL) gets a
`resolved` line from your `gh` (#507), in the light scan of a live `<n>`
(the same define_command rule) and under `--full`: `kind` `issue` or
`pull`, `title` the issue's title (controls as spaces), `subtitle`
`<state> · owner/repo#N` with `open`, `closed` or `merged`, no `lines`.
`owner/repo` is the ref's own, else the github.com `origin` of `<n>`'s
repo, read with the git above (`repo#N` only when it names that repo).
Both names are 1 to 100 of `[A-Za-z0-9._-]`, not starting with `-` or `.`,
and `N` digits, checked before anything reaches `gh`'s argv. It runs one
read-only call, `gh api --hostname github.com --method GET --jq <four
fields> repos/<o>/<r>/issues/<N>`: GitHub's issues endpoint answers for a
pull too, so one call serves a bare `#N`. The first `gh` on `PATH` runs
under the same 3 s deadline and output cap as git, with only `PATH`,
`HOME`, `XDG_CONFIG_HOME`, `GH_CONFIG_DIR`, `GH_TOKEN`, `GITHUB_TOKEN` and
`DBUS_SESSION_BUS_ADDRESS` from your environment plus
`GH_PROMPT_DISABLED=1`, `GH_NO_UPDATE_NOTIFIER=1`, `NO_COLOR=1`,
`GH_PAGER=cat` and no browser. No `gh`, not logged in, no network, the
deadline, a remote that is not github.com or an answer it cannot read:
no line and no warning; the mentions stream as always.
Three switches turn it off (nothing is read or written then), and any one
of them off is off: `xray_github = false` in your config, `DCH_NO_GITHUB=1`
in the environment of the `dch --xray` process that runs the lookup (a
supported switch, also the test suite's guard), and `--no-github` on one
`dch --xray <n> --ref <text> --json` call. `--no-github` is per call: it
never writes your config. It comes with `--ref` only (`dch: bad usage:
--no-github comes with --ref` otherwise), and `--requests` takes it in a
request. For a `host:name`, or a `--requests` request to a host, the flag
is forwarded and the host skips `gh` for that call; the host's own config
and environment still apply, so a host with `xray_github = false` or
`DCH_NO_GITHUB=1` skips it either way. A host of 1.111.0 or older refuses
the flag, and nothing runs there: `dch: srv: the host's dch does not know
--no-github` (exit 1; for a request, that line on stderr and an end line
with `"exit":1,"why":"refused"`).
Each answer is cached on disk so that every card open or hover does not
spend your GitHub rate limit: in `$XDG_CACHE_HOME/dch/gh/` (else
`~/.cache/dch/gh/`; directory 0700, files 0600, one per lowercased
`owner,repo,N`, written atomically) for **10 minutes**; a missing issue
(gh exited non-zero, or an answer that did not parse) is cached for **2
minutes**; a timeout is not cached. An entry is used only if it is a
regular file (no symlink) of yours; a corrupt one is ignored and
overwritten. Delete the directory to refresh at once.

- **Commit.** The SHA is checked again (7 to 40 lowercase hex). An ended
  session runs nothing: `state: "ended"`. Otherwise dch runs git directly,
  never through a shell: on macOS the first of the Command Line Tools git,
  the git under `/var/db/xcode_select_link`, Xcode.app's,
  `/opt/homebrew/bin/git` and `/usr/local/bin/git` (never `/usr/bin/git`,
  the shim that can prompt to install them); elsewhere `/usr/bin/git`, then
  `/usr/local/bin/git`; none is `no_git`. The argv is
  `git --no-pager -c core.fsmonitor= -c core.hooksPath=/dev/null -c protocol.allow=never -c diff.external= -c color.ui=never -c log.showSignature=false -C <cwd>`,
  then `rev-parse --is-inside-work-tree` (not `true`: `not_repo`), then,
  for a commit URL with a short SHA only,
  `config -z --get-regexp ^(remote\..*\.url|url\..*\.insteadof)$`, then
  `show --no-color --no-ext-diff --no-textconv --stat=80 --stat-count=14 --format=%H%x00%an%x00%at%x00%s --end-of-options <sha>^{commit}`,
  and once `show` gave a commit,
  `merge-base --is-ancestor --end-of-options <sha>^{commit} HEAD`.
  The environment is only `GIT_CONFIG_NOSYSTEM=1`, `GIT_CONFIG_GLOBAL=/dev/null`,
  `GIT_OPTIONAL_LOCKS=0`, `GIT_TERMINAL_PROMPT=0`, `GIT_NO_LAZY_FETCH=1`,
  `PATH=/usr/bin:/bin`, `HOME` and `LANG=en_US.UTF-8`; stdin is
  `/dev/null`, and no other fd of dch's reaches git.
  All runs share one 3 s deadline (`timeout`: git's process group gets
  SIGTERM, then SIGKILL a second later; a git that even SIGKILL cannot end,
  such as one stuck on a stalled network mount, is left behind a second
  after that); dch keeps 64 KiB of
  its output and 4 KiB of its errors and drains the rest. `ok` gives the
  subject as `title`, `author · 3h ago · abc1234 · on HEAD` as `subtitle`
  (`not on HEAD` when HEAD does not contain it; neither when `merge-base`
  fails, HEAD is unborn or the deadline passed) and the
  stat as `lines` (past 14: the first 13 and the summary); a short SHA
  matching several objects is `ambiguous`; one git does not know
  (`unknown revision`) or that names a tree, a blob or a tag of one
  (`expected commit type`) is `not_commit`. git's own "not a git repository"
  (or a cwd that is gone) is `not_repo`. Any other git failure gives no
  `resolved` line, never a wrong state: for example a `.gitmodules` with
  an invalid `update` value, or a blob missing from a partial clone.
  A commit URL (`https://github.com/<owner>/<repo>/commit/<sha>`) with a
  full 40-hex SHA resolves as a bare SHA does. With a shorter SHA, it
  resolves only when one of the repo's remote URLs names that owner and
  repo on github.com (any case; `https://`, `http://`, `ssh://`, `git://`,
  `git+ssh://`, `ssh+git://` or `git@github.com:`, with or without `.git`
  or a port, an empty one too). The host is read
  from the URL's authority only, as git reads it: `github.com` in the
  user name, query or fragment does not count. Otherwise it is `not_commit` and `show` never
  runs. The URL is the one git fetches from: the repo's own
  `url.<base>.insteadOf` rewrites apply (yours in `~/.gitconfig` do not,
  as X-ray's git reads no global config), and hosts other than github.com
  never match. If the `config` run
  fails or times out, there is no `resolved` line. The remote URLs are only
  compared, never printed or traced (they can hold a token). This only
  stops a short link to another repo from showing an unrelated local
  commit; the repo's own config decides its remotes. A repo's
  `objects/info/alternates` can make git read
  objects from outside the project: the stat may then name another repo's
  files. No code runs and nothing is written, and the lines go to the same
  user who can read that repo.
- **File.** The ref's path (a relative one against the session's cwd, a
  `~/` one against `HOME`), in an ended session too, must lie inside the
  project: the cwd's git root (the nearest parent holding a `.git`
  directory, or a `.git` file starting `gitdir: `; any other `.git` file
  ends the search with no git root), else the cwd. A root that is `/`,
  `$HOME` or a directory above `$HOME` (by real path, and by device and
  inode, so `/System/Volumes/Data$HOME` is the home too; `HOME` and the
  passwd entry's home both count) is no project: every
  file is then `outside_project`. So is `~/.config` or `~/Library`, and a
  root inside either that is not a git root below it (a shell in
  `~/.config/rclone`): apps keep tokens there under any name. A git root
  below them (`~/.config/nvim` as its own repo) is a project. Outside the
  project is `outside_project` and nothing is touched. A path on the deny
  list is `secret_name` and is not opened. The list is matched without
  regard to case against every part of the whole path, as given and again
  as its real path:
  - a part that starts with `.env`, `.ssh`, `.gnupg`, `.aws`, `.netrc`,
    `.npmrc`, `.pypirc`, `.git-credentials` or `.yarnrc`;
  - a directory `.git`, `.kube`, `.docker`, `.azure`, `.oci`, `.claude`,
    `.codex`, `.gcloud`, `.password-store`, `.m2`, `.bash_sessions`,
    `.zsh_sessions`, `.config/gh`, `.config/gcloud`, `.config/hub`,
    `.config/op`, `.config/github-copilot`, `.composer/auth.json`,
    `run/secrets` or `sops/age`, and everything under it;
  - the name `.claude.json`, `.pgpass`, `.my.cnf`, `.vault-token`,
    `.htpasswd`, `.s3cfg`, `credentials`, `credentials.json`,
    `credentials.toml`, `credentials.db`,
    `application_default_credentials.json`, `secrets.yaml`, `secrets.yml`,
    `secrets.json`, `credentials.tfrc.json`, `.yarnrc.yml`,
    `gradle.properties`, `rclone.conf`, `.boto`, `.dockercfg`,
    `.Xauthority`, `Xauthority`, `.ICEauthority`, `.credentials.json`,
    `.terraformrc`, `terraform.rc`, `.databrickscfg` or `auth.json`;
  - a name that ends in `.pem`, `.key`, `.p12`, `.pfx`, `.p8`, `.ppk`,
    `.jks`, `.keystore`, `.keychain`, `.keychain-db`, `.keyring`,
    `.tfstate`, `.tfstate.backup` or `history` (shell and REPL history);
  - an `id_` name with no dot (`id_rsa`, never `id_rsa.pub`).

  One exception, for a Claude Code worktree: a part `.claude` is no denied
  directory when it is followed by `worktrees/<name>`, that
  `<repo>/.claude/worktrees/<name>` is the project root or a directory
  above it, its `.git` is a regular file (not a symlink) starting
  `gitdir: ` (what `git worktree add` writes), and the root as given and
  its real path both end in the same `.claude/worktrees/<name>...` parts.
  Only that one part is lifted. Every other part of the path, above the
  root, the root itself and below it, keeps the whole list: the worktree
  reads its own `a.txt` and still refuses its `.env`, its own `.claude/`
  and the like, and a `.claude`, `.codex` or `.kube` directory that is
  itself a git repo (a config dir kept in git) refuses every file. A root
  reached through a symlink that hides the `.claude`, a clone (a `.git`
  directory) in `worktrees/`, or a shell there with no git root gets no
  exception. Whatever the root, a path that enters one of these
  directories of the home (`~/.claude`, `~/.codex`, `~/.config/gh`, ...)
  is `secret_name`, so a worktree or a git repo inside `~/.claude` shows
  nothing. The home is matched as given, by real path and by device and
  inode, so `/System/Volumes/Data$HOME` is the home too.

  This guards the common credential files by name. It is not a guarantee:
  a secret in a file with any other name (a `config.yml`, a script, a log)
  is shown. The real path must also lie inside the project's real path, so
  a symlinked directory on the way is followed only while it stays inside;
  else it is `outside_project`. A file with more than one hard link is
  `outside_project` too: its other names can lie outside. Over 2 MB is
  `too_large`. `ok` reads it, the file itself never a symlink, and
  gives the name as `title`, the path from the cwd (`· line N`
  with one) as `subtitle`. A file with a NUL byte in its first 8000 bytes
  (git's own test) is binary: `ok` with `· binary` in the subtitle and no
  lines. Otherwise it gives up to 14 lines with line N the seventh, CRs
  dropped, kept whole at either end of the file; `first`, only here, is the
  1-based number of `lines[0]` (1 for a ref with no line), so a consumer
  can tell which row is line N at the end of the file. A path
  that is gone, a symlink or not a regular file gives no `resolved` line.

`dch --xray <n> --search <text> --json` finds where a word or a phrase was
said in `<n>`'s own corpus and prints one object, the places with the
whole text first, then the rest, each newest first:
`{"schema":1,"session","session_id","corpus","text","hits":[{"chapter","offset","at","who","tool","snippet","answer"}],"more","partial","why","bytes","first","latest"}`.
`<text>` is 2 to 200 bytes of UTF-8 with no control character and
none of `--ref`'s bidi controls (`dch: bad search: 2 to 200 bytes, no control
character`, exit 2). ASCII letters match in either case; nothing else folds.
- **The likely answer (#506).** Every hit ends in `"answer"`, true for one hit
  per group (and for the one object), or none. "What did we decide" wants the
  conclusion, so among the hits by the assistant with no tool (`who`
  `"assistant"`, `tool` null) it is the newest one: the greatest `offset`. That
  is the newest turn's reply nearest its end when that turn has one; when the
  newest turn's hits are only prompts or tool output, it is an earlier turn's
  reply (QA 1.111.0 NIT-UP4). A group with no such
  hit has every `answer` false. It is picked by turn order and offset, not by
  position (the whole text ranks first). Without `--json` the line of that
  hit starts with `→ ` in place of its first spaces.
- **Words (#499).** `<text>` is split into words at spaces and tabs; a text
  matches when it holds every word, in any order, so `retry backoff` finds
  "…backoff between retries…". A text that holds `<text>` as typed (its
  ends trimmed) is an exact match and ranks first. A word matches where it
  is found as typed (inside a longer word too, as before: `push` finds
  `pushover`), or where a run of ASCII letters has the same stem. A word
  under 3 bytes (#503) matches only as a whole word, no ASCII letter or digit
  before or after it (`a fix` finds "a quick fix", not "fixing that"; `to
  do list` not "todo list"); a one-word text is unchanged. In
  quotes (`"push retry"`, the quotes the first and last byte) the inside is
  searched as one literal phrase, no words, no stems. A word of one text
  value counts: a prompt, an answer, one of a tool call's input values, a
  result.
- **Stems.** ASCII only, a word's end, the first rule that fits, and only
  when at least 3 bytes stay: `-ies`/`-ied` become `-y` (retries, retried:
  retry); `-es` goes after s, x, z, ch, sh (pushes: push); `-ing` and `-ed`
  go when the stem has a vowel (a e i o u y; pushing, pushed: push; not
  string, shred) and not after `e` for `-ed` (speed stays), then a doubled
  consonant other than l, s, z loses one (stopped: stop; running: run);
  `-s` goes but not from `-ss`, `-us`, `-is` (files: file; class, status,
  this stay). Then a last `e` goes (file, files, filed; make, making). So
  `is`, `as`, `us` and `uses` never fold; irregular forms (ran, made) and
  non-ASCII words do not match each other; a word that does not end in a
  letter is matched only as typed.
`--search -` (and `--ref -`) reads the text from standard input instead, so it
never shows in dch's own `ps` line: `echo word | dch --xray <n> --search - --json`.
(A [`define_command`](#your-own-definitions-define_command) that `--ref` runs
still gets the ref as its last argument, as always.) It
reads only when stdin is not a terminal and `<n>` is served locally (any name
that is not routed to a remote host, a local name with `:` too); it
reads to the end of input, so the writer must close stdin, and
takes at most 256 bytes (`--ref`'s limit) counting the bytes read, newline
included. One trailing newline (`\n` or `\r\n`) is dropped, so `echo word |`
works; a second one is a control character. Past 256 bytes,
an empty stdin, a read error, or no end of input within 5 s of the start
(a writer that never closes) the text is empty, not cut, and the usual
value rule answers (`dch: bad search` / `bad ref`, exit 2). A non-blocking
stdin is waited on within the same 5 s. On a terminal
or with a remote `host:name` the `-` is the plain text `-`, the same error as before
(`dch: bad search` / `dch: not a ref`).
- **What counts.** Claude Code: the typed prompts, the assistant's text, a
  tool call's input values and a tool result's text. Codex: the user's and
  the assistant's messages, a call's arguments and its output. A shell: the
  typed commands and the output rows, soft wraps joined. Never thinking,
  a sidechain, a meta record (but another agent's message: its text
  alone, as `user`), `toolUseResult`, a compaction summary, Codex's
  own context, or any key or metadata field.
- **Hits.** At most one per record and `who` (`user`, `assistant`, `tool`).
  `chapter` is the chapter's `anchor` from `--json` (`null` when `--json`
  has none there: a turn past the 3.8 range, a shell row still on the screen
  or outside a block). `offset` is the record's byte offset (a shell: its
  ring seq), `at` its time in seconds or `null`, `tool` the tool's name or
  `null`, and `snippet` about 160 bytes around the match (the whole text,
  else the word that comes first in the record), cut at word
  boundaries (the match whole), controls and runs of spaces as one space; it
  starts with `"… "` (U+2026, a space) when the window does not start at the
  text's start.
- **Reading.** A transcript or a rollout is read from its end in windows
  of 1 MiB, the whole file, within `--ref --full`'s caps: 1 GiB
  (`why: "bytes"`) and 10 s (`why: "time"`); a file that shrinks gives
  `why: "range"`. A capped read is `partial: true` and keeps what it found.
  The hits of the newest 50 turns are kept (a turn is a prompt's chapter,
  a shell's command; a hit under no chapter is a turn of its own), at most
  500 hits, a turn's newest first; a 51st turn or a 501st hit makes
  `more: true`. At the 500-hit cap the turn it cut is left out whole, so
  every turn kept is whole, unless it is the only turn (then its newest 500). A shell reads its ring and screen as `--ref` does.

- **Across sessions (#498).** `--scope project` or `--scope all` searches
  `<n>`'s corpus as above, then the other sessions' files exactly as
  [`--ref --scope`](#x-ray-queries---xray) finds them (the live sessions and
  the History records, one per agent id; each Claude transcript or Codex
  rollout mapped by name, never a ring): `project` the ones in `<n>`'s
  project dir, newest `lastSeen` first, `all` then the other project dirs,
  the dir with the newest session first. `--scope session`, or no `--scope`,
  is the one-session object above. Each file is searched as `<n>`'s, with its
  own 50-turn and 500-hit caps; together they stop at `--ref`'s file cap
  (64 files, `why: "files"`) and its 10 s counted from dch's start
  (`why: "time"`), so the newest sessions come first and a cut drops the
  oldest. The answer is one object:
  `{"schema":1,"session","session_id","text","scope","sessions":[…],"searched","partial","why","first","latest"}`,
  `searched` the files read, `partial`/`why` a cap that stopped it.
  `sessions` holds `<n>`'s group first (also with no hit), then each other
  session that has a hit, in the order read:
  `{"session","session_id","corpus","live","project","last_active","turn_title","hits":[{"chapter","offset","at","who","tool","turn_title","snippet","answer"}],"more","partial","why","bytes"}`.
  As on `--ref`'s other-session `mention` lines, `session_id` is the
  session's own id (`null` when none) and `last_active` its last activity in
  epoch seconds (another session's: its `lastSeen`, as History holds it;
  `<n>`'s: its file's last write; `null` for a shell), so a client groups by
  `session_id` when both sides have one, else by name. A hit's `turn_title`
  is its chapter's title (`null` with a `null` chapter); the group's is its
  newest hit's. `project` is the session's project dir key. Example:

  ```json
  {"schema":1,"session":"api","session_id":"3f…","text":"push retry","scope":"all","sessions":[
    {"session":"api","session_id":"3f…","corpus":"claude","live":true,"project":"-home-me-api","last_active":1794300000,"turn_title":"plan the release","hits":[{"chapter":"f36cb:0","offset":125,"at":1794299990,"who":"assistant","tool":null,"turn_title":"plan the release","snippet":"see the Push Retry note","answer":true}],"more":false,"partial":false,"why":null,"bytes":226},
    {"session":"cli","session_id":"9a…","corpus":"claude","live":false,"project":"-home-me-cli","last_active":1794200000,"turn_title":"the push retry thing again","hits":[…],"more":false,"partial":false,"why":null,"bytes":4096}],
   "searched":3,"partial":false,"why":null}
  ```
- **First and latest (#505).** Both shapes (one session, and `--scope`) end
  with `"first"` and `"latest"`: the oldest and newest hit across every
  session searched, `{"session","session_id","turn_title","at","chapter","who","snippet"}`
  (a `null` chapter or `session_id` gives `null`), or `null` when nothing
  matched. For a selection that is not a ref ("where did this come up"): the
  client shows the first and the last place without walking the groups. They
  are the oldest and newest *kept* hit, not of all history: each session
  keeps only its newest 50 turns (and 500 hits), and a cap that stopped the
  search leaves later sessions out. Oldest is the smallest `at`; when either
  hit has no `at` (or both are equal), the session read later is older (the
  order is newest first), then the smaller `offset`. Hits are ranked, so this
  never goes by position. The one-session object gets the two keys last,
  after `bytes`; the other keys are as before.
- **Text.** Without `--json` (a local `<n>` only; `host:name` still needs
  `--json`), `--search` prints text instead: per session a line with its
  name, its last activity in local time and its hit count (`, more` past a
  cap), then per turn its title (`(no turn title)` for none) and that turn's
  hits as `who[ tool]: snippet`, indented; a cap that stopped a scoped search
  ends it with `(stopped at the files|time cap: N sessions searched)`; the
  last line is `first: <session> <time> <who>: <snippet> / latest: …` (`none`
  for no hit).

`--search` goes with no other flag but `--json` and `--scope` (`dch: bad
usage: --search and --ref`, also with `--chapter`, `--clear` or `--follow`),
and is a `--requests` request (`--json` required there); `--full` and `--budget-ms` stay `--ref`'s
(`dch: bad usage: --scope, --full and --budget-ms come with --ref`, the
message `--scope` alone also gives with neither `--ref` nor `--search`). Nothing is written to disk, and the text is never logged or
traced. On `host:name` it runs on that host's `dch serve`; a host whose dch
predates `--search` says `dch: <host>: the host's dch does not know --search`
(exit 1).

`dch --xray <n> --since <time> --json` is a recap for a returning reader: the
turns begun and the refs mentioned at or after `<time>`, as one JSON object:
```json
{"schema":1,"session":"api","since":1795046400,"chapters":[{"chapter":"f1a2:9120","turn_title":"Fix the login test","at":1795047000}],"refs":[{"key":"pull:o/r#41","shape":"pull","text":"o/r#41","count":2,"last_at":1795047300}],"more":false,"partial":false}
```
- `<time>` is epoch seconds (`1795046400`), ISO 8601 UTC
  (`2026-11-19T10:00:00Z`, that shape only), or relative: `<N>m`, `<N>h` or
  `<N>d` before now. Anything else exits 2 with `dch: bad since: epoch
  seconds, 2026-11-19T10:00:00Z (UTC) or <N>m, <N>h, <N>d`. `since` is the
  time as epoch seconds.
- `chapters`: the turns begun at or after `since`, newest first, the newest
  20; `chapter` and `turn_title` as in `--search` (`turn_title` null for none).
- `refs`: the refs mentioned at or after `since` (first or again), by
  `last_at` newest first, the newest 30; `key`, `shape` and `text` as in the
  refs list. `count` counts the mentions since `since`, not the session's.
- A turn with no timestamp has no time to compare, so it and the refs under it
  never show, `--since 0` too.
- `more` is true when either cap cut. `partial` is true when `--search`'s
  byte or time cap stopped the read before it reached `since`: the answer
  holds only the newest turns.
- It reads from the transcript's end back only as far as `since`, so a recent
  `since` stays fast on a large transcript. Live and ended Claude sessions and
  live Codex sessions; a shell session answers `dch: no x-ray corpus` (exit 1).
- `--json` is required (`dch: bad usage: --json is required ...`, exit 2), and
  it goes with no other query flag (`dch: bad usage: --since takes --json
  only`). It is a `--requests` request too, its bytes those of the host's own
  run. On `host:name` it runs on that host, so a relative time uses the
  host's clock.

`dch --xray <n> --tasks --json` prints the session's task list as JSON lines,
the way `--ref` prints its lines, and exits 0:
```json
{"schema":1,"block":"tasks","session":"api","session_id":"…","source":"claude","title":null,"partial":false}
{"task":{"id":"12","title":"Fix the login test","status":"active","label":"in_progress","active":"Fixing the login test","note":null,"description":null,"created":"2026-11-14T07:01:02Z","updated":"2026-11-14T07:09:40Z","chapter":"f1a2:4096","created_chapter":"f1a2:0","blocked_by":["9"],"url":null,"group":null}}
{"done":true,"count":1,"dropped":0}
```
- **Sources.** Claude Code: `TaskCreate` and `TaskUpdate` (the id is the
  one the create's result gives; a create whose result has not arrived is
  `?<n>`, pending), or the older `TodoWrite`. Codex: `update_plan`. A
  session that used both Claude kinds shows the kind it used last.
  `TodoWrite` and `update_plan` replace the whole list each call; their ids
  are the 1-based positions, and a row keeps its `created` and
  `created_chapter` while its text at that position stays. A subagent's
  (sidechain) records are not the session's. `source` is `claude`, `codex`
  or `none` (a shell, or no task record: no task lines). The header's
  `"block":"tasks"`, right after `schema` (a `tasks_command`'s header
  too), tells the block apart in a `--follow` stream (#685); the
  `--memory` header has `"block":"memory"` and the `--schedules` one
  `"block":"schedules"` in the same place. A header without `block` comes
  from an older dch.
- **Fields.** `status` is `pending`, `active`, `done` or `dropped`
  (`pending`, `in_progress`, `completed`, `deleted`); `label` is the
  source's own word. A deleted task stays, `dropped`. `title`, `active`
  (the text shown while it runs) and `note` (the description's first line)
  are one line each, cut as chapter titles are: 120 characters, and any
  Unicode line break ends the line (U+000B and U+000C too). `description`
  (right after `note`) is the task's whole description, kept as a memory
  `body` is: 16 KB at most, cut on a character, then `"cut":true` follows
  it; `null` when there is none. `created` and `updated` are
  ISO 8601 UTC from the records' timestamps, or `null`. `chapter` is the
  anchor of the chapter that last changed the task, `created_chapter` the
  one that created it; both open with `--chapter`. `blocked_by` lists ids.
  `url` and `group` are `null`. A `TaskUpdate` for an id the list does not
  hold, or with an unknown status word, changes nothing.
- **Caps.** The transcript is read as `--json` reads it (the 3.8 range):
  `partial: true` when records may be past it. The newest 50000 tasks are
  kept; `dropped` counts the ones left out, and the creates whose result
  gives an id that is null, empty, too long, or neither text nor a whole
  number.
  A line is at most 64 KB. A bad
  or oversized transcript line is skipped. No `done` line means the answer
  was cut.

`--tasks` goes with no other flag but `--json` (`dch: bad usage: --tasks and
--ref`, also with `--search`, `--chapter` or `--clear`), and not in
`--requests`; `--follow` carries it (see below). Nothing is written to disk. A session whose transcript is
gone says `dch: no x-ray corpus` (exit 1). On `host:name` it runs on that
host's `dch serve`; a host whose dch predates `--tasks` says `dch: <host>:
the host's dch does not know --tasks` (exit 1).

`dch --xray <n> --schedules --json` lists the session's scheduled prompts
(#685): Claude Code's crons (`CronCreate`), its `/loop` wake-up
(`ScheduleWakeup`) and Codex heartbeats, as JSON lines, and exits 0:
```json
{"schema":1,"block":"schedules","session":"api","session_id":"…","source":"claude","live":true,"title":null,"partial":false}
{"schedule":{"id":"3f9a12bc","kind":"cron","status":"pending","recurring":true,"cron":"*/10 * * * *","human":"every 10 minutes","durable":false,"prompt":"check CI on #812","reason":null,"created":"2026-11-27T08:00:00Z","next":"2026-11-27T08:10:00Z","jitter_s":0,"last_fired":null,"expires":"2026-12-04T08:00:00Z","fires":0,"noop_streak":null,"chapter":"f1a2:4096","created_chapter":"f1a2:4096","previous_id":null}}
{"schedule":{"id":"wakeup","kind":"wakeup","status":"pending","recurring":false,"cron":null,"human":"in 20m","durable":false,"prompt":"check again","reason":"waiting on the PR CI","created":"2026-11-27T08:05:00Z","next":"2026-11-27T08:25:00Z","jitter_s":null,"last_fired":"2026-11-27T08:04:00Z","expires":null,"fires":14,"noop_streak":6,"chapter":"f1a2:8192","created_chapter":"f1a2:8192","previous_id":null}}
{"done":true,"count":2,"dropped":0}
```
- **Rows.** One per id: a cron's `id` is its task id; the one `/loop`
  wake-up slot is `wakeup` (a newer `ScheduleWakeup` replaces it, its
  `fires` carried over); a Codex heartbeat's is its `automation_id`.
  `kind` is `cron`, `wakeup` or `heartbeat`. `human` is the create's
  schedule in words (a wake-up's "in 20m" from its delay). `prompt` and
  `reason` are one line, cut at 120 characters as task titles are. Times
  are ISO 8601 UTC or `null`. `fires` counts the fire lines; `noop_streak`
  is the newest fire's no-op streak (a wake-up's: its trailing no-op
  calls), `null` for a cron without one. `chapter` and `created_chapter`
  are anchors, as for tasks. A session re-creates its non-durable cron
  after a restart: a pending cron whose cron and prompt equal deleted
  crons' of the same transcript, created before it, counts their fires in
  `fires`, shows the latest of their fires in `last_fired`, and names the
  most recently deleted one in `previous_id` (`null` otherwise; only the
  newest such pending cron carries the chain; the deleted rows are
  unchanged).
- **Status.** `pending`: created and not done, `next` its next fire time
  (a recurring cron that has fired shows `next: null` and `last_fired`;
  `next` only shows on a pending row). `jitter_s` (#802): the seconds a
  pending recurring cron's `next` sits after its plain cron time in local
  time (Claude Code delays a recurring fire by up to half its period,
  capped at 30 min, fixed per task id; `next` is Claude Code's own
  `nextFireAt`, so it includes it); `human` is the plain time. `null`
  without a `next`, and for a one-shot cron, a wake-up or a heartbeat.
  `deleted`: `CronDelete`, a stopped
  `/loop`, or listed as ended by Claude Code's carried-over list. `fired`:
  a one-shot cron that ran, or a wake-up whose fire came after it.
  `expired`: a recurring cron 7 days after its `created` (`expires` is
  then; Claude Code's default, as the server's own setting is not in the
  transcript). `ended`: a pending row whose session is over.
- **`live`** is `true` while the session's Claude runs and is the one this
  transcript belongs to; an ended session (its History record) is `false`,
  and every pending non-durable cron and the pending wake-up then read
  `ended`, with `next: null`. A cron Claude Code's newer carried-over list
  leaves out is `ended` too.
- **Durable crons** (`durable:true`, #689) are checked against the
  project's `.claude/scheduled_tasks.json` (the session's cwd): one the
  file lists stays `pending` (live or not), with its `lastFiredAt` as
  `last_fired`; one it no longer lists is `ended`; a job only the file
  names is not added. An absent file, a symlink (or a symlinked `.claude`),
  a non-regular file or one over 1 MiB leaves the transcript's answer; one
  that does not parse does too, with a `warn` in the header (over 100000
  tokens, nesting past 1024 and an invalid UTF-8 byte count as not parsing).
  A recurring cron past 7 days stays `expired` unless the file lists it as
  `permanent`; a repeated id: the last entry wins; a `lastFiredAt` more than
  60 s in the future is ignored.
- **Order.** Pending crons by `next`, soonest first; the wake-up; the rest,
  newest change first.
- **Codex.** The rollout's `<heartbeat>` envelopes (Codex app automations)
  give `heartbeat` rows, always `fired`, with `fires` and `last_fired`.
  The Codex CLI has no session scheduler: a rollout with none gets no row
  and the header's `warn`, "Codex CLI has no session scheduler; Codex app
  automations show when they fire".
- **`source`** is `claude`, `codex`, or `none` for a shell (no row).
- **Caps.** A Claude transcript up to 16 times the `--tasks` read range
  (about 4.25 GiB) is read whole, so `partial` is `false` (#850); a
  longer one, and a Codex rollout, are read as `--tasks` reads (`partial`
  likewise). 5000 rows, the newest kept, `dropped` counting the rest.
- **Saved state** (#850). A live Claude session's read is saved in
  `<sock>.schedules.state` (0600, written through a temp file and rename,
  only while the socket exists): the rows, the open calls and where the
  read stopped, keyed on the transcript's inode and a hash of its first
  4 KB. The next `--schedules` reads only the bytes past that point (about
  15-20 ms on a 1.4 GB transcript instead of a whole read, about 2.5 s on a
  loaded machine), and rewrites the file. A file of another inode, head or
  format version, one past the transcript's end, short or corrupt, or a
  symlink or not yours is ignored and the transcript read again. The file
  goes with the session (its end, `dch -k`). The whole
  read skips, unparsed, lines that cannot change a schedule row or its
  chapter (no `Cron`, `ScheduleWakeup`, `scheduled_task_fire`,
  `session_cron_carry`, no prompt, no sidechain line, in raw or
  `\u00XX`-escaped form), with the same answer as a full decode.

`--schedules` takes no other flag but `--json` (`dch: bad usage:
--schedules and --ref`, also `--search`, `--chapter`, `--clear`, `--tasks`,
`--memory`), and is a `--requests` request. `--follow` carries it (see
**Schedules in the stream** below; a dch before #686 exits 2 there). A
transcript that is gone
says `dch: no x-ray corpus` (exit 1). On `host:name` it runs on that host's
`dch serve`.

`dch --xray <n> --prompts --json` and `dch --xray <n> --refs --json`
(#767) are light reads of the corpus `--xray <n> --json` builds: the same
read, but only its prompts or its refs go out, newest first, so a client
drawing those two lists need not fetch the whole object. JSON lines:
`{"schema":1,"block":"prompts|refs","session","session_id","source":"claude|codex|shell|none","live":bool,"partial":bool}`
(`source` is the object's `corpus`, `partial` its `complete` negated), then
one row each, then `{"done":true,"count":N,"dropped":M}`.
- **`--prompts`**: `{"prompt":{"anchor","i","offset","at","kind","text"}}`
  per chapter, newest first; `anchor`, `i`, `offset`, `at` and `kind` are
  the object's chapter's, `text` its `title` (the prompt's first line, 120
  characters at most, the corpus keeps no more), then `"cut":true` when
  that line was cut at 120, `auto`, `summary`, `peer` and `tell` as a chapter
  has them, and `response_from` (#906: the anchor of the chapter holding
  the response) on a chapter that shares another's response (#615), exactly
  where the object's chapter has it; absent otherwise. `dropped` counts the chapters the corpus dropped (its 5000 cap)
  and those past `--limit`.
- **`--refs`**: `{"ref":{"key","shape","text","count","last_offset","last_at"}}`
  per ref the object would list, latest mention first (`last_at`, the
  epoch second of that mention, `null` when unknown; then `last_offset`);
  `key`, `shape`, `text`, `count` and `last_offset` are the object's.
  `dropped` counts the keys the index dropped and those past `--limit`.
- **`--limit N`**: at most N rows, 1 to 1000, 50 without it; anything else
  is `dch: bad usage: --limit takes 1 to 1000` (exit 2), and `--limit`
  without `--prompts` or `--refs` is a usage error too.
- The cost is the corpus build's, as `--json` (the transcript is decoded
  the same way); what it saves is the output: a few KB instead of up to
  4 MiB.

Each takes `--json` and `--limit` only (`dch: bad usage: --prompts and
--tasks`, also `--refs`, `--ref`, `--search`, `--chapter`, `--clear`,
`--follow`, `--memory`, `--questions`, `--schedules`, `--since`,
`--answer`), is a `--requests` request, and on `host:name` runs on that
host's `dch serve`. A dch before #767 exits 2 on either flag (`--prompts
is not an --xray flag of this dch`; a host's serve refuses it), so a
client can fall back to the whole `--json` read. Exit codes are
`--json`'s.

`dch --xray <n> --memory --json` lists what `<n>`'s agent remembers and
the instruction files in force, as JSON lines (#322):
`{"schema":1,"block":"memory","source":"claude|codex|none","title":null,"partial":bool}`,
then one `{"memory":{"id","title","note","kind","scope","updated","path","session","chapter","body"}}`
per file (`"cut":true` after `body` when it was cut), then
`{"done":true,"count":N,"dropped":M}`.
- **Memories** (Claude Code): the files of the `memory/` directory beside
  the session's transcript: one row per file the `MEMORY.md` index names
  (`- [Title](file.md) — hook`; a target with a `/` or a leading dot is
  not one), one per other `*.md` there; never the index itself, a dot file
  or a directory. `id` is the name without `.md`; `title` the index's
  title, else the frontmatter's `name`, else `id`; `note` the index's hook,
  else `description`; `kind` the frontmatter's `type` (top level or
  `metadata.type`) when it is `user`, `feedback`, `project` or
  `reference`, else `null`. No transcript: no memory rows.
- **Instruction files**, `kind: "instructions"`, `id` and `title` their
  path. Claude Code: the managed `CLAUDE.md` (`scope: "managed"`), the
  config dir's `CLAUDE.md` and `rules/**/*.md` (`user`), then for each
  directory from `/` down to the cwd (32 at most, so `~/CLAUDE.md` above a
  repo counts) its `CLAUDE.md`,
  `.claude/CLAUDE.md`, `CLAUDE.local.md` and `.claude/rules/**/*.md`
  (`project`); `AGENTS.md` and `.claude/AGENTS.md` instead when none of
  those is found. Codex: `$CODEX_HOME` (else `~/.codex`) `AGENTS.override.md`,
  else `AGENTS.md`, then the same per directory from the `.git` root (no
  root: the cwd only).
- **`session` and `chapter`.** `"wrote"` when a main-thread tool call wrote
  the file (Write, Edit, MultiEdit; a shell command naming its full path
  with a `>` redirect or `tee`, `rm`, `mv`, `touch`, `truncate`, `sd`,
  `sed -i`, `perl -i`; a Codex `apply_patch`), `"loaded"` when one read it
  (Read; any other shell command naming it), else `null`; wrote wins.
  `chapter` is the newest such turn's `anchor` from `--json`. The
  transcript is read in `--json`'s range; `partial: true` when that range
  may have dropped records.
- **Order and caps.** Memories touched this session first, the newest
  first; then the other memories, newest `updated` (the file's mtime, UTC)
  first; instruction files last, in load order, touched or not. `body` is the file's text, cut at
  16 KB (and further if its line would pass 64 KB); a file over 1 MB, a
  memory file that is a symlink, or anything that is not a regular file has
  `body: null` and is never followed or read. An instruction file may be a
  symlink: one to a regular file is read through, `path` the link's own. 50000 rows at most (`dropped` counts the rest).
  Nothing is written under the session's folders.
- **Kept bodies (`<sock>.xray.mem`, #898).** A live Claude session's
  memory bodies, as a one-shot or a `--follow` read them, are kept next to
  its socket by path and the stat they were read under (device, inode,
  size, mtime and ctime, to the nanosecond). The next answer still lists
  the directory and lstats every file, but opens only one whose stat
  moved; a file no longer listed drops out. A file added, removed or edited
  (even to the same size and mtime) shows as with nothing kept: the block
  is the same bytes. On 1241 memory files, a warm `--follow --tasks
  --memory --schedules` start: about 190 ms of CPU before, about 90 ms
  after. Same bounds as the saved read (64 MiB, 0600, only while the
  socket is there, removed with the session); a `memory_command`'s answer
  does not use it. `tests/xray_follow_dec_test.py` compares the block with
  and without it.

`--memory` goes with no other flag but `--json` (`dch: bad usage: --memory
and --tasks`) and is a `--requests` request; `--follow` carries it, with or
without `--tasks` (see below). On `host:name` it runs on that host;
a host whose dch predates it says `dch: <host>: the host's dch does not know
--memory` (exit 1).

#### Your own task or memory list (`tasks_command`, `memory_command`)

X-ray shows the agent's own task list and memory. To show your own instead
(a ledger, an issue tracker, a checklist, a notes folder), set a command in
your dch config:
```
tasks_command = ~/bin/my-tasks --open
memory_command = ~/bin/my-notes
```
- **Run.** dch splits the line into words, with no shell: single and
  double quotes group words, a leading `~/` is your home, and `$VARS`, `;`,
  `|`, globs and backticks are plain text. It runs on the machine where the
  session lives (through `dch serve`: that host's config and command; the
  asker sends only the session name, and for `define_command` the ref,
  which the asker chooses: see
  [Your own definitions](#your-own-definitions-define_command)), in the
  session's folder (else your home), stdin `/dev/null`, in its own process
  group. Its environment adds `DCH_SESSION` (the session name),
  `DCH_SESSION_CWD`, `DCH_AGENT` (`claude`, `codex` or empty),
  `DCH_AGENT_SESSION_ID` (the agent's conversation id, or empty),
  `DCH_SESSION_HARNESS` (the Claude Code or Codex session name, as
  `--ls-json`'s `harness`, but empty for a title Claude made itself:
  `harness_source` `auto`) and `DCH_SESSION_ALIAS` (its `alias`), both
  always set, empty when unknown, and `DCH_ROWS_MAX`. A config line over 1023
  bytes is never run cut: the built-in answer says `not a command line
  (the config line is over 1023 bytes)`.
- **Lines.** One JSON object per line on stdout; rows show as they arrive.
  An optional first line `{"title":"…"}` names the list (the header's
  `title`): a first line with `title` as its only key is always that, never
  a row (both examples below start so), so give a first row a second key
  such as `id`. A row has `title` (required), `id`, `status` (`pending`,
  `active`, `done`, `dropped`, or `in_progress`, `completed`, `deleted`; any
  other word is pending with the word as its `label`), `label`, `active`,
  `note`, `description` (the whole text, cut at 16 KB on a character, then
  `"cut":true` follows it, which a row may also send for a text it cut itself;
  `null` when absent or blank), `created`, `updated` (passed through as text: a reader treats a
  value that is not ISO 8601 as `null`), `blocked_by` (ids), `url` and
  `group`, bare or wrapped as `{"task":{…}}`. Text fields are cut as
  chapter titles are (120 characters, the first line); `url` is kept whole.
  `chapter` and `created_chapter` are `null`: a command's rows are not tied
  to the transcript. A line that is not a JSON
  object, has no title or is over 64 KB is skipped; the `done` line's
  `dropped` counts those, plus the row seen past the row cap.
- **Limits.** 5 s in all, 32 MB of output, 50000 rows (the first kept).
  Past a limit the process group is ended and the rows so far stay, so
  print what matters first. A program that leaves the group (`setsid`,
  `setpgid`) is not followed and keeps running.
- **Fallback.** At least one row: the command is the source
  (`"source":"command"`), and the header comes with the first row. No row:
  the built-in source answers exactly as without the command; a failure or
  timeout adds a one-line `warn` to its header (with stderr's first line),
  an empty answer with exit 0 says nothing. With no built-in list either
  (no X-ray corpus), a failure still answers: `"source":"none"`, the
  `warn`, no row. Rows and then a stop or a
  non-zero exit put the `warn` on the `done` line. The two sources are
  never mixed.

A markdown checklist (`TODO.md` in the session's folder):
```sh
#!/bin/sh
echo '{"title":"TODO.md"}'
grep -E '^[[:space:]]*[-*] \[[ xX]\] ' TODO.md 2>/dev/null | while IFS= read -r l; do
  case $l in *'[ ]'*) s=pending ;; *) s=done ;; esac
  t=$(printf '%s' "${l#*] }" | sed 's/\\/\\\\/g; s/"/\\"/g')
  printf '{"title":"%s","status":"%s"}\n' "$t" "$s"
done
```
The open GitHub issues of the session's repository:
```sh
#!/bin/sh
echo '{"title":"GitHub issues"}'
exec gh issue list --limit 200 --json number,title,url,updatedAt \
  --jq '.[] | {id: .number, title, url, updated: .updatedAt} | tojson'
```
`memory_command` answers `--memory` by the same rules: the same run,
environment, limits, fallback (the built-in memory answers when it gives no
row) and `warn`. A row has `title` (required), `id`, `note`, `kind`,
`scope`, `updated`, `path`, `session` and `body` (cut at 16 KB, then
`"cut":true`, which a row may also send for a text it cut itself; `chapter`
is `null`), bare or wrapped as `{"memory":{…}}`; a lone first
`{"title":"…"}` line names the list. Its header has `--memory`'s keys, with
`"source":"command"`.

#### A memory folder per Claude (`memory_dir_command`)

From 1.248.0 (#823). Off by default: with the key empty dch runs nothing
and every argv is exactly as typed.

```
memory_dir_command = ~/bin/my-memory session-dir
```

- **When.** Before every Claude launch dch builds: a spawn whose command
  is `claude`, every agent relaunch (`--restart --include-agents`),
  `--revive`, and a History resume typed into a revived shell. Codex,
  shells and other commands are left alone.
- **The Claude name.** Claude's own `-n`/`--name` in the argv
  (`--name=x`, `-nx` and clusters too); else, on a relaunch, the name
  the live Claude's session record carries unless Claude made it itself
  (`nameSource` `"derived"` or `"auto"`), which is how a `/rename` lands; on a
  revive or History resume the one the History record keeps with its
  `name_source` (records from before 1.248.0 have none: no name). No
  Claude name: no call and Claude's own folder; there is no fallback to
  the dch name. Since 1.318.0 a folder that was given under a title Claude
  made itself (`"auto"`) is no longer given; the folder and what it holds
  stay. To use it again, `/rename` the Claude to that title and relaunch it.
- **The call.** `<memory_dir_command> --session <claude-name> --dch
  <dch-name> --cwd <absolute cwd>`, split like `tasks_command` (no
  shell), in its own process group, 5 s at most, then SIGTERM and
  SIGKILL. Its first output line is the folder: taken only as an
  absolute path to an existing directory you own, not a symlink. An
  empty line: no folder. An answer that is not valid UTF-8 or whose first
  line holds a NUL byte is not taken (1.250.0, #826), nor one longer
  than 1024 bytes (1.252.0, #829).
- **Never blocking.** A failure (an exit other than 0, a timeout, a
  signal, a path not taken) launches without the folder and is traced;
  `--restart --json` and `--revive --json` say it in the result line's
  `memory_warn`.
- **The flag.** `--settings {"autoMemoryDirectory":"<dir>"}` as two argv
  entries right after the claude token, so a trailing `-- <prompt>` cannot
  swallow it. When the argv has its own `--settings <inline JSON object>`
  or `--settings=<object>`, the key is merged into that object instead,
  and your own `autoMemoryDirectory` there wins. A `--settings` that is
  no JSON object (a file path) is left alone, with a warning.
- **Never recorded.** dch gives the flag to the exec'd claude only: the
  session's argv (`--cmd`, `.meta`, the History record's `argv` and
  `agent.launch`, the argv a relaunch is built from) stays as typed, so
  each launch recomputes it from the current name and two relaunches
  never add it twice.
- **`--ls-json`.** `memory_dir` (after `harness_source`): the folder given to
  the session's Claude, left out when none was. It clears when a Claude
  typed into a shell (a History resume) exits (1.251.0, #827), also
  after a live master restart (1.253.0, #830).

#### Your own open questions (`questions_command`)

`dch --xray <n> --questions --json` lists open questions (a ledger's, a
review's) from your own command (#652):
```
questions_command = ~/bin/my-questions
```
- **Contract.** `tasks_command`'s: the same run, environment, lines
  (an optional first `{"title":"…"}` line), limits and `warn`. A row has
  `title` (required), `id`, `status` (read as a task's: `pending`,
  `active`, `done`, `dropped`, any other word pending with the word as its
  `label`), `label`, `note`, `created`, `updated` and `url`, bare or
  wrapped as `{"question":{…}}`, cut and checked as task rows are. Optional, left
  out when absent or malformed: `description` (right after `note`, the
  whole text as a task's, cut at 16 KB with `"cut":true` after it; left
  out, not `null`, when absent, blank or not text), `options` (at most 8 strings, 300 bytes each),
  `recommended` (a string, 300 bytes) and `asker` (a session-like name, 64
  bytes). Control characters, C1 and bidi controls are removed from them as
  from titles. The header gains `"answer":true` when `answer_command` is set.
- **Output.** `--tasks`' header (`schema`, `session`, `session_id`,
  `source`, `title`, `partial`), one row per question, the `done` line:
  ```json
  {"schema":1,"session":"api","session_id":"…","source":"command","title":"dch questions","partial":false}
  {"question":{"id":"OQ-3","title":"Ship the flag on?","status":"pending","label":"OPEN","note":"asked in review","created":"2026-11-20T10:00:00Z","updated":"2026-11-21T09:30:00Z","url":null}}
  {"done":true,"count":1,"dropped":0}
  ```
- **No built-in list.** No command, a command with no row, or a failure:
  `"source":"none"`, no row (a failure's `warn` in the header, as
  `--tasks` gives it), exit 0.
- **The kept answer** (#789, live sessions). A clean run (exit 0, not
  stopped by the clock or a cap) of a live session's read, the master's
  pass below included, keeps its whole answer, the lines as printed, in
  `<sock>.questions.json` (written whole by rename, mode 0600, read only as
  a regular file of yours up to 4 MB, keyed to the session id and the
  `questions_command` and `answer_command` lines, so another conversation
  or command never gets it; gone with the session, with
  `questions_command`, and, every session's in the socket directory,
  after a successful `--answer`: the questions behind them are shared).
  An `--answer` also blocks runs that started before it from keeping the
  old list again: it notes its time in `.questions.dropped` in the socket
  directory, and a run that started earlier keeps nothing, its kept answer
  read as none (#795). A clean answer over 4 MB is not kept, and the older
  kept answer goes with it (#795). With a `questions_watch` line (#856,
  for example `questions_watch = ~/.todos/ledger.sqlite3
  ~/.todos/ledger.sqlite3-wal`), the kept answer also holds a stamp of
  that line and of each file it names (device, inode, size, mtime to the
  nanosecond; a missing file is a stamp too), taken before the run. A read
  finds it and:
  - **Fresh** (under 10 s old: it absorbs a burst of reads, such as the
    drawer's, and never hides a new question longer): answers it at once,
    the command not run; the header gains `"cached":true,"age":<seconds>`.
    A live Claude's kept answer also names the Claude's session record, so
    a fresh read takes the session id from that record (still that live
    Claude's, the only one in the session) with no walk of every process:
    ~10 ms from spawn, the floor of a one-shot (#858).
  - **Watched files unchanged** (#856, any age): the same, an exact
    answer: `"cached":true,"age":<seconds>`, the command not run. The stamp
    must match the current `questions_watch` line and every file it names
    (missing then and now is unchanged); a changed list, a changed file or
    a kept answer with no stamp is older.
  - **Older** (#856; no `questions_watch`, or the stamp changed): answers it
    at once all the same, its header with
    `"cached":true,"age":<seconds>,"refreshing":true`, and starts one
    background refresh: `dch --xray <n> --questions --json` run detached
    (nothing on the read's own output, never waited for), queued on
    `.questions.lock` behind the masters' passes so runs stay one at a
    time machine-wide, at nice 10, with the read's environment and the
    command's usual one. It runs the command as the master's pass does and,
    clean, keeps its answer (an `--answer` meanwhile keeps nothing, as
    above), so the next read gets it, `cached` and not `refreshing`. A
    session has at most one refresh pending or running
    (`<sock>.questions.refresh` holds its lock; a read meanwhile starts
    none and answers `refreshing` again) and starts at most one per 10 s
    (to the microsecond). A failed or timed-out one keeps the old answer
    and records its `warn` in that file (#861: one line, `<start µs>
    <failed start µs> <warn>`; a bare epoch in seconds from 1.269.0 still
    reads). Until a refresh or a pass keeps a newer answer, a read past
    the 10 s answers the kept one as a failed foreground run does (below):
    `"stale":true` and that `warn`, plus `"refreshing":true` only while a
    refresh is pending or running (one it started, rate limit allowing, or
    one already on its way); in the 10 s after a failed start, stale with
    no `refreshing`. With no failure recorded, a read in those 10 s answers
    `refreshing` with none started. Usually the new answer lands within
    about 0.5 s; behind other runs on the lock, seconds. A read never runs
    the command itself while a kept answer exists, unless no refresh can
    start (that file is not a regular file of yours, or no fork): then it
    runs it, clean its answer, kept again; failed, timed out or stopped at
    a cap (50000 rows, 32 MB), the kept answer, its header with
    `"cached":true,"age":<seconds>,"stale":true` and the failed run's
    `warn` (`"questions_command: exit 1"`, `"…: stopped early after 5 s"`),
    exit 0. The master's pass runs the command, except (#902) while the
    kept answer has a `questions_watch` stamp that still matches, a
    `<sock>.questions` count exists, and the answer is under 60 minutes
    old (#915; 10 before): then it keeps both as they are (its schedules
    count still runs). Past that it runs anyway, so a file missing from
    the watch list hides a new question no longer than that. No `questions_watch`: every
    pass runs it.
  - **None kept** (a session that is not live, a first read, a key
    mismatch): as before; a failure is `"source":"none"` with its `warn`,
    exit 0. No `questions_command`: `"source":"none"` and no `warn`, never
    a kept answer.

  The rows are unchanged. A client tells the answers apart by the header:
  `"refreshing":true` (the last good list, `age` seconds old, a newer one
  on its way: read again shortly), `"stale":true` (the last good list,
  `age` seconds old, the last run, foreground or background, failed: say
  so; with `refreshing` too, another is on its way), `"source":"none"` with `warn` (the command failed and
  nothing is kept), `"source":"none"` without `warn` (no command, or no
  question). Every one of these exits 0. A non-zero exit is never the
  command's: 1 no such session (not running, or its master did not
  answer), 2 bad usage, 3 the answer could not be written to standard
  output; through `host:name` also 4 gate, 6 the host lacks `xray`, 7
  unreachable.
- **The count in `--ls-json`** (#755). Each live session's master runs
  this same read (`--questions` on itself, the same environment and 5 s
  clock) a few seconds (3 s plus a random 0-10 s) after it starts and then
  every 60 s plus a random 0-5 s, while `questions_command` is set (the
  config is read again each time), never in the master's own loop. Runs are
  queued machine-wide: one at a time across all your sessions (a lock file,
  `.questions.lock` in the socket directory, held for the run; a master
  that finds it busy tries again 0.5-1.5 s later), each at nice 10. From
  1.244.0 (#815) the waiters go in order, oldest-due first: a master that
  finds the lock busy leaves a small file under `.questions.q/` in the
  socket directory with the time it became due, and a master that gets
  the lock while an older waiter is still alive lets it go first, so with
  many sessions and slow runs each still gets its turn. A gone master's
  file is dropped (its pid is checked, and a file not renewed for 10 s
  no longer counts). From 1.246.0 (#819) the waiter at the head of the line
  retries within 0.1-0.25 s, so the lock does not sit idle between queued
  runs (the others still wait 0.5-1.5 s), and a master that exits cleanly
  removes its own queue file. A clean run (exit 0, not
  stopped by the clock or a cap) leaves its `pending` rows' count in
  `<sock>.questions`, which `--ls-json` shows as `"questions"`; a failed
  or timed-out run keeps the last count. A `--questions` read of a live
  session that runs the command cleanly stores its count the same way, so
  the list follows an answer at once. With no `questions_command` the
  file goes and the key with it. `DCH_QUESTIONS_TICK_MS` (test-only)
  replaces both delays and turns their jitter off. From 1.219.0 a
  `--questions` read stores the count only for a master that reports 1.217.0
  or later (an older or unknown one never refreshes it), and a master whose
  `dch` binary can no longer be run (exit 127, such as an upgraded-away
  keg) removes the file, so the key goes away instead of going stale.
- **Schedules ride the same run** (#766). That run, whether or not
  `questions_command` is set, then reads the session's schedules as
  `--schedules` does (its output dropped) and leaves the count of rows it
  lists as `pending` in `<sock>.schedules`, which `--ls-json` shows as
  `"schedules"`; a read that finds no transcript, or fails, removes the
  file, so the key goes (unknown, #773), and a session that is not live
  stores `0`. It skips the read while the transcript (or Codex rollout)
  keeps the same inode, size and modification time, the project's
  `.claude/scheduled_tasks.json` the same size and time, the Claude still
  running, and no counted cron has reached its 7-day expiry: the stored
  count stands. A full read is bounded as `--tasks`' is (`partial`); on a
  machine with 22 sessions and transcripts up to 2.3 GB, reading them all
  once took 8.6 s of CPU (0.5 s at most per session), and an idle session
  costs a stat after that. Only that run writes the file: a `--schedules`
  read of your own does not.
- **Usage rides it too** (#965). The same run then adds what the agent's
  transcript and its subagents' files grew by to `<sock>.usage` (counts per
  10 minutes and model, their sums, and how far each file is read), and
  `--ls-json` shows those sums as `"usage"`, `at` being when the run last
  looked: a list never reads a transcript. The window is
  the 10-minute slots that end in the last 24 hours, so it holds up to 10
  minutes more. A message written on several lines counts once; `<synthetic>`
  messages do not count. A model has one `cache_write` in place of the two
  keys when the transcript does not tell 5-minute and 1-hour writes apart,
  and none for Codex, whose rollout has no such count (a Codex's own
  subagents, threads of their own, are not in it). The first look goes back
  to the start of the window by time, not through the whole file (a Codex
  rollout is read whole: its counts are running totals); a run reads about
  256 MB at most, the next goes on, and until all is read the key is left
  out. It is also left out when nobody looked for 10 minutes, and before
  the first look. After `/clear` or another `--resume` the counts stay and the
  new conversation is added; lines a fork copied into its new file are not
  counted again (Claude: macOS only, told by the file's birth time). A file only
  cut shorter keeps its counts, and the messages stamped after its last write
  before the cut are added (to the second; a Codex rollout: what is written
  after the run that saw the cut). One replaced by another of its name (or cut and grown past where the
  last run stopped) starts all anew: the conversations before it go too. A
  subagent that runs on over a `/clear` still counts: Claude Code goes on
  writing it in the new conversation's folder. With the agent
  gone the key stays while the window holds something; a session that had
  a Claude and then a Codex shows the later one only. At most 16 models, a name at most 64 bytes. A
  `dch serve` watch stream sends the usage along with other changes, and
  with none for 5 minutes for its own sake, as `at` moves every minute.

`--questions` goes with no other flag but `--json` (`dch: bad usage:
--questions and --tasks`, also with `--memory`, `--ref`, `--search`,
`--chapter`, `--clear` and `--follow`: the stream carries no questions
block, so poll it), and is a `--requests` request. On `host:name` it runs on
that host's `dch serve`, with the host's config and command.

##### Answering (`answer_command`)

`dch --xray <n> --answer <qid> - --json` records the operator's answer to
one open question (#692), the way Prosper's Questions tab sends it:
```
answer_command = ~/bin/my-answer
printf 'Yes, ship it.' | dch --xray api --answer OQ-7 - --json
```
- **The qid**, 1 to 32 of `A-Z a-z 0-9 . _ -`, not starting with `-`, is
  the command's last argv word; the answer is never in argv (`ps` would
  show it): `-` is always standard input, read to its end (5 s at most).
  One trailing newline is dropped. The text must be 1 to 4000 bytes of
  UTF-8 with no control character but LF and tab, and not only blanks (spaces,
  tabs, newlines: `dch: bad answer: …`, exit 2, nothing runs); `host:name`
  trims the same one newline.
- **The run.** `questions_command`'s: the same session, environment
  (`DCH_SESSION`, `DCH_SESSION_CWD`, `DCH_AGENT`, …), cwd, no shell and
  5 s clock. Its stdin holds the text and one newline, then ends. Its
  stdout is ignored; its stderr's first line is the `detail`.
- **The result**, one JSON line:

  | Command exit | Line | dch exit |
  | --- | --- | --- |
  | 0 | `{"answered":true,"id":"OQ-7"}` | 0 |
  | 5 or 3 | `{"answered":false,"id":"OQ-7","why":"not_open","detail":"…"}` | 5 |
  | 4 | `{"answered":false,"id":"OQ-7","why":"no_question","detail":"…"}` | 5 |
  | 2 | `{"answered":false,"why":"refused","detail":"…"}` | 3 |
  | other, killed, the clock | `{"answered":false,"why":"failed","detail":"…"}` (`timeout` past 5 s) | 3 |
  | no `answer_command` | `{"answered":false,"why":"no_command"}` | 1 |

- **The operator's only.** From inside a session (`DCH_SESSION` set) it
  is refused: `dch: --answer is the operator's: not from inside a
  session`, exit 2. A speed bump for an agent's shell, not a wall.
- **Usage.** `--json` only: `dch: bad usage: --answer and --tasks`, also
  with `--follow`, `--memory`, `--questions`, `--schedules`, `--ref`,
  `--search`, `--chapter`, `--clear` and `--since`; not in `--requests`.
  On `host:name` the client reads the text and sends it in the request;
  the host's `dch serve` checks the qid and text again and runs the
  host's `answer_command` (no opt-in). A host whose dch does not know it:
  `dch: <host>: the host's dch does not know --answer`, exit 1.
- **Telling the session (`--notify <session>`, #693).** Once the answer is
  recorded (exit 0 only; any other result sends nothing and has no
  `told`), dch tells one live session in the same socket dir as `<n>`:
  `--answer OQ-7 - --notify api-main --json`. The text is
  `OQ-7 answered: <ruling>`, each LF and tab a space and runs of spaces
  one. A Claude Code session gets it through Claude's native inbox (the
  peer record of that very Claude, found by its pid and session id, never
  by name; see [Native Claude and Codex
  messages](#native-claude-and-codex-messages)): Claude queues it into a
  running turn. The frame names no reply address (dch has no inbox) and
  its sender is `operator (dch xray)`. A Codex session gets one `--say`,
  no retry. The result line gains
  `"told":{"session":"api-main","via":"native"|"say","ok":true}`, or
  `"ok":false` with a `why`: `no_inbox` (that Claude publishes no peer
  record) or `failed` (the frame was not written); `--say`'s `prompt`,
  `draft`, `no_screen`, `not_foreground`, …; `no_agent` (a shell, no
  agent) and `no_session`. Claude sends no receipt, so `ok` means the
  frame was written. The exit stays the answer's: telling is best effort.
  The session is a plain name (1 to 64 of `A-Z a-z 0-9 . _ -`, not
  starting with `-`: `dch: bad notify: …`, exit 2); `--notify` without
  `--answer` is `dch: bad usage: --notify comes with --answer`. On
  `host:name` the flag goes with the request and the host tells its own
  session (it alone reaches that Claude's socket).

##### Telling a session (`tell_command`)

`dch --tell <n> --id <id> --kind <kind> - --json` gives a live Claude Code
session a text of the operator's (#979), the way Prosper sends a voice
message. It stores the text first:
```
tell_command = ~/bin/my-store
printf 'Ship it after lunch.' | dch --tell api --id m1 --kind voice - --json
```
- **The text** is always standard input (`-` and `--json` are required), read
  to its end (5 s at most): 1 to 12000 bytes of UTF-8 with no control
  character but LF and tab, and not only blanks. One trailing newline is
  dropped. The text is in no argv, no log and no file of dch's.
- **The id and the kind** are each 1 to 32 of `A-Z a-z 0-9 . _ -`, not
  starting with `-`.
- **The store.** `tell_command` runs as `answer_command` does (no shell, 5 s,
  its stdout ignored, its stderr's first line is the `detail`), with the
  kind and the id as its last two words, the text and one newline on its
  stdin, and `DCH_SESSION`, `DCH_SESSION_HARNESS`, `DCH_SESSION_ALIAS` and
  `DCH_SESSION_CWD` of the told session.

  | Command exit | In the line | The session |
  | --- | --- | --- |
  | 0, or 5 (stored already) | `"stored":true` | is told |
  | 4, the id is taken by another text | `"stored":false,"why":"id_taken","detail":"…"` | is not told |
  | 2 | `"stored":false,"why":"refused","detail":"…"` | is told |
  | other, killed, the clock | `"stored":false,"why":"failed","detail":"…"` (`timeout` past 5 s) | is told |
  | no `tell_command` | `"stored":false,"why":"no_command"` | is told |

- **A slow store does not hold the session up.** When `tell_command` has not
  ended after 1 s, the session is told then. dch goes on waiting and prints
  its one line at the end, with the true outcome: an exit 4 that late gives
  `"stored":false,"why":"id_taken"` beside `"told":{…,"ok":true}`.
- **What Claude reads**, from the sender `operator (dch tell)`:
  `<kind> message <id> from the operator. Text: <text>`, on one line (each LF
  and tab a space, runs of spaces one). The kind `voice` adds that the text is
  transcribed speech, and asks for a first answer of one or two sentences to be
  read aloud, written as a normal message before the first tool call (#994).
  A `<` before a letter, a `/` or an invisible character (a zero
  width space, a direction mark) gets a backslash after it, so the text cannot
  end the message or look like one of Claude Code's own tags. Claude queues
  the message into a running turn.
- **Once per id.** dch keeps the last 64 ids it told a session, each with a
  hash of its text, in a file next to the session's socket that goes with the
  session. The same id and text again sends nothing: `"ok":true,"again":true`.
  The same id with another text: `"ok":false,"why":"id_taken"`. An id whose
  telling failed can be sent again. When dch cannot write that file (a full
  disk, a read-only folder), the session is told all the same and one line on
  stderr says that the same id again would tell it again.
- **The result** is one line, `told` as in the example above, or with
  `"ok":false` and a `why`: `not_claude` (a Codex), `no_agent` (a shell),
  `no_session`, `no_inbox` (that Claude publishes no peer record), `failed`
  (the message was not written) or `id_taken`. The text is stored in all of
  these but the last, and but for a host dch does not know (below). Claude
  sends no receipt, so `ok` means the message was written. Exit 0 told, 3 not
  told, 2 usage.
- **The operator's only.** From inside a session (`DCH_SESSION` set) it is
  refused, exit 2, as `--answer` is. Another user you let in with
  `dch serve --allow-user` can use it too, and is `operator (dch tell)` to
  Claude as well.
- **Another host.** On `host:name` (or with `--host`) that host's `dch serve`
  checks all of it again, runs its own `tell_command` and tells its own
  session (no opt-in). A host whose dch does not know it: exit 6. A
  `host:name` whose host your dch does not know is `no_session`, and its text
  is not stored, unless a session here has that exact name.

##### Stopping a working Claude (`--interrupt`)

`dch --interrupt <n> --json` types one Escape to a working Claude Code
(#981), as the Esc key does. `--keys <n> esc` types whatever is open; this
verb looks first, and the look and the Escape are one step in the session's
own dch process, which has the screen. It writes the Escape only when Claude
is in front and at work, its composer is there, nothing is open that would
take the key and no input waits. Nothing is typed otherwise, and the line
says why:
```
{"session":"api","ok":true}
{"session":"api","ok":false,"why":"prompt"}
```

| `why` | Nothing was sent, because |
| --- | --- |
| `not_working` | the screen shows no work, or the program wrote nothing for 30 s |
| `prompt` | a permission prompt, question, plan, menu or tip is open |
| `busy` | the program writes without a pause, or has input it has not read |
| `not_foreground` | Claude is suspended or in the background |
| `no_agent`, `not_claude` | no agent runs there; a Codex does |
| `no_session` | no live session has that name |
| `no_screen` | the screen cannot be read (dch-lite, `DCH_NO_VT` or `DCH_NO_DETECT` in the session), or no composer is on it: a dialog dch does not know |
| `old_master` | the session's dch process is older than 1.316.0: `dch --restart <n>` |
| `failed` | the session's dch process did not answer in 2 s, or the write failed |

- **`ok` means the Escape was written**, not that the turn has ended: read
  `--status` for that. In vim mode the first Escape may only leave INSERT.
  While Claude shows a subagent, that agent stops.
- **The gap that stays.** A prompt that Claude has decided on but not drawn
  yet is not on the screen, and one drawn between the last look and the write
  (well under a millisecond, a few on a loaded machine) is missed too. The
  Escape then declines that prompt. It can never approve one.
- **Not seen as open:** a completion or slash menu under the composer that no
  rule knows, and an unfinished paste. Text on the screen that quotes `esc to
  interrupt` reads as work. Two requests before Claude draws again can both
  send.
- **The operator's only.** From inside a session (`DCH_SESSION` set) it is
  refused, exit 2.
- **Another host.** `host:name` (or `--host`) asks that host's `dch serve`,
  with no opt-in: whoever may use it can send keys already. A host whose dch
  does not know the verb: exit 6.

Exit 0 sent, 3 not sent, 2 usage.

#### Your own definitions (`define_command`)

X-ray defines a ref only from what the transcript shows (a heading, a
`title:` line, JSON with an id and a title, a `--title`). A ref from your
own ledger or tracker that the session never printed has no definition. Set
a command that looks it up:
```
define_command = ~/bin/my-define
```
- **When.** `dch --xray <n> --ref <ref>` (and the card, Enter on a ref) runs
  it after the transcripts are read, only when they gave no definition, so
  a transcript definition never waits for it; the card shows "searching"
  meanwhile and never blocks. A lead-in (`D5`) does not count as a
  definition here, but it does not wait either (#575): when it is the only
  one, `--ref` writes it first as a `lead` line (the `definition` object
  under the key `lead`) just before the command runs, and the card shows
  it at once. The first `definition` line after it replaces it: the
  command's answer, or with none the lead-in's own `definition` line just
  before `done`, as without a command. `--ref`'s `definition` lines stay
  final, so a reader that wants the settled answer reads them and skips
  `lead`. The Refs list runs nothing.
- **Run.** As `tasks_command`'s (no shell, the session's folder else your
  home, its own process group, the same environment, your own config only,
  through `dch serve` the host's), with the ref as written (`OQ-97`,
  `#1343`, `o/r#831`, a full SHA, a URL, `./x.c`) as the last word, and in
  its environment `DCH_REF` (the same), `DCH_REF_KEY` (X-ray's key text: a
  commit's first 7 hex digits, a GitHub pull URL as `o/r#41`, a file's
  absolute path) and `DCH_REF_SHAPE` (`ticket`, `issue`, `pull`, `commit`,
  `file`, `url` or `term`). As written means the `--ref` text (trimmed), the text
  you type for ^R in the view, and a peer's text through `dch serve`;
  Enter on a row of the Refs list sends the fullest form the row has: a
  commit's longest SHA seen (also when it came from a commit URL, whose
  repo X-ray does not keep), any other row its key text, which there
  equals `DCH_REF_KEY`.
- **Untrusted.** The ref comes from a transcript, the screen or (through
  `dch serve`) a peer, who chooses it: treat it as input, not as a word
  you wrote. A ref that starts with `-` (its text or its key) never runs
  the command, so your program never sees it as an option: `define_warn`
  says `define_command: not run for a ref starting with -`. `dch serve`'s
  log line for the request records the ref.
- **Lines.** Up to 8 JSON lines, or one plain-text first line. JSON: one
  object per line, each a definition: `title` (required, cut as titles
  are), `body` (up to 20 lines and 2 KB), `url` and `status`; a line that
  starts with `{` and does not parse (invalid UTF-8 in it, say) is skipped.
  Output whose first line is not a JSON object is plain text: that line is
  the title (bad UTF-8 as U+FFFD) and the only definition, the rest is
  ignored. A leading byte order mark and terminal escapes are taken out
  of each line before it is read, so a JSON line wrapped in colour codes
  is still JSON, and the first line is the first that still has text, so a
  colour reset on its own line does not count. Terminal escapes and
  control characters (C0, DEL, C1 such as U+0085 and U+009B, bidi controls
  such as U+202E) are taken out of titles, bodies, statuses, urls and the
  stderr line in `define_warn`.
- **Limits.** 5 s (as `tasks_command`'s) and 1 MB of output; past a
  limit the process group is ended. The definitions count only once the
  command has exited 0: a failure (no such program, a non-zero exit, a
  timeout, the 1 MB cap, nothing printed, out of memory) gives no definition, also when
  it printed some first. The card says "No definition found" and the
  reason after it (`define_command: exit 3: <its stderr's first line>`,
  `stopped early after 5 s`, `stopped early at 1 MB of output`, `out of
  memory`), the `done` line's `define_warn` the same. A 9th line that is a
  definition ends the command and its first 8 stand whatever it would
  have exited with (dch's cap, not a failure); any other line past the 8th
  (blank, escapes only, not a definition) is read and ignored, and the
  exit status decides as above.

Each answer is a `definition` line of `<n>`'s with `"source":"command"`,
`"rule":"command"`, `at`, `offset` and `chapter` `null`, the body as its
`passage`, and its `url` and `status`. The card marks it
`· your define_command`.
```sh
#!/bin/sh
# a ledger entry by its id: OQ-97 or #1343
id=${1#\#}
exec my-ledger get "$id" --json | jq -c '{title, body: .note, status}'
```
The command never gets a ref that starts with `-`, so `"$id"` needs no `--`
before it.

`dch --xray <n> --follow --json` streams NDJSON, each line with
`schema:1`. The first line is `{"schema":1,"snapshot":{…}}`, holding the
`--json` object. Then come deltas as the corpus grows, at most one batch
every 250 ms:
- `{"schema":1,"chapter":{…}}`: a new chapter. A known `anchor` replaces
  that chapter, for example when its `error` turns on.
- `{"schema":1,"ref":{…}}`: the whole ref object for a key whose count,
  `last_offset`, definition, title or `underline` changed (a screen row's
  ref gets one when the row scrolls into the ring: its seq changes). For a
  shell, `count` can go down and `underline` can turn off. `count:0` removes
  the key, also one its kind's room let go.
- `{"schema":1,"evict":{"seq":S}}` (shell only): the ring's oldest records
  went, and its head is now `S`. It is the first line of its batch. Drop the
  chapters whose `offset` is below `S`, then apply the batch's refs.
- `{"schema":1,"reset":{"why":…}}`: drop what you hold for the session. A new
  snapshot follows at once.
  - `"rotated"` means a Claude Code `/clear`, another transcript or none, a
    Codex whose thread id changed (a new thread, or none) or whose rollout
    appeared or was replaced, an agent that exited, or a shell whose ring
    paused for an agent, resumed after one, or got a new `session_id`.
  - `"shrunk"` means the transcript or rollout was cut.
  - `"cleared"` means `--clear`, ED 3 or RIS emptied a shell's ring. It never
    comes with `evict`.
  - `"evicted"` means one eviction changed more than 256 keys (sent at most
    once a second), or a shell chapter went while its prompt record is still
    in the ring, which no line could remove.
  - `"full"`: a wider read replaces a narrower one. A transcript over 2 MB
    first sends a fast snapshot of its newest 2 MB alone (`complete:
    false`, `why: "range"`; 1.272.0, #851: about 35-40 ms from spawn at
    any size, 32 MB and 0.2 s before; its `other_projects` is the full
    count, worked out alongside the read), then `reset`
    `full` and the snapshot of the usual range, read in slices between
    events (1.270.0, #849), so block command answers and wakes are sent
    while it reads. A transcript past the
    per-file range (272 MB) then sends one more: its capped snapshot is
    followed by the whole-file one, read in the background. Lines written
    meanwhile come as deltas after the last snapshot of each pair; none
    are lost.
  - `"restarted"` means a `--restart` of the session: the same session under
    a new master image, reconnected.

Applying the deltas to the snapshot gives the `--json` answer of that moment.
Top-level fields (`lines`, `complete`, `why`, `mentions_only`,
`chapters_evicted`, `dropped_keys`) change only with a snapshot. `refs` match
`--json` as a set: `--json` orders refs of the same count by first
appearance, and a `ref` line carries no position. Past 5000 chapters, a
Claude Code stream sends no line for the oldest chapter `--json` drops, so a
client can hold more chapters than `--json` shows. When the 4 MiB cap left
a ref out of the snapshot, a change to that ref or its removal sends no line
until the next snapshot. A new key still sends one.

With `--recent` every snapshot, one after a `reset` too, is [the small
object](#x-ray-queries---xray), and no `ref` line comes. A `chapter` line comes
for any chapter that is new or changes, so it can carry one the snapshot did
not have: put it in its place by `offset`. A chapter that leaves the newest 10
is not announced, so a client that wants only 10 drops the others itself, and
what it holds is then not the `--recent --json` answer of that moment.

**Tasks and Memory in the stream.** `dch --xray <n> --follow --tasks
--memory --json` (either flag alone too) adds them to the same stream, so a
client needs no `--tasks` or `--memory` polls and the transcript is read
once. A dch before this exits 2 with `dch: bad usage: --tasks and --follow`,
which a client can use as its version probe.
- After every snapshot (the first, the 2 MB fast one included, and each
  one after a `reset`): the blocks cheapest first (1.270.0, #849; before
  it tasks, memory, schedules): the `--schedules` lines, the `--tasks`
  lines, then the `--memory` lines, each block whole from its header to
  its `done` line, in the one-shot shapes; blocks never interleave, and
  a command's answer is sent whole when it lands (its own block, after
  the one being written). A tasks header has
  `session`; a memory header does not. A session with no corpus gives a
  `source: "none"` block. Each header's `block` (`"tasks"`, `"memory"`)
  says which block it opens.
- **Complete or not (#783).** Every list header on the wire, one-shot or in
  the stream (tasks, memory, schedules, questions, prompts, refs), carries
  `partial`; the `--json` object and each snapshot carry `complete` and
  `why`. `partial: false` is the whole list as dch knows it now, an empty
  one included. `partial: true` means rows may be missing and more are on
  the way or were cut: the 2 MB fast snapshot's blocks and a capped read's
  (the reset `full` and its whole blocks follow) and a capped one-shot
  read. A follow with a `tasks_command` or `memory_command` sends no
  block for it until the command first answers (#900; before, a built-in
  block with `partial: true` stood in, #783). A client shows `partial: true` as loading, never as "no
  rows" or as the final count.
- Then, in the same 250 ms batches as the other deltas:
  - `{"task":{…}}`: a task's whole row, keyed by `id`, when it changes or
    is new. A row that leaves the list (a shorter TodoWrite list) sends
    `{"task":{"id":…,"gone":true}}`.
  - `{"memory":{…}}`: a memory's or instruction file's whole row, keyed by
    `id`, when it changes or is new; `{"memory":{"id":…,"gone":true}}`
    when it is gone.
  - its `done` line, after its rows' lines, when it changes (its `count`,
    `dropped` or `warn`).
  - a whole block again when its header changes (its `source` or
    `partial`), or when row lines could not give its rows: rows it kept
    in another order, a new row not last, or an `id` it lists twice, now
    or before (the one-shot lists both rows).
  A client keeps a whole block's rows as listed, then replaces a row by
  its `id` in place, adds a new one last and removes a gone one; that
  gives the one-shot's rows in its order.
- Tasks and the memory rows' `session` and `chapter` come from the
  follow's own read of the transcript. The memory directory is watched
  (kqueue, inotify) and listed again when it changes and once more 1 s after (a file's
  content may land after its create), when a tool call
  touches a `.md` file, and every 30 s (an edit in place that kqueue does
  not see).
- A `tasks_command` or `memory_command` runs as for the one-shot form:
  once when the follow starts, before the transcript is read (1.270.0,
  #849; its answer sent after the first snapshot's blocks, never before
  that snapshot), and again 5 s (tasks) or 30 s (memory) after its last
  run ended. A later snapshot sends its last answer again and starts no
  run of its own, unless that timer is due, the command has not answered
  yet, or the session it answered for changed (another session id, cwd
  or agent: a new run then); before 1.270.0 each snapshot started one.
  While its answer stays the same, the tasks run's 5 s doubles
  after each run up to 30 s, back to 5 s on a changed answer or a
  transcript batch. A changed answer is sent as the row deltas above
  (a changed or new row's line, a gone line for a row it no longer
  lists, its done line when it changed), or whole in the cases above
  (a changed header, rows in a new order, an `id` twice). Every run
  goes on beside the stream (one of each at a time): a slow or hung command
  never holds back the transcript's lines. So the block after a snapshot
  is the command's last answer; before its first answer there is none
  (#900: no built-in stand-in), and that answer comes whole when it
  lands. A run that fails answers the built-in block (`source: "none"`
  or the transcript's) with the `tasks_command:` or `memory_command:`
  warn, as at the start (#2268); the next good answer replaces it,
  whole when its header differs, else as row deltas. One still running
  when the follow ends, or is signalled, is stopped with it.

**Schedules in the stream.** `--schedules` joins the same stream (#686),
alone or with `--tasks` and `--memory`. A dch before this exits 2 with
`dch: bad usage: --schedules and --follow …`, which a client can use as
its version probe.
- After every snapshot, first, before the tasks and memory blocks
  (1.270.0, #849; after them before): the `--schedules` lines, the block
  whole, in the one-shot shape
  (`"block":"schedules"`). Then, in the same batches, the rows that move,
  by the tasks rules above: `{"schedule":{…}}` a new or changed row,
  `{"schedule":{"id":…,"gone":true}}` one that left (only past the 5000
  cap), its `done` line when it changes, and the whole block again when
  its header changes or its rows' order does. Its rows come from the
  follow's own read of the transcript; it has no command and no timer.
  With a saved state (#854; `<sock>.schedules.state`, **Saved state**
  above) a Claude transcript's block is read from it and the bytes past
  it, so the first snapshot's block is already whole (`partial` `false`,
  a few ms) and so is every block after it; with none, the first blocks
  say what the follow has read (`partial` `true` on a long transcript)
  until its whole-file pass catches up, which then saves the state.
  Durable crons (#689) are reconciled with the session's
  `.claude/scheduled_tasks.json` on every block build, as the one-shot does
  (the file is reread then; a change alone builds nothing, the next
  transcript line does).
- The session's Claude (or Codex) leaving: the master wakes the follow,
  which sends `reset` `rotated` and the shell's snapshot, then this block
  again, whole: the agent's rows with `"live":false`, its pending crons and
  wake-up `ended` (as the one-shot after the agent exits). The session
  ending sends the block once more the same way, as the stream's last
  lines, before exit 0. A Claude started again gets its own live block
  after its snapshot.
- Time sends nothing: a recurring cron passing its 7 days (`expired`), a
  `next` that passes. A client counts down from `next` and turns a row
  expired at `expires` itself; a later batch's block agrees.

**Perf line (`--perf`, #853).** Opt-in: without it no line changes. With
it, `--follow --json` and the `--json` one-shots (the object, `--schedules`,
`--tasks`, `--memory`, `--questions` and the other `--json` forms) also print
one line:
`{"schema":1,"perf":{"exec_ms":…,"resolve_ms":…,"query_ms":…,"load_ms":…,"bytes":…,"blocks":{"schedules":…,"tasks":…,"memory":…},"snapshot_ms":…}}`.
Each value is ms (0.1 ms steps) from the process's exec, as the kernel
records it (`proc_pidinfo` on macOS, `/proc/self/stat` on Linux), so the
caller's spawn cost counts: `exec_ms` reaching `main`, `resolve_ms` the name
resolved, `query_ms` the master's first answer after it, `load_ms` and
`bytes` the first transcript read, the range it covers, never past the file
(`--search` and `--since` read in windows and rounds: not their sum) (the tail a
`--schedules` resume read; the follow's: its fast window when it has one;
every form that reads the transcript has both: `--schedules`, `--tasks`,
`--search`, `--since`, `--ref`, `--chapter`, the object), `blocks` each block's first whole answer (a configured command's
answer), `snapshot_ms` the first snapshot. Only
the points the verb reached are there: a read that reads nothing (a `--schedules`
state hit with no growth) has neither `load_ms` nor `bytes`. A one-shot prints it last, after its answer; the
follow once, after the first snapshot and the first whole answer of every
block it asked for, always between blocks (after a `done` line). A dch
before this exits 2 on `--perf`. `tests/xray_perf_test.py` holds the
budgets on a small fixture, from `main` (`exec_ms` off): schedules from its
state <= 10 ms, the first follow snapshot <= 30 ms, blocks cheapest first.

**Saved read (`<sock>.xray.state`, #891).** The `--json` object of a live
Claude session saves its whole read (chapters, refs, the project label) next
to the session's socket, keyed by this dch build, `HOME`, the read's limits
and the transcript's device, inode, size, mtime and the FNV-1a of its first
and last 4 KiB. The next `--xray <n> --json` of the same bytes loads it and
reads no transcript: on a 272 MB window, 1.3-1.6 s before, about 100 ms
after (3 ms the load; the rest is `other_projects`, about 40 ms over 24
sessions, and printing the 4 MB object). The answer is byte for byte the
cold read's: an append, a truncate, an in-place rewrite or another file at
the path is another key, read whole and saved over the old state. A hit
has no `load_ms` or `bytes` on its perf line (it reads no transcript). One
file per session, at most 64 MiB, 0600, written only while the socket is
there and removed with the session's other sidecars. The other forms
(`--follow`, `--ref`, `--search`, the list forms) do not use it yet.
`tests/xray_result_state_test.py` compares the saved answer with the cold
one, and each way it is invalidated.

**Ended sessions' saved reads (`$XDG_STATE_HOME/dch/xray/`, #897).** An
ended Claude session's `--xray <n> --json` saves the same read in a store,
`$XDG_STATE_HOME/dch/xray/<FNV-1a of the transcript's path>.state` (else
`~/.local/state/dch/xray/`; the directory 0700, the files 0600, written to
a temporary file and renamed), under the same key with the transcript's
path in front. A hit touches its file. Each save sweeps the store: a state
whose transcript is gone goes, then the least recently used until the
store is within 256 MiB (one file stays at most 64 MiB). Reads never sweep.
`tests/xray_ended_state_test.py` covers the hit, an append, a gone
transcript and the cap.

**Saved decode (`<sock>.xray.dec.<n>`, #896).** A live Claude session's
`--follow` saves its decoder whole (the chapters, refs, open calls,
threads, calls ring and turn tally, and the tasks, memory and schedules
sinks) once its load has read the transcript whole from byte 0, and again
every 8 MiB decoded after. The next follow start loads it and decodes only
the bytes past it: one snapshot, no `reset`, each block once (a configured
`tasks_command` or `memory_command`'s block is its answer only, #900). On an idle transcript past the 272 MiB window, with `--tasks
--memory --schedules`: 6.6 s of CPU, 3 snapshots and 2 resets before;
about 70 ms of CPU and 1 snapshot after with `--tasks --schedules`, about
200 ms with `--memory` too (most of it reading the memory files; about
90 ms with the kept bodies, #898). `<n>` is the blocks asked for (tasks 1, memory 2,
schedules 4), so follows that ask for other blocks keep their own. The key
is this build, `HOME`, the read's limits, the blocks, the config
directory and cwd (the memory sink's rows) and the transcript's device and
inode; the file also holds the offset reached and the FNV-1a of
the transcript's first 4 KiB and of the 4 KiB before that offset, and
(#899) the transcript's size and mtime at the save, so an append resumes
and a truncate or a rewrite (the same size, another mtime) reads whole. Same bounds as the
saved read (64 MiB, 0600, only while the socket is there, removed with the
session). Not used by a Codex follow.
`tests/xray_follow_dec_test.py` compares a warm start's snapshot, blocks
and deltas with a cold follow's.

**One decode for both (#899).** A live session's `--xray <n> --json` that
reads the transcript whole (within the 272 MiB window) reads it with every
sink and saves `<sock>.xray.dec.7`, and on a `.xray.state` miss it resumes
from that file, decoding only the bytes past it (`--perf` `bytes` is the
appended bytes). A follow with no file for its own blocks starts from
`.xray.dec.7` and drops the sinks it did not ask for. So the first follow
after a one-shot reads no transcript, and a follow's saved decode serves the
next one-shot. A one-shot past the window reads the range cut, which no
follow can start from: there the first follow still reads the transcript
whole once. `tests/xray_shared_dec_test.py` covers both directions and the
append.

Nothing runs on a timer:
- a Claude Code transcript is watched with kqueue (inotify on Linux);
- its project directory is watched for a new file, and its
  `sessions/<pid>.json` for a rewrite (a `/clear` can make the new file
  before it names it); the master is then asked about them. With no
  transcript yet, the watch is on the deepest of the project directory,
  `projects` and the config directory that exists, and moves down as they
  are made;
- a Codex rollout is watched the same way, with its `shell_snapshots`
  directory for a new thread and, until the rollout exists, the deepest of
  today's `sessions/YYYY/MM/DD` there (Codex names it by local time);
- a shell is followed through the master's wake, sent when its ring or its
  screen changes (an alternate-screen switch included).

An agent starting or ending in a followed session sends `reset` `rotated`
within 2 s, with the ring on or with `xray_ring = 0`. So does a second Claude
starting or ending beside the one a follow reads: the follow keeps that
Claude's transcript, and the new snapshot says `claudes` (the view: `2 Claude
sessions run here; X-ray reads one`). While a follower holds
one of the master's 4 subscriber slots, the master looks for the agent once a
second; with no follower it does not. A Claude Code follower past the 4 slots
is not told when its agent exits.

Rules for shells and endings:
- A master takes 4 shell subscribers. A fifth gets `dch: busy` and exit 1.
  A follower that leaves the master's wake unanswered for 3 s (a paused
  reader) can lose its slot to a fifth. When it reads again and no slot is
  free, it writes `dch: busy` to stderr and exits 1, with no further line on
  stdout. Exit 1 with `busy` can come after the snapshot: then it means the
  stream stopped, not that the session ended. Run `--follow` again for a
  new snapshot.
  A remote follower whose phone or host is gone without closing the
  connection lets its slot go in about 30 s: `dch serve` sets TCP keepalive
  on every connection.
- An ended session or a History record writes its one snapshot and exits 0.
- A live one exits 0 when the session ends or when the reader closes the
  pipe, idle or not. A `--restart` of the session drops its connection: the
  follow asks the socket, and when the new master image answers it sends
  `reset` `restarted` and a new snapshot and goes on (before 1.66.0 it
  exited 0 there), at every restart, however fast they come. A hang-up
  after that snapshot, with nothing from the master in between, by the
  same master image (the one that started last: its `.ver` file is
  unchanged) ends it (exit 0), however late it comes: a master that
  answers but keeps hanging up cannot loop it.

`dch --xray <n> --chapter <anchor> --json` prints one chapter's entries as
one object: `{"schema":1,"session","session_id","anchor","title","at","kind","entries":[…],"truncated":bool}`,
with `auto`, `summary`, `peer` and `tell` after `kind` when the chapter list has them.
Another agent's prompt (`peer`) has the message alone as its `user` text: no
wrapper, socket path or ids; who sent it is only in `peer`.
`<anchor>` is a chapter's `anchor` from `--json`: 1 to 128 bytes of
`A-Z`, `a-z`, `0-9`, `:`, `_`, `.` and `-`, else exit 2 with `dch: bad
anchor`. On a transcript, dch reads from a little before the anchor's offset
(at most 8 MiB before it) up to the next chapter, then only the lines that can
hold a late result of one of its calls. It answers only when that read makes
a chapter with exactly that anchor. When what came before the read could
change where the chapter starts or ends, dch reads the whole range instead.
This changed: `--chapter` used to never seek, and it used to check that the
chapter was among the newest 5000. Now an anchor older than that opens,
though `--json` no longer lists it. So does an auto chapter's `summary` that
`--json` gave up (past 256 KiB of summaries), and, with more than 256 calls
open at once, a late result that the whole read dropped. Otherwise it
exits 1 with `dch: chapter gone` (the transcript was rewritten, or the ring
evicted or cleared the block): read `--json` again. `--chapter` does not go
with `--ref`, `--follow` or `--clear`.

Each entry is `{"role","tool","text","error","offset"}`:
- Claude Code: `user` is the prompt (a slash command as `/name args`, a
  compaction's summary too), `assistant` its text. `tool` is a call, with the
  tool's name: a Bash command, the path of an Edit, MultiEdit, Write or Read,
  else the input's first 8 fields as `key: value` lines, each value cut at 240
  characters. `output` is its result, in the call's chapter, with the call's
  name (`null` for a result with no call); `error` is the result's error flag,
  never set for a Grep or Glob that found nothing. Thinking, images, notices
  and subagent turns are left out.
- A live Codex: `user` is the turn's prompt (a compaction's summary too),
  `assistant` its text. `tool` is a call with its name: a `function_call`'s
  arguments as `key: value` lines as above (the arguments string itself
  when it is not a JSON object), a `custom_tool_call`'s input, a
  `local_shell_call`'s action. `output` is a call's output where it lands,
  named by its `call_id`'s call in the chapter (else `null`); `error` is
  always `false`, as a rollout has no error flag: it means "not known",
  never "succeeded". Reasoning and events are left out.
- A shell: one `tool` entry with the typed command and one `output` entry
  with the block's output rows, soft-wrapped rows joined; `error` is a
  non-zero exit. Only rows that scrolled into the ring count: rows still on
  the screen are not in it. A block with no marks has no chapter.

`offset` (1.71.0) is the byte offset of the transcript or rollout line the
entry came from, as a `--search` hit's `offset`: the entry of a hit's kind
with the hit's `offset` holds that hit. A shell's entries, and those of a
host older than 1.71.0, have no `offset`.
A `user` or `assistant` entry's `text` over 9000 Unicode scalars keeps its
first 6000 and last 3000, with this line between them (1.93.0; before, the
first 6000 only): `… N characters cut …`, where N is the scalars left out as a plain
integer, the line starting and ending with a newline; the entry also has
`"cut": N`, absent when nothing was cut. A `tool` entry's `text` is cut at
6000 scalars, an `output`'s at 3000. `text` is escaped like `--ls-json`. The whole object is capped at 1 MiB: entries past the cap are
left out and `truncated` is `true`. An ended or History Claude Code session is
read from its transcript, a live Codex from its rollout. An ended shell, a
ring that is off or paused, a session with no transcript, and a Codex with
no thread id or no rollout exit 1 with `dch: no x-ray corpus`. Nothing is
written to disk. A reader that closes the pipe gets exit 0 and no message;
SIGTERM ends it at once.

No new session or rename takes a name of exactly `m` + 16 hex in any case
(`M0123456789ABCDEF` too: on a case-insensitive file system its socket also
answers to the lowercase id), because that is a ring `session_id`. `-n`,
`--spawn`, `--revive --as`, `-m`, the pickers' rename, and `dch serve`'s
create and rename all refuse it with exit 2 and `dch: name looks like a
session_id`, also with whitespace around it (the listing trims it). A session
that already has such a name keeps it, and `-n` and `--xray` reach it by its
exact listed name only: `-n` refuses a case variant of it as a new name, and
`--xray` reads a case variant of it as an id. Other verbs (`-a`, `--read`,
`--status`, `--send`, `-k`) reach it by any case on a case-insensitive file
system, like any name.

| Exit | Meaning |
| --- | --- |
| 0 | the object was printed (the view: quit); a `--follow` ended with its session, its connection, or its reader |
| 1 | `dch: no such session` (also a master that hangs up after the connect, before its answer is complete, in every form: nothing more is written; `--ref` keeps the lines already out and writes no `done`; `--follow` once its snapshot is out exits 0 instead), `dch: ambiguous session`, `dch: no x-ray corpus` (`--clear`, `--ref`, `--search`, `--tasks`, `--chapter`), `dch: chapter gone` (`--chapter`: no chapter has that anchor now), `dch: busy` (a fifth `--follow` on one shell; also after the snapshot, when a stalled follower's slot went to a fifth: the stream stopped, the session did not end) |
| 2 | bad usage: `--json` missing (the view: any other flag, or a stdout that is not a terminal), a flag twice, `--follow` with `--ref` or `--clear`, `--chapter` with `--ref`, `--follow` or `--clear`, `--search`, `--tasks`, `--questions` or `--memory` with any of them, `--answer` with any other flag but `--json`, from inside a session, or a bad qid or answer text, `--recent` with a flag it has no meaning for, a flag of a later release, `--xray` not first, a bad `<n>`, a bad `--ref`, `--chapter` anchor, `--scope`, `--budget-ms` or `--search` text |
| 4, 6, 7 | a remote `host:name` only: refused by the host's gate; the host lacks `xray`, or `xray-recent` for `--recent`; the host is unreachable or the connection was lost |
| 3 | `dch: X-ray failed on this session`: the session answered garbage, the transcript could not be read (it is there, but opening or reading it failed), memory ran out, or a write failed with an error other than a closed pipe |
| 5 | `--answer`: not answered, the question changed: not open any more (answered or dropped elsewhere) or no such question; the result line says which (`--answer`'s exit 1 is no `answer_command`, 3 refused or failed, see [Answering](#answering-answer_command)) |

### Auto-allow

With `auto_allow = true`, the session's master answers Claude Code's plain
permission prompt itself: it types `1`, the "Yes" the caret already sits on,
one keystroke and never Enter. It is the rule of Prosper's Agent Island
"Always allow", now in dch, so it works on Linux and remote hosts without
Prosper. Only exactly this shape is answered:

```
 Do you want to proceed?
 ❯ 1. Yes
   2. Yes, and don't ask again for …     (optional, never picked)
   3. No, and tell Claude what to do differently (esc)
```

The question is exactly "Do you want to proceed?", option 1 a bare `Yes`, the
last option a `No…`, neither with wrapped lines, and between them at most one
"Yes, and don't ask again …" row (a curly `’` counts as `'`) — never one that
changes the permission mode (`(shift+tab)`). The dialog must be the last thing on the screen (below it only
rules, its "Esc to cancel" footer and Claude Code's session-title rule), and
the screen must read `blocked` as `--status` reads it, so a dialog quoted in
the transcript above the composer is never answered. Plan approvals, trust and
edit dialogs, question forms, pickers, four options, a "don't ask again"-only
Yes: all left to you. Hook- or ask-rule-raised prompts ("Hook … requires
confirmation for this command", "Permission rule … requires confirmation for
this …", "Ask rule … overrides auto mode for this …") are always left to you. As in Prosper, a dialog whose head scrolled off the top
(a long heredoc) and one with hidden characters are still answered: Always
allow approves any plain permission prompt, whatever the command.

The master checks once its program has been quiet for 300 ms after output
(at most 2 s into output that never pauses) and again 2 s after an answer, and
only answers when a Claude Code runs under the session's program. The loop
guard: a prompt it answered is never answered again while it stays up, nor
within 30 s once gone and back — that one is yours. A Claude suspended with
Ctrl-Z (or in the background) is never answered for: whatever is in front
printed that prompt, and would read the `1`. Nor is one under a wrapper that does not read the
keyboard (plain `unbuffer`; in front is defined under `claude_foreground` in
`--ls-json`): the `1` would wait on the session terminal for the shell. The
master decides this, so a master started by dch 1.65.0 still answers under
plain `unbuffer` until `dch --restart`. Claude Code's ticking "⚠ Claude Code
will automatically block this request in M:SS, …" line counts as the same prompt. Each answer is reported as
`auto_allowed` in `--ls-json` (`<sock>.allowed` next to the socket). Needs the
terminal mirror: not in dch-lite or under `DCH_NO_VT`; `DCH_NO_DETECT=1` in
the master's environment turns it off too.


## Environment

Every variable dch reads, in one place; the linked section has the detail.
"Master" means the environment the session was spawned from: changing it
later does nothing to a running session.

| Variable | Read by | Default | Does |
| --- | --- | --- | --- |
| `DCH_SESSION` | every `dch` | set by dch | The session name, set for everything inside a session; hooks use it ([reporting](#optional-explicit-state-reporting)). Attaching never nests while it is set: a pick switches the attached terminal instead, or is refused ([details](#switching-from-inside-a-session)). |
| `DCH_SOCKET_DIR` | every `dch` | `$XDG_RUNTIME_DIR/dch-$UID`, else `/tmp/dch-$UID` | Where sockets and sidecars live ([self-heal](#socket-loss-and-self-heal)). Records of one socket dir never mix with another's. |
| `DCH_CONFIG` | every `dch` | `$XDG_CONFIG_HOME/dch/config`, else `~/.config/dch/config` | The [config file](#config-file). |
| `DCH_DOUBLE_TAP_MS` | attaching client | `300` | The double-press window of `Ctrl-\`; `0`: one press acts at once ([Cheatsheet](#cheatsheet)). |
| `DCH_REPLAY_SCROLLBACK` | attaching client | `0` | Lines of the session's scrollback the attach replay prints above the screen, max `10000`; `--scrollback` wins ([Scrollback above the screen](#attaching-replays-the-screen)). Sent to a remote host too. |
| `DCH_FOCUS_RESIZE` | attaching client | config `focus_resize`, else on | `0`, `false`, `no` or `off` (as in the config): the client does not enable focus reporting and does not take the size on focus-in. Any other value turns it on ([The focused client sets the size](#the-focused-client-sets-the-size)). |
| `DCH_NO_DETECT` | client and master | unset | Anything but empty or `0`: no screen-content [state detection](#agent-state-detection), `agents` reads `0` unless counted from the transcript (see `--ls-json`), the master does no [auto-allow](#auto-allow), and `--say`, `--stop` and the agent restart see no screen, as on dch-lite. |
| `DCH_NO_VT` | master | unset | Anything but empty or `0`: no terminal mirror ([dch-lite and `DCH_NO_VT`](#dch-lite-and-dch_no_vt)). |
| `DCH_NO_REPLAY` | master | unset | Anything but empty or `0`: attach clears and asks for a repaint instead of [replaying the screen](#attaching-replays-the-screen). |
| `DCH_SCROLLBACK` | master | `2000` | Mirror scrollback lines, max `100000`, `0` none (`--read --recent`, [Verbs](#verbs)). |
| `DCH_FOLLOW_MS` | `--follow` | `150` | Least time between two frames, `20`–`10000` ms ([Following a screen](#following-a-screen---follow)). |
| `DCH_NO_HISTORY` | master | unset | Anything but empty or `0`: no history record ([Bringing sessions back](#bringing-sessions-back)). |
| `DCH_NO_REMOTE` | `dch -l`, `-a`, `--remote` | unset | Anything but empty or `0`: no [remote hosts](#remote-hosts) in the picker, `-a` or `--remote` (`--hosts` still applies). |
| `DCH_REMOTE_BOX_MS` | `--remote`, a picker opening empty | `300` | The time box for probing every remote host in the foreground, max `60000`, for a slow link. Over 2 s, it is also a `--ls-json --remote --follow` dial's limit for its answer. |
| `DCH_RECORD_MS` | master | `60000` | How often the history record is refreshed. |
| `DCH_HEAL_MS` | master | `3600000` | The [self-heal](#socket-loss-and-self-heal) interval. |
| `DCH_HOLD_MS`, `DCH_RESPAWN_TTL_MS` | master | `120000`, `300000` | How long a held session waits, and an unused `--respawn` arm lives ([Verbs](#verbs)). |
| `DCH_PAUSE_MSG`, `DCH_RESUME_MSG`, `DCH_AGENT_*_MS` | client | see the table | Agent pause/resume text and timeouts of `--include-agents` and `--stop` ([table](#restarting-claude-code-agents)). |
| `DCH_REVIVE_MSG` | client | built in | The carry-on message `--revive` types ([Bringing sessions back](#bringing-sessions-back)). |
| `DCH_LOGIN_ENV`, `DCH_LOGIN_ENV_MS` | client | on, `10000` | `--revive` takes your login shell's environment; `0` skips it. |
| `DCH_BLOCK_ID` | `--block provide` | unset | The block's id when `provide` gets none. `--block new` sets it for the program it starts, with `DCH_BLOCK_TYPE`, `DCH_BLOCK_TITLE`, `DCH_BLOCK_BESIDE` and `DCH_BLOCK_DCH`, which dch itself does not read ([Blocks](#blocks)). |
| `DCH_DEBUG` | client and master | unset | A path: append a trace there; `1`: `/tmp/dch.<uid>.trace`. The file is created `0600`, refused if a symlink, FIFO, hard-linked or not ours, and holds no typed input. |
| `XDG_STATE_HOME` | client and master | `~/.local/state` | Where [history records](#bringing-sessions-back) live, and the X-ray view's `a` choice (`dch/xray-view`). |
| `CLAUDE_CONFIG_DIR`, `CODEX_HOME` | client | `~/.claude`, `~/.codex` | Where dch looks for Claude's and Codex's session records and titles. |
| `NO_COLOR`, `TERM=dumb` | picker | unset | Draw the [picker](#the-session-picker) without color. |

## Upgrading a live session

A session is served by a master process that was started by whichever `dch`
binary spawned it. Upgrade `dch` and the sessions you already have keep running
the old code — new features simply aren't there until the session is recreated,
which is exactly what you don't want to do to a long-running agent.

`dch --restart <name>` fixes that without killing anything:

```sh
brew upgrade dch
dch --restart --all      # every session not already on this version
dch --restart --all --include-agents   # ...and their stale Claude agents
```

The master serialises its state, then replaces its own image with
`execv(2)` — no fork. Its pid, its pty, the program running inside it, the
listening socket and every attached client's connection all survive, because
file descriptors and process identity are preserved across `exec`. The image it
execs is the `dch` that ran the command, not the path the session was started
from: on a versioned prefix (Homebrew's Cellar, the Nix store) those differ
after an upgrade, and re-execing the old path would report success and change
nothing. A master on a newer dch than the caller is left alone (`--restart --all` skips it, `--restart <name>` refuses) unless `-f`. The `--all` form reads the `version` field of `--ls-json` and skips
sessions already current; `-f` restarts them anyway.

If the re-exec fails (binary missing mid-upgrade, say), `execv` simply
returns and the old master carries on serving — the rollback is free. `dch
--restart` reports which of the two happened, and the acknowledgement it waits
for comes from the *new* image, so exit 0 means the new binary is serving.

Two things do not survive: scrollback held only in the master's mirror (the
visible screen does), and a master too old to know the verb at all — those
sessions have to be recreated once, and only once. `--restart --all` reports
those separately and does not count them as failures, since on the first
upgrade to a `dch` that has live restart, that is every session you have.
An attached client is not restarted: one started before the upgrade keeps the
old ctrl-z behaviour (what it resets on the terminal before it stops) until it
re-attaches.

### Restarting Claude Code agents

Upgrading Claude Code leaves every running `claude` on the old version until it
is restarted. After its master pass, `dch --restart --all --include-agents`
does that for each session whose program is Claude Code, without losing the
conversation; `dch --restart <name> --include-agents` does it for that one
session only. The step is opt-in: without `--include-agents`, `--restart`
(`--all` included) restarts masters only and leaves every agent alone.

1. **Find.** A session qualifies when its command (`dch --cmd`) has a `claude`
   token — directly or behind a wrapper such as `headroom wrap claude --chrome`
   — and a live Claude session record (`~/.claude/sessions/<pid>.json`, or
   under `$CLAUDE_CONFIG_DIR`) belongs to a descendant of the session's child.
   The record must be interactive, its pid alive with a matching start time,
   and its working directory the session's. The agent is *stale* when the
   record's version differs from what that `claude` (resolved on the master's
   `PATH`) reports for `--version`; `-f` restarts current agents too.
   A claude binary not seen on this machine before is first launched once as
   `claude --version`, before anything is typed: macOS endpoint security can
   hold that launch for minutes, and the old Claude works on meanwhile. dch
   says `waiting for the first launch of a new claude binary`; restarts running at
   the same time share the one launch of the same binary, and a binary that
   hangs does not hold up the restarts of another one. A binary whose path names its version
   (`…/versions/2.1.355`) is then recorded in
   `~/.local/state/dch/claude-launched`; any other, a wrapper say, is asked on
   every restart. Codex has no such step.
2. **Pause.** Each stale agent gets the pause message, typed only when its
   composer is on screen and empty — never over a draft, a queued message, a
   permission prompt or a dialog. Enter is pressed only once the text shows
   in the composer row (or Claude's `[Pasted text #N]` placeholder does); a
   prompt that comes up in between gets no Enter, and the agent is reported
   as failed. The same check guards `/exit` and the resume message. All
   agents are paused first, then waited on together.
3. **Wait.** An agent is ready when its record says `idle`, it has visibly
   taken the pause message (it went busy, or its record changed after the
   message with nothing left queued), no subagents show on the agent panel,
   and all of that holds for a settle window. A background shell keeps the
   record at `shell`, not `idle`. Claude Code can report `shell` for a shell
   the agent cannot see or stop, so once the record has read `shell` for
   `DCH_AGENT_SHELL_MS` after the pause, the agent counts as idle.

   At most three agents, Claude or Codex, are relaunched at the same time on
   one machine, counted over every `dch --restart` you run there
   ([`restart_agents_max`](#config-file) changes that). An agent takes its turn
   when it is ready, right before `/exit`. With no turn free it stays paused
   and dch says `paused, waiting for other agent restarts to finish: <session>
   (dch pid <pid>), ...`, at most three of them. A dch that was suspended
   (ctrl+z) keeps its turns: it is marked `(dch pid <pid>, suspended)`, and dch
   says the line once more when that happens during the wait. Continue it (`fg`)
   or end it; dch never does either. If the agent goes
   busy again it is waited on again. This wait has no time limit and does not
   count against `DCH_AGENT_TIMEOUT_MS`. The turn ends when the relaunched
   Claude has drawn its first screen, or when the restart ended (a Codex: when
   its restart ended). A turn is a lock on
   `~/.local/state/dch/restart-slot.<n>`, so a dch that is killed gives it back.
   The file holds the pid and session of who has the turn; one an older dch took
   is empty, and is not named.
   Without a usable folder there is no limit. `--stop` and `--revive` are not
   limited.
4. **Restart.** dch arms a hold on the session, types `/exit`, and reads the
   session id from the last `claude --resume <id>` line Claude prints on exit.
   If `/exit` brings up Claude Code's "Background work is running" prompt,
   dch picks `1. Exit and stop tasks`. The result line then names what that
   stopped: `(at /exit claude stopped the background work it still ran: …)`.
   The resume message then tells the agent what was stopped, so it can
   re-arm what it still needs.
   If `/exit` does not end Claude, dch takes it back out of the composer, so
   that a later Enter cannot end the session without the hold.
   It then starts the original command again, with `--resume <id>` inserted
   right after the `claude` token. Any `--resume`, `-r`, `--continue`, `-c`,
   `--session-id` and `--fork-session` from the original command are dropped,
   and so is Claude's one-shot prompt (see
   [Bringing sessions back](#bringing-sessions-back)). After the id come the
   `--model` you gave and `--effort`: the one you gave, else the one the
   conversation last ran at (see [Model and effort](#model-and-effort)).
   The session keeps its name, socket and attached clients.
5. **Resume.** Once the new Claude is idle with an empty composer, it gets the
   resume message, and dch checks that it now reports the installed version.

Each agent gets one result line. The command exits 1 if any agent it tried to
restart failed.

The step waits up to `DCH_AGENT_TIMEOUT_MS` (10 minutes by default) for an agent
to pause. Run it from a Claude Code session with `run_in_background`, because
the Bash tool times out after 2 minutes. Ctrl-C, SIGTERM or SIGHUP do not leave
agents paused. An agent still waiting to pause gets the resume message and is
reported as interrupted. An agent already past `/exit` finishes its restart,
within `DCH_AGENT_STEP_MS`. A second signal stops that wait: each agent past
`/exit` is reported interrupted with its id. One already relaunched says
`claude --resume <id> is started in the session; resume message not typed`
— it runs on its conversation, so type the message there, never a second
`claude --resume`. One still exiting says its hold is left armed, and if
Claude is still running, `dch --respawn <n> --cancel` disarms it. A third
exits at once. SIGKILL cannot be
caught: it leaves a waiting agent paused, and you must type the resume
message yourself. If a second signal lands after Claude has already exited
into the hold, nothing is relaunched and the session ends when `DCH_HOLD_MS`
runs out (default 120 s). To recover, run `claude --resume <id>` by hand; the id
is in the `tail` field of `dch --cmd <session>` until the hold ends. A failed
agent is left running, never killed: that covers a
gate that refused to type, a timeout (the resume message is typed if
possible), or an `/exit` that did not end Claude (the hold is cancelled). If
Claude crashed on `/exit` (a signal or a non-zero exit), it is not relaunched
and the session ends.

| Env (client side) | Default | Meaning |
| --- | --- | --- |
| `DCH_PAUSE_MSG` | `pause all work, i need to restart you. …` | Text typed to pause an agent. |
| `DCH_RESUME_MSG` | `resume all work. …` | Text typed after the relaunch. |
| `DCH_AGENT_TIMEOUT_MS` | `600000` | How long an agent may take to pause. |
| `DCH_AGENT_LAUNCH_MS` | `600000` | How long the first launch of a new claude binary may take before anything is typed. |
| `DCH_AGENT_SETTLE_MS` | `3000` | How long it must stay ready before `/exit`. |
| `DCH_AGENT_SHELL_MS` | `60000` | How long the record may read `shell` after the pause before the agent counts as idle. `/exit` then stops that shell. |
| `DCH_AGENT_LAND_MS` | `30000` | How long dch waits for typed text to show in the composer before giving up without pressing Enter. The wait ends as soon as it shows; a just-resumed Claude under load can take seconds. |
| `DCH_AGENT_STEP_MS` | `60000` | Limit for `/exit` to end Claude and for the relaunch to show a composer. |
| `DCH_AGENT_REENTER_MS` | `5000` | After Enter, how long a message may stay in the composer before Enter is pressed again (at most 5 more times, never on a dialog). A just-resumed Claude can drop the first Enter. |

#### Codex agents

A session whose agent is a live interactive Codex below its child (the agent nearest the session's program; a tie, Claude, as `--ls-json`'s `agent`)
gets the same steps, in Codex's own terms (Codex 0.167):

- **Only `--no-daemon`.** A Codex attached to its daemon, or started with
  `--remote`, keeps running its turn when the TUI quits ("Disconnected from
  this task. Any running work continues."). It is skipped, nothing typed,
  `skipped` `codex_daemon`. dch's default Codex argv carries `--no-daemon`
  when that Codex's `--help` lists it.
- **Only with a known thread.** Before anything is typed, the thread id must
  be read from Codex's shell snapshot (Codex writes one at its first turn,
  unless snapshots are off). Without one the Codex is left running, nothing
  typed, `skipped` `no_thread`: dch never relaunches `codex resume ""`, and a
  `--stop` without an id would end the record with no thread, so `--revive`
  would start a fresh Codex. The exit line alone is not waited for: it only
  shows after `/quit`, when the Codex is already gone.
- **Pause.** The pause message is pasted and submitted with Tab, which queues
  it into a busy Codex where Enter would steer the running turn. The gate is
  Codex's: its empty main composer (`Ask Codex to do anything`), no dialog,
  no draft, no queued (`Queued follow-up inputs`) or steer block.
- **Wait.** Codex writes no status record, so idle is read off the screen:
  the empty composer, no busy row (`… to interrupt)`), no queued block, and
  the screen unchanged from one poll to the next, all held for
  `DCH_AGENT_SETTLE_MS`. A streaming answer hides the busy row but repaints
  the screen, so it does not pass. The rollout's `task_complete` is not read.
- **Exit.** dch arms the hold and types `/quit` and Enter. Never Ctrl-C: one
  Ctrl-C quits an idle Codex at once and interrupts a busy one. The thread id
  is the one in the last `codex resume <id>` line Codex prints on exit, else
  the one in its shell snapshot right before `/quit` (else the one read
  before the pause). The note says which: `(no resume line in the exit
  output; used the thread id of its shell snapshot)`, or `(exit line said
  <id>, shell snapshot said <id>; used the exit line)` when they differ.
  A signal while dch waits for the pause reports `interrupted`; the pause
  message, already queued with Tab, cannot be taken back and still runs once
  Codex's turn ends.
- **Restart.** The original command starts again as `codex resume <id> -C
  <cwd> … <resume message>`: the resume message goes as its PROMPT, nothing
  is typed, and `-C` is the cwd Codex ran in. Codex has no version record, so
  a Codex is stale when its executable is gone or was written or replaced
  (mtime or ctime) after the process started; a current one is skipped
  `current` (`already on the installed codex (its binary is unchanged since
  it started)`), and `-f` restarts it anyway. The result line reads `codex
  resumed <id>, the resume message as its prompt`.
- **Typed into the shell.** As for Claude: `--include-agents` skips it
  (`in_shell`); `--stop` pauses it and ends the session without `/quit`, the
  record keeping the thread seen live.

##### Codex provider

`codex resume` gets every option the Codex ran with, its `-c` words
included, so one pointed at a local proxy that has since stopped or moved
would come back pointed at it. `--revive` and `--restart --include-agents`
take two flags for that, applied to a Codex's resume argv only (with
`--all`, to every Codex selected):

- `--codex-drop-provider` leaves out each recorded `-c K=V`, `-cK=V`,
  `--config K=V` and `--config=K=V` whose key — the text before the first
  `=`, whitespace trimmed, a quote around it dropped — is `model_provider` or
  starts with `model_providers.`. Other `-c` words stay.
- `--codex-config K=V` (repeatable, at most 16) appends `-c K=V` after the
  kept options and before the PROMPT (and its `--`), in the order given.
  `K` is `[A-Za-z0-9_.-]+` and does not start with `-`; the whole word is
  at most 1024 bytes of valid UTF-8 with no control character (C0, DEL, C1,
  bidi); otherwise exit 2 and nothing runs. The value may hold `:`, so a
  provider URL goes over `--revive host:name` too.
  A `-c K=V` already in the argv with the same key (in any of the four forms
  above) is replaced, not repeated, so a second revive with the same flag
  keeps one; the same key twice in one call keeps the last. There is no flag
  to remove a non-provider `-c`: replace it with a new value.
- `--stop`, `--say` and `--forget` with either flag are a usage error,
  exit 2, before anything is sent (a remote `--spawn host:name` too).

A Claude or shell session ignores them; its `--json` result line then
(not one that failed with no record to read, `no_history`) carries `"codex_ignored": <count>` (the drop flag counts one, each
`--codex-config` one). The revived session runs, and its new record keeps,
the argv as changed, so a later `--revive` without the flags resumes with the
words dropped and the `--codex-config` ones still there. A `--restart
--include-agents` relaunch likewise becomes the session's command. Over
`dch serve` (`--revive host:name`) both flags are allowed and checked on the
host as here; `--restart` is not a remote verb.

Limitations:

- **Codex.** A Codex is handled too (see [Codex agents](#codex-agents)).
- **Typed into a shell.** A `claude` typed into a session's shell (`exec
  claude` included) is skipped with a note (`in_shell`): `/exit` would hand
  the terminal back to the shell, which runs whatever followed `claude` on
  its line — `claude && git push`, `claude; make deploy`, or a `while` loop
  that starts a new Claude. `dch --stop` then `dch --revive` brings such a
  session back resumed, never running the rest of the line.
- **Positional prompt.** A positional prompt argument (`claude "fix the
  tests"`) is dropped on resume (see [Bringing sessions
  back](#bringing-sessions-back)). After an option dch does not know, followed
  by a word, the whole command is kept and the prompt is sent again.
- **Own session.** The session running `dch --restart --include-agents` itself
  is skipped. Run it from outside dch to restart that one.
- **dch-lite.** dch-lite (no mirror) skips this step. Given
  `--include-agents`, it prints a note when some session runs claude.
- **Respawn pending.** A session with a pending `--respawn` (armed or held)
  is skipped.
- **Turn-start race.** A turn can start between the last idle check and
  `/exit`, for example when a background task finishes at that moment. Claude
  may then queue `/exit` behind that turn. If the turn ends within
  `DCH_AGENT_STEP_MS`, the restart goes through as usual. If not, dch cancels
  the hold and reports the agent as not restarted. When the queued `/exit`
  runs later, Claude quits and the session ends with it. The composer check
  narrows this window but cannot close it: typing and the agent's next turn
  are not atomic.

#### Model and effort

`--restart --include-agents` and `--revive` take `--model <m>` and
`--effort <e>`. dch passes them to the relaunched Claude as its own launch
flags, right after `--resume <id>`, in place of any `--model` or `--effort` the
command had (`--effort x` and `--effort=x` alike). Nothing is typed and no
settings file is written, so other sessions keep their model.

- **Without `--effort`** dch passes the effort the conversation last ran at,
  read from its transcript: the `effort` of the newest assistant entry that is
  not a subagent's and not a synthetic one. With no transcript, no such entry
  in its last 64 MB, or no usable value, the command stays as it is. An
  `--effort` in the command also stays when no turn ran since that Claude
  started, and `--effort ultracode` always does: the transcript has only the
  level it ran at.
- **Without `--model`** dch passes none. Claude keeps the model when it
  resumes, and the transcript's model name lacks the `[1m]` suffix, so passing
  it could shrink the context window. A `--model` in the command stays.
- **Which agents.** The flags do not change that: `--restart` takes the stale
  ones, so add `-f` for a session that is already up to date. Without it, its
  line says that they were not used.
- **The value** is one word of at most 128 printable ASCII characters that does
  not start with `-`; otherwise exit 2 and nothing is touched. dch does not
  check it against a list, as Claude's lists change.
- **Later.** The flags become part of the session's command, so a later
  `--restart` or `--revive` without them keeps the model, and the effort until
  the conversation runs at another one.
- **Codex** is restarted or revived without them; its result says that they
  were not used.
- **On another host** `--revive host:name --json` takes both, each at most once
  (dch serve 1.320.0+ with `--allow-create`, and `ctl-revive-model` in its
  `ops`; an older one: exit 6, nothing sent). A remote `--restart` takes
  neither. Without them the host still keeps the last effort.

### Bringing sessions back

Every master keeps a record of its session in
`$XDG_STATE_HOME/dch/sessions/<slug>/<name>.json` (`~/.local/state/dch/sessions`
when `XDG_STATE_HOME` is unset or relative): where it ran, what it ran, and
the Claude Code agent inside it. `<slug>` is the socket dir with each `/` as
`-` (`/tmp/dch-502` → `-tmp-dch-502`), so sessions in a test's own
`XDG_RUNTIME_DIR` or `DCH_SOCKET_DIR` never mix with, overwrite or get revived
as the real ones; `--history` and `--revive` read only the current socket
dir's records. A relative socket dir keeps no records. It is written at start, refreshed every
`DCH_RECORD_MS` (60000) while the session runs, and closed with how it
ended. A revived session's record carries the agent it resumed from the
first write, so it keeps the resume id even if it ends within that minute.
A reboot, a crash or a SIGKILL ends sessions without a word; the
record outlives them.

Claude's startup prompt is sent once. `dch --spawn api -- claude --name api --
"fix the login bug"` starts Claude with that first message, and dch keeps it
out of everything after: the record stores the command without it, and
`--revive`, the picker's resume, `--restart`'s agent step and a revive with
no Claude id all start `claude --name api` (with `--resume <id>`), every other
option kept, one written after the prompt too (`claude "fix it" --model opus`
comes back as `claude --model opus`). `--history`, `--history --json` and `--ls-json` never show it;
a record an older dch wrote with one is read without it. The prompt is
everything after a bare `--`, and every argument that is neither an option
nor an option's value, the options read the way Claude Code 2.1.318's
`--help` lists them. It is cut only where `claude` is the program run: the
command itself, after an `env` prefix (`env FOO=1 claude ...`), or behind a
wrapper (`headroom wrap claude ...`) once dch has seen Claude run in the
session. Known limit: in such a session the first word named `claude` counts
as the program even when it is a launcher's path argument (`make -C
~/src/claude dev`, where `make` starts Claude), so the words after it are cut
as the prompt (`dev` here) and `--resume <id>` goes in right after it; start
Claude directly, or through a launcher with no word named `claude`. Any other command that merely holds a `claude` word (`git -C
src/claude log`, `docker run --name claude img`, `ssh host claude ...`, a
`sh -c` argument) is kept whole, and so are `npx @anthropic-ai/claude-code`,
a renamed claude and `claude.exe`, which hold no word named `claude`. Put it
after `--`: an
option dch does not know, followed by a word, keeps the whole command, prompt
included, rather than guess which word is its value; an unknown `--no-<name>`
is the exception, a flag that never takes one. Claude Code itself runs
a one-word prompt that names one of its commands (`update`, `doctor`, `mcp`,
…) as that command, `--` or not, so give such a prompt more words.

A new session under a dead session's name — `dch --` in the same repo after
`dch --stop`, `dch work` again, `--revive other --as work` — would replace
`work.json`. When that record still holds a Claude id (it ended `stopped`,
`killed`, on a signal or `vanished` with Claude alive), the new master first
moves it aside to `work.<ended>.json` (`<ended>` the epoch it ended, else
last seen), so the id is kept as history: `--history` lists it with `[record
work.<ended>]` (`"file"` in `--json`), and `--revive work` takes the newest
ended record of the name, never the live one — so with the new `work` still
running, `--revive work --as work2` brings the stopped one back. `--revive
work.<ended>`, `--pin`, `--forget` take it by that name too, as printed —
for a long name too, whose moved record's file name would not survive the
name shortening. `--revive`, `--pin`, `--unpin` and `--forget` take
`<file>.json` for exactly one record: `work.json` is the primary alone,
`work.<ended>.json` the moved one alone (bare `work` hits every record of the
name). A `.json` argument that is also a session's name is refused as
`ambiguous` and touches nothing: with sessions `a` and `a.json`, `a.json`
could be either; `a.json.json` is session `a.json`'s record. A record with no
Claude id is simply replaced, and so is the one a `--revive` under the same
name carries on.

```sh
dch --history                # what ended, when, how, where
dch --revive work            # bring one back
dch --revive work --as work2 # ...under another name
dch --revive --all           # every session that died lately, see below
dch --revive work --no-message  # resume its Claude, type nothing into it
dch --stop work              # pause its Claude, end it: "stopped"
dch --revive work            # ...and later wake it, Claude resumed
```

A revive under another name (`--as`, or `--all`'s `<name>-N`) gives
Claude's `-n`/`--name` the new name when it was the session's dch name; a
name of your own stays.

`--all` takes a session only when all three hold: it ended abnormally
(anything but `exit 0`, `killed` and `stopped`, `vanished` included), it was last seen
within the last 3 days, and it ran at least 5 minutes (last seen − started;
last seen is `ended`, else `updated`). That leaves out short test sessions
that end on a signal on purpose, and last week's sessions. They are still in
`--history`; `dch --revive <name>` takes any record.

A revived session starts in its recorded cwd with its recorded argv. If the
argv runs `claude` (directly or through a wrapper such as `headroom wrap
claude`), `--resume <id>` goes in after the `claude` word and any old
`--resume`/`--continue` comes out. If claude was typed into a shell inside the
session, the shell comes back and dch types the launch command again: `cd
<claude's cwd> && <the command> --resume <id>`. A Claude that ran under a
config dir of its own (the record's `config_dir`: `CLAUDE_CONFIG_DIR=~/.claude-work
claude` typed into the shell, `CLAUDE_CONFIG_DIR` in the session's
environment, or another `HOME`) is resumed under it, where its conversation
is: as the command, `CLAUDE_CONFIG_DIR=<config_dir>` is in its environment;
typed, the line is `env CLAUDE_CONFIG_DIR=<config_dir> <the command> --resume
<id>` (`env`, so any shell takes it), unless the command sets
`CLAUDE_CONFIG_DIR=` itself. A Claude whose `HOME` alone differed comes back
with `CLAUDE_CONFIG_DIR=<that HOME>/.claude`, not with that `HOME`. A record
with an empty `config_dir`, or none (dch before 1.28.2), is resumed in the
reviver's environment as before. Then, on the full build, dch
waits for the composer and types a message telling the agent the session
ended and to re-read its ledger, re-arm its monitors and carry on
(`DCH_REVIVE_MSG` replaces it; `--no-message` skips it: claude is resumed,
nothing is typed into it, and the result is `ok` with `resume message not sent
(--no-message)`). A Claude that asks something first (trust this folder, switch
model, resume from a summary) is left at its prompt: the result is `failed`
with reason `prompt` once the prompt has stood for a second (sooner it may be a
quote in the old conversation, drawn before the composer), and nothing is
typed. `--restart --include-agents` does the same. A Claude or Codex that has
drawn nothing yet reads `working` in `--ls-json`, with `relaunch`
`"relaunching"`. dch-lite revives and resumes but cannot see the
composer, so it says the message was not sent. The caller's own Claude
identity (`CLAUDECODE`, `CLAUDE_CODE_SESSION_ID`, `CLAUDE_PID`, …), its IDE
link and hook files (`CLAUDE_CODE_SSE_PORT`, `CLAUDE_ENV_FILE`,
`CLAUDE_PROJECT_DIR`) are removed from the revived session's environment, so
`--revive` works from inside an agent; run from Claude Code (`CLAUDECODE`
set), so is what it sets for its own tool commands (`GIT_EDITOR=true`, which
would abort a later `git commit` without `-m`, `AI_AGENT`,
`COREPACK_ENABLE_AUTO_PIN`, `NoDefaultCurrentDirectoryInExePath`) — the login
shell below gives back any your rc files set. The environment is the one your login shell builds:
`--revive` runs `$SHELL -l -i` once and takes its variables (all but
`DCH_*`), so a revive started from a GUI app or a daemon still gets the
`PATH` your rc files set up. A shell that fails or takes longer than
`DCH_LOGIN_ENV_MS` (default 10000) leaves the caller's environment as it
is; `DCH_LOGIN_ENV=0` skips the step. `--env K=V` and `--unset K` apply
after it and win (except `DCH_SESSION`, `DCH_SOCKET_DIR` and `XDG_RUNTIME_DIR`, which stay dch's): `--unset ANTHROPIC_BASE_URL` keeps a key your rc exports
out of the revived session (a revived shell reads its rc files again,
though, so a Claude typed into it gets what they export). A session ended by `dch --stop` comes back the same way;
its message says it was stopped by `dch --stop` and to re-arm what it
stopped for the pause.

A session whose command is an interactive Codex (`codex ...` or `headroom
wrap codex ...`, not `codex exec` and the like) records the Codex thread it
runs, as `"codex":{"thread_id","home"}` beside `"agent"`: the id while Codex
runs (the shell snapshot that carries the session's `DCH_SESSION`, made at
Codex's first turn), or else the last `codex resume <id>` line Codex prints
on exit, read only once a Codex was seen in the session or is its command
(a shell that prints such a line records none). A `CODEX_THREAD_ID` or
`CODEX_SESSION_ID` in the env is never read: a Codex does not start with its
own id there, so one is always a parent Codex's (dch run from its tool
shell), and dch drops both from the session child's env; `home` is Codex's own `CODEX_HOME`,
else its `HOME`'s `.codex`. `--history` shows it as `[codex <id>]`,
`--history --json` as that object. `--revive` relaunches it as `codex resume
<id> -C <cwd>` right after the `codex` word, the other options kept, any
old subcommand (`resume`, `fork`), session id, `--last`, `-C` and prompt
dropped, `--no-daemon` added as for any Codex, under the recorded
`CODEX_HOME` when it differs from the current one. The resume message goes
in as Codex's PROMPT argument (after `--` when it starts with `-`), never
typed, so dch-lite sends it too; `--no-message` leaves it out. The line reads
`revived as <n> in <cwd>, codex resumed <id>; resume message passed as its
prompt`, and `--json`'s `session_id` is the thread id. With no id recorded
(Codex never ran a turn, so nothing is resumable) the session comes back
with its argv as before; `codex resume --last` is not used, since it picks
the newest thread of the cwd, not this one. A Codex typed into a shell keeps
its id in the record, but the shell comes back alone: the line names `codex
resume <id>` to run by hand.

`--revive`, and a relaunch into a held session (`--restart --include-agents`,
`--respawn`), start Claude with `MCP_CONNECTION_NONBLOCKING=0` unless that is
already set: Claude then connects its MCP servers before its first request, so
the resume message does not make it write the prompt cache a second time when
the tools arrive. Only a Claude typed into the shell is started as before.

`dch --stop` is the deliberate half of that round trip. It pauses the Claude
in the session, `/exit`s it, reads its resume id from the exit line and ends
the session; the record ends `stopped` and its `agent` keeps that id, even
though Claude quit cleanly first (a clean quit removes Claude's session file,
which otherwise drops the agent from the record). The mechanism is a
`<socket>.stopped` marker dch writes right before `/exit` — the agent as last
seen — and again with the exit line's id: while it exists the master's
refreshes keep that agent, and the master's exit write takes it. A Claude
typed into the session's shell is never `/exit`ed, since the shell would then
run whatever followed `claude` on its line: once it is paused and idle, dch
writes the marker with the id from Claude's session record at that moment
and ends the session, whose hangup takes the shell and Claude together. `--stop`
returns once the master has written its record, so a `--revive` right after
finds it `stopped`.

`--revive` never starts a second Claude on one conversation. Two records can
carry one Claude id: a session crashes, a new session under its name moves its
record aside, and the Claude in the new one is resumed on the same id by hand
(`claude --resume <id>`). `--revive --all` takes the newest record of an id
and skips the others (`<n>: skipped — claude <id> is revived from a newer
record as <n> (record <file>)`, reason `dup_sid`); they stay in `--history`.
A record whose id a live Claude runs right now is skipped by `--all` (`<n>:
skipped — claude <id> already runs in live session <s> (record <file>)`) and
refused by name, `--as` or not (`live_sid`, exit 1). Live ids come from each
live session's own probe (its Claude process and that Claude's session
record, as `--say` finds it; a Claude that has not written that record yet,
in its first seconds, by the `--resume <id>`, `--resume=<id>`, `-r <id>` or
`-r<id>` on its command line, typed into the session's shell or not, each
such Claude in the session), not from the
session's history record, which
lags up to `DCH_RECORD_MS` behind; then from Claude's sessions dir, and the
sessions dir of each record's `config_dir`, for a Claude running outside any
live session (one that outlived its master, or one in a plain terminal:
`claude pid <pid>, outside any live session`).

A session whose directory is gone, or whose program cannot be executed, is
reported and skipped; the others still come back. A revive under a new name retires the old record — once the new session has written its own (not under `DCH_NO_HISTORY`). Records older
than 30 days are pruned, in every socket dir's subdir, when a master starts,
and subdirs left empty are removed.

A record you want to keep gets a pin; one you are done with can go now:

```sh
dch --pin work          # never pruned; --history shows [pinned]
dch --unpin work        # back to the 30-day prune
dch --forget old        # delete its record (a pinned one needs -f)
dch --forget --all      # delete every record neither live nor pinned
```

A pin is an empty `<name>.pin` beside `<name>.json`. The master never touches
it, so it holds through every refresh and through a revive under the same
name, and the cold-start prune skips any record that has one, whatever its
age. The pin belongs to the name, not to one run: a new session started
under a pinned name writes the same record, and that record is pinned too;
a record it moves aside gets its own `<name>.<ended>.pin`, so it stays
pinned as well — a pinned name stopped and reopened often gathers pinned
records the prune never takes; `--unpin <name>` releases them all,
`--forget <name>.<ended>.json` drops one. `--pin` and `--unpin` act on every record of the name;
`--pin work.json` (or `work.<ended>.json`) on that one record only.
A revive under another name (`--as`, or `--all`'s `<name>-N`) moves the pin
to the new name along with the record. The exemption holds for masters from
dch 1.25.0 on: a master of an older dch still prunes by age alone when it
cold-starts. `--forget` never deletes a live session's record (its master
would write it back), and `--forget --all` leaves pinned records alone.

A session name cannot start with `-`: every verb would read it as a flag.
`--spawn -h`, `-n -h`, `--revive <n> --as -h` and a revive of such a record
are refused (`dch: a session name cannot start with '-'`, exit 2; `--as`
exits 1), and a directory named `-x` auto-names its session `_x`. An older
dch could make one; `--` reaches it: `--pin`, `--unpin`, `--forget` and
`--stop` read every word after `--` as a name or record file
(`dch --forget -- -h`), and `dch -k -- -x` kills it. In the picker such a
row attaches and kills (live), pins and removes (History, `p` and `d`); any
other key says so.

`-n`, `--spawn` and `--revive <n> --as` also refuse a name holding `/` or a
control character, or over 255 bytes (`dch: bad session name …`, exit 2,
nothing started and the record left as it was): such a name would put the
socket outside the socket directory. `-n` still attaches a live session that
is listed under that exact name, and an auto-name is never refused. A History
record whose name holds `/` is not loaded.

The record is one line of JSON, mode 0600 in a 0700 directory:

```json
{"name":"work","sock_dir":"/tmp/dch-502","alias":"My work","cwd":"/src/app","argv":["/opt/homebrew/bin/headroom","wrap","claude"],
 "started":1761400000,"updated":1761403600,"ended":1761403612,"end":"signal 9",
 "agent":{"kind":"claude","session_id":"…","name":"fix-tests","cwd":"/src/app",
          "launch":["/usr/local/bin/headroom","wrap","claude"],"config_dir":""}}
```

`sock_dir` is the socket dir the session lived in; a record whose `sock_dir`
is not the current one is ignored. `ended` is `0` and `end` `""` while the
session runs (and after a master that
died without writing them; `--history` shows that as `vanished`). `end` is `signal N from <pid> <command>` when
another process signalled the master itself, so a stray `pkill` names itself:
the sender's argv with NULs as spaces and anything but printable ASCII as `?`,
cut at 120 bytes, or just `signal N from <pid>` when it could not be read. `agent` is
`null` without a Claude Code agent. A [block](#blocks) record also has
`"block":{"type","title","beside"}`, and `--revive` makes it a block again. `launch` is the argv of the process the
master's child started it from — the child itself for a command session, the
typed command for a shell session. `config_dir` is the config dir Claude ran
under, taken from where its session record was found: its own
`CLAUDE_CONFIG_DIR`, or `<its HOME>/.claude`; `""` when that is the recording
dch's own `~/.claude`, the default. `--revive` resumes under it.

A bare `argv[0]` is stored as the path the session's PATH found it on (a
symlink is kept, not resolved), so a revive from a thinner PATH, such as a
launchd-started app's, still finds it; one not found stays bare. The argv is
otherwise stored as given, so a secret passed on a command line lands in
the record the way it lands in shell history. The environment is never
stored. A byte that is not UTF-8 (a Linux file name, say) is stored as
U+FFFD, in every field, so the record always parses; `--revive` refuses one
whose command, cwd or Claude launch holds U+FFFD (`not_utf8`, with the
Claude id to resume by hand) rather than run something else. `DCH_NO_HISTORY=1` (any value but empty or `0`) in the environment a
session is started from (`dch --`, `dch --spawn`, `dch --revive`) keeps no
record of it at all: the master writes nothing and prunes nothing under the
state dir, so the session never shows in `--history` and cannot be revived.
`--env` does not set it; that reaches only the session's program.

### Attaching replays the screen

Attaching sends you the session's current screen from the master's mirror
before anything else. dtach's original contract was to clear your screen and
ask the program to repaint; diff-based renderers — Ink, and so Claude Code —
don't repaint, because they compare against their own model of a screen dch
just invalidated behind their back. The result was a blank attach that only
filled in when you resized the window. Set `DCH_NO_REPLAY=1` in the master's
environment at spawn to get the old behavior back.

**Scrollback above the screen.** `--scrollback N` on an attach (`dch -a
<name> --scrollback N`, and any other attach: `-n`, the picker), or
`DCH_REPLAY_SCROLLBACK=N` in the attaching client's environment, makes the
replay first print the last N lines of the mirror's scrollback, then the
screen as above. The lines go to your terminal as ordinary output and are
scrolled off the top of its screen, so they land in its own scrollback: an
embedded terminal (a SwiftTerm view, say) gets recent history to scroll back
through. A line is a row of the mirror at your window's width, so a wrapped
line counts once per row. `--scrollback` wins over the variable; `0`, the
default, is the replay exactly as before. N is capped at 10000 and at what
the mirror keeps (`DCH_SCROLLBACK`, default 2000), and the whole replay at
2 MiB: past that the oldest lines are dropped. The alternate screen (vim,
less, a full-screen TUI) has no scrollback, so it gets none. It is ignored,
without a message, by a lite build, a `DCH_NO_VT` or `DCH_NO_REPLAY` master,
and a master from a dch before this option (`--restart` the session to pick
it up); the attach itself works the same. Remote: see [Remote hosts](#remote-hosts).

### The focused client sets the size

One session can have several clients at once, for example a terminal tab and
an app pane. The pty has only one size, and it belongs to the client the user
is focused on. Each attaching client turns on focus reporting (DEC 1004) in
its own terminal. When that terminal reports focus-in (`ESC [ I`), the client
sends its window size to the master again, even when the size has not
changed. Clicking back into a window gives the session that window's size.

Focus reports reach the program in the session only while that program has
focus reporting on itself, as Claude Code does. The client tracks
`ESC[?1004h`/`l` in the session's output. On attach the master re-sends the
program's modes, so the client knows the state from the first byte.
Otherwise the client drops the reports, so no stray `[I`/`[O` is typed into a
shell. All other input passes through unchanged. A read that ends in a bare
`Esc` waits up to 50 ms for the rest of a report, so a report split by a slow
link or a loaded host is still recognised. A lone Esc key is delayed by up to
that much. When another key follows the Esc inside those 50 ms, the Esc goes to
the program at once and the key follows after the same gap it had behind the
Esc, so the program reads Esc and the key apart, not as Alt-key. A
terminal's own Alt-key (Esc and the key in one write) still arrives as one.

A passive client (`dch -a <name> --passive`, or `dch --passive <name> --pid
<pid>`) never sets the size: the master ignores the size its resize and its
focus-in send, and its attach replay is drawn at the session's size. When the
only clients are passive the size stays as it was. Marked `--active` again, it
takes the size at its next focus-in or window resize, not at once.

A passive client's focus reports (`ESC [ I`, `ESC [ O`) never reach the
program either: the master drops them, so a hidden view gaining or losing
focus cannot tell a program with focus reporting on (Claude Code) that the
user came or left. Its other input goes in as usual; a lone Esc is not delayed
(the master holds only a trailing `Esc [`, up to 50 ms). A passive
client's focus reports never count as typing, so one arriving between a
picker's Enter and its pick does not refuse the pick (#601). Limit: a run of
more than eight `Alt-[` (`Esc [`) in one read from a passive client keeps the
last eight (#599). A client marked
`--active` again does not replay a focus-in it sent while passive: send one
after `--active` returns 0 if the view has focus.

`DCH_FOCUS_RESIZE=0` (or `false`, `no`, `off`) in the client's environment,
or `focus_resize = false`
in the [config file](#config-file), turns this off. The client then does not
enable focus reporting and does not intercept any input.

### A session nothing sees answers two queries

A program often asks the terminal what it supports when it starts. When
nothing is attached (`--spawn`, `--revive`, a detached session), no terminal
sees the question. The master's mirror then answers two of them: DECRQM for
mode 2026, synchronized output (`CSI ? 2026 ; 2 $ y`), and XTVERSION
(`dch <version>`). A program with no `TERM_PROGRAM` to go by, such as an
agent CLI started by a daemon, then turns synchronized output on, as it does
under an attach. A terminal that attaches later without mode 2026 ignores
the mode, as the mode's spec intends. Every other query (cursor position,
device attributes, colours, the keyboard protocol) is left for the terminal
that attaches. While a client is attached, its terminal answers everything,
as before, and the mirror stays silent, with one exception: while the X-ray
view (`Ctrl-\ x`) is up over a local attach, the view shows no session
output, so its terminal never sees the question. The client tells the master
the view is up, the master sends that client nothing, and the mirror answers
the two queries until the view closes, also across a `--restart` (a master
before 1.65.0 takes that message as a detach: its mirror answers, and the
view's close attaches again). Over a remote attach (`dch -a host:name`) the
same holds when the host's dch also has it (from 1.67.0):
the client tells the host's `dch serve` the view is up (a 0x35 frame), serve
tells its own client, and the host's mirror answers until the view closes.
Against an older host nothing answers them while the view is up: its `dch
serve` ignores the frame and keeps its own client attached, so the host's
master counts the question as seen.

A third query is always dch's to answer, attached or not:
[program status](#program-status-osc-7501).

### Program status (OSC 7501)

A program can say what it is doing with the [program status
protocol](https://www.superlogical.com/rex/docs/build/program-status). Claude
Code does, but only if the terminal answers its query (`OSC 7501 ; ? ST`) when
it starts. The master's mirror answers it, with or without a client attached.
An attached terminal gets `!` in place of the query's `?`, a body no terminal
answers, so the program never reads two answers; the reports themselves go
through unchanged.

`--ls-json` shows the last report as `program_status`:

| Key | Value |
| --- | --- |
| `state` | `idle`, `working`, `done`, `blocked` or `error` |
| `kind` | What a `blocked` program needs: `permission`, `question` or `auth`; else `null` |
| `app` | The program's name for itself (`claude-code`), or `null` |
| `msg` | Its one line of text without control and invisible characters, at most 200 bytes, or `null`. Text from the program: do not trust it as markup |
| `progress` | `0` to `100`, or `null` |
| `since` | Epoch seconds of the last report that changed `state`, `kind` or `msg` (1.298.0: any of the above) |
| `children` | How many of its child records (a subagent, say) are `working`; the 64 reported last are kept |

It is `null` with no such report, after the program clears it or resets the
terminal, and without a mirror. `working` and `blocked` also go when the
session's program ends or a shell prompts again (OSC 133 `A`). It stays across
a `--restart`; a program that started under a dch without this did not get its
answer and stays silent until it is started again.

The report is also the session state (`state_source` `program`), after a
`--report`, a prompt on the screen and a relaunch: `working` is `working`,
`blocked` is `blocked` with `msg` (else `kind`) as `state_reason`, `error` is
`idle` with `msg` (else `error`), as a failed turn leaves Claude Code at its
prompt, ready for a message; `idle` and `done` are `idle` (the state
`done` is only what `--report` says). A record counts only while the process
group that had the terminal when it came still has it: after the program is
killed, suspended or replaced the state comes from the other signals, though
`program_status` still shows the record. In a session that runs `sh -c 'agent;
build'` the shell and all it runs are one group; there a record counts only
while a program from before the report still runs, so `build` does not get what
a killed `agent` said. While a Claude Code's own session
record says it waits (`dialog open`, for `/model` and the like), only a
`blocked` report goes before it. While the record says that the turn is over
and a background shell, agent or monitor still runs, a `working` report does
not count (Claude Code may go on sending it until the shell ends): the state
is `idle`, `state_source` `claude`, `state_reason` `shell`, `agent` or
`monitor` (#995; a compaction on the screen stays `working`), and only
`program_status` still shows `working`. Child records never set the state.

A program that exits normally clears its report. After a crash or a kill, dch
cannot always tell that the one that reported is gone, and the report stays the
state until the next report, a shell's prompt (`working` and `blocked` only) or
the end of the program that lives on:

- a launcher (a `#!` script, a python wrapper, a second shell inside the first)
  that was there before the report and outlives the agent;
- a program with a terminal of its own, like `ssh`: what runs in there is not
  visible from here;
- a session whose master is older than this: it does not send the time of the
  report.

The other way round, a script started as `bash agent.sh` that reports by itself
is taken for a shell, and its report is not used as the state. Start it as
`./agent.sh`.

An attach hands the terminal the current record, and the client sends it
`state=clear` when it leaves (detach, switch, suspend, X-ray view, the end), if
the terminal was given a report. The Windows client does not clear it.

### dch-lite and `DCH_NO_VT`

The mirror can be absent: the **dch-lite** build (`./configure
--without-libghostty`) omits it, and `DCH_NO_VT=1` in the master's
environment disables it at spawn.

| Verb | Without mirror |
| --- | --- |
| `--spawn`, `--send`, `--run`, `--status`, `--report`, `--meta`, `--wait --state`, `--ls-json` | Work unchanged (plain pty writes / sidecar reads). State detection needs the master's mirror, so against a lite/`DCH_NO_VT` master `--status` falls back to reported state + output heuristic. |
| `--restart --include-agents` agent step | Skipped with a note by a lite client: it needs the mirror to see the composer. |
| `--revive` resume message | Not typed; the line says so. The session and its `claude --resume` still come back. |
| `--stop` | Sessions with a live Claude are `skipped`/`no_screen`: nothing is typed without the mirror to gate on. Sessions without one still stop. |
| `--read`, `--wait --match` | Exit 3 with a message pointing at the full build. |
| [Auto-allow](#auto-allow) | Unavailable: the master reads the prompt off its mirror. Nothing is answered; `auto_allowed` stays `null`. |
| `--keys` | Falls back to a fixed legacy xterm table client-side (exit 0 + stderr note). Mode-aware apps may misread modified keys. |
| `--interrupt` | Types nothing: `"why":"no_screen"`, exit 3. |
| [Start-up queries](#a-session-nothing-sees-answers-two-queries) | Unanswered while nothing is attached or the X-ray view is up. |

The client side is protocol-only in both builds: a lite `dch` binary can
drive every verb against a session spawned by a full `dch` master.

## Socket loss and self-heal

A session's socket lives under `$DCH_SOCKET_DIR` (default
`$XDG_RUNTIME_DIR/dch-$UID`, falling back to `/tmp/dch-$UID` when
`XDG_RUNTIME_DIR` isn't set — the common case on macOS). On macOS,
`/usr/libexec/tmp_cleaner` sweeps `/tmp` daily and deletes any plain file
whose atime, mtime, *and* ctime are all older than 3 days. That never
matches the socket node itself, but it does match the sidecar files next
to it (`.ver`, `.act`, `.state`, `.alias`) once a session sits idle for
3+ days, and — if that empties the directory — the `dch-$UID` directory too.

A master whose socket node is gone keeps running and keeps serving whoever
is already attached, but it's unreachable: `--status`/`--ls-json` report no
session, and the next attach starts a *second* master under the same name
instead of finding the first. To close that gap, each master's idle loop
runs a self-heal pass roughly once an hour (`DCH_HEAL_MS` overrides the
interval in milliseconds — mainly a test knob): a missing or replaced
socket node is re-bound (recreating the directory too, if it was swept),
a missing `.ver` sidecar is re-stamped, and the surviving sidecars get
their access time refreshed so the cleaner's 3-day clock keeps resetting
on a session that's actually alive. A socket node that's present is left strictly alone — the heal can't rescue a session whose
name a second master already took over, and it never risks stealing a
healthy one.

For a session meant to run for days, point `DCH_SOCKET_DIR` somewhere
other than `/tmp` (see [Environment](#environment)) so the cleaner never
has a reason to touch it in the first place.

## dch serve (Prosper remote hosts)

`dch serve` lets the Prosper iPhone app drive the dch sessions of a host
that runs no Prosper, such as a Linux box on your tailnet. It speaks
Prosper's "remote frames" protocol 1.1 (1.0 plus the [control
verbs](#control-verbs-ctl)) on TCP port 8771, the port the phone dials, and
serves dch's own [remote client](#remote-hosts) the same way. It runs in the foreground and logs to stderr with timestamps.
SIGINT or SIGTERM stops it and leaves every session running.

```sh
dch serve                    # list, attach, kill, rename, watch, control verbs
dch serve --allow-create     # also let the phone (and dch --spawn) start sessions
dch serve --check-peer 100.101.102.103   # would this peer get in?
```

**Trust model.** Only your own devices on your tailnet get in. Every check
runs right after the connection is accepted, before a byte is read. A
refused tailnet peer is told why in one frame and closed (see
[Refusals](#refusals)), and so is one past the connection limits (`busy`);
an address outside 100.64.0.0/10 is closed without a byte.

- **Address.** `dch serve` listens only on this host's Tailscale IPv4: the
  first line of `tailscale ip -4`. When that reports no address (tailscale
  stopped or logged out), it refuses to start; it does not scan interfaces
  for a 100.64.0.0/10 address, because an ISP's CGNAT address sits in the
  same range. It never listens on 0.0.0.0.
- **Peer range.** A peer must be an IPv4 address in 100.64.0.0/10.
- **Not this host.** A peer on one of this host's own addresses (its tailnet
  addresses, the bound one, any interface's) is refused, and so is one whose
  whois names this host's own node. Any local user's process can connect
  from there, and whois would call it the owner.
- **Owner.** `tailscale whois --json <peer>` must name the same numeric user
  id as `Self.UserID` in `tailscale status --json`, which is read once at
  startup. Login names are never compared for the owner. With no `tailscale`
  CLI, or a `status` that fails, the owner is unknown and `dch serve` refuses
  to start, whatever the flags. The CLI is the first `tailscale` in an
  absolute `PATH` entry (empty and relative entries are skipped), else
  `/usr/bin`, `/usr/local/bin`, `/opt/homebrew/bin` or
  `/Applications/Tailscale.app/Contents/MacOS/Tailscale`; its path is logged
  at startup. Identity is the node, not the person on it: every local user
  of any node you own (a shared Linux box, a CI runner) counts as you.
- **Tagged nodes.** A tagged peer is refused. No user owns a tagged host, so
  on one `dch serve` refuses to start unless you name who may connect:
  `--allow-user <id|login>`, repeatable. Prefer the numeric user id (the
  `UserProfile.ID` that `tailscale whois --json` prints). A login is matched
  against `UserProfile.LoginName` without regard to ASCII case, as Tailscale
  treats login names; `--allow-user` grants the serving user's full shell.
  `--allow-user` is only for tagged hosts; an untagged host serves its owner,
  and `dch serve` refuses `--allow-user` there.
- **Whois down.** When `tailscale whois` fails, the peer is refused and a
  line is logged. `--whois-optional` accepts it instead, with a warning, only
  when tailscaled itself is not answering (`tailscale status` fails too). A
  whois that fails while `status` works (the peer is not a node tailscaled
  knows), and any answer that is not clean (unparseable, a duplicate key,
  an id that is not an integer, over 256 KiB, timed out), is refused with or
  without the flag. The owner must still be known at startup.
- **Repeat refusals.** A peer refused on tailscaled's word is refused again
  for 30 s before any process is started for it (at most 64 addresses
  remembered).

**Flags.**

| Flag | Effect |
| --- | --- |
| `--bind <ipv4>` | Listen there instead. Relaxes nothing: the peer checks above still apply, so an address that is not on your tailnet admits nobody (it warns). A wildcard or non-unicast address is refused. |
| `--port <n>` | Another port, 0 for any (tests). The phone always dials 8771. |
| `--allow-create` | Let the phone start a session with its own command (0x02), in a config group with `group` (`create_group` in ops). Off by default, and `create` is then missing from the ops the phone sees, and attach (0x01) only reaches a session already in the list (else 0x13 and a close). With it, attach to a new name starts a shell session, as `dch -n` does. It also gates the control verbs `--spawn`, `--revive`, `--restart`, `--list-dirs` and `--block new`. |
| `--allow-user <u>` | On a tagged host, accept this user's nodes (numeric id or login). Repeatable. |
| `--whois-optional` | Accept a tailnet peer while tailscaled is not answering (whois and status both fail), with a warning (see above). A whois timeout while status answers is still refused. The owner must still be known at startup. |
| `--check-peer <ip>` | Print whether that peer would get in, and the refusal code in parentheses, then exit 0 (accept) or 1. |

#### Refusals

A tailnet peer the checks above refuse, or one past the connection limits
(see Limits below), gets exactly one frame, then the connection's FIN. It is sent first thing, before the server reads a byte
and before any `0x18`, whether or not the client already sent its hello:

```
0x13  {"code":"<code>","message":"<text>"}
```

`code` is a contract: these values are stable and keep their meaning, and a
client should key on it. `message` is for people and may be reworded. A
code not in these tables may be added later; treat one you do not know as a
refusal you cannot explain. A refusal never names the host's owner, a user,
a node or the `--allow-user` list. A peer refused again within 30 s (the
repeat-refusal cache) gets the same code. Other `0x13` frames (a failed
attach, say) have no `code`, but for `taken`, below, and the create
refusal `no_group`.

| `code` | When | `message` |
| --- | --- | --- |
| `not_owner` | An untagged host, and the peer is another user's node. | `this host serves only its owner's devices` |
| `not_allowed` | A tagged host, and the peer's user is not on its `--allow-user`. | `this host is tagged and serves only the users it names: start dch serve there with --allow-user <your login or id>` |
| `tagged_peer` | The peer is a tagged node. | `this host does not serve tagged nodes` |
| `whois_unavailable` | tailscaled is not answering (whois and `status` both fail, or whois timed out at 3 s while `status` answers), and no `--whois-optional` (it covers only the first case). | `this host could not verify you: tailscaled is not answering` |
| `whois_failed` | whois failed while `status` works (a node tailscaled does not know), or its answer was unusable. | `this host could not verify you (tailscale whois failed)` |
| `self` | The peer is this host itself: one of its addresses, or its own node. | `this host does not serve connections from itself` |
| `no_group` | A create refusal (#723), not a gate one: a `0x02` whose `group` no config `group` line of this host names (ignoring case, as `dch --spawn --group`). Nothing is started; it is the last frame and the connection closes. | `no such group in the config` |

Every code above means "refused": the same peer will be refused again, so
do not retry. One code is transient and means "try again later":

| `code` | When | `message` |
| --- | --- | --- |
| `busy` | The host is at its connection limit: 64 connections in total, or 16 from this peer besides its `--ls-json --follow` watch streams (32 with them). Also the answer to a `0x2e` when this peer has 16 watch streams already; that connection then closes. Nothing is wrong with the peer; retry with your own backoff (there is no retry-after field). | `this host is at its connection limit: try again shortly`; for the `0x2e`: `this machine has 16 session list streams here already` |

`busy` is never remembered by the repeat-refusal cache: the next connection
once a slot frees is served as usual. Its message says nothing about other
users or connections.

One code is not a refusal at all but the end of an attach that was let in
(#102): ended by another client, do not auto-retry (a retry would take the
session back from that client):

| `code` | When | `message` |
| --- | --- | --- |
| `taken` | A newer attach to the same session retired this one. It is the attach's last frame: no `0x12`, then the FIN. | `another client attached to this session` |

The `0x13` goes out in one non-blocking write that is never retried, so a
peer that does not read cannot hold the server up; the server then waits up
to 1 s for the peer to close (reading off and dropping what it sent, unparsed)
so the close is a FIN and not a reset that could lose the frame. A peer
outside 100.64.0.0/10 (or loopback without the test bypass) is closed with
no frame: it is not a tailnet peer, so it is told nothing. A peer past the
connection limits gets `busy` (it used to get a bare close). Up to 16
refused or busy peers wait for their close at once; past that, one is closed
at once, and a reset may then lose its frame.

**What the phone gets.** The session list (`dch --ls-json`, re-encoded: name,
alias, state, agent count, `shells` (count of live background shells, omitted when 0, the same set `--ls-json`'s `shells` lists; #722), `agent` (`claude` or `codex`) when one runs, `cwd` when known, `group`, `group_manual` and, from 1.305.0 (#952), `block` as `--ls-json` has them, `claude_foreground` (`true` or `false`) when `--ls-json` has it and `state_reason` when it is not `null`, its first 200 characters (#961), and only GitHub pull-request
links from `--meta`; from 1.249.0 (#825) each open pull request also carries the status keys `--ls-json` has, validated as the kit's producer does and dropped when invalid: `approvals`, `approvers` (logins only, at most 20), `autoMerge` (`true` only), `ci` (`pass`, `fail`, `pending`), `comments`, `draft` (`true` only), `mergeable` (`conflict` only), `review` (`approved`, `changes_requested`, `required`), `threads`, `threads_total`, and `prs` carries `checked` and `open_total`),
a live list for its home screen (polled every 2 s; from 1.221.0 the watch streams share one list run per poll, not one each), attach with resize and
redraw, kill, rename, and a screen snapshot from the terminal mirror (empty in
a dch-lite build). An attached connection runs a real `dch -E -f -n <name>`
client in a pseudo-terminal, so the newest attach to a session retires the
older connection, which gets a `0x13` `taken` (see [Refusals](#refusals))
before the close.

**Attach request keys.** `0x01` (and `0x02`) carry a JSON object: `name`,
`cols` and `rows` as in remote frames 1.0, plus one optional key this server
reads (#101): `"scrollback": N`, an integer, the lines of the session's
scrollback to print above the screen ([Scrollback above the
screen](#attaching-replays-the-screen)). It reaches the client dch serve
spawns as `--scrollback N`, clamped to 0..10000; missing, `0`, negative or
not an integer means none. It is additive: a server that does not know it
ignores it (an unknown key in a JSON object), so it needed no new protocol
version. Commands run as argument vectors, never through a shell.

A `0x02` also takes `"group": "<name>"` (#723, `create_group` in `ops`): a
config group of this host, matched ignoring case as `dch --spawn --group`
does, that the new session gets as its manual group (the `--group-set`
`.group` file, stored in the config's spelling). Not a string (or with a NUL): `malformed
create request`. No such group, or a name over 255 B: the coded `0x13`
`no_group` (see the refusal codes), before any session starts, then the
close; the same when the group is deleted before the started dch re-checks
it (its exit 1 becomes the `no_group`, not a `0x12`). When the name
attaches to a session that already runs, the group is ignored and nothing
changes (an unknown group is still refused). `0x01` ignores the key.

**Redraw.** On a `0x07`, dch serve resizes the program one row down and back
120 ms later, so it repaints. A dch serve 1.58.0+ also re-attaches its
client, and the attach stream then carries the session's DEC modes (mouse,
bracketed paste, focus, the alternate screen), for the kitty keyboard flags
a pop and then the push (so the flag stack does not grow), and on the full
build the screen replayed from the mirror.

**View up.** A `0x35` with an empty body says the user of this attach looks
at a view over it (dch's X-ray view): dch serve tells its client,
and the host's master answers the program's start-up queries as with nothing
attached (see "A session nothing sees answers two queries") while the stream
stays up. The next `0x07` ends it. There is no reply. Before an attach, on a
ctl or watch connection, or with a body, it is ignored; a serve that does
not know the type ignores it too, so it needed no new protocol version.

#### Control verbs (ctl)

Remote frames 1.1 adds one op, `ctl`: a client runs one of dch's own verbs
on the host and gets its output and exit status, exactly as if it had run
there. `0x18` says `"proto":"1.1"` and always lists `ctl`, `ctl-cancel`,
`ctl-block` and `ctl-block-act` (dch serve 1.321.0+: it knows `--block`; the
second is for its `act`),
`ctl-files` (dch serve 1.309.0+: it knows `--read-file`),
`ctl-dirs` (dch serve 1.317.0+, only with `--allow-create`: it knows `--list-dirs`),
`ctl-interrupt` (dch serve 1.316.0+: it knows `--interrupt`),
`ctl-put` (dch serve 1.310.0+: it knows `--put-file`),
`ctl-revive-model` (dch serve 1.320.0+: its `--revive` takes `--model` and `--effort`),
`ctl-say-stdin` (dch serve 1.320.0+: its `--say` takes `--say-stdin`),
`ctl-stdin` (dch serve 1.308.0+: a request can carry bytes, below),
`ctl-tail` (dch serve 1.310.0+: it knows `--tail`),
`ctl-tell` (dch serve 1.315.0+: it knows `--tell`),
`ctl-manage` (dch serve 1.307.0+: it knows `--restart`, `--group-set`,
`--stop-shell` and `--view-agent`), `xray` and `xray-recent` (dch serve
1.316.0+: it knows `--xray --recent`) in `ops` (never `ctl-groups`, a
Prosper's own: `--group-rename` and `--group-edit`, below; `create` and `create_group` only with `--allow-create`;
`create_group`, dch serve 1.202.0+, says `0x02` takes `group` and ctl
`--spawn` takes `--group`). A host server of another program, such as
Prosper's, lists each op it takes itself, `ctl-say-stdin` and
`ctl-revive-model` too: a client goes by `ops`, never by a version. A client
checks for
the `ctl-cancel` token, not the proto, before it sends a `0x34` or a second
`0x30`, and for the `xray` token before it sends an `--xray`. One request at
a time:

```
→ 0x30  {"argv":["--read","api"],"cwd":"/abs/dir"}    cwd optional
← 0x31  stdout bytes, as they come       (any number)
← 0x32  stderr bytes, as they come       (any number)
→ 0x34  cancel (any payload)             optional, while it runs
← 0x33  {"exit":N}                       last for this request
→ 0x30  the next request, same connection
```

Each `0x30` that runs gets exactly one `0x33`. After it the connection stays
open (warm) for the next `0x30`; a warm connection with no frame for 300 s
closes. A `0x34` while the verb runs ends it (SIGTERM, then SIGKILL of its
process group 2 s later; 660 s later for `--say`, `--stop`, `--revive`,
`--run`, `--restart` and `--view-agent`, which stop at a safe point on a SIGTERM) and its `0x33` is
`{"exit":2,"why":"cancel"}`. `--stop` types the resume message into an agent
still waiting to pause. `--say`, `--run` and `--revive` type nothing more,
press no Enter once the signal is handled, take text already typed back out
of the composer one Ctrl-U at a time and exit 1, usually within seconds (up
to the 30 s land wait, plus as much again, when a paste is still painting or
will not come out), with reason `interrupted`, `withdrawn` or `draft_left`
(see the reason codes). A `--restart` is not left between the `/exit` and the
relaunch: cut while it waits for the agent to pause, it does as `--stop` and
the agent runs on; cut later, it finishes. A timeout gives it the same 660 s,
and a server stop leaves it running, unsignalled. The `0x33` keeps
`"why":"cancel"`; the dch's own exit goes to the server's log (`ctl done: cancel, dch exit 1`). Until the dch is
reaped the server keeps reading its pipes and drops what it reads, so a verb
on its way out never blocks on a full pipe or dies of a SIGPIPE. A `0x34` with nothing running
(before any `0x30`, after a `0x33`, or once the verb was already cut) is
ignored. A `0x30` while one runs gets `0x13`
`{"code":"busy","message":"a ctl is already running on this connection"}`;
nothing closes and the running one goes on to its `0x33`; bytes the refused
one brings (`"stdin":N`, below) are dropped. A client that
sends a `0x34` and then the FIN still gets the `0x33`.

**Bytes for the verb** (`ctl-stdin` in `ops`, dch serve 1.308.0+). A `0x30`
with `"stdin":N` has exactly N bytes after it, in `0x38` frames of at most
64 KiB. Only `--spawn` and `--say` with `--say-stdin`, `--put-file`, `--tell` and `--block` with params take them. A missing N where one is
needed, an N for another verb, 0, or an N over the limit is refused with a
`0x13`. Only a `0x34` may come before the last byte. The verb ends with exit 2
and the why `input` after more than N bytes, after another `0x30` while bytes
are due, or when it says 0 without having taken all N. The why is `timeout`
when no byte comes for 30 s, or when the verb takes none for 30 s while some
wait. A verb that ends early with an exit of its own keeps it. A cut in the
transfer starts no session and types nothing; a cut after the start leaves it up. A `0x38` with
no verb running, or after a cut, is dropped, so bytes still on their way do
the next request no harm. The log has the verb and N, never the bytes.

`argv` is dch's command line without the `dch`: the verb first. The server
runs its own dch binary with it, with fork and exec (no shell), in `cwd` or
else `$HOME`, stdin `/dev/null`, and streams its output while it runs. `exit`
is dch's exit status, or 128 + the signal that ended it. A request it
refuses gets one `0x13` `{"message":"<why>"}` (no `code`), then the FIN
(on a warm connection too), and nothing runs. A `0x30` on a connection
that is attached or watching is refused (`ctl needs its own connection`),
and a ctl connection, running or warm, stays one: anything but a hello
(`0x08`), a list (`0x03`), a `0x30` or a `0x34` gets `0x13` `{"message":"a
ctl connection takes only ctl frames"}`, then the FIN.

Only these forms run. `<n>` is a session name: it must pass the same check
as an attach's, never start with `-`, and never contain `:` (`a session name
with ':' is local only`). The host's dch would read such a name as
`host:name` and dial on with the host's own identity, so it is refused, even
for a local session named that way.

| Verb | Form | Timeout |
| --- | --- | --- |
| `--read` | `--read <n> [--ansi] [--recent [N]] [--cursor]` | 60 s |
| `--send` | `--send <n> [--] <text...>` | 60 s |
| `--run` | `--run <n> [--] <text...>` (into Claude through the gate, up to about 60 s itself) | 660 s |
| `--keys` | `--keys <n> <key...>` | 60 s |
| `--follow` | `--follow <n>` | none |
| `--status` | `--status <n>` | 60 s |
| `-k`, `-d` | `-k <n>`, `-d <n>` | 60 s |
| `-m` | `-m <n> <alias>` | 60 s |
| `--spawn` | `--spawn <n> [--size CxR] [--group <g>] [--] <cmd...>`, with `cwd`; needs `--allow-create`; `--group` (#723, `create_group` in `ops`) is checked by the host's dch against its config: no such group is that dch's own `dch: --group: no group <g> in the config (no_group)` on stderr and exit 1, nothing started | 60 s |
| `--history` | `--history --json` | 60 s |
| `--ls-json` | `--ls-json`, nothing else (#778); answered from the list streams' shared run when it is under 1.5 s old, else run | 60 s |
| `--revive` | `--revive <n> [--as <new>] [--no-message] [--codex-drop-provider] [--codex-config K=V]... [--model <m>] [--effort <e>] --json`; needs `--allow-create`; `--model` and `--effort`, each at most once, need `ctl-revive-model` in `ops`, and their value is one word of 1 to 128 printable ASCII characters, no leading `-` (a `:` is fine); never `--env` or `--unset` (local only) | 660 s |
| `--pin`, `--unpin`, `--forget` | `--pin <n>... --json`; `--forget --all --json` | 60 s |
| `--stop` | `--stop <n>... --json` | 660 s |
| `--say` | `--say <n> --json -- <text>` | 660 s |
| `--say` with bytes | `--say <n> --say-stdin --json`, no `--` and no text; needs `ctl-say-stdin` in `ops` and `"stdin":N` with N 1 to 262144. The log has N and the session, never the text | 660 s |
| `--spawn` with text | `--spawn <n> ... --say-stdin --json [--] <cmd...>`, both flags or neither; needs `ctl-stdin` in `ops`, `"stdin":N` with N 1 to 262144, and `--allow-create` | 660 s |
| `--restart` | `--restart <n> --include-agents --json`, exactly; needs `ctl-manage` in `ops` and `--allow-create` | 660 s |
| `--group-set` | `--group-set <n> <group> --json`, `--group-set <n> --auto --json`; needs `ctl-manage`; `<group>` never starts with `-` | 60 s |
| `--stop-shell` | `--stop-shell <n> <id> --json`; needs `ctl-manage`; `<id>` as `--ls-json` lists it: 1 to 63 of `A-Za-z0-9._-`, no leading `-` | 60 s |
| `--view-agent` | `--view-agent <n> <id\|main> --json`; needs `ctl-manage`; `<id>` as above | 660 s |
| `--read-file` | `--read-file <n> <path> --json`; needs `ctl-files` in `ops`; `<path>`: 1 to 4096 bytes of UTF-8, no control character, no leading `-`. The JSON of 1 MiB of control characters is about 6 MiB | 60 s |
| `--tail` | `--tail <n> --shell <id> --json`, `--tail <n> --agent <id> --json`: one of the two, once; needs `ctl-tail` in `ops`; `<id>` as for `--stop-shell` | 60 s |
| `--list-dirs` | `--list-dirs [<path>] --json`; needs `ctl-dirs` in `ops` and `--allow-create`; `<path>` as in the table of verbs, never a host. It gives a peer nothing it could not already read with `--spawn`. Neither the log nor a refusal has any part of the path | 60 s |
| `--put-file` | `--put-file <name> --json`; needs `ctl-put` in `ops`, `"stdin":N` with N 1 to 33554432; `<name>` as in the table of verbs. A host in it is a word too many: refused. The log has N, not the name. Not behind `--allow-create`: on a host with no session a peer can still write up to 256 MiB into that one private folder | 660 s |
| `--tell` | `--tell <n> --id <id> --kind <kind> - --json`, each once; needs `ctl-tell` in `ops`, `"stdin":N` with N 1 to 12001 (the text and one newline); `<id>` and `<kind>`: 1 to 32 of `A-Z a-z 0-9 . _ -`, not starting with `-`. The host checks all three again. The log has N and the session, never the text. Not behind `--allow-create`, as `--answer` | 60 s |
| `--interrupt` | `--interrupt <n> --json`, exactly; needs `ctl-interrupt` in `ops`. Not behind `--allow-create`, as `--keys` | 60 s |
| `--block` | `--block list`, `describe <id>`, `close <id> [--instance <i>]`, `wait <id> --timeout <s> [--since <n> --instance <i>] [--as <reader>] [--link <32 hex>.<n>]` with 1 to 45 seconds (dch asks again for a longer one, with the same hex and the next `n`, from 1, so that an old wait never ends a newer one); need `ctl-block` in `ops` (dch serve 1.321.0+) | 60 s |
| `--block` with params | `--block call <id> <method> [-] [--request-id <r>] [--if-rev <n>] [--instance <i>] [--as <reader>] [--timeout <s>]`; `act` the same, needs `ctl-block-act`; `new <type> [-] [--beside <session>\|-] [--title <text>]`, needs `--allow-create`, 60 s. The `-` says that params follow as bytes: `"stdin":N` with N 1 to 262144. An id with `:` is refused. The log has the verb, the id or type, the method and N, never the params | 660 s |
| `--group-rename` | `--group-rename <old> <new> --json`, exactly; needs `ctl-groups` in `ops`. `dch serve` does not list it and refuses the verb as an unknown one: it never writes groups, a Prosper on the host would write over them | 60 s |
| `--group-edit` | `--group-edit <name> --add --json`, `--group-edit <name> --pattern <regex> --json`, `--group-edit <name> --color <#rrggbb\|none> --json`, `--group-edit <name> --delete --json`, exactly; as `--group-rename` | 60 s |
| `--xray` | `--xray <n> --json [--clear \| --chapter <anchor>]` | 60 s |
| `--xray` | `--xray <n> --json --follow [--tasks] [--memory] [--schedules]` (no cap either) | none |
| `--xray` | the snapshot or `--follow` with `--recent`; needs `xray-recent` in `ops` | as without it |
| `--xray` | `--xray <n> --ref <ref> [--scope <s>] [--full] [--budget-ms <ms>] [--no-github] --json` | 60 s |
| `--xray` | `--xray <n> --search <text> --json` | 60 s |
| `--xray` | `--xray <n> --tasks --json` | 60 s |
| `--xray` | `--xray <n> --questions --json` | 60 s |
| `--xray` | `--xray <n> --answer <qid> <text> [--notify <session>] --json` (the client's `-` read and put in its place; the host's `answer_command` gets it on stdin, its ctl child's argv a `-`; `--notify`'s session checked as the client does) | 60 s |
| `--xray` | `--xray <n> --memory --json` | 60 s |

Refused, before anything runs: an `argv` of fewer than 2 elements (but
`["--ls-json"]`); a verb
or flag not in the table; a bad name; `--config`, `serve`, `-h` or `-f`
anywhere outside the free text (`--send`'s words, `--keys`' keys,
`--spawn`'s command, `--say`'s text, `-m`'s alias); `--all` except in
`--forget --all --json`; a `cwd` that is no directory (`no such directory`);
`--spawn` or `--revive` without `--allow-create` (`creating sessions is off
on this host (dch serve --allow-create)`); `--restart` without it (`--restart
is off on this host (needs dch serve --allow-create)`), and `--list-dirs`
and `--block new` the same.

`--xray` takes its name right after it, then its flags in any order, each
once (`--json twice`). A flag's value is the next element even when it
starts with `-`. Refused: no `--json` (`--xray needs --json (the view is
client-side only)`); two of `--ref`, `--search`, `--tasks`, `--memory`,
`--questions`, `--answer`, `--follow`, `--chapter` and `--clear`;
`--scope`, `--full` or `--budget-ms` without `--ref`; a flag not in the
table (`--requests is not allowed with --xray`); a missing value (`--ref
needs a value`); `--recent` with any flag but `--follow` (`--recent takes
--json and --follow only`); and a value that fails `dch --xray`'s rules (`bad ref`,
`not a ref`, `bad anchor`, `bad scope`, `bad budget`, `bad search: 2 to
200 bytes, no control character`). `--clear` needs no
`--allow-create`, only the gate, like `-k`. Everything else, `--scope
project` for one, is the host's dch's to answer.

**What `xray` lets a peer read.** More than the chapters of the session it
names. `--ref <file ref> --full` returns 14-line windows of files on this
host: any file inside that session's project (its cwd's git root, else its
cwd; none when that is `/`, `$HOME` or above it) that is a regular file of
at most 2 MB with one link, not itself a symlink and not on the deny list
(`.env*`, `.ssh`, `.git/`, `.claude/`, `.config/gh/`, `*.pem`, `id_rsa`,
`*history`, ...: the File resolver's full list; nothing under `~/.config` or
`~/Library` but a git root below them). The list catches the
common credential files by name, not every file that holds a secret. A commit
ref returns that commit's `git show --stat` from the session's repo.
`--scope all` returns lines (and with `--full`, definition passages) from
every other session's Claude Code transcript of this store, in every project
dir; `--scope project`, the default, from those in the session's own project
dir. `--memory` returns the session's memory files and the instruction
files in force (its config dir's, and those in every directory above its cwd),
each body up to 16 KB. Nothing is written to disk; `--clear` empties a shell session's X-ray
ring. Let in only peers you would let read those files and
transcripts.

**Its limits.** Stdout and stderr together get 8 MiB (`--xray --follow`:
no cap). At that cap the server
stops forwarding, sends the dch SIGTERM (SIGKILL 2 s later) and ends with
`{"exit":2,"why":"cap"}`. Past its timeout (the table) it does the same with
`"why":"timeout"`. Output the client leaves unread is held, not cut, until
20 s past the timeout (80 s after the request; 680 s for the 660 s verbs):
`dch --xray host:x --json | less` left on a page gets
the whole answer if it reads on before the 60 s are up, `"why":"timeout"` if
it reads on within 20 s after that, and a closed connection later. That is
for an answer the host's dch cannot finish writing while nobody reads: more
than the socket buffers, the pipe from dch and the 64 KiB dch serve holds
unsent (plus the one read of up to 64 KiB that went past it) together. A
smaller answer ends on its own, with dch's real exit code: a reader that reads
on within the 80 s gets all of it, a later one a closed connection.
An answer that fits whole in the socket buffers is never left untaken, so a
client that never reads it holds its slot until the warm connection's idle
close: 300 s after the `0x33`, 30 s once the peer has 8 connections open (or
the server 32).
`--follow` and `--xray --follow` have no timeout: theirs closes after 20 s
untaken, as any connection's does. A device (its tailnet address) runs at most 2
`--xray --follow` of one session: a third ends the oldest the same way, with
`"why":"timeout"`, and is run once more 1 s later if it met `busy` first. A
client that closes the connection (or half-closes it)
while the verb runs ends it as a `0x34` does (the same 2 s or 660 s grace),
with no `0x33` (the log line reads `ctl done after the close: dch exit 1`);
the handler then holds its connection slot, one of the peer's 16, until the
dch has exited or been killed (a server stop cuts the grace to 2 s, but leaves
a `--restart` running). The slot
stays counted on purpose: it is that peer's dch still running, and the verbs
above stop within seconds, so a peer that opens and drops connections cannot
pile up running verbs past its cap. The server's
loop never waits on the dch: one slow verb holds up nothing else. The ctl op has the same gate
as attach: only peers the [trust model](#dch-serve-prosper-remote-hosts)
lets in. For tests, `DCH_CTL_TIMEOUT_MS` replaces every timeout (`--follow`
included), `DCH_CTL_CAP` lowers the cap and `DCH_CTL_IDLE_MS` the warm
connection's 300 s; `dch serve` reads them at startup and removes them from
the environment. A remote `dch --xray` (one-shot or `--requests`) reads
`DCH_CTL_TIMEOUT_MS` too, in place of the host's 60 s, for its own wait on a
silent host (that plus 5 s).

**The dch client.** `dch --read host:api` and the other verbs open one
connection per verb. Ctrl-C (SIGINT), SIGTERM, or a reader that closes its
stdout (EPIPE) cancel the verb on the host: with `ctl-cancel` in `ops`, dch
sends a `0x34` and waits up to 3 s for the `0x33`, then exits (128 + the
signal, re-raised so the shell sees it; 0 for a closed stdout). A host
without `ctl-cancel` gets the close instead, which ends the verb there too.
A second Ctrl-C exits at once.

**Port in use.** On a Mac where Prosper's Remote Terminal is on, Prosper
already holds port 8771, and `dch serve` refuses to start with a message
saying so (the same for a second `dch serve`). It never takes another port
and never retries: restarting is the service manager's job.

**systemd** (`~/.config/systemd/user/dch-serve.service`, then
`systemctl --user enable --now dch-serve`; run `loginctl enable-linger $USER`
so it starts without a login):

```ini
[Unit]
Description=dch serve (Prosper remote host)
After=tailscaled.service network-online.target
Wants=tailscaled.service network-online.target

[Service]
ExecStart=/usr/local/bin/dch serve
# a stop signals dch serve only: a --restart it runs finishes on its own
KillMode=process
Restart=on-failure
RestartSec=5

[Install]
WantedBy=default.target
```

The `tailscale` CLI must be on the service's `PATH` or in one of the fixed
locations above (systemd's default `PATH` includes `/usr/bin` and
`/usr/local/bin`).

**launchd** (`~/Library/LaunchAgents/dev.dch.serve.plist`, then
`launchctl bootstrap gui/$(id -u) ~/Library/LaunchAgents/dev.dch.serve.plist`):

```xml
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>Label</key><string>dev.dch.serve</string>
  <key>ProgramArguments</key>
  <array><string>/opt/homebrew/bin/dch</string><string>serve</string></array>
  <key>EnvironmentVariables</key>
  <dict><key>PATH</key><string>/opt/homebrew/bin:/usr/local/bin:/usr/bin:/bin</string></dict>
  <key>KeepAlive</key><true/>
  <key>ThrottleInterval</key><integer>5</integer>
  <key>StandardErrorPath</key><string>/tmp/dch-serve.log</string>
</dict>
</plist>
```

**Test only.** `DCH_SERVE_TEST_LOOPBACK=1` together with a loopback `--bind`
lets loopback peers past the address check, so the test suite can run the
server on 127.0.0.1 with a fake `tailscale`. The owner check still runs. It
logs a loud warning and is removed from the environment at startup, so
nothing `dch serve` starts inherits it; never set it on a real host.

**Log.** Session names and device ids come from the phone. Every log line
escapes control characters (C0, DEL, C1, bidi overrides, isolates and
marks, U+2028 and U+2029) as
`\xNN` or `\u{NNNN}`, and a session name containing one is refused.
A remote [X-ray view](#x-ray-view-dch---xray-n) on its Refs tab reads the screen
once a second: two log lines a second while it shows.

**Limits.** At most 64 connections, 16 per peer, and 4 live-list streams per
phone. A connection past the first two gets `busy` (see
[Refusals](#refusals)) and the close. A peer's live-list (`0x2e`) streams
are counted apart, at most 16, so its other 16 connections stay free for
attach and commands; a 17th `0x2e` gets `busy` and the close. A watching
connection only reads the list: kill and rename there get a `0x13`
(`watch connections cannot kill or rename`), as attach, create and control
verbs already did. A connection that is not attached or watching closes after 30 s
without a whole frame, and any connection closes when its output goes untaken
for 20 s (a control verb with a timeout: 20 s past that timeout). A peer
gone without a close (no answer to TCP keepalive) is closed in about 30 s. Control frames over 64 KiB, and any frame over the protocol's
256 MiB guard, close the connection. Sent frames are at most 8 MiB. A
control verb has its own cap and timeouts ([above](#control-verbs-ctl)).

The golden fixtures in `tests/remote-frames/` are Prosper's conformance set,
plus dch's own from 17 on for the control verbs; `tests/serve_test.py` runs
them.

## Remote hosts

dch is also the client: it lists and attaches to the sessions of your other
machines, the ones serving them over Prosper's remote frames on port 8771
(`dch serve` above, or Prosper's own server on a Mac), and runs dch's
control verbs there.

```sh
dch --ls --remote                 # local sessions, then host:name for remote ones
dch -a mybox:api                  # attach to session api on mybox
dch --host mybox -a api           # the same, for a name with a ':' in it
dch -l                            # the picker lists remote rows too
dch --ls-json --remote            # remote rows, each with a "host" field
dch --ls-json --remote --follow   # the same, again on each change (one line each)
dch --history --remote            # ended sessions here, then host:name (dch serve 1.41+)
dch --hosts mini,pi=100.64.1.2:8771 --ls --remote   # these hosts, not your tailnet
dch --read mybox:api              # a control verb on mybox (dch serve 1.41+)
dch --host mybox --send api -- make test
dch --cwd /srv/app --spawn mybox:build -- make   # needs dch serve --allow-create
dch --spawn mybox:fix --say-stdin --json claude < prompt.txt   # and a first prompt (dch serve 1.308.0+)
dch --say mybox:fix --say-stdin --json < note.txt   # a message, its text in no command line (dch serve 1.320.0+)
dch --revive mybox:fix --model opus --json       # ended there, resumed on another model (dch serve 1.320.0+)
dch --spawn mybox:build --group Ops -- make      # in mybox's group Ops (dch serve 1.202.0+)
dch --xray mybox:api --json       # X-ray a session on mybox (dch serve 1.55.0+)
dch --host mybox --xray api --json   # the same, never a local session named mybox:api
dch --host mybox --ls-json        # what --ls-json prints on mybox (dch serve 1.227.0+)
dch --host mybox --block list     # the blocks on mybox (dch serve 1.321.0+)
dch --block describe mybox:review-1   # one of them
```

**Which hosts.** `--hosts` (a comma-separated `[label=]host[:port]` list), else
the `remote_hosts` config key in the same form, else your tailnet: the peers
in `tailscale status --json` that are online, owned by the same Tailscale user
as this host (by numeric user id), and untagged, each at its 100.64.0.0/10
address and named by the first label of its MagicDNS name, and only while
tailscaled reports `BackendState` `Running` (a stopped tailscaled still lists
its peers, and off the tailnet 100.64.0.0/10 is any ISP's carrier-grade NAT).
A tagged peer is only reached when you list it. dch never dials anything
else. With no `tailscale` CLI and no peers, there are simply no remote rows.
`remote_hosts = off` or `DCH_NO_REMOTE=1` turns remote hosts off (`--hosts`
still works). `--host <h>` then reaches only a host named in that command's
`--hosts`; any other is `dch: <h> is not a known host (remote hosts are off:
...)`, exit 1.

**Listing.** `-ls`, `-lj` and `--ls-json` stay local, with no network and no
`tailscale` call, unless you add `--remote`: scripts and keep-awake checks run
`dch -ls` often. With `--remote` dch probes every host at once and takes at
most 300 ms in all, the `tailscale status` call and any name lookups
included, so a host that is down or hanging, or a slow resolver, never holds
it up. A host that does not answer in time shows the rows it last answered,
marked `[stale]`, for two minutes (a cache in dch's state dir). The picker
always shows remote rows, in Sessions with their host faint, only for hosts
that are candidates now, and re-probes in the background every 2 s; a stale
row is faint and says Stale. A host speaking a newer protocol major is
skipped, with a note on stderr. A host whose `dch serve` refuses us (a
`0x13` with a `code`, see [Refusals](#refusals)) is not down: `--ls` and
`--ls-json` say `dch: <host> refused: <message>` on stderr and show none of
its cached rows, and the picker drops them. A `busy` host is not a refusal:
it is treated like a host that is down, its cached rows shown `[stale]`.

**What a remote `--ls-json` row has.** `name`, `alias`, `host`, `state`,
`stale` and `cwd` always, `agent` when the host says it, and from 1.305.0
(#952) each of these its host sent, by the host's own names: `harness`,
`harness_source` (at most 31 bytes), `model`, `effort` (strings),
`activity`, `meta_epoch` (epoch seconds),
`agents`, `questions`, `schedules`, `shells` (counts: `shells` is a number
here, an array in a local row), `meta` (an object), `group`, `group_manual`
(a name or `null`), `block` (`null` or `{"type","title","beside"}`),
`claude_foreground` (`true` or `false`), `state_reason` (a string, its
first 200 characters, never `null`; #961) and from 1.311.0 `usage` (an
object, as a local row has it; #965). A key the host did not send is
absent, never `0`, `null` or `""`, and so is a value of another type, any
other string over 255 bytes or a `meta` over 32 KB. A `null`
`group` means in no group, a `null` `group_manual` set by pattern. The group
is the host's own answer: this machine's `group` lines are not matched
against remote sessions. Stale rows keep these keys. `dch serve` sends no
`harness` (it is the `alias` when there is none), `harness_source`, `model`,
`effort` or `activity`; Prosper does.

**The hosts and their groups.** `--with-hosts` (#954), only with `--ls-json
--remote`, with or without `--follow` (anything else is exit 2), makes each
output line one object: `{"sessions":[...],"hosts":[...]}`. `sessions` is the
array as it is without the flag; `hosts` has each remote host, by label, one
with no sessions too:

```json
{"host":"mini","addr":"100.64.1.2","stale":false,"groups":[{"id":"g1","name":"Ops","pattern":"^ops-","color":"#ff8800"}],"groups_updated":1700000000000}
```

- `addr` (from 1.307.0, #966) is the address dch dials for that host, with no
  user, port or brackets: a tailnet peer's 100.64.0.0/10 address, or the name or
  address as written in `--hosts` or `remote_hosts` (with either set, discovery
  does not run, so a label found both ways has the written one). A host that is
  down keeps it. `--follow` prints a line when only `addr` changes: a host that
  moved is dialled anew at once, and is `stale`, with the rows it last sent from
  the old address, until the new one answers.
- `stale` is `true` when the host did not answer this time: one that is down,
  that refused us or that speaks a newer protocol. A host you named is always
  listed; one from your tailnet once it has answered as a dch host.
- `groups` is in the host's order, `[]` when it has none, absent when the host
  did not say (`dch serve` does not) or its last answer is over two minutes
  old. `color` is absent when there is none. A group without a usable `id` or
  `name` is skipped, any other value that is not a string is left out, as is
  an `id`, `name` or `color` over 255 bytes or a `pattern` over 1024; at most
  16 groups. `groups_updated` is the host's own number, absent without one.
- The one-shot asks a host that lists `groups` with an empty (`{}`) `0x2f`
  after its list, inside the same 300 ms; without an answer in time the groups
  are the cached ones, or absent. `--follow` reads them off the watch stream,
  so its first line can come before them; a change of only the groups makes a
  line. A host that lists `groups` but no `watch` is asked with the `0x2f` at
  each poll instead; while it lists but leaves that unanswered, a running
  `--follow` keeps its last groups with no two-minute limit. dch never changes
  a host's groups.
- Any run that lists remote hosts without `--with-hosts` (the picker too)
  rewrites the cache without groups, so a host that is down then has no
  `groups` in a new process.

#### Following the list

`dch --ls-json --remote --follow` prints what `dch --ls-json --remote`
prints, as one line, and then the whole array again, one complete line and
flushed, each time anything in it changes: a session started, ended or
renamed, a `state`, a `stale` mark, a local row's `activity_epoch` (so a
local session that is printing makes one array per 2 s tick), a remote row's
`activity` (whole minutes from Prosper: a busy session there makes an array a
minute). An unchanged
list prints nothing, and arrays come at most one per 200 ms: changes faster
than that are folded into the next one. It
runs until SIGINT, SIGTERM or the reader closes the pipe, then exits 0
(a stdout closed from the start, `>&-`, exits 0 at once; one on
`/dev/null` keeps it running);
misuse (a name after it, another verb) is exit 2. SIGINT and SIGTERM stop
it even while its reader has stopped reading and the pipe is full; the line
it was writing then may be cut short, and nothing comes after it.

- *The first array* comes within the same 300 ms box as `--ls-json
  --remote`: a host that has not answered by then shows its cached rows,
  `"stale":true`, and the array after it is the one that has them fresh.
- *A host whose hello lists `watch`* (`dch serve` does) is held on one
  connection: after the list, a `0x2e`
  `{"device_id":"dch-<pid>"}`, and every `0x11` it pushes is a new look
  (the same list again is not, and its bytes are only compared, not
  parsed). Nothing is polled there; dch serve itself
  looks every 2 s, so a change there shows within about 2 s. Each follower
  holds that one connection to each such host; dch serve takes 16 of them
  from one machine, counted apart from its 16 other connections, so attach
  and commands there always find a slot. A 17th follower is refused the
  stream (`busy`) and polls that host every 2 s instead, its rows fresh.
- *Any other host* is probed again every 2 s, as the picker does, and the
  local rows are read again on the same tick.
- *A host that fails* (no answer within 2 s, or within `DCH_REMOTE_BOX_MS`
  when that is longer, a dropped link, a stream that
  says nothing for 35 s where the spec's heartbeat is 25 s, a frame that is
  over 1 MiB, not a list or a refusal) keeps its rows as `--ls-json
  --remote` would show them: `"stale":true` for two minutes after it last
  answered, then gone. It is dialled again 2 s later, doubling per failure
  up to 32 s. A refusal (a `0x13` with a `code`) is said on stderr once and
  shows none of its rows. Any other `0x13` on the stream (`busy`, or none
  with a code) ends only the stream: the host is polled every 2 s instead.
  One host never holds up another or the local rows.
- `dch --ls-json --follow`, without `--remote`, is the same stream of the
  local rows only: no host is dialled and no `tailscale` call is made.
- `--remote` lists hosts the same way here, so with discovery the
  `tailscale status` call runs once per 2 s tick, and a host that leaves
  the list leaves the array.

`DCH_REMOTE_EVERY_MS` (the 2 s tick) and `DCH_REMOTE_QUIET_MS` (the 35 s
silence) are for tests, `100`–`600000`.

**Remote history.** `dch --history --remote` and `dch --history --json
--remote` print the local records first, exactly as without `--remote`, then
each host's ended sessions, fetched as its own `dch --history --json` over
`dch serve`'s `ctl` op (the `0x30` argv is exactly `["--history","--json"]`).
- *Budget.* The same as `--ls --remote`: every host at once within 300 ms
  in all (`DCH_REMOTE_BOX_MS`), discovery included. A host that does not
  answer in time, or whose connection fails, shows the records it last sent,
  `[stale]` (`"stale":true`), for two minutes, from
  `.remote-history` beside the row cache. The picker reads only that cache;
  its background probe refreshes it once when the picker opens (the
  History tab's count), then every 10 s, not every 2 s, and only while the
  History tab shows, since each fetch runs a `dch` on the host and logs two
  lines there. It shows a host's records stale once they are 30 s old, so
  after a while on another tab they show stale until the fetch that
  switching to History starts lands.
- *Shape.* Text: `host:name (alias)  when  end  cwd  $ argv  [claude <name>
  <id>]  [pinned]  [record <file>]  [stale]`, every field escaped. JSON:
  each record as the host sent it, its C1, DEL and bidi controls written as
  `\u` escapes, plus `"host"` (its label) and `"stale"` last; a record that
  already holds a `"host"` or `"stale"` key, or has no `"name"`, is dropped,
  so a host cannot pass for another. So is one a strict JSON reader would
  reject (a lone surrogate `\u` escape, a number past a double's range,
  objects and arrays nested over 64 deep in it, keys not counted), and one
  that gives any key twice in one object (decoded, so `"a"` and `"\u0061"`
  are the same key), so text, the picker and JSON show the same records
  and a reader that refuses duplicate keys takes the document. At most 500 records and 2 MiB per host.
  Without `--remote` nothing is dialled and the output is unchanged.
- *An old or odd host.* One whose hello lacks `ctl` (before dch serve 1.41,
  or an older Prosper) gets one stderr line, `dch: <host>: does not support remote
  history (needs dch serve 1.41+)`, and no records; a refusal is `dch:
  <host> refused: <message>`, its cached records dropped; a reply that is
  not a JSON array or is too big, or a remote dch that failed, counts as a
  host that is down (its cached records, stale, if any). None of these
  change the exit status (0) or the local listing, and a hanging host costs
  at most the box.
- *The picker.* History sorts them among the local rows (above). `Enter`
  runs `dch --revive <file>.json --host <host>` there, which needs `dch
  serve --allow-create` on the host; without it the status line says `dch:
  <host>: does not support --revive (needs dch serve --allow-create)`.

**Attaching.** `dch -a host:name`, or Enter on a remote row in the picker,
attaches the way a local attach does: raw terminal, the detach key and its
double tap (to the picker) handled locally, the window size following yours.
Detaching closes the connection and nothing else; the remote session runs on.
`-a` only attaches, never creates: it checks the name is in the host's list
and sends the attach on that same connection. `--scrollback N` (or
`DCH_REPLAY_SCROLLBACK`) goes to the host as the `0x01`'s `"scrollback"` key
(see [dch serve](#dch-serve-prosper-remote-hosts)); a host that does not know
it attaches without scrollback. A host that refuses us
prints `dch: <host> refused: <message>` and exits 4; a `busy` one prints
`dch: <host>: says: <message>` and exits 1, like a host that is down. An exact local session name wins over `host:name`, and with remote hosts off
(`DCH_NO_REMOTE=1`, `remote_hosts = off`) the name stays local; `--host` is the
unambiguous form. A lost connection restores the terminal, says so, and exits
1. An attach another client took over (a newer attach to the same session,
the `0x13` `taken`) restores the terminal, prints
`dch: <host>: another client attached to this session` and exits 5.

`dch -a host:name` exit codes (#102), the same for `dch.exe`:

| Code | Means | Retry |
| --- | --- | --- |
| 0 | Detached, or the remote session ended. | - |
| 1 | The connection was lost, the host is down or `busy`, or another error (unknown host, no such session, no terminal). | A lost link or `busy`: yes. |
| 4 | Refused: the host's gate sent a coded `0x13` (see [Refusals](#refusals)). | No: it will refuse again. |
| 5 | Taken: another client attached to the session. | No: it would take the session back. |

**Control verbs.** The verbs in the [ctl table](#control-verbs-ctl) take
`host:name` too (`--ls-json` has no name, so only `--host`): such a name is
remote only when no local session or
History record has exactly that name and `host` is a known host (`--hosts`,
`remote_hosts`, or a cached remote row from `dch -ls --remote` or the
picker); never with remote hosts off (`DCH_NO_REMOTE=1`, `remote_hosts =
off`). Anything else stays local, so a local session named `proj:task`
(`dch -n proj:task`) can be spawned, revived, pinned and forgotten by name.
When such a name fails here while remote hosts are on, one more stderr line
names the host: `(<host> is not a known host; --host <host> to reach it)`;
the exit status is the local one. The line is printed when the verb returns
its failure; one that exits dch on the spot prints none. With remote hosts
off no such line comes, since `--host` could not reach the host either.
`--host <h>` is the unambiguous form, the one for a host only discovery
knows, and the only one for `--history`, which takes no name, and for `--group-rename`
and `--group-edit`, whose names are groups (`--block` has its [own rules](#blocks): `<h>:<id>`); a discovered
host passes the same whois check. Names on two hosts in one command are refused. dch runs the verb on
the host through its `dch serve` and writes its stdout and stderr as they
come, byte for byte: the output and the exit status are the remote dch's.
Anything off the table is refused here, before any connection (`dch: can't
run on a remote host: <why>`, exit 1). `--cwd <dir>` is `--spawn`'s start
directory: on the host for a remote spawn, here (it must exist) for a local
one; it goes with no other verb. `dch --xray host:name ... --json` goes the
same way (see [X-ray queries](#x-ray-queries---xray)), and so does `dch --host <h>
--xray <n> ...`; dch checks its values by its own rules before any
connection (exit 2).

`dch --host <h> --ls-json` prints what `dch --ls-json` prints on that host:
full rows, with `shells` and `subagents`, and no `host` field. It takes
nothing else but `--hosts`; another argument exits 2. `--host` never looks at
local names, in any of these forms.

| Code | Means |
| --- | --- |
| 0-3 | The remote dch's own exit status. 2 with `dch: <host>: <verb> stopped by the host (cap\|timeout)` on stderr: the host cut it short. |
| 1 | Also: the host refused the request (`dch: <host>: <why>`), an unknown host, or a request dch would not send. |
| 4 | Refused: the host's gate sent a coded `0x13` (`dch: <host> refused: <message>`). |
| 6 | The host lacks the op: `dch: <host>: does not support <verb> (needs dch serve 1.41+)`, or `(needs dch serve --allow-create)` for `--spawn` and `--revive`, or `(needs dch serve 1.55.0+)` for `--xray` when the hello lacks `xray`, or `(needs dch serve 1.227.0+)` for `--ls-json` (such a host refuses the request), or `dch: <host>: does not support --group (needs dch serve 1.202.0+)` for `--spawn --group` when the hello has `create` but not `create_group`, or `(needs dch serve 1.307.0+)` for `--restart`, `--group-set`, `--stop-shell` and `--view-agent` when it lacks `ctl-manage`, or `(needs dch serve 1.309.0+)` for `--read-file` when it lacks `ctl-files`, or `(needs dch serve 1.310.0+)` for `--tail` when it lacks `ctl-tail` and for `--put-file` when it lacks `ctl-put`, or `(needs dch serve 1.315.0+)` for `--tell` when it lacks `ctl-tell`, or `(needs dch serve 1.316.0+)` for `--interrupt` when it lacks `ctl-interrupt`, or `(needs dch serve 1.317.0+ --allow-create)` for `--list-dirs` when it lacks `ctl-dirs`, or `dch: <host>: does not support --xray --recent (needs dch serve 1.316.0+)` when it lacks `xray-recent`, or `dch: <host>: does not support --say --say-stdin (needs dch serve 1.320.0+)` when it lacks `ctl-say-stdin`, or `dch: <host>: does not support --revive --model and --effort (needs dch serve 1.320.0+)` when one of the two is there and it lacks `ctl-revive-model`, or `(needs a newer Prosper there, not dch serve)` for `--group-rename` and `--group-edit` when it lacks `ctl-groups`, or `dch: <host>: --restart is off there (needs dch serve --allow-create)`, or `dch: <host>: does not support --block <verb> (needs dch serve 1.321.0+)` when it lacks `ctl-block` (for `act`: `ctl-block-act`), or `dch: <host>: --block new is off there (needs dch serve --allow-create)`; nothing runs there. |
| 7 | Unreachable: `dch: <host>: unreachable: <why>` (down, `busy`, or the connection lost before the exit status). With `--say-stdin` a link lost after the text was sent ends like this too. The outcome is then unknown: the session may run, and the text may be in it. Do not send it again by itself; look at the host's `--ls-json` first. After `--put-file` the file may be there; a second try is harmless, it makes another one. After `--tell` the text may be told: send the same id and text again, it is told once. After `--interrupt` the Escape may have been written; a second try looks at the screen again first. After `--block` the JSON line's `code` says it: `not_delivered` or `unknown` (see [Blocks](#blocks)). |
| 128+N | The host's dch died of signal N: `dch: <host>: <verb> on the host ended by signal <N>`. |

`-a`'s codes are unchanged.

**An image onto a host's clipboard.** `dch --put-image <host> [--json] <
file` (#951) sends the image on stdin to the host named as in `host:name`; a
`:name` after it is ignored, the clipboard is the whole host's. dch reads
stdin to its end first, 32 MiB at most, then connects as a control verb does
(the same whois check). It sends only to a host whose hello lists
`paste_image`, or that is a Prosper, and exits 0 only once the host has
answered. dch does not check that the bytes are an image, and a Prosper
answers the same when they are not. A connection that takes no data for 30 s,
or no answer within 30 s of the last byte, is a lost one; a slow one that
still moves goes on, but one under about 20 KB/s may be taken for lost
(`DCH_REMOTE_PUT_MS`, for tests, replaces both, `100`–`600000`). Ctrl-C or SIGTERM closes the connection at once and dch dies
of the signal (128+N in a shell): the host never uses an image cut short, but
after the last byte is sent the image may already be on its clipboard, as it
may after an exit 7.

| Code | `code` in `--json` | Means |
| --- | --- | --- |
| 0 | | The host answered: done. |
| 1 | `error` | Bad usage (no `--json` line), an unknown host, nothing on stdin, a host with a newer protocol, or an error the host sent for the image without a refusal code. |
| 4 | `refused` | The host refused, with a code. |
| 6 | `unsupported` | The host takes no images; nothing is sent. |
| 7 | `unreachable` | The host could not be reached, sent an error without a refusal code before its hello, or the connection was lost before its answer. |
| 8 | `too_large` | Over 32 MiB; nothing is sent. |

With `--json` stdout is one line, `{"host":"<host>","ok":true}` or
`{"host":"<host>","ok":false,"code":"...","message":"..."}`; stderr says it
too. Nothing of the image, its size included, is printed or traced.

**Trust.** Before an attach to a host that discovery found, dch asks
`tailscale whois` about its address and goes on only when it is your own
Tailscale user's untagged machine; if whois fails, it does not connect. A
host you name in `--hosts` or `remote_hosts` is taken as given: no whois,
since it may be on a LAN or behind a name tailscale does not know. Every byte
from a peer is untrusted: frames and JSON fields are bounded, and every name
or message a peer sent is printed with its control characters escaped
(`\xNN`), in `--ls`, `-lj` and the picker; `--ls-json` writes C1 and bidi
controls, U+2028 and U+2029 as `\u` escapes, as all of dch's JSON does. Only the screen bytes of an attach go to the
terminal as they are, as a local session's do.

**Not yet.** No live list stream (the picker polls), no remote rename (`-rl`)
and no remote kill or create from the picker: the control verbs above are
the command-line form, and the picker's row actions stay local, but for
resuming a remote History row.

### Windows client

`dch.exe` is the client half alone, for Windows 10 or later: it lists and
attaches to the sessions of your other machines and hosts none (no pty, no
master, no `dch serve`). It is a plain Win32 console program, built with
mingw-w64 and linked statically, so it needs no Cygwin or MSYS2 runtime.
Each [release](https://github.com/ventsislav-georgiev/dch/releases) carries
`dch.exe` and `dch.exe.sha256`; check the download with
`certutil -hashfile dch.exe SHA256` or PowerShell `Get-FileHash dch.exe`.
Or build it:

```sh
scripts/build-windows.sh            # x86_64-w64-mingw32-gcc; CC=gcc in MSYS2's UCRT64
make windows-check                  # the same under -Werror, when that compiler is installed
```

```bat
dch                                 :: the picker: the remote rows, Enter attaches
dch -ls                             :: remote rows: on Windows -ls implies --remote
dch -lj
dch --ls-json
dch --hosts mini,pi=100.64.1.2:8771 -ls
dch -a mybox:api                    :: host:name is required, there are no local sessions
dch --host mybox -a api
dch --read mybox:api                :: a control verb, as on macOS and Linux
dch --host mybox --cwd /srv --spawn build -- make
```

The hosts, discovery and trust are the same as on macOS and Linux, including
`tailscale whois` before an attach to a discovered host, failing closed.
`tailscale.exe` is found on `PATH`, else in `C:\Program Files\Tailscale\`.
The config is `%APPDATA%\dch\config` (or `DCH_CONFIG`); the stale-rows cache
is in `%LOCALAPPDATA%\dch\`, which your profile's ACL already keeps private,
so there is no owner check like the POSIX one. `DCH_NO_REMOTE` and
`DCH_REMOTE_BOX_MS` work as documented; the box defaults to 1000 ms here,
not 300, because starting `tailscale.exe` costs more on Windows.

An attach puts the console in VT mode (Windows Terminal, or conhost on
Windows 10 or later), passes keys through raw, follows the window size, and
restores the console on every exit, Ctrl-C and Ctrl-Break included. Ctrl-\
detaches, and twice quickly switches to the picker, as on macOS and Linux
(`DCH_DOUBLE_TAP_MS`, `detach_key`). A lost
connection restores the console, says why, and exits 1; a refused or taken
one exits 4 or 5, as on macOS and Linux. The [control
verbs](#control-verbs-ctl) work as there, every name `host:name` (or
`--host`), with the same exit codes; `--host`, `--hosts` and `--cwd` go
before the verb. `--xray` works with `--json` only: no view, no `--requests`
and no `--answer`. `dch --host <h> --ls-json` works too.

`dch` alone is the picker, `dch -l`'s, with the remote rows only: arrows or
`j`/`k` move, Enter attaches, `q` or Esc quits; it redraws on a resize and
re-probes the hosts in the background. No History or group tab, no row
actions, no settings view.

Not yet on Windows: the kitty-keyboard form of the detach key.

## Native Claude and Codex messages

A dch session that runs `codex`, directly or through a wrapper such as `headroom wrap codex`, registers as a Claude native peer.
Its peer name is the Codex thread title when the thread has one, otherwise the `DCH_SESSION` name; dch re-reads the title every five seconds. Claude can find it with native
`ListAgents` and send with native `SendMessage`. No helper, app-server, remote
mode, or terminal injection is involved.

Codex can use the peer network from its shell tools:

```sh
dch --agent-list
dch --agent-list --json
dch --agent-send '<exact peer name>' 'message text'
```

Inside Codex, these commands authenticate to the session's persistent sidecar.
The sidecar performs the process-identity checks and peer lookup, so Codex's
sandbox does not need permission to run `ps`.

An inbound message identifies its authenticated sender and includes the reply
command before the untrusted content. `--agent-send` exits 0 once the frame is
written to the peer; Claude sends no receipt for a message it accepts. Refused,
ambiguous, and timed-out sends exit 1. A `<cross-session-message` or
`</cross-session-message` tag inside the content (any case) is altered with a
backslash after the `<`, so it cannot close or reopen the wrapper.

The peer stays absent until Codex writes its shell snapshot and dch can bind
the current session to exactly one snapshot UUID.
If `/new`, a nested Codex command, or inherited state produces more than one
matching UUID, dch refuses to guess. Start a fresh dch Codex session. Sessions
started by older dch versions lack the launch marker and cannot register.

Codex 0.167 and later run threads in a shared background app-server daemon
unless the TUI is started with `--no-daemon`. The daemon keeps the environment
of the session that started it, so its shell snapshots carry that session's
`DCH_SESSION` and launch marker for every TUI's threads. dch therefore starts
`codex …` and `headroom wrap codex …` with `--no-daemon` added after the
`codex` word, when that Codex's own `--help` lists the flag (a probe of about
20 ms at launch; a script launcher such as npm's `codex.js` is not probed). It
leaves the argv alone for a non-TUI subcommand (`exec`, `review`, `app-server`,
…), with `--remote`, and when you already passed `--no-daemon`. The recorded
argv keeps what you typed. Any other launch form gets no flag: if a Codex
process that is not under the session's own dch master (the daemon, parent
pid 1) carries the session's `DCH_SESSION` (and launch marker), the session
refuses to bind a peer, the picker and `--ls-json` show no Codex title for it,
inbound messages are refused, and `--agent-send` from it is refused. Once a
sidecar has seen such a daemon it keeps refusing for its lifetime. Start the
session again with `codex --no-daemon` to recover.

A native message is typed into the Codex composer through the session
master, as one bracketed paste followed by Enter, so a running turn steers it
in after the current tool call instead of waiting for the end of the turn.
dch types only while the screen shows the empty composer placeholder. While an
approval prompt, form, or pager is on screen the message waits up to ten
minutes; a draft in the composer or an unknown screen waits ten seconds. After
that, and always in a build without the terminal mirror, delivery falls back to
`codex queue`, which the TUI submits at the end of the current turn. If the
bound thread has no rollout yet, the queue path retains up to 16 messages in
FIFO order and retries every five seconds. This does not start a first turn in
an unused TUI. The bridge stays responsive to list and send requests while
messages wait. It never retries other queue failures or an uncertain subprocess
result.

Like Claude itself, the bridge sends no receipt for a message it accepts or
holds; Claude would render one as its own permission-mode approval notice. A
sender hears back only when a message is lost: `refused` (rejected outright)
or `dropped` (uncertain subprocess result, or pending work discarded by a
restart).

Held messages live in the sidecar's bounded memory. On an orderly restart or
shutdown, the old sidecar attempts `dropped` receipts within one shared cleanup
deadline before removing its socket. A crash, `SIGKILL`, or power loss is not
durable; there is no disk spool. Messages are limited to 16,384 bytes and wire
frames to 65,536 bytes. The bridge does not support attachments or broadcast
and is available in both builds.

## How it differs from upstream dtach

This fork (the `dch.c` entry point + small `attach.c` / `master.c` patches)
adds:

- Auto-named sessions (`<repo>-<branch>` or cwd basename), parsed natively
  from `.git/HEAD` — no `git` fork/exec.
- Static-TUI session picker for `-l` / `-k` / `-d` (no external dep like
  `gum` or `fzf`).
- Server/client split so the daemon survives the client closing.
- Per-client PID files for orphan reaping (PPID=1, no controlling TTY).
- Whole-buffer scan for the detach char and `VSUSP` — fixes upstream bug
  where bursty/pasted input could swallow the keypress.
- 16 KB replay buffer (upstream is 4 KB).
- Terminal restore on exit clears mouse-tracking / bracketed-paste /
  alt-screen state that inner apps (vim, fzf) leave on.
- An in-master terminal mirror (embedded libghostty-vt) plus an agent
  control protocol: `--spawn`, `--send`, `--run`, `--keys`, `--read`,
  `--wait`, `--ls-json` — drive and observe TUI sessions without attaching.
- Everything else in this README: state detection, the action picker, live
  `--restart`, history and `--revive`, Claude Code control (`--say`,
  `--stop`, auto-allow), native Claude/Codex peers and socket self-heal.

## License

GPLv2 (inherited from dtach). See `COPYING`.
