#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""HTTP origin for hogan load VTCs.

Usage: hogan_backend.py PORTFILE BODYFILE [keepalive]

Listens on a free port on 127.0.0.1, writes the port number to PORTFILE
and answers every GET with BODYFILE's bytes. vtest's own servers log every
body they send, which overflows vinyltest's log buffer at the request
counts the load tests need. Connections are closed after every response
unless "keepalive" is given.
"""

import http.server
import os
import socketserver
import sys


def main():
    portfile, bodyfile = sys.argv[1], sys.argv[2]
    keepalive = len(sys.argv) > 3 and sys.argv[3] == "keepalive"
    with open(bodyfile, "rb") as f:
        body = f.read()

    class Handler(http.server.BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"
        # Headers and body in one write; unbuffered, the body waits for
        # the delayed ACK of the headers (Nagle), about 40 ms a request.
        wbufsize = 65536

        # Under vtest, one request per connection: vinyld runs with
        # debug=+vtc_mode, which naps whenever a reused backend connection
        # is still pending in the waiter, and with keep-alive every fetch
        # took about 100 ms.
        def do_GET(self):
            self.send_response(200)
            self.send_header("Content-Length", str(len(body)))
            if not keepalive:
                self.send_header("Connection", "close")
                self.close_connection = True
            self.end_headers()
            self.wfile.write(body)

        def log_message(self, *args):
            pass

    class Server(socketserver.ThreadingMixIn, http.server.HTTPServer):
        daemon_threads = True
        request_queue_size = 1024

    server = Server(("127.0.0.1", 0), Handler)
    tmp = portfile + ".tmp"
    with open(tmp, "w") as f:
        f.write("%d\n" % server.server_address[1])
    os.rename(tmp, portfile)
    server.serve_forever()


if __name__ == "__main__":
    main()
