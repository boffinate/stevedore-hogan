#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Authoritative versions and request witnesses after interrupted restore."""
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
from pathlib import Path
import sys
import threading

port, trace = map(Path, sys.argv[1:])
lock = threading.Lock()


class Origin(BaseHTTPRequestHandler):
    def do_GET(self):
        versions = {'/old': ('old-2', 'old'), '/keep-a': ('keep-a-1', 'keep'), '/keep-b': ('keep-b-1', 'keep')}
        if self.path not in versions:
            self.send_error(404)
            return
        body, tag = versions[self.path]
        with lock, trace.open('a') as output:
            output.write(json.dumps({'url': self.path, 'version': body}) + '\n')
        self.send_response(200)
        self.send_header('Content-Length', str(len(body)))
        self.send_header('X-Cache-Tags', tag)
        self.end_headers()
        self.wfile.write(body.encode())

    def log_message(self, *args):
        pass


server = ThreadingHTTPServer(('127.0.0.1', 0), Origin)
trace.touch()
port.write_text(str(server.server_port) + '\n')
server.serve_forever()
