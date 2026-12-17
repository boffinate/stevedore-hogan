#!/usr/bin/env python3
# Copies vinyld's output to the container log and appends each line, with
# the wall time it arrived, to the file named by the argument, so run.py can
# read the cache's log lines and their times while the cache runs.
import sys, time

with open(sys.argv[1], 'ab', buffering=0) as out:
    for line in iter(sys.stdin.buffer.readline, b''):
        out.write(b'%.6f ' % time.time() + line)
        sys.stdout.buffer.write(line)
        sys.stdout.buffer.flush()
