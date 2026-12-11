#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Hit checks on tagged objects while bursts of purges rebuild the purge
history table larger and walker passes rebuild it smaller.

Usage: hogan_walk_map_churn.py HOST PORT NAME SECONDS

For SECONDS, four readers fetch /o0../o39 at random; /o<n> carries tag
t<n % 10> (set by the VCL), and every response carries its object's ID in
X-Hogan-ID. One purger purges t0..t9 in turn, each time first fetching a
new untagged probe object: the probe's ID was drawn before the purge's
generation, so an object with that tag served to a request that began
after the purge was acknowledged must have a higher ID. Three more purgers
send bursts of 40 purges of tags no object carries, which make the table
grow; the store's passes retire them and shrink it again.

Then, with the load stopped, waits up to 30 s for the passes to retire all
but the newest entry. Prints a summary and exits 1 on any error, any
response that breaks the rule above, or a history that did not settle.
"""

import bisect
import http.client
import random
import subprocess
import sys
import threading
import time

READERS = 4
OBJECTS = 40
TAGS = 10
BURSTS = 3
BURST = 40


def stats(name, fields):
    args = ["vinylstat", "-n", name, "-1"]
    for f in fields:
        args += ["-f", "HOGAN.hogan." + f]
    out = subprocess.run(args, capture_output=True, text=True).stdout
    v = {}
    for line in out.splitlines():
        p = line.split()
        if len(p) >= 2:
            v[p[0].split(".")[-1]] = int(p[1])
    return v


def main():
    host, port, name = sys.argv[1], int(sys.argv[2]), sys.argv[3]
    secs = float(sys.argv[4])
    stop = time.monotonic() + secs
    errors = []
    reads = []
    # purges[k]: (ack time, probe ID) for tag t<k>, in order.
    purges = [[] for _ in range(TAGS)]
    counts = {"get": 0, "purge": 0}
    lock = threading.Lock()

    def request(conn, path):
        conn.request("GET", path, headers={"Host": "127.0.0.1"})
        r = conn.getresponse()
        r.read()
        return r

    def reader(seed):
        rng = random.Random(seed)
        c = http.client.HTTPConnection(host, port, timeout=60)
        while time.monotonic() < stop:
            n = rng.randrange(OBJECTS)
            t0 = time.monotonic()
            r = request(c, "/o%d" % n)
            oid = r.getheader("X-Hogan-ID")
            with lock:
                counts["get"] += 1
                if r.status != 200 or oid is None:
                    errors.append("/o%d: status %d, ID %s" %
                                  (n, r.status, oid))
                else:
                    reads.append((t0, n, int(oid)))

    def tag_purger():
        c = http.client.HTTPConnection(host, port, timeout=60)
        i = 0
        while time.monotonic() < stop:
            r = request(c, "/p%d" % i)
            oid = r.getheader("X-Hogan-ID")
            if r.status != 200 or oid is None:
                with lock:
                    errors.append("probe /p%d: status %d" % (i, r.status))
                return
            k = i % TAGS
            r = request(c, "/purge/t%d" % k)
            ack = time.monotonic()
            with lock:
                counts["purge"] += 1
                if r.status != 200:
                    errors.append("purge t%d: status %d" % (k, r.status))
                else:
                    purges[k].append((ack, int(oid)))
            i += 1
            time.sleep(0.05)

    def burst_purger(k):
        c = http.client.HTTPConnection(host, port, timeout=60)
        b = 0
        while time.monotonic() < stop:
            for i in range(BURST):
                r = request(c, "/purge/u%d_%d_%d" % (k, b, i))
                with lock:
                    counts["purge"] += 1
                    if r.status != 200:
                        errors.append("purge u: status %d" % r.status)
            b += 1
            time.sleep(0.3)

    th = [threading.Thread(target=reader, args=(i,)) for i in range(READERS)]
    th.append(threading.Thread(target=tag_purger))
    th += [threading.Thread(target=burst_purger, args=(k,))
           for k in range(BURSTS)]
    for t in th:
        t.start()
    for t in th:
        t.join()

    bad = []
    for t0, n, oid in reads:
        k = n % TAGS
        acks = [a for a, _ in purges[k]]
        j = bisect.bisect_left(acks, t0)
        if j > 0 and oid <= purges[k][j - 1][1]:
            bad.append("/o%d began %.3f s after the purge of t%d, got "
                       "object %d, not above probe %d" %
                       (n, t0 - acks[j - 1], k, oid, purges[k][j - 1][1]))

    fields = ["g_tag_history_entries", "g_tag_history_bytes",
              "c_tag_history_rebuild", "g_tag_history_peak_bytes",
              "c_walk_pass", "c_walk_retired", "c_walk_killed",
              "c_walk_stopped", "c_walk_held_fetch", "g_walk_last_ms",
              "g_walk_history_us", "g_walk_history_paused_us"]
    deadline = time.monotonic() + 30
    v = stats(name, fields)
    while v.get("g_tag_history_entries") != 1 and time.monotonic() < deadline:
        time.sleep(0.1)
        v = stats(name, fields)
    settled = v.get("g_tag_history_entries") == 1
    print(" ".join("%s=%s" % (f, v.get(f)) for f in fields))
    print("%d gets, %d purges, %d errors, %d violations, %s" %
          (counts["get"], counts["purge"], len(errors), len(bad),
           "settled" if settled else "NOT SETTLED"))
    for e in (errors + bad)[:20]:
        print(e)
    sys.exit(0 if not errors and not bad and settled else 1)


if __name__ == "__main__":
    main()
