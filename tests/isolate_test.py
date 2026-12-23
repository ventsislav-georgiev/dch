"""tests/isolate.py: no test can reach the user's own sessions (#930).

What environment it gives for one with no XDG_RUNTIME_DIR, one a live session
left and one a runner made; its folder and a session left in it go at exit;
--check names a test file without the import. The cases with a live or a
default folder only compute the environment: nothing is started on them.

Run:  python3 tests/isolate_test.py        (uses ./dch)
"""
import isolate
import os, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
DCH = os.path.abspath(os.environ.get("DCH", os.path.join(HERE, "..", "dch")))
fails = 0


def check(what, ok, extra=""):
    global fails
    print(("ok   " if ok else "FAIL ") + what + ("" if ok else " %r" % (extra,)))
    fails += not ok


def show(env):
    """isolate.py --show under env: ({name: new value}, {dropped names})"""
    out = subprocess.run([sys.executable, os.path.join(HERE, "isolate.py"),
                          "--show"], env=env, text=True, capture_output=True,
                         timeout=30).stdout.splitlines()
    return (dict(l.split("=", 1) for l in out if "=" in l),
            {l[1:] for l in out if l.startswith("-")})


def main():
    tmp = os.path.realpath(tempfile.mkdtemp(prefix="iso"))
    base = {"PATH": os.environ["PATH"]}
    folders = ("XDG_RUNTIME_DIR", "XDG_STATE_HOME", "HOME", "DCH_CONFIG",
               "TMPDIR", "DCH_TEST_TMP")

    def fresh(new):
        return all(new.get(k, "").startswith("/tmp/dchi.") for k in folders) \
            and new.get("DCH_NO_REMOTE") == "1"

    # --- a user's shell, an agent's session ---
    new, gone = show(dict(base, HOME="/home/u"))
    check("no XDG_RUNTIME_DIR: a folder of its own", fresh(new), new)
    live = dict(base, HOME="/home/u", XDG_RUNTIME_DIR=tmp, DCH_SESSION="s",
                DCH_SOCKET_DIR=tmp + "/d", DCH_NATIVE_BRIDGE_ID="1",
                CLAUDECODE="1", CLAUDE_CONFIG_DIR="/home/u/.c",
                CODEX_HOME="/home/u/.x", XDG_CONFIG_HOME="/home/u/.config",
                XDG_CACHE_HOME="/home/u/.cache", MallocStackLogging="1",
                DCH_CONFIG="/home/u/c", XDG_STATE_HOME="/home/u/s",
                DCH_TEST_NO_BUDGET="1", DCH_TEST_TMP=tmp)
    new, gone = show(live)
    check("a live session's: a folder of its own", fresh(new), new)
    check("...its DCH_*, CLAUDE*, CODEX*, XDG_CONFIG_HOME are dropped",
          gone == {"DCH_SESSION", "DCH_SOCKET_DIR", "DCH_NATIVE_BRIDGE_ID",
                   "CLAUDECODE", "CLAUDE_CONFIG_DIR", "CODEX_HOME",
                   "XDG_CONFIG_HOME", "XDG_CACHE_HOME", "MallocStackLogging"},
          gone)

    # --- a runner's folder is kept, and only a runner's ---
    run = dict(base, XDG_RUNTIME_DIR=tmp, HOME=tmp + "/home",
               XDG_STATE_HOME=tmp + "/state", DCH_CONFIG=tmp + "/config",
               DCHTEST_OWNER=str(os.getpid()), DCH_TEST_TMP="/tmp/t",
               DCH_MAXRSS="/m")
    new, gone = show(run)
    check("a runner's: kept as it is", not new and not gone, (new, gone))
    new, gone = show(dict(run, DCH_SOCKET_DIR="/tmp/d"))
    check("...but a DCH_SOCKET_DIR is dropped",
          not new and gone == {"DCH_SOCKET_DIR"}, (new, gone))
    rt = "/run/user/%d" % os.getuid()
    dead = subprocess.Popen(["true"])
    dead.wait()
    for what, env in (
            ("no DCHTEST_OWNER", {k: v for k, v in run.items()
                                  if k != "DCHTEST_OWNER"}),
            ("a DCHTEST_OWNER that is no pid", dict(run, DCHTEST_OWNER="x")),
            ("a dead DCHTEST_OWNER", dict(run, DCHTEST_OWNER=str(dead.pid))),
            ("a DCH_SESSION", dict(run, DCH_SESSION="s")),
            ("HOME outside it", dict(run, HOME="/home/u")),
            ("the records outside it", dict(run, XDG_STATE_HOME="/home/u/s")),
            ("the config outside it", dict(run, DCH_CONFIG="/home/u/c")),
            ("no config", {k: v for k, v in run.items() if k != "DCH_CONFIG"}),
            ("/run/user/<uid>, the default elsewhere", dict(
                run, XDG_RUNTIME_DIR=rt, HOME=rt + "/h",
                XDG_STATE_HOME=rt + "/s", DCH_CONFIG=rt + "/c")),
            ("/tmp, whose dch-<uid> is the default", dict(
                run, XDG_RUNTIME_DIR="/tmp", HOME="/tmp/h",
                XDG_STATE_HOME="/tmp/s", DCH_CONFIG="/tmp/c"))):
        new, _ = show(env)
        check("a runner's mark, but %s: a folder of its own" % what,
              fresh(new), new)

    # --- the folder's life ---
    code = ("import isolate, os, subprocess, sys\n"
            "p = os.fork()\n"
            "if not p: sys.exit(0)\n"       # runs atexit in the child
            "os.waitpid(p, 0)\n"
            "r = subprocess.run([%r, '--spawn', 'left', 'sleep', '60'],\n"
            "                   stdout=subprocess.DEVNULL)\n"
            "t = os.environ['XDG_RUNTIME_DIR']\n"
            "print(t, r.returncode, os.path.exists("
            "t + '/dch-%%d/left.sock' %% os.getuid()))\n"
            "os.chdir('/')\n" % DCH)      # DCH is relative (XI132)
    env = dict(live, PYTHONPATH=HERE, DCH="./" + os.path.basename(DCH))
    r = subprocess.run([sys.executable, "-c", code], env=env, text=True,
                       cwd=os.path.dirname(DCH), capture_output=True,
                       timeout=60)
    top, rc, there = (r.stdout.split() + ["", "", ""])[:3]
    check("a session starts in the folder, which a forked child leaves alone",
          top.startswith("/tmp/dchi.") and (rc, there) == ("0", "True"),
          (r.stdout, r.stderr))
    ps = subprocess.run(["ps", "-axww", "-o", "args="], text=True,
                        errors="replace", capture_output=True).stdout
    check("at exit the session left in it ends", top and
          "--master-of %s/" % top not in ps)
    check("...and the folder goes", top and not os.path.exists(top))
    check("...the live session's folder has nothing new",
          os.listdir(tmp) == [], os.listdir(tmp))

    # --- --check ---
    def lint(name, text):
        d = tempfile.mkdtemp(prefix="isoc")
        with open(os.path.join(d, name), "w") as f:
            f.write(text)
        r = subprocess.run([sys.executable, os.path.join(HERE, "isolate.py"),
                            "--check", d], text=True, capture_output=True,
                           timeout=30)
        return r.returncode, r.stdout.split(":")[0]

    check("--check: the import first, after the docstring, passes",
          lint("a_test.py", '"""d"""\nimport isolate\nimport os\n')[0] == 0)
    for what, text in (("no import", "import os\n"), ("an empty file", ""),
                       ("the import second", "import os\nimport isolate\n"),
                       ("the import only in the docstring",
                        '"""\nimport isolate\n"""\nimport os\n')):
        check("--check: %s fails, by name" % what,
              lint("a_test.py", text) == (1, "a_test.py"))
    check("--check: a helper that is not exempt fails",
          lint("x_lib.py", "import os\n") == (1, "x_lib.py"))
    check("--check: an exempt fake passes",
          lint("fake_claude.py", "import os\n")[0] == 0)
    check("no *_test.py is exempt",
          not [f for f in isolate.EXEMPT if f.endswith("_test.py")])
    if fails:
        sys.exit(1)
    print("PASS")


if __name__ == "__main__":
    main()
