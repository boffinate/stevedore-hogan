#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Insert-and-purge churn against vinyld for the hogan write-behind VTCs.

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

check: every purged and banned URL must be a miss and every kept URL a hit,
each with BODYFILE's bytes.

revalidate: every kept URL at once, one thread each. The objects are
expected to be stale, so each request is a miss that revalidates them;
each must be a 200 with BODYFILE's bytes.

A hit carries two transaction ids in X-Vinyl, a miss one. Prints a summary
and exits 1 on any error, so a VTC `shell` step fails.
"""

import http.client
import json
import sys
import threading
import time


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
                hit = " " in resp.getheader("X-Vinyl", "")
                if want_hit is not None and hit != want_hit:
                    error("GET %s: %s, expected a %s" % (
                        url, "hit" if hit else "miss",
                        "hit" if want_hit else "miss"))
            return

    if mode == "churn":
        nthreads, seconds = int(sys.argv[6]), float(sys.argv[7])
        urls = {"purged": [], "kept": [], "banned": []}
        done = [False]

        def worker(t):
            box = [None]
            n = 0
            while not done[0]:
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

        def filler(t):
            box = [None]
            for n in range(t, count, nthreads):
                url = "/f%d-%d" % (t, n)
                request(box, "GET", url, want_hit=False)
                with lock:
                    urls["kept"].append(url)

        threads = [threading.Thread(target=filler, args=(t,))
                   for t in range(nthreads)]
        t0 = time.time()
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
