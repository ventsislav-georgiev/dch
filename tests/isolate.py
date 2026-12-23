"""Keeps a test away from the user's own dch sessions, however it is run (#930).

Every test does `import isolate` before anything else. The import gives this
process, and so all it starts, a private folder under /tmp: the socket folder,
the session records, HOME, the config and the temp dirs are in it. It drops
what an agent session leaves in the environment (DCH_SOCKET_DIR, DCH_SESSION,
the other DCH_*, CLAUDE*, CODEX*, ...) but the names in KEEP. At exit the
sessions still listening in the folder are ended and the folder is removed.

A folder a runner made (tests/run.sh) is kept, not replaced: see given().

A test that sets its own XDG_RUNTIME_DIR, HOME and so on after the import
still does. XDG_CONFIG_HOME and XDG_CACHE_HOME are dropped, not set: they
would win over the HOME such a test sets.

    python3 tests/isolate.py --show    the environment a test would get here;
                                       makes and starts nothing
    python3 tests/isolate.py --drop    the names to unset, for run.sh
    python3 tests/isolate.py --check [<dir>]
                                       every tests/*.py has the import; run.sh
"""
import ast, atexit, os, re, shutil, stat, subprocess, sys, tempfile, time

HERE = os.path.dirname(os.path.abspath(__file__))

# DCH_* that a runner, or a person at the command line, passes on purpose
KEEP = frozenset("""
    DCH_CONFIG DCH_LOGIN_ENV DCH_NO_REMOTE DCH_NO_GITHUB DCH_PERF_MS
    DCH_MAXRSS DCH_TEST_TMP DCH_TEST_NO_BUDGET DCH_TEST_JOBS DCH_TEST_TIMEOUT
    DCH_TEST_TIMES DCH_WD_PIDS DCH_RETRY_ONCE DCH_RETRY_ALWAYS
    DCH_REMOTE_BOX_MS DCH_PERF_SLACK DCH_WARM_TIME DCH_HOST DCH_OLD
    DCH_OLD_MASTER DCH_SWEEP_AGE DCH_SWEEP_DRY DCH_SWEEP_UNDER""".split())
DROP = re.compile(r"(DCH_|CLAUDE|CODEX|MallocStack)\w*\Z|(XDG_CONFIG_HOME|"
                  r"XDG_CACHE_HOME|MCP_CONNECTION_NONBLOCKING|FORCE_HYPERLINK|"
                  r"LC_TERMINAL)\Z")

# tests/*.py without the import; no *_test.py may be here
EXEMPT = {
    "isolate.py": "this module",
    "attach_tui.py": "runs inside a test's session",
    "redraw_tui.py": "runs inside a test's session",
    "fake_claude.py": "runs inside a test's session",
    "fake_codex_tui.py": "runs inside a test's session",
    "retry_fake.py": "starts nothing",
    "claude_tasks_contract.py": "reads the installed Claude Code, no dch",
    "xray_ring.py": "a library; by hand it reads the ring of a named session",
}


def dropped(env):
    return sorted(k for k in env if DROP.match(k) and k not in KEEP)


def alive(pid):
    if os.name == "nt":     # os.kill(pid, 0) is a Ctrl-C there
        return True
    try:
        os.kill(pid, 0)
    except PermissionError:
        return True
    except (OSError, OverflowError):
        return False
    return True


def given(env):
    """Is env's folder a test runner's? All of: DCHTEST_OWNER, the runner's
    mark, names a live process; no DCH_SESSION, which every live session has;
    XDG_RUNTIME_DIR is no system default; and HOME, the records and the config
    are inside it, as no user's are."""
    top, own = env.get("XDG_RUNTIME_DIR"), env.get("DCHTEST_OWNER", "")
    if not top or env.get("DCH_SESSION") or not re.match(r"[1-9]\d*\Z", own) \
            or not alive(int(own)):
        return False
    top = os.path.realpath(top)
    uid = os.getuid() if hasattr(os, "getuid") else 0
    if top in [os.path.realpath(p) for p in (
            "/", "/tmp", "/run/user/%d" % uid, "/var/run/user/%d" % uid)]:
        return False
    return all(env.get(k) and os.path.realpath(env[k]).startswith(top + os.sep)
               for k in ("HOME", "XDG_STATE_HOME", "DCH_CONFIG"))


def private(env, top):
    """env for a test whose folder is top (None: the runner's, in env)"""
    gone = dropped(env)
    env = {k: v for k, v in env.items() if k not in gone}
    if top is None:
        return env
    env.update(XDG_RUNTIME_DIR=top, XDG_STATE_HOME=os.path.join(top, "state"),
               HOME=os.path.join(top, "home"),
               DCH_CONFIG=os.path.join(top, "config"), DCH_NO_REMOTE="1",
               DCH_NO_GITHUB="1", DCH_LOGIN_ENV="0", DCH_PERF_MS="3600000",
               DCHTEST_OWNER=str(os.getpid()))  # tests/sweep.sh
    if os.name != "nt":
        env.update(DCH_TEST_TMP=os.path.join(top, "t"),
                   TMPDIR=os.path.join(top, "t"))
    return env


def remove(top, pid, dch):
    """End the sessions left in top, by name, then remove it."""
    if os.getpid() != pid:      # a forked child of the test
        return
    for d, _, files in os.walk(top):
        for f in files:
            try:
                if not f.endswith(".sock") or not stat.S_ISSOCK(
                        os.lstat(os.path.join(d, f)).st_mode):
                    continue
                subprocess.run([dch, "-k", "--", f[:-5]],
                               env=dict(os.environ, DCH_SOCKET_DIR=d),
                               stdin=subprocess.DEVNULL, timeout=10,
                               stdout=subprocess.DEVNULL,
                               stderr=subprocess.DEVNULL)
            except (OSError, subprocess.SubprocessError):
                pass
    # an ending master may still write its record: retry for up to 2 s
    for _ in range(10):
        shutil.rmtree(top, ignore_errors=True)
        if not os.path.lexists(top):
            break
        time.sleep(0.2)


def apply():
    top = None
    if not given(os.environ):
        # /tmp, not TMPDIR: a socket path has 104 bytes on macOS
        top = tempfile.mkdtemp(prefix="dchi.",
                               dir=None if os.name == "nt" else "/tmp")
        # now: the test may change its folder, and DCH may be relative
        atexit.register(remove, top, os.getpid(), os.path.abspath(
            os.environ.get("DCH") or os.path.join(HERE, "..", "dch")))
        for d in ("home", "state", "t"):
            os.mkdir(os.path.join(top, d))
    new = private(dict(os.environ), top)
    for k in [k for k in os.environ if k not in new]:
        del os.environ[k]
    os.environ.update(new)


def check(d):
    """The tests/*.py in d whose first statement is not `import isolate`."""
    bad = []
    for f in sorted(os.listdir(d)):
        if not f.endswith(".py") or (f in EXEMPT and
                                     not f.endswith("_test.py")):
            continue
        with open(os.path.join(d, f), encoding="utf-8") as fh:
            body = ast.parse(fh.read(), f).body
        if body and isinstance(body[0], ast.Expr) and isinstance(
                body[0].value, ast.Constant):
            body = body[1:]     # the docstring
        if not (body and isinstance(body[0], ast.Import) and
                body[0].names[0].name == "isolate"):
            bad.append(f)
    return bad


if __name__ != "__main__":
    apply()
elif sys.argv[1:] == ["--show"]:
    e = dict(os.environ)
    new = private(e, None if given(e) else "/tmp/dchi.XXXXXXXX")
    for k in sorted(set(e) | set(new)):
        if k not in new:
            print("-" + k)
        elif new[k] != e.get(k):
            print("%s=%s" % (k, new[k]))
elif sys.argv[1:] == ["--drop"]:
    print(" ".join(dropped(os.environ)))
elif sys.argv[1:2] == ["--check"] and len(sys.argv) < 4:
    missing = check(sys.argv[2] if len(sys.argv) > 2 else HERE)
    for f in missing:
        print("%s: its first statement must be `import isolate` "
              "(tests/isolate.py says why)" % f)
    sys.exit(1 if missing else 0)
else:
    sys.exit(__doc__)
