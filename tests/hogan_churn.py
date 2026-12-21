#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Insert-and-purge churn against the cache daemon for the hogan write-behind VTCs.

Usage: hogan_churn.py HOST PORT BODYFILE STATEFILE churn THREADS SECONDS
       hogan_churn.py HOST PORT BODYFILE STATEFILE fill THREADS COUNT
       hogan_churn.py HOST PORT BODYFILE STATEFILE check
       hogan_churn.py HOST PORT BODYFILE STATEFILE revalidate

churn: for SECONDS, THREADS threads each insert new objects in turn as
/p<t>-<n> (purged with PURGE right after the GET returns, so most purges
reach the object while its save is still queued), /k<t>-<n> (kept) and
/b<t>-<n> (left for the VTC to ban). Every GET must be a 200 with exactly
BODYFILE's bytes and a miss. The URLs are written to STATEFILE.

fill: THREADS threads insert COUNT new objects between them, as
/f<t>-<n>, all kept.
With HOGAN_SETTLE="NAME COUNT" in the environment, waits after every
COUNT requests until the save queue of the cache with instance name NAME
is empty. A finished fetch whose save finds the queue full is not saved,
and a test client outruns the writer, so a fill whose every object must be
saved sends at most half a queue= between waits, leaving room for a save
still on its way.
With fill, the threads send COUNT objects at a time between waits. With
churn, the thread whose insert is the COUNTth since the last wait waits,
and the other threads pause before their next insert; the inserts already
on their way, one a thread, must also fit.

check: every purged and banned URL must be a miss and every kept URL a hit,
each with BODYFILE's bytes.

revalidate: every kept URL at once, one thread each. The objects are
expected to be stale, so each request is a miss that revalidates them;
each must be a 200 with BODYFILE's bytes.

A hit carries two transaction IDs in the selected engine header, a miss
one. Prints a summary and exits 1 on any error, so a VTC `shell` step fails.
"""

import http.client
import json
import os
import subprocess
import sys
import threading
import time

VCACHE_STAT = os.environ.get("HOGAN_VCACHE_STAT", "vinylstat")
VCACHE_HEADER = os.environ.get("HOGAN_VCACHE_HEADER", "X-Vinyl")


def settle_wait(name):
    """Waits until no save bytes are queued; False after 60 s.

    The client can have the whole response before the fetch has offered
    its save, so the queue must be seen empty twice, 20 ms apart."""
    empty = 0
    for _ in range(3000):
        out = subprocess.run(
            [VCACHE_STAT, "-n", name, "-1", "-f", "HOGAN.*.g_queue_bytes"],
            stdout=subprocess.PIPE, universal_newlines=True).stdout
        if all(line.split()[1] == "0" for line in out.splitlines()
               if line.strip()):
            empty += 1
            if empty == 2:
                return True
        else:
            empty = 0
        time.sleep(0.02)
    return False


def settle_config():
    v = os.environ.get("HOGAN_SETTLE")
    if not v:
        return None, 0
    name, count = v.split()
    return name, int(count)


def main():
    host, port, bodyfile, statefile, mode = sys.argv[1:6]
    port = int(port)
    with open(bodyfile, "rb") as f:
        body = f.read()

    lock = threading.Lock()
    errors = []

    def error(msg):
        with lock:
            errors.append(msg)

    def request(conn_box, method, url, want_hit=None):
        for attempt in range(2):
            if conn_box[0] is None:
                conn_box[0] = http.client.HTTPConnection(host, port,
                                                         timeout=30)
            conn = conn_box[0]
            try:
                conn.request(method, url, headers={"Host": "127.0.0.1"})
                resp = conn.getresponse()
                data = resp.read()
            except (http.client.HTTPException, OSError) as e:
                conn.close()
                conn_box[0] = None
                if attempt == 0 and isinstance(
                        e, http.client.RemoteDisconnected):
                    continue
                error("%s %s: %s" % (method, url, e))
                return
            if resp.status != 200:
                error("%s %s: status %d" % (method, url, resp.status))
            elif method == "GET":
                if data != body:
                    error("GET %s: body length %d" % (url, len(data)))
                hit = " " in resp.getheader(VCACHE_HEADER, "")
                if want_hit is not None and hit != want_hit:
                    error("GET %s: %s, expected a %s" % (
                        url, "hit" if hit else "miss",
                        "hit" if want_hit else "miss"))
            return

    if mode == "churn":
        nthreads, seconds = int(sys.argv[6]), float(sys.argv[7])
        urls = {"purged": [], "kept": [], "banned": []}
        done = [False]
        settle_name, settle_count = settle_config()
        gate = threading.Lock()
        inserts = [0]

        def settle_point():
            if not settle_name:
                return
            with gate:
                with lock:
                    inserts[0] += 1
                    due = inserts[0] % settle_count == 0
                if due and not settle_wait(settle_name):
                    error("churn: save queue still busy after 60 s")

        def worker(t):
            box = [None]
            n = 0
            while not done[0]:
                settle_point()
                kind = n % 3
                if kind == 0:
                    url = "/p%d-%d" % (t, n)
                    request(box, "GET", url, want_hit=False)
                    request(box, "PURGE", url)
                    key = "purged"
                elif kind == 1:
                    url = "/k%d-%d" % (t, n)
                    request(box, "GET", url, want_hit=False)
                    key = "kept"
                else:
                    url = "/b%d-%d" % (t, n)
                    request(box, "GET", url, want_hit=False)
                    key = "banned"
                with lock:
                    urls[key].append(url)
                n += 1

        threads = [threading.Thread(target=worker, args=(t,))
                   for t in range(nthreads)]
        t0 = time.time()
        for t in threads:
            t.start()
        time.sleep(seconds)
        done[0] = True
        for t in threads:
            t.join()
        with open(statefile, "w") as f:
            json.dump(urls, f)
        print("churn %.1fs: %d purged, %d kept, %d to ban; %d errors" % (
            time.time() - t0, len(urls["purged"]), len(urls["kept"]),
            len(urls["banned"]), len(errors)))
    elif mode == "fill":
        nthreads, count = int(sys.argv[6]), int(sys.argv[7])
        urls = {"purged": [], "kept": [], "banned": []}

        settle_name, settle_count = settle_config()
        step = settle_count if settle_name else count
        boxes = [[None] for _ in range(nthreads)]

        def filler(t, lo, hi):
            for n in range(lo + t, hi, nthreads):
                url = "/f%d-%d" % (n % nthreads, n)
                request(boxes[t], "GET", url, want_hit=False)
                with lock:
                    urls["kept"].append(url)

        t0 = time.time()
        for lo in range(0, count, step):
            if lo > 0 and settle_name and not settle_wait(settle_name):
                error("fill: save queue still busy after 60 s")
                break
            hi = min(lo + step, count)
            threads = [threading.Thread(target=filler, args=(t, lo, hi))
                       for t in range(nthreads)]
            for t in threads:
                t.start()
            for t in threads:
                t.join()
        with open(statefile, "w") as f:
            json.dump(urls, f)
        print("fill %.1fs: %d objects; %d errors" % (
            time.time() - t0, len(urls["kept"]), len(errors)))
    elif mode == "check":
        with open(statefile) as f:
            urls = json.load(f)
        box = [None]
        for url in urls["purged"] + urls["banned"]:
            request(box, "GET", url, want_hit=False)
        for url in urls["kept"]:
            request(box, "GET", url, want_hit=True)
        print("check: %d misses expected, %d hits expected; %d errors" % (
            len(urls["purged"]) + len(urls["banned"]), len(urls["kept"]),
            len(errors)))
    elif mode == "revalidate":
        with open(statefile) as f:
            urls = json.load(f)

        def revalidator(url):
            request([None], "GET", url, want_hit=False)

        threads = [threading.Thread(target=revalidator, args=(url,))
                   for url in urls["kept"]]
        t0 = time.time()
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        print("revalidate %.1fs: %d objects; %d errors" % (
            time.time() - t0, len(urls["kept"]), len(errors)))
    else:
        sys.exit("unknown mode " + mode)

    for msg in errors[:10]:
        print("  " + msg)
    sys.exit(1 if errors else 0)


if __name__ == "__main__":
    main()
