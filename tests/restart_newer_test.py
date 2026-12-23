#!/usr/bin/env python3
"""`--restart` never moves a master DOWN to an older dch (#857).

A master's version is its `<sock>.ver` sidecar, so faking one: write a newer
(or equal, or older) version there and run the verb. Newer: --all skips it
(skipped/newer), a named --restart refuses it (failed/newer, exit 1), the
sidecar and the master stay as they were; -f moves it. Equal: still `current`.
Older: restarted.

Run:  python3 tests/restart_newer_test.py       (uses ./dch)
"""
import isolate  # noqa: F401  first (#930)
import json, os, subprocess, sys

HERE = os.path.dirname(os.path.abspath(__file__))
DCH = os.environ.get("DCH", os.path.join(HERE, "..", "dch"))
SESS = "restartnewer-%d" % os.getpid()
SESS2 = SESS + "b"
fails = 0


def check(what, ok):
    global fails
    print(("ok   " if ok else "FAIL ") + what)
    fails += not ok


def run(*a):
    return subprocess.run([DCH] + list(a), capture_output=True, text=True)


def sock():
    d = os.environ.get("DCH_SOCKET_DIR")
    if not d:
        xdg = os.environ.get("XDG_RUNTIME_DIR")
        d = ("%s/dch-%d" % (xdg, os.getuid()) if xdg
             else "/tmp/dch-%d" % os.getuid())
    return os.path.join(d, SESS + ".sock")


def stamp(v):
    with open(sock() + ".ver", "w") as f:
        f.write(v + "\n")


def stamped():
    with open(sock() + ".ver") as f:
        return f.read().strip()


def mine(r):
    """the master pass's line for SESS"""
    for l in r.stdout.splitlines():
        try:
            j = json.loads(l)
        except ValueError:
            continue
        if j.get("name") == SESS and j.get("phase") == "master":
            return j
    return {}


def pid():
    for s in json.loads(run("--ls-json").stdout):
        if s.get("name") == SESS:
            return s.get("pid")


def main():
    if not os.access(DCH, os.X_OK):
        print("FAIL: dch not executable at", DCH)
        return 1
    cur = run("--version").stdout.split()[-1]
    maj, mnr, _ = (cur.split(".") + ["0", "0"])[:3]
    newer = "%s.%d.0" % (maj, int(mnr) + 1)
    older = "%s.%d.9" % (maj, max(int(mnr) - 1, 0))
    if run("--spawn", SESS, "sh").returncode != 0:
        print("FAIL: could not spawn the session")
        return 1
    try:
        p0 = pid()
        # numeric, not lexical: 1.99.3 is older than 1.266.0
        stamp("%s.99.3" % maj)
        r = run("--restart", "--all", "--json")
        j = mine(r)
        check("an older master is restarted by --all (%r)" % j, j.get("result") == "ok")
        check("... and re-stamped with this version", stamped() == cur)

        stamp(cur)
        j = mine(run("--restart", "--all", "--json"))
        check("an equal version is still current (%r)" % j,
              j.get("result") == "skipped" and j.get("reason") == "current")

        stamp(newer)
        p1 = pid()
        r = run("--restart", "--all", "--json")
        j = mine(r)
        check("--all skips a newer master (%r)" % j,
              j.get("result") == "skipped" and j.get("reason") == "newer"
              and newer in j.get("detail", "") and cur in j.get("detail", ""))
        check("... the master was not touched", stamped() == newer and pid() == p1)

        r = run("--restart", "--all")
        check("text --all: stdout silent, stderr says newer (%r %r)" % (r.stdout, r.stderr),
              "newer" in r.stderr and SESS not in r.stdout)
        check("text --all: the summary does not claim all current (%r)" % r.stdout,
              "already on" not in r.stdout)

        # mixed: a second session on an older master is restarted, SESS is
        # skipped as newer: the summary counts the skipped ones
        run("--spawn", SESS2, "sh")
        sock2 = sock().replace(SESS, SESS2)
        with open(sock2 + ".ver", "w") as f:
            f.write(older + "\n")
        r = run("--restart", "--all")
        line = "skipped: 1 session on a newer dch; -f moves them down"
        check("mixed text --all: summary line on stdout (%r)" % r.stdout,
              line in r.stdout.splitlines())
        check("... the older one was restarted, the newer left (%r)" % r.stdout,
              SESS2 in r.stdout and stamped() == newer)
        r = run("--restart", "--all", "--json")
        check("mixed json: no summary line, only objects",
              all(l.startswith("{") for l in r.stdout.splitlines() if l))

        r = run("--restart", SESS, "--json")
        j = mine(r)
        check("--restart <name> refuses a newer master (%r, rc %d)" % (j, r.returncode),
              j.get("result") == "failed" and j.get("reason") == "newer"
              and r.returncode == 1)
        check("... nothing re-execed", stamped() == newer)

        r = run("--restart", "--all", "--include-agents", "--json")
        check("--include-agents leaves it alone too",
              stamped() == newer and not any(
                  json.loads(l).get("name") == SESS and json.loads(l).get("phase") != "master"
                  for l in r.stdout.splitlines() if l.startswith("{")))

        r = run("--restart", SESS, "-f", "--json")
        check("-f moves a newer master down (%r)" % mine(r),
              mine(r).get("result") == "ok" and stamped() == cur)

        stamp(older)
        j = mine(run("--restart", SESS, "--json"))
        check("an older master is restarted by name (%r)" % j, j.get("result") == "ok")
    finally:
        run("-k", SESS)
        run("-k", SESS2)
    print("FAIL" if fails else "PASS: --restart never moves a master down.")
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
