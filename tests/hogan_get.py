#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Sequential GETs for the hogan cap VTCs.

Usage: hogan_get.py HOST PORT PREFIX FIRST LAST BODYLEN [hit|miss|purge]

Requests /PREFIX<i> for every i from FIRST to LAST, one after another on
one connection. Each response must be a 200 whose X-Obj header (set by the
VCL from bereq.url) is the URL asked for and whose body is BODYLEN bytes.
With "hit" or "miss", each must also be one: a hit carries two
transaction ids in X-Vinyl, a miss one. With "purge", each request is a
PURGE instead, and only its status is checked, so the VCL must answer
PURGE with return (purge). Prints a summary and exits 1 on any error, so a
VTC `shell` step fails.
"""

import http.client
import sys


def main():
    host, port, prefix, first, last, bodylen = sys.argv[1:7]
    want = sys.argv[7] if len(sys.argv) > 7 else None
    port, first, last, bodylen = int(port), int(first), int(last), int(bodylen)
    errors = []
    hits = 0
    conn = http.client.HTTPConnection(host, port, timeout=30)
    for i in range(first, last + 1):
        url = "/%s%d" % (prefix, i)
        conn.request("PURGE" if want == "purge" else "GET", url,
                     headers={"Host": "127.0.0.1"})
        resp = conn.getresponse()
        data = resp.read()
        hit = len((resp.getheader("X-Vinyl") or "").split()) == 2
        hits += hit
        if resp.status != 200:
            errors.append("%s: status %d" % (url, resp.status))
        elif want == "purge":
            pass
        elif resp.getheader("X-Obj") != url:
            errors.append("%s: X-Obj %s" % (url, resp.getheader("X-Obj")))
        elif len(data) != bodylen:
            errors.append("%s: %d bytes" % (url, len(data)))
        elif want == "hit" and not hit:
            errors.append("%s: miss" % url)
        elif want == "miss" and hit:
            errors.append("%s: hit" % url)
    conn.close()
    print("%d requests, %d hits, %d errors" % (last - first + 1, hits,
                                               len(errors)))
    for e in errors[:20]:
        print(e)
    sys.exit(1 if errors else 0)


if __name__ == "__main__":
    main()
