#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Sequential GETs for the hogan cap VTCs.

Usage: hogan_get.py HOST PORT PREFIX FIRST LAST BODYLEN [hit|miss|purge]

Requests /PREFIX<i> for every i from FIRST to LAST, one after another on
one connection. Each response must be a 200 whose X-Obj header (set by the
VCL from bereq.url) is the URL asked for and whose body is BODYLEN bytes.
With "hit" or "miss", each must also be one: a hit carries two
transaction IDs in the selected engine header, a miss one. With "purge",
each request is a PURGE instead, and only its status is checked, so the VCL must answer
PURGE with return (purge). Prints a summary and exits 1 on any error, so a
VTC `shell` step fails.

With HOGAN_SETTLE="NAME COUNT" in the environment, waits after every
COUNT requests until the save queue of the cache with instance name NAME
is empty. A finished fetch whose save finds the queue full is not saved,
and a test client outruns the writer, so a fill whose every object must be
saved sends at most half a queue= between waits, leaving room for a save
still on its way.
"""

import http.client
import os
import subprocess
import sys
import time

VCACHE_STAT = os.environ.get("HOGAN_VCACHE_STAT", "vinylstat")
VCACHE_HEADER = os.environ.get("HOGAN_VCACHE_HEADER", "X-Vinyl")


def settle_wait(name):
    """Waits until no save bytes are queued; False after 60 s.

    The client can have the whole response before the fetch has offered
    its save, so the queue must be seen empty twice, 20 ms apart."""
    empty = 0
    for _ in range(3000):
        out = subprocess.run(
            [VCACHE_STAT, "-n", name, "-1", "-f", "HOGAN.*.g_queue_bytes"],
            stdout=subprocess.PIPE, universal_newlines=True).stdout
        if all(line.split()[1] == "0" for line in out.splitlines()
               if line.strip()):
            empty += 1
            if empty == 2:
                return True
        else:
            empty = 0
        time.sleep(0.02)
    return False


def settle_config():
    v = os.environ.get("HOGAN_SETTLE")
    if not v:
        return None, 0
    name, count = v.split()
    return name, int(count)


def main():
    host, port, prefix, first, last, bodylen = sys.argv[1:7]
    want = sys.argv[7] if len(sys.argv) > 7 else None
    port, first, last, bodylen = int(port), int(first), int(last), int(bodylen)
    errors = []
    hits = 0
    settle_name, settle_count = settle_config()
    conn = http.client.HTTPConnection(host, port, timeout=30)
    for i in range(first, last + 1):
        url = "/%s%d" % (prefix, i)
        if (settle_name and i > first and (i - first) % settle_count == 0
                and not settle_wait(settle_name)):
            errors.append("%s: save queue still busy after 60 s" % url)
            break
        conn.request("PURGE" if want == "purge" else "GET", url,
                     headers={"Host": "127.0.0.1"})
        resp = conn.getresponse()
        data = resp.read()
        hit = len((resp.getheader(VCACHE_HEADER) or "").split()) == 2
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
