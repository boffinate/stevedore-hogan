#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Exercise small-page controls interleaved with a large-object scan."""

import concurrent.futures
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from hogan_pieces import get

mode, host, port = sys.argv[1:]
pages = [f"/b/131072?p{i}" for i in range(64)]
media = [f"/b/12582912?m{i}" for i in range(8)]
if mode == "fill":
    paths = pages + media
elif mode == "scan":
    # One client holds a piece while other clients read the remaining
    # bodies. Loopback can otherwise drain a response before the scan.
    with tempfile.TemporaryDirectory() as tmp, concurrent.futures.ThreadPoolExecutor(1) as pool:
        gate = Path(tmp) / "resume"
        slow = pool.submit(get, host, int(port), media[0], {"hit": "1", "wait": str(gate)})
        try:
            deadline = time.monotonic() + 20
            while not gate.with_suffix(".ready").exists():
                if slow.done() or time.monotonic() >= deadline:
                    raise RuntimeError("slow client did not pause")
                time.sleep(0.01)
            for i, video in enumerate(media):
                if i:
                    get(host, int(port), video, {"hit": "1"})
                for page in pages[8 * i:8 * i + 8]:
                    get(host, int(port), page, {"hit": "1"})
        finally:
            gate.touch()
        slow.result()
    paths = []
else:
    paths = pages
for path in paths:
    get(host, int(port), path, {"hit": "0" if mode == "fill" else "1"})
