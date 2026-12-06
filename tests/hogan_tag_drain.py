#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Wait for the mixed driver's obsolete memberships to drain after it stops.

The disk-tag driver gives each object exactly two distinct tags. Once fetches,
expiry messages and queued writes finish, two times (saved objects minus live
objects) is the number of memberships cleanup must have removed.
"""
import subprocess
import sys
import time


def main():
    name, seconds = sys.argv[1], float(sys.argv[2])
    start = time.monotonic()
    time.sleep(1)
    fields = ["HOGAN.hogan.c_tag_save", "HOGAN.hogan.g_objects",
              "HOGAN.hogan.c_tag_cleanup_delete", "HOGAN.hogan.g_queue_items",
              "MAIN.exp_mailed", "MAIN.exp_received"]
    args = ["vinylstat", "-n", name, "-1"]
    for field in fields:
        args += ["-f", field]
    while True:
        output = subprocess.check_output(args, text=True)
        values = {parts[0]: int(parts[1]) for line in output.splitlines()
                  if len(parts := line.split()) >= 2 and parts[0] in fields}
        saved, live, deleted, queued, mailed, received = (
            values.get(field, 0) for field in fields)
        target = max(0, 2 * (saved - live))
        backlog = max(0, target - deleted)
        elapsed = time.monotonic() - start
        print("cleanup_drain elapsed_s=%.2f target=%d deleted=%d backlog=%d "
              "queued=%d expiry_pending=%d" %
              (elapsed, target, deleted, backlog, queued, mailed - received),
              flush=True)
        if len(values) != len(fields):
            raise RuntimeError("required tag cleanup counters are missing")
        if queued == 0 and mailed == received and backlog == 0:
            return 0
        if elapsed >= seconds:
            return 1
        time.sleep(1)


if __name__ == "__main__":
    sys.exit(main())
