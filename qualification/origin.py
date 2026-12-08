"""Base classes for the qualification drivers' test origins.

The measurements behind each setting are in the workspace record
investigations/20261208-hogan-origin-refill-delay/report.md.
"""
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer


class OriginHandler(BaseHTTPRequestHandler):
    # With Nagle on, a body sent after its headers waits for Vinyl's delayed
    # ACK of the headers, about 40 ms per refill on a reused loopback
    # connection. That is the origin's delay, not Hogan's or Vinyl's.
    disable_nagle_algorithm = True
    # Headers and body are buffered and leave in one send when the handler
    # returns, so a response is not split across two sends in the first place.
    wbufsize = 65536


class OriginServer(ThreadingHTTPServer):
    # The standard library's backlog of 5 overflows when Vinyl opens 64
    # backend connections at once; the dropped SYNs then cost 1-3 s retries.
    request_queue_size = 1024
