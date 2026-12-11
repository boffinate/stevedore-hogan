#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""A client that stalls in the middle of a body, for the hogan VTCs.

Usage: hogan_slow_reader.py HOST PORT URL STALLED RESUME OUT LENGTH BYTE

Sends GET URL with a small receive buffer, reads the headers and the first
64 KiB of the body, creates the file STALLED and stops reading until the
file RESUME exists. Then it reads the rest and writes "ok <length>" to OUT
if the body is LENGTH bytes, every one of them BYTE, and an error
otherwise. With the buffer this small, and a body much larger than the
sender's socket buffer, vinyld cannot finish the delivery while the client
stalls, so the request keeps its reference to the object.
"""

import os
import socket
import sys
import time

FIRST = 65536


def main():
    host, port, url, stalled, resume, out, length, byte = sys.argv[1:9]
    port, length, byte = int(port), int(length), byte.encode()
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    # Before connect, so that the window offered is small from the start.
    s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
    s.connect((host, port))
    s.sendall(("GET %s HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n" % url).encode())
    buf = b""
    while b"\r\n\r\n" not in buf:
        chunk = s.recv(4096)
        if not chunk:
            break
        buf += chunk
    head, _, body = buf.partition(b"\r\n\r\n")
    status = head.split(b"\r\n")[0]
    clen = None
    for line in head.split(b"\r\n")[1:]:
        name, _, value = line.partition(b":")
        if name.strip().lower() == b"content-length":
            clen = int(value.strip())
    got = len(body)
    bad = body.count(byte) != len(body)
    while got < FIRST:
        chunk = s.recv(4096)
        if not chunk:
            break
        got += len(chunk)
        bad = bad or chunk.count(byte) != len(chunk)
    open(stalled, "w").close()
    deadline = time.time() + 120
    while not os.path.exists(resume):
        if time.time() > deadline:
            break
        time.sleep(0.02)
    while clen is None or got < clen:
        chunk = s.recv(65536)
        if not chunk:
            break
        got += len(chunk)
        bad = bad or chunk.count(byte) != len(chunk)
    s.close()
    with open(out + ".tmp", "w") as f:
        if not status.endswith(b" 200 OK"):
            f.write("error: status %s\n" % status.decode(errors="replace"))
        elif clen != length or got != length:
            f.write("error: length %s, read %d\n" % (clen, got))
        elif bad:
            f.write("error: unexpected bytes\n")
        else:
            f.write("ok %d\n" % got)
    os.rename(out + ".tmp", out)


if __name__ == "__main__":
    main()
