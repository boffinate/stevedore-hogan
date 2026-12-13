#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Clients that are connected before a stop and send during it.

Usage: hogan_stop_client.py HOST PORT busy READY CONNS URL
       hogan_stop_client.py HOST PORT after READY HOLD CMD METHOD URL...
       hogan_stop_client.py HOST PORT cross READY HOLD GATE URL

Vinyl closes its listening sockets first thing in a stop, so every
connection is opened, and has had one request answered, before READY is
created; the test starts the stop only then. Requests carry
"Host: stop.test".

busy: CONNS connections each ask for URL back to back until a response
carries "Connection: close" or the connection fails. Prints how many ended
on such a response, how many of those responses carried "X-Stopping: true",
how many connections failed, and the requests answered.

after: a second connection asks for /hold, which hogan_stop_origin.py
answers only once HOLD.release exists, so that the stop waits for it. The
first asks for /__stopping until the answer carries "X-Stopping: true", then
sends METHOD for each URL in turn, or the method a URL names itself, as in
PURGE:/x; each must be answered 200 with a body as long as its X-Len says.
CMD is then run by the shell while the stop is still held, and must exit 0.
Last, HOLD.release is created and /hold must be answered 200.

cross: holds the stop in the same way, with two more connections, all of
them kept in use until the warning is seen. The first then fetches URL. GATE
is created, and the second asks for URL: a VCL that calls hogan.stale() in
vcl_hit and a store with test_stale_gate=GATE hold it there. Once GATE.held
exists the third sends PURGE for URL, GATE is removed, and the held request
goes on to vcl_deliver. Prints the status, X-Gen and X-Restarts of that
response.

Exits 1 on any failure, after printing what it saw.
"""

import http.client
import os
import subprocess
import sys
import threading
import time

HDRS = {"Host": "stop.test"}


def touch(path):
    open(path, "a").close()


def get(c, url, method="GET"):
    c.request(method, url, headers=HDRS)
    r = c.getresponse()
    return r, r.read()


def busy(host, port, ready, conns, url):
    lock = threading.Lock()
    res = {"closed": 0, "stopping": 0, "failed": 0, "requests": 0}
    socks = [http.client.HTTPConnection(host, port, timeout=90)
             for _ in range(conns)]
    for c in socks:
        get(c, url)
    touch(ready)

    def run(c):
        n = 0
        try:
            while True:
                r, _ = get(c, url)
                n += 1
                if r.status != 200:
                    raise OSError("status %d" % r.status)
                if (r.getheader("Connection") or "").lower() == "close":
                    with lock:
                        res["closed"] += 1
                        res["stopping"] += r.getheader("X-Stopping") == "true"
                        res["requests"] += n
                    return
        except (OSError, http.client.HTTPException) as e:
            with lock:
                res["failed"] += 1
                res["requests"] += n
                print("failed after %d: %r" % (n, e))

    ts = [threading.Thread(target=run, args=(c,)) for c in socks]
    for t in ts:
        t.start()
    for t in ts:
        t.join()
    print("%d connections, %d closed by header, %d of them stopping, "
          "%d failed, %d requests" % (conns, res["closed"], res["stopping"],
                                      res["failed"], res["requests"]))
    return res["failed"] == 0 and res["closed"] == conns


def after(host, port, ready, hold, cmd, method, urls):
    errors = []
    c = http.client.HTTPConnection(host, port, timeout=60)
    get(c, "/__stopping")
    held = {}

    def holder():
        try:
            hc = http.client.HTTPConnection(host, port, timeout=60)
            r, _ = get(hc, "/hold")
            held["status"] = r.status
        except (OSError, http.client.HTTPException) as e:
            held["status"] = repr(e)

    ht = threading.Thread(target=holder)
    ht.start()
    deadline = time.time() + 30
    while not os.path.exists(hold + ".held"):
        if time.time() > deadline:
            print("the origin never saw /hold, 1 errors")
            return False
        time.sleep(0.02)
    touch(ready)
    while True:
        r, _ = get(c, "/__stopping")
        if r.getheader("X-Stopping") == "true":
            break
        if time.time() > deadline:
            touch(hold + ".release")
            print("no stop seen, 1 errors")
            return False
        time.sleep(0.05)
    statuses = set()
    for url in urls:
        m = method
        if not url.startswith("/"):
            m, url = url.split(":", 1)
        try:
            r, data = get(c, url, m)
        except (OSError, http.client.HTTPException) as e:
            errors.append("%s: %r" % (url, e))
            break
        statuses.add(str(r.status))
        want = r.getheader("X-Len")
        if r.status != 200:
            errors.append("%s: status %d" % (url, r.status))
        elif m == "GET" and want is not None and len(data) != int(want):
            errors.append("%s: %d bytes of %s" % (url, len(data), want))
    if cmd:
        p = subprocess.run(cmd, shell=True, stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT)
        sys.stdout.write(p.stdout.decode(errors="replace"))
        if p.returncode != 0:
            errors.append("command exited %d" % p.returncode)
    touch(hold + ".release")
    ht.join()
    if held.get("status") != 200:
        errors.append("/hold: %s" % held.get("status"))
    print("%d requests after the warning, statuses %s, %d errors" %
          (len(urls), " ".join(sorted(statuses)), len(errors)))
    for e in errors[:20]:
        print(e)
    return not errors


def cross(host, port, ready, hold, gate, url):
    errors = []
    c, b, p = [http.client.HTTPConnection(host, port, timeout=60)
               for _ in range(3)]
    held = {}
    crossed = {}

    def holder():
        try:
            hc = http.client.HTTPConnection(host, port, timeout=60)
            r, _ = get(hc, "/hold")
            held["status"] = r.status
        except (OSError, http.client.HTTPException) as e:
            held["status"] = repr(e)

    def crosser():
        try:
            r, _ = get(b, url)
            crossed["line"] = "%d gen %s restarts %s" % (
                r.status, r.getheader("X-Gen"), r.getheader("X-Restarts"))
        except (OSError, http.client.HTTPException) as e:
            crossed["line"] = repr(e)

    for x in (c, b, p):
        get(x, "/__stopping")
    ht = threading.Thread(target=holder)
    ht.start()
    deadline = time.time() + 30
    while not os.path.exists(hold + ".held"):
        if time.time() > deadline:
            print("the origin never saw /hold, 1 errors")
            return False
        time.sleep(0.02)
    touch(ready)
    # Every connection asks each time round: one left idle when the stop
    # begins is closed by the cache before it can send again.
    while True:
        seen = [get(x, "/__stopping")[0].getheader("X-Stopping") == "true"
                for x in (c, b, p)]
        if all(seen):
            break
        if time.time() > deadline:
            touch(hold + ".release")
            print("no stop seen, 1 errors")
            return False
        time.sleep(0.02)
    try:
        r, _ = get(c, url)
        if r.status != 200 or r.getheader("X-Gen") != "1":
            errors.append("first fetch: %d gen %s" %
                          (r.status, r.getheader("X-Gen")))
        touch(gate)
        bt = threading.Thread(target=crosser)
        bt.start()
        while not os.path.exists(gate + ".held"):
            if time.time() > deadline:
                errors.append("the request never reached the gate")
                break
            time.sleep(0.02)
        r, _ = get(p, url, "PURGE")
        if r.status != 200:
            errors.append("purge: status %d" % r.status)
        os.unlink(gate)
        bt.join()
    except (OSError, http.client.HTTPException) as e:
        errors.append(repr(e))
        if os.path.exists(gate):
            os.unlink(gate)
    touch(hold + ".release")
    ht.join()
    if held.get("status") != 200:
        errors.append("/hold: %s" % held.get("status"))
    print("crossing request: %s, %d errors" %
          (crossed.get("line"), len(errors)))
    for e in errors[:20]:
        print(e)
    return not errors


def main():
    host, port, mode, ready = sys.argv[1], int(sys.argv[2]), sys.argv[3], \
        sys.argv[4]
    if mode == "busy":
        ok = busy(host, port, ready, int(sys.argv[5]), sys.argv[6])
    elif mode == "cross":
        ok = cross(host, port, ready, sys.argv[5], sys.argv[6], sys.argv[7])
    else:
        ok = after(host, port, ready, sys.argv[5], sys.argv[6], sys.argv[7],
                   sys.argv[8:])
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
