#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Origin, client and record check for the VTCs of split bodies.

Usage: hogan_pieces.py origin PORTFILE
       hogan_pieces.py get HOST PORT PATH [KEY=VALUE ...]
       hogan_pieces.py records DB HEADS PIECES

A body has no repeats, so that a piece missing, repeated or out of order
changes it; vtest's own bodies repeat every few bytes. Its bytes follow from
its length and from X-Gen, which counts the origin's answers for the path.

origin  /b/LEN is LEN such bytes. /esi/LEN is the same with an include of
        /b/70000 after the first 1000. /ims/LEN has an ETag and answers
        If-None-Match with a 304 and the same X-Gen.
get     hit=0|1     whether it must be a hit
        gen=N       the X-Gen it must have (default 1)
        range=A-B   ask for these bytes
        method=HEAD, or PURGE, which checks nothing but the status
        short=N     the response must break off after N bytes, or after one of
                    several numbers with commas between them
        clients=N   N at once
        stop=N      read N bytes of the body and close the connection
        pause=N     read N bytes, then send the during=METHOD request for
                    the same path and wait for its answer, then read on
        wait=FILE   read 100000 bytes, make FILE.ready, and read on once FILE
                    is there
        shutdown=FILE   pause until a second connection sees the stop warning
        above=ID    the object id must be above this one
        accept=gzip ask for gzip and unpack it
        Prints the object id.
records the store must hold HEADS body records and PIECES piece records, and
        every piece must belong to a body record. The store must be stopped,
        and HOGAN_ROCKSDB_LIB set.
"""

import gzip
import hashlib
import http.client
import http.server
import importlib.util
import os
from pathlib import Path
import socketserver
import sys
import threading
import time

VCACHE_HEADER = os.environ.get("HOGAN_VCACHE_HEADER", "X-Vinyl")
INCLUDE = b'<esi:include src="/b/70000"/>'


def data(length, gen):
    return hashlib.shake_256(b"%d %d" % (length, gen)).digest(length).replace(b"<", b"(")


def origin(portfile):
    count = {}
    lock = threading.Lock()

    class Handler(http.server.BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"
        wbufsize = 65536

        def do_GET(self):
            kind, length = self.path.split("?")[0].strip("/").split("/")
            with lock:
                cond = kind == "ims" and self.headers.get("If-None-Match")
                if not cond:
                    count[self.path] = count.get(self.path, 0) + 1
                gen = count[self.path]
            body = data(int(length), gen)
            if kind == "esi":
                body = body[:1000] + INCLUDE + body[1000:]
            self.send_response(304 if cond else 200)
            if kind == "ims":
                self.send_header("ETag", '"e%d"' % gen)
            self.send_header("X-Gen", str(gen))
            if not cond:
                self.send_header("Content-Length", str(len(body)))
            self.send_header("Connection", "close")
            self.close_connection = True
            self.end_headers()
            if not cond:
                self.wfile.write(body)

        def log_message(self, *args):
            pass

    class Server(socketserver.ThreadingMixIn, http.server.HTTPServer):
        daemon_threads = True

    server = Server(("127.0.0.1", 0), Handler)
    with open(portfile + ".tmp", "w") as f:
        f.write("%d\n" % server.server_address[1])
    os.rename(portfile + ".tmp", portfile)
    server.serve_forever()


def get(host, port, path, opts):
    def check(what, got, want):
        if got != want:
            raise SystemExit("%s %s: %s is %.80r, not %.80r" % (path, opts, what, got, want))

    kind, length = path.split("?")[0].strip("/").split("/")
    gen = int(opts.get("gen", 1))
    want = data(int(length), gen)
    if kind == "esi":
        want = want[:1000] + data(70000, 1) + want[1000:]
    method = opts.get("method", "GET")
    # The same object whichever port an instance has.
    headers = {"Host": "hogan"}
    status = 200
    if "range" in opts:
        lo, hi = (int(x) for x in opts["range"].split("-"))
        headers["Range"] = "bytes=%d-%d" % (lo, hi)
        want = want[lo:hi + 1]
        status = 206
    if "accept" in opts:
        headers["Accept-Encoding"] = opts["accept"]
    conn = http.client.HTTPConnection(host, port, timeout=30)
    conn.request(method, path, headers=headers)
    resp = conn.getresponse()
    check("status", resp.status, status)
    if method == "PURGE":
        resp.read()
        return "purged"
    check("X-Gen", resp.getheader("X-Gen"), str(gen))
    if "hit" in opts:
        check("a hit", len(resp.getheader(VCACHE_HEADER).split()) == 2, opts["hit"] == "1")
    oid = int(resp.getheader("X-Hogan-ID", "0"))
    if "above" in opts and oid <= int(opts["above"]):
        raise SystemExit("%s: object id %d is not above %s" % (path, oid, opts["above"]))
    if "stop" in opts:
        n = int(opts["stop"])
        check("start of body", resp.read(n) == want[:n], True)
        conn.close()
        return oid
    short, start = False, b""
    if "pause" in opts:
        start = resp.read(int(opts["pause"]))
        get(host, port, path, {"method": opts["during"]})
    if "shutdown" in opts:
        start = resp.read(100000)
        # The listener closes before the stop warning. A connection that is
        # already open can observe the warning and let this transfer drain.
        probe = http.client.HTTPConnection(host, port, timeout=10)
        deadline = time.monotonic() + 30
        while True:
            probe.request("GET", "/__stopping")
            status = probe.getresponse()
            status.read()
            if status.getheader("X-Stopping") == "true":
                break
            Path(opts["shutdown"]).touch()
            if time.monotonic() >= deadline:
                raise SystemExit("cache did not signal shutdown")
            time.sleep(0.01)
        probe.close()
    if "wait" in opts:
        start = resp.read(100000)
        open(opts["wait"] + ".ready", "w").close()
        # A failed assertion in the other client must not stall shutdown.
        deadline = time.monotonic() + 60
        while not os.path.exists(opts["wait"]):
            if time.monotonic() >= deadline:
                raise SystemExit("timed out waiting for the test to resume the read")
            time.sleep(0.01)
    try:
        body = start + resp.read()
    except http.client.IncompleteRead as e:
        body, short = start + e.partial, True
    if "short" in opts:
        ends = [int(n) for n in opts["short"].split(",")]
        want = want[:len(body) if len(body) in ends else ends[0]]
    check("breaking off", short, "short" in opts)
    if method == "HEAD":
        want = b""
    elif "accept" in opts:
        check("Content-Encoding", resp.getheader("Content-Encoding"), "gzip")
        body = gzip.decompress(body)
    check("body length", len(body), len(want))
    check("body", body == want, True)
    conn.close()
    return oid


def records(db, heads, pieces):
    path = Path(__file__).resolve().parent.parent / "tools" / "hogan_cleanup_verify.py"
    spec = importlib.util.spec_from_file_location("hogan_cleanup_verify", path)
    verify = importlib.util.module_from_spec(spec)
    sys.dont_write_bytecode = True
    spec.loader.exec_module(verify)
    store = verify.Store(db)
    try:
        keys = [key for key, _ in store.rows("body")]
    finally:
        store.close_all()
    found = {key for key in keys if len(key) == 8}
    orphans = [key.hex() for key in keys if len(key) != 8 and key[:8] not in found]
    if orphans or len(found) != heads or len(keys) - len(found) != pieces:
        raise SystemExit("%d body records and %d pieces, not %d and %d; without a body record: %s" % (
            len(found), len(keys) - len(found), heads, pieces, orphans[:8]))


def main():
    if sys.argv[1] == "origin":
        origin(sys.argv[2])
    elif sys.argv[1] == "records":
        records(sys.argv[2], int(sys.argv[3]), int(sys.argv[4]))
    else:
        opts = dict(arg.split("=", 1) for arg in sys.argv[5:])
        errors = []

        def one():
            try:
                print(get(sys.argv[2], int(sys.argv[3]), sys.argv[4], opts))
            except BaseException as e:
                errors.append(e)

        threads = [threading.Thread(target=one) for _ in range(int(opts.get("clients", 1)))]
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        if errors:
            raise errors[0]


if __name__ == "__main__":
    main()
