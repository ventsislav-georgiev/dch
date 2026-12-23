"""At most N agents restart at once, second half (#928): see restart_slots_lib.py
for what the two files cover between them (split for run time).

Run:  python3 tests/restart_slots_more_test.py        (uses ./dch)
"""
import isolate  # noqa: F401  first (#930)
import sys
from restart_slots_lib import main

if __name__ == "__main__":
    sys.exit(main(more=True))
