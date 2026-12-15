#!/bin/sh
# Stop the dch masters a killed or timed-out test run left behind (#917).
# The kit's stuckguard kills a hung test by its process tree but spares
# processes named dch*, and `dch --spawn` masters detach anyway, so nothing
# else ends them. The runners (tests/run.sh) export DCHTEST_OWNER=<runner pid>
# and run this at start and at exit. Not DCH_*: many tests strip every DCH_*
# variable before they spawn.
#
# A master (`<exe> --master-of <sock> -- ...`) is stopped, by pid with
# SIGTERM, only when all of these hold:
#  - its exe is not under /Applications (Prosper's dch);
#  - its socket is under /tmp, /private/tmp or /var/folders and not in a
#    /tmp/dch-* dir (the user's live socket dir);
#  - DCHTEST_OWNER in its environment names a dead pid, or it has no
#    DCHTEST_OWNER, its socket is under a dchv* dir and it is older than
#    DCH_SWEEP_AGE seconds (default 7200).
# DCH_SWEEP_UNDER=<dir>: only sockets under it (the tests use it).
# DCH_SWEEP_DRY=1: print what would be stopped, stop nothing.
# Prints "<pid> <socket>" per master; never another field of anything.
age=${DCH_SWEEP_AGE:-7200}
case $age in ''|*[!0-9]*) age=7200 ;; esac
under=${DCH_SWEEP_UNDER:-}
# environment of pid $1, one variable per line (own processes only)
penv(){
    if [ -r "/proc/$1/environ" ]; then tr '\0' '\n' <"/proc/$1/environ"
    else ps -wwE -o command= -p "$1" 2>/dev/null | tr ' ' '\n'; fi
}
# etime [[dd-]hh:]mm:ss to seconds
secs(){ printf '%s\n' "$1" | awk '{ d = 0; t = $0; i = index(t, "-")
    if (i) { d = substr(t, 1, i - 1); t = substr(t, i + 1) }
    n = split(t, a, ":"); s = 0; for (k = 1; k <= n; k++) s = s * 60 + a[k]
    print d * 86400 + s }'; }
ps -A -ww -o pid= -o etime= -o command= 2>/dev/null | while read -r pid et cmd; do
    case $cmd in *' --master-of '*' -- '*) ;; *) continue ;; esac
    exe=${cmd%% --master-of *} rest=${cmd#* --master-of }
    sock=${rest%% -- *}
    case $exe in /Applications/*|*/Prosper.app/*) continue ;; esac
    case $sock in /tmp/dch-*|/private/tmp/dch-*) continue ;; esac
    case $sock in /tmp/?*|/private/tmp/?*|/var/folders/?*|/private/var/folders/?*) ;; *) continue ;; esac
    if [ -n "$under" ]; then case $sock in "$under"/?*) ;; *) continue ;; esac; fi
    own=$(penv "$pid" | sed -n 's/^DCHTEST_OWNER=//p' | head -1)
    if [ -n "$own" ]; then
        ps -p "$own" >/dev/null 2>&1 && continue
    else
        case $sock in */dchv*/*) ;; *) continue ;; esac
        [ "$(secs "$et")" -ge "$age" ] || continue
    fi
    printf '%s %s\n' "$pid" "$sock"
    [ "${DCH_SWEEP_DRY:-}" = 1 ] && continue
    # the pid still runs the same command line: not reused since ps
    [ "$(ps -ww -o command= -p "$pid" 2>/dev/null)" = "$cmd" ] && kill "$pid" 2>/dev/null
done
exit 0
