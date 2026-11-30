"""run.sh's retry self-check: a flaky test and a broken one (#791).

DCH_RETRY_ONCE=<path>: fails the first run (makes <path>), passes the next.
DCH_RETRY_ALWAYS=1: fails every run. Without either: passes at once.
"""
import os, sys

once = os.environ.get("DCH_RETRY_ONCE")
if os.environ.get("DCH_RETRY_ALWAYS"):
    print("retry_fake: fails every run")
    sys.exit(1)
if once and not os.path.exists(once):
    open(once, "w").close()
    print("retry_fake: first run fails")
    sys.exit(1)
