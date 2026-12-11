#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Sequential tag purges for the hogan VTCs.

Usage: hogan_purges.py HOST PORT PREFIX FIRST LAST

Requests /purge/PREFIX<i> for every i from FIRST to LAST, one after another
on one connection; the VCL purges the tag named after /purge/. Each
response must be a 200. Prints a summary and exits 1 on any error, so a
VTC `shell` step fails.
"""

import http.client
import sys


def main():
    host, port, prefix, first, last = sys.argv[1:6]
    port, first, last = int(port), int(first), int(last)
    errors = []
    conn = http.client.HTTPConnection(host, port, timeout=30)
    for i in range(first, last + 1):
        url = "/purge/%s%d" % (prefix, i)
        conn.request("GET", url, headers={"Host": "127.0.0.1"})
        resp = conn.getresponse()
        resp.read()
        if resp.status != 200:
            errors.append("%s: status %d" % (url, resp.status))
    conn.close()
    print("%d purges, %d errors" % (last - first + 1, len(errors)))
    for e in errors[:20]:
        print(e)
    sys.exit(1 if errors else 0)


if __name__ == "__main__":
    main()
