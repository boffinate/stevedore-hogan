#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Mixed read/insert load against vinyld for hogan VTCs.

Usage: hogan_load.py HOST PORT BODYFILE PREFILL READERS WRITERS SECONDS
    [PURGES_PER_SECOND [all]]

Prefills PREFILL objects (/o0 ...), then for SECONDS runs READERS threads
reading random existing objects and WRITERS threads inserting new ones.
With PURGES_PER_SECOND, one more thread alternates PURGE /oN and BAN
requests (the VCL must handle both methods) at that rate. With "all", it
sends only BAN requests without X-Ban-Url, which the VCL turns into a ban
of every object. With HOGAN_LOAD_SEQUENTIAL=1 in the environment, readers
share one cursor and read the prefilled objects in order, like the cachetag
benchmark driver, instead of at random. With HOGAN_LOAD_TAGS=1, every GET
carries "X-Cache-Tags: site oN" and the "all" purge is "PURGE /" with
"Key: site", for a cachetag VCL.
Every response must be 200 with exactly BODYFILE's bytes. Prints a summary
and exits 1 on any error, so a VTC `shell` step fails.
"""

import http.client
import os
import random
import sys
import threading
import time


def main():
    host, port, bodyfile = sys.argv[1], int(sys.argv[2]), sys.argv[3]
    prefill, readers, writers, seconds = (int(a) for a in sys.argv[4:8])
    purge_rate = float(sys.argv[8]) if len(sys.argv) > 8 else 0.0
    purge_all = len(sys.argv) > 9 and sys.argv[9] == "all"
    with open(bodyfile, "rb") as f:
        body = f.read()

    lock = threading.Lock()
    stats = {"reads": 0, "inserts": 0, "purges": 0}
    latencies = []
    purge_latencies = []
    purge_delays = []
    errors = {}
    next_id = [0]
    done = [False]

    def record_error(kind, url, detail):
        with lock:
            errors.setdefault(kind, []).append("%s %s" % (url, detail))

    def fetch(conn_box, url, method="GET", extra=None, check=True):
        headers = {"Host": "127.0.0.1"}
        if tagged and method == "GET":
            headers["X-Cache-Tags"] = ("site," if disk_tags else "site ") + url[1:]
        if extra:
            headers.update(extra)
        t_start = time.monotonic()
        for attempt in range(2):
            conn = conn_box[0]
            if conn is None:
                conn = http.client.HTTPConnection(
                    host, port,
                    timeout=float(os.environ.get("HOGAN_LOAD_TIMEOUT", "30")))
                conn_box[0] = conn
            try:
                conn.request(method, url, headers=headers)
                resp = conn.getresponse()
                data = resp.read()
            except (http.client.HTTPException, OSError) as e:
                conn.close()
                conn_box[0] = None
                # A keep-alive connection the server closed while idle is
                # not an error; one that dies mid-response is.
                if attempt == 0 and isinstance(
                        e, http.client.RemoteDisconnected):
                    continue
                record_error(type(e).__name__, url, str(e))
                return
            if resp.status != 200:
                record_error("status", url, resp.status)
            elif check and data != body:
                record_error("body", url, "len %d" % len(data))
            if check:
                with lock:
                    latencies.append(time.monotonic() - t_start)
            else:
                with lock:
                    purge_latencies.append(time.monotonic() - t_start)
            if resp.getheader("Connection", "").lower() == "close":
                conn.close()
                conn_box[0] = None
            return

    def new_id():
        with lock:
            i = next_id[0]
            next_id[0] += 1
            return i

    def prefill_worker():
        box = [None]
        while True:
            i = new_id()
            if i >= prefill:
                return
            fetch(box, "/o%d" % i)

    sequential = os.environ.get("HOGAN_LOAD_SEQUENTIAL") == "1"
    tagged = os.environ.get("HOGAN_LOAD_TAGS") == "1"
    disk_tags = os.environ.get("HOGAN_LOAD_DISK_TAGS") == "1"
    purge_tag_prefix = os.environ.get("HOGAN_LOAD_PURGE_TAG_PREFIX")
    miss_reads = os.environ.get("HOGAN_LOAD_MISS_READS") == "1"
    cursor = [0]

    def reader():
        box = [None]
        rng = random.Random()
        while not done[0]:
            if miss_reads:
                url_id = new_id()
            else:
                with lock:
                    n = next_id[0]
                    cursor[0] += 1
                    c = cursor[0]
                url_id = c % prefill if sequential else rng.randrange(n)
            fetch(box, "/o%d" % url_id)
            with lock:
                stats["reads"] += 1

    def writer():
        box = [None]
        while not done[0]:
            fetch(box, "/o%d" % new_id())
            with lock:
                stats["inserts"] += 1

    def purger():
        box = [None]
        rng = random.Random()
        k = 0
        deadline = time.monotonic()
        while not done[0]:
            with lock:
                purge_delays.append(max(0.0, time.monotonic() - deadline))
            with lock:
                n = next_id[0]
            i = rng.randrange(n)
            if purge_all and tagged:
                key = "site" if purge_tag_prefix is None else "%s%d" % (
                    purge_tag_prefix, k)
                fetch(box, "/", "PURGE", {"Key": key}, check=False)
            elif purge_all:
                fetch(box, "/", "BAN", check=False)
            elif k % 2:
                fetch(box, "/o%d" % i, "PURGE", check=False)
            else:
                fetch(box, "/", "BAN", {"X-Ban-Url": "^/o%d$" % i},
                    check=False)
            k += 1
            with lock:
                stats["purges"] += 1
            deadline += 1.0 / purge_rate
            time.sleep(max(0.0, deadline - time.monotonic()))

    t0 = time.time()
    threads = [threading.Thread(target=prefill_worker) for _ in range(8)]
    for t in threads:
        t.start()
    for t in threads:
        t.join()
    # Prefill may overshoot by one per thread; readers only use done ids.
    with lock:
        next_id[0] = prefill
    t1 = time.time()

    threads = [threading.Thread(target=reader) for _ in range(readers)]
    threads += [threading.Thread(target=writer) for _ in range(writers)]
    if purge_rate > 0:
        threads.append(threading.Thread(target=purger))
    for t in threads:
        t.start()
    time.sleep(seconds)
    done[0] = True
    for t in threads:
        t.join()
    t2 = time.time()

    nerr = sum(len(v) for v in errors.values())
    lat = sorted(latencies) or [0.0]
    print("prefill %d in %.1fs; mixed %.1fs: %d reads (%.0f/s), %d inserts "
          "(%.0f/s), %d purges/bans; latency p50 %.1f ms p99 %.1f ms "
          "max %.1f ms; %d errors" % (
              prefill, t1 - t0, t2 - t1, stats["reads"],
              stats["reads"] / (t2 - t1), stats["inserts"],
              stats["inserts"] / (t2 - t1), stats["purges"],
              lat[len(lat) // 2] * 1e3, lat[len(lat) * 99 // 100] * 1e3,
              lat[-1] * 1e3, nerr))
    if purge_rate > 0:
        purge = sorted(purge_latencies) or [0.0]
        delay = sorted(purge_delays) or [0.0]
        print("purge target %.1f/s completed %.2f/s; completion p50 %.2f ms "
              "p95 %.2f ms p99 %.2f ms max %.2f ms; scheduling delay "
              "p99 %.2f ms max %.2f ms" % (
                  purge_rate, len(purge_latencies) / (t2 - t1),
                  purge[len(purge) // 2] * 1e3,
                  purge[len(purge) * 95 // 100] * 1e3,
                  purge[len(purge) * 99 // 100] * 1e3, purge[-1] * 1e3,
                  delay[len(delay) * 99 // 100] * 1e3, delay[-1] * 1e3))
    for kind, items in sorted(errors.items()):
        print("  %s: %d, e.g. %s" % (kind, len(items), "; ".join(items[:3])))
    sys.exit(1 if nerr else 0)


if __name__ == "__main__":
    main()
