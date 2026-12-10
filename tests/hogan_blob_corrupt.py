#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Overwrite a body in the blob files of a live database, in place.

Usage: hogan_blob_corrupt.py <db directory> <marker>

Every occurrence of <marker> in a *.blob file is overwritten with as many
'X' bytes, in the same inode, so that RocksDB, which keeps the file open,
reads the changed bytes and fails the blob checksum on every later read.
Prints the number of occurrences overwritten.
"""
from pathlib import Path
import os
import sys

db, marker = Path(sys.argv[1]), sys.argv[2].encode()
count = 0
for path in sorted(db.rglob('*.blob')):
    data = path.read_bytes()
    hits = []
    i = data.find(marker)
    while i >= 0:
        hits.append(i)
        i = data.find(marker, i + len(marker))
    if not hits:
        continue
    with path.open('r+b') as f:
        for i in hits:
            f.seek(i)
            f.write(b'X' * len(marker))
        f.flush()
        os.fsync(f.fileno())
    count += len(hits)
print(count)
