#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""HTTP origin for the stop and load-purge VTCs.

Usage: hogan_stop_origin.py PORTFILE TRACEFILE [BODYLEN]

Listens on a free port on 127.0.0.1 and writes the port to PORTFILE. The
n-th request for a path is answered with X-Gen: n, so a test can tell a
cached copy from one fetched again, and each request appends its path to
TRACEFILE. The body is "<path>-<n>", or with BODYLEN that many bytes, and
X-Len gives its length. Parts of the path change the answer:

  /v/        varies on X-V and puts its value in X-Variant
  /t/        carries X-Cache-Tags: t1
  /big/      a body of 2,000,000 bytes
  /chunked/  no Content-Length
  /hold      creates TRACEFILE.held, then waits up to 30 s for
             TRACEFILE.release before it answers

One request per connection, for the reason given in hogan_backend.py.
"""

import http.server
import os
import socketserver
import sys
import threading
import time


def main():
    portfile, trace = sys.argv[1], sys.argv[2]
    bodylen = int(sys.argv[3]) if len(sys.argv) > 3 else None
    lock = threading.Lock()
    counts = {}

    class Handler(http.server.BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"
        wbufsize = 65536

        def do_GET(self):
            path = self.path
            with lock:
                n = counts[path] = counts.get(path, 0) + 1
                with open(trace, "a") as f:
                    f.write(path + "\n")
            if "/hold" in path:
                open(trace + ".held", "a").close()
                deadline = time.time() + 30
                while not os.path.exists(trace + ".release") and \
                        time.time() < deadline:
                    time.sleep(0.02)
            if "/big/" in path:
                body = b"x" * 2000000
            elif bodylen is not None:
                body = b"x" * bodylen
            else:
                body = ("%s-%d" % (path, n)).encode()
            chunked = "/chunked/" in path
            self.send_response(200)
            if chunked:
                self.send_header("Transfer-Encoding", "chunked")
            else:
                self.send_header("Content-Length", str(len(body)))
            self.send_header("X-Gen", str(n))
            self.send_header("X-Len", str(len(body)))
            if "/v/" in path:
                self.send_header("Vary", "X-V")
                self.send_header("X-Variant", self.headers.get("X-V", ""))
            if "/t/" in path:
                self.send_header("X-Cache-Tags", "t1")
            self.send_header("Connection", "close")
            self.close_connection = True
            self.end_headers()
            if chunked:
                for i in range(0, len(body), 65536):
                    part = body[i:i + 65536]
                    self.wfile.write(b"%x\r\n%s\r\n" % (len(part), part))
                self.wfile.write(b"0\r\n\r\n")
            else:
                self.wfile.write(body)

        def log_message(self, *args):
            pass

    class Server(socketserver.ThreadingMixIn, http.server.HTTPServer):
        daemon_threads = True
        request_queue_size = 1024

    server = Server(("127.0.0.1", 0), Handler)
    open(trace, "a").close()
    tmp = portfile + ".tmp"
    with open(tmp, "w") as f:
        f.write("%d\n" % server.server_address[1])
    os.rename(tmp, portfile)
    server.serve_forever()


if __name__ == "__main__":
    main()
