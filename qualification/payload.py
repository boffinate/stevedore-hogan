"""Deterministic compressed bodies for the 3M qualification handoff probe."""

import gzip
import hashlib

RAW_BYTES = 80 * 1024
NOISE_BYTES = 9500
PREFIX = b"hogan-qualification-v1;key=%020d;version=%020d;\n"


def payload(key: int, version: int) -> tuple[bytes, bytes]:
    """Return the exact 80 KiB raw body and its deterministic gzip encoding."""
    if key < 0 or version < 0:
        raise ValueError("key and version must be non-negative")
    prefix = PREFIX % (key, version)
    seed = hashlib.shake_256(b"hogan-qualification-noise-v1;key=" +
                             str(key).encode("ascii")).digest(NOISE_BYTES)
    raw = (prefix + seed * ((RAW_BYTES - len(prefix) + len(seed) - 1) // len(seed)))[:RAW_BYTES]
    return raw, gzip.compress(raw, compresslevel=6, mtime=0)
